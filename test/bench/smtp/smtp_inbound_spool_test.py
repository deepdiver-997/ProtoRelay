#!/usr/bin/env python3
"""Production inbound spool: private loopback MySQL/SMTP/IMAP process-crash test.

Run only in an assigned agent worktree with the production spool-enabled
smtpsServer/imapsServer, MySQL (performance_schema.data_lock_waits), htpasswd,
openssl and the inbound spool receipt migration. Use --bin-dir to select the
build or --case to run only inbound or authenticated submission. Submission
uses an outbound SMTP sink on a private loopback port. The inbound case's second
replay models a lost checkpoint, not a timed crash or power loss. No SMTP
experiment environment flags are used.
"""

import argparse
from contextlib import ExitStack, closing, contextmanager
from email import policy
from email.message import EmailMessage
from email.parser import BytesParser
import imaplib
from pathlib import Path
import re
import secrets
import shutil
import signal
import smtplib
import socket
import ssl
import subprocess
import sys
from typing import NamedTuple

sys.dont_write_bytecode = True
from smtp_durable_spool_test import (DOMAIN, LOOPBACK, SENDER, WORKTREE, Case, MailServer, check_port,
                                     interrupt, isolated_probe, require, smtp_expect, sql, stop, wait_for)
from smtp_authenticated_publish_test import loopback_tls, require_no_data_reply
from smtp_outbox_recovery_test import DISPATCH_TIMEOUT, SENDING, SENT, outbox_rows, quiet_sink

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from mail_config_fixture import resources_config, server_config, write_server_config

SINK_DOMAIN = 'submission-sink.invalid'
SINK_RECIPIENT = f'mixed@{SINK_DOMAIN}'
RECEIPTS = 'smtp_inbound_spool_receipts'
MIGRATION = WORKTREE / 'config/sql/migration_smtp_inbound_spool_receipts.sql'
STORE = 'routed-files'
SUBJECT = 'inbound spool atomic replay'
MESSAGE_ID = '<inbound-spool-replay@outside.invalid>'
ATTACHMENT = b'\x00\x01inbound spool attachment\r\n\xfe\xff'
FILENAME = 'payload.bin'


class Snapshot(NamedTuple):
    states: tuple
    counts: tuple
    receipts: tuple
    deliveries: tuple


def fixture_mime(inboxes):
    mime = EmailMessage(policy=policy.SMTP)
    mime['From'] = SENDER
    mime['To'] = ', '.join(inbox.address for inbox in inboxes)
    mime['Subject'] = SUBJECT
    mime['Message-ID'] = MESSAGE_ID
    mime.set_content('one envelope, two local INBOXes')
    mime.add_attachment(ATTACHMENT, maintype='application', subtype='octet-stream', filename=FILENAME)
    mime.set_boundary('inbound-spool-fixture-boundary')
    # The server consumes the terminal CRLF as part of SMTP framing.
    return mime.as_bytes().removesuffix(b'\r\n')


class Fixture:
    def __init__(self, probe, *, submission=False):
        self.probe, self.submission = probe, submission
        name = 'submission' if submission else 'inbound'
        self.case = probe.new_case(f'{name}-spool', recipient_label=f'{name}-a')
        self.db, self.root = probe.db, self.case.root
        self.lock_target = Case(probe, f'{name}-lock-target', f'{name}-b')
        self.inboxes = (self.case.inbox, self.lock_target.inbox)
        if not submission:
            self.inboxes += (self.case.add_inbox('inbound-stock'),)
        require(self.inboxes[0].mailbox_id < self.inboxes[1].mailbox_id, 'fixture INBOX order is not stable')
        self.smtp_port = probe.ports['smtp']
        self.stock_port = int(probe.env['AGENT_PORT_BASE']) + 40
        self.journal = self.case.journal
        self.journal.mkdir(mode=0o700)
        self.uuid = secrets.token_hex(16)
        (self.journal / '.protorelay-inbound-spool-id').write_text(self.uuid + '\n', encoding='ascii')
        routed = self.root / STORE
        routed.mkdir()
        (routed / '.protorelay-store-id').write_bytes(f'{STORE}\n'.encode('ascii'))
        # Same source marker/locator setup as the batch routed fixture, but no
        # global writer: only the inbound spool listener writes to this source.
        self.routing = {'sources': [{'id': STORE, 'kind': 'local_file', 'root': str(routed)}]}
        if not submission:
            self.raw = fixture_mime(self.inboxes[:2])
        self.tls_files, self.tls_context = loopback_tls(self.case)

    @contextmanager
    def smtp(self, phase, *, reject=False, **overrides):
        ports = (self.smtp_port, self.stock_port)
        for port in ports:
            check_port(port)
        listeners = [{'type': 'tcp', 'port': port, 'auth_policy': 'off', 'advertise_starttls': False}
                     for port in ports]
        listeners[0].update(inbound_ack_mode='after_durable_spool', advertise_starttls=True)
        listeners[1].update(auth_policy='on', advertise_starttls=True)
        name = f'smtp-{phase}'
        options = dict(inbound_ack_mode='after_db_publish', inbound_persist_wait_timeout_ms=12000,
                       inbound_mime_parse_limit_bytes=1 << 20, persist_min_available_memory_mb=0,
                       external_delivery_enabled=False, trusted_relay_networks=[LOOPBACK], inbound_auth_policy='off',
                       inbound_spf_mode='off', inbound_dkim_mode='off', inbound_dmarc_mode='off', dnsbl_enabled=False,
                       inbound_spool={**dict(journal_root=str(self.journal), journal_uuid=self.uuid, write_source=STORE),
                                      **overrides})
        if self.submission:
            listeners[0].update(auth_policy='on', spool_role='authenticated_submission')
            listeners[1].update(type='ssl', advertise_starttls=False, inbound_ack_mode='after_db_publish')
            sink_port = self.probe.ports['smtp_sink']
            require(LOOPBACK == '127.0.0.1' and sink_port not in ports,
                    'outbound delivery must target the assigned IPv4 loopback sink')
            route = {'host': LOOPBACK, 'port': sink_port}
            options.update(inbound_ack_mode='after_enqueue', trusted_relay_networks=[], external_delivery_enabled=True,
                           outbound={'helo_domain': DOMAIN, 'rewrite_header_from': False, 'dkim': {'enabled': False},
                                     'static_routes': {SINK_DOMAIN: route}, 'default_route': route})
        conf = server_config('smtp', listeners, perf_mode=False, options=options,
                             snowflake_worker_id=2, snowflake_datacenter_id=0,
                             transport=dict(address=LOOPBACK, io_thread_count=2, worker_thread_count=4,
                                            intrusion_detection_enabled=False, metrics={'enabled': False},
                                            log_level='info', log_to_console=True, log_to_file=False,
                                            certFile=str(self.tls_files[0]), keyFile=str(self.tls_files[1])))
        resources = resources_config(system_name=name, system_domain=DOMAIN, use_database=True,
                                     db_config_file=str(self.probe.db_config), storage={
                                         'provider': 'local', 'body_routing': self.routing,
                                         'local': {'mail_path': str(self.root / 'mail'),
                                                   'attachment_path': str(self.root / 'attachments'),
                                                   'commit_mode': 'offload'}})
        config = self.root / f'{name}.json'
        write_server_config(config, conf, resources)
        log = self.root / f'{name}.log'
        with log.open('wb') as output:
            proc = subprocess.Popen([str(self.probe.bin_dir / 'smtpsServer'), '-c', str(config)],
                                    cwd=self.root, env=self.probe.env, stdout=output, stderr=subprocess.STDOUT)
            server = MailServer(proc, log, name)

            def listening(listener):
                try:
                    with socket.create_connection((LOOPBACK, listener['port']), timeout=.2) as sock:
                        if listener['type'] == 'ssl':
                            with self.tls_context.wrap_socket(sock, server_hostname=LOOPBACK) as tls:
                                return tls.recv(512).startswith(b'220 ')
                        return sock.recv(512).startswith(b'220 ')
                except OSError:
                    return False

            def ready():
                server.alive()
                return all(listening(listener) for listener in listeners)

            try:
                if reject:
                    try:
                        status = proc.wait(timeout=20)
                    except subprocess.TimeoutExpired:
                        raise RuntimeError(f'{phase} did not refuse startup') from None
                    require(status > 0, f'{phase} did not exit with a startup error')
                else:
                    wait_for(ready, f'{phase} SMTP loopback listeners')
                yield server
                if not (reject or server.crashed):
                    server.alive()
            finally:
                stop(proc)

    def snapshot(self):
        lines = sql(self.db,
            'SET TRANSACTION ISOLATION LEVEL REPEATABLE READ; START TRANSACTION READ ONLY; '
            'SELECT mailbox_id,uidvalidity,uidnext FROM imap_mailbox_state '
            'WHERE mailbox_id IN (' + ','.join(str(i.mailbox_id) for i in self.inboxes) + ') ORDER BY mailbox_id; '
            'SELECT (SELECT COUNT(*) FROM mails),(SELECT COUNT(*) FROM mail_recipients),'
            '(SELECT COUNT(*) FROM mail_mailbox),(SELECT COUNT(*) FROM imap_mailbox_uid),'
            f'(SELECT COUNT(*) FROM mail_outbox),(SELECT COUNT(*) FROM attachments),(SELECT COUNT(*) FROM {RECEIPTS}); '
            f'SELECT journal_uuid,`sequence`,mail_id,record_digest,outcome FROM {RECEIPTS} ORDER BY `sequence`; '
            'SELECT mm.mailbox_id,mm.user_id,u.uid,m.id,r.id,mm.id,r.sender,r.recipient,'
            "COALESCE(r.source_message_id,''),m.subject,m.body_path FROM mail_mailbox mm "
            'JOIN mailboxes b ON b.id=mm.mailbox_id AND b.is_system AND b.box_type=1 '
            'JOIN users a ON a.id=b.user_id AND a.id=mm.user_id '
            'JOIN mails m ON m.id=mm.mail_id JOIN mail_recipients r ON r.mail_id=m.id '
            'AND BINARY a.mail_address=BINARY r.recipient '
            'JOIN imap_mailbox_uid u ON u.mail_mailbox_id=mm.id AND u.mailbox_id=mm.mailbox_id '
            'WHERE NOT mm.is_deleted ORDER BY mm.mailbox_id,u.uid; COMMIT;', label='independent publication snapshot')
        n = len(self.inboxes)
        states = tuple(tuple(map(int, row.split('\t'))) for row in lines[:n])
        counts = tuple(map(int, lines[n].split('\t')))
        rows = tuple(tuple(row.split('\t')) for row in lines[n + 1:])
        return Snapshot(states, counts, rows[:counts[-1]], rows[counts[-1]:])

    def states(self, a=0, b=0, stock=0):
        return tuple((i.mailbox_id, i.uidvalidity, i.uidnext + n) for i, n in zip(self.inboxes, (a, b, stock)))

    def check_published(self, accepted_id):
        state = self.snapshot()
        require(state.states == self.states(1, 1), 'the two UIDs were not allocated exactly once')
        require(state.counts[:5] == (1, 2, 2, 2, 0) and state.counts[5] in (0, 1) and state.counts[6] == 1
                and len(state.deliveries) == 2, 'expected one shared mail, two deliveries, one receipt and no outbox')
        (journal, seq, mail_id, digest, outcome), = state.receipts
        require((journal, seq, mail_id, outcome) == (self.uuid, '1', str(accepted_id), '1')
                and re.fullmatch(r'[0-9a-f]{64}', digest) and digest != '0' * 64,
                'receipt has an unexpected journal, sequence, mail ID, digest or outcome')
        for inbox, row in zip(self.inboxes, state.deliveries):
            box, user, uid, ident, rel, link, sender, address, mid, subject, key = row
            require((int(box), int(user), int(uid), ident) == (inbox.mailbox_id, inbox.user_id, inbox.uidnext, mail_id)
                    and min(int(rel), int(link)) > 0 and (sender, address, mid, subject) ==
                    (SENDER, inbox.address, MESSAGE_ID, SUBJECT), 'published envelope or INBOX UID differs')
            require(re.fullmatch(rf'mail-store-v1/{STORE}/file-v1/{mail_id}/[0-9a-f]{{32}}', key)
                    and key == state.deliveries[0][-1], 'deliveries do not share one final routed body')
        return state

    def checkpoint(self):
        # PRPUBS01/02 share the written and published watermarks. The server
        # validates the CRC itself when restarting these unmodified bytes.
        state = (self.journal / 'publish.state').read_bytes()
        require(len(state) >= 44 and state[:8] in (b'PRPUBS01', b'PRPUBS02'), 'invalid journal checkpoint header')
        return int.from_bytes(state[8:16], 'big'), int.from_bytes(state[32:40], 'big')

    def wait_drained(self, server, sequence=1):
        def drained():
            server.alive()
            return self.checkpoint() == (sequence, sequence)
        wait_for(drained, f'sequence {sequence} to be checkpointed', timeout=20)

    def read_and_expunge(self):
        with self.case.server('imap', 'verify', body_routing=self.routing):
            for inbox in self.inboxes[:2]:
                [raw] = self.case.read_imap_inbox(inbox, [inbox.uidnext])
                require(raw == self.raw, 'IMAP MIME differs from accepted DATA')
                mime = BytesParser(policy=policy.default).parsebytes(raw)
                attachments = list(mime.iter_attachments())
                require(str(mime['Message-ID']) == MESSAGE_ID and len(attachments) == 1
                        and attachments[0].get_filename() == FILENAME
                        and attachments[0].get_content_type() == 'application/octet-stream'
                        and attachments[0].get_payload(decode=True) == ATTACHMENT,
                        'Message-ID or decoded MIME attachment differs')
            for inbox in self.inboxes[:2]:
                with imaplib.IMAP4(LOOPBACK, self.probe.ports['imap'], timeout=6) as imap:
                    def ok(reply, stage):
                        require(reply[0] == 'OK', f'IMAP {stage} failed')
                        return reply[1]

                    ok(imap.login(inbox.address, self.probe.imap_password), 'LOGIN')
                    require(ok(imap.select('INBOX'), 'SELECT') == [b'1'], 'expected one message to expunge')
                    ok(imap.uid('STORE', str(inbox.uidnext), '+FLAGS.SILENT', '(\\Deleted)'), 'UID STORE')
                    require(ok(imap.expunge(), 'EXPUNGE') == [b'1'], 'expected one expunged message')
                    require(ok(imap.uid('SEARCH', None, 'ALL'), 'UID SEARCH') == [b''], 'INBOX not empty after EXPUNGE')

    def send(self, port, recipients, raw, *, refuse_auth=False, expected_data=250, auth_user=None):
        with closing(smtplib.SMTP(LOOPBACK, port, local_hostname='probe.test', timeout=10)) as smtp:
            smtp_expect(smtp.ehlo(), 250, 'EHLO')
            if refuse_auth:
                require(not smtp.has_extn('auth') and smtp.has_extn('starttls'),
                        'spool listener did not enforce its pre-TLS policy')
                smtp_expect(smtp.docmd('AUTH', 'PLAIN'), 502, 'pre-TLS AUTH refusal without credentials')
                smtp_expect(smtp.starttls(context=self.tls_context), 220, 'STARTTLS')
                smtp_expect(smtp.ehlo(), 250, 'post-STARTTLS EHLO')
                require(not smtp.has_extn('auth') and not smtp.has_extn('starttls'),
                        'spool listener did not retain its policy after STARTTLS')
                smtp_expect(smtp.docmd('AUTH', 'LOGIN'), 502, 'post-TLS AUTH refusal without credentials')
            if auth_user:
                smtp_expect(smtp.mail(auth_user), 530, 'ordinary listener requires AUTH')
                smtp_expect(smtp.starttls(context=self.tls_context), 220, 'ordinary STARTTLS')
                smtp_expect(smtp.ehlo(), 250, 'ordinary post-STARTTLS EHLO')
                smtp_expect(smtp.login(auth_user, self.probe.imap_password), 235, 'ordinary listener AUTH')
            smtp_expect(smtp.mail(auth_user or SENDER), 250, 'MAIL FROM')
            if refuse_auth:
                smtp_expect(smtp.rcpt('not-local@outside.invalid'), 550, 'spool relay refusal')
            for recipient in recipients:
                smtp_expect(smtp.rcpt(recipient), 250, 'RCPT TO')
            smtp_expect(smtp.data(raw), expected_data, 'final DATA')

    def routed_bodies(self):
        return {path.name for path in (self.root / STORE).iterdir()
                if re.fullmatch(r'[1-9][0-9]*-[0-9a-f]{32}', path.name)}


def pending_mail_id(journal):
    with (journal / 'publish-1.log').open('rb') as segment:
        header = segment.read(24)
    require(len(header) == 24 and header[:8] == b'PRPUBR01' and int.from_bytes(header[8:16], 'big') == 1,
            'the pending journal does not contain the first SMTP record')
    accepted_id = int.from_bytes(header[16:24], 'big')
    require(accepted_id > 0, 'invalid pending journal mail ID')
    return accepted_id


def check_dedup(fixture, server):
    recipients = [i.address for i in fixture.inboxes[:2]]
    before = fixture.snapshot()
    before_bodies = fixture.routed_bodies()
    malformed = fixture.raw.replace(f'Subject: {SUBJECT}'.encode('ascii'), b'Subject: invalid \xff sequence')
    require(malformed != fixture.raw, 'could not construct malformed Subject case')
    fixture.send(fixture.smtp_port, recipients, malformed, refuse_auth=True, expected_data=451)
    require(fixture.snapshot() == before and fixture.checkpoint() == (1, 1)
            and fixture.routed_bodies() == before_bodies, 'non-UTF-8 metadata was admitted or leaked a body')

    fixture.send(fixture.smtp_port, recipients, fixture.raw)
    fixture.wait_drained(server, 2)
    prior = fixture.snapshot()
    prior_bodies = fixture.routed_bodies()
    require(prior.states == fixture.states(2, 2, 1) and prior.receipts[-1][-1] == '1'
            and len(prior_bodies - before_bodies) == 1, 'expected a fresh complete delivery after old metadata GC')

    fixture.send(fixture.smtp_port, recipients, fixture.raw)
    fixture.wait_drained(server, 3)
    duplicate = fixture.snapshot()
    require(duplicate.states == prior.states and duplicate.counts[:-1] == prior.counts[:-1]
            and duplicate.receipts[:-1] == prior.receipts and duplicate.receipts[-1][-1] == '2'
            and duplicate.deliveries == prior.deliveries and fixture.routed_bodies() == prior_bodies,
            'exact live dedup advanced a UID or forgot to clean its unreferenced body')

    # A historical recipient row can survive when the other recipient keeps the mail.
    a = fixture.inboxes[0]
    with fixture.case.server('imap', 'partial-expunge', body_routing=fixture.routing), \
            imaplib.IMAP4(LOOPBACK, fixture.probe.ports['imap'], timeout=6) as imap:
        require(imap.login(a.address, fixture.probe.imap_password)[0] == 'OK', 'partial EXPUNGE login failed')
        require(imap.select('INBOX') == ('OK', [b'1']), 'partial EXPUNGE expected one message')
        require(imap.uid('STORE', str(a.uidnext + 1), '+FLAGS.SILENT', '(\\Deleted)')[0] == 'OK',
                'partial EXPUNGE UID STORE failed')
        require(imap.expunge() == ('OK', [b'1']), 'partial EXPUNGE did not remove A’s link')
    partial = fixture.snapshot()
    require(partial.counts[1] == duplicate.counts[1] and len(partial.deliveries) + 1 == len(duplicate.deliveries),
            'fixture needs both historical recipient rows but only one surviving INBOX link')

    fixture.send(fixture.smtp_port, recipients, fixture.raw)
    fixture.wait_drained(server, 4)
    after = fixture.snapshot()
    require(after.states == fixture.states(3, 3, 1) and after.receipts[-1][-1] == '1',
            'Message-ID dedup incorrectly suppressed the missing pinned INBOX')
    require(len(fixture.routed_bodies() - prior_bodies) == 1, 'fresh delivery did not retain its routed body')
    print('PASS projection and dedup: invalid metadata refused; full duplicate cleaned; partial EXPUNGE did not suppress A',
          flush=True)


def check(probe):
    fixture = Fixture(probe)
    # Also keep this negative effective when the baseline schema includes the table.
    sql(fixture.db, f'DROP TABLE IF EXISTS {RECEIPTS};', label='private missing-migration setup')
    with fixture.smtp('missing-migration', reject=True):
        pass
    sql(fixture.db, MIGRATION.read_text(), label='private inbound spool receipt migration')
    empty = Snapshot(fixture.states(), (0,) * 7, (), ())
    wrong_root = fixture.root / 'not-a-journal-directory'
    wrong_root.touch()
    empty_root = fixture.root / 'unprovisioned-journal'
    empty_root.mkdir()
    for phase, override in (('wrong-root', {'journal_root': str(wrong_root)}),
                            ('missing-volume-marker', {'journal_root': str(empty_root)}),
                            ('wrong-write-source', {'write_source': 'not-configured'})):
        with fixture.smtp(phase, reject=True, **override):
            require(fixture.snapshot() == empty, f'{phase} changed delivery metadata')
    require(not list(empty_root.iterdir()), 'unprovisioned volume was modified at startup')
    sql(fixture.db, f'ALTER TABLE {RECEIPTS} ADD UNIQUE INDEX fixture_wrong_unique (journal_uuid);',
        label='private incompatible receipt setup')
    with fixture.smtp('wrong-receipt-shape', reject=True):
        require(fixture.snapshot() == empty, 'incompatible receipt schema changed delivery metadata')
    sql(fixture.db, f'ALTER TABLE {RECEIPTS} DROP INDEX fixture_wrong_unique;', label='restore private receipt schema')
    print('PASS startup: absent or malformed receipt schema, wrong journal or unknown writer refused', flush=True)

    with fixture.smtp('lock-cut') as initial:
        # The second recipient's row must stay locked through the ACK, the
        # separate read-only snapshot, and the death of this exact child.
        with fixture.lock_target.hold_uid_row() as blocker:
            fixture.send(fixture.smtp_port, [i.address for i in fixture.inboxes[:2]], fixture.raw, refuse_auth=True)
            wait_for(lambda: fixture.lock_target.uid_lock_wait(blocker),
                     'publisher waiting for the second INBOX UID row')
            require(fixture.snapshot() == empty, 'SQL publication was visible before releasing the second UID row')
            initial.crash_smtp()
    require(fixture.snapshot() == empty and fixture.checkpoint() == (1, 0),
            'ACKed record is not pending with an empty database after the fixture SIGKILL')
    print('PASS cut 1: DATA 250 and real second-INBOX lock wait; zero visible publication before and after SIGKILL', flush=True)

    # Capture exactly the post-crash on-disk journal, with both servers stopped
    # except for the private MySQL. No client resubmission in either recovery.
    pending = fixture.root / 'pending-journal-copy'
    shutil.copytree(fixture.journal, pending)
    accepted_id = pending_mail_id(pending)
    with fixture.smtp('wrong-journal-uuid', reject=True, journal_uuid=secrets.token_hex(16)):
        require(fixture.snapshot() == empty and fixture.checkpoint() == (1, 0),
                'wrong-UUID startup changed publication or journal watermarks')
    with fixture.smtp('first-recovery') as recovered:
        fixture.wait_drained(recovered)
        published = fixture.check_published(accepted_id)
    fixture.read_and_expunge()
    require(fixture.snapshot() == published._replace(counts=(1, 2, 0, 0, 0, published.counts[5], 1), deliveries=()),
            'EXPUNGE changed the shared mail or receipt, or reused a UID')
    print('PASS recovery: both exact MIME/attachment copies and original UIDs, one durable commit receipt', flush=True)

    # EXPUNGE removes memberships. Model metadata GC only for the now-unlinked
    # private mail, keeping its body intact; neither a live row nor Message-ID
    # dedup can now mask a missing receipt. Restore the old checkpoint offline.
    mail_id = int(published.receipts[0][2])
    sql(fixture.db, f'DELETE FROM mails WHERE id={mail_id} AND NOT EXISTS '
        f'(SELECT 1 FROM mail_mailbox WHERE mail_id={mail_id});', label='private expunged metadata GC')
    expunged = Snapshot(fixture.states(1, 1), (0, 0, 0, 0, 0, 0, 1), published.receipts, ())
    require(fixture.snapshot() == expunged, 'fixture metadata GC did not retain exactly the receipt')
    fixture.journal.rename(fixture.root / 'checkpointed-journal')
    shutil.copytree(pending, fixture.journal)
    require(fixture.checkpoint() == (1, 0), 'failed to model the uncheckpointed record')
    with fixture.smtp('receipt-replay') as replay:
        fixture.wait_drained(replay)
        require(fixture.snapshot() == expunged, 'receipt replay changed an expunged delivery or advanced a UID')
        stock = fixture.inboxes[2]
        raw = (f'From: {stock.address}\r\nTo: {stock.address}\r\nSubject: ordinary listener\r\n\r\nlegacy body').encode('ascii')
        fixture.send(fixture.stock_port, [stock.address], raw, auth_user=stock.address)
        ordinary = fixture.snapshot()
        require(ordinary.states == fixture.states(1, 1, 1) and ordinary.counts == (1, 1, 1, 1, 0, 0, 1)
                and ordinary.receipts == expunged.receipts and len(ordinary.deliveries) == 1
                and fixture.checkpoint() == (1, 1), 'ordinary listener did not publish once outside the spool')
        row = ordinary.deliveries[0]
        key = fixture.root / 'mail' / row[3]
        require(row[:3] == tuple(map(str, (stock.mailbox_id, stock.user_id, stock.uidnext)))
                and row[-1] == str(key) and key.read_bytes() == raw, 'ordinary listener did not use its legacy body path')
        print('PASS modeled lost checkpoint: receipt prevents resurrection after EXPUNGE/GC; ordinary listener stays legacy',
              flush=True)
        check_dedup(fixture, replay)


def submission_mime(sender, recipients, subject, *, message_id=None):
    message_id_header = f'Message-ID: {message_id}\r\n' if message_id else ''
    return (f'From: {sender}\r\nTo: {", ".join(recipients)}\r\nSubject: {subject}\r\n'
            f'{message_id_header}MIME-Version: 1.0\r\nContent-Type: text/plain; charset=us-ascii\r\n'
            '\r\nfirst line\r\n.dot-prefixed line\r\n.\r\nlast line').encode('ascii')


@contextmanager
def submission_data(fixture, sender, recipients, raw, *, implicit_tls=False):
    options = dict(local_hostname='probe.test', timeout=10)
    client = (smtplib.SMTP_SSL(LOOPBACK, fixture.stock_port, context=fixture.tls_context, **options)
              if implicit_tls else smtplib.SMTP(LOOPBACK, fixture.smtp_port, **options))
    with closing(client) as smtp:
        smtp_expect(smtp.ehlo(), 250, 'submission EHLO')
        if not implicit_tls:
            require(smtp.has_extn('starttls'), 'submission listener did not advertise STARTTLS')
            smtp_expect(smtp.starttls(context=fixture.tls_context), 220, 'submission STARTTLS')
            smtp_expect(smtp.ehlo(), 250, 'submission post-STARTTLS EHLO')
        require(isinstance(smtp.sock, ssl.SSLSocket) and smtp.sock.version() in ('TLSv1.2', 'TLSv1.3')
                and smtp.has_extn('auth') and not smtp.has_extn('starttls'), 'expected AUTH on the verified TLS socket')
        smtp_expect(smtp.mail(sender), 530, 'submission MAIL before AUTH')
        smtp_expect(smtp.login(sender, fixture.probe.imap_password), 235, 'submission AUTH')
        smtp_expect(smtp.mail(sender), 250, 'authenticated MAIL FROM')
        for recipient in recipients:
            smtp_expect(smtp.rcpt(recipient), 250, 'submission RCPT TO')
        smtp_expect(smtp.docmd('DATA'), 354, 'submission DATA')
        smtp.send(re.sub(rb'(?m)^\.', b'..', raw) + b'\r\n.\r\n')
        yield smtp


def receive_submission(listener, server, sender, raw, before_ack):
    def accept():
        server.alive()
        try:
            return listener.accept()
        except TimeoutError:
            return None

    sock, peer = wait_for(accept, 'recovered submission to reach the loopback sink', timeout=DISPATCH_TIMEOUT)
    with sock, sock.makefile('rb') as reader:
        require(peer[0] == LOOPBACK and sock.getsockname() == listener.getsockname(), 'unexpected sink peer')
        sock.settimeout(5)

        def command(expected, response):
            require(reader.readline(1024) == expected + b'\r\n', 'unexpected outbound SMTP command')
            sock.sendall(response + b'\r\n')

        sock.sendall(b'220 submission fixture ESMTP\r\n')
        command(f'EHLO {DOMAIN}'.encode('ascii'), b'250 submission fixture')
        command(f'MAIL FROM:<{sender}>'.encode('ascii'), b'250 sender ok')
        command(f'RCPT TO:<{SINK_RECIPIENT}>'.encode('ascii'), b'250 recipient ok')
        command(b'DATA', b'354 send data')
        wire = re.sub(rb'(?m)^\.', b'..', raw) + b'\r\n.\r\n'
        for line in wire.splitlines(keepends=True):
            require(reader.readline(1024) == line, 'outbound DATA differs from the exact accepted MIME or framing')
        claim_id = before_ack()
        sock.sendall(b'250 queued by submission fixture\r\n')
        return claim_id


def check_strict_port(fixture, inbox, published):
    raw = submission_mime(inbox.address, (inbox.address,), 'implicit TLS strict port')
    with ExitStack() as client:
        with fixture.lock_target.hold_uid_row() as blocker:
            smtp = client.enter_context(submission_data(fixture, inbox.address, (inbox.address,), raw, implicit_tls=True))
            wait_for(lambda: fixture.lock_target.uid_lock_wait(blocker), 'strict port waiting for its INBOX UID')
            require(fixture.snapshot() == published, 'strict listener published through the UID lock')
            require_no_data_reply(smtp)
            require(fixture.lock_target.uid_lock_wait(blocker), 'strict port stopped waiting before UID lock release')
        smtp_expect(smtp.getreply(), 250, 'strict port DATA after UID lock release')
        ordinary = fixture.snapshot()
        require(ordinary.states == fixture.states(1, 1) and ordinary.counts == (2, 3, 2, 2, 1, 0, 1)
                and ordinary.receipts == published.receipts and fixture.checkpoint() == (1, 1)
                and len(ordinary.deliveries) == 2 and ordinary.deliveries[0] == published.deliveries[0],
                'strict port did not publish once outside the spool before its DATA 250')
        row = ordinary.deliveries[1]
        key = fixture.root / 'mail' / row[3]
        require(row[:3] == tuple(map(str, (inbox.mailbox_id, inbox.user_id, inbox.uidnext)))
                and row[-1] == str(key) and key.read_bytes() == raw, 'strict port did not retain the exact legacy body')


def check_submission(probe):
    fixture = Fixture(probe, submission=True)
    # The production inbound regression leaves receipts even after deleting its
    # mails. Start from an empty private receipt table when running both cases.
    sql(fixture.db, MIGRATION.read_text() + f'\nDELETE FROM {RECEIPTS};', label='private submission receipt setup')
    local, strict = fixture.inboxes
    sender = strict.address
    recipients = (local.address, SINK_RECIPIENT)
    subject = 'mixed authenticated durable submission'
    message_id = f'<mixed-submission@{DOMAIN}>'
    raw = submission_mime(sender, recipients, subject, message_id=message_id)
    empty = Snapshot(fixture.states(), (0,) * 7, (), ())

    port = probe.ports['smtp_sink']
    require(LOOPBACK == '127.0.0.1' and port == int(probe.env['AGENT_PORT_BASE']) + 39
            and 20000 <= port <= 65535 and list(probe.ports.values()).count(port) == 1, 'invalid assigned sink port')
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind((LOOPBACK, port))
        listener.listen(4)
        listener.settimeout(.2)
        with fixture.smtp('submission-lock-cut') as initial, fixture.case.hold_uid_row() as blocker:
            with submission_data(fixture, sender, recipients, raw) as smtp:
                smtp_expect(smtp.getreply(), 250, 'durable submission DATA with UID row locked')
                wait_for(lambda: fixture.case.uid_lock_wait(blocker), 'submission publisher waiting for local INBOX UID')
                require(fixture.snapshot() == empty, 'submission published SQL rows before UID lock release')
                quiet_sink(listener)
                initial.crash_smtp()
        require(fixture.snapshot() == empty and fixture.checkpoint() == (1, 0),
                'ACKed submission is not pending with zero SQL publication after SIGKILL')
        quiet_sink(listener)
        accepted_id = pending_mail_id(fixture.journal)
        print('PASS submission cut: verified STARTTLS/AUTH, mixed DATA 250 under UID lock, no SQL rows before or after SIGKILL',
              flush=True)

        # Recover from disk without resubmitting; the explicit listener mode
        # preserves its durable role despite the process-level after_enqueue.
        with fixture.smtp('submission-recovery') as recovered:
            fixture.wait_drained(recovered)
            published = fixture.snapshot()
            require(published.states == fixture.states(1) and published.counts == (1, 2, 1, 1, 1, 0, 1)
                    and len(published.deliveries) == 1, 'expected one local UID, one outbox row and one receipt')
            (journal, seq, mail_id, digest, outcome), = published.receipts
            require((journal, seq, mail_id, outcome) == (fixture.uuid, '1', str(accepted_id), '1')
                    and re.fullmatch(r'[0-9a-f]{64}', digest) and digest != '0' * 64,
                    'recovered receipt does not identify the accepted record')
            box, user, uid, ident, rel, link, envelope_sender, address, mid, title, key = published.deliveries[0]
            require((int(box), int(user), int(uid), ident) == (local.mailbox_id, local.user_id, local.uidnext, mail_id)
                    and min(int(rel), int(link)) > 0
                    and (envelope_sender, address, mid, title) == (sender, local.address, message_id, subject)
                    and re.fullmatch(rf'mail-store-v1/{STORE}/file-v1/{mail_id}/[0-9a-f]{{32}}', key),
                    'recovered local mailbox, envelope, UID or routed locator differs')

            def outbox():
                rows = outbox_rows(probe)
                require(len(rows) == 1, 'expected exactly one recovered outbox row')
                row = rows[0]
                require(row.id > 0 and (row.mail_id, row.sender, row.recipient) == (accepted_id, sender, SINK_RECIPIENT),
                        'outbox row does not identify the accepted mail and external recipient')
                return row

            def before_sink_ack():
                row = outbox()
                require(row.status == SENDING and row.attempts == 1 and not row.sent,
                        'expected only one in-progress outbox delivery before sink DATA 250')
                return row.id

            claim_id = receive_submission(listener, recovered, sender, raw, before_sink_ack)

            def sent():
                recovered.alive()
                quiet_sink(listener)
                row = outbox()
                require(row.id == claim_id and row.attempts == 1, 'outbox identity or delivery attempt changed')
                return row.status == SENT and row.sent and row.response.startswith('250 ')

            wait_for(sent, 'the recovered outbox row to become SENT')
            with fixture.case.server('imap', 'verify-submission', body_routing=fixture.routing):
                require(fixture.case.read_imap_inbox(local, [local.uidnext]) == [raw],
                        'recovered IMAP UID or raw MIME differs from the accepted submission')
            require(fixture.snapshot() == published, 'submission metadata changed during the sink or IMAP readback')
            print('PASS submission recovery: same accepted ID, original local UID and exact MIME at IMAP and the sink',
                  flush=True)

            # The other port must observe its own strict override, not the
            # process default (after_enqueue) or the submission spool policy.
            check_strict_port(fixture, strict, published)
            require(sent(), 'strict local delivery changed the recovered outbox result')
        quiet_sink(listener)
    print('PASS per-port ACK: implicit TLS held DATA 250 until DB publish despite global after_enqueue', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, default=WORKTREE / 'build/segment')
    parser.add_argument('--case', choices=('all', 'inbound', 'submission'), default='all')
    args = parser.parse_args()
    require(MIGRATION.is_file(), 'inbound spool receipt migration is missing from this worktree')
    with isolated_probe(args.bin_dir, smtp_sink=args.case != 'inbound') as probe:
        if args.case != 'submission':
            check(probe)
        if args.case != 'inbound':
            check_submission(probe)


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (imaplib.IMAP4.error, smtplib.SMTPException, subprocess.SubprocessError, OSError, ValueError, KeyError):
        print('FAIL: private fixture command, file operation or protocol invalid or timed out', file=sys.stderr)
        sys.exit(1)
    except RuntimeError as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        sys.exit(1)
