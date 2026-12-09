"""Loopback contract test for SMTP benchmark transports and protocol timings."""

import asyncio
import re
import sys


async def exercise(cli, driver, sessions, messages, continue_on_failure=False, mode='multiplex'):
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
    values = {k: int(v) for k, v in re.findall(r'\b([a-z_0-9]+)=(\d+)\b', text)}
    assert values['total'] == messages and values['data_ack_n'] == values['ok'], text
    return client.returncode, values, accepted_connections


async def hello(reader, writer):
    writer.write(b'220 test\r\n')
    await writer.drain()
    assert await reader.readline() == b'EHLO t\r\n'
    writer.write(b'25')
    await writer.drain()
    await asyncio.sleep(.001)
    writer.write(b'0-test\r\n250 PIPELINING\r\n')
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


if __name__ == '__main__':
    asyncio.run(main(sys.argv[1]))
