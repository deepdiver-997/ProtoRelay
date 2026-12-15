#!/usr/bin/env python3
"""Exercise v2 Webmail login, durable submission and readback on private MySQL."""

import argparse
from http.cookiejar import CookieJar
import json
from pathlib import Path
import signal
import subprocess
import sys
import urllib.request

sys.dont_write_bytecode = True
from smtp_durable_spool_test import (DOMAIN, LOOPBACK, WORKTREE, check_port, interrupt,
                                     isolated_probe, require, stop, wait_for)
from mail_config_fixture import resources_config, server_config, write_server_config


def check(probe):
    case = probe.new_case('webmail-config')
    reader = case.add_inbox('webmail-reader')
    port = int(probe.env['AGENT_PORT_BASE']) + 41
    check_port(port)
    check_port(probe.ports['smtp'])
    path = case.root / 'webmail.json'
    conf = server_config('webmail', [{'type': 'tcp', 'port': port}],
                         options={'external_delivery_enabled': False, 'webmail_node_id': 5,
                                  'persist_min_available_memory_mb': 0},
                         transport={'address': LOOPBACK, 'io_thread_count': 2, 'worker_thread_count': 2,
                                    'log_to_console': True, 'log_to_file': False})
    resources = resources_config(system_domain=DOMAIN, use_database=True, db_config_file=str(probe.db_config),
                                 storage={'local': {'mail_path': 'mail', 'attachment_path': 'attachments'}})
    write_server_config(path, conf, resources)

    def client():
        return urllib.request.build_opener(urllib.request.ProxyHandler({}),
                                           urllib.request.HTTPCookieProcessor(CookieJar()))

    log = case.root / 'webmail.log'
    with log.open('wb') as output:
        proc = subprocess.Popen([str(probe.bin_dir / 'webmailServer'), str(path)], cwd=case.root,
                                env=probe.env, stdout=output, stderr=subprocess.STDOUT)
        try:
            def api(browser, route, payload=None):
                request = urllib.request.Request(f'http://{LOOPBACK}:{port}{route}',
                    data=None if payload is None else json.dumps(payload).encode(),
                    headers={'Content-Type': 'application/json'})
                with browser.open(request, timeout=5) as response:
                    return response.status, json.load(response)

            sender, receiver = client(), client()

            def ready():
                require(proc.poll() is None, 'Webmail exited before listening')
                try:
                    return api(sender, '/api/health')[0] == 200
                except OSError:
                    return False

            wait_for(ready, 'standalone Webmail v2 config')
            for browser, address in ((sender, case.recipient), (receiver, reader.address)):
                require(api(browser, '/api/login', {'address': address, 'password': probe.imap_password})[0] == 200,
                        'standalone Webmail login failed')
            subject, body = 'typed Webmail submission', 'Local body from Webmail.'
            status, sent = api(sender, '/api/send', {'to': [reader.address], 'subject': subject, 'text': body})
            require(status == 202 and sent['status'] == 'accepted', 'private Webmail send was not accepted')
            route = f'/api/mailboxes/{reader.mailbox_id}/messages'
            status, page = api(receiver, route)
            require(status == 200 and page['total'] == 1, 'recipient cannot see the submitted message')
            status, detail = api(receiver, route + '/' + page['messages'][0]['id'])
            require(status == 200 and detail['body_available'] and detail['message']['subject'] == subject
                    and detail['body']['text'].rstrip('\r\n') == body, 'Webmail readback differs')
            check_port(probe.ports['smtp'])
        finally:
            stop(proc)
    print('PASS Webmail v2 config: private login, direct durable submission and exact body without SMTP', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, default=WORKTREE / 'build')
    args = parser.parse_args()
    with isolated_probe(args.bin_dir, extra_binaries=('webmailServer',)) as probe:
        check(probe)


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError) as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        sys.exit(1)
