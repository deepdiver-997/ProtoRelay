#!/usr/bin/env python3
"""Compare local SMTP offload and segment group commit in an agent worktree.

Use one experiment Release build (ENABLE_LOCAL_SEGMENT_STORAGE=ON) and an
already provisioned worktree MySQL schema. Example from the worktree root:
  python3 test/bench/smtp/local_segment_bench.py --bin-dir build --quick
No external delivery, schema creation, or power-loss simulation is performed.
"""

import argparse
import base64
from collections import Counter, defaultdict
from contextlib import contextmanager
import fcntl
import imaplib
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time

# Import only common helpers. Don't create a benchmark-module cache in the checkout.
sys.dont_write_bytecode = True
from shared_backend_bench import DOMAIN, LOOPBACK, WORKTREE, agent_settings, emit, interrupt, percentile_ms

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from mail_config_fixture import resources_config, server_config, write_server_config

ARMS = (('file-offload', None), ('segment-1', 1), ('segment-16', 16))
MIB = 1024 * 1024
SEGMENT_PREFIX = 'local-segment-v1/'
SEGMENT_STATS = re.compile(r'Local segment stats records=(\d+) file_syncs=(\d+) '
                           r'dir_syncs=(\d+) peak_buffered_bytes=(\d+)')
CLIENT_FIELDS = ('total', 'ok', 'fail', 'elapsed', 'rate', 'p50_ms', 'p99_ms', 'quit_errors',
                 'smtp_451', 'other_smtp', 'transport_fail', 'unattempted')
CLIENT_STATS = re.compile(r'\b(' + '|'.join(CLIENT_FIELDS) + r')=(\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)')


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, required=True,
                        help='directory containing smtpsServer, imapsServer, and smtp_client')
    parser.add_argument('--quick', action='store_true', help='default to one repeat and two messages per client')
    parser.add_argument('--repeats', type=int, help='repeats per client/profile combination (default: 3)')
    parser.add_argument('--messages-per-client', type=int, help='messages per client in each arm (default: 12)')
    parser.add_argument('--clients', type=int, nargs='+', choices=(1, 16), default=(1, 16))
    parser.add_argument('--profiles', nargs='+', choices=('small', 'mixed'), default=('small', 'mixed'))
    parser.add_argument('--attachment-kib', type=int, default=8, help='large class in the mixed profile')
    parser.add_argument('--max-segment-bytes', type=int, default=64 * MIB)
    parser.add_argument('--batch-wait-ms', type=int, default=2)
    parser.add_argument('--samples-per-size', type=int, default=3)
    parser.add_argument('--restart', choices=('graceful', 'kill'), default='graceful',
                        help='kill sends SIGKILL to SMTP after all DATA 250s (not a power outage)')
    parser.add_argument('--wait-for-process-exit', action='store_true',
                        help='wait for full teardown instead of ending an already drained fixture')
    parser.add_argument('--keep-logs', action='store_true', help='retain server logs, not credentials or mail bodies')
    args = parser.parse_args()
    if args.repeats is None:
        args.repeats = 1 if args.quick else 3
    if args.messages_per_client is None:
        args.messages_per_client = 2 if args.quick else 12
    total = len(ARMS) * args.repeats * args.messages_per_client * sum(args.clients) * len(args.profiles)
    # Bound total DB/log churn and bytes as well as individual payloads. The mixed class is
    # at most half large plus rounding; conservatively budget every message as large.
    if (not 1 <= args.repeats <= 6 or not 2 <= args.messages_per_client <= 128 or
        not 1 <= args.attachment_kib <= 32 or not 16 * MIB <= args.max_segment_bytes <= 256 * MIB or
        not 1 <= args.batch_wait_ms <= 50 or not 1 <= args.samples_per_size <= 12 or
        len(set(args.clients)) != len(args.clients) or len(set(args.profiles)) != len(args.profiles) or
        total > 16000 or total * (2 * args.attachment_kib * 1024 + 8192) > 512 * MIB):
        parser.error('workload, storage, or sampling arguments exceed safe limits')
    return args


def expected_body(sender, recipient, kib):
    """Reconstruct the deterministic smtp_client.cpp DATA fixture, sans final delimiter."""
    headers = f'From: {sender}\r\nTo: {recipient}\r\nSubject: b\r\n'.encode('ascii')
    if not kib:
        return headers + b'\r\nhi'
    mime = (b'Date: Thu, 01 Jan 1970 00:00:00 +0000\r\n'
            b'MIME-Version: 1.0\r\n'
            b'Content-Type: multipart/mixed; boundary="smtp-bench-attachment"\r\n\r\n'
            b'--smtp-bench-attachment\r\nContent-Type: text/plain; charset=us-ascii\r\n\r\nhi\r\n'
            b'--smtp-bench-attachment\r\nContent-Type: application/octet-stream; name="bench.bin"\r\n'
            b'Content-Disposition: attachment; filename="bench.bin"\r\n'
            b'Content-Transfer-Encoding: base64\r\n\r\n')
    raw = bytes(range(256)) * (4 * kib)
    lines = (base64.b64encode(raw[i:i + 57]) for i in range(0, len(raw), 57))
    return headers + mime + b'\r\n'.join(lines) + b'\r\n--smtp-bench-attachment--'


@contextmanager
def sampled_rss(proc):
    """Sample RSS in KiB (not an OS high-water mark); tolerate an unavailable ps."""
    done = threading.Event()
    record = {'baseline_kib': None, 'sampled_peak_kib': None, 'samples': 0}

    def sample():
        try:
            val = int(subprocess.check_output(['ps', '-o', 'rss=', '-p', str(proc.pid)],
                                              stderr=subprocess.DEVNULL, timeout=1))
        except (OSError, subprocess.SubprocessError, ValueError):
            return None
        record['sampled_peak_kib'] = max(record['sampled_peak_kib'] or 0, val)
        record['samples'] += 1
        return val

    def poll():
        while not done.wait(.05):
            sample()

    record['baseline_kib'] = sample()
    thread = threading.Thread(target=poll, daemon=True)
    thread.start()
    try:
        yield record
    finally:
        done.set()
        thread.join()
        sample()


class Bench:
    def __init__(self, args, agent, run_dir):
        self.args, self.run_dir = args, run_dir
        base = int(agent['AGENT_PORT_BASE'])
        # Slots inside this .agent-env block, distinct from shared_backend_bench's +30..35.
        self.ports = {'smtp': base + 36, 'imap': base + 37}
        self.binaries = {k: args.bin_dir.resolve() / p for k, p in (
            ('smtp', 'smtpsServer'), ('imap', 'imapsServer'), ('client', 'smtp_client'))}
        if not all(p.is_file() and os.access(p, os.X_OK) for p in self.binaries.values()):
            raise ValueError('--bin-dir must contain all three executable experiment binaries')
        cache = args.bin_dir / 'CMakeCache.txt'
        if cache.is_file():
            build = cache.read_text(errors='replace')
            if (not re.search(r'^CMAKE_BUILD_TYPE:[^=\n]+=Release$', build, re.M) or
                not re.search(r'^ENABLE_LOCAL_SEGMENT_STORAGE:[^=\n]+=(?:ON|TRUE|1)$', build, re.M)):
                raise ValueError('--bin-dir must use Release and ENABLE_LOCAL_SEGMENT_STORAGE=ON')
        db = json.loads((WORKTREE / 'config/db_config.json').read_text())
        if (not isinstance(db, dict) or db.get('database') != agent['AGENT_DB'] or
            db.get('achieve') != 'mysql' or db.get('host') not in ('localhost', LOOPBACK) or
            type(db.get('port')) is not int or not 1 <= db['port'] <= 65535 or
            not isinstance(db.get('user'), str) or not db['user'] or
            not isinstance(db.get('password'), str) or db.get('nodes')):
            raise ValueError('expected a single worktree MySQL schema on loopback')
        # Explicit allowlist: don't pass router overrides, init scripts, or distributed nodes.
        db = {k: db[k] for k in ('achieve', 'user', 'password', 'port', 'database')}
        db.update(host=LOOPBACK, initialize_script='', initial_pool_size=2, max_pool_size=8)
        self.env = {k: v for k, v in os.environ.items()
                    if not k.lower().endswith('_proxy') and not k.upper().startswith('MYSQL_')}
        self.env.update(NO_PROXY='localhost,127.0.0.1', TMPDIR=str(run_dir))
        mysql, htpasswd = shutil.which('mysql'), shutil.which('htpasswd')
        if not mysql or not htpasswd:
            raise ValueError('mysql and htpasswd must be installed')
        self.sql_cmd = [mysql, '--no-defaults', '--protocol=TCP', f'--host={LOOPBACK}',
                        f'--port={db["port"]}', f'--user={db["user"]}', f'--database={db["database"]}',
                        '--local-infile=0', '-BN', '--connect-timeout=5']
        self.sql_env = dict(self.env, MYSQL_PWD=db['password'], MYSQL_TEST_LOGIN_FILE=str(run_dir / 'no-login-file'))
        self.db_config = run_dir / 'db.json'
        with os.fdopen(os.open(self.db_config, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), 'w') as out:
            json.dump(db, out)
        self.password = secrets.token_urlsafe(18)
        hashed = subprocess.run([htpasswd, '-niB', '-C', '4', 'fixture'], input=self.password + '\n',
                                capture_output=True, text=True, timeout=5)
        match = re.fullmatch(r'fixture:(\$2[aby]\$\d{2}\$[./A-Za-z0-9]{53})', hashed.stdout.strip())
        if hashed.returncode or not match:
            raise RuntimeError('htpasswd did not produce the fixture bcrypt hash')
        self.hashed = match[1]
        self.seed = secrets.token_hex(8)

    def sql(self, query):
        proc = subprocess.run(self.sql_cmd, input=query, env=self.sql_env, capture_output=True,
                              timeout=20, text=True, cwd=self.run_dir)
        if proc.returncode:
            # Do not emit arbitrary mysql diagnostics/SQL or credential values.
            raise RuntimeError(f'worktree MySQL command failed (status {proc.returncode})')
        return proc.stdout.rstrip('\n')

    def outbox_empty(self):
        if self.sql('SELECT COUNT(*) FROM mail_outbox;') != '0':
            raise RuntimeError('mail_outbox must remain empty in the isolated schema')

    @contextmanager
    def accounts(self, sender, recipients):
        emails = ','.join(f"'{address}'" for address in recipients)
        self.outbox_empty()
        values = ','.join(f"('{address}','{self.hashed}','local-segment-bench')" for address in recipients)
        self.sql(f'INSERT INTO users(mail_address,password,name) VALUES {values};')
        try:
            inboxes = self.sql('SELECT COUNT(*) FROM mailboxes b JOIN users u ON u.id=b.user_id '
                               f'WHERE b.box_type=1 AND b.is_system AND u.mail_address IN ({emails});')
            if int(inboxes) != len(recipients):
                raise RuntimeError('fixture requires the system INBOX trigger')
            yield
        finally:
            # Only this case's unique sender/recipient pairs; never reset the schema or other users.
            self.sql('START TRANSACTION; DELETE m FROM mails m JOIN mail_recipients r ON r.mail_id=m.id '
                     f"WHERE r.sender='{sender}' AND r.recipient IN ({emails}); "
                     f'DELETE FROM users WHERE mail_address IN ({emails}); COMMIT;')

    def tune_server_config(self, config, resources):
        """Allow derived harnesses to apply per-server controls before serialization."""

    @contextmanager
    def server(self, protocol, root, batch, phase):
        port = self.ports[protocol]
        # Fail before launching if this port is already in use.
        with socket.socket() as probe:
            probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            probe.bind((LOOPBACK, port))
        name = f'{protocol}-{phase}'
        is_smtp = protocol == 'smtp'
        listener = {'type': 'tcp', 'port': port}
        options = None
        if is_smtp:
            listener['auth_policy'] = 'off'
            options = dict(inbound_ack_mode='after_persist', external_delivery_enabled=False,
                           reject_unauthenticated_local_sender=False, inbound_mime_parse_limit_bytes=0,
                           inbound_spf_mode='off', inbound_dkim_mode='off', inbound_dmarc_mode='off',
                           dnsbl_enabled=False, persist_min_available_memory_mb=0)
        storage = {'provider': 'local', 'local': {'mail_path': str(root / 'mail'),
                   'attachment_path': str(root / 'attachments'), 'commit_mode': 'offload'}}
        if batch is not None:
            storage['local_segment'] = {'root': str(root / 'segments')}
            if is_smtp:
                options['storage_writer'] = {'local_segment': dict(
                    write_smtp=True, max_batch_records=batch, max_segment_bytes=self.args.max_segment_bytes,
                    batch_wait_ms=self.args.batch_wait_ms)}
        config = server_config(protocol, [listener], perf_mode=is_smtp, options=options,
                               snowflake_worker_id=2 if is_smtp else 20, snowflake_datacenter_id=0,
                               transport=dict(address=LOOPBACK, io_thread_count=2, worker_thread_count=4,
                                              metrics={'enabled': False}, intrusion_detection_enabled=False,
                                              log_level='info', log_to_console=True, log_to_file=False))
        resources = resources_config(system_name=name, system_domain=DOMAIN, use_database=True,
                                     db_config_file=str(self.db_config), storage=storage)
        self.tune_server_config(config, resources)
        path = root / f'{name}.json'
        write_server_config(path, config, resources)
        log_path = root / f'{name}.log'
        with log_path.open('wb') as log:
            proc = subprocess.Popen([str(self.binaries[protocol]), '-c', str(path)], stdout=log,
                                    stderr=subprocess.STDOUT, cwd=root, env=self.env)
            try:
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline and proc.poll() is None:
                    try:
                        with socket.create_connection((LOOPBACK, port), timeout=.2) as conn:
                            hello = conn.recv(512)
                        if hello.startswith(b'220 ' if protocol == 'smtp' else b'* OK') and proc.poll() is None:
                            break
                    except OSError:
                        pass
                    time.sleep(.05)
                else:
                    raise RuntimeError(f'{name} did not start; see {log_path}')
                yield proc
                crash = protocol == 'smtp' and phase == 'initial' and self.args.restart == 'kill'
                expected = -signal.SIGKILL if crash else 0
                if not crash:
                    if proc.poll() is not None:
                        raise RuntimeError(f'{name} exited before shutdown; see {log_path}')
                    with log_path.open('rb') as shutdown_log:
                        shutdown_log.seek(0, os.SEEK_END)
                        proc.terminate()
                        # This marker follows storage, sessions, and worker drain.
                        # The isolated DB pool destructor can still sleep for 10 s.
                        if not self.args.wait_for_process_exit:
                            deadline = time.monotonic() + 3
                            shutdown_output = b''
                            while proc.poll() is None and time.monotonic() < deadline:
                                shutdown_output += shutdown_log.read()
                                if b'Stopping IOThreadPool...' in shutdown_output:
                                    if proc.poll() is None:
                                        proc.kill()
                                        expected = -signal.SIGKILL
                                    break
                                time.sleep(.02)
                status = proc.wait(timeout=20)
                if status != expected and (crash or status != 0):
                    raise RuntimeError(f'{name} stopped unexpectedly; see {log_path}')
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()

    def launch_load(self, sender, groups):
        start = time.perf_counter()
        processes = []
        try:
            for kib, threads, count, recipient in groups:
                command = [str(self.binaries['client']), '--host', LOOPBACK, '--port', str(self.ports['smtp']),
                           '--seq', '--reuse', '--continue-on-failure', '--t', str(threads),
                           '--msgs', str(count), '--attachment-kib', str(kib),
                           '--sender', sender, '--recipients', recipient]
                proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                        env=self.env, cwd=self.run_dir, text=True)
                processes.append((proc, kib, threads, count))
            results = []
            for proc, kib, threads, count in processes:
                stdout, _ = proc.communicate(timeout=max(.01, 90 - (time.perf_counter() - start)))
                rows = CLIENT_STATS.findall(stdout)
                stats = {key: (float(value) if key in ('elapsed', 'p50_ms', 'p99_ms') else int(value)) for key, value in rows}
                results.append(dict(stats, attachment_kib=kib, clients=threads))
                if (proc.returncode or len(rows) != len(CLIENT_FIELDS) or not set(CLIENT_FIELDS) <= stats.keys() or
                    stats['total'] != count or stats['ok'] != count or
                    any(stats[key] for key in ('fail', 'quit_errors', 'smtp_451', 'other_smtp', 'transport_fail', 'unattempted'))):
                    emit(event='smtp_failure', returncode=proc.returncode, attachment_kib=kib, **stats)
                    raise RuntimeError('SMTP workload did not receive exactly one final DATA 250 per message')
            return results, time.perf_counter() - start
        finally:
            for proc, *_ in processes:
                if proc.poll() is None:
                    proc.kill()
                proc.wait()
                proc.stdout.close()

    def verify_rows(self, root, batch, sender, expected):
        result = self.sql('SELECT m.id,r.recipient,COALESCE(m.body_path,\'\'),COUNT(mm.id),'
                          'SUM(CASE WHEN u.mail_address=r.recipient AND b.box_type=1 AND b.is_system '
                          'AND b.user_id=mm.user_id AND NOT mm.is_deleted THEN 1 ELSE 0 END) '
                          'FROM mail_recipients r JOIN mails m ON m.id=r.mail_id '
                          'LEFT JOIN mail_mailbox mm ON mm.mail_id=m.id LEFT JOIN users u ON u.id=mm.user_id '
                          'LEFT JOIN mailboxes b ON b.id=mm.mailbox_id '
                          f"WHERE r.sender='{sender}' GROUP BY m.id,r.recipient,m.body_path ORDER BY m.id;")
        ids, paths, counts = set(), set(), Counter()
        for line in result.splitlines():
            mail_id, recipient, key, memberships, inbox = line.split('\t')
            if batch is None:
                path = Path(key)
                valid = path.is_absolute() and path.resolve().is_relative_to(root / 'mail') and path.is_file()
            else:
                valid = key.startswith(SEGMENT_PREFIX) and not key.startswith(SEGMENT_PREFIX + 'pending/')
            if not valid or mail_id in ids or key in paths or (memberships, inbox) != ('1', '1'):
                raise RuntimeError('invalid persisted body key, duplicate mail, or incorrect INBOX association')
            ids.add(mail_id)
            paths.add(key)
            counts[recipient] += 1
        if counts != expected:
            raise RuntimeError('MySQL recipient, mail and INBOX counts differ from exact DATA 250s')
        self.outbox_empty()
        return result

    def read_bodies(self, sender, groups, reference=None):
        samples, metrics = {}, []
        for kib, _, count, recipient in groups:
            expected = expected_body(sender, recipient, kib)
            with imaplib.IMAP4(LOOPBACK, self.ports['imap'], timeout=10) as imap:
                status, _ = imap.login(recipient, self.password)
                if status != 'OK':
                    raise RuntimeError('IMAP fixture login failed')
                status, selected = imap.select('INBOX', readonly=True)
                if status != 'OK' or selected != [str(count).encode()]:
                    raise RuntimeError('IMAP INBOX count differs from exact DATA 250s')
                status, reply = imap.uid('SEARCH', None, 'ALL')
                uids = reply[0].split() if status == 'OK' and len(reply) == 1 and isinstance(reply[0], bytes) else []
                if len(set(uids)) != count or any(re.fullmatch(rb'[1-9][0-9]*', uid) is None for uid in uids):
                    raise RuntimeError('IMAP returned missing or invalid UIDs')
                n = min(count, self.args.samples_per_size)
                positions = [i * (count - 1) // (n - 1) for i in range(n)] if n > 1 else [0]
                times, read_bytes = [], 0
                for index in positions:
                    uid = uids[index]
                    start = time.perf_counter()
                    status, reply = imap.uid('FETCH', uid, '(BODY.PEEK[])')
                    times.append(time.perf_counter() - start)
                    literals = [part for part in reply if isinstance(part, tuple)]
                    if (status != 'OK' or len(literals) != 1 or
                        re.search(rb'\bUID ' + uid + rb'\b', literals[0][0] + b' ' +
                                  b' '.join(part for part in reply if isinstance(part, bytes))) is None):
                        raise RuntimeError('IMAP did not return exactly one literal for the requested UID')
                    body = literals[0][1]
                    # The current SMTP parser strips CRLF with a coalesced terminator, but can
                    # leave it if the dot line arrives in its own chunk. Every other byte is fixed.
                    if body not in (expected, expected + b'\r\n'):
                        raise RuntimeError(f'IMAP body bytes differ from smtp_client fixture (UID {uid.decode()})')
                    samples[(recipient, uid)] = body
                    read_bytes += len(body)
                metrics.append(dict(attachment_kib=kib, samples=n, bytes=read_bytes,
                                    body_fetch_p50_ms=percentile_ms(times, .5), body_fetch_p99_ms=percentile_ms(times, .99)))
        if reference is not None and samples != reference:
            raise RuntimeError('IMAP UIDs or exact BODY[] bytes changed after both process restarts')
        return samples, metrics

    def run_case(self, clients, profile, repeat, arm, batch, position):
        root = self.run_dir / f'{clients}-{profile}-{repeat}-{arm}'
        root.mkdir()
        unique = f'segbench-{self.seed}-{clients}-{profile}-{repeat}-{position}'
        sender = f'{unique}-s@{DOMAIN}'
        recipient = lambda suffix: f'{unique}-{suffix}@{DOMAIN}'
        count = clients * self.args.messages_per_client
        if profile == 'small':
            groups = [(0, clients, count, recipient('a'))]
        else:
            # smtp_client supports one size per process. For one client retain one connection
            # at a time; for 16 clients overlap the two evenly sized groups.
            groups = [(0, max(1, clients // 2), (count + 1) // 2, recipient('a')),
                      (self.args.attachment_kib, max(1, clients // 2), count // 2, recipient('b'))]
        estimated_arm_bytes = sum(n * (kib * 2048 + 8192) for kib, _, n, _ in groups)
        if shutil.disk_usage(root).free < 128 * MIB + estimated_arm_bytes:
            raise RuntimeError('insufficient free scratch disk space for this workload')
        expected = Counter({addr: n for _, _, n, addr in groups})
        emit(event='case_start', arm=arm, clients=clients, profile=profile, repeat=repeat, position=position)
        with self.accounts(sender, expected):
            with self.server('smtp', root, batch, 'initial') as smtp:
                with sampled_rss(smtp) as rss:
                    if clients == 1 and profile == 'mixed':
                        workloads = [self.launch_load(sender, [group]) for group in groups]
                    else:
                        workloads = [self.launch_load(sender, groups)]
                    if self.args.restart == 'kill':
                        if smtp.poll() is not None:
                            raise RuntimeError('SMTP exited before the planned SIGKILL')
                        smtp.kill()  # Client verified DATA 250s; don't wait for DB/IMAP or the RSS sampler.
            stats = None
            if batch is not None and self.args.restart == 'graceful':
                counters = SEGMENT_STATS.findall((root / 'smtp-initial.log').read_text(errors='replace'))
                if len(counters) != 1:
                    raise RuntimeError('missing or duplicate SMTP local segment shutdown stats')
                stats = dict(zip(('records', 'file_syncs', 'dir_syncs', 'peak_buffered_bytes'), map(int, counters[0])))
                minimum_syncs = (count + batch - 1) // batch
                if (stats['records'] != count or not minimum_syncs <= stats['file_syncs'] <= count or
                    not 1 <= stats['dir_syncs'] <= stats['file_syncs'] or not stats['peak_buffered_bytes']):
                    raise RuntimeError(f'segment counters incompatible with {count} commits: {stats}')
            before = self.verify_rows(root, batch, sender, expected)
            with self.server('imap', root, batch, 'initial'):
                bodies, reads_before = self.read_bodies(sender, groups)
            with self.server('smtp', root, batch, 'restarted'):
                with self.server('imap', root, batch, 'restarted') as imap:
                    with sampled_rss(imap) as imap_rss:
                        _, reads_after = self.read_bodies(sender, groups, reference=bodies)
                if self.verify_rows(root, batch, sender, expected) != before:
                    raise RuntimeError('persisted rows or body keys changed after restart')
        elapsed = sum(wall for _, wall in workloads)
        result = dict(arm=arm, max_batch_records=batch, clients=clients, profile=profile,
                      repeat=repeat, position=position, data_250=count, db_rows=count,
                      distinct_ids=count, inbox_rows=count, outbox_rows=0,
                      smtp_client_groups=[group for output, _ in workloads for group in output],
                      smtp_wall_seconds=round(elapsed, 6), smtp_wall_msg_s=round(count / elapsed, 2),
                      smtp_rss=rss, imap_before_restart=reads_before, imap_after_restart=reads_after,
                      imap_rss=imap_rss, stock_file_syncs_expected=count if batch is None else None,
                      segment_stats=stats,
                      file_syncs_per_commit=(1.0 if batch is None else
                                             round(stats['file_syncs'] / count, 4) if stats else None),
                      file_syncs_source=('stock-expected' if batch is None else
                                         'segment-shutdown-counter' if stats else 'unavailable-after-kill'))
        emit(event='case_result', **result)
        for directory in ('mail', 'attachments', 'segments'):
            path = root / directory
            if path.exists():
                shutil.rmtree(path)
        return result

    def run(self):
        emit(event='run', run_dir=str(self.run_dir), logs_retained=self.args.keep_logs,
             binary_dir=str(self.args.bin_dir.resolve()), smtp_port=self.ports['smtp'], imap_port=self.ports['imap'],
             repeats=self.args.repeats, messages_per_client=self.args.messages_per_client,
             clients=self.args.clients, profiles=self.args.profiles, attachment_kib=self.args.attachment_kib,
             max_segment_bytes=self.args.max_segment_bytes, batch_wait_ms=self.args.batch_wait_ms,
             restart=self.args.restart, restart_note='SIGKILL after DATA 250s, not power loss; no writer shutdown stats'
             if self.args.restart == 'kill' else 'SMTP and IMAP drain and restart, no OS cache eviction',
             teardown='wait for full exit' if self.args.wait_for_process_exit else 'end fixture after its storage and workers drain',
             mixed_layout='sequential groups at 1 client, concurrent groups at 16 clients',
             smtp_latency='accepted SMTP transaction p50 and p99 per client group, not DATA-only',
             stock_sync_source='one successful fsync per committed body inferred from local file stream; not traced')
        summaries = defaultdict(list)
        for clients in self.args.clients:
            for profile in self.args.profiles:
                for r in range(self.args.repeats):
                    offset = r % len(ARMS)
                    for position, (arm, batch) in enumerate(ARMS[offset:] + ARMS[:offset], 1):
                        row = self.run_case(clients, profile, r + 1, arm, batch, position)
                        summaries[(clients, profile, arm)].append(row)
        for (clients, profile, arm), rows in summaries.items():
            emit(event='summary', clients=clients, profile=profile, arm=arm, repeats=len(rows),
                 median_smtp_wall_msg_s=round(statistics.median(row['smtp_wall_msg_s'] for row in rows), 2))


def main():
    args = arguments()
    agent = agent_settings()
    tmp_root = Path(agent['AGENT_TMP_ROOT'])
    allowed_tmp = Path('/tmp').resolve()
    if (not tmp_root.is_absolute() or tmp_root.is_symlink() or not tmp_root.is_dir() or
        not tmp_root.resolve().is_relative_to(allowed_tmp) or tmp_root.resolve() == allowed_tmp or
        tmp_root.stat().st_uid != os.getuid()):
        raise ValueError('expected an owned, non-symlink worktree scratch root beneath /tmp')
    # Prevent two invocations of this harness from sharing listener slots or fixtures.
    lock_flags = os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW
    with os.fdopen(os.open(tmp_root / '.local-segment-bench.lock', lock_flags, 0o600), 'r+') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as exc:
            raise RuntimeError('local segment benchmark already active in this worktree') from exc
        run_dir = Path(tempfile.mkdtemp(prefix='local-segment-', dir=tmp_root)).resolve()
        try:
            Bench(args, agent, run_dir).run()
        finally:
            if args.keep_logs:
                for path in run_dir.iterdir():
                    if path.is_dir():
                        for child in path.iterdir():
                            if child.is_dir():
                                shutil.rmtree(child)
                            elif child.suffix != '.log':
                                child.unlink()
                    else:
                        path.unlink()
            else:
                shutil.rmtree(run_dir)


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    try:
        main()
    except (imaplib.IMAP4.error, subprocess.TimeoutExpired):
        print('benchmark failed: IMAP command or child process failed or timed out', file=sys.stderr)
        sys.exit(1)
    except (KeyError, OSError, ValueError, RuntimeError) as exc:
        print(f'benchmark failed: {exc}', file=sys.stderr)
        sys.exit(1)
    except KeyboardInterrupt:
        sys.exit(130)
