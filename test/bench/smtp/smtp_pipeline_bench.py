#!/usr/bin/env python3
"""Compare SMTP persistence pipelines in a loopback-only agent worktree.

Use an existing Release build and its assigned MySQL schema. Storage
comparisons require ENABLE_LOCAL_SEGMENT_STORAGE=ON; DB experiments use stock
file-offload. No IMAP, schema setup, restart, or external delivery.
"""

import argparse
from collections import Counter, defaultdict
from contextlib import contextmanager
import fcntl
import json
import math
import os
from pathlib import Path
import re
import resource
import secrets
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
from local_segment_bench import (
    ARMS as LOCAL_ARMS, Bench, CLIENT_FIELDS, CLIENT_STATS, DOMAIN, LOOPBACK, MIB,
    WORKTREE, agent_settings, emit, interrupt, percentile_ms,
)

ARMS = {name: batch for name, batch in LOCAL_ARMS if name in ('file-offload', 'segment-16')}
CLIENTS = (16, 32, 64)
DB_CLIENTS = (16, 64)
SWEEP_CLIENTS = (64, 128, 256)
SWEEP_SPREAD_INBOXES = 64
SWEEP_MESSAGES = 4096
MAX_PACED_SCHEDULE_S = 60  # smtp_client bounds the nominal arrival window.
EXPERIMENT_ENV = 'PROTORELAY_SMTP_DB_EXPERIMENT'
MYSQL_OPS_ENV = 'PROTORELAY_MYSQL_NATIVE_OPS'
MYSQL_OPS_MARKER = re.compile(r'\bMYSQL_NATIVE_OPS_V1\b')
MYSQL_OPS_FIELDS = ('connect_attempts', 'connected', 'text_query', 'text_execute', 'begin', 'commit', 'rollback',
                    'prepare', 'prepared_query', 'prepared_execute', 'select_db')
MYSQL_OPS_STATS = re.compile('MYSQL_NATIVE_OPS_V1 ' + ' '.join(k + r'=(\d+)' for k in MYSQL_OPS_FIELDS))
EXPERIMENT_START = re.compile(r'\bSMTP_DB_EXPERIMENT\b')
BATCH_MARKER = re.compile(r'\bSMTP_META_BATCH\b')
BATCH_FIELDS = ('max_records', 'batches', 'records', 'commits', 'attempts', 'retries', 'bypassed', 'failed', 'statements')
BATCH_STATS = re.compile('SMTP_META_BATCH ' + ' '.join(key + r'=([0-9]+)' for key in BATCH_FIELDS))
BATCH_PENDING_REJECTION = re.compile(r'\bPersistence acknowledgement failed mail_id=\d+ timeout=false '
                                     r'reason=SMTP metadata batch pending limit reached$')
MARIADB_DRIVER = re.compile(r'\bMariaDbDriver: libmariadb loaded \([0-9]+ symbol\(s\) bound, nonblocking=(true|false)'
                            r'(?:, text_nonblocking=(true|false))?\)$', re.M)
MAX_MESSAGES = 8192
OTHER_FAILURE_FIELDS = ('quit_errors', 'other_smtp', 'transport_fail', 'unattempted')
NUMBER = r'\d+(?:\.\d+)?(?:[eE][+-]?\d+)?'
DATA_ACK = re.compile(rf'^data_ack_n=(\d+) data_ack_p50_ms=({NUMBER}) data_ack_p99_ms=({NUMBER})$', re.M)
CLIENT_TRANSPORT = re.compile(r'^client_transport=(blocking|multiplex) sessions=(\d+) peak_live=(\d+)$', re.M)
SMTP_MODES = {'new-seq': ('N', 'N'), 'reuse-seq': ('N', 'Y'), 'reuse-pipe': ('Y', 'Y')}
SETUP_FIELDS = ('setup_n', 'tcp_p50_ms', 'tcp_p99_ms', 'greeting_p50_ms', 'greeting_p99_ms')
CONNECTION_SETUP = re.compile('^setup_n=(\\d+)' + ''.join(f' {k}=({NUMBER})' for k in SETUP_FIELDS[1:]) + '$', re.M)
PACED_MARKER = re.compile(r'\bSMTP_PACED_V1\b')
PACED_COUNT_FIELDS = ('offered_rate', 'scheduled', 'connected_lanes', 'mail_started', 'data_written', 'accepted',
                      'mail_in_window', 'data_in_window', 'accepted_in_window')
PACED_PHASES = ('mail_lag', 'due_data', 'due_ack')
PACED_TIME_FIELDS = ('schedule_ms', 'confirm_elapsed_ms') + tuple(
    f'{phase}_{rank}_ms' for phase in PACED_PHASES for rank in ('p50', 'p99'))
PACED_STATS = re.compile('SMTP_PACED_V1' + ''.join(f' {k}=([0-9]+)' for k in PACED_COUNT_FIELDS) +
                         ''.join(f' {k}=({NUMBER})' for k in PACED_TIME_FIELDS))
SAMPLE = re.compile(r'\bSMTP_PIPE(?:\s+|$)')
KEY_VALUE = re.compile(r'(?:^|\s)([A-Za-z_][A-Za-z_0-9]*)=(-?\d+)(?=\s|$)')
STAGES = ('data_write', 'end_to_ack', 'commit', 'storage_dispatch', 'reread', 'pre_enqueue',
          'queue', 'worker_wait', 'checkout', 'pre_tx', 'tx', 'mailbox', 'db_commit',
          'finalize_wait', 'finalize', 'ticket_to_ack')


def inbox_count(args, clients):
    if args.distribution == 'hot':
        return 1
    return SWEEP_SPREAD_INBOXES if args.connection_sweep else clients


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, required=True,
                        help='worktree build directory containing smtpsServer and smtp_client')
    parser.add_argument('--quick', action='store_true', help='default to one repeat and two messages per client')
    parser.add_argument('--clients', type=int, nargs='+', choices=tuple(sorted(set(CLIENTS + SWEEP_CLIENTS))),
                        help='default: 16 32 64; DB experiments: 16 64 (quick: 16); sweep: one of 64 128 256')
    parser.add_argument('--connection-sweep', action='store_true',
                        help='fixed-cohort MySQL/file-offload load at one connection level (stock or batch 4/8; '
                             'default: 4096 messages)')
    parser.add_argument('--arms', nargs='+', choices=tuple(ARMS),
                        help='default: both storage arms; DB experiments: file-offload only')
    parser.add_argument('--connector', choices=('mysql', 'mariadb'),
                        help='SMTP child DB connector (default: mysql); verification always uses mysql CLI')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--async-mailbox', action='store_true', help='enable the async-mailbox SMTP DB experiment')
    mode.add_argument('--finalizer', choices=('worker', 'inline'),
                      help='matched local-completion fixture on the stock MySQL repository')
    mode.add_argument('--metadata-batch', type=int, choices=(1, 4, 8), metavar='{1,4,8}',
                      help='enable SMTP metadata batching at the selected MySQL batch limit')
    parser.add_argument('--multi-row', action='store_true', help='use three table-level SQL statements in batch 4')
    parser.add_argument('--smtp-mode', choices=tuple(SMTP_MODES),
                        help='blocking connection-sweep protocol control; reuse-pipe forces coalesced commands')
    parser.add_argument('--mysql-native-ops', action='store_true', help='report MySQL client API attempt counters')
    parser.add_argument('--client-io-threads', type=int, choices=range(1, 9), metavar='N',
                        help='multiplex the same connection count on N client threads (stock connection sweep only)')
    parser.add_argument('--offered-rate', type=int, metavar='N',
                        help='pace measured mail at 1..100000 messages/s on one client I/O thread; requires an '
                             'explicit warmed 64-client MySQL/file-offload reuse-seq sweep (stock or batch 4)')
    parser.add_argument('--repeats', type=int, default=1, help='repeats per client/arm (default: 1)')
    parser.add_argument('--messages-per-client', type=int, help='default: 16 (quick: 2)')
    parser.add_argument('--workers', type=int, default=4, help='SMTP worker threads (default: 4)')
    parser.add_argument('--db-pool', type=int, default=8, help='fixed initial and maximum pool size (default: 8)')
    parser.add_argument('--io-threads', type=int, default=2, help='SMTP I/O threads (default: 2)')
    parser.add_argument('--distribution', choices=('hot', 'spread'), default='hot',
                        help='one INBOX, or rotating across one INBOX per client (64 fixed in the sweep)')
    parser.add_argument('--sample-every', type=int, default=0,
                        help='pass PROTORELAY_SMTP_TIMING_EVERY to the SMTP child (0 disables sampling)')
    parser.add_argument('--allow-451', action='store_true',
                        help='report 451 separately; still require confirmed rows to match DATA 250 count')
    parser.add_argument('--attachment-kib', type=int, choices=range(17), default=0)
    parser.add_argument('--warm-mailboxes', action='store_true',
                        help='serially deliver one unmeasured mail per INBOX before a sweep or spread Connector run')
    parser.add_argument('--keep-logs', action='store_true', help='retain server logs only')
    # Attributes used by the shared server/drain harness; these are fixed controls.
    parser.set_defaults(restart='graceful', max_segment_bytes=64 * MIB, batch_wait_ms=2)
    args = parser.parse_args()
    if args.offered_rate is not None:
        if not 1 <= args.offered_rate <= 100000:
            parser.error('--offered-rate must be an integer in 1..100000')
        if args.allow_451 or args.client_io_threads is not None:
            parser.error('--offered-rate is strict and sets the measured client I/O thread count to 1; '
                         'omit --allow-451 and --client-io-threads')
        if (not args.connection_sweep or args.clients != [64] or args.arms != ['file-offload'] or
            args.connector != 'mysql' or args.smtp_mode != 'reuse-seq' or not args.warm_mailboxes or
            args.attachment_kib or args.finalizer or args.async_mailbox or args.metadata_batch not in (None, 4)):
            parser.error('--offered-rate requires --connection-sweep --clients 64 --arms file-offload '
                         '--connector mysql --smtp-mode reuse-seq --warm-mailboxes, tiny mail, and stock or batch 4')
    db_comparison = (args.connection_sweep or args.connector is not None or args.async_mailbox or
                     args.metadata_batch is not None)
    args.connector = args.connector or 'mysql'
    args.db_comparison = db_comparison
    if args.multi_row and args.metadata_batch != 4:
        parser.error('--multi-row requires --metadata-batch 4')
    if args.connection_sweep and (args.connector != 'mysql' or args.async_mailbox or
                                  args.metadata_batch not in (None, 4, 8)):
        parser.error('--connection-sweep requires stock MySQL or --metadata-batch 4/8')
    if args.client_io_threads and (not args.connection_sweep or args.metadata_batch):
        parser.error('--client-io-threads requires the stock connection sweep')
    args.experiment_mode = None
    if args.finalizer:
        if (not args.connection_sweep or args.allow_451 or not args.sample_every or args.attachment_kib or
            args.client_io_threads or args.smtp_mode not in (None, 'reuse-seq')):
            parser.error('--finalizer requires a strict sampled stock sweep with tiny mail and sequential reuse')
        args.experiment_mode = f'local-finalizer-{args.finalizer}'
    elif args.async_mailbox:
        args.experiment_mode = 'async-mailbox'
    elif args.metadata_batch is not None:
        if args.connector != 'mysql':
            parser.error('--metadata-batch requires --connector mysql')
        args.experiment_mode = f'batch-{args.metadata_batch}' + ('-multi-row' if args.multi_row else '')
    if args.smtp_mode and (not args.connection_sweep or args.client_io_threads or args.allow_451):
        parser.error('--smtp-mode requires a strict blocking connection sweep')
    if args.mysql_native_ops and (not args.connection_sweep or args.connector != 'mysql'):
        parser.error('--mysql-native-ops requires a MySQL connection sweep')
    # Both summaries are emitted during teardown, after the SMTP drain marker.
    args.wait_for_process_exit = args.metadata_batch is not None or args.mysql_native_ops
    if args.arms is None:
        args.arms = ('file-offload',) if db_comparison else tuple(ARMS)
    if db_comparison and tuple(args.arms) != ('file-offload',):
        parser.error('DB comparisons require --arms file-offload')
    if args.connection_sweep:
        client_choices = SWEEP_CLIENTS
        args.clients = args.clients or (SWEEP_CLIENTS[0],)
        if len(args.clients) != 1:
            parser.error('--connection-sweep takes one --clients level per invocation')
    else:
        client_choices = DB_CLIENTS if db_comparison else CLIENTS
        if args.clients is None:
            args.clients = (16,) if args.quick else client_choices
    if any(client not in client_choices for client in args.clients):
        parser.error(f'this benchmark mode requires --clients from {client_choices}')
    if args.messages_per_client is None:
        default_messages = SWEEP_MESSAGES // args.clients[0] if args.connection_sweep else 16
        args.messages_per_client = 2 if args.quick else default_messages
    if args.warm_mailboxes and not (args.connection_sweep or args.async_mailbox and args.distribution == 'spread'):
        parser.error('--warm-mailboxes requires the connection sweep or spread Connector comparison')
    planned = sum(clients * args.messages_per_client + (inbox_count(args, clients) if args.warm_mailboxes else 0)
                  for clients in args.clients) * args.repeats * len(args.arms)
    if (not 1 <= args.repeats <= 8 or args.messages_per_client < 1 or planned > MAX_MESSAGES or
        len(set(args.clients)) != len(args.clients) or len(set(args.arms)) != len(args.arms) or
        not 1 <= args.workers <= 64 or not 1 <= args.db_pool <= 64 or
        not 1 <= args.io_threads <= 32 or not 0 <= args.sample_every <= MAX_MESSAGES):
        parser.error(f'use distinct clients/arms; total messages must be 1..{MAX_MESSAGES}, repeats 1..8, '
                     f'workers and db-pool 1..64, io-threads 1..32, and sample-every 0..{MAX_MESSAGES}')
    if (args.offered_rate is not None and
        args.clients[0] * args.messages_per_client > MAX_PACED_SCHEDULE_S * args.offered_rate):
        parser.error(f'--offered-rate allows at most {MAX_PACED_SCHEDULE_S} seconds of scheduled arrivals per cell; '
                     'reduce --messages-per-client or increase the rate')
    args.planned_messages = planned
    return args


def timing_stats(lines):
    stages = {stage: [] for stage in STAGES}
    totals = dict(samples=0, complete_no_retry=0, incomplete_samples=0,
                  retry_samples=0, retry_attempts=0, malformed_samples=0)
    async_trace = dict(samples_with_fields=0, deferred_mailbox_samples=0,
                       deferred_mailbox_count=0, primary_released_samples=0)
    finalizers = dict(worker=0, inline=0, unknown=0)
    for line in lines:
        match = SAMPLE.search(line)
        if not match:
            continue
        totals['samples'] += 1
        pairs = KEY_VALUE.findall(line[match.end():])
        fields = {key: int(value) for key, value in pairs}
        complete, retry = fields.get('complete'), fields.get('retry', -1)
        for key in fields:
            if key.endswith('_us'):
                stages.setdefault(key[:-3], [])
        if len(fields) != len(pairs) or complete not in (0, 1) or retry < 0:
            totals['malformed_samples'] += 1
            continue
        # An incomplete record can also have retried; these counts are independent.
        totals['incomplete_samples'] += complete == 0
        totals['retry_samples'] += retry > 0
        totals['retry_attempts'] += retry
        finalizers[{0: 'worker', 1: 'inline'}.get(fields.get('finalize_inline'), 'unknown')] += 1
        # The async evidence applies even to traces excluded from stage percentiles.
        deferred, released = fields.get('deferred_mailbox', -1), fields.get('primary_released')
        if deferred >= 0 and released in (0, 1):
            async_trace['samples_with_fields'] += 1
            async_trace['deferred_mailbox_samples'] += deferred > 0
            async_trace['deferred_mailbox_count'] += deferred
            async_trace['primary_released_samples'] += released
        if complete == 1 and retry == 0:
            totals['complete_no_retry'] += 1
            for key, value in fields.items():
                if key.endswith('_us') and value >= 0:
                    stages[key[:-3]].append(value / 1_000_000)
    return dict(totals, async_mailbox_trace=async_trace, finalizer_routes=finalizers, stages={
        name: dict(n=len(values), p50_ms=percentile_ms(values, .5) if values else None,
                   p99_ms=percentile_ms(values, .99) if values else None)
        for name, values in stages.items()
    })


def marked_log_messages(lines, marker):
    # spdlog prepends a timestamp/level/source location. Match the entire payload
    # starting at the marker, counting malformed or duplicate occurrences too.
    return [line[match.start():].rstrip('\r\n') for line in lines for match in marker.finditer(line)]


def verify_startup(text, mode, connector):
    expected = [f'SMTP_DB_EXPERIMENT mode={mode} connector={connector}'] if mode else []
    if marked_log_messages(text.splitlines(), EXPERIMENT_START) != expected:
        raise RuntimeError('SMTP startup did not confirm exactly the requested DB experiment and connector; '
                           'check for a stale server build or configuration')
    if ('Database pool initialized successfully' not in text or 'Null database pool created' in text):
        raise RuntimeError('SMTP startup did not initialize a real database pool')
    if mode and mode.startswith('local-finalizer-') and 'OutboundServer (new engine)' in text:
        raise RuntimeError('SMTP local finalizer fixture started the outbound engine')
    # Runtime proof, not just a header path in a potentially stale CMake cache.
    driver = MARIADB_DRIVER.findall(text)
    if len(driver) != int(connector == 'mariadb'):
        raise RuntimeError(f'SMTP startup did not confirm the requested {connector} connector')
    if mode == 'async-mailbox' and driver and driver[0] != ('true', 'true'):
        raise RuntimeError('MariaDB Connector does not provide both prepared and transaction text async APIs')
    return dict(confirmed_mode=mode, connector=connector,
                mariadb_nonblocking=(driver[0][0] == 'true') if driver else None,
                mariadb_text_nonblocking=(driver[0][1] == 'true') if driver else None)


def metadata_batch_stats(lines, limit, count, accepted, warm_count=0, allow_pending_rejections=False, multi_row=False):
    messages = marked_log_messages(lines, BATCH_MARKER)
    if limit is None:
        if messages:
            raise RuntimeError('unexpected SMTP metadata batch shutdown stats')
        return None
    match = BATCH_STATS.fullmatch(messages[0]) if len(messages) == 1 else None
    if not match:
        raise RuntimeError('expected exactly one valid SMTP_META_BATCH shutdown stats line')
    stats = dict(zip(BATCH_FIELDS, map(int, match.groups())))
    batches, records, commits = (stats[key] for key in ('batches', 'records', 'commits'))
    attempts, retries, failed = (stats[key] for key in ('attempts', 'retries', 'failed'))
    committed = records - failed
    first_attempts = attempts - retries  # A cancelled group can skip its first BEGIN.
    pending_rejections = sum(bool(BATCH_PENDING_REJECTION.search(line)) for line in lines)
    # Serial warmup waits for each DATA 250 before submitting the next message,
    # so it contributes one selected record, group and confirmed commit per INBOX.
    measured_commits = commits - warm_count
    if (stats['max_records'] != limit or stats['bypassed'] != 0 or
        (pending_rejections and not allow_pending_rejections) or records + pending_rejections != count + warm_count or
        committed != accepted + warm_count or not 1 <= commits <= first_attempts <= batches <= records <= batches * limit or
        not 1 <= measured_commits <= accepted <= measured_commits * limit or retries > first_attempts):
        raise RuntimeError(f'SMTP metadata batch counters do not reconcile with {accepted}/{count} measured DATA 250s '
                           f'at requested limit {limit} (warmup={warm_count}, pending rejections={pending_rejections}): '
                           f'{stats}')
    clean = not (retries or failed)
    if clean and stats['statements'] != 3 * (commits if multi_row else committed):
        raise RuntimeError(f'SMTP metadata SQL count did not match the selected write shape: {stats}')
    return dict(stats, committed_records=committed, mean_records_per_commit=round(committed / commits, 4),
                pending_rejections=pending_rejections, measured_commits=measured_commits,
                measured_mean_records_per_commit=round(accepted / measured_commits, 4),
                measured_statements=stats['statements'] - 3 * warm_count if clean else None)


def mysql_native_ops(lines, enabled, accepted):
    messages = marked_log_messages(lines, MYSQL_OPS_MARKER)
    if not enabled:
        if messages:
            raise RuntimeError('unexpected MySQL native operation summary')
        return None
    match = MYSQL_OPS_STATS.fullmatch(messages[0]) if len(messages) == 1 else None
    if not match:
        raise RuntimeError('expected exactly one MySQL native operation summary after full exit')
    stats = dict(zip(MYSQL_OPS_FIELDS, map(int, match.groups())))
    if not (1 <= stats['connected'] <= stats['connect_attempts'] and 0 < stats['commit'] <= stats['begin']):
        raise RuntimeError('invalid MySQL connection or transaction counters')
    executions = sum(stats[k] for k in (
        'text_query', 'text_execute', 'begin', 'commit', 'rollback', 'prepared_query', 'prepared_execute'))
    return dict(stats, scope='whole SMTP child, including warmup and housekeeping', accepted_including_warmup=accepted,
                sql_attempts=executions, sql_attempts_per_250=round(executions / accepted, 4),
                sql_attempts_per_connection=round(executions / stats['connected'], 4))


def read_paced_stats(stdout):
    lines = [line for line in stdout.splitlines() if PACED_MARKER.search(line)]
    match = PACED_STATS.fullmatch(lines[0]) if len(lines) == 1 else None
    if not match:
        return lines, None
    counts = len(PACED_COUNT_FIELDS)
    try:
        paced = dict(zip(PACED_COUNT_FIELDS, map(int, match.groups()[:counts])))
        times = dict(zip(PACED_TIME_FIELDS, map(float, match.groups()[counts:])))
    except ValueError:
        return lines, None
    if not all(map(math.isfinite, times.values())):
        return lines, None
    return lines, dict(paced, **times)


def read_paced_progress(stdout, count):
    marker = 'SMTP_PACED_PROGRESS_V1'
    rows = [line.split() for line in stdout.splitlines() if line.startswith(marker)]
    if len(rows) != 1 or len(rows[0]) != 4 or rows[0][0] != marker:
        return None
    fields = dict(field.split('=', 1) for field in rows[0][1:] if '=' in field)
    if set(fields) != {'epoch_us', 'data_us', 'ack_us'}:
        return None
    epoch = fields['epoch_us']
    if not epoch.isascii() or not epoch.isdecimal() or not 1 <= len(epoch) <= 18 or int(epoch) <= 0:
        return None
    epoch = int(epoch)
    streams = []
    for key in ('data_us', 'ack_us'):
        ticks = fields[key].split(',')
        if len(ticks) != count or not all(t.isascii() and t.isdecimal() and len(t) <= 9 for t in ticks):
            return None
        stream = [epoch + int(t) for t in ticks]
        if any(a > b for a, b in zip(stream, stream[1:])):
            return None
        streams.append(stream)
    data, ack = streams
    if any(a < d for d, a in zip(data, ack)):
        return None
    return dict(epoch_us=epoch, data_us=data, ack_us=ack)


def report_paced_client_failure(reason, offered_rate, count, stdout, stderr, returncode=None):
    # TimeoutExpired exposes partial output as bytes even with text=True.
    stdout, stderr = (data.decode(errors='replace') if isinstance(data, bytes) else data or ''
                      for data in (stdout, stderr))
    lines, paced = read_paced_stats(stdout)
    counters = {k: int(v) for k, v in CLIENT_STATS.findall(stdout)
                if k not in ('elapsed', 'p50_ms', 'p99_ms') and v.isdecimal() and len(v) <= 20}
    # These are raw client observations: 451 and unattempted need not explain
    # the full gap between the scheduled workload and the MAILs sent.
    emit(event='smtp_failure', reason=reason, returncode=returncode, offered_rate=offered_rate,
         planned_messages=count, counters=counters, data_ack_row_count=len(DATA_ACK.findall(stdout)),
         paced=paced, paced_rows=lines, client_stderr=stderr)


@contextmanager
def paced_verification_diagnostics(smtp):
    try:
        yield
    except (Exception, KeyboardInterrupt):
        if 'paced' in smtp:
            emit(event='smtp_failure', reason='paced cell did not finish verification or teardown',
                 counters={k: smtp[k] for k in CLIENT_FIELDS if isinstance(smtp[k], int)},
                 paced={k: v for k, v in smtp['paced'].items() if k != 'ack_msg_s'})
        raise


def run_smtp_load(executable, port, cwd, env, clients, count, sender, recipients, *, smtp_mode='reuse-seq',
                  attachment_kib=0, io_threads=None, connection_stats=False, setup_stats=False, allow_451=False,
                  offered_rate=None, paced_progress=False):
    if paced_progress and offered_rate is None:
        raise ValueError('paced progress requires an offered rate')
    pipe, reuse = SMTP_MODES[smtp_mode]
    command = [str(executable), '--host', LOOPBACK, '--port', str(port),
               '--pipe' if pipe == 'Y' else '--seq', '--time-data-ack']
    if offered_rate is None:
        command.append('--continue-on-failure')
    else:
        io_threads = 1
        allow_451 = False
    command.extend(('--t', str(clients), '--msgs', str(count), '--sender', sender,
                    '--recipients', ','.join(recipients), '--attachment-kib', str(attachment_kib)))
    if reuse == 'Y':
        command.append('--reuse')
    if connection_stats:
        command.append('--connection-stats')
    if setup_stats:
        command.append('--time-connection-setup')
    if io_threads:
        command.extend(('--client-io-threads', str(io_threads)))
    if offered_rate is not None:
        command.extend(('--offered-rate', str(offered_rate)))
    if paced_progress:
        command.append('--time-paced-progress')
    # The fixture server stays alive here; this call only reaps the load generator.
    cpu_before = resource.getrusage(resource.RUSAGE_CHILDREN)
    started = time.monotonic()
    try:
        proc = subprocess.run(command, capture_output=True, text=True, env=env, cwd=cwd, timeout=90)
    except subprocess.TimeoutExpired as exc:
        if offered_rate is not None:
            report_paced_client_failure('paced client timed out', offered_rate, count, exc.stdout, exc.stderr)
        raise
    exited = time.monotonic()
    wall = exited - started
    cpu_after = resource.getrusage(resource.RUSAGE_CHILDREN)
    user = cpu_after.ru_utime - cpu_before.ru_utime
    system = cpu_after.ru_stime - cpu_before.ru_stime

    def fail(reason):
        if offered_rate is not None:
            report_paced_client_failure(reason, offered_rate, count, proc.stdout, proc.stderr, proc.returncode)
        raise RuntimeError(reason)

    rows = CLIENT_STATS.findall(proc.stdout)
    try:
        stats = {k: (float(v) if k in ('elapsed', 'p50_ms', 'p99_ms') else int(v)) for k, v in rows}
    except ValueError:
        if offered_rate is None:
            raise
        fail('invalid paced client SMTP counters')
    ack = DATA_ACK.findall(proc.stdout)
    thread_count = io_threads or clients
    if (not proc.stdout.startswith(f'pipe={pipe} reuse={reuse} threads={thread_count} ') or
        len(rows) != len(CLIENT_FIELDS) or set(stats) != set(CLIENT_FIELDS) or
        stats['total'] != count or stats['ok'] <= 0 or stats['ok'] + stats['fail'] != count or
        any(stats[k] for k in OTHER_FAILURE_FIELDS) or stats['fail'] != stats['smtp_451'] or
        (stats['fail'] and not allow_451) or proc.returncode != int(bool(stats['fail'])) or
        stats['elapsed'] <= 0 or len(ack) != 1 or int(ack[0][0]) != stats['ok'] or
        not all(math.isfinite(n) for n in (stats['elapsed'], stats['p50_ms'], stats['p99_ms'],
                                           float(ack[0][1]), float(ack[0][2])))):
        if offered_rate is None:
            emit(event='smtp_failure', returncode=proc.returncode,
                 counters={k: v for k, v in stats.items() if isinstance(v, int)}, data_ack_row_count=len(ack))
        fail('expected exactly one final DATA 250 and DATA-ack timing per message; '
             'check for failures or a stale smtp_client build')
    paced_result = {}
    if offered_rate is not None:
        _, paced = read_paced_stats(proc.stdout)
        if paced is None:
            fail('expected exactly one finite SMTP_PACED_V1 row from the measured client')
        if (paced['offered_rate'] != offered_rate or paced['connected_lanes'] != clients or
            not paced['scheduled'] == paced['mail_started'] == paced['data_written'] == paced['accepted'] == count or
            paced['accepted'] != stats['ok'] or
            not 0 <= paced['accepted_in_window'] <= paced['data_in_window'] <= paced['mail_in_window'] <= count):
            fail('SMTP paced workload counts did not reconcile with the plan and final DATA 250s')
        if (paced['schedule_ms'] <= 0 or paced['confirm_elapsed_ms'] <= 0 or
            any(paced[f'{phase}_p50_ms'] > paced[f'{phase}_p99_ms'] for phase in PACED_PHASES)):
            fail('invalid SMTP paced schedule, confirmation duration, or phase percentiles')
        ack_msg_s = paced['accepted'] / paced['confirm_elapsed_ms'] * 1000
        if not math.isfinite(ack_msg_s):
            fail('invalid SMTP paced acknowledgement throughput')
        paced_result['paced'] = dict(paced, ack_msg_s=round(ack_msg_s, 2))
        if paced_progress:
            progress = read_paced_progress(proc.stdout, count)
            if progress is None:
                fail('expected chronological DATA and final 250 timestamps for the entire paced cohort')
            # The exit estimate should not include parsing the progress stream.
            paced_result['paced_progress'] = dict(progress, client_exit_monotonic=exited)
    transport, setup = None, None
    if connection_stats:
        matches = CLIENT_TRANSPORT.findall(proc.stdout)
        if len(matches) != 1:
            fail('expected exactly one client transport statistics row')
        mode, sessions, peak_live = matches[0]
        peak_live = int(peak_live)
        if (mode != ('multiplex' if io_threads else 'blocking') or int(sessions) != clients or
            not 1 <= peak_live <= min(clients, count) or (offered_rate is not None and peak_live != clients)):
            fail('client did not confirm the expected transport and live session count')
        transport = dict(mode=mode, threads=thread_count, sessions=clients, peak_live=peak_live)
    if setup_stats:
        matches = CONNECTION_SETUP.findall(proc.stdout)
        expected = min(clients, count) if reuse == 'Y' else count
        if len(matches) != 1 or int(matches[0][0]) != expected:
            fail('connection setup samples do not match the successful session plan')
        setup = {k: (int(v) if k == 'setup_n' else float(v)) for k, v in zip(SETUP_FIELDS, matches[0])}
        if not all(math.isfinite(v) for v in setup.values()):
            fail('invalid connection setup timing')
    return dict(stats, data_ack_n=int(ack[0][0]), data_ack_p50_ms=float(ack[0][1]),
                data_ack_p99_ms=float(ack[0][2]), client_transport=transport, connection_setup=setup,
                client_process=dict(wall_s=round(wall, 6), user_s=round(user, 6), system_s=round(system, 6),
                                    mean_cpu_cores=round((user + system) / wall, 4),
                                    cpu_us_per_250=round((user + system) * 1_000_000 / stats['ok'], 3)),
                **paced_result)


class PipelineBench(Bench):
    def __init__(self, args, agent, run_dir):
        # The comparison harness constructor also requires IMAP and bcrypt. This
        # SMTP-only variant supplies the state needed by its shared helpers.
        self.args, self.run_dir = args, run_dir
        self.ports = {'smtp': int(agent['AGENT_PORT_BASE']) + 36}
        bin_dir = args.bin_dir.resolve()
        self.binaries = {k: (bin_dir / name).resolve() for k, name in
                         (('smtp', 'smtpsServer'), ('client', 'smtp_client'))}
        if not bin_dir.is_relative_to(WORKTREE) or not all(
            p.is_relative_to(WORKTREE) and p.is_file() and os.access(p, os.X_OK) for p in self.binaries.values()
        ):
            raise ValueError('--bin-dir must contain the two executable worktree binaries')
        cache = bin_dir / 'CMakeCache.txt'
        if cache.is_file():
            build = cache.read_text(errors='replace')
            if not re.search(r'^CMAKE_BUILD_TYPE:[^=\n]+=Release$', build, re.M):
                raise ValueError('--bin-dir must use a Release build')
            if ('segment-16' in args.arms and
                not re.search(r'^ENABLE_LOCAL_SEGMENT_STORAGE:[^=\n]+=(?:ON|TRUE|1)$', build, re.M)):
                raise ValueError('segment-16 requires a build with ENABLE_LOCAL_SEGMENT_STORAGE=ON')

        db = json.loads((WORKTREE / 'config/db_config.json').read_text())
        if (not isinstance(db, dict) or db.get('database') != agent['AGENT_DB'] or
            db.get('achieve') != 'mysql' or db.get('host') not in ('localhost', LOOPBACK) or
            type(db.get('port')) is not int or not 1 <= db['port'] <= 65535 or
            not isinstance(db.get('user'), str) or not db['user'] or
            not isinstance(db.get('password'), str) or db.get('nodes')):
            raise ValueError('expected a single worktree MySQL schema on loopback')
        db = {key: db[key] for key in ('achieve', 'user', 'password', 'port', 'database')}
        db.update(host=LOOPBACK, initialize_script='', initial_pool_size=args.db_pool, max_pool_size=args.db_pool)
        self.db_config = run_dir / 'db.json'
        with os.fdopen(os.open(self.db_config, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), 'w') as out:
            # Only the SMTP child gets the requested connector; the trusted source
            # and the mysql CLI's target/credentials stay unchanged.
            json.dump(dict(db, achieve=args.connector), out)
        self.database = db['database']
        self.db_port = db['port']
        self.client_env = {k: v for k, v in os.environ.items()
                           if k not in (EXPERIMENT_ENV, MYSQL_OPS_ENV) and not k.lower().endswith('_proxy') and
                           not k.upper().startswith('MYSQL_')}
        self.client_env.update(NO_PROXY='localhost,127.0.0.1', TMPDIR=str(run_dir))
        self.env = dict(self.client_env, PROTORELAY_SMTP_TIMING_EVERY=str(args.sample_every))
        if args.experiment_mode:
            self.env[EXPERIMENT_ENV] = args.experiment_mode
        if args.mysql_native_ops:
            self.env[MYSQL_OPS_ENV] = '1'
        mysql = shutil.which('mysql')
        if not mysql:
            raise ValueError('mysql client must be installed')
        self.sql_cmd = [mysql, '--no-defaults', '--protocol=TCP', f'--host={LOOPBACK}',
                        f'--port={self.db_port}', f'--user={db["user"]}', f'--database={self.database}',
                        '--local-infile=0', '-BN', '--connect-timeout=5']
        self.sql_env = dict(self.client_env, MYSQL_PWD=db['password'],
                            MYSQL_TEST_LOGIN_FILE=str(run_dir / 'no-login-file'))
        self.hashed = '!'  # No client logs into a fixture; don't provision a usable password.

    def tune_server_config(self, config, resources):
        config['transport'].update(worker_thread_count=self.args.workers, io_thread_count=self.args.io_threads)
        if self.args.connection_sweep:
            # Keep the default 64-write admission cap from truncating the load
            # before it reaches either DB path. Both arms use the same bound.
            resources['storage']['local']['max_pending_commits'] = max(SWEEP_CLIENTS)

    def smtp_load(self, clients, count, sender, recipients, warmup=False):
        args = self.args
        return run_smtp_load(self.binaries['client'], self.ports['smtp'], self.run_dir, self.client_env,
                             clients, count, sender, recipients,
                             smtp_mode=(args.smtp_mode or 'reuse-seq') if not warmup else 'reuse-seq',
                             attachment_kib=args.attachment_kib, io_threads=None if warmup else args.client_io_threads,
                             connection_stats=args.connection_sweep,
                             setup_stats=bool(args.smtp_mode) and not warmup and args.offered_rate is None,
                             allow_451=args.allow_451, offered_rate=None if warmup else args.offered_rate)

    def verify_accepted_rows(self, root, batch, sender, attempted, smtp):
        expected = attempted
        if smtp['smtp_451']:
            # The client reports exact 250/451 totals but not which recipient had
            # each 451. Cap each recipient's rows by its attempted count and
            # still require exact aggregate 250, unique IDs and INBOX membership.
            rows = self.sql('SELECT r.recipient,COUNT(*) FROM mail_recipients r '
                            f"WHERE r.sender='{sender}' GROUP BY r.recipient;")
            expected = Counter({recipient: int(n) for recipient, n in
                                (line.split('\t') for line in rows.splitlines())})
            if (sum(expected.values()) != smtp['ok'] or
                any(n <= 0 or n > attempted[recipient] for recipient, n in expected.items())):
                raise RuntimeError('451 workload did not reconcile with its confirmed MySQL rows')
        return len(self.verify_rows(root, batch, sender, expected).splitlines())

    def verify_uids(self, sender, verified):
        # UIDs are unique per mailbox, not globally. A missing, mismatched, or
        # out-of-range mapping must not contribute to the DISTINCT UID count.
        counts = self.sql('SELECT COUNT(*),COUNT(DISTINCT mm.id),COUNT(DISTINCT mu.mailbox_id,mu.uid) '
                          'FROM mail_recipients r JOIN mail_mailbox mm ON mm.mail_id=r.mail_id '
                          'LEFT JOIN imap_mailbox_uid mu ON mu.mail_mailbox_id=mm.id '
                          'AND mu.mailbox_id=mm.mailbox_id AND mu.uid BETWEEN 1 AND 4294967295 '
                          f"WHERE r.sender='{sender}';")
        if counts.split('\t') != [str(verified)] * 3:
            raise RuntimeError('expected one valid unique UID mapping per confirmed INBOX membership')
        return verified

    def run_case(self, clients, repeat, position, arm):
        args = self.args
        batch = ARMS[arm]
        count = clients * args.messages_per_client
        fixture = f'pipebench-{secrets.token_hex(12)}'
        root = self.run_dir / f'{clients}-{repeat}-{position}-{arm}'
        root.mkdir()
        sender = f'{fixture}-sender@{DOMAIN}'
        inboxes = inbox_count(args, clients)
        recipients = [f'{fixture}-r{i}@{DOMAIN}' for i in range(inboxes)]
        # Worker i sends to (i + message_index) % inboxes. Each round is uniform
        # because every allowed client level is a multiple of its cohort size.
        expected = Counter(dict.fromkeys(recipients, count // inboxes))
        params = dict(arm=arm, clients=clients, repeat=repeat, position=position, fixture=fixture,
                      connector=args.connector, db_experiment=args.experiment_mode, smtp_mode=args.smtp_mode or 'reuse-seq',
                      max_batch_records=batch, metadata_batch_limit=args.metadata_batch,
                      messages_per_client=args.messages_per_client,
                      messages=count, distribution=args.distribution, recipients=inboxes,
                      workers=args.workers, db_pool=args.db_pool, io_threads=args.io_threads,
                      sample_every=args.sample_every, attachment_kib=args.attachment_kib)
        if args.offered_rate is not None:
            params.update(offered_rate=args.offered_rate)
        emit(event='case_start', **params)
        if shutil.disk_usage(root).free < 128 * MIB + count * (8192 + 2048 * args.attachment_kib):
            raise RuntimeError('insufficient free scratch disk space for this workload')
        log_path = root / 'smtp-initial.log'
        smtp = {}
        with paced_verification_diagnostics(smtp), self.accounts(sender, expected):
            load_error = None
            warm_count = 0
            log_start = 0
            with self.server('smtp', root, batch, 'initial'):
                try:
                    startup = verify_startup(log_path.read_text(errors='replace'), args.experiment_mode,
                                             args.connector)
                    if args.warm_mailboxes:
                        warm = self.smtp_load(1, len(recipients), sender, recipients, warmup=True)
                        if warm['ok'] != len(recipients):
                            raise RuntimeError('serial mailbox warmup did not deliver every message')
                        warm_count = warm['ok']
                        expected.update(recipients)
                        log_start = log_path.stat().st_size
                    smtp.update(self.smtp_load(clients, count, sender, recipients))
                except (Exception, KeyboardInterrupt) as exc:
                    # Even a failed load should drain outstanding writes before fixture cleanup.
                    load_error = exc
            if load_error is not None:
                raise load_error
            verified_total = self.verify_accepted_rows(root, batch, sender, expected,
                                                       dict(smtp, ok=smtp['ok'] + warm_count))
            uid_total = self.verify_uids(sender, verified_total) if args.db_comparison else None
            verified = verified_total - warm_count
            uid_rows = uid_total - warm_count if uid_total is not None else None
            with log_path.open('rb') as log:
                log.seek(log_start)
                lines = log.read().decode(errors='replace').splitlines()
            metadata = metadata_batch_stats(lines, args.metadata_batch, count, smtp['ok'], warm_count,
                                            args.connection_sweep and args.allow_451, args.multi_row)
            sql_ops = mysql_native_ops(lines, args.mysql_native_ops, verified_total)
            timing = timing_stats(lines)
            if args.finalizer:
                samples = (warm_count + count) // args.sample_every - warm_count // args.sample_every
                if (samples <= 0 or timing['samples'] != samples or timing['malformed_samples'] or
                    timing['incomplete_samples'] or not timing['complete_no_retry'] or
                    timing['finalizer_routes'][args.finalizer] != samples):
                    raise RuntimeError(f'SMTP trace did not prove {samples} {args.finalizer} finalizers: '
                                       f'{timing["finalizer_routes"]}')
            if args.experiment_mode == 'async-mailbox' and args.sample_every:
                proof = timing['async_mailbox_trace']
                deferred = proof['deferred_mailbox_samples']
                released = proof['primary_released_samples']
                if (args.connector == 'mariadb' and (not deferred or not released) or
                    args.connector == 'mysql' and (deferred or released)):
                    raise RuntimeError('SMTP samples did not confirm the requested blocking/async distinction')
            # MariaDB Connector does not currently expose the same structured
            # MySQL snapshot. Zero matched strings would not imply no deadlocks.
            deadlocks = sum(line.count('errno: 1213') for line in lines) if args.connector == 'mysql' else None
        result = dict(params, data_250=smtp['ok'], smtp_451=smtp['smtp_451'], mysql_deadlocks=deadlocks,
                      warmup_verified=warm_count, db_rows=verified, distinct_ids=verified, inbox_rows=verified, uid_rows=uid_rows,
                      outbox_rows=0, smtp=smtp, db_startup=startup, metadata_batch_stats=metadata, mysql_native_ops=sql_ops,
                      smtp_msg_s=round(smtp['ok'] / smtp['elapsed'], 2), server_timing=timing)
        if 'paced' in smtp:
            result['paced'] = smtp.pop('paced')
        emit(event='case_result', **result)
        for subdir in ('mail', 'attachments', 'segments'):
            path = root / subdir
            if path.exists():
                shutil.rmtree(path)
        return result

    def run(self):
        args = self.args
        pacing = {} if args.offered_rate is None else dict(offered_rate=args.offered_rate)
        emit(event='run', worktree=str(WORKTREE), run_dir=str(self.run_dir), logs_retained=args.keep_logs,
             binary_dir=str(args.bin_dir.resolve()), smtp_host=LOOPBACK, smtp_port=self.ports['smtp'],
             db_host=LOOPBACK, db_port=self.db_port, database=self.database, inbound_ack_mode='after_persist',
             connector=args.connector, db_experiment=args.experiment_mode, metadata_batch_limit=args.metadata_batch,
             external_delivery=False, clients=args.clients, arms=args.arms, repeats=args.repeats,
             messages_per_client=args.messages_per_client, planned_messages=args.planned_messages,
             attachment_kib=args.attachment_kib, allow_451=args.allow_451, warm_mailboxes=args.warm_mailboxes,
             connection_sweep=args.connection_sweep, distribution=args.distribution,
             client_io_threads=1 if pacing else args.client_io_threads, smtp_mode=args.smtp_mode or 'reuse-seq',
             mysql_native_ops=args.mysql_native_ops,
             file_max_pending_commits=max(SWEEP_CLIENTS) if args.connection_sweep else None,
             workers=args.workers, db_pool=args.db_pool, io_threads=args.io_threads,
             sample_every=args.sample_every, batch_wait_ms=args.batch_wait_ms,
             max_segment_bytes=args.max_segment_bytes, log_level='info',
             teardown='wait for full SMTP exit' if args.wait_for_process_exit else 'stop after SMTP drain',
             smtp_latency=('accepted transaction; excludes preconnected setup' if pacing else
                           'accepted transaction; first message includes connect and EHLO'),
             data_ack_latency='client terminator write complete to parsed final DATA 250', **pacing)
        results = defaultdict(list)
        for clients in args.clients:
            for r in range(args.repeats):
                offset = r % len(args.arms)
                for position, arm in enumerate(args.arms[offset:] + args.arms[:offset], 1):
                    results[clients, arm].append(self.run_case(clients, r + 1, position, arm))
        for (clients, arm), rows in results.items():
            paced_summary = {}
            if pacing:
                paced_summary['paced'] = dict(pacing, median_ack_msg_s=statistics.median(
                    row['paced']['ack_msg_s'] for row in rows))
            emit(event='summary', clients=clients, arm=arm, repeats=len(rows),
                 connector=args.connector, db_experiment=args.experiment_mode, distribution=args.distribution,
                 median_smtp_msg_s=statistics.median(row['smtp_msg_s'] for row in rows),
                 median_smtp_p50_ms=statistics.median(row['smtp']['p50_ms'] for row in rows),
                 median_smtp_p99_ms=statistics.median(row['smtp']['p99_ms'] for row in rows),
                 median_data_ack_p50_ms=statistics.median(row['smtp']['data_ack_p50_ms'] for row in rows),
                 median_data_ack_p99_ms=statistics.median(row['smtp']['data_ack_p99_ms'] for row in rows),
                 **paced_summary)


def main():
    args = arguments()
    if args.connection_sweep:
        soft_limit, _ = resource.getrlimit(resource.RLIMIT_NOFILE)
        # The server can hold a socket and a body-file descriptor per session,
        # plus pool and event-loop descriptors. The limit is inherited by both children.
        needed = 2 * args.clients[0] + args.db_pool + 64
        if soft_limit != resource.RLIM_INFINITY and soft_limit < needed:
            raise ValueError(f'connection sweep needs an open-file soft limit of at least {needed} (got {soft_limit})')
    agent = agent_settings()
    tmp_root = Path(agent['AGENT_TMP_ROOT'])
    allowed_tmp = Path('/tmp').resolve()
    if (not tmp_root.is_absolute() or tmp_root.is_symlink() or not tmp_root.is_dir() or
        not tmp_root.resolve().is_relative_to(allowed_tmp) or tmp_root.resolve() == allowed_tmp or
        tmp_root.stat().st_uid != os.getuid()):
        raise ValueError('expected an owned, non-symlink worktree scratch root beneath /tmp')
    # Match the longer harness's lock because both use the same SMTP port and test schema.
    flags = os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW
    with os.fdopen(os.open(tmp_root / '.local-segment-bench.lock', flags, 0o600), 'r+') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as exc:
            raise RuntimeError('another local segment/pipeline benchmark is active in this worktree') from exc
        run_dir = Path(tempfile.mkdtemp(prefix='smtp-pipeline-', dir=tmp_root)).resolve()
        try:
            PipelineBench(args, agent, run_dir).run()
        finally:
            if args.keep_logs:
                for path in run_dir.iterdir():
                    if path.is_dir():
                        for child in path.iterdir():
                            if child.is_dir():
                                shutil.rmtree(child)
                            elif child.name != 'smtp-initial.log':
                                child.unlink()
                    else:
                        path.unlink()
            else:
                shutil.rmtree(run_dir)


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    try:
        main()
    except subprocess.TimeoutExpired:
        print('benchmark failed: child process timed out', file=sys.stderr)
        sys.exit(1)
    except (KeyError, OSError, ValueError, RuntimeError) as exc:
        print(f'benchmark failed: {exc}', file=sys.stderr)
        sys.exit(1)
    except KeyboardInterrupt:
        sys.exit(130)
