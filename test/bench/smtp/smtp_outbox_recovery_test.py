#!/usr/bin/env python3
"""Exercise real after_db_publish outbox recovery after an SMTP process SIGKILL.

From an agent worktree: python3 test/bench/smtp/smtp_outbox_recovery_test.py
Requires the built SMTP/IMAP binaries, local MySQL tools and bcrypt-capable
htpasswd for the private fixture. No external delivery or DNS is needed.
The fixture tests process recovery, not power loss or exactly-once delivery.
"""

import argparse
from contextlib import ExitStack, contextmanager
import json
import os
from pathlib import Path
import re
import select
import signal
import smtplib
import socket
import subprocess
import sys
from typing import NamedTuple

sys.dont_write_bytecode = True
from smtp_durable_spool_test import (LOOPBACK, SCHEMA, WORKTREE, MailServer, check_port, interrupt,
                                     isolated_probe, require, smtp_expect, sql, stop, wait_for)

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from mail_config_fixture import resources_config, server_config, write_server_config

SOURCE_DOMAIN = 'outbox-source.invalid'
SINK_DOMAIN = 'outbox-sink.invalid'
SENDER = f'sender@{SOURCE_DOMAIN}'
CASES = ('before-data', 'lost-reply', 'attempt-cap', 'dual-shard', 'mx-capacity', 'stale-result')
PENDING, SENDING, SENT, RETRY, DEAD = range(5)
CLAIM = re.compile(r'Outbound: on_claim_complete pulled=(\d+)\b')
# Leave room for the engine's normal polling/backoff; no sleeps for lease expiry.
DISPATCH_TIMEOUT = 75


class OutboxRow(NamedTuple):
    id: int
    mail_id: int
    sender: str
    recipient: str
    status: int
    attempts: int
    max_attempts: int
    owner_hex: str
    deadline: int
    fresh: int
    next_attempt: int
    updated: int
    sent: int
    response: str


def outbox_rows(probe, *, schema=None):
    require(schema is None or re.fullmatch(r'mailagent[1-9][0-9]*shard1', schema), 'invalid secondary schema')
    table = 'mail_outbox' if schema is None else f'`{schema}`.mail_outbox'
    records = sql(probe.db, "SELECT id,mail_id,sender,recipient,status,attempt_count,max_attempts,"
                           "COALESCE(HEX(lease_owner),''),COALESCE(UNIX_TIMESTAMP(lease_until),0),"
                           "COALESCE(lease_until > NOW(),0),UNIX_TIMESTAMP(next_attempt_at),"
                           "UNIX_TIMESTAMP(updated_at),sent_at IS NOT NULL,COALESCE(smtp_response,'') "
                           f"FROM {table} ORDER BY id;", label='outbox observation')
    rows = []
    for record in records:
        ident, mail_id, sender, recipient, status, attempts, cap, owner, *tail, response = record.split('\t')
        rows.append(OutboxRow(int(ident), int(mail_id), sender, recipient, int(status), int(attempts),
                              int(cap), owner, *map(int, tail), response))
    return rows


def current_row(probe, previous, recipient, *, schema=None):
    rows = outbox_rows(probe, schema=schema)
    require(len(rows) == len(previous) + 1 and rows[:-1] == previous,
            'expected exactly one new outbox row and unchanged previous cases')
    row = rows[-1]
    require(row.id > 0 and row.mail_id > 0 and (row.sender, row.recipient) == (SENDER, recipient),
            'outbox publication did not retain the expected envelope')
    return row


def check_sending(row, attempt, cap):
    require(row.status == SENDING and row.attempts == attempt and row.max_attempts == cap
            and row.owner_hex and row.fresh and not row.sent and not row.response,
            f'expected a live SENDING lease on attempt {attempt} (observed state={row.status}, '
            f'attempt={row.attempts}, max_attempts={row.max_attempts})')


def update_live_claim(probe, row, assignment, label):
    # Guard the exact inspected claim. Keep the automatic updated_at column
    # unchanged so only the field named in the fixture assignment changes.
    require(row.status == SENDING and re.fullmatch(r'(?:[0-9A-F]{2})+', row.owner_hex),
            'refusing to modify an unidentified claim')
    affected = sql(probe.db, f'UPDATE mail_outbox SET {assignment},'
                            f'updated_at=updated_at WHERE id={row.id} AND mail_id={row.mail_id} '
                            f'AND status={SENDING} AND attempt_count={row.attempts} '
                            f"AND HEX(lease_owner)='{row.owner_hex}' "
                            f'AND UNIX_TIMESTAMP(lease_until)={row.deadline} AND lease_until>NOW(); '
                            'SELECT ROW_COUNT();', label=label)
    require(affected == ['1'], f'{label}: expected exactly the inspected live lease to change')


@contextmanager
def smtp_child(probe, root, phase, sink_port, cap, *, router_config=None):
    port = probe.ports['smtp']
    check_port(port)
    name = f'smtp-{phase}'
    require(LOOPBACK == '127.0.0.1' and sink_port == probe.ports['smtp_sink'] and sink_port != port,
            'refusing outbound configuration outside the assigned IPv4 loopback sink')
    route = {'host': '127.0.0.1', 'port': sink_port}
    config = root / f'{name}.json'
    fixture = server_config('smtp', [dict(type='tcp', port=port, auth_policy='off', advertise_starttls=False)],
                            perf_mode=True, snowflake_worker_id=2, snowflake_datacenter_id=0,
                            transport=dict(address=LOOPBACK, io_thread_count=2, worker_thread_count=4,
                                           intrusion_detection_enabled=False, metrics={'enabled': False},
                                           log_level='info', log_to_console=True, log_to_file=False),
                            options=dict(inbound_ack_mode='after_db_publish', inbound_persist_wait_timeout_ms=20000,
                                         inbound_mime_parse_limit_bytes=0, persist_min_available_memory_mb=0,
                                         inbound_auth_policy='off', external_delivery_enabled=True,
                                         # Only the loopback source can skip local recipient resolution.
                                         trusted_relay_networks=[LOOPBACK], inbound_spf_mode='off',
                                         inbound_dkim_mode='off', inbound_dmarc_mode='off', dnsbl_enabled=False,
                                         # Even a missed domain match goes to the same literal sink.
                                         outbound=dict(helo_domain=SOURCE_DOMAIN, max_attempts=cap,
                                                       rewrite_header_from=False, dkim={'enabled': False},
                                                       static_routes={SINK_DOMAIN: route}, default_route=route)))
    resources = resources_config(system_name=name, system_domain=SOURCE_DOMAIN, use_database=True,
                                 db_config_file=str(probe.db_config), router_config_file=str(router_config or ''),
                                 storage={'provider': 'local', 'local': {'mail_path': str(root / 'mail'),
                                          'attachment_path': str(root / 'attachments'), 'commit_mode': 'offload'}})
    write_server_config(config, fixture, resources)
    env = {key: value for key, value in probe.env.items() if not key.startswith('PR_E2E_')}
    env['PR_E2E_FLUSH_LOGS'] = '1'
    log = root / f'{name}.log'
    with log.open('wb') as output:
        proc = subprocess.Popen([str(probe.bin_dir / 'smtpsServer'), '-c', str(config)], cwd=root,
                                env=env, stdout=output, stderr=subprocess.STDOUT)
        server = MailServer(proc, log, name)

        def ready():
            server.alive()
            try:
                with socket.create_connection((LOOPBACK, port), timeout=.3) as client:
                    with client.makefile('rb') as reader:
                        return reader.readline(512).startswith(b'220 ')
            except OSError:
                return False

        try:
            wait_for(ready, f'{name} loopback greeting', timeout=20)
            yield server
            if not server.crashed:
                server.alive()
        finally:
            stop(proc)


def submit(probe, recipient, mime):
    label, separator, domain = recipient.partition('@')
    require(label in CASES and separator == '@' and domain == SINK_DOMAIN and domain.endswith('.invalid'),
            'refusing to submit to a recipient outside the fixed test addresses')
    # Explicit EHLO name avoids smtplib's hostname/FQDN lookup.
    client = smtplib.SMTP(LOOPBACK, probe.ports['smtp'], local_hostname=SOURCE_DOMAIN, timeout=25)
    try:
        smtp_expect(client.ehlo(), 250, 'ingress EHLO')
        smtp_expect(client.mail(SENDER), 250, 'ingress MAIL FROM')
        smtp_expect(client.rcpt(recipient), 250, 'ingress RCPT TO')
        smtp_expect(client.data(mime), 250, 'ingress after_db_publish DATA')
    finally:
        client.close()


class SinkSession:
    def __init__(self, sock, reader, recipient):
        self.sock, self.reader = sock, reader
        self.reply(b'220 fixture ESMTP')
        require(self.reader.readline(1024) == f'EHLO {SOURCE_DOMAIN}\r\n'.encode('ascii'),
                'unexpected sink EHLO')
        self.reply(b'250 fixture')  # No PIPELINING, TLS, AUTH or other extensions.
        self.begin_data(recipient, self.reader.readline(1024))

    def begin_data(self, recipient, mail_command):
        self.body = None
        self.replied = False
        require(mail_command == f'MAIL FROM:<{SENDER}>\r\n'.encode('ascii'), 'unexpected sink MAIL FROM envelope')
        self.reply(b'250 ok')
        require(self.reader.readline(1024) == f'RCPT TO:<{recipient}>\r\n'.encode('ascii'),
                'unexpected sink RCPT TO envelope')
        self.reply(b'250 ok')
        require(self.reader.readline(1024) == b'DATA\r\n', 'expected sink DATA command')

    def reply(self, response):
        self.sock.sendall(response + b'\r\n')

    def accept_data(self, mime):
        self.reply(b'354 send data')
        # Read precisely the expected unstuffed content and one SMTP terminator.
        # Fail on malformed transparency/framing, short DATA or extra bytes.
        parts = []
        for expected in (mime + b'\r\n').splitlines(keepends=True):
            wire = self.reader.readline(1024)
            require(wire == (b'.' + expected if expected.startswith(b'.') else expected),
                    'outbound DATA differs from ingress MIME')
            parts.append(wire[1:] if wire.startswith(b'..') else wire)
        require(self.reader.readline(1024) == b'.\r\n', 'missing exact outbound DATA terminator')
        self.body = b''.join(parts)

    def acknowledge(self):
        require(self.body is not None and not self.replied, 'cannot acknowledge unaccepted or repeated DATA')
        self.reply(b'250 queued by fixture')
        self.replied = True

    def expect_eof(self):
        require(self.reader.read(1) == b'', 'sender wrote additional bytes instead of disconnecting at SIGKILL')


@contextmanager
def receive(listener, server, recipient):
    def accept():
        server.alive()
        if select.select([listener], [], [], .1)[0]:
            return listener.accept()
        return None

    sock, peer = wait_for(accept, 'outbound connection to the assigned sink', timeout=DISPATCH_TIMEOUT)
    with sock:
        require(peer[0] == LOOPBACK and sock.getsockname() == listener.getsockname(),
                'sink accepted a non-fixture endpoint')
        sock.settimeout(5)
        with sock.makefile('rb') as reader:
            yield SinkSession(sock, reader, recipient)


def quiet_sink(listener, timeout=0):
    require(not select.select([listener], [], [], timeout)[0], 'unexpected new outbound connection to the sink')


def verify_idle_restart(probe, root, listener, port, cap, previous, original, phase):
    with smtp_child(probe, root, phase, port, cap) as server:
        def completed_poll():
            server.alive()
            quiet_sink(listener)
            pulled = CLAIM.findall(server.log.read_text(errors='replace'))
            require(all(count == '0' for count in pulled), 'restart pulled a non-claimable row')
            return bool(pulled)

        wait_for(completed_poll, f'an empty outbox claim on {phase}', timeout=20)
        quiet_sink(listener, timeout=1)
        require(current_row(probe, previous, original.recipient) == original,
                f'{phase} changed or redispatched a non-claimable row')
    quiet_sink(listener)


def case_fixture(probe, label):
    root = probe.root / f'outbox-{label}'
    root.mkdir()
    recipient = f'{label}@{SINK_DOMAIN}'
    mime = (f'From: {SENDER}\r\nTo: {recipient}\r\nSubject: outbox recovery {label}\r\n'
            'MIME-Version: 1.0\r\nContent-Type: text/plain; charset=us-ascii\r\n'
            '\r\n'
            f'outbox recovery {label}\r\n.leading dot retained\r\n.\r\nlast line').encode('ascii')
    return root, recipient, mime, outbox_rows(probe)


def check_recovery(probe, listener, label):
    port = listener.getsockname()[1]
    root, recipient, mime, previous = case_fixture(probe, label)
    cap = 1 if label == 'attempt-cap' else 8
    accepted = []

    def observe_data(peer):
        peer.accept_data(mime)
        require(peer.body == mime + b'\r\n', 'sink did not accept the exact MIME bytes')
        accepted.append(peer.body)

    with smtp_child(probe, root, 'initial', port, cap) as server:
        submit(probe, recipient, mime)
        published = current_row(probe, previous, recipient)
        # ACK has been read and the insert observed, but the sink gates protocol progress.
        # Hold the peer at DATA (before 354), or after accepting the exact bytes
        # and terminator (before final 250) for the ambiguous acknowledgement cut.
        with receive(listener, server, recipient) as peer:
            if label == 'lost-reply':
                observe_data(peer)
            original = current_row(probe, previous, recipient)
            require(original[:2] == published[:2], 'the ACKed outbox identity changed before dispatch')
            check_sending(original, 1, cap)
            require(not peer.replied, 'first attempt must not receive a final 250')
            server.crash_smtp()
            peer.expect_eof()
    require(current_row(probe, previous, recipient) == original, 'SIGKILL did not leave the same live lease')
    quiet_sink(listener)
    verify_idle_restart(probe, root, listener, port, cap, previous, original, 'fresh-restart')

    # No SMTP process is running during this single, conditional clock edit.
    # Neither recovery nor delivery state/metadata is manufactured by the test.
    update_live_claim(probe, original, 'lease_until=DATE_SUB(NOW(), INTERVAL 1 SECOND)',
                      'targeted lease expiration')
    expired = current_row(probe, previous, recipient)
    require(expired.deadline != original.deadline and expired.deadline > 0 and not expired.fresh
            and expired._replace(deadline=original.deadline, fresh=original.fresh) == original,
            'expiration changed fields other than the inspected lease deadline')

    with smtp_child(probe, root, 'expired-restart', port, cap) as server:
        def expect_terminal(attempt, status):
            def terminal():
                server.alive()
                quiet_sink(listener)
                row = current_row(probe, previous, recipient)
                return row if row.status == status else None

            row = wait_for(terminal, f'outbox terminal state {status}', timeout=DISPATCH_TIMEOUT)
            require((row.id, row.mail_id) == (original.id, original.mail_id)
                    and row.attempts == attempt and row.max_attempts == cap
                    and not row.owner_hex and not row.deadline and not row.fresh,
                    'terminal state changed identity/attempts or retained a lease')
            return row

        if label == 'attempt-cap':
            dead = expect_terminal(1, DEAD)
            reason = sql(probe.db, f'SELECT last_error_message FROM mail_outbox WHERE id={dead.id};',
                         label='exhausted lease outcome')
            require(not dead.sent and not dead.response and not accepted and
                    len(reason) == 1 and 'delivery outcome unknown' in reason[0],
                    'exhausted lease was delivered, recorded as accepted or not marked as uncertain')
        else:
            with receive(listener, server, recipient) as peer:
                observe_data(peer)
                retry = current_row(probe, previous, recipient)
                check_sending(retry, 2, cap)
                require((retry.id, retry.mail_id) == (original.id, original.mail_id)
                        and retry.owner_hex != original.owner_hex and retry.deadline > expired.deadline,
                        'retry did not reclaim the same mail/outbox IDs with a new owner and deadline')
                peer.acknowledge()
                sent = expect_terminal(2, SENT)
                require(sent.sent and sent.response.startswith('250 '),
                        'SENT lacks a timestamp or successful peer SMTP response')
        quiet_sink(listener, timeout=1)
    quiet_sink(listener)

    if label == 'attempt-cap':
        print('PASS attempt-cap: 1 claim, 0 peer DATA acceptances; expired max_attempts=1 row became DEAD', flush=True)
        return
    verify_idle_restart(probe, root, listener, port, cap, previous, sent, 'sent-restart')
    if label == 'lost-reply':
        require(len(accepted) == 2 and accepted[0] == accepted[1], 'unexpected lost-reply acceptance count or body')
        print('PASS lost-reply: 2 claims, 2 identical peer DATA acceptances, 1 final 250; '
              'first acceptance unacknowledged to sender (ambiguous outcome; duplicate possible)', flush=True)
    else:
        require(len(accepted) == 1, 'unexpected pre-DATA acceptance count')
        print('PASS before-data: 2 claims, 1 peer DATA acceptance and final 250; '
              'fresh lease not redispatched, expired claim retried as SENT', flush=True)


def check_stale_result(probe, listener):
    root, recipient, mime, previous = case_fixture(probe, 'stale-result')
    cap = 8
    with smtp_child(probe, root, 'stale-result', listener.getsockname()[1], cap) as server:
        submit(probe, recipient, mime)
        with receive(listener, server, recipient) as peer:
            peer.accept_data(mime)
            require(peer.body == mime + b'\r\n', 'stale result arm did not accept the exact MIME')
            original = current_row(probe, previous, recipient)
            check_sending(original, 1, cap)
            # Simulate only a successor's owner token in this independent arm.
            # Keep the actual worker parked before processing the final 250.
            successor_hex = b'fixture-successor'.hex().upper()
            require(successor_hex != original.owner_hex, 'fixture owner must differ from the real lease owner')
            update_live_claim(probe, original, f"lease_owner=UNHEX('{successor_hex}')", 'fixture owner replacement')
            expected = original._replace(owner_hex=successor_hex)
            require(current_row(probe, previous, recipient) == expected,
                    'fixture owner replacement changed more than the inspected token')
            peer.acknowledge()

            def ignored():
                server.alive()
                quiet_sink(listener)
                marker = rf'Outbound: ignored stale result shard=0 record_id={original.id}\b'
                return re.search(marker, server.log.read_text(errors='replace'))

            wait_for(ignored, 'the real SMTP completion being fenced by the replacement owner')
            require(current_row(probe, previous, recipient) == expected,
                    'stale SMTP completion modified the replacement lease')
    require(current_row(probe, previous, recipient) == expected, 'shutdown modified the replacement lease')
    quiet_sink(listener)
    print('PASS stale-result: peer returned 250; old owner completion did not change the simulated successor lease',
          flush=True)


def check_dual_shard(probe, listener):
    root, recipient, mime, previous = case_fixture(probe, 'dual-shard')
    primary = json.loads(probe.db_config.read_text())
    assigned = re.fullmatch(r'mail_agent_([1-9][0-9]*)', probe.env['AGENT_DB'])
    require(assigned and primary['database'] == probe.db.database == assigned[0]
            and primary['host'] == LOOPBACK and primary['port'] == probe.db.port == probe.ports['mysql']
            and primary['achieve'] == 'mysql' and primary['user'] == 'durable_fixture',
            'refusing a secondary schema outside the proven private MySQL')
    # No wildcard characters in this derived GRANT target. Both schemas and
    # the loopback-only account disappear with the private MySQL datadir.
    schema = f'mailagent{assigned[1]}shard1'
    require(len(schema) <= 64 and schema != primary['database'], 'invalid derived secondary schema')
    sql(probe.db, f"CREATE DATABASE `{schema}`; GRANT ALL ON `{schema}`.* TO 'durable_fixture'@'{LOOPBACK}'; "
                  f'USE `{schema}`;\n' + SCHEMA.read_text(), database=False, label='secondary private schema setup')
    secondary = root / 'shard1-db.json'
    with os.fdopen(os.open(secondary, os.O_WRONLY | os.O_EXCL | os.O_CREAT, 0o600), 'w') as config:
        json.dump(dict(primary, database=schema), config)
    roots = [root / 'shard0', root / 'shard1']
    router = root / 'router.json'
    router.write_text(json.dumps({'type': 'static', 'shard_count': 2, 'default_shard': 0,
                                  'mappings': [{'domain': SINK_DOMAIN, 'shard': 1}],
                                  'shards': [{'db_config_file': str(db), 'storage_root': str(storage)}
                                             for db, storage in zip((probe.db_config, secondary), roots)]}))
    outbox_id = previous[-1].id + 1 if previous else 1
    sentinel_recipient = f'dual-shard-sentinel@{SINK_DOMAIN}'
    sentinel_mime = (f'From: {SENDER}\r\nTo: {sentinel_recipient}\r\nSubject: shard zero sentinel\r\n'
                     '\r\nnever deliver shard zero').encode('ascii')

    def seed(shard, mail_id, rcpt, body, status):
        directory = roots[shard] / 'mail'
        directory.mkdir(parents=True)
        path = directory / str(mail_id)
        path.write_bytes(body)
        key = os.fsencode(path).hex()
        begin = f'USE `{schema}`; START TRANSACTION;' if shard == 1 else 'START TRANSACTION;'
        attempt = 0 if status == PENDING else 1
        response = "NULL,NULL" if status == PENDING else "'250 shard zero sentinel',NOW()"
        sql(probe.db, begin +
            f"INSERT INTO mails (id,subject,body_path) VALUES ({mail_id},'fixture shard {shard}',UNHEX('{key}')); "
            f"INSERT INTO mail_recipients (id,mail_id,sender,recipient) VALUES ({mail_id},{mail_id},'{SENDER}','{rcpt}'); "
            'INSERT INTO mail_outbox (id,mail_id,sender,recipient,status,attempt_count,smtp_response,sent_at) '
            f"VALUES ({outbox_id},{mail_id},'{SENDER}','{rcpt}',{status},{attempt},{response}); COMMIT;",
            database=(shard == 0), label=f'seed private shard {shard}')
        return path

    sentinel_path = seed(0, 101, sentinel_recipient, sentinel_mime, SENT)
    target_path = seed(1, 201, recipient, mime, PENDING)
    sentinel_sql = f'SELECT * FROM mail_outbox WHERE id={outbox_id};'
    sentinel = sql(probe.db, sentinel_sql, label='snapshot shard zero sentinel')
    require(len(sentinel) == 1, 'missing shard zero sentinel')
    target = current_row(probe, [], recipient, schema=schema)
    require((target.id, target.mail_id, target.status, target.attempts) == (outbox_id, 201, PENDING, 0),
            'shard one did not start with the intended colliding PENDING row')

    with smtp_child(probe, root, 'dual-shard', listener.getsockname()[1], 8, router_config=router) as server:
        with receive(listener, server, recipient) as peer:
            peer.accept_data(mime)
            require(peer.body == mime + b'\r\n', 'sink received the wrong shard payload')
            claim = current_row(probe, [], recipient, schema=schema)
            require(claim[:2] == target[:2], 'shard one dispatch changed the outbox/mail IDs')
            check_sending(claim, 1, 8)
            peer.acknowledge()

            def shard_one_sent():
                server.alive()
                quiet_sink(listener)
                require(sql(probe.db, sentinel_sql, label='check shard zero sentinel') == sentinel,
                        'shard one result modified the colliding shard zero row')
                row = current_row(probe, [], recipient, schema=schema)
                return row if row.status == SENT else None

            sent = wait_for(shard_one_sent, 'the colliding outbox ID becoming SENT on shard one', timeout=15)
            require(sent[:2] == target[:2] and sent.attempts == 1 and not sent.owner_hex and not sent.deadline
                    and sent.sent and sent.response.startswith('250 '), 'unexpected shard one SENT state')
            readable = select.select([listener, peer.sock], [], [], 1)[0]
            require(listener not in readable and (peer.sock not in readable or not peer.sock.recv(1)),
                    'unexpected additional outbound SMTP transaction')
    quiet_sink(listener)
    require(sql(probe.db, sentinel_sql, label='verify unchanged shard zero sentinel') == sentinel
            and outbox_rows(probe)[:-1] == previous and sentinel_path.read_bytes() == sentinel_mime
            and target_path.read_bytes() == mime, 'shard zero state or either stored body changed')
    print('PASS dual-shard: only shard 1 envelope/body delivered and marked SENT; '
          'same-ID shard 0 sentinel untouched', flush=True)


def check_mx_capacity(probe, listener):
    root, recipient, mime, previous = case_fixture(probe, 'mx-capacity')
    # The common envelope pins every message to one endpoint. Distinct bodies
    # let the sink prove which message is sent on a reused connection.
    messages = [mime + f' {number}'.encode('ascii') for number in range(1, 6)]

    def snapshot(count):
        rows = outbox_rows(probe)
        batch = rows[len(previous):]
        require(rows[:len(previous)] == previous and len(batch) == count
                and len({row.mail_id for row in batch}) == count
                and all((row.sender, row.recipient, row.max_attempts) == (SENDER, recipient, 1) for row in batch),
                'MX capacity arm changed an earlier row or did not publish the expected distinct messages')
        return batch

    with smtp_child(probe, root, 'mx-capacity', listener.getsockname()[1], 1) as server, ExitStack() as held:
        peers = []
        for message in messages[:4]:
            submit(probe, recipient, message)
            peers.append(held.enter_context(receive(listener, server, recipient)))
        first = snapshot(4)
        for row in first:
            check_sending(row, 1, 1)
        # All four independent sockets are waiting for 354. Do not release one
        # until the fifth row demonstrably returns its unused reservation.
        submit(probe, recipient, messages[4])
        published = snapshot(5)[-1]

        def deferred():
            server.alive()
            quiet_sink(listener)
            batch = snapshot(5)
            require(batch[:4] == first and batch[4].status != DEAD,
                    'one of the four live leases changed or the fifth message exhausted its attempt')
            return batch[4] if batch[4].status == RETRY else None

        waiting = wait_for(deferred, 'fifth row deferred by four occupied MX slots', timeout=15)
        require(waiting[:2] == published[:2] and waiting.attempts == 0 and not waiting.owner_hex
                and not waiting.deadline and not waiting.sent and not waiting.response,
                'capacity deferral consumed an attempt or retained a lease')
        for peer, message in zip(peers, messages):
            peer.accept_data(message)
            peer.acknowledge()

        def next_transaction():
            server.alive()
            readable = select.select([listener, *(peer.sock for peer in peers)], [], [], .1)[0]
            for peer in tuple(peers):
                if peer.sock in readable:
                    command = peer.reader.readline(1024)
                    if command:
                        if command != b'QUIT\r\n':
                            peer.begin_data(recipient, command)
                            return peer
                        peer.reply(b'221 closing')
                    peers.remove(peer)
            if listener in readable:
                return held.enter_context(receive(listener, server, recipient))
            return None

        peer = wait_for(next_transaction, 'fifth delivery after releasing MX slots', timeout=DISPATCH_TIMEOUT)
        claim = snapshot(5)[-1]
        require(claim[:2] == waiting[:2], 'fifth message was not reclaimed under its original IDs')
        check_sending(claim, 1, 1)
        peer.accept_data(messages[4])
        peer.acknowledge()

        def complete():
            server.alive()
            quiet_sink(listener)
            batch = snapshot(5)
            require([row[:2] for row in batch] == [row[:2] for row in (*first, waiting)]
                    and all(row.status != DEAD for row in batch), 'MX capacity retry changed IDs or went DEAD')
            return all(row.status == SENT and row.attempts == 1 and row.sent and row.response.startswith('250 ')
                       and not row.owner_hex and not row.deadline for row in batch)

        wait_for(complete, 'all five messages SENT with one charged attempt each')
    print('PASS mx-capacity: four held SMTP slots deferred the fifth at attempt 0; '
          'after releasing the slots it delivered and became SENT on attempt 1', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, default=WORKTREE / 'build')
    parser.add_argument('--case', choices=('all', *CASES), default='all')
    args = parser.parse_args()
    with isolated_probe(args.bin_dir, smtp_sink=True) as probe:
        port = probe.ports['smtp_sink']
        require(LOOPBACK == '127.0.0.1' and port == int(probe.env['AGENT_PORT_BASE']) + 39
                and 20000 <= port <= 65535 and list(probe.ports.values()).count(port) == 1,
                'invalid assigned sink port')
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            listener.bind((LOOPBACK, port))
            listener.listen(4)
            for label in CASES if args.case == 'all' else (args.case,):
                if label == 'dual-shard':
                    check_dual_shard(probe, listener)
                elif label == 'mx-capacity':
                    check_mx_capacity(probe, listener)
                elif label == 'stale-result':
                    check_stale_result(probe, listener)
                else:
                    check_recovery(probe, listener, label)


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (smtplib.SMTPException, subprocess.SubprocessError):
        print('FAIL: SMTP protocol or private child process failed or timed out', file=sys.stderr)
        sys.exit(1)
    except (KeyError, OSError, ValueError, RuntimeError) as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        sys.exit(1)
