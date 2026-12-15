#!/usr/bin/env python3
"""Standalone IMAP/POP3 default configs and reload, with no SMTP process."""

import argparse
from contextlib import closing
from copy import deepcopy
import imaplib
from pathlib import Path
import poplib
import signal
import socket
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from mail_config_fixture import resources_config, server_config, write_server_config
from smtp_durable_spool_test import (DOMAIN, LOOPBACK, SENDER, WORKTREE, check_port,
                                     interrupt, isolated_probe, require, sql, stop, wait_for)

MIME = b'From: fixture@outside.invalid\r\nSubject: independent retrieval\r\n\r\nHistorical body.\r\n'
MAIL_ID = 7131
STORE = 'fixture-history'
NONCE = 'a' * 32


def seed_mail(case):
    root = case.root / STORE
    root.mkdir()
    (root / '.protorelay-store-id').write_text(STORE + '\n', encoding='ascii')
    (root / f'{MAIL_ID}-{NONCE}').write_bytes(MIME)
    locator = f'mail-store-v1/{STORE}/file-v1/{MAIL_ID}/{NONCE}'
    # The fixture database's real link trigger allocates the UID. No SMTP
    # process, fake receipt, production file, or remote address is needed.
    sql(case.db, f"INSERT INTO mails (id,subject,body_path) VALUES ({MAIL_ID},'independent retrieval','{locator}');"
        f"INSERT INTO mail_recipients (id,mail_id,sender,recipient,status) VALUES (7132,{MAIL_ID},'{SENDER}','{case.recipient}',1);"
        f"INSERT INTO mail_mailbox (mail_id,mailbox_id,user_id) VALUES ({MAIL_ID},{case.mailbox},{case.user});",
        label='seed private historical mailbox')
    return root


def assert_pop3(case):
    with closing(poplib.POP3(LOOPBACK, case.probe.ports['pop3'], timeout=6)) as pop:
        pop.user(case.recipient)
        pop.pass_(case.probe.imap_password)
        require(pop.stat()[0] == 1, 'POP3 INBOX does not contain the fixture mail')
        require(pop.uidl(1).split()[-1] == str(MAIL_ID).encode(), 'POP3 UIDL differs')
        _, body, _ = pop.retr(1)
        require(body == MIME.removesuffix(b'\r\n').split(b'\r\n'), 'POP3 RETR did not read exact historical MIME')
        pop.quit()


def check(case, role, binary, filename, greeting, verify, root):
    port = case.probe.ports[role]
    check_port(port)
    check_port(case.probe.ports['smtp'])
    directory = case.root / 'config'
    require(not (directory / 'smtpsConfig.json').exists(), 'fixture must have no SMTP config')
    conf = server_config(role, [{'type': 'tcp', 'port': port}],
                         transport=dict(address=LOOPBACK, worker_thread_count=2, io_thread_count=2,
                                        log_to_console=True, log_to_file=False))
    resources = resources_config(system_name=f'config-test-{role}', system_domain=DOMAIN,
                                 use_database=True, db_config_file=str(case.probe.db_config),
                                 storage={'provider': 'local', 'local': {'mail_path': str(case.root / 'mail'),
                                            'attachment_path': str(case.root / 'attachments')},
                                          'body_routing': {'sources': [{'id': STORE, 'kind': 'local_file',
                                                                       'root': str(root)}]}})
    config = directory / filename
    write_server_config(config, conf, resources)
    log = case.root / f'{role}.log'
    env = dict(case.probe.env, PROTORELAY_SMTP_DB_EXPERIMENT='not-a-supported-smtp-mode',
               PR_E2E_FLUSH_LOGS='1')
    with log.open('wb') as output:
        proc = subprocess.Popen([str(case.probe.bin_dir / binary)], cwd=case.root, env=env,
                                stdout=output, stderr=subprocess.STDOUT)
        try:
            def ready():
                require(proc.poll() is None, f'{role} independent startup exited with {proc.returncode}')
                try:
                    with socket.create_connection((LOOPBACK, port), timeout=.5) as conn:
                        return conn.recv(512).startswith(greeting)
                except OSError:
                    return False

            wait_for(ready, f'{role} greeting from its own default config')
            verify(case)
            conf['transport']['log_level'] = 'debug'
            write_server_config(config, conf, resources)
            proc.send_signal(signal.SIGHUP)
            wait_for(lambda: 'Config reloaded: log_level=debug' in log.read_text(errors='replace'),
                     f'{role} accepts a valid reload')
            verify(case)

            for filename_kind, field, section in (('protocol', 'inbound_ack_mode', role),
                                                   ('listener', 'spf_mode', 'listeners[0]'),
                                                   ('resources', 'smtp_write_source', 'storage.body_routing')):
                bad, bad_resources = deepcopy(conf), deepcopy(resources)
                # If the process installed the bad config, its new log level and/or
                # body route would change; each wrong field must be rejected on its own.
                bad['transport']['log_level'] = 'warn'
                if filename_kind == 'protocol':
                    bad.setdefault(role, {})[field] = 'after_persist'
                elif filename_kind == 'listener':
                    bad['listeners'][0][field] = 'off'
                else:
                    bad_resources['storage']['body_routing'][field] = STORE
                previous = log.stat().st_size
                write_server_config(config, bad, bad_resources)
                proc.send_signal(signal.SIGHUP)

                def rejected():
                    with log.open('rb') as inp:
                        inp.seek(previous)
                        marker = f'Config reload failed: {section}: unknown option'.encode()
                        return any(marker in line for line in inp)

                wait_for(rejected, f'{role} rejects {filename_kind} key {field}')
                verify(case)
            if role == 'imap':
                assert_imap_append(case)
            check_port(case.probe.ports['smtp'])
        finally:
            stop(proc)


def assert_imap(case):
    require(case.read_imap_inbox(case.inbox, [case.first_uid]) == [MIME], 'IMAP FETCH did not read exact historical MIME')


def assert_imap_append(case):
    message = b'From: fixture@outside.invalid\r\nSubject: standalone APPEND\r\n\r\nAppended body.\r\n'
    # Append to a separate mailbox so POP3 can still assert the original single
    # INBOX message byte-for-byte after the IMAP server has stopped.
    with imaplib.IMAP4(LOOPBACK, case.probe.ports['imap'], timeout=6) as client:
        require(client.login(case.recipient, case.probe.imap_password)[0] == 'OK', 'IMAP login failed')
        require(client.create('ConfigArchive')[0] == 'OK', 'IMAP CREATE failed')
        require(client.append('ConfigArchive', None, None, message)[0] == 'OK', 'IMAP APPEND failed')
        require(client.select('ConfigArchive', readonly=True) == ('OK', [b'1']), 'expected one appended mail')
        status, data = client.fetch('1', '(BODY.PEEK[])')
        require(status == 'OK' and [item[1] for item in data if isinstance(item, tuple)] == [message],
                'IMAP FETCH did not read exact appended MIME')


def check_combined_cli(case):
    root = case.root / 'combined-cli'
    root.mkdir()
    write_server_config(root / 'only-smtp.json',
                        server_config('smtp', [{'type': 'tcp', 'port': case.probe.ports['smtp']}],
                                      transport={'address': LOOPBACK}, options={'inbound_ack_mode': 'after_persist'}),
                        resources_config(use_database=False, storage={'provider': 'local'}))
    binary = str(case.probe.bin_dir / 'mailServer')
    for flags, missing in (([], 'config/imapsConfig.json'), (['-i', 'explicit-imap.json'], 'explicit-imap.json')):
        run = subprocess.run([binary, '--check-config', '-s', 'only-smtp.json', *flags], cwd=root, env=case.probe.env,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=5)
        require(run.returncode > 0 and missing in run.stdout,
                'combined startup did not open the expected independent IMAP path')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, default=WORKTREE / 'build')
    args = parser.parse_args()
    with isolated_probe(args.bin_dir, pop3=True, extra_binaries=('mailServer',)) as probe:
        case = probe.new_case('retrieval-config')
        (case.root / 'config').mkdir()
        root = seed_mail(case)
        check(case, 'imap', 'imapsServer', 'imapsConfig.json', b'* OK', assert_imap, root)
        check(case, 'pop3', 'pop3Server', 'pop3Config.json', b'+OK ', assert_pop3, root)
        check_combined_cli(case)
        print('PASS combined SMTP override leaves IMAP default independent; -i selects a different path', flush=True)
    print('PASS independent IMAP/POP3 startup, reload and exact routed MIME and IMAP APPEND with no SMTP config or listener', flush=True)


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (imaplib.IMAP4.error, poplib.error_proto, subprocess.SubprocessError, OSError, ValueError, KeyError, RuntimeError) as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        sys.exit(1)
