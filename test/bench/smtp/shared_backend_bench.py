#!/usr/bin/env python3
"""Loopback-only SMTP scaling and IMAP read comparison in an agent worktree."""

import argparse
import collections
import concurrent.futures
import contextlib
import http.server
import imaplib
import json
import math
import os
import pathlib
from pathlib import Path
import re
import secrets
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from mail_config_fixture import resources_config, server_config, write_server_config


WORKTREE = pathlib.Path(__file__).resolve().parents[3]
BUCKET = '/shared-mail-bench'
LOOPBACK = '127.0.0.1'
DOMAIN = 'test.local'


def emit(**fields):
    print(json.dumps(fields), flush=True)


def percentile_ms(samples, percentile):
    return round(sorted(samples)[math.ceil(len(samples) * percentile) - 1] * 1000, 3)


class LoopbackS3(http.server.ThreadingHTTPServer):
    request_queue_size = 128

    def __init__(self, port, put_ms, get_ms):
        super().__init__((LOOPBACK, port), S3Handler)
        self.objects = {}
        self.gets = collections.Counter()
        self.get_bytes = collections.Counter()
        self.put_count = 0
        self.lock = threading.Lock()
        self.put_delay = put_ms / 1000
        self.get_delay = get_ms / 1000
        self.put_started = threading.Event()

    def read_counts(self, keys):
        with self.lock:
            return sum(self.gets[k] for k in keys), sum(self.get_bytes[k] for k in keys)


class S3Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def reply(self, status, body=b'', head=False):
        self.send_response(status)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        if body and not head:
            self.wfile.write(body)

    def do_HEAD(self):
        if self.path.rstrip('/') == BUCKET:
            self.reply(200, head=True)
        else:
            with self.server.lock:
                body = self.server.objects.get(self.path)
            self.reply(404 if body is None else 200, body or b'', head=True)

    def do_PUT(self):
        if not self.path.startswith(BUCKET + '/'):
            self.reply(404)
            return
        length = int(self.headers.get('Content-Length', '0'))
        if not 0 <= length <= 1024 * 1024:
            self.reply(413)
            return
        if self.headers.get('Expect', '').lower() == '100-continue':
            self.send_response_only(100)
            self.end_headers()
            self.wfile.flush()
        self.server.put_started.set()
        body = self.rfile.read(length)
        time.sleep(self.server.put_delay)
        with self.server.lock:
            self.server.objects[self.path] = body
            self.server.put_count += 1
        self.reply(200)

    def do_GET(self):
        time.sleep(self.server.get_delay)
        root, _, _ = self.path.partition('/part-')
        with self.server.lock:
            body = self.server.objects.get(self.path)
            self.server.gets[root] += 1
            self.server.get_bytes[root] += len(body or b'')
        self.reply(404 if body is None else 200, body or b'')

    def do_DELETE(self):
        with self.server.lock:
            self.server.objects.pop(self.path, None)
        self.reply(204)


def agent_settings():
    env = {}
    for line in (WORKTREE / '.agent-env').read_text().splitlines():
        match = re.fullmatch(r'(AGENT_(?:DB|PORT_BASE|WORKTREE|TMP_ROOT))=(.*)', line)
        if match:
            env[match[1]] = shlex.split(match[2])[0]
    if pathlib.Path(env['AGENT_WORKTREE']).resolve() != WORKTREE:
        raise ValueError('run from the assigned agent worktree')
    if not re.fullmatch(r'mail_agent_[1-9][0-9]*', env['AGENT_DB']):
        raise ValueError('expected an isolated mail_agent_N database')
    if not 20000 <= int(env['AGENT_PORT_BASE']) <= 64900:
        raise ValueError('expected an isolated port block')
    return env


class Bench:
    def __init__(self, args):
        self.args = args
        agent = agent_settings()
        db = json.loads((WORKTREE / 'config/db_config.json').read_text())
        if db['database'] != agent['AGENT_DB'] or db['achieve'] != 'mysql' or db['host'] not in ('localhost', LOOPBACK):
            raise ValueError('expected the worktree MySQL database on loopback')
        self.run_dir = pathlib.Path(tempfile.mkdtemp(prefix='shared-s3-', dir=agent['AGENT_TMP_ROOT']))
        self.database = db['database']
        self.env = {k: v for k, v in os.environ.items() if not k.lower().endswith('_proxy')}
        self.env['NO_PROXY'] = 'localhost,127.0.0.1'
        self.mysql = shutil.which('mysql')
        self.htpasswd = shutil.which('htpasswd')
        if not self.mysql or not self.htpasswd:
            raise ValueError('mysql and htpasswd must be installed')
        self.sql_args = [self.mysql, '-h', LOOPBACK, '-P', str(db['port']), '-u', db['user'],
                         '--database', self.database, '-BN', '--connect-timeout=5']
        self.sql_env = dict(self.env, MYSQL_PWD=db['password'])
        db.update(host=LOOPBACK, initialize_script='', initial_pool_size=2, max_pool_size=args.db_pool)
        self.db_config = self.run_dir / 'db.json'
        self.db_config.write_text(json.dumps(db))
        self.db_config.chmod(0o600)
        self.base = int(agent['AGENT_PORT_BASE'])
        self.smtp_ports = [self.base + 30 + n for n in range(4)]
        self.imap_port = self.base + 34
        self.s3_port = self.base + 35
        self.seed = secrets.token_hex(5)
        self.password = secrets.token_urlsafe(15)
        self.hot = f'bench-{self.seed}-hot@{DOMAIN}'
        self.many = [f'bench-{self.seed}-r{i}@{DOMAIN}' for i in range(16)]
        self.raw = f'bench-{self.seed}-raw@{DOMAIN}'
        self.split = f'bench-{self.seed}-split@{DOMAIN}'
        self.s3 = None
        for program in ('smtpsServer', 'imapsServer', 'smtp_client'):
            if not (WORKTREE / 'build' / program).is_file():
                raise ValueError(f'missing {program}; run ./build.sh Release')

    def sql(self, query):
        return subprocess.check_output(self.sql_args + ['-e', query], env=self.sql_env,
                                       timeout=20, text=True).strip()

    def seed_accounts(self):
        if self.sql('SELECT COUNT(*) FROM mail_outbox') != '0':
            raise ValueError('outbox must be empty in the isolated test database')
        hashed = subprocess.check_output([self.htpasswd, '-nbB', '-C', '4', 'fixture', self.password],
                                         text=True).strip().split(':', 1)[1]
        if not re.fullmatch(r'\$2[aby]\$\d{2}\$[./A-Za-z0-9]{53}', hashed):
            raise ValueError('unexpected fixture bcrypt format')
        accounts = [self.hot, *self.many, self.raw, self.split]
        values = ','.join(f"('{account}','{hashed}','shared-backend-bench')" for account in accounts)
        emails = ','.join(f"'{account}'" for account in accounts)
        # The schema's after_user_insert trigger creates the system INBOX.
        self.sql(f'INSERT INTO users(mail_address,password,name) VALUES {values}')
        inboxes = self.sql('SELECT COUNT(*) FROM mailboxes b JOIN users u ON u.id=b.user_id '
                           f'WHERE b.box_type=1 AND u.mail_address IN ({emails})')
        if int(inboxes) != len(accounts):
            raise RuntimeError('fixture requires the normal system mailbox trigger')

    @contextlib.contextmanager
    def server(self, protocol, port, node, *, split=False):
        # Probe before spawning so a failed bind cannot send traffic to an unrelated service.
        with socket.socket() as probe:
            probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            probe.bind((LOOPBACK, port))
        label = f'{protocol}-{node}-{secrets.token_hex(3)}'
        listener = {'type': 'tcp', 'port': port}
        is_smtp = protocol == 'smtp'
        options = None
        if is_smtp:
            listener['auth_policy'] = 'off'
            options = dict(inbound_ack_mode='after_persist', external_delivery_enabled=False,
                           reject_unauthenticated_local_sender=False, inbound_mime_parse_limit_bytes=0,
                           inbound_spf_mode='off', inbound_dkim_mode='off', inbound_dmarc_mode='off',
                           dnsbl_enabled=False, persist_min_available_memory_mb=0,
                           storage_writer={'s3': {'split_smtp_attachments': split}})
        config = server_config(protocol, [listener], perf_mode=is_smtp, options=options,
                               snowflake_worker_id=node, snowflake_datacenter_id=0,
                               transport=dict(address=LOOPBACK, io_thread_count=self.args.io_threads,
                                              worker_thread_count=self.args.workers, metrics={'enabled': False},
                                              intrusion_detection_enabled=False, log_level='warn',
                                              log_to_console=True, log_to_file=False))
        resources = resources_config(system_name=label, system_domain=DOMAIN, use_database=True,
                                     db_config_file=str(self.db_config), storage={
                                         'provider': 's3', 's3': {'endpoint': f'http://{LOOPBACK}:{self.s3_port}',
                                         'bucket': BUCKET[1:], 'access_key': 'fixture', 'secret_key': 'fixture-only'}})
        path = self.run_dir / f'{label}.json'
        write_server_config(path, config, resources)
        with (self.run_dir / f'{label}.log').open('wb') as log:
            args = [str(WORKTREE / 'build' / f'{protocol}sServer'), '-c', str(path)]
            proc = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT, cwd=WORKTREE, env=self.env)
            try:
                for _ in range(100):
                    if proc.poll() is not None:
                        raise RuntimeError(f'{label} exited; see {log.name}')
                    try:
                        with socket.create_connection((LOOPBACK, port), timeout=.2):
                            break
                    except OSError:
                        time.sleep(.05)
                else:
                    raise RuntimeError(f'{label} did not bind; see {log.name}')
                yield proc
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=20)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()

    def db_deadlocks(self):
        return sum(log.read_text(errors='replace').count('errno: 1213')
                   for log in self.run_dir.glob('smtp-*.log'))

    def submit(self, phase, ports, recipients, count, expected_puts_per_mail=1, require_all=False):
        sender = f'bench-{self.seed}-{phase}@{DOMAIN}'
        args = [str(WORKTREE / 'build/smtp_client'), '--host', LOOPBACK,
                '--ports', ','.join(map(str, ports)), '--seq', '--reuse', '--continue-on-failure',
                '--t', str(self.args.clients), '--msgs', str(count),
                '--attachment-kib', str(self.args.attachment_kib), '--sender', sender,
                '--recipients', ','.join(recipients)]
        with self.s3.lock:
            prior_puts = self.s3.put_count
        prior_deadlocks = self.db_deadlocks()
        proc = subprocess.run(args, capture_output=True, text=True, timeout=180, env=self.env)
        keys = 'ok|fail|rate|p99_ms|quit_errors|smtp_451|other_smtp|transport_fail|unattempted'
        fields = {k: float(v) for k, v in re.findall(rf'\b({keys})=(\d+(?:\.\d+)?)', proc.stdout)}
        if proc.returncode not in (0, 1) or len(fields) != 9 or fields['unattempted'] != 0:
            raise RuntimeError(f'{phase}: SMTP client failed ({proc.returncode}): {proc.stdout} {proc.stderr}')
        accepted, failed = int(fields['ok']), int(fields['fail'])
        classified = int(fields['smtp_451'] + fields['other_smtp'] + fields['transport_fail'])
        if accepted + failed != count or failed != classified or (require_all and failed):
            raise RuntimeError(f'{phase}: SMTP outcomes did not match the workload: {proc.stdout}')
        # One envelope recipient per mail. All accepted IDs must be distinct and in the INBOX.
        row = self.sql('SELECT COUNT(*),COUNT(DISTINCT m.id),COUNT(mm.mail_id),'
                       'GROUP_CONCAT(DISTINCT ((m.id >> 12) & 31) ORDER BY ((m.id >> 12) & 31)) '
                       'FROM mails m JOIN mail_recipients r ON r.mail_id=m.id '
                       f"LEFT JOIN mail_mailbox mm ON mm.mail_id=m.id WHERE r.sender='{sender}'")
        total, distinct, delivered, nodes = row.split('\t')
        expected_nodes = {str(node) for node in range(2, 2 + len(ports))}
        actual_nodes = set(nodes.split(',')) if accepted else set()
        if (set(map(int, (total, distinct, delivered))) != {accepted} or
            not actual_nodes <= expected_nodes or (not failed and actual_nodes != expected_nodes)):
            raise RuntimeError(f'{phase}: inconsistent mail rows or workers {row}')
        if self.sql('SELECT COUNT(*) FROM mail_outbox') != '0':
            raise RuntimeError('unexpected outbound work')
        with self.s3.lock:
            puts = self.s3.put_count - prior_puts
        if not accepted * expected_puts_per_mail <= puts <= count * expected_puts_per_mail:
            raise RuntimeError(f'{phase}: unexpected write count {puts} for {count} attempts with {accepted} accepted')
        emit(phase=phase, smtp_instances=len(ports), accepted=accepted, failed=failed,
             smtp_451=int(fields['smtp_451']), other_smtp=int(fields['other_smtp']),
             transport_fail=int(fields['transport_fail']), quit_errors=int(fields['quit_errors']),
             mysql_deadlocks=self.db_deadlocks() - prior_deadlocks, db_rows=int(total),
             distinct_ids=int(distinct), writer_ids=nodes, db_pool_total=len(ports)*self.args.db_pool,
             puts=puts, rate=fields['rate'], p99_ms=fields['p99_ms'])

    def imap_samples(self, account, variant, phase, count):
        paths = self.sql("SELECT m.body_path FROM mails m JOIN mail_recipients mr ON mr.mail_id=m.id "
                         f"WHERE mr.recipient='{account}' ORDER BY m.id")
        keys = [BUCKET + '/' + path for path in paths.splitlines()]
        if len(keys) != self.args.inbox_size:
            raise RuntimeError(f'unexpected number of read fixture messages: {len(keys)}')
        with imaplib.IMAP4(LOOPBACK, self.imap_port, timeout=10) as imap:
            if imap.login(account, self.password)[0] != 'OK':
                raise RuntimeError('IMAP fixture auth failed')
            commands = {
                # STATUS applies to an unselected mailbox; measure it before SELECT.
                'STATUS': lambda _: imap.status('INBOX', '(MESSAGES UIDNEXT)'),
                'SELECT': lambda _: imap.select('INBOX'),
                'UID SEARCH': lambda _: imap.uid('SEARCH', None, 'UID', '1:5'),
                'BODY.PEEK[2]': lambda i: imap.fetch(str(i + 1), '(BODY.PEEK[2])'),
                'BODY.PEEK[]': lambda i: imap.fetch(str(i + 1), '(BODY.PEEK[])'),
            }
            for name, cmd in commands.items():
                before = self.s3.read_counts(keys)
                times = []
                for i in range(count):
                    start = time.perf_counter()
                    status, reply = cmd(i % self.args.inbox_size)
                    times.append(time.perf_counter() - start)
                    if status != 'OK' or (name.startswith('BODY') and not any(isinstance(x, tuple) and x[1] for x in reply)):
                        raise RuntimeError(f'IMAP {name} failed ({status})')
                    if name == 'UID SEARCH' and reply != [b'1 2 3 4 5']:
                        raise RuntimeError(f'IMAP returned the wrong UID range: {reply!r}')
                after = self.s3.read_counts(keys)
                emit(phase=phase, storage=variant, command=name, queries=count, inbox=len(keys),
                     p50_ms=percentile_ms(times, .5), p99_ms=percentile_ms(times, .99),
                     gets=after[0] - before[0], bytes=after[1] - before[1])

    def run(self):
        emit(run_dir=str(self.run_dir), put_ms=self.args.put_ms, get_ms=self.args.get_ms,
             clients=self.args.clients, workers_per_smtp=self.args.workers, io_per_smtp=self.args.io_threads,
             attachment_kib=self.args.attachment_kib)
        self.s3 = LoopbackS3(self.s3_port, self.args.put_ms, self.args.get_ms)
        thread = threading.Thread(target=self.s3.serve_forever, daemon=True)
        thread.start()
        try:
            self.seed_accounts()
            for n in (1, 2, 4):
                ports = self.smtp_ports[:n]
                with contextlib.ExitStack() as stack:
                    for i, port in enumerate(ports):
                        stack.enter_context(self.server('smtp', port, i + 2))
                    self.submit(f'hot-{n}', ports, [self.hot], self.args.messages)
                    self.submit(f'spread-{n}', ports, self.many, self.args.messages)
            port = self.smtp_ports[0]
            for split, account in ((False, self.raw), (True, self.split)):
                with self.server('smtp', port, 2, split=split):
                    self.submit(f'seed-{int(split)}', [port], [account], self.args.inbox_size,
                                expected_puts_per_mail=2 if split else 1, require_all=True)
            with self.server('imap', self.imap_port, 20):
                for variant, account in (('raw', self.raw), ('split', self.split)):
                    self.imap_samples(account, variant, 'read-only', self.args.read_iterations)
                with self.server('smtp', port, 2), concurrent.futures.ThreadPoolExecutor(1) as pool:
                    for variant, account in (('raw', self.raw), ('split', self.split)):
                        self.s3.put_started.clear()
                        writer = pool.submit(self.submit, f'mixed-{variant}', [port], self.many, self.args.mixed_messages)
                        if not self.s3.put_started.wait(8):
                            writer.result()
                            raise RuntimeError('no concurrent SMTP uploads observed')
                        self.imap_samples(account, variant, 'with-smtp', self.args.read_iterations)
                        if writer.done():
                            emit(note='writer finished before the end of the IMAP sample', storage=variant)
                        writer.result()
        finally:
            self.s3.shutdown()
            self.s3.server_close()
            thread.join()


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--messages', type=int, default=400)
    parser.add_argument('--mixed-messages', type=int, default=1000)
    parser.add_argument('--clients', type=int, default=16)
    parser.add_argument('--inbox-size', type=int, default=128)
    parser.add_argument('--read-iterations', type=int, default=24)
    parser.add_argument('--attachment-kib', type=int, default=8)
    parser.add_argument('--put-ms', type=float, default=2)
    parser.add_argument('--get-ms', type=float, default=1)
    parser.add_argument('--io-threads', type=int, default=2)
    parser.add_argument('--workers', type=int, default=4)
    parser.add_argument('--db-pool', type=int, default=8)
    args = parser.parse_args()
    if not (4 <= args.clients <= 64 and not args.clients % 4 and
            args.clients <= min(args.messages, args.mixed_messages, args.inbox_size) and
            max(args.messages, args.mixed_messages, args.inbox_size) <= 2000 and
            5 <= args.read_iterations <= 100 and 1 <= args.attachment_kib <= 16 and
            0 <= args.put_ms <= 20 and 0 <= args.get_ms <= 20 and
            1 <= args.io_threads <= 4 and 1 <= args.workers <= 8 and 2 <= args.db_pool <= 16):
        parser.error('limits invalid: clients must be a multiple of four, with at least one message per client')
    return args


def interrupt(_sig, _frame):
    raise KeyboardInterrupt


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    Bench(arguments()).run()
