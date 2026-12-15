#!/usr/bin/env python3
"""Check SMTP durable ACK, replay and mixed storage with private loopback services.

From the agent worktree: python3 test/bench/smtp/smtp_durable_spool_test.py
Use --case control for a stock after_persist smoke test, --case lock for both
UID-row-lock arms (A), --case recovery for the two SMTP SIGKILL cuts (B),
--case disconnect for incomplete DATA and an unread final reply (C), or
--case mixed for legacy, stock segment and durable segment writes to one INBOX.
Requires the local-segment server binaries (default build/segment), a current
MySQL with performance_schema.data_lock_waits, and bcrypt-capable htpasswd.
This is an SMTP process-crash test, not a power-loss test.
"""

import argparse
from contextlib import contextmanager, ExitStack
from email import policy
from email.parser import BytesParser
import fcntl
import imaplib
import importlib.util
import json
import os
from pathlib import Path
import re
import secrets
import select
import shutil
import signal
import smtplib
import socket
import subprocess
import sys
import tempfile
import time
from typing import NamedTuple

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from mail_config_fixture import resources_config, server_config, write_server_config

# Reuse the worktree assignment and its existing private MySQL fixture without
# leaving Python caches in the checkout.
sys.dont_write_bytecode = True
from shared_backend_bench import DOMAIN, LOOPBACK, WORKTREE, agent_settings

SENDER = 'durable-probe@outside.invalid'
DURABLE_ENV = 'PROTORELAY_SMTP_DURABLE_'
SCHEMA = WORKTREE / 'config/sql/create_tables.sql'
MARKERS = {
    'ACK': re.compile(r'\bSMTP_DURABLE_ACK seq=(\d+) mail_id=(\d+)\b'),
    'PUBLISH_START': re.compile(r'\bSMTP_DURABLE_PUBLISH_START seq=(\d+) source=(memory|journal)\b'),
    'BLOCKED': re.compile(r'\bSMTP_DURABLE_BLOCKED phase=(before-publish|after-commit) seq=(\d+)\b'),
    'PUBLISHED': re.compile(r'\bSMTP_DURABLE_PUBLISHED seq=(\d+) replayed=([01])\b'),
}


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def wait_for(check, description, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(.05)
    raise RuntimeError(f'timed out waiting for {description}')


def stop(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def check_port(port):
    with socket.socket() as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            probe.bind((LOOPBACK, port))
            probe.listen(1)
        except OSError as exc:
            raise RuntimeError(f'loopback port {port} is unavailable') from exc


@contextmanager
def private_mysql(root, database, port, env):
    spec = importlib.util.spec_from_file_location('imap_uid_migration_fixture',
                                                  WORKTREE / 'test/e2e/test_imap_uid_migration.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)

    class QuietMysql(module.Mysql):
        def __exit__(self, _kind, _value, _traceback):
            # Never dump fixture logs or failed SQL containing credentials.
            return super().__exit__(None, None, None)

    db = QuietMysql(root, database, port)
    db.server.extend([f'--tmpdir={root}', '--skip-name-resolve'])
    db.client[2:2] = ['--no-login-paths', '--skip-reconnect', '--local-infile=0', '--connect-timeout=3']
    db.command = [*db.client, f'--database={database}']
    db.env = dict(env, MYSQL_PWD=db.password)
    check_port(port)
    try:
        db.__enter__()
        yield db
    finally:
        db.__exit__(None, None, None)


def sql(db, query, *, database=True, label='query'):
    result = db.execute(query, database=database, check=False)
    require(result.returncode == 0, f'private MySQL {label} failed (status {result.returncode})')
    return result.stdout.splitlines()


class MailRow(NamedTuple):
    mail_id: int
    uid: int
    recipient_id: int
    membership_id: int
    subject: str
    body_key: str


class Inbox(NamedTuple):
    address: str
    mailbox_id: int
    user_id: int
    uidvalidity: int
    uidnext: int


class Probe:
    def __init__(self, db, root, bin_dir, env, ports):
        self.db, self.root, self.bin_dir, self.env, self.ports = db, root, bin_dir, env, ports
        info = sql(db, 'SELECT @@datadir, @@port, @@bind_address;', database=False, label='isolation check')
        datadir, port, address = info[0].split('\t')
        self.datadir = Path(datadir).resolve(strict=True)
        require(self.datadir == db.datadir.resolve(strict=True) and int(port) == db.port and address == LOOPBACK,
                'refusing SQL import: MySQL did not report the private data directory and listener')
        db_password = secrets.token_hex(24)
        sql(db, f"CREATE DATABASE `{db.database}`; "
                f"CREATE USER 'durable_fixture'@'{LOOPBACK}' IDENTIFIED BY '{db_password}'; "
                f"GRANT ALL ON `{db.database}`.* TO 'durable_fixture'@'{LOOPBACK}';",
            database=False, label='schema/account creation')
        sql(db, SCHEMA.read_text(), label='canonical schema import')
        self.db_config = root / 'db.json'
        with os.fdopen(os.open(self.db_config, os.O_WRONLY | os.O_EXCL | os.O_CREAT, 0o600), 'w') as config:
            json.dump({'achieve': 'mysql', 'host': LOOPBACK, 'port': db.port, 'database': db.database,
                       'user': 'durable_fixture', 'password': db_password, 'initialize_script': '',
                       'initial_pool_size': 2, 'max_pool_size': 4}, config)
        self.imap_password = secrets.token_hex(18)
        hashed = subprocess.run(['htpasswd', '-niB', '-C', '4', 'fixture'], input=self.imap_password + '\n',
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, timeout=5)
        match = re.fullmatch(r'fixture:(\$2[aby]\$\d{2}\$[./A-Za-z0-9]{53})', hashed.stdout.strip())
        require(hashed.returncode == 0 and match is not None, 'htpasswd could not generate fixture bcrypt hash')
        self.imap_hash = match[1]

    def new_case(self, name, *, recipient_label=None):
        # All children from the previous case are stopped. This schema and all
        # its users/mail were created here, on this process's private socket.
        sql(self.db, 'START TRANSACTION; DELETE FROM mails; DELETE FROM users; COMMIT;', label='case reset')
        return Case(self, name, recipient_label or name)


class MailServer:
    def __init__(self, proc, log, name):
        self.proc, self.log, self.name = proc, log, name
        self.crashed = False

    def alive(self):
        require(self.proc.poll() is None, f'{self.name} exited unexpectedly (status {self.proc.returncode})')

    def markers(self, kind):
        self.alive()
        return [tuple(int(word) if word.isdecimal() else word for word in match.groups())
                for match in MARKERS[kind].finditer(self.log.read_text(errors='replace'))]

    def wait_markers(self, kind, count=1):
        def enough():
            markers = self.markers(kind)
            return markers if len(markers) >= count else None
        return wait_for(enough, f'{self.name} SMTP_DURABLE_{kind} ({count})')

    def crash_smtp(self):
        require(self.name.startswith('smtp-'), 'crash cuts must target SMTP only')
        self.alive()
        self.proc.kill()
        require(self.proc.wait(timeout=5) == -signal.SIGKILL, 'SMTP did not exit via the requested SIGKILL')
        self.crashed = True


class Case:
    def __init__(self, probe, name, recipient_label):
        require(re.fullmatch(r'[a-z0-9-]+', name) and re.fullmatch(r'[a-z0-9-]+', recipient_label),
                'invalid isolated case or recipient label')
        self.probe, self.db, self.name = probe, probe.db, name
        self.root = probe.root / name
        self.root.mkdir()
        self.journal = self.root / 'journal'
        self.routed_journal = self.root / 'journal-routed' / 'routed-batch-v1'
        self.inbox = self.add_inbox(recipient_label)
        self.recipient, self.mailbox, self.user, self.epoch, self.first_uid = self.inbox

    def add_inbox(self, label):
        require(re.fullmatch(r'[a-z0-9-]+', label), 'invalid isolated INBOX label')
        address = f'durable-{label}@{DOMAIN}'
        sql(self.db, f"INSERT INTO users (mail_address,password,name) "
                     f"VALUES ('{address}','{self.probe.imap_hash}','Durable spool fixture');",
            label='recipient creation')
        inbox = sql(self.db, 'SELECT b.id,b.user_id,s.uidvalidity,s.uidnext FROM mailboxes b '
                             'JOIN users u ON u.id=b.user_id JOIN imap_mailbox_state s ON s.mailbox_id=b.id '
                             f"WHERE b.box_type=1 AND b.is_system AND u.status=1 AND u.mail_address='{address}';")
        require(len(inbox) == 1, 'expected one active local recipient INBOX with UID state')
        result = Inbox(address, *map(int, inbox[0].split('\t')))
        require(result.uidvalidity > 0 and result.uidnext == 1, 'fresh INBOX has invalid UID state')
        return result

    @contextmanager
    def server(self, protocol, phase, *, spool=False, legacy_smtp=False, hold=None, recipients=None,
               batch=None, connections=None, body_routing=None, expect_startup_failure=False,
               ack_mode='after_persist', require_auth=False, tls_files=None):
        if batch is None:
            require(recipients is None and connections is None, 'batch settings provided for a legacy profile')
        else:
            recipients = (self.recipient,) if recipients is None else tuple(recipients)
            require(spool and batch in (1, 4, 8) and connections in (1, 2, 4)
                    and recipients and len(set(recipients)) == len(recipients)
                    and all(re.fullmatch(r'[a-z0-9-]+@' + re.escape(DOMAIN), address) for address in recipients),
                    'invalid durable spool batch profile')
        require(hold is None or (spool and (recipients is None or len(recipients) == 1)
                                 and hold in ('before-publish', 'after-commit')), 'invalid crash guard')
        is_smtp = protocol == 'smtp'
        require(is_smtp or not spool, 'durable spool is SMTP-only')
        require(ack_mode == 'after_persist' or (is_smtp and ack_mode == 'after_db_publish'),
                'invalid isolated fixture ACK mode')
        require(is_smtp or not (require_auth or tls_files), 'fixture submission settings are SMTP-only')
        require(not legacy_smtp or (is_smtp and not spool and body_routing is None),
                'legacy storage is a stock SMTP-only profile')
        require(not (spool and body_routing is not None) or batch is not None,
                'routed durable spool requires the batch profile')
        port = self.probe.ports[protocol]
        check_port(port)
        name = f'{protocol}-{phase}'
        listener = {'type': 'tcp', 'port': port}
        transport = dict(address=LOOPBACK, io_thread_count=2, worker_thread_count=4,
                         metrics={'enabled': False}, intrusion_detection_enabled=False,
                         log_level='info', log_to_console=True, log_to_file=False)
        options = None
        if is_smtp:
            listener.update(auth_policy='on' if require_auth else 'off',
                            advertise_starttls=tls_files is not None)
            options = dict(inbound_ack_mode=ack_mode, inbound_persist_wait_timeout_ms=20000,
                           inbound_mime_parse_limit_bytes=0, persist_min_available_memory_mb=0,
                           external_delivery_enabled=False, trusted_relay_networks=[], inbound_auth_policy='off',
                           inbound_spf_mode='off', inbound_dkim_mode='off', inbound_dmarc_mode='off',
                           dnsbl_enabled=False)
        if tls_files is not None:
            cert, key = tls_files
            require(all(path.resolve(strict=True).parent == self.root.resolve() for path in (cert, key)),
                    'fixture TLS material must be in the private case directory')
            transport.update(certFile=str(cert), keyFile=str(key))
        storage = {'provider': 'local', 'local': {'mail_path': str(self.root / 'mail'),
                   'attachment_path': str(self.root / 'attachments'), 'commit_mode': 'offload'}}
        if body_routing is not None:
            storage['body_routing'] = {'sources': body_routing['sources']}
            if is_smtp and 'smtp_write_source' in body_routing:
                options['storage_writer'] = {'body_routing': {'smtp_write_source': body_routing['smtp_write_source']}}
        elif not legacy_smtp:
            storage['local_segment'] = {'root': str(self.root / 'segments')}
            if is_smtp:
                options['storage_writer'] = {'local_segment': dict(write_smtp=True, max_batch_records=1,
                                                                  max_segment_bytes=64 << 20, batch_wait_ms=2)}
        resources = resources_config(system_name=name, system_domain=DOMAIN, use_database=True,
                                     db_config_file=str(self.probe.db_config), storage=storage)
        conf = server_config(protocol, [listener], transport=transport, options=options, perf_mode=is_smtp,
                             snowflake_worker_id=2 if is_smtp else 20, snowflake_datacenter_id=0)
        env = dict(self.probe.env)
        if spool:
            journal = self.journal
            env[DURABLE_ENV + 'DB_DATADIR'] = str(self.probe.datadir)
            if batch is None:
                env[DURABLE_ENV + 'RECIPIENT'] = self.recipient
            else:
                journal = self.root / 'journal-batch'
                env.update({DURABLE_ENV + 'RECIPIENTS': ','.join(recipients), DURABLE_ENV + 'BATCH': str(batch),
                            DURABLE_ENV + 'CONNECTIONS': str(connections)})
            if body_routing is None:
                journal.mkdir(exist_ok=True)
                env[DURABLE_ENV + 'ROOT'] = str(journal)
            else:
                self.routed_journal.mkdir(parents=True, exist_ok=True)
                env[DURABLE_ENV + 'ROUTED_ROOT'] = str(self.routed_journal.parent)
            if hold is not None:
                env[DURABLE_ENV + 'HOLD'] = hold
        config = self.root / f'{name}.json'
        write_server_config(config, conf, resources)
        log = self.root / f'{name}.log'
        binary_name, greeting_prefix = {'smtp': ('smtpsServer', b'220 '), 'imap': ('imapsServer', b'* OK'),
                                        'pop3': ('pop3Server', b'+OK ')}[protocol]
        binary = self.probe.bin_dir / binary_name
        with log.open('wb') as output:
            proc = subprocess.Popen([str(binary), '-c', str(config)], cwd=self.root, env=env,
                                    stdout=output, stderr=subprocess.STDOUT)
            server = MailServer(proc, log, name)

            def greeting():
                server.alive()
                try:
                    with socket.create_connection((LOOPBACK, port), timeout=.3) as conn:
                        return conn.recv(512).startswith(greeting_prefix)
                except OSError:
                    return False

            try:
                if expect_startup_failure:
                    try:
                        # The main RCPT pool can spend up to a 10s maintenance
                        # interval joining its idle-cleanup thread on exit.
                        status = proc.wait(timeout=20)
                    except subprocess.TimeoutExpired as exc:
                        diagnostics = [line for line in log.read_text(errors='replace').splitlines()
                                       if 'SMTP_DURABLE' in line or line.startswith('Exception caught in main:')]
                        raise RuntimeError(f'{name} did not exit on startup: {diagnostics[-6:]}') from exc
                    require(status > 0, f'{name} did not exit with a startup error (status {status})')
                    yield server
                else:
                    # The after-commit cut is observed in logs/SQL; no client is
                    # needed and the guard may hold during startup replay.
                    if hold != 'after-commit':
                        wait_for(greeting, f'{name} loopback greeting')
                    yield server
                    if not server.crashed:
                        server.alive()
            finally:
                stop(proc)

    @contextmanager
    def hold_uid_row(self):
        # Separate socket/session from both the server and all observation reads.
        proc = subprocess.Popen(self.db.command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.DEVNULL, text=True, env=self.db.env)
        try:
            proc.stdin.write('SET SESSION wait_timeout=30, innodb_lock_wait_timeout=2; START TRANSACTION; '
                             'SELECT CONNECTION_ID(), uidnext FROM imap_mailbox_state '
                             f'WHERE mailbox_id={self.mailbox} FOR UPDATE;\n')
            proc.stdin.flush()
            require(select.select([proc.stdout], [], [], 5)[0], 'UID lock transaction did not respond')
            fields = proc.stdout.readline().strip().split('\t')
            require(len(fields) == 2 and int(fields[1]) == self.first_uid, 'UID state row lock not acquired')
            yield int(fields[0])
            require(proc.poll() is None, 'UID lock connection exited early')
            proc.communicate('ROLLBACK;\n', timeout=5)
            require(proc.returncode == 0, 'UID lock transaction did not release cleanly')
        finally:
            stop(proc)
            proc.stdin.close()
            proc.stdout.close()

    def uid_lock_wait(self, blocker):
        # An actual InnoDB wait on the row's primary record, not just a slow SMTP response.
        return bool(sql(self.db, 'SELECT 1 FROM performance_schema.data_lock_waits w '
                                 'JOIN performance_schema.threads t ON t.THREAD_ID=w.BLOCKING_THREAD_ID '
                                 'JOIN performance_schema.data_locks l ON l.ENGINE=w.ENGINE '
                                 'AND l.ENGINE_LOCK_ID=w.BLOCKING_ENGINE_LOCK_ID '
                                 f'WHERE t.PROCESSLIST_ID={blocker} AND l.OBJECT_SCHEMA=DATABASE() '
                                 "AND l.OBJECT_NAME='imap_mailbox_state' AND l.INDEX_NAME='PRIMARY' "
                                 f"AND l.LOCK_TYPE='RECORD' AND l.LOCK_DATA='{self.mailbox}' LIMIT 1;",
                        label='UID row-lock observation'))

    def snapshot(self, count, *, legacy_count=0):
        require(0 <= legacy_count <= count, 'invalid legacy message count')
        # Entire private schema in one non-locking, independent MySQL snapshot.
        state, counts, *rows = sql(self.db,
            'SET TRANSACTION ISOLATION LEVEL REPEATABLE READ; START TRANSACTION READ ONLY; '
            f'SELECT uidvalidity,uidnext FROM imap_mailbox_state WHERE mailbox_id={self.mailbox}; '
            'SELECT (SELECT COUNT(*) FROM mails),(SELECT COUNT(*) FROM mail_recipients),'
            '(SELECT COUNT(*) FROM mail_mailbox),(SELECT COUNT(*) FROM imap_mailbox_uid),'
            '(SELECT COUNT(*) FROM mail_outbox),(SELECT COUNT(*) FROM attachments); '
            'SELECT m.id,u.uid,r.id,mm.id,m.subject,m.body_path FROM mails m '
            'JOIN mail_recipients r ON r.mail_id=m.id JOIN mail_mailbox mm ON mm.mail_id=m.id '
            'JOIN imap_mailbox_uid u ON u.mail_mailbox_id=mm.id AND u.mailbox_id=mm.mailbox_id '
            f"WHERE r.sender='{SENDER}' AND r.recipient='{self.recipient}' "
            "AND COALESCE(r.source_message_id,'')='' AND NOT mm.is_deleted "
            f'AND mm.mailbox_id={self.mailbox} AND mm.user_id={self.user} ORDER BY u.uid; COMMIT;')
        require(tuple(map(int, state.split())) == (self.epoch, self.first_uid + count),
                f'{self.name}: incorrect UIDNEXT or changed UIDVALIDITY (expected {count} mails)')
        require(tuple(map(int, counts.split())) == (count, count, count, count, 0, 0) and len(rows) == count,
                f'{self.name}: incorrect mail, recipient, INBOX, UID, outbox or attachment rows')
        result = []
        for index, line in enumerate(rows):
            mail_id, uid, recipient_id, membership_id, subject, key = line.split('\t')
            if index < legacy_count:
                require(key == str(self.root / 'mail' / mail_id),
                        'DB did not reference the legacy single file')
            else:
                require(key.startswith('local-segment-v1/') and not key.startswith('local-segment-v1/pending/'),
                        'DB did not reference a committed local segment body')
            result.append(MailRow(int(mail_id), int(uid), int(recipient_id), int(membership_id), subject, key))
        require([row.uid for row in result] == list(range(self.first_uid, self.first_uid + count))
                and len({row.mail_id for row in result}) == len({row.body_key for row in result}) == count,
                'noncontiguous UIDs, duplicate mail IDs or duplicate body locators')
        return result

    def subject(self, label):
        return f'smtp-durable-{self.name}-{label}'

    def body(self, label):
        return f'durable body marker {self.name}/{label}'

    def accepted_mime(self, label):
        # These short CRLF lines need neither folding nor dot unstuffing.
        # The final CRLF-dot-CRLF is framing, not part of the stored MIME.
        return (f'From: {SENDER}\r\nTo: {self.recipient}\r\nSubject: {self.subject(label)}\r\n'
                'MIME-Version: 1.0\r\nContent-Type: text/plain; charset=us-ascii\r\n\r\n'
                f'{self.body(label)}').encode('ascii')

    @contextmanager
    def send_data(self, label, *, terminate_data=True):
        # Use separate send/getreply operations to observe DATA while holding the lock.
        # The message carries no Message-ID, attachments, or submission metadata.
        smtp = smtplib.SMTP(LOOPBACK, self.probe.ports['smtp'], local_hostname='probe.test', timeout=10)
        try:
            smtp_expect(smtp.ehlo(), 250, 'EHLO')
            smtp_expect(smtp.mail(SENDER), 250, 'MAIL FROM')
            smtp_expect(smtp.rcpt(self.recipient), 250, 'RCPT TO')
            smtp_expect(smtp.docmd('DATA'), 354, 'DATA')
            smtp.send(self.accepted_mime(label) + (b'\r\n.\r\n' if terminate_data else b'\r\n'))
            yield smtp
        finally:
            smtp.close()

    def check_imap(self, rows, labels, *, exact=False, body_routing=None):
        with self.server('imap', 'verify', body_routing=body_routing):
            self.check_imap_inbox(rows, labels, exact=exact)

    def check_imap_inbox(self, rows, labels, *, exact=False):
        require(len(rows) == len(labels), 'IMAP verification needs one expected message per UID')
        for raw, label in zip(self.read_imap_inbox(self.inbox, [row.uid for row in rows]), labels):
            if exact:
                require(raw == self.accepted_mime(label), f'IMAP MIME literal differs byte-for-byte for {label}')
            mime = BytesParser(policy=policy.default).parsebytes(raw)
            require(mime['Subject'] == self.subject(label) and mime['To'] == self.recipient and
                    mime['From'] == SENDER and mime['Message-ID'] is None and
                    mime.get_content_type() == 'text/plain' and not mime.is_multipart() and
                    mime.get_payload(decode=True).rstrip(b'\r\n') == self.body(label).encode(),
                    'IMAP MIME headers or body do not match the accepted DATA')

    def read_imap_inbox(self, inbox, uids):
        def ok(reply, command):
            status, data = reply
            require(status == 'OK', f'IMAP {command} failed')
            return data

        messages = []
        with imaplib.IMAP4(LOOPBACK, self.probe.ports['imap'], timeout=6) as imap:
            try:
                ok(imap.login(inbox.address, self.probe.imap_password), 'LOGIN')
            except imaplib.IMAP4.error:
                raise RuntimeError('IMAP LOGIN failed') from None
            require(ok(imap.select('INBOX', readonly=True), 'EXAMINE') == [str(len(uids)).encode()],
                    'IMAP INBOX has the wrong number of messages')
            require(imap.response('UIDVALIDITY')[1] == [str(inbox.uidvalidity).encode()] and
                    imap.response('UIDNEXT')[1] == [str(inbox.uidnext + len(uids)).encode()],
                    'IMAP reports a different UIDNEXT or UIDVALIDITY')
            uid_bytes = [str(uid).encode() for uid in uids]
            require(ok(imap.uid('SEARCH', None, 'ALL'), 'UID SEARCH') == [b' '.join(uid_bytes)],
                    'IMAP INBOX does not contain exactly the expected UIDs')
            for uid in uid_bytes:
                reply = ok(imap.uid('FETCH', uid.decode(), '(UID BODY.PEEK[])'), 'UID FETCH')
                literals = [item for item in reply if isinstance(item, tuple)]
                require(len(literals) == 1, 'IMAP FETCH did not return exactly one MIME literal')
                header, raw = literals[0]
                rest = b' '.join(part for part in reply if isinstance(part, bytes))
                require(re.search(rb'\bUID ' + uid + rb'\b', header + b' ' + rest), 'IMAP FETCH UID mismatch')
                messages.append(raw)
        return messages


def smtp_expect(reply, code, stage):
    require(reply[0] == code, f'SMTP {stage}: expected {code}, got {reply[0]}')


def check_lock(probe, spool):
    case = probe.new_case('lock' if spool else 'control')
    with case.server('smtp', 'initial', spool=spool) as server, ExitStack() as message:
        with case.hold_uid_row() as blocker:
            smtp = message.enter_context(case.send_data('A'))
            data_sent = time.monotonic()
            if spool:
                smtp_expect(smtp.getreply(), 250, 'final DATA (UID row still locked)')
                ack = time.monotonic()
                [(seq, mail_id)] = server.wait_markers('ACK')
                require(seq > 0 and mail_id > 0, 'invalid durable ACK identity')
                require(server.wait_markers('PUBLISH_START')[0] == (seq, 'memory'),
                        'publisher did not use the new durable record from memory')
            wait_for(lambda: case.uid_lock_wait(blocker), f'{case.name} InnoDB publisher wait')
            case.snapshot(0)
            if spool:
                require(not server.markers('PUBLISHED'), 'the spool published while the row was locked')
            else:
                require(not select.select([smtp.sock], [], [], .35)[0],
                        'ordinary after_persist returned a DATA response or closed before lock release')
            releasing_lock = time.monotonic()
        if spool:
            require(server.wait_markers('PUBLISHED') == [(seq, 0)], 'locked spool mail did not publish exactly once')
            checkpoint_observed = time.monotonic()
            require(server.markers('ACK') == [(seq, mail_id)] and not server.markers('BLOCKED'),
                    'unexpected durable ACK or crash guard in lock case')
        else:
            smtp_expect(smtp.getreply(), 250, 'final DATA (after UID lock release)')
            ack = time.monotonic()
            require(all(not server.markers(kind) for kind in MARKERS), 'ordinary control unexpectedly enabled the spool')
        [row] = case.snapshot(1)
        require(row.mail_id > 0 and row.subject == case.subject('A') and (not spool or row.mail_id == mail_id),
                'published mail identity differs from the accepted DATA or durable ACK')
        case.check_imap([row], ('A',))
        require(case.snapshot(1) == [row], 'published identity changed during IMAP readback')
    print(f'PASS A/{case.name}: exact DATA 250, InnoDB lock ordering, one mail/UID, and IMAP MIME', flush=True)
    timing = f'data_sent_to_250_ms={(ack - data_sent) * 1000:.2f}'
    if spool:
        # This includes the rollback command and marker polling, not just SQL commit time.
        timing += (' acked_unpublished_while_locked=1 source=memory'
                   f' release_start_to_checkpoint_observed_ms={(checkpoint_observed - releasing_lock) * 1000:.2f}')
    print(f'SMTP_DURABLE_PROBE case={case.name} {timing}', flush=True)


def check_recovery(probe):
    case = probe.new_case('recovery')
    with case.server('smtp', 'before-publish', spool=True, hold='before-publish') as initial:
        with case.send_data('A') as smtp:
            smtp_expect(smtp.getreply(), 250, 'final DATA for recovery A')
        [(seq_a, id_a)] = initial.wait_markers('ACK')
        require(initial.wait_markers('BLOCKED') == [('before-publish', seq_a)],
                'before-publish did not stop at the first accepted message')
        with case.send_data('B') as smtp:
            smtp_expect(smtp.getreply(), 250, 'final DATA for recovery B')
        a, (seq_b, id_b) = initial.wait_markers('ACK', 2)
        require(a == (seq_a, id_a) and 0 < seq_a < seq_b and min(id_a, id_b) > 0 and id_a != id_b,
                'invalid ACK sequence or mail identities for recovery A/B')
        case.snapshot(0)
        require(not initial.markers('PUBLISHED') and initial.markers('BLOCKED') == [('before-publish', seq_a)],
                'before-publish cut was not held at A while both messages were ACKed')
        initial.crash_smtp()
    # Observe the database with no SMTP child running, before recovery can publish.
    case.snapshot(0)
    print('PASS B/cut 1: A and B received DATA 250; zero mail rows or UIDs before and after SMTP SIGKILL', flush=True)

    with case.server('smtp', 'after-commit', spool=True, hold='after-commit') as first_restart:
        require(first_restart.wait_markers('BLOCKED') == [('after-commit', seq_a)],
                'after-commit did not stop at the first journal record')
        require(first_restart.markers('PUBLISH_START') == [(seq_a, 'journal')]
                and not first_restart.markers('ACK') and not first_restart.markers('PUBLISHED'),
                'after-commit cut must contain only A replay, without a new ACK or checkpoint')
        [row_a] = case.snapshot(1)
        require(row_a.mail_id == id_a and row_a.subject == case.subject('A'),
                'pre-checkpoint A did not commit with the original ACKed ID and first UID')
        first_restart.crash_smtp()
    require(case.snapshot(1) == [row_a], 'committed A changed after SIGKILL, before the final restart')
    print('PASS B/cut 2: only A committed with its first UID, unchanged after pre-checkpoint SMTP SIGKILL', flush=True)

    with case.server('smtp', 'replay', spool=True) as replay:
        require(replay.wait_markers('PUBLISHED', 2) == [(seq_a, 1), (seq_b, 0)],
                'final restart did not replay A and publish B exactly once in journal order')
        require(replay.markers('PUBLISH_START') == [(seq_a, 'journal'), (seq_b, 'journal')],
                'final restart did not load the original records from the journal')
        rows = case.snapshot(2)
        require(rows[0] == row_a and rows[1].mail_id == id_b and rows[1].subject == case.subject('B'),
                'final DB identities differ from committed A or ACKed B')
        case.check_imap(rows, ('A', 'B'), exact=True)
        require(case.snapshot(2) == rows and replay.markers('PUBLISHED') == [(seq_a, 1), (seq_b, 0)]
                and not replay.markers('ACK') and not replay.markers('BLOCKED'),
                'replay added an unexpected publication, ACK, guard or DB change')
    print('PASS B/replay: same A mail ID/UID, B published once, exact MIME, UIDNEXT +2, UIDVALIDITY unchanged, no outbox',
          flush=True)


def check_disconnect(probe):
    case = probe.new_case('disconnect')
    with case.server('smtp', 'unread-reply', spool=True, hold='before-publish') as initial:
        # Keep this peer in DATA, even when the other peer's full message reaches the journal.
        with case.send_data('incomplete', terminate_data=False):
            with case.send_data('complete'):
                [(seq, mail_id)] = initial.wait_markers('ACK')
                require(seq == 1 and mail_id > 0, 'expected one durable record for complete DATA')
                require(initial.wait_markers('BLOCKED') == [('before-publish', seq)]
                        and not initial.markers('PUBLISH_START') and not initial.markers('PUBLISHED'),
                        'publication started before the unread-reply crash cut')
                # Disconnect without getreply(). TCP may already have buffered the server's reply.
            case.snapshot(0)
            require(initial.markers('ACK') == [(seq, mail_id)], 'incomplete DATA acquired a durable record')
            initial.crash_smtp()
    case.snapshot(0)

    with case.server('smtp', 'disconnect-replay', spool=True) as replay:
        require(replay.wait_markers('PUBLISHED') == [(seq, 0)]
                and replay.markers('PUBLISH_START') == [(seq, 'journal')] and not replay.markers('ACK'),
                'restart did not publish only the original record without client resubmission')
        [row] = case.snapshot(1)
        require(row.mail_id == mail_id and row.subject == case.subject('complete'),
                'replayed identity differs or incomplete DATA was published')
        case.check_imap([row], ('complete',), exact=True)
        require(case.snapshot(1) == [row] and replay.markers('PUBLISHED') == [(seq, 0)],
                'unexpected duplicate publication during IMAP readback')
    print('PASS C/disconnect: incomplete DATA absent; complete DATA replayed once with exact MIME despite unread final reply',
          flush=True)


def check_mixed_body_coverage(case, rows, labels):
    # The legacy file is the entire ordinary body store, even after both
    # segment deliveries. Looking at the DB alone would miss shadow writes.
    legacy = Path(rows[0].body_key)
    ordinary = {path for path in (case.root / 'mail').rglob('*') if path.is_file()}
    require(ordinary == {legacy}, 'ordinary body store contains a missing legacy file or a shadow write')
    require(legacy.read_bytes() == case.accepted_mime(labels[0]), 'legacy body bytes changed')

    segment_root = case.root / 'segments'
    segments = {}
    for row, label in zip(rows[1:], labels[1:]):
        locator = re.fullmatch(r'local-segment-v1/([0-9a-f]{32})/(0|[1-9][0-9]{0,19})/'
                               r'([1-9][0-9]{0,19})/([1-9][0-9]{0,19})', row.body_key)
        require(locator is not None, f'{label}: invalid final segment locator')
        segment_id, offset, length, mail_id = locator.groups()
        offset, length, mail_id = int(offset), int(length), int(mail_id)
        expected = case.accepted_mime(label)
        require(mail_id == row.mail_id and length == len(expected), f'{label}: locator ID or length mismatch')
        path = segment_root / f'segment-{segment_id}.dat'
        segments.setdefault(path, []).append((offset, length, mail_id, expected))

    require(set(segment_root.glob('segment-*.dat')) == set(segments), 'missing or unreferenced segment files')
    for path, records in segments.items():
        # Every byte is covered by exactly one located v1 frame (32-byte
        # header plus MIME). IMAP readback also exercises the provider's CRC.
        with path.open('rb') as segment:
            for offset, length, mail_id, expected in sorted(records):
                require(segment.tell() == offset, 'segment locators leave a gap or overlap')
                header = segment.read(32)
                require(len(header) == 32 and header[:8] == b'PRLSREC1' and
                        int.from_bytes(header[8:16], 'big') == length and
                        int.from_bytes(header[16:24], 'big') == mail_id and header[28:] == bytes(4),
                        'segment frame header does not match its locator')
                require(segment.read(length) == expected, 'segment frame MIME differs from the accepted DATA')
            require(segment.read(1) == b'', 'unreferenced bytes at the end of a segment')


def check_mixed(probe):
    case = probe.new_case('mixed')
    labels = ('legacy', 'stock-segment', 'durable-segment')
    rows = []
    for count, label in enumerate(labels, 1):
        spool = label == 'durable-segment'
        with case.server('smtp', label, legacy_smtp=label == 'legacy', spool=spool) as server:
            with case.send_data(label) as smtp:
                smtp_expect(smtp.getreply(), 250, f'final DATA for {label}')
            if spool:
                [(seq, ack_id)] = server.wait_markers('ACK')
                require(seq == 1 and server.wait_markers('PUBLISHED') == [(seq, 0)] and
                        server.markers('PUBLISH_START') == [(seq, 'memory')] and not server.markers('BLOCKED'),
                        'durable arm did not checkpoint exactly one new, unblocked publication from memory')
            else:
                require(all(not server.markers(kind) for kind in MARKERS), f'{label}: stock SMTP enabled the spool')

        # Stop one SMTP child before starting the next with the same body roots.
        current = case.snapshot(count, legacy_count=1)
        row = current[-1]
        require(current[:-1] == rows and row.subject == case.subject(label) and
                min(row.mail_id, row.recipient_id, row.membership_id) > 0,
                f'{label}: unexpected new mail identity or earlier identities changed')
        if spool:
            require(row.mail_id == ack_id, 'durable ACK mail ID differs from the published DB row')
            require(all(path.is_file() and path.stat().st_size > 0 for path in
                        (case.journal / 'publish.state', case.journal / f'publish-{seq}.log')),
                    'durable arm did not leave a journal checkpoint and record')
        else:
            require(not list(case.root.glob('journal*')), f'{label}: stock SMTP created a journal')
        check_mixed_body_coverage(case, current, labels[:count])
        rows = current

    case.check_imap(rows, labels, exact=True)
    require(case.snapshot(3, legacy_count=1) == rows, 'mixed storage identities changed during IMAP readback')
    print('PASS mixed: legacy, stock segment and durable segment in one INBOX; exact locators, UIDs and MIME',
          flush=True)


@contextmanager
def isolated_probe(bin_dir, *, extra_binaries=(), pop3=False, smtp_sink=False):
    agent = agent_settings()
    for key in ('AGENT_DB', 'AGENT_TMP_ROOT', 'AGENT_PORT_BASE'):
        require(os.environ.get(key, agent[key]) == agent[key], f'{key} does not match this worktree assignment')
    scratch = Path(agent['AGENT_TMP_ROOT'])
    tmp = Path('/tmp').resolve()
    require(scratch.is_absolute() and not scratch.is_symlink() and scratch.is_dir()
            and tmp in scratch.resolve().parents and scratch.stat().st_uid == os.getuid(),
            'expected the assigned, owned, non-symlink AGENT_TMP_ROOT beneath /tmp')
    bin_dir = bin_dir.resolve()
    binaries = ('smtpsServer', 'imapsServer', *extra_binaries, *(('pop3Server',) if pop3 else ()))
    for binary in binaries:
        path = bin_dir / binary
        require(path.is_file() and os.access(path, os.X_OK), f'--bin-dir is missing executable {binary}')
    for tool in ('mysqld', 'mysql', 'htpasswd'):
        require(shutil.which(tool), f'{tool} must be on PATH')
    base = int(agent['AGENT_PORT_BASE'])
    ports = {'smtp': base + 36, 'imap': base + 37, 'mysql': base + 95}
    if pop3:
        ports['pop3'] = base + 38
    if smtp_sink:
        ports['smtp_sink'] = base + 39
    lock_flags = os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW
    with os.fdopen(os.open(scratch / '.local-segment-bench.lock', lock_flags, 0o600), 'r+') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as exc:
            raise RuntimeError('another local segment/pipeline test is active in this worktree') from exc
        for port in ports.values():
            check_port(port)
        with tempfile.TemporaryDirectory(prefix='smtp-durable-', dir=scratch) as directory:
            root = Path(directory).resolve()
            env = {key: value for key, value in os.environ.items()
                   if not key.lower().endswith('_proxy') and not key.upper().startswith(
                       ('MYSQL_', 'MARIADB_', 'PROTORELAY_MYSQL_', 'PROTORELAY_SMTP_'))}
            env.update(agent, TMPDIR=str(root), NO_PROXY='localhost,127.0.0.1')
            with private_mysql(root, agent['AGENT_DB'], ports['mysql'], env) as db:
                yield Probe(db, root, bin_dir, env, ports)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, default=WORKTREE / 'build/segment')
    parser.add_argument('--case', choices=('all', 'control', 'lock', 'recovery', 'disconnect', 'mixed'), default='all')
    args = parser.parse_args()
    with isolated_probe(args.bin_dir) as probe:
        if args.case in ('all', 'lock', 'control'):
            check_lock(probe, spool=False)
        if args.case in ('all', 'lock'):
            check_lock(probe, spool=True)
        if args.case in ('all', 'recovery'):
            check_recovery(probe)
        if args.case in ('all', 'disconnect'):
            check_disconnect(probe)
        if args.case in ('all', 'mixed'):
            check_mixed(probe)


def interrupt(_signum, _frame):
    raise KeyboardInterrupt


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (imaplib.IMAP4.error, smtplib.SMTPException, subprocess.SubprocessError):
        print('FAIL: protocol command or private child process failed or timed out', file=sys.stderr)
        sys.exit(1)
    except (KeyError, OSError, ValueError, RuntimeError) as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        sys.exit(1)
