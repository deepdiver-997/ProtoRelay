#!/usr/bin/env python3
"""Batched SMTP spool process-crash tests and paced loopback benchmark.

  python3 test/bench/smtp/smtp_durable_spool_batch_test.py [--case all|sparse|replay|rollback|blocked|prefix|backpressure|routed]
  python3 test/bench/smtp/smtp_durable_spool_batch_test.py --case routed --pop3 [--bin-dir build/segment]
  python3 test/bench/smtp/smtp_durable_spool_batch_test.py --benchmark [--rate 1500]
  python3 test/bench/smtp/smtp_durable_spool_batch_test.py --pressure --arm spool --arm stock \
      --rate 3500 --rate 12000 --lanes 128 --messages 8192

Run from the assigned worktree with segment-enabled binaries (default build/segment).
The fixture owns its MySQL process, receipt table, triggers and loopback listeners.
SIGKILL targets only SMTP, not MySQL or the machine.
"""

import argparse
from collections import Counter
from contextlib import ExitStack, closing, contextmanager
import hashlib
import imaplib
from pathlib import Path
import poplib
import re
import signal
import smtplib
import subprocess
import sys
from typing import NamedTuple

sys.dont_write_bytecode = True
from smtp_durable_spool_bench import (CLIENTS, MESSAGES, WARMUP, drive, input_window_stats, profile_stats,
                                      run_cell as run_fifo_control)
from smtp_durable_spool_test import (DURABLE_ENV, LOOPBACK, MARKERS, SENDER, WORKTREE, Case, interrupt,
                                     isolated_probe, require, smtp_expect, sql, wait_for)
from smtp_pipeline_bench import emit, paced_verification_diagnostics, run_smtp_load

RECEIPT = 'smtp_spool_publish_receipt'
RECEIPT_DDL = f'''CREATE TABLE {RECEIPT} (
    mail_id BIGINT PRIMARY KEY,
    sequence BIGINT UNSIGNED NOT NULL,
    record_hash BINARY(32) NOT NULL,
    mailbox_id BIGINT NOT NULL,
    uidvalidity INT UNSIGNED NOT NULL,
    uid INT UNSIGNED NOT NULL
) ENGINE=InnoDB;'''
BATCH_KEY = r'mailbox=(\d+) first=(\d+) count=(\d+) lane=(\d+)'
BATCH_EVENT = re.compile(r'\bSMTP_DURABLE_BATCH_(START|RESULT) ' + BATCH_KEY
                         + r'(?: status=(inserted|already_committed|retry|conflict) confirmed=(\d+))?\b')
READY = re.compile(r'\bSMTP_DURABLE_BATCH_READY recipients=(\S+) batch=(\d+) connections=(\d+)\b')
BENCH_CELLS = ((1, 1, 1), (1, 4, 1), (1, 8, 1), (4, 8, 1), (4, 8, 2), (4, 8, 4))


class Delivery(NamedTuple):
    sequence: int
    mail_id: int
    subject: str


class PublishedRow(NamedTuple):
    delivery: Delivery
    uid: int
    recipient_id: int
    link_id: int
    body_key: str
    record_hash: str


class Batch(NamedTuple):
    mailbox: int
    first: int
    count: int
    lane: int


class Result(NamedTuple):
    batch: Batch
    status: str
    confirmed: int
    other_active_mailboxes: frozenset


class Cohort:
    def __init__(self, probe, name, count=1, recipient_label=None):
        self.db = probe.db
        sql(self.db, f'DELETE FROM {RECEIPT};', label='case receipt reset')
        label = recipient_label or name
        self.primary = probe.new_case(name, recipient_label=f'{label}-0')
        self.targets = [self.primary] + [Case(probe, f'{name}-r{i}', f'{label}-{i}') for i in range(1, count)]
        self.by_id = {target.mailbox: target for target in self.targets}
        self.addresses = [target.recipient for target in self.targets]
        require(len(self.by_id) == len(set(self.addresses)) == count, 'fixture INBOXes must be distinct')

    @contextmanager
    def server(self, phase, *, batch=4, connections=1, hold=None, spool=True, profile=False, span=None,
               strict_guards=False, legacy_smtp=False, body_routing=None, expect_startup_failure=False):
        overrides = {DURABLE_ENV + 'PROFILE': '1'} if profile else {}
        if strict_guards:
            overrides['PR_FSM_STRICT_GUARDS'] = '1'
        if span is not None:
            maximum, high, low = span
            require(spool and 0 <= low < high <= maximum, 'invalid fixture-only spool backpressure limits')
            overrides.update({DURABLE_ENV + key: str(value) for key, value in
                              zip(('MAX_SPAN', 'HIGH_SPAN', 'LOW_SPAN'), span)})
        profile_args = (dict(spool=True, recipients=self.addresses, batch=batch, connections=connections, hold=hold)
                        if spool else {})
        # Case.server copies this sanitized, private probe environment at launch.
        # Restore before any warmup, load or unrelated child; never mutate os.environ.
        probe = self.primary.probe
        with ExitStack() as children:
            original = probe.env
            probe.env = dict(original, **overrides)
            try:
                server = children.enter_context(self.primary.server('smtp', phase, **profile_args,
                    legacy_smtp=legacy_smtp, body_routing=body_routing, expect_startup_failure=expect_startup_failure))
            finally:
                probe.env = original
            if spool and not expect_startup_failure:
                def ready():
                    server.alive()
                    return READY.findall(server.log.read_text(errors='replace'))

                require(wait_for(ready, 'private SMTP batch profile') ==
                        [(','.join(self.addresses), str(batch), str(connections))],
                        'SMTP did not enable the requested exact batch profile')
            yield server

    def snapshot(self, expected_counts, *, spool=True, stock_prefix=0, validate_body_key=None):
        """Verify one independent SQL snapshot; mixed cases may have a fixed stock prefix in one INBOX."""
        total = sum(expected_counts.values())
        ids = ','.join(map(str, self.by_id))
        n = len(self.by_id)
        require(not stock_prefix or (spool and n == 1 and 0 < stock_prefix <= total),
                'a mixed stock prefix requires a single spool INBOX')
        receipt_columns = ',p.sequence,HEX(p.record_hash),p.mailbox_id,p.uidvalidity,p.uid' if spool else ''
        join = 'LEFT JOIN' if stock_prefix else 'JOIN'
        receipt_join = f'{join} {RECEIPT} p ON p.mail_id=m.id ' if spool else ''
        lines = sql(self.db,
            'SET TRANSACTION ISOLATION LEVEL REPEATABLE READ; START TRANSACTION READ ONLY; '
            f'SELECT mailbox_id,uidvalidity,uidnext FROM imap_mailbox_state WHERE mailbox_id IN ({ids}); '
            'SELECT (SELECT COUNT(*) FROM mails),(SELECT COUNT(*) FROM mail_recipients),'
            '(SELECT COUNT(*) FROM mail_mailbox),(SELECT COUNT(*) FROM imap_mailbox_uid),'
            f'(SELECT COUNT(*) FROM {RECEIPT}),(SELECT COUNT(*) FROM mail_outbox),'
            '(SELECT COUNT(*) FROM attachments); '
            f'SELECT mm.mailbox_id,mm.user_id,u.uid,m.id,r.id,mm.id,m.subject,m.body_path{receipt_columns} FROM mails m '
            'JOIN mail_recipients r ON r.mail_id=m.id JOIN mail_mailbox mm ON mm.mail_id=m.id '
            'JOIN imap_mailbox_uid u ON u.mail_mailbox_id=mm.id AND u.mailbox_id=mm.mailbox_id '
            'JOIN mailboxes b ON b.id=mm.mailbox_id AND b.is_system AND b.box_type=1 '
            'JOIN users a ON a.id=b.user_id AND BINARY a.mail_address=BINARY r.recipient '
            f'{receipt_join}'
            f"WHERE BINARY r.sender='{SENDER}' AND r.status=1 AND OCTET_LENGTH(r.source_message_id)=0 "
            'AND NOT mm.is_deleted ORDER BY mm.mailbox_id,u.uid; COMMIT;', label='cohort/receipt snapshot')
        require(len(lines) == n + 1 + total, f'expected {total} exact joined cohort rows')
        states = {mailbox: (epoch, uidnext) for mailbox, epoch, uidnext in
                  (map(int, line.split('\t')) for line in lines[:n])}
        require(states == {mailbox: (target.epoch, target.first_uid + expected_counts[mailbox])
                           for mailbox, target in self.by_id.items()}, 'UIDNEXT or UIDVALIDITY differs from the cohort')
        require(tuple(map(int, lines[n].split('\t'))) == (total,) * 4 + (total - stock_prefix if spool else 0, 0, 0),
                'unexpected mails, recipients, memberships, UIDs, receipts, outbox or attachments')
        rows = {mailbox: [] for mailbox in self.by_id}
        for line in lines[n + 1:]:
            mailbox, user, uid, mail_id, recipient_id, link_id, subject, key, *receipt = line.split('\t')
            target = self.by_id[int(mailbox)]
            uid, mail_id = int(uid), int(mail_id)
            require(int(user) == target.user and mail_id > 0, 'mail does not identify the exact target INBOX user')
            seq, digest = 0, ''  # Stock does not have a journal sequence or a receipt.
            if spool:
                if len(rows[target.mailbox]) < stock_prefix:
                    require(receipt == ['NULL'] * 5, 'stock delivery unexpectedly has a spool receipt')
                else:
                    seq_str, digest, p_box, p_epoch, p_uid = receipt
                    seq = int(seq_str)
                    require((int(p_box), int(p_epoch), int(p_uid)) == (target.mailbox, target.epoch, uid),
                            'receipt does not identify the exact target INBOX UID')
                    require(re.fullmatch(r'[0-9A-F]{64}', digest) and digest != '0' * 64 and seq > 0,
                            'bad receipt digest or identity')
            if validate_body_key is None:
                require(key.startswith('local-segment-v1/') and not key.startswith('local-segment-v1/pending/')
                        and key.rsplit('/', 1)[-1] == str(mail_id), 'mail body locator is not final or has a different ID')
            else:
                validate_body_key(key, mail_id, subject)
            rows[target.mailbox].append(PublishedRow(Delivery(seq, mail_id, subject), uid,
                                                      int(recipient_id), int(link_id), key, digest))
        for mailbox, target in self.by_id.items():
            inbox = rows[mailbox]
            require([row.uid for row in inbox] == list(range(target.first_uid,
                                                            target.first_uid + expected_counts[mailbox])),
                    'INBOX has gaps or duplicate UIDs')
            if spool:
                seqs = [row.delivery.sequence for row in inbox[stock_prefix:]]
                require(seqs == sorted(set(seqs)), 'INBOX journal order is not FIFO')
        flat = [row for inbox in rows.values() for row in inbox]
        require(all(len({field(row) for row in flat}) == total for field in
                    (lambda r: r.delivery.mail_id, lambda r: r.recipient_id, lambda r: r.link_id, lambda r: r.body_key)),
                'cohort has duplicate mail, recipient, membership or body identity')
        if spool:
            sequences = {row.delivery.sequence for row in flat if row.delivery.sequence > 0}
            require(len(sequences) == total - stock_prefix, 'duplicate journal sequence')
        return rows

    def verify(self, known):
        expected = {mailbox: known.get(mailbox, []) for mailbox in self.by_id}
        rows = self.snapshot({mailbox: len(inbox) for mailbox, inbox in expected.items()})
        require({mailbox: [row.delivery for row in inbox] for mailbox, inbox in rows.items()} == expected,
                'published recipient, subject, sequence or mail ID differs from the acknowledged envelope')
        return rows


def batch_events(server, cohort, size, connections):
    """Pair SQL attempts by mailbox and the logged lane (logical slot, not connection identity)."""
    server.alive()
    active = {}
    results = []
    starts = []
    peak = 0
    # A live server can be partway through writing the last line.
    log = server.log.read_text(errors='replace').rpartition('\n')[0]
    for kind, mailbox, first, count, lane, status, confirmed in BATCH_EVENT.findall(log):
        key = Batch(int(mailbox), int(first), int(count), int(lane))
        require(key.mailbox in cohort.by_id and key.first > 0 and 1 <= key.count <= size
                and 1 <= key.lane <= connections, f'invalid SQL batch marker {key}')
        if kind == 'START':
            require(not status and key.lane not in active and key.mailbox not in
                    {other.mailbox for other in active.values()}, f'overlapping attempts on one lane/INBOX: {key}')
            active[key.lane] = key
            starts.append(key)
            peak = max(peak, len(active))
        else:
            require(status and active.pop(key.lane, None) == key, f'unpaired SQL batch result {key}')
            confirmed = int(confirmed)
            require((status == 'inserted' and confirmed == key.count)
                    or (status == 'already_committed' and 0 < confirmed <= key.count)
                    or (status in ('retry', 'conflict') and confirmed == 0),
                    f'invalid confirmation for {key}: {status} confirmed={confirmed}')
            results.append(Result(key, status, confirmed, frozenset(other.mailbox for other in active.values())))
    return starts, results, peak


def send(server, target, label, ack_count):
    with target.send_data(label) as smtp:
        smtp_expect(smtp.getreply(), 250, f'final DATA {label}')
    acks = server.wait_markers('ACK', ack_count)
    require(len(acks) == ack_count and len({mail_id for _, mail_id in acks}) == ack_count,
            'unexpected durable ACK count or duplicate mail ID')
    seq, mail_id = acks[-1]
    require(seq > 0 and mail_id > 0, 'invalid durable ACK identity')
    return Delivery(seq, mail_id, target.subject(label))


def verify_published(server, expected):
    actual = server.wait_markers('PUBLISHED', len(expected))
    require(actual == expected, f'{server.name} missing, duplicate, misordered or wrong-replay checkpoint: {actual}')


def check_sparse(probe):
    cohort = Cohort(probe, 'batch-sparse', 2)
    a, b = cohort.targets
    labels = [f'a{i}' for i in range(1, 36)]
    with cohort.server('overlap', connections=2) as server, a.hold_uid_row() as blocker:
        a_deliveries = [send(server, a, labels[0], 1)]
        wait_for(lambda: a.uid_lock_wait(blocker), 'A writer waiting on the locked INBOX UID row')
        # More than one 32-ID scan page of A is pending before B, including
        # when the sparse completion is recovered from disk after the cut.
        a_deliveries.extend(send(server, a, label, i) for i, label in enumerate(labels[1:-1], 2))
        b1 = send(server, b, 'b1', len(a_deliveries) + 1)
        a_deliveries.append(send(server, a, labels[-1], len(a_deliveries) + 2))
        require(a_deliveries[-2].sequence < b1.sequence < a_deliveries[-1].sequence,
                'B is not between A records in the journal')
        verify_published(server, [(b1.sequence, 0)])
        wait_for(lambda: a.uid_lock_wait(blocker), 'A writer still waiting after B checkpointed')
        _, results, peak = batch_events(server, cohort, 4, 2)
        require(peak == 2 and any(r.batch.mailbox == b.mailbox and r.batch.first == b1.sequence
                                  and r.status == 'inserted' and a.mailbox in r.other_active_mailboxes
                                  for r in results), 'B did not commit in a different publication slot while A was active')
        b_before = cohort.verify({b.mailbox: [b1]})[b.mailbox]
        server.crash_smtp()  # A's real InnoDB blocker is not released until after the kill.

    require(cohort.verify({b.mailbox: [b1]})[b.mailbox] == b_before,
            'after SIGKILL, before restart: B changed or A reached SQL publication')
    with cohort.server('sparse-restart', connections=2) as replay:
        a_checkpoints = [(item.sequence, 0) for item in a_deliveries]
        verify_published(replay, a_checkpoints)
        known = {a.mailbox: a_deliveries, b.mailbox: [b1]}
        require(cohort.verify(known)[b.mailbox] == b_before and not replay.markers('ACK'),
                'restart changed the previously checkpointed B data or synthesized an ACK')
        # Advance B too: a lost sparse bit could try B later, so drain through a
        # new B record that cannot pass B1 if B1 were still pending for SQL.
        b2 = send(replay, b, 'b2', 1)
        require(b2.sequence > a_deliveries[-1].sequence, 'restart reused a journal sequence')
        verify_published(replay, a_checkpoints + [(b2.sequence, 0)])
        starts, results, _ = batch_events(replay, cohort, 4, 2)
        attempts = replay.markers('PUBLISH_START')
        require(attempts == [(item.sequence, 'journal') for item in a_deliveries] + [(b2.sequence, 'memory')]
                and all(batch.first == b2.sequence and batch.count == 1 for batch in starts
                        if batch.mailbox == b.mailbox)
                and [r.batch.first for r in results if r.batch.mailbox == b.mailbox] == [b2.sequence],
                'sparse checkpoint was lost: unexpected B SQL attempt or A journal order')
        known[b.mailbox].append(b2)
        rows = cohort.verify(known)
        require(rows[b.mailbox][:1] == b_before, 'new B record changed checkpointed B identity')
        # Both inboxes' bodies were written under the primary case's segment root.
        with a.server('imap', 'verify'):
            a.check_imap_inbox(rows[a.mailbox], labels, exact=True)
            b.check_imap_inbox(rows[b.mailbox], ('b1', 'b2'), exact=True)
    print('PASS sparse: B survives SIGKILL without reattempt, A replays FIFO, both INBOXes have exact MIME', flush=True)


def check_blocked(probe):
    cohort = Cohort(probe, 'batch-blocked')
    target = cohort.primary
    with cohort.server('one-slot', connections=1) as server:
        with target.hold_uid_row() as blocker:
            first = send(server, target, 'first', 1)
            wait_for(lambda: target.uid_lock_wait(blocker), 'single SQL slot waiting on the locked INBOX UID row')
            second = send(server, target, 'while-blocked', 2)
            require(second.sequence > first.sequence and target.uid_lock_wait(blocker),
                    'second DATA 250 did not arrive while the sole SQL slot was blocked')
            require(not server.markers('PUBLISHED'), 'publication checkpoint advanced while SQL was blocked')
            cohort.verify({})
        deliveries = [first, second]
        verify_published(server, [(d.sequence, 0) for d in deliveries])
        cohort.verify({target.mailbox: deliveries})
    print('PASS blocked: final DATA 250 while the sole publication slot waits on MySQL', flush=True)


def stored_bytes(root, directories):
    # The refusal test stages only a few tiny frames; hash contents as well as
    # paths to catch appends and rewrites of already existing files.
    return {path.relative_to(root): hashlib.sha256(path.read_bytes()).digest()
            for dirname in directories for path in (root / dirname).rglob('*') if path.is_file()}


def check_backpressure(probe):
    cohort = Cohort(probe, 'batch-backpressure')
    target = cohort.primary
    maximum, high, low = 8, 4, 2
    labels = [f'staged{i}' for i in range(1, high + 1)]
    with cohort.server('backpressure', batch=1, span=(maximum, high, low), strict_guards=True) as server:
        with target.hold_uid_row() as blocker:
            staged = [send(server, target, labels[0], 1)]
            wait_for(lambda: target.uid_lock_wait(blocker), 'publication waiting on the locked INBOX UID row')
            staged.extend(send(server, target, label, i) for i, label in enumerate(labels[1:], 2))
            require([d.sequence for d in staged] == list(range(1, high + 1)), 'did not accept exactly HIGH contiguous records')
            before_db = cohort.verify({})
            acked = [(d.sequence, d.mail_id) for d in staged]
            journal_dirs = ('journal-batch',)
            body_dirs = ('segments', 'mail', 'attachments')
            journal = stored_bytes(target.root, journal_dirs)
            bodies = stored_bytes(target.root, body_dirs)
            require(journal and bodies, 'no staged journal or body bytes to compare')
            with smtplib.SMTP(LOOPBACK, probe.ports['smtp'], local_hostname='probe.test', timeout=10) as smtp:
                smtp_expect(smtp.ehlo(), 250, 'EHLO before early refusal')
                smtp_expect(smtp.mail(SENDER), 250, 'MAIL FROM before early refusal')
                smtp_expect(smtp.rcpt(target.recipient), 250, 'RCPT TO before early refusal')
                # Don't send MIME bytes. The server must refuse the DATA
                # command itself, before a 354 or any new local persistence.
                smtp_expect(smtp.docmd('DATA'), 451, 'DATA command at spool high water')
                require(stored_bytes(target.root, journal_dirs) == journal, 'early 451 changed the durable journal')
                require(stored_bytes(target.root, body_dirs) == bodies, 'early 451 changed local body storage')
                require(cohort.verify({}) == before_db and server.markers('ACK') == acked
                        and not server.markers('PUBLISHED') and target.uid_lock_wait(blocker),
                        'early 451 changed DB, acceptance or checkpoints while the writer was blocked')
        checkpoints = [(d.sequence, 0) for d in staged]
        verify_published(server, checkpoints)
        before = cohort.verify({target.mailbox: staged})[target.mailbox]
        resumed = send(server, target, 'resumed', high + 1)
        require(resumed.sequence == high + 1, 'early refusal consumed a durable sequence')
        verify_published(server, checkpoints + [(resumed.sequence, 0)])
        pressure = re.findall(r'\bSMTP_DURABLE_PRESSURE high=([01]) span=(\d+)\b', server.log.read_text(errors='replace'))
        require(pressure == [('1', str(high)), ('0', str(low))], 'spool did not switch at exact high/low water')
        rows = cohort.verify({target.mailbox: staged + [resumed]})[target.mailbox]
        require(rows[:high] == before, 'resuming mutated the earlier receipts, IDs or UIDs')
        target.check_imap(rows, labels + ['resumed'])
    print('PASS backpressure: exact high water, pre-354 451 without journal/body/DB changes, resumes after UID lock release',
          flush=True)


def seed(cohort):
    target = cohort.primary
    with cohort.server('seed', hold='before-publish') as server:
        deliveries = [send(server, target, f'seed{i}', i) for i in range(1, 5)]
        require(server.wait_markers('BLOCKED') == [('before-publish', deliveries[0].sequence)],
                'before-publish guard did not pin the first journal record')
        require([d.sequence for d in deliveries] == list(range(1, 5)) and not server.markers('PUBLISHED'),
                'seeding did not leave four contiguous, unpublished ACKed records')
        cohort.verify({})
        server.crash_smtp()
    cohort.verify({})  # No committed rows or receipts while SMTP is down.
    return deliveries


def check_replay(probe):
    cohort = Cohort(probe, 'batch-replay')
    deliveries = seed(cohort)
    target = cohort.primary
    known = {target.mailbox: deliveries}
    seqs = [d.sequence for d in deliveries]
    with cohort.server('commit-cut', hold='after-commit') as cut:
        require(cut.wait_markers('BLOCKED') == [('after-commit', seqs[0])] and not cut.markers('PUBLISHED'),
                'after-commit cut must precede any checkpoint for the batch')
        starts, _, _ = batch_events(cut, cohort, 4, 1)
        require(starts == [Batch(target.mailbox, seqs[0], 4, 1)] and
                cut.markers('PUBLISH_START') == [(seq, 'journal') for seq in seqs] and not cut.markers('ACK'),
                'after-commit cut did not cover one four-record journal SQL attempt')
        before = cohort.verify(known)
        cut.crash_smtp()

    require(cohort.verify(known) == before, 'committed batch changed after SIGKILL, before restart')
    with cohort.server('receipt-replay') as replay:
        verify_published(replay, [(seq, 1) for seq in seqs])
        starts, results, _ = batch_events(replay, cohort, 4, 1)
        require(starts == [Batch(target.mailbox, seqs[0], 4, 1)] and
                [(r.status, r.confirmed) for r in results] == [('already_committed', 4)] and
                replay.markers('PUBLISH_START') == [(seq, 'journal') for seq in seqs] and not replay.markers('ACK'),
                'replay did not classify the four original receipts as already committed')
        rows = cohort.verify(known)
        require(rows == before, 'receipt replay duplicated UIDs or changed a committed row/receipt')
        target.check_imap(rows[target.mailbox], [f'seed{i}' for i in range(1, 5)], exact=True)
        require(cohort.verify(known) == before, 'IMAP readback changed the committed batch')
    print('PASS replay: four records commit before checkpoint, replay preserves receipts, UIDs and exact MIME', flush=True)


def check_prefix(probe):
    cohort = Cohort(probe, 'batch-prefix')
    deliveries = seed(cohort)
    mailbox = cohort.primary.mailbox
    seqs = [d.sequence for d in deliveries]
    first, second = seqs[:2]
    with cohort.server('prefix-cut', batch=1, hold='after-commit') as cut:
        require(cut.wait_markers('BLOCKED') == [('after-commit', first)] and not cut.markers('PUBLISHED'),
                'prefix cut must commit one record before its checkpoint')
        starts, results, _ = batch_events(cut, cohort, 1, 1)
        require(starts == [Batch(mailbox, first, 1, 1)]
                and [(r.status, r.confirmed) for r in results] == [('inserted', 1)]
                and cut.markers('PUBLISH_START') == [(first, 'journal')] and not cut.markers('ACK'),
                'prefix cut did not commit exactly the first journal record')
        before = cohort.verify({mailbox: deliveries[:1]})[mailbox]
        cut.crash_smtp()

    with cohort.server('prefix-replay', batch=4) as replay:
        verify_published(replay, [(first, 1)] + [(seq, 0) for seq in seqs[1:]])
        starts, results, _ = batch_events(replay, cohort, 4, 1)
        require(starts == [Batch(mailbox, first, 4, 1), Batch(mailbox, second, 3, 1)]
                and [(r.status, r.confirmed) for r in results] == [('already_committed', 1), ('inserted', 3)]
                and replay.markers('PUBLISH_START') == [(seq, 'journal') for seq in seqs + seqs[1:]]
                and not replay.markers('ACK'), 'restart did not prove the existing prefix before inserting the suffix')
        require(cohort.verify({mailbox: deliveries})[mailbox][:1] == before,
                'prefix recovery changed the committed mail, UID or receipt')
    print('PASS prefix: one existing receipt confirmed before the remaining three are inserted', flush=True)


def check_routed_pop3(target, rows, labels, routing):
    with target.server('pop3', 'verify', body_routing=routing), closing(
            poplib.POP3(LOOPBACK, target.probe.ports['pop3'], timeout=6)) as pop:
        pop.user(target.recipient)
        pop.pass_(target.probe.imap_password)
        require(pop.stat()[0] == len(rows), 'POP3 INBOX has the wrong number of messages')
        _, uidls, _ = pop.uidl()
        entries = [tuple(map(int, line.split())) for line in uidls]
        expected = {row.delivery.mail_id: target.accepted_mime(label) for row, label in zip(rows, labels)}
        require(len(entries) == len(rows) and [n for n, _ in entries] == list(range(1, len(rows) + 1))
                and {mail_id for _, mail_id in entries} == expected.keys(),
                'POP3 UIDL did not enumerate exactly the published mail IDs')
        for number, mail_id in entries:
            _, lines, _ = pop.retr(number)
            # poplib removes transport CRLF and reverses dot-stuffing. Compare
            # every logical line, including the empty header/body separator.
            require(lines == expected[mail_id].split(b'\r\n'), f'POP3 RETR differs for mail {mail_id}')
        pop.quit()


def check_routed(probe):
    cohort = Cohort(probe, 'batch-routed')
    target = cohort.primary
    files, segments = 'routed-files', 'routed-segments'
    marker_name = '.protorelay-store-id'
    sources = []
    for store, kind in ((files, 'local_file'), (segments, 'local_segment')):
        path = target.root / store
        path.mkdir()
        (path / marker_name).write_bytes(f'{store}\n'.encode('ascii'))
        sources.append(dict(id=store, kind=kind, root=str(path)))
    file_active = dict(sources=sources, smtp_write_source=files)
    segment_active = dict(sources=sources, smtp_write_source=segments)
    segment_only = dict(sources=sources[1:], smtp_write_source=segments)

    stock_labels = ['history', 'stock-file', 'stock-segment']
    staged_labels = ['pending-a', 'pending-b']
    labels = stock_labels + staged_labels + ['new-segment']
    by_subject = {target.subject(label): label for label in labels}

    def check_key(key, mail_id, subject):
        require(subject in by_subject, 'unexpected subject in the routed INBOX')
        label = by_subject[subject]
        if label == 'history':
            valid = key == str(target.root / 'mail' / str(mail_id))
        elif label in staged_labels or label == 'stock-file':
            valid = re.fullmatch(rf'mail-store-v1/{files}/file-v1/{mail_id}/[0-9a-f]{{32}}', key)
        else:
            length = len(target.accepted_mime(label))
            valid = re.fullmatch(rf'mail-store-v1/{segments}/local-segment-v1/[0-9a-f]{{32}}/'
                                 rf'(?:0|[1-9][0-9]*)/{length}/{mail_id}', key)
        require(valid, f'{label}: body key is not final, names the wrong store or embeds the wrong mail ID')

    def snapshot(expected_labels, deliveries=()):
        rows = cohort.snapshot({target.mailbox: len(expected_labels)}, spool=bool(deliveries),
                               stock_prefix=len(stock_labels) if deliveries else 0,
                               validate_body_key=check_key)[target.mailbox]
        require([row.delivery.subject for row in rows] == [target.subject(label) for label in expected_labels]
                and (not deliveries or [row.delivery for row in rows[len(stock_labels):]] == list(deliveries)),
                'routed SQL rows do not match the original SMTP subjects or durable ACK identities')
        return rows

    def check_files():
        actual = Counter(path.read_bytes() for path in (target.root / files).rglob('*')
                         if path.is_file() and path.name != marker_name)
        require(actual == Counter(target.accepted_mime(label) for label in ['stock-file', *staged_labels]),
                'routing lost, changed or duplicated an acknowledged small-file body')

    stock = []
    for index, (label, routing) in enumerate(zip(stock_labels, (None, file_active, segment_active)), 1):
        with cohort.server(label, spool=False, legacy_smtp=routing is None, body_routing=routing) as server:
            with target.send_data(label) as smtp:
                smtp_expect(smtp.getreply(), 250, f'final stock DATA {label}')
            verify_stock_log(server)
        current = snapshot(stock_labels[:index])
        require(current[:-1] == stock and not list(target.root.glob('journal*')),
                'stock SMTP changed earlier SQL rows or created a spool journal')
        stock = current

    with cohort.server('ack-cut', hold='before-publish', body_routing=file_active) as initial:
        staged = [send(initial, target, label, i) for i, label in enumerate(staged_labels, 1)]
        first, second = (item.sequence for item in staged)
        require((first, second) == (1, 2) and initial.wait_markers('BLOCKED') == [('before-publish', first)]
                and not initial.markers('PUBLISHED') and not initial.markers('PUBLISH_START')
                and snapshot(stock_labels) == stock, 'before-publish cut did not leave exactly two unpublished ACKs')
        check_files()
        initial.crash_smtp()

    journal_dirs = (target.routed_journal.relative_to(target.root),)
    body_dirs = ('mail', 'attachments', 'segments', files, segments)
    journal = stored_bytes(target.root, journal_dirs)
    bodies = stored_bytes(target.root, body_dirs)
    require(journal and not (target.root / 'journal-batch').exists(), 'ACKs did not use the separate routed journal')

    def reject_resume(phase, routing, reason):
        with cohort.server(phase, body_routing=routing, expect_startup_failure=True) as rejected:
            verify_stock_log(rejected)  # No durable readiness, ACK, SQL attempt or checkpoint.
            require(reason in rejected.log.read_text(errors='replace'), f'{phase}: wrong startup rejection')
        require(snapshot(stock_labels) == stock, f'{phase}: refused resume advanced SQL publication or UIDs')

    reject_resume('missing-retained-source', segment_only, 'invalid SMTP spool record')
    require(stored_bytes(target.root, journal_dirs) == journal and stored_bytes(target.root, body_dirs) == bodies,
            'resume without the retained source changed journal or body files')
    marker = target.root / files / marker_name
    marker.write_bytes(b'wrong-store-id\n')
    try:
        reject_resume('wrong-marker', segment_active, f'mismatched storage.body_routing marker for source {files}')
    finally:
        marker.write_bytes(f'{files}\n'.encode('ascii'))
    require(stored_bytes(target.root, journal_dirs) == journal and stored_bytes(target.root, body_dirs) == bodies,
            'resume with a wrong marker changed journal or body files')

    with cohort.server('mixed-cut', hold='before-publish', body_routing=segment_active) as mixed:
        # Stage a new segment behind both old file records in the same journal.
        fresh = send(mixed, target, labels[-1], 1)
        require(fresh.sequence == second + 1 and mixed.wait_markers('BLOCKED') == [('before-publish', first)]
                and not mixed.markers('PUBLISH_START') and not mixed.markers('PUBLISHED')
                and snapshot(stock_labels) == stock, 'segment ACK did not extend the unpublished file journal')
        mixed.crash_smtp()

    with cohort.server('receipt-cut', batch=1, hold='after-commit', body_routing=segment_active) as cut:
        require(cut.wait_markers('BLOCKED') == [('after-commit', first)] and not cut.markers('PUBLISHED')
                and cut.markers('PUBLISH_START') == [(first, 'journal')] and not cut.markers('ACK'),
                'the segment-active restart did not commit the first old file before the checkpoint')
        before = snapshot(stock_labels + staged_labels[:1], staged[:1])
        require(before[:-1] == stock, 'pending publication changed stock rows')
        cut.crash_smtp()

    with cohort.server('routed-replay', body_routing=segment_active) as replay:
        third = fresh.sequence
        verify_published(replay, [(first, 1), (second, 0), (third, 0)])
        require(replay.markers('PUBLISH_START') == [(seq, 'journal') for seq in (first, second, third, second, third)]
                and not replay.markers('ACK'), 'restart did not read the original receipt and mixed suffix from the journal')
        starts, results, _ = batch_events(replay, cohort, 4, 1)
        require(starts == [Batch(target.mailbox, first, 3, 1), Batch(target.mailbox, second, 2, 1)]
                and [(r.status, r.confirmed) for r in results] == [('already_committed', 1), ('inserted', 2)],
                'routed batch did not confirm the receipt then publish the file and segment together')
        final = snapshot(labels, staged + [fresh])
        require(final[:len(before)] == before, 'mixed replay changed stock or previously committed row identity')

        # SMTP is idle but still owns the segment writer lock. The readers must
        # open that source read-only even with smtp_write_source in their config.
        target.check_imap(final, labels, exact=True, body_routing=segment_active)
        if 'pop3' in probe.ports:
            check_routed_pop3(target, final, labels, segment_active)
        require(snapshot(labels, staged + [fresh]) == final, 'mixed INBOX readback changed the publication identities')

    check_files()
    legacy = Path(final[0].body_key)
    require({path for path in legacy.parent.rglob('*') if path.is_file()} == {legacy}
            and legacy.read_bytes() == target.accepted_mime(labels[0])
            and not stored_bytes(target.root, ('segments', 'attachments')),
            'routed SMTP changed the legacy body or wrote shadow legacy files')
    reader = 'IMAP and POP3' if 'pop3' in probe.ports else 'IMAP'
    print(f'PASS routed: legacy and routed stock, fail-closed resume, old file replay, new segment, exact {reader}',
          flush=True)


def signal_count(db):
    return int(sql(db, 'SELECT COALESCE(SUM(SUM_ERROR_RAISED),0) '
                       'FROM performance_schema.events_errors_summary_by_account_by_error '
                       "WHERE USER='durable_fixture' AND ERROR_NUMBER=1644;", label='injected SQL error count')[0])


def check_rollback(probe):
    cohort = Cohort(probe, 'batch-rollback')
    deliveries = seed(cohort)
    target = cohort.primary
    known = {target.mailbox: deliveries}
    first, second = deliveries[:2]
    trigger = 'durable_batch_fixture_rollback'
    # Fail on the second known mail only, after the ordinary UID trigger ran.
    # uidnext=3 here proves the first and second UID allocations both happened
    # inside this transaction. A different state is a conflict, not our retry.
    sql(cohort.db, f'''DELIMITER //
CREATE TRIGGER {trigger} AFTER INSERT ON mail_mailbox FOR EACH ROW
FOLLOWS after_mail_mailbox_insert_imap_uid32
BEGIN
  IF NEW.mailbox_id = {target.mailbox} AND NEW.mail_id = {second.mail_id} THEN
    IF NOT EXISTS (SELECT 1 FROM imap_mailbox_state WHERE mailbox_id = NEW.mailbox_id
                    AND uidnext = {target.first_uid + 2}) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'batch fixture reached wrong UIDNEXT';
    END IF;
    SIGNAL SQLSTATE '40001' SET MYSQL_ERRNO = 1644, MESSAGE_TEXT = 'batch fixture mid-transaction retry';
  END IF;
END //
DELIMITER ;
''', label='fixture-only rollback trigger installation')
    key = Batch(target.mailbox, first.sequence, 4, 1)
    try:
        raised = signal_count(cohort.db)
        with cohort.server('sql-failure') as failed:
            def retried():
                _, results, _ = batch_events(failed, cohort, 4, 1)
                if not results:
                    return None
                require(all((r.batch, r.status, r.confirmed) == (key, 'retry', 0) for r in results),
                        'injected failure did not roll back a four-record attempt as a retry')
                return results

            wait_for(retried, 'four-record transaction rolled back by the second-record trigger')
            require(signal_count(cohort.db) > raised and not failed.markers('PUBLISHED') and not failed.markers('ACK'),
                    'trigger was not reached, or failure checkpointed an uncommitted record')
            cohort.verify({})
            failed.crash_smtp()
        cohort.verify({})
    finally:
        sql(cohort.db, f'DROP TRIGGER {trigger};', label='fixture-only rollback trigger cleanup')
    with cohort.server('rollback-recovery') as recovered:
        verify_published(recovered, [(d.sequence, 0) for d in deliveries])
        starts, results, _ = batch_events(recovered, cohort, 4, 1)
        require(starts == [key] and [(r.status, r.confirmed) for r in results] == [('inserted', 4)],
                'rolled-back records did not commit together after removing the fault')
        cohort.verify(known)
    print('PASS rollback: injected second-record trigger rolls back all rows, receipts and UID advancement', flush=True)


def writer_commands(db):
    # This independent MySQL counter includes explicit commands by any SMTP
    # pool session on the fixture account, not just the dedicated batch writers.
    row = sql(db, "SELECT COALESCE(SUM(IF(EVENT_NAME='statement/sql/commit',COUNT_STAR,0)),0),"
                  "COALESCE(SUM(IF(EVENT_NAME='statement/sql/rollback',COUNT_STAR,0)),0) "
                  "FROM performance_schema.events_statements_summary_by_account_by_event_name "
                  "WHERE USER='durable_fixture' AND EVENT_NAME IN ('statement/sql/commit','statement/sql/rollback');",
              label='writer transaction commands')[0]
    return tuple(map(int, row.split('\t')))


def benchmark_log(server, cohort, rows, size, connections, count):
    total = WARMUP + count
    acks = server.markers('ACK')
    require(acks == sorted((row.delivery.sequence, row.delivery.mail_id) for inbox in rows.values() for row in inbox)
            and [seq for seq, _ in acks] == list(range(1, total + 1)), 'ACK identities differ from the exact SQL receipts')
    raw = server.log.read_text(errors='replace')
    pending = set()
    peak_backlog = 0
    published = set()
    for marker in re.finditer(r'\bSMTP_DURABLE_(ACK|PUBLISHED) seq=(\d+)', raw):
        kind, seq = marker[1], int(marker[2])
        if kind == 'ACK':
            require(seq not in pending and seq not in published, 'duplicate ACK marker')
            pending.add(seq)
            if seq > WARMUP:
                peak_backlog = max(peak_backlog, len(pending))
        else:
            require(seq in pending, 'checkpoint marker before ACK or duplicate checkpoint')
            pending.remove(seq)
            published.add(seq)
    require(not pending and len(published) == total and not MARKERS['BLOCKED'].search(raw)
            and all(replayed == '0' for _, replayed in MARKERS['PUBLISHED'].findall(raw)),
            'durable checkpoints did not match the live ACKs')
    attempts = server.markers('PUBLISH_START')
    require({seq for seq, _ in attempts} == set(published), 'SQL publish attempts differ from the ACKed cohort')
    starts, results, peak = batch_events(server, cohort, size, connections)
    require(len(starts) == len(results) and all(r.status != 'conflict' for r in results),
            'benchmark has incomplete or conflicting SQL attempts')
    confirmed = Counter()
    for result in results:
        mailbox, first, count, _ = result.batch
        pos = confirmed[mailbox]
        actual = rows[mailbox][pos:pos + count]
        require(len(actual) == count and actual[0].delivery.sequence == first
                and (first <= WARMUP) == (actual[-1].delivery.sequence <= WARMUP),
                'SQL attempt does not match a FIFO group of exact INBOX receipt sequences')
        confirmed[mailbox] += result.confirmed
    require(confirmed == {mailbox: len(inbox) for mailbox, inbox in rows.items()},
            'SQL results did not confirm the expected records in each INBOX')
    measured = [result for result in results if result.batch.first > WARMUP]
    return dict(attempts=len(measured), outcomes=Counter(result.status for result in measured),
                inserted_sizes=Counter(result.batch.count for result in measured if result.status == 'inserted'),
                attempts_by_lane=Counter(result.batch.lane for result in measured), peak_in_flight_lanes=peak,
                results_overlapping_other_inboxes=sum(bool(r.other_active_mailboxes) for r in measured),
                sources=Counter(source for seq, source in attempts if seq > WARMUP),
                peak_ack_minus_checkpoint_markers=peak_backlog)


def verify_stock_log(server):
    raw = server.log.read_text(errors='replace')
    require(not re.search(r'\bSMTP_DURABLE_(?:READY|BATCH_)', raw)
            and not any(pattern.search(raw) for pattern in MARKERS.values()),
            'stock arm unexpectedly enabled the durable spool')


def inbox_summary(cohort, rows, warm_rows, spool):
    per_inbox = {}
    for mailbox, inbox in rows.items():
        # Reused-session subject projection is not the MIME wire fixture.
        warm_count = len(warm_rows[mailbox])
        require(inbox[:warm_count] == warm_rows[mailbox], 'warmup identities changed')
        measured = inbox[warm_count:]
        target = cohort.by_id[mailbox]
        result = dict(mailbox_id=mailbox, uidvalidity=target.epoch, mails=len(measured),
                      first_uid=measured[0].uid, last_uid=measured[-1].uid)
        digest = hashlib.sha256()
        if spool:
            for row in measured:
                digest.update(f'{row.delivery.sequence},{row.delivery.mail_id},{row.uid},{row.record_hash}\n'.encode())
            result['seq_id_uid_receipt_sha256'] = digest.hexdigest()
        else:
            for row in measured:
                digest.update(f'{row.delivery.mail_id},{row.uid},{row.recipient_id},{row.link_id},{row.body_key}\n'.encode())
            result['id_uid_recipient_link_body_sha256'] = digest.hexdigest()
        per_inbox[target.recipient] = result
    return per_inbox


def run_cell(probe, cell, cell_id, *, profile=False, profile_system=False):
    spool = cell['arm'] != 'stock'
    inboxes, size, connections = (cell[key] for key in ('inboxes', 'batch', 'connections'))
    rate, clients, count = (cell[key] for key in ('rate', 'clients', 'messages'))
    total = WARMUP + count
    # Identical recipient strings, rotation and segment settings in all spread cells.
    cohort = Cohort(probe, f'cell-{cell_id}-{cell["arm"]}', inboxes,
                    recipient_label=f'batch-bench-{cell["distribution"]}')
    with cohort.server('measure', batch=size, connections=connections, spool=spool, profile=profile) as server:
        warm = run_smtp_load(probe.bin_dir / 'smtp_client', probe.ports['smtp'], cohort.primary.root, probe.env,
                             1, WARMUP, SENDER, cohort.addresses)
        require(warm['ok'] == WARMUP, 'warmup DATA 250 count differs')
        if spool:
            server.wait_markers('PUBLISHED', WARMUP)
        warm_rows = cohort.snapshot(dict.fromkeys(cohort.by_id, WARMUP // inboxes), spool=spool)
        before = writer_commands(cohort.db)
        smtp, publication = drive(cohort.primary, server, WARMUP, count, rate, clients,
                                  targets=cohort.targets, profile_system=profile_system)
        with paced_verification_diagnostics(smtp):
            paced = smtp['paced']
            require(smtp['ok'] == paced['accepted'] == count, 'measured DATA 250s did not reconcile')
            if spool:
                server.wait_markers('PUBLISHED', total)
            after = writer_commands(cohort.db)
            rows = cohort.snapshot(dict.fromkeys(cohort.by_id, total // inboxes), spool=spool)
            checkpoint = benchmark_log(server, cohort, rows, size, connections, count) if spool else None
            if not spool:
                verify_stock_log(server)
            commits, rollbacks = (end - start for start, end in zip(before, after))
            require(commits >= (checkpoint['outcomes']['inserted'] if spool else 0) and rollbacks >= 0,
                    'MySQL writer account counters are inconsistent with observed commits')
            per_inbox = inbox_summary(cohort, rows, warm_rows, spool)
    profiling = {}
    if profile:
        parsed = profile_stats(server.log.read_text(errors='replace'), publication['phases'])
        profiling = dict(profile=parsed, profile_system=profile_system)
    emit(event='cell', **cell, warmup=WARMUP, committed=count, receipts=count if spool else 0, verified=count,
         smtp_250_s=paced['ack_msg_s'],
         sql_visible_10pct_to_90pct_crossing_s=publication['visible_10pct_to_90pct_crossing_msg_s'],
         sql_visible_10_to_90_s=publication['visible_10pct_to_90pct_crossing_msg_s'],  # Legacy alias.
         sql_visible_to_full_msg_s=round(count * 1000 / publication['time_to_full_observed_ms'], 2),
         mysql_writer_commands=dict(commit=commits, rollback=rollbacks), smtp=smtp, publication=publication,
         spool=checkpoint, per_inbox=per_inbox, **profiling, **input_window_stats(paced, count))


def cells_for_rate(args, rate):
    settings = dict(rate=rate, clients=args.lanes, messages=args.messages)
    if args.pressure:
        for arm in args.arm or ('spool',):
            batch, connections = (8, 2) if arm == 'spool' else (None, None)
            yield dict(**settings, arm=arm, distribution='spread', inboxes=4, batch=batch, connections=connections)
        return
    if not args.spread_only:
        yield dict(**settings, arm='spool', distribution='hot', inboxes=1, batch=None, connections=None)
    for inboxes, batch, connections in (BENCH_CELLS[::-1] if args.reverse else BENCH_CELLS):
        if args.spread_only and inboxes == 1:
            continue
        distribution = 'hot' if inboxes == 1 else 'spread'
        yield dict(**settings, arm=f'{distribution}-b{batch}-c{connections}', distribution=distribution,
                   inboxes=inboxes, batch=batch, connections=connections)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, default=WORKTREE / 'build/segment')
    checks = dict(sparse=check_sparse, replay=check_replay, rollback=check_rollback,
                  blocked=check_blocked, prefix=check_prefix, backpressure=check_backpressure, routed=check_routed)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--case', choices=('all', *checks))
    modes.add_argument('--benchmark', action='store_true', help='matched batch matrix, including the hot FIFO control')
    modes.add_argument('--pressure', action='store_true', help='single B8 C2 spool profile over four distinct INBOXes')
    parser.add_argument('--pop3', action='store_true', help='also verify routed bodies with standalone pop3Server RETR')
    parser.add_argument('--arm', choices=('spool', 'stock'), action='append',
                        help='pressure arm, repeatable (default: spool; stock uses after_persist)')
    parser.add_argument('--profile', action='store_true', help='opt-in SMTP durable profile windows in pressure mode')
    parser.add_argument('--profile-system', action='store_true',
                        help='also sample SMTP/MySQL process CPU and private MySQL InnoDB lock deltas')
    parser.add_argument('--rate', type=int, action='append',
                        help='offered DATA rate, 64–12000/s, repeatable (default: 1500)')
    parser.add_argument('--lanes', type=int, choices=(64, 128), help='SMTP client lanes (default: 64)')
    parser.add_argument('--messages', type=int, choices=(4096, 8192, 32768),
                        help='counted messages per cell (default: 4096; opt in to 32768 explicitly)')
    parser.add_argument('--spread-only', action='store_true', help='only the three matched four-INBOX connection cells')
    parser.add_argument('--reverse', action='store_true', help='run the four-INBOX connection cells in reverse order')
    args = parser.parse_args()
    load_mode = args.benchmark or args.pressure
    if args.pop3 and (load_mode or args.case not in (None, 'all', 'routed')):
        parser.error('--pop3 requires the routed case')
    if args.arm and not args.pressure:
        parser.error('--arm requires --pressure')
    if args.profile and not args.pressure:
        parser.error('--profile requires --pressure')
    if args.profile_system and not args.profile:
        parser.error('--profile-system requires --profile')
    if args.spread_only and not args.benchmark:
        parser.error('--spread-only requires --benchmark')
    if args.reverse and not args.spread_only:
        parser.error('--reverse requires --spread-only')
    if not load_mode and any(value is not None for value in (args.rate, args.lanes, args.messages)):
        parser.error('--rate, --lanes and --messages require --benchmark or --pressure')
    args.lanes = args.lanes or CLIENTS
    args.messages = args.messages or MESSAGES
    rates = args.rate or [1500]
    for rate in rates:
        if not 64 <= rate <= 12000:
            parser.error('--rate must be between 64 and 12000')
        if args.messages > 60 * rate:
            parser.error(f'--messages {args.messages} at --rate {rate} exceeds the 60-second arrival window')
    with isolated_probe(args.bin_dir, extra_binaries=('smtp_client',) if load_mode else (), pop3=args.pop3) as probe:
        # isolated_probe already proved this MySQL's datadir, port, and bind address.
        sql(probe.db, RECEIPT_DDL, label='private SQL publication receipt setup')
        if load_mode:
            failed = False
            for cell_id, cell in enumerate((cell for rate in rates for cell in cells_for_rate(args, rate)), 1):
                cell['cell_id'] = cell_id
                emit(event='start', **cell)
                try:
                    if cell['distribution'] == 'hot' and cell['batch'] is None:
                        run_fifo_control(probe, 'spool', cell['rate'], args.messages, cell_id, pilot=False,
                                         clients=args.lanes)
                    else:
                        run_cell(probe, cell, cell_id, profile=args.profile, profile_system=args.profile_system)
                except (KeyError, OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
                    # No retries of partial or rejected SMTP loads. Resume only with a fresh fixture for the next cell.
                    failed = True
                    emit(event='invalid', **cell, verified=0, reason=str(exc))
            return int(failed)
        for name, check in checks.items():
            if args.case in (None, 'all', name):
                check(probe)
    return 0


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except (imaplib.IMAP4.error, poplib.error_proto, smtplib.SMTPException, subprocess.SubprocessError):
        print('FAIL: private protocol command or child process failed or timed out', file=sys.stderr)
        sys.exit(1)
    except (KeyError, OSError, RuntimeError, ValueError) as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        sys.exit(1)
