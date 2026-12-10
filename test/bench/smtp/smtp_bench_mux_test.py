"""Loopback contract test for SMTP benchmark transports and protocol timings."""

import asyncio
import math
import re
import subprocess
import sys


PACED_PREFIX = 'SMTP_PACED_V1 '


def parse_paced(line):
    counts = ('offered_rate scheduled connected_lanes mail_started data_written accepted '
              'mail_in_window data_in_window accepted_in_window').split()
    timings = ('schedule_ms confirm_elapsed_ms mail_lag_p50_ms mail_lag_p99_ms '
               'due_data_p50_ms due_data_p99_ms due_ack_p50_ms due_ack_p99_ms').split()
    pairs = [field.split('=', 1) for field in line[len(PACED_PREFIX):].split()]
    fields = dict(pairs)
    assert len(pairs) == len(fields) and fields.keys() == set(counts + timings), line
    stats = {key: int(fields[key]) for key in counts}
    stats.update({key: float(fields[key]) for key in timings})
    assert all(value >= 0 for value in stats.values()), line
    assert all(math.isfinite(stats[key]) for key in timings), line
    return stats


async def exercise(cli, driver, sessions, messages, continue_on_failure=False, mode='multiplex',
                   offered_rate=None):
    tasks = []
    accepted_connections = 0

    def on_connection(reader, writer):
        nonlocal accepted_connections
        accepted_connections += 1
        tasks.append(asyncio.create_task(handle(accepted_connections, reader, writer)))

    async def handle(number, reader, writer):
        try:
            await driver(number, reader, writer)
        finally:
            writer.close()
            await writer.wait_closed()

    async with await asyncio.start_server(on_connection, '127.0.0.1', 0) as server:
        port = server.sockets[0].getsockname()[1]
        args = ['--host', '127.0.0.1', '--port', str(port), '--time-data-ack',
                '--t', str(sessions), '--msgs', str(messages)]
        args.append('--pipe' if mode == 'reuse-pipe' else '--seq')
        if mode != 'new-seq':
            args.append('--reuse')
        args.extend(('--client-io-threads', '1') if mode == 'multiplex' else ('--time-connection-setup',))
        if continue_on_failure:
            args.append('--continue-on-failure')
        if offered_rate is not None:
            args.extend(('--offered-rate', str(offered_rate)))
        client = await asyncio.create_subprocess_exec(cli, *args, stdout=asyncio.subprocess.PIPE,
                                                      stderr=asyncio.subprocess.PIPE)
        try:
            stdout, stderr = await asyncio.wait_for(client.communicate(), 9)
            await asyncio.wait_for(asyncio.gather(*tasks), 2)
        finally:
            if client.returncode is None:
                client.kill()
                await client.wait()
    assert not stderr, stderr
    text = stdout.decode()
    pipe = 'Y' if mode == 'reuse-pipe' else 'N'
    reuse = 'N' if mode == 'new-seq' else 'Y'
    threads = 1 if mode == 'multiplex' else sessions
    assert text.startswith(f'pipe={pipe} reuse={reuse} threads={threads} '), text
    if mode == 'multiplex':
        assert f'client_transport=multiplex sessions={sessions} ' in text, text
    lines = text.splitlines()
    paced = [line for line in lines if line.startswith(PACED_PREFIX)]
    normal = '\n'.join(line for line in lines if not line.startswith(PACED_PREFIX))
    values = {k: int(v) for k, v in re.findall(r'\b([a-z_0-9]+)=(\d+)\b', normal)}
    assert values['total'] == messages and values['data_ack_n'] == values['ok'], text
    assert len(paced) == (0 if offered_rate is None else 1), text
    if paced:
        stats = parse_paced(paced[0])
        assert stats['offered_rate'] == offered_rate and stats['scheduled'] == messages, text
        assert math.isclose(stats['schedule_ms'], 1000 * messages / offered_rate, abs_tol=.01), text
        assert stats['accepted'] == values['ok'], text
        assert stats['accepted'] <= stats['data_written'] <= stats['mail_started'] <= messages, text
        for metric, total in (('mail', 'mail_started'), ('data', 'data_written'), ('accepted', 'accepted')):
            assert stats[f'{metric}_in_window'] <= stats[total], text
        assert stats['accepted_in_window'] <= stats['data_in_window'] <= stats['mail_in_window'], text
        for metric in ('mail_lag', 'due_data', 'due_ack'):
            assert stats[f'{metric}_p50_ms'] <= stats[f'{metric}_p99_ms'], text
        values.update(stats)
    return client.returncode, values, accepted_connections


async def hello(reader, writer, finish=True):
    writer.write(b'220 test\r\n')
    await writer.drain()
    assert await reader.readline() == b'EHLO t\r\n'
    writer.write(b'25')
    await writer.drain()
    await asyncio.sleep(.001)
    writer.write(b'0-test\r\n')
    if finish:
        writer.write(b'250 PIPELINING\r\n')
    await writer.drain()


async def read_data(reader, writer, first=None):
    line = first if first is not None else await reader.readline()
    assert line.startswith(b'MAIL FROM:'), line
    writer.write(b'250 sender\r\n')
    await writer.drain()
    assert (await reader.readline()).startswith(b'RCPT TO:')
    writer.write(b'250 recipient\r\n')
    await writer.drain()
    assert await reader.readline() == b'DATA\r\n'
    writer.write(b'354 continue\r\n')
    await writer.drain()
    assert b'Subject: b\r\n' in await reader.readuntil(b'\r\n.\r\n')


async def blocking_timings(cli):
    async def fresh(number, reader, writer):
        await hello(reader, writer)
        await read_data(reader, writer)
        writer.write(b'250 accepted\r\n')
        await writer.drain()
        assert await reader.readline() == b'QUIT\r\n'
        writer.write(b'221 bye\r\n')
        await writer.drain()

    async def pipe(number, reader, writer):
        await hello(reader, writer)
        for _ in range(2):
            assert (await reader.readline()).startswith(b'MAIL FROM:')
            assert (await reader.readline()).startswith(b'RCPT TO:')
            assert await reader.readline() == b'DATA\r\n'
            try:
                unexpected = await asyncio.wait_for(reader.read(1), .02)
                raise AssertionError(f'unexpected input before 354: {unexpected!r}')
            except asyncio.TimeoutError:
                pass
            writer.write(b'250 sender\r\n250 recipient\r\n354 continue\r\n')
            await writer.drain()
            assert b'Subject: b\r\n' in await reader.readuntil(b'\r\n.\r\n')
            writer.write(b'250 accepted\r\n')
            await writer.drain()
        assert await reader.readline() == b'QUIT\r\n'
        writer.write(b'221 bye\r\n')
        await writer.drain()

    for mode, driver, expected_setup in (('new-seq', fresh, 2), ('reuse-pipe', pipe, 1)):
        code, stats, connections = await exercise(cli, driver, 1, 2, mode=mode)
        assert code == 0 and stats['ok'] == stats['data_ack_n'] == 2, stats
        assert connections == stats['setup_n'] == expected_setup, stats


async def expect_quiet(reader, seconds, phase):
    try:
        unexpected = await asyncio.wait_for(reader.read(1), seconds)
    except asyncio.TimeoutError:
        return
    raise AssertionError(f'unexpected SMTP input {phase}: {unexpected!r}')


async def paced_barrier_and_spacing(cli):
    sessions, messages, rate = 3, 6, 4
    all_connected, all_ehlo, released = asyncio.Event(), asyncio.Event(), asyncio.Event()
    readers = {}
    arrivals = []
    now = asyncio.get_running_loop().time

    async def peer(number, reader, writer):
        # Withhold all greetings until every active lane has connected, then
        # withhold the terminator of the last lane's multiline EHLO reply.
        if number == sessions:
            all_connected.set()
        await asyncio.wait_for(all_connected.wait(), 2)
        await hello(reader, writer, finish=number != sessions)
        readers[number] = reader
        if len(readers) == sessions:
            all_ehlo.set()
        if number == sessions:
            await asyncio.wait_for(all_ehlo.wait(), 2)
            await asyncio.gather(*(expect_quiet(r, .8, 'before the last EHLO terminator')
                                   for r in readers.values()))
            writer.write(b'250 PIPELINING\r\n')
            await writer.drain()
            released.set()
        else:
            await released.wait()

        while (line := await reader.readline()) != b'QUIT\r\n':
            arrivals.append(now())
            await read_data(reader, writer, line)
            writer.write(b'250 accepted\r\n')
            await writer.drain()
        writer.write(b'221 bye\r\n')
        await writer.drain()

    code, stats, connections = await exercise(cli, peer, sessions, messages, offered_rate=rate)
    assert code == 0 and connections == stats['connected_lanes'] == sessions, stats
    assert len(arrivals) == stats['mail_started'] == stats['data_written'] == stats['accepted'] == messages, stats
    # Inspect global wire arrivals, not just client-reported timing. Allow one
    # compressed gap and ample clock/scheduling slack around the nominal 250 ms.
    gaps = [right - left for left, right in zip(arrivals, arrivals[1:])]
    assert sum(gap >= .12 for gap in gaps) >= messages - 2, (gaps, stats)
    assert 1.05 <= arrivals[-1] - arrivals[0] <= 2.5, (gaps, stats)


async def paced_slow_ack(cli):
    messages = 3

    async def peer(number, reader, writer):
        await hello(reader, writer)
        for index in range(messages):
            await read_data(reader, writer)
            if index == 0:
                # Both later 50 ms slots are due while the sole lane is busy.
                await expect_quiet(reader, .4, 'before the first final DATA ACK')
            writer.write(b'250 accepted\r\n')
            await writer.drain()
        assert await reader.readline() == b'QUIT\r\n'
        writer.write(b'221 bye\r\n')
        await writer.drain()

    code, stats, connections = await exercise(cli, peer, 1, messages, offered_rate=20)
    assert code == 0 and connections == stats['connected_lanes'] == 1, stats
    assert stats['mail_started'] == stats['data_written'] == stats['accepted'] == messages, stats
    assert stats['accepted_in_window'] == 0 and stats['mail_in_window'] <= 1, stats
    assert stats['confirm_elapsed_ms'] - stats['schedule_ms'] >= 200, stats
    for percentile in ('p50', 'p99'):
        lag = stats[f'mail_lag_{percentile}_ms']
        data = stats[f'due_data_{percentile}_ms']
        ack = stats[f'due_ack_{percentile}_ms']
        assert 200 <= lag <= data <= ack, stats


async def paced_rejection(cli):
    messages = 3

    async def peer(number, reader, writer):
        assert number == 1, 'paced client reconnected after rejection'
        await hello(reader, writer)
        await read_data(reader, writer)
        writer.write(b'451 temporary failure\r\n')
        await writer.drain()
        line = await reader.readline()
        if line == b'QUIT\r\n':
            writer.write(b'221 bye\r\n')
            await writer.drain()
            line = await reader.readline()
        assert line == b'', f'unexpected SMTP input after rejection: {line!r}'

    code, stats, connections = await exercise(cli, peer, 1, messages, offered_rate=100000)
    assert code == 1 and connections == stats['connected_lanes'] == 1, stats
    assert stats['mail_started'] == stats['data_written'] == stats['smtp_451'] == 1, stats
    assert stats['accepted'] == stats['transport_fail'] == stats['other_smtp'] == 0, stats
    assert stats['fail'] == messages and stats['unattempted'] == messages - 1, stats


def paced_invalid_cli(cli):
    # No fake peer: each invocation must fail validation (exit 2), not enter
    # the transport and report a failed delivery (exit 1).
    base = ('--host', '127.0.0.1', '--port', '1', '--t', '2', '--msgs', '3')
    transport = ('--seq', '--reuse', '--client-io-threads', '1')
    paced = ('--offered-rate', '10')
    cases = [(f'invalid rate {value!r}', transport + ('--offered-rate',) + value, b'--offered-rate')
             for value in ((), ('0',), ('-1',), ('100001',), ('1.5',))]
    cases += [
        ('implicit reactor', ('--seq', '--reuse') + paced, b'--offered-rate'),
        ('multiple reactors', ('--seq', '--reuse', '--client-io-threads', '2') + paced, b'--offered-rate'),
        ('pipelining', transport + ('--pipe',) + paced, b'--client-io-threads'),
        ('no reuse', ('--seq', '--client-io-threads', '1') + paced, b'--client-io-threads'),
        ('hostname instead of literal loopback', transport + paced + ('--host', 'localhost'), b'--host'),
        ('non-loopback source', transport + paced + ('--local-ips', '0.0.0.0'), b'--client-io-threads'),
        ('continue after failure', transport + paced + ('--continue-on-failure',), b'--offered-rate'),
        ('zero messages', transport + paced + ('--msgs', '0'), b'--offered-rate'),
        ('message cap', transport + ('--offered-rate', '100000', '--msgs', '32769'), b'--offered-rate'),
        ('large cohort with attachment', transport + ('--offered-rate', '12000', '--msgs', '8193',
                                                       '--attachment-kib', '1'), b'--offered-rate'),
        ('large cohort without loopback', transport + ('--offered-rate', '12000', '--msgs', '32768',
                                                       '--host', '0.0.0.0'), b'--client-io-threads'),
        ('arrival window cap', transport + ('--offered-rate', '1', '--msgs', '61'), b'--offered-rate'),
    ]
    for name, args, diagnostic in cases:
        result = subprocess.run((cli, *base, *args), capture_output=True, timeout=3)
        evidence = (name, result.returncode, result.stdout, result.stderr)
        assert result.returncode == 2 and not result.stdout, evidence
        assert diagnostic in result.stderr and b'unknown option' not in result.stderr, evidence


async def main(cli):
    await blocking_timings(cli)
    # A one-thread client must connect all three lanes before any sees its greeting.
    all_connected = asyncio.Event()
    quotas = []

    async def concurrent(number, reader, writer):
        if number == 3:
            all_connected.set()
        await asyncio.wait_for(all_connected.wait(), 2)
        await hello(reader, writer)
        count = 0
        while (line := await reader.readline()) != b'QUIT\r\n':
            await read_data(reader, writer, line)
            # No new command until final DATA acknowledgement, even with a free reactor.
            try:
                unexpected = await asyncio.wait_for(reader.read(1), .02)
                raise AssertionError(f'unexpected SMTP input before ACK: {unexpected!r}')
            except asyncio.TimeoutError:
                pass
            writer.write(b'250 accepted\r\n')
            await writer.drain()
            count += 1
        quotas.append(count)
        writer.write(b'221 bye\r\n')
        await writer.drain()

    code, result, connections = await exercise(cli, concurrent, 3, 7)
    assert code == 0 and connections == 3 and result['peak_live'] == 3 and sorted(quotas) == [2, 2, 3], result
    assert result['ok'] == 7 and result['fail'] == 0 and result['quit_errors'] == 0, result

    async def rejection(number, reader, writer):
        await hello(reader, writer)
        await read_data(reader, writer)
        if number == 1:
            writer.write(b'451 temporary failure\r\n')
            await writer.drain()
            assert not await reader.read(1)
        else:
            writer.write(b'250 accepted\r\n')
            await writer.drain()
            assert await reader.readline() == b'QUIT\r\n'
            writer.write(b'550 bad QUIT\r\n')
            await writer.drain()

    code, result, connections = await exercise(cli, rejection, 1, 2, continue_on_failure=True)
    assert code == 1 and connections == 2 and result['smtp_451'] == result['ok'] == result['quit_errors'] == 1, result
    assert result['fail'] == 1 and result['unattempted'] == result['transport_fail'] == 0, result
    code, result, connections = await exercise(cli, rejection, 1, 2)
    assert code == 1 and connections == 1 and result['smtp_451'] == result['unattempted'] == 1, result
    assert result['fail'] == 2 and result['ok'] == result['transport_fail'] == 0, result

    async def stall(number, reader, writer):
        await hello(reader, writer)
        await read_data(reader, writer)
        assert not await reader.read(1)  # Missing final reply is a transport timeout, not a successful delivery.

    code, result, connections = await exercise(cli, stall, 1, 1)
    assert code == 1 and connections == 1 and result['fail'] == result['transport_fail'] == 1, result
    assert result['ok'] == result['smtp_451'] == result['unattempted'] == 0, result

    paced_invalid_cli(cli)
    await paced_barrier_and_spacing(cli)
    await paced_slow_ack(cli)
    await paced_rejection(cli)


if __name__ == '__main__':
    asyncio.run(main(sys.argv[1]))
