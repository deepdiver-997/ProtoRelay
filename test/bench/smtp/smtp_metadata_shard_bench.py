#!/usr/bin/env python3
"""Compare one and two schemas on one disposable loopback MySQL server."""

import argparse
from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import secrets
import shutil
import signal
import socket
import subprocess
import tempfile
import time

from shared_backend_bench import WORKTREE, agent_settings


PREFIX = 'metadata-shards-'
SERVER_INFO = ('version', 'transaction_isolation', 'innodb_flush_log_at_trx_commit',
               'log_bin', 'sync_binlog', 'innodb_autoinc_lock_mode')
TABLES = ('users', 'mails', 'mail_recipients', 'mailboxes', 'mail_mailbox',
          'imap_mailbox_state', 'imap_mailbox_uid', 'mail_outbox')


class PrivateMysql:
    def __init__(self, run, agent):
        self.run = run
        self.data = run / 'data'
        self.socket = run / 'mysql.sock'
        self.port = int(agent['AGENT_PORT_BASE']) + 94
        self.schemas = [agent['AGENT_DB'] + suffix for suffix in ('_stage_a', '_stage_b')]
        self.root_password = secrets.token_hex(16)
        self.password = secrets.token_hex(16)
        self.env = os.environ.copy()
        self.env.pop('MYSQL_PWD', None)
        self.config = run / 'bench.json'
        self.client = ['mysql', '--no-defaults', '--no-login-paths', '--protocol=SOCKET',
                       f'--socket={self.socket}', '--user=root', '--batch', '--skip-column-names']
        self.server = ['mysqld', '--no-defaults', f'--datadir={self.data}', f'--log-error={run / "mysqld.log"}']

    def sql(self, statement, database=None, check=True):
        args = [*self.client, f'--database={database}'] if database else self.client
        result = subprocess.run(args, input=statement, text=True, capture_output=True, timeout=30,
                                env={**self.env, 'MYSQL_PWD': self.root_password})
        if check and result.returncode:
            raise RuntimeError('private MySQL socket command failed: ' + result.stderr.replace(
                self.root_password, '[redacted]').replace(self.password, '[redacted]'))
        return result

    @contextmanager
    def start(self):
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', self.port))  # Refuse a collision; mysqld also binds explicitly.
        self.data.mkdir()
        subprocess.run([*self.server, '--initialize-insecure'], cwd=self.run, env=self.env,
                       check=True, timeout=120)
        init = self.run / 'init.sql'
        init.write_text(f"ALTER USER 'root'@'localhost' IDENTIFIED BY '{self.root_password}';\n")
        server = subprocess.Popen([*self.server, '--bind-address=127.0.0.1', f'--port={self.port}',
                                   '--skip-name-resolve', '--mysqlx=OFF', f'--socket={self.socket}',
                                   f'--pid-file={self.run / "mysql.pid"}', f'--init-file={init}'],
                                  cwd=self.run, env=self.env)
        try:
            deadline = time.monotonic() + 30
            while server.poll() is None and time.monotonic() < deadline:
                if self.socket.exists():
                    response = self.sql('SELECT @@datadir, @@port, @@bind_address;', check=False)
                    if response.returncode == 0:
                        data, port, address = response.stdout.strip().split('\t')
                        if Path(data).resolve() != self.data or int(port) != self.port or address != '127.0.0.1':
                            raise RuntimeError('private MySQL socket identity mismatch')
                        break
                time.sleep(.1)
            else:
                log = (self.run / 'mysqld.log').read_text(errors='replace')[-3000:]
                raise RuntimeError('private MySQL did not start: ' + log.replace(self.root_password, '[redacted]'))
            init.unlink()
            self.provision()
            yield self
        finally:
            if server.poll() is None:
                server.terminate()
                try:
                    server.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait(timeout=5)

    def provision(self):
        schema_sql = (WORKTREE / 'config/sql/create_tables.sql').read_text()
        user = "'metadata_stage'@'127.0.0.1'"
        self.sql(f"CREATE USER {user} IDENTIFIED BY '{self.password}';")
        for name in self.schemas:
            self.sql(f'CREATE DATABASE `{name}`;')
            self.sql(schema_sql, database=name)
            # Grant exact tables; schema-level grants can interpret underscores as wildcards.
            self.sql('\n'.join(f'GRANT SELECT, INSERT, UPDATE, DELETE ON `{name}`.`{table}` TO {user};'
                               for table in TABLES))
        self.config.write_text(json.dumps(dict(port=self.port, password=self.password)))
        self.config.chmod(0o600)

    def describe(self):
        variables = ', '.join(f'@@{name}' for name in SERVER_INFO)
        values = self.sql('SELECT ' + variables + ';').stdout.strip().split('\t')
        return dict(zip(SERVER_INFO, values, strict=True))

    def deadlocks(self):
        # PROCESS is needed for INNODB_METRICS; read only over the private admin socket.
        result = self.sql("SELECT COUNT FROM information_schema.innodb_metrics "
                          "WHERE NAME='lock_deadlocks' AND STATUS='enabled';")
        return int(result.stdout.strip())


def bench_command(config, target, shape, count):
    return [str(WORKTREE / 'build/smtp_metadata_stage_bench'), '--loopback-disposable',
            str(config), str(target), shape, str(count)]


def reject_wrong_instance(mysql, env):
    with tempfile.TemporaryDirectory(prefix=PREFIX, dir=mysql.run.parent) as tmp:
        wrong = Path(tmp)
        (wrong / 'data').mkdir()
        config = wrong / 'bench.json'
        shutil.copyfile(mysql.config, config)
        config.chmod(0o600)
        result = subprocess.run(bench_command(config, 2, 'spread', 64), cwd=WORKTREE, env=env, text=True,
                                capture_output=True, timeout=30)
        if result.returncode != 1 or 'private instance identity mismatch' not in result.stderr or 'SMTP_METADATA_STAGE' in result.stdout:
            raise RuntimeError('benchmark did not reject a valid login to the wrong datadir')
        print('SMTP_METADATA_GUARD rejected datadir mismatch before fixture writes', flush=True)


def run_cell(mysql, env, target, shape, count, label):
    before = mysql.deadlocks()
    result = subprocess.run(bench_command(mysql.config, target, shape, count), cwd=WORKTREE, env=env,
                            capture_output=True, text=True, timeout=120)
    deadlocks = mysql.deadlocks() - before
    if result.returncode:
        print('SMTP_METADATA_SHARDS_INVALID ' + json.dumps(dict(round=label, shape=shape, schema_target=target,
              server_deadlocks=deadlocks, diagnostic=result.stderr.strip())), flush=True)
        return False
    line, = (line for line in result.stdout.splitlines() if line.startswith('SMTP_METADATA_STAGE '))
    row = json.loads(line.removeprefix('SMTP_METADATA_STAGE '))
    split = shape == 'spread' and target == 2
    right = count // 2 if split else 0
    expected = [(4 - (2 if split else 0), count - right), (2 if split else 0, right)]
    if (row['verified'] != count or row['commits'] != count or row['dml'] != 3 * count or
            [(s['writers'], s['verified']) for s in row['schemas']] != expected or
            row['rollback_probes'] != (1 + int(split) if count <= 128 else 0) or deadlocks < 0):
        raise RuntimeError('metadata shard cell did not reconcile')
    print('SMTP_METADATA_SHARDS ' + json.dumps(dict(row, round=label, shape=shape,
          server_deadlocks=deadlocks)), flush=True)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--smoke-only', action='store_true', help='check guard, routes and rollbacks only')
    parser.add_argument('--rounds', type=int, choices=range(2, 5), default=2)
    args = parser.parse_args()
    if not all(shutil.which(tool) for tool in ('mysql', 'mysqld')):
        raise RuntimeError('the existing local MySQL client and server tools must be on PATH')
    if not (WORKTREE / 'build/smtp_metadata_stage_bench').is_file():
        raise RuntimeError('build smtp_metadata_stage_bench with ./build.sh Release first')
    agent = agent_settings()
    scratch = Path(agent['AGENT_TMP_ROOT'])
    if (scratch.is_symlink() or scratch.resolve().parent != Path('/tmp').resolve() or
            scratch.name != 'protorelay_agent_' + agent['AGENT_DB'].removeprefix('mail_agent_') or
            not scratch.is_dir() or scratch.stat().st_uid != os.getuid()):
        raise RuntimeError('expected the assigned private worktree scratch root')
    env = {**os.environ, **agent}
    flags = os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW
    with os.fdopen(os.open(scratch / '.local-segment-bench.lock', flags, 0o600), 'r+') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        with tempfile.TemporaryDirectory(prefix=PREFIX, dir=scratch) as tmp:
            with PrivateMysql(Path(tmp).resolve(), agent).start() as mysql:
                print('SMTP_METADATA_SERVER ' + json.dumps(mysql.describe()), flush=True)
                reject_wrong_instance(mysql, env)
                cells = [('spread', 1), ('spread', 2), ('hot', 1), ('hot', 2)]
                ok = all(run_cell(mysql, env, target, shape, 64, 'smoke') for shape, target in cells)
                if not args.smoke_only and ok:
                    for round_no in range(1, args.rounds + 1):
                        order = cells if round_no % 2 else reversed(cells)
                        for shape, target in order:
                            ok = run_cell(mysql, env, target, shape, 4096, round_no) and ok
                if not ok:
                    raise SystemExit('one or more metadata shard cells were not verified')


def terminate(_signal, _frame):
    raise KeyboardInterrupt


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, terminate)
    main()
