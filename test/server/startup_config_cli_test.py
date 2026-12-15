"""Exercise production entrypoint config parsing without starting any services."""

import json
import subprocess
import sys
import tempfile
from pathlib import Path


def write(path, value):
    path.write_text(json.dumps(value), encoding='utf-8')
    return path


def run(binary, cwd, *args, ok, expected):
    proc = subprocess.run([str(binary), *map(str, args)], cwd=cwd, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
    if (proc.returncode == 0) != ok or expected not in proc.stdout:
        raise AssertionError(f'{binary.name} {args}: exit {proc.returncode}\n{proc.stdout}')
    if 'sensitive-test-value' in proc.stdout:
        raise AssertionError(f'{binary.name}: configuration content leaked into diagnostics')


def main():
    smtp, imap, pop3, webmail, combined = [Path(value).resolve() for value in sys.argv[1:]]
    with tempfile.TemporaryDirectory(prefix='mail-config-cli-') as temp:
        cwd = Path(temp)
        conf = cwd / 'inputs'
        conf.mkdir()
        resources = write(conf / 'resources.json', {
            'config_version': 2,
            'use_database': False,
            'storage': {'provider': 'local', 'local': {'mail_path': 'never-created/mail',
                                                       'attachment_path': 'never-created/attachments'}},
        })
        configs = {}
        for port, (role, binary) in enumerate((('smtp', smtp), ('imap', imap), ('pop3', pop3),
                                               ('webmail', webmail)), 20531):
            settings = {'config_version': 2, 'protocol': role, 'resources_file': resources.name,
                        'transport': {'address': '127.0.0.1', 'io_thread_count': 1,
                                      'worker_thread_count': 1, 'log_file': 'never-created/server.log'},
                        'listeners': [{'type': 'tcp', 'port': port}]}
            if role == 'smtp':
                settings['smtp'] = {'inbound_ack_mode': 'after_persist'}
            path = write(conf / f'{role}.json', settings)
            configs[role] = path
            run(binary, cwd, '--check-config', path, ok=True, expected='Config OK:')
            bad_path = write(conf / f'{role}-legacy.json', {'use_database': False})
            run(binary, cwd, '--check-config', bad_path, ok=False, expected='config_version')
            if role != 'smtp':
                settings['listeners'][0]['inbound_ack_mode'] = 'sensitive-test-value'
                bad_path = write(conf / f'{role}-bad-listener.json', settings)
                run(binary, cwd, '--check-config', bad_path, ok=False, expected='listeners')
        run(imap, cwd, '--check-config', configs['smtp'], ok=False, expected='protocol')
        run(combined, cwd, '--check-config', '-s', configs['smtp'], '-i', configs['imap'],
            ok=True, expected='Config OK:')
        run(combined, cwd, '--check-config', '-s', configs['smtp'], '-i', configs['pop3'],
            ok=False, expected='protocol')
        run(webmail, cwd, conf / 'explicitly-missing.json', ok=False, expected='explicitly-missing.json')

        settings = json.loads(configs['smtp'].read_text(encoding='utf-8'))
        imap_conf = json.loads(configs['imap'].read_text(encoding='utf-8'))
        imap_conf['listeners'] = settings['listeners']
        conflict = write(conf / 'conflicting-imap-port.json', imap_conf)
        run(combined, cwd, '--check-config', '-s', configs['smtp'], '-i', conflict,
            ok=False, expected='conflicting SMTP and IMAP listener ports')
        settings['listeners'].append(dict(settings['listeners'][0]))
        invalid = write(conf / 'duplicate-port.json', settings)
        run(smtp, cwd, '--check-config', invalid, ok=False, expected='listeners')
        settings['listeners'].pop()
        settings['resources_file'] = 'does-not-exist.json'
        invalid = write(conf / 'missing-resources.json', settings)
        run(smtp, cwd, '--check-config', invalid, ok=False, expected='resources_file')
        if (cwd / 'never-created').exists() or (conf / 'never-created').exists():
            raise AssertionError('offline validation created runtime paths')


if __name__ == '__main__':
    main()
