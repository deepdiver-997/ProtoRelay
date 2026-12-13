#!/usr/bin/env python3
"""Matched stock vs durable-spool SMTP load on an isolated loopback fixture.

Run in the segment-enabled Release worktree. JSONL separates client DATA 250s,
committed INBOX visibility, and the spool's later local publication checkpoint.
"""

import argparse
from bisect import bisect_right
from collections import Counter
from concurrent.futures import ThreadPoolExecutor, TimeoutError
from contextlib import contextmanager
import ctypes
import imaplib
import os
from pathlib import Path
import re
import select
import signal
import subprocess
import sys
import time
from typing import NamedTuple, Optional

sys.dont_write_bytecode = True
from local_segment_bench import expected_body
from smtp_durable_spool_test import LOOPBACK, MARKERS, SENDER, WORKTREE, interrupt, isolated_probe, require, stop
from smtp_pipeline_bench import KEY_VALUE, emit, paced_verification_diagnostics, run_smtp_load

CLIENTS = 64
MESSAGES = 4096
WARMUP = 64
RATES = (500, 1500, 3500)
POLL_S = .05
DRAIN_S = 30
ARMS = ('stock', 'spool')
SPOOL_EVENT = re.compile(r'\bSMTP_DURABLE_(ACK|PUBLISHED) seq=(\d+)\b')
PROFILE_MARKER = re.compile(r'\bSMTP_DURABLE_PROFILE\s+')


class Sample(NamedTuple):
    started: float
    ended: float
    visible: int
    system: Optional[dict] = None


class WallProjection(NamedTuple):
    monotonic: float
    unix_us: int

    @classmethod
    def now(cls):
        before = time.monotonic()
        wall_us = time.time_ns() // 1000
        return cls((before + time.monotonic()) / 2, wall_us)

    def at(self, when):
        return self.unix_us + round((when - self.monotonic) * 1_000_000)


def process_cpu_reader():
    # A live cumulative counter, without forking `ps` every poll (those child
    # waits would also contaminate smtp_client's RUSAGE_CHILDREN accounting).
    if sys.platform == 'darwin':
        try:
            usage = ctypes.CDLL('/usr/lib/libproc.dylib').proc_pid_rusage
            timebase = ctypes.CDLL(None).mach_timebase_info
        except (OSError, AttributeError):
            return lambda pid: None
        usage.argtypes = (ctypes.c_int, ctypes.c_int, ctypes.c_void_p)
        usage.restype = ctypes.c_int
        timebase.argtypes = (ctypes.c_void_p,)
        timebase.restype = ctypes.c_int
        ratio = (ctypes.c_uint32 * 2)()
        if timebase(ratio) != 0 or ratio[0] == 0 or ratio[1] == 0:
            return lambda pid: None

        def read(pid):
            # RUSAGE_INFO_V0 starts with a 16-byte UUID, then user and system Mach ticks.
            stats = (ctypes.c_uint64 * 16)()
            return (stats[2] + stats[3]) * ratio[0] // (1000 * ratio[1]) if usage(pid, 0, stats) == 0 else None

        return read
    if sys.platform.startswith('linux'):
        hz = os.sysconf('SC_CLK_TCK')

        def read(pid):
            try:
                tail = Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()
                return (int(tail[11]) + int(tail[12])) * 1_000_000 // hz
            except (OSError, ValueError, IndexError):
                return None

        return read
    return lambda pid: None


@contextmanager
def visibility_reader(targets, baseline, count, system_pids=None):
    # The trigger advances UIDNEXT in the same transaction as the INBOX link.
    # Read on an independent autocommit connection; final reconciliation still
    # checks exact rows and UID maps. Optional private MySQL counters share this poll.
    db = targets[0].db
    ids = ','.join(str(target.mailbox) for target in targets)
    initial = sum(target.first_uid for target in targets) + baseline
    sensors = ('Innodb_row_lock_waits', 'Innodb_row_lock_time') if system_pids is not None else ()
    counters = ''.join(f", (SELECT variable_value FROM performance_schema.global_status "
                       f"WHERE variable_name='{name}')" for name in sensors)
    query = f'SELECT SUM(uidnext){counters} FROM imap_mailbox_state WHERE mailbox_id IN ({ids});\n'
    read_cpu = process_cpu_reader() if system_pids is not None else None
    with subprocess.Popen(db.command, env=db.env, text=True, bufsize=1,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as proc:
        def sample():
            before = time.monotonic()
            proc.stdin.write(query)
            proc.stdin.flush()
            require(select.select([proc.stdout], [], [], 3)[0], 'publication count query timed out')
            fields = proc.stdout.readline().strip().split('\t')
            after = time.monotonic()
            require(len(fields) == 1 + len(sensors) and fields[0].isdecimal(),
                    'missing committed INBOX UIDNEXT from private MySQL')
            visible = int(fields[0]) - initial
            require(0 <= visible <= count, 'committed INBOX count differs from expected cohort')
            system = None
            if read_cpu is not None:
                system = dict(smtp_cpu_us=read_cpu(system_pids[0]), mysqld_cpu_us=read_cpu(system_pids[1]),
                              mysql_innodb_row_lock_waits=int(fields[1]) if fields[1].isdecimal() else None,
                              mysql_innodb_row_lock_time_ms=int(fields[2]) if fields[2].isdecimal() else None)
                after = time.monotonic()
            return Sample(before, after, visible, system)

        try:
            yield sample
        finally:
            stop(proc)


def publication_stats(samples, start, finish, count):
    require(samples[0].visible == 0 and samples[-1].visible == count and
            all(a.visible <= b.visible for a, b in zip(samples, samples[1:])),
            'publication samples did not start at zero, increase, and reach the full cohort')
    before = max((s.visible for s in samples if s.ended <= finish), default=0)
    after = min(s.visible for s in samples if s.started >= finish)
    final_index = next(i for i, s in enumerate(samples) if s.visible == count)
    last_missing = samples[final_index - 1]
    first_full = samples[final_index]
    first = next(s for s in samples if s.visible * 10 >= count)
    last = next(s for s in samples if s.visible * 10 >= count * 9)
    interval = (last.ended + last.started - first.ended - first.started) / 2
    # All DATA 250s are in by client exit. Use only reads entirely after exit
    # and below full visibility, so the estimate excludes arrivals and idle
    # time after drain. Require at least two poll intervals and progress.
    tail = [s for s in samples if s.started >= finish and s.visible < count]
    tail_estimate = None
    if len(tail) >= 3 and tail[-1].visible > tail[0].visible:
        lo, hi = tail[0], tail[-1]
        elapsed = (hi.ended + hi.started - lo.ended - lo.started) / 2
        if elapsed > 0:
            tail_estimate = dict(visible_msg_s=round((hi.visible - lo.visible) / elapsed, 2),
                                 elapsed_ms=round(elapsed * 1000, 2), samples=len(tail),
                                 backlog_range=[count - lo.visible, count - hi.visible])
    crossing_rate = round((last.visible - first.visible) / interval, 2) if interval > 0 else None
    return dict(
        visible_10pct_to_90pct_crossing_msg_s=crossing_rate,
        visible_10_to_90_msg_s=crossing_rate,  # Legacy alias; not a sending-phase rate.
        backlogged_tail_estimate=tail_estimate,
        client_exit_ms=round((finish - start) * 1000, 2),
        unpub_at_client_exit=[count - after, count - before],
        drain_after_client_exit_ms=[round(max(0., last_missing.started - finish) * 1000, 2),
                                    round(max(0., first_full.ended - finish) * 1000, 2)],
        time_to_full_observed_ms=round((first_full.ended - start) * 1000, 2),
        samples=[[round((s.started - start) * 1000, 3), round((s.ended - start) * 1000, 3), s.visible]
                 for s in samples],
    )


def publication_phases(samples, clock, start, finish, progress, count):
    data, ack = progress['data_us'], progress['ack_us']
    require(clock.at(start) <= progress['epoch_us'] <= data[0] <= data[-1] <= ack[-1] <= clock.at(finish),
            'paced client timestamps do not align to the measured local process')
    # Nearest-rank landmarks of actual DATA completion, not of SQL visibility
    # or of nominal arrivals. Keep both query bounds inside the phase.
    data_lo, data_hi = data[(count + 9) // 10 - 1], data[(count * 9 + 9) // 10 - 1]
    arrivals = [s for s in samples if clock.at(s.started) >= data_lo and clock.at(s.ended) <= data_hi]
    # The final 250 proves the entire cohort was accepted before the tail.
    # Stopping before the first full observation avoids counting idle time.
    tail = [s for s in samples if clock.at(s.started) >= ack[-1] and s.visible < count]

    def estimate(phase):
        if len(phase) < 3:  # Require at least two complete poll intervals.
            return None
        lo, hi = phase[0], phase[-1]
        lo_us, hi_us = (clock.at((s.started + s.ended) / 2) for s in (lo, hi))
        elapsed = hi_us - lo_us
        if elapsed <= 0:
            return None
        n_data = bisect_right(data, hi_us) - bisect_right(data, lo_us)
        n_ack = bisect_right(ack, hi_us) - bisect_right(ack, lo_us)
        n_sql = hi.visible - lo.visible
        result = dict(start_us=lo_us, end_us=hi_us, samples=len(phase), elapsed_ms=elapsed / 1000,
                      data_written=n_data, data_250=n_ack, sql_visible_delta=n_sql,
                      data_msg_s=round(n_data * 1_000_000 / elapsed, 2),
                      data_250_msg_s=round(n_ack * 1_000_000 / elapsed, 2),
                      sql_visible_msg_s=round(n_sql * 1_000_000 / elapsed, 2))
        if lo.system is not None and hi.system is not None:
            # Keep unsupported or nonmonotonic counters unknown, not zero.
            result['system_deltas'] = {
                key: end - begin if begin is not None and end is not None and end >= begin else None
                for key, begin in lo.system.items() for end in (hi.system[key],)
            }
        return result

    after = estimate(tail)
    if after is not None:
        after['backlog_range'] = [count - tail[0].visible, count - tail[-1].visible]
    return dict(data_landmarks_us=dict(first=data[0], pct10=data_lo, pct90=data_hi, last=data[-1],
                                       last_250=ack[-1]),
                phases=dict(during_data=estimate(arrivals), backlogged_after_data=after))


def profile_stats(log, phases):
    windows = []
    # A live read may end with a partial log line. Exclude it entirely.
    for line in log.rpartition('\n')[0].splitlines():
        marker = PROFILE_MARKER.search(line)
        if not marker:
            continue
        payload = line[marker.end():].strip()
        pairs = KEY_VALUE.findall(payload)
        fields = dict(pairs)
        require(len(fields) == len(pairs) == len(payload.split()) and {'start_us', 'end_us'} <= fields.keys(),
                'malformed SMTP_DURABLE_PROFILE window')
        fields = {key: int(value) for key, value in fields.items()}
        start_us, end_us = fields.pop('start_us'), fields.pop('end_us')
        require(0 < start_us < end_us and (not windows or start_us >= windows[-1][1])
                and fields and all(value >= 0 for value in fields.values()),
                'invalid or overlapping SMTP_DURABLE_PROFILE windows')
        windows.append((start_us, end_us, fields))

    result = {}
    for name, phase in phases.items():
        included = [(start, end, fields) for start, end, fields in windows if phase is not None
                    and phase['start_us'] <= start < end <= phase['end_us']]
        if not included:
            result[name] = None
            continue
        total = Counter()
        for _, _, fields in included:
            total.update(fields)
        result[name] = dict(windows=len(included), covered_us=sum(end - start for start, end, _ in included),
                            totals=dict(total))
    return dict(windows_seen=len(windows), phases=result)


def drive(case, server, baseline, count, rate, clients, *, targets=None, profile_system=False):
    probe = case.probe
    targets = targets or [case]

    def load():
        result = run_smtp_load(probe.bin_dir / 'smtp_client', probe.ports['smtp'], case.root, probe.env,
                               clients, count, SENDER, [target.recipient for target in targets], offered_rate=rate,
                               connection_stats=True, paced_progress=True)
        return result, result['paced_progress']['client_exit_monotonic']

    pids = (server.proc.pid, case.db.process.pid) if profile_system else None
    with visibility_reader(targets, baseline, count, pids) as sample, ThreadPoolExecutor(max_workers=1) as pool:
        samples = [sample()]
        require(samples[0].visible == 0, 'publication measurement did not start after warmup drain')
        clock = WallProjection.now()
        start = time.monotonic()
        running = pool.submit(load)
        result = None
        next_sample = start + POLL_S
        while True:
            delay = max(0., next_sample - time.monotonic())
            if result is None:
                try:
                    result, finish = running.result(timeout=delay)
                except TimeoutError:
                    pass
            elif delay:
                time.sleep(delay)
            with paced_verification_diagnostics(result or {}):
                server.alive()
                samples.append(sample())
                next_sample = samples[-1].ended + POLL_S
                if result is not None:
                    if samples[-1].visible == count:
                        publication = publication_stats(samples, start, finish, count)
                        publication.update(publication_phases(samples, clock, start, finish,
                                                              result.pop('paced_progress'), count))
                        return result, publication
                    require(samples[-1].ended - finish < DRAIN_S, 'SQL publication did not drain in time')


def verify_spool_log(server, case, spool, rows, warm):
    server.alive()
    log = server.log.read_text(errors='replace')
    ready = re.findall(r'\bSMTP_DURABLE_READY recipient=(\S+)', log)
    matches = {kind: pattern.findall(log) for kind, pattern in MARKERS.items()}
    if not spool:
        require(not ready and not any(matches.values()), 'stock arm produced durable spool events')
        return None
    total = len(rows)
    require(ready == [case.recipient] and not matches['BLOCKED'], 'unexpected spool startup or pause marker')
    require([(int(seq), int(mail_id)) for seq, mail_id in matches['ACK']] ==
            [(i, row.mail_id) for i, row in enumerate(rows, 1)], 'durable ACK IDs did not match the UID-ordered SQL rows')
    require([(int(seq), int(replayed)) for seq, replayed in matches['PUBLISHED']] ==
            [(i, 0) for i in range(1, total + 1)], 'missing, duplicate, or replayed checkpoint in no-crash cell')
    source = {}
    attempts = Counter()
    for seq_str, origin in matches['PUBLISH_START']:
        seq = int(seq_str)
        require(1 <= seq <= total, 'publish attempt outside the durable cohort')
        if seq > warm:
            attempts[origin] += 1
            source.setdefault(seq, origin)
    require(len(source) == total - warm, 'some measured records never attempted publication')
    pending = peak = 0
    for event, seq in SPOOL_EVENT.findall(log):
        if int(seq) > warm:
            pending += 1 if event == 'ACK' else -1
            require(pending >= 0, 'checkpoint marker appeared before durable acceptance')
            peak = max(pending, peak)
    require(pending == 0, 'durable checkpoint count did not match durable acceptance')
    return dict(first_attempt=dict(Counter(source.values())), attempts=dict(attempts),
                retries=sum(attempts.values()) - len(source), peak_ack_minus_checkpoint_markers=peak)


def verify_pilot_body(case, rows):
    with case.server('imap', 'pilot'), imaplib.IMAP4(LOOPBACK, case.probe.ports['imap'], timeout=6) as imap:
        require(imap.login(case.recipient, case.probe.imap_password)[0] == 'OK', 'pilot IMAP login failed')
        require(imap.select('INBOX', readonly=True) == ('OK', [str(len(rows)).encode()]),
                'pilot IMAP INBOX count differs from the verified SQL count')
        expected = expected_body(SENDER, case.recipient, 0)
        for row in (rows[0], rows[-1]):
            status, data = imap.uid('FETCH', str(row.uid), '(BODY.PEEK[])')
            literals = [part[1] for part in data if isinstance(part, tuple)]
            require(status == 'OK' and len(literals) == 1 and literals[0] in (expected, expected + b'\r\n'),
                    'pilot IMAP did not read back the smtp_client MIME bytes')


def input_window_stats(paced, count):
    return dict(data_in_window_s=round(paced['data_in_window'] * 1000 / paced['schedule_ms'], 2),
                input_window_fidelity=paced['data_in_window'] >= .99 * count and paced['mail_lag_p99_ms'] <= 5)


def run_cell(probe, arm, rate, count, round_number, *, pilot, clients=CLIENTS):
    spool = arm == 'spool'
    case = probe.new_case(f'load-{round_number}-{rate}-{arm}', recipient_label='load')
    with case.server('smtp', 'measure', spool=spool) as server:
        warm = run_smtp_load(probe.bin_dir / 'smtp_client', probe.ports['smtp'], case.root, probe.env,
                             1, WARMUP, SENDER, [case.recipient])
        require(warm['ok'] == WARMUP, 'warmup responses did not reconcile')
        if spool:
            server.wait_markers('PUBLISHED', WARMUP)
        warm_rows = case.snapshot(WARMUP)
        smtp, publication = drive(case, server, WARMUP, count, rate, clients)
        paced = smtp['paced']
        require(smtp['ok'] == count and paced['accepted'] == count, 'measured responses did not reconcile')
        total = WARMUP + count
        if spool:
            server.wait_markers('PUBLISHED', total)
        rows = case.snapshot(total)
        require(rows[:WARMUP] == warm_rows, 'publication changed the warmup identities')
        checkpoint = verify_spool_log(server, case, spool, rows, WARMUP)
        if pilot:
            verify_pilot_body(case, rows)
    emit(event='cell', arm=arm, rate=rate, round=round_number, clients=clients, messages=count, warmup=WARMUP,
         verified=len(rows) - WARMUP, smtp=smtp, publication=publication, spool=checkpoint,
         subject_projection=dict(Counter(row.subject for row in rows)), imap_body_samples=2 if pilot else 0,
         **input_window_stats(paced, count))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, default=WORKTREE / 'build/segment')
    parser.add_argument('--quick', action='store_true', help='one 128-mail cell per arm at 500/s')
    args = parser.parse_args()
    count = 128 if args.quick else MESSAGES
    orders = [((RATES[0],), ARMS)] if args.quick else [(RATES, ARMS), (RATES[::-1], ARMS[::-1])]
    failed = 0
    with isolated_probe(args.bin_dir, extra_binaries=('smtp_client',)) as probe:
        for round_number, (rates, arms) in enumerate(orders, 1):
            for rate in rates:
                for arm in arms:
                    emit(event='start', arm=arm, rate=rate, round=round_number, messages=count)
                    try:
                        run_cell(probe, arm, rate, count, round_number, pilot=args.quick)
                    except (OSError, RuntimeError, subprocess.SubprocessError, imaplib.IMAP4.error) as exc:
                        failed += 1
                        emit(event='invalid', arm=arm, rate=rate, round=round_number, reason=str(exc))
    return int(bool(failed))


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except (KeyError, OSError, RuntimeError, subprocess.SubprocessError, ValueError) as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        sys.exit(1)
