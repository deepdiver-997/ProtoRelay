#!/usr/bin/env python3
"""SMTP relay ACK and restart checks on a private MariaDB 10.6 instance.

Pass --mariadbd, --mariadb-install-db and, if not beside mariadbd, --mariadb
with paths to local executables. --basedir can select their installation root.
Alternatively, with explicit approval to use Docker, pass --docker-image with
an already local mariadb:10.6 image. The worktree supplies the scratch root,
schema and port block. No system DB, production credentials, external delivery
endpoint or SMTP test hooks are used. Exit 77 means SKIP, not PASS.
"""

import argparse
from contextlib import ExitStack, contextmanager
import fcntl
import json
import os
from pathlib import Path
import pwd
import re
import secrets
import select
import shutil
import signal
import smtplib
import socket
import subprocess
import sys
import tempfile
import time
from typing import NamedTuple

sys.dont_write_bytecode = True
from shared_backend_bench import agent_settings
from smtp_authenticated_publish_test import loopback_tls, require_no_data_reply
from smtp_durable_spool_test import (LOOPBACK, SCHEMA, WORKTREE, MailServer, check_port, interrupt,
                                     require, smtp_expect, stop, wait_for)
from smtp_outbox_recovery_test import (SENDER, SINK_DOMAIN, SOURCE_DOMAIN, SENT, check_sending,
                                       outbox_rows, quiet_sink, receive)

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from mail_config_fixture import resources_config, server_config, write_server_config

ACK_MODES = ('after_memory_enqueue', 'after_db_publish')
SPOOL_ACK = 'after_durable_spool'
RECEIPTS = 'smtp_inbound_spool_receipts'
STORE = 'relay-fixture-files'
MAX_ATTEMPTS = 8
DB_USER = 'relay_fixture'
SKIP = 77


class Unavailable(RuntimeError):
    """An optional local prerequisite is unavailable, not a passing test."""


def add_fixture_args(parser):
    parser.add_argument('--bin-dir', type=Path, default=WORKTREE / 'build')
    parser.add_argument('--mariadbd', type=Path, help='path to a local MariaDB 10.6 server executable')
    parser.add_argument('--mariadb-install-db', type=Path, help='path to the matching local bootstrap script')
    parser.add_argument('--mariadb', type=Path, help='path to the local SQL client (default: beside mariadbd)')
    parser.add_argument('--basedir', type=Path, help='MariaDB install root, if required by the local distribution')
    parser.add_argument('--docker-image', help='explicit opt-in: local mariadb:10.6 image (never pulled)')


def executable(path, label):
    if path is None or not path.is_file() or not os.access(path, os.X_OK):
        raise Unavailable(f'{label} executable is unavailable; provide local MariaDB 10.6 tools and SMTP build')
    # Preserve the basename of distribution symlinks (the bootstrap script may
    # derive its basedir from the invocation path).
    return path.absolute()


def is_mariadb_106(version):
    return bool(re.search(r'(?<![\d.])10\.6\.\d+-MariaDB\b', version, re.IGNORECASE))


def relay_schema():
    # Use the real tables, FKs and indexes, not a smaller schema that happens
    # to accept the relay SQL. Only omit the local-delivery UID triggers and
    # their conditional ready-gate seed; the edge has neither.
    before, begin, tail = SCHEMA.read_text(encoding='utf-8').partition('-- BEGIN shared IMAP UID32 triggers')
    removed, end, after = tail.partition('-- per-mailbox UIDNEXT')
    require(begin and end and '-- END shared IMAP UID32 triggers' in removed
            and 'INSERT INTO imap_uid_schema' in removed, 'canonical schema UID section changed')
    return before + end + after


class MariaDB:
    """Socket-only admin CLI; app connections use our assigned IPv4 loopback port."""

    def __init__(self, client, root, schema, port, user, env):
        self.database, self.port, self.env = schema, port, env
        self.app_source = LOOPBACK
        self.datadir, self.socket = root / 'data', root / 'db.sock'
        self.client = [str(client), '--no-defaults', '--protocol=socket', f'--socket={self.socket}',
                       f'--user={user}', '--batch', '--raw', '--skip-column-names', '--unbuffered',
                       '--skip-reconnect', '--local-infile=0', '--connect-timeout=3',
                       '--default-character-set=utf8mb4']
        self.command = [*self.client, f'--database={schema}']

    def execute(self, query, *, database=True, check=True, timeout=8):
        # Same interface used by the existing local outbox assertions.
        return subprocess.run(self.command if database else self.client, input=query, text=True,
                              encoding='utf-8', stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              env=self.env, check=check, timeout=timeout)

    def sql(self, query, *, database=True, label='query', timeout=8):
        result = self.execute(query, database=database, check=False, timeout=timeout)
        require(result.returncode == 0, f'private MariaDB {label} failed (status {result.returncode})')
        return result.stdout.splitlines()


class MariaDBProbe:
    def __init__(self, db, root, bin_dir, env, ports):
        self.db, self.root, self.bin_dir, self.env, self.ports = db, root, bin_dir, env, ports
        self.datadir = db.datadir
        self.sql = db.sql
        password = secrets.token_hex(24)
        schema = db.database  # agent_settings() verifies the mail_agent_N shape.
        # Escape underscores in a DB-scope GRANT pattern. With Docker the
        # host's bridge IP is implementation-specific; publication is loopback-only.
        db_grant = schema.replace('_', r'\_')
        app_host = db.app_source
        self.sql(f'CREATE DATABASE `{schema}` CHARACTER SET utf8mb4; '
                 f"CREATE USER '{DB_USER}'@'{app_host}' IDENTIFIED BY '{password}'; "
                 f"GRANT ALL ON `{db_grant}`.* TO '{DB_USER}'@'{app_host}';",
                 database=False, label='schema and loopback account creation')
        self.sql(relay_schema(), label='production-shape relay schema import', timeout=30)
        require(self.sql('SELECT COUNT(*) FROM information_schema.TRIGGERS '
                         'WHERE TRIGGER_SCHEMA=DATABASE() '
                         "AND EVENT_OBJECT_TABLE IN ('mailboxes','mail_mailbox'); "
                         'SELECT COUNT(*) FROM imap_uid_schema;', label='edge schema verification') == ['0', '0'],
                'relay fixture unexpectedly has UID delivery triggers or a ready gate')
        self.db_config = root / 'db.json'
        with os.fdopen(os.open(self.db_config, os.O_WRONLY | os.O_EXCL | os.O_CREAT, 0o600), 'w') as config:
            json.dump({'achieve': 'mariadb', 'host': LOOPBACK, 'port': db.port, 'database': schema,
                       'user': DB_USER, 'password': password, 'initialize_script': '',
                       'initial_pool_size': 2, 'max_pool_size': 4}, config)

    @contextmanager
    def hold_outbox_insert(self):
        # A missed unique-key lookup under REPEATABLE READ locks the upper PK
        # gap, including the next AUTO_INCREMENT value. It needs no sentinel,
        # trigger, table change or synthetic queue event and also works after
        # existing rows have been published. Reads continue on other sessions.
        with subprocess.Popen(self.db.command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.DEVNULL, text=True, env=self.env) as blocker:
            try:
                blocker.stdin.write('SET SESSION wait_timeout=60; '
                                    'SET TRANSACTION ISOLATION LEVEL REPEATABLE READ; START TRANSACTION; '
                                    'SELECT id FROM mail_outbox FORCE INDEX (PRIMARY) '
                                    'WHERE id=9223372036854775807 FOR UPDATE; '
                                    "SELECT CONCAT('locked:',CONNECTION_ID());\n")
                blocker.stdin.flush()
                require(select.select([blocker.stdout], [], [], 5)[0], 'outbox lock session did not respond')
                match = re.fullmatch(r'locked:([1-9][0-9]*)\n', blocker.stdout.readline())
                require(match is not None, 'outbox gap lock was not acquired')
                yield int(match[1])
                require(blocker.poll() is None, 'outbox lock session exited early')
                blocker.communicate('ROLLBACK;\n', timeout=5)
                require(blocker.returncode == 0, 'outbox gap lock did not release cleanly')
            finally:
                stop(blocker)

    def outbox_insert_wait(self, blocker):
        # MariaDB 10.6 exposes InnoDB lock edges via information_schema, not
        # MySQL 8's performance_schema.data_lock_waits. Match the actual app
        # outbox INSERT, not a poller's UPDATE or an incidental blocking query.
        return bool(self.sql(
            'SELECT 1 FROM information_schema.INNODB_LOCK_WAITS w '
            'JOIN information_schema.INNODB_TRX holder ON holder.trx_id=w.blocking_trx_id '
            'JOIN information_schema.INNODB_TRX waiter ON waiter.trx_id=w.requesting_trx_id '
            'JOIN information_schema.INNODB_LOCKS l ON l.lock_id=w.blocking_lock_id '
            'JOIN information_schema.PROCESSLIST p ON p.ID=waiter.trx_mysql_thread_id '
            f'WHERE holder.trx_mysql_thread_id={int(blocker)} AND p.DB=DATABASE() AND p.USER=\'{DB_USER}\' '
            f"AND l.lock_table='`{self.db.database}`.`mail_outbox`' AND l.lock_index='PRIMARY' "
            "AND l.lock_type='RECORD' AND waiter.trx_query LIKE 'INSERT INTO mail_outbox %' LIMIT 1;",
            label='outbox INSERT lock observation'))

    @contextmanager
    def sink(self):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            listener.bind((LOOPBACK, self.ports['smtp_sink']))
            listener.listen(4)
            yield listener


def db_tls(root, env):
    tls = root / 'db-tls'
    tls.mkdir(mode=0o755)
    ca, key, cert = tls / 'ca.pem', tls / 'server.key', tls / 'server.pem'
    ca_key, csr, ext = root / 'db-ca.key', root / 'db-server.csr', root / 'db-x509.ext'
    ext.write_text(f'subjectAltName=IP:{LOOPBACK}\nextendedKeyUsage=serverAuth\n', encoding='ascii')
    for command in (
        ['req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1', '-sha256', '-subj', '/CN=Private fixture CA',
         '-addext', 'basicConstraints=critical,CA:TRUE', '-keyout', str(ca_key), '-out', str(ca)],
        ['req', '-new', '-newkey', 'rsa:2048', '-nodes', '-sha256', '-subj', f'/CN={LOOPBACK}',
         '-keyout', str(key), '-out', str(csr)],
        ['x509', '-req', '-in', str(csr), '-CA', str(ca), '-CAkey', str(ca_key), '-set_serial', '1',
         '-out', str(cert), '-days', '1', '-sha256', '-extfile', str(ext)],
    ):
        subprocess.run(['openssl', *command], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       check=True, timeout=15, env=env)
    env['SSL_CERT_FILE'] = str(ca)
    return tls


@contextmanager
def docker_mariadb(image, root, schema, port, env):
    require(bool(re.fullmatch(r'mariadb:10\.6(?:\.\d+)?', image)), 'only a local MariaDB 10.6 image is supported')
    docker = shutil.which('docker')
    if not docker:
        raise Unavailable('Docker is not installed')
    context = subprocess.check_output([docker, 'context', 'show'], text=True, env=env, timeout=8).strip()
    host = subprocess.check_output([docker, 'context', 'inspect', context, '--format', '{{.Endpoints.docker.Host}}'],
                                   text=True, env=env, timeout=8).strip()
    require(host.startswith('unix://') and env.get('DOCKER_HOST', host).startswith('unix://'), 'Docker must be local')
    if subprocess.run([docker, 'image', 'inspect', image], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                      env=env, timeout=8).returncode != 0:
        raise Unavailable('the requested image is not available locally; no pull was attempted')
    credentials = root / 'docker-db.env'
    with os.fdopen(os.open(credentials, os.O_WRONLY | os.O_EXCL | os.O_CREAT, 0o600), 'w') as output:
        output.write('MARIADB_ROOT_PASSWORD=' + secrets.token_hex(24) + '\nMARIADB_ROOT_HOST=localhost\n')
    tls = db_tls(root, env)
    # The disposable key is under the owned 0700 scratch directory, but
    # mariadbd inside this read-only mount uses a different UID.
    (tls / 'server.key').chmod(0o644)
    name = 'protorelay-mariadb-fixture-' + secrets.token_hex(8)
    command = [docker, 'run', '--detach', '--rm', '--pull=never', '--name', name, '--env-file', str(credentials),
               '--memory=768m', '--cpus=2', '--tmpfs', '/var/lib/mysql:rw,size=512m',
               '--mount', f'type=bind,src={tls},dst=/fixture-tls,readonly',
               '--publish', f'{LOOPBACK}:{port}:3306', image, '--bind-address=0.0.0.0', '--skip-name-resolve',
               '--ssl-ca=/fixture-tls/ca.pem', '--ssl-cert=/fixture-tls/server.pem', '--ssl-key=/fixture-tls/server.key',
               '--skip-log-bin', '--local-infile=0', '--innodb-lock-wait-timeout=45',
               '--innodb-buffer-pool-size=64M', '--innodb-flush-log-at-trx-commit=1', '--max-connections=24']
    cid = subprocess.check_output(command, text=True, env=env, timeout=40).strip()
    try:
        require(bool(re.fullmatch(r'[0-9a-f]{64}', cid)), 'could not identify the private MariaDB container')
        published = subprocess.check_output([docker, 'port', cid, '3306/tcp'], text=True, env=env, timeout=8).strip()
        require(published == f'{LOOPBACK}:{port}', 'private MariaDB must be bound only to its assigned loopback port')
        db = MariaDB(Path('mariadb'), root, schema, port, 'root', env)
        db.app_source = '%'
        db.client = [docker, 'exec', '-i', cid, '/bin/sh', '-c',
                     'MYSQL_PWD=$MARIADB_ROOT_PASSWORD; export MYSQL_PWD; exec mariadb "$@"',
                     'mariadb', '--no-defaults', '--protocol=socket', *db.client[4:]]
        db.command = [*db.client, f'--database={schema}']

        def ready():
            result = db.execute('SELECT VERSION(),@@port,@@skip_name_resolve;', database=False, check=False, timeout=5)
            if result.returncode != 0:
                return False
            version, actual_port, skip_name_resolve = result.stdout.strip().split('\t')
            require(is_mariadb_106(version) and actual_port == '3306' and skip_name_resolve == '1',
                    'unexpected version or settings on private MariaDB container')
            return True

        wait_for(ready, 'private MariaDB container socket login', timeout=60)
        yield db
    finally:
        subprocess.run([docker, 'stop', '--timeout', '5', name], stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, env=env, check=True, timeout=15)


@contextmanager
def private_mariadb(args):
    if args.docker_image:
        require(not any((args.mariadbd, args.mariadb_install_db, args.mariadb, args.basedir)),
                'choose a local Docker image or native tools, not both')
    else:
        server = executable(args.mariadbd, '--mariadbd')
        install = executable(args.mariadb_install_db, '--mariadb-install-db')
        client = executable(args.mariadb or server.with_name('mariadb'), '--mariadb')
    agent = agent_settings()
    for key, value in agent.items():
        require(os.environ.get(key, value) == value, f'{key} does not match this worktree assignment')
    scratch = Path(agent['AGENT_TMP_ROOT'])
    require(scratch.is_absolute() and not scratch.is_symlink() and scratch.is_dir()
            and Path('/tmp').resolve() in scratch.resolve().parents and scratch.stat().st_uid == os.getuid(),
            'expected the assigned, owned, non-symlink AGENT_TMP_ROOT beneath /tmp')
    require(os.getuid() != 0, 'run the private MariaDB fixture as the non-root worktree owner')
    user = pwd.getpwuid(os.getuid()).pw_name
    require(re.fullmatch(r'[A-Za-z0-9_-]+', user), 'unsupported worktree owner name for MariaDB socket auth')
    bin_dir = args.bin_dir.resolve()
    require(bin_dir == WORKTREE or WORKTREE in bin_dir.parents, '--bin-dir must be inside the assigned worktree')
    executable(bin_dir / 'smtpsServer', '--bin-dir/smtpsServer')
    if not shutil.which('openssl'):
        raise Unavailable('openssl is required for the disposable loopback TLS certificate')
    base = int(agent['AGENT_PORT_BASE'])
    ports = {'smtp': base + 36, 'smtp_sink': base + 39, 'mariadb': base + 95}
    basedir = []
    if args.basedir is not None:
        require(args.basedir.is_dir(), '--basedir must be a local directory')
        basedir = [f'--basedir={args.basedir.absolute()}']

    # Share the local SMTP fixture's lock and port slots; never borrow a daemon
    # on a busy port. Each invocation still owns a fresh 0700 scratch directory.
    flags = os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW
    with os.fdopen(os.open(scratch / '.local-segment-bench.lock', flags, 0o600), 'r+') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as exc:
            raise RuntimeError('another local SMTP fixture is active in this worktree') from exc
        with tempfile.TemporaryDirectory(prefix='smtp-mariadb-', dir=scratch) as directory:
            root = Path(directory).resolve()
            env = {k: v for k, v in os.environ.items() if not k.lower().endswith('_proxy')
                   and not k.upper().startswith(('MYSQL_', 'MARIADB_', 'PROTORELAY_', 'PR_E2E_'))}
            env.update(agent, TMPDIR=str(root), NO_PROXY='localhost,127.0.0.1', PR_E2E_FLUSH_LOGS='1')
            for port in ports.values():
                check_port(port)
            if args.docker_image:
                with docker_mariadb(args.docker_image, root, agent['AGENT_DB'], ports['mariadb'], env) as db:
                    yield MariaDBProbe(db, root, bin_dir, env, ports)
                return
            version = subprocess.run([str(server), '--no-defaults', '--version'], cwd=root, env=env,
                                     capture_output=True, text=True, timeout=5)
            if version.returncode != 0 or not is_mariadb_106(version.stdout):
                raise Unavailable('--mariadbd must be an executable MariaDB 10.6 server (not MySQL)')
            db = MariaDB(client, root, agent['AGENT_DB'], ports['mariadb'], user, env)
            require(len(os.fsencode(db.socket)) < 104, 'private MariaDB socket path is too long')
            db.datadir.mkdir(mode=0o700)
            install_command = [str(install), '--no-defaults', *basedir, f'--datadir={db.datadir}', '--skip-test-db',
                               '--auth-root-authentication-method=socket', f'--auth-root-socket-user={user}',
                               '--force', '--skip-name-resolve']
            # The installer can launch a bootstrap daemon of its own. On
            # interruption/timeout, stop the entire private bootstrap group.
            with subprocess.Popen(install_command, cwd=root, env=env, start_new_session=True,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as provision:
                try:
                    status = provision.wait(timeout=90)
                except (KeyboardInterrupt, subprocess.TimeoutExpired):
                    try:
                        os.killpg(provision.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    raise
            require(status == 0, f'private mariadb-install-db failed (status {status})')
            check_port(db.port)
            tls = db_tls(root, env)
            command = [str(server), '--no-defaults', *basedir, f'--datadir={db.datadir}', f'--socket={db.socket}',
                       f'--tmpdir={root}', f'--pid-file={root / "mariadbd.pid"}', f'--port={db.port}',
                       f'--bind-address={LOOPBACK}', '--skip-name-resolve', '--skip-log-bin', '--local-infile=0',
                       f'--ssl-ca={tls / "ca.pem"}', f'--ssl-cert={tls / "server.pem"}', f'--ssl-key={tls / "server.key"}',
                       '--innodb-lock-wait-timeout=45', '--innodb-flush-log-at-trx-commit=1']
            with (root / 'mariadbd.log').open('wb') as log:
                proc = subprocess.Popen(command, cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
                try:
                    def ready():
                        require(proc.poll() is None, f'private mariadbd exited (status {proc.returncode})')
                        if db.socket.is_socket():
                            result = db.execute('SELECT 1;', database=False, check=False, timeout=4)
                            return result.returncode == 0 and result.stdout.splitlines() == ['1']
                        return False

                    wait_for(ready, 'private MariaDB socket login', timeout=30)
                    [info] = db.sql('SELECT VERSION(),@@datadir,@@socket,@@port,@@bind_address,@@skip_networking;',
                                    database=False, label='private instance identity')
                    actual_version, datadir, unix_socket, port, address, no_tcp = info.split('\t')
                    require(is_mariadb_106(actual_version) and Path(datadir).resolve(strict=True) == db.datadir
                            and Path(unix_socket).resolve(strict=True) == db.socket
                            and (int(port), address, no_tcp) == (db.port, LOOPBACK, '0'),
                            'refusing schema import: connected server is not the private MariaDB 10.6 instance')
                    yield MariaDBProbe(db, root, bin_dir, env, ports)
                finally:
                    stop(proc)


class RelayCase:
    """Keep the same private storage/config roots across SMTP child restarts."""

    def __init__(self, probe, name):
        require(re.fullmatch(r'[a-z0-9_-]+', name), 'invalid relay case name')
        self.probe = probe
        self.root = probe.root / name
        self.root.mkdir(mode=0o700)
        self.tls_files, self.tls_context = loopback_tls(self)

    def provision_spool(self):
        self.journal = self.root / 'journal'
        self.body_source = self.root / STORE
        self.journal.mkdir(mode=0o700)
        self.body_source.mkdir(mode=0o700)
        self.journal_uuid = secrets.token_hex(16)
        self.writer_uuid = secrets.token_hex(16)
        (self.journal / '.protorelay-inbound-spool-id').write_text(self.journal_uuid + '\n', encoding='ascii')
        (self.body_source / '.protorelay-store-id').write_text(STORE + '\n', encoding='ascii')
        for migration in ('migration_smtp_inbound_spool_receipts.sql', 'migration_smtp_relay_spool_mariadb.sql'):
            self.probe.sql((WORKTREE / 'config/sql' / migration).read_text(), label='private relay spool migration')
        self.probe.sql("INSERT INTO smtp_relay_spool_writer_identity(id,writer_uuid) VALUES (1,'" +
                       self.writer_uuid + "');", label='private relay spool writer marker')

    def checkpoint(self):
        state = (self.journal / 'publish.state').read_bytes()
        require(len(state) >= 44 and state[:8] in (b'PRPUBS01', b'PRPUBS02'), 'invalid relay spool checkpoint')
        return int.from_bytes(state[8:16], 'big'), int.from_bytes(state[32:40], 'big')

    def smtp_config(self, name, ack_mode):
        require(ack_mode in (*ACK_MODES, SPOOL_ACK), 'invalid relay ACK mode')
        route = {'host': LOOPBACK, 'port': self.probe.ports['smtp_sink']}
        listener = dict(type='tcp', port=self.probe.ports['smtp'], auth_policy='off', advertise_starttls=True)
        options = dict(inbound_ack_mode=ack_mode, inbound_persist_wait_timeout_ms=20000,
                       inbound_mime_parse_limit_bytes=0, persist_min_available_memory_mb=0,
                       inbound_auth_policy='off', external_delivery_enabled=True, trusted_relay_networks=[LOOPBACK],
                       inbound_spf_mode='off', inbound_dkim_mode='off', inbound_dmarc_mode='off', dnsbl_enabled=False,
                       outbound={'helo_domain': SOURCE_DOMAIN, 'max_attempts': MAX_ATTEMPTS,
                                 'rewrite_header_from': False, 'dkim': {'enabled': False},
                                 'static_routes': {SINK_DOMAIN: route}, 'default_route': route})
        storage = {'provider': 'local', 'local': {'mail_path': str(self.root / 'mail'),
                   'attachment_path': str(self.root / 'attachments'), 'commit_mode': 'offload'}}
        if ack_mode == SPOOL_ACK:
            options.update(inbound_ack_mode='after_enqueue',
                           inbound_spool=dict(journal_root=str(self.journal), journal_uuid=self.journal_uuid,
                                              write_source=STORE, mariadb_writer_uuid=self.writer_uuid))
            listener.update(inbound_ack_mode=SPOOL_ACK, spool_role='trusted_relay')
            storage['body_routing'] = {'sources': [
                {'id': STORE, 'kind': 'local_file', 'root': str(self.body_source)}]}
        config = server_config('smtp', [listener], perf_mode=ack_mode != SPOOL_ACK, options=options,
                               snowflake_worker_id=2, snowflake_datacenter_id=0,
                               transport=dict(address=LOOPBACK, io_thread_count=2, worker_thread_count=4,
                                              intrusion_detection_enabled=False, metrics={'enabled': False},
                                              log_level='info', log_to_console=True, log_to_file=False,
                                              certFile=str(self.tls_files[0]), keyFile=str(self.tls_files[1])))
        resources = resources_config(system_name=name, system_domain=SOURCE_DOMAIN, use_database=True,
                                     db_config_file=str(self.probe.db_config), storage=storage)
        return config, resources

    @contextmanager
    def smtp(self, phase, ack_mode, *, reject=False, **overrides):
        require(re.fullmatch(r'[a-z0-9-]+', phase), 'invalid relay child name')
        port, name = self.probe.ports['smtp'], f'smtp-{phase}'
        check_port(port)
        config = self.root / f'{name}.json'
        fixture, resources = self.smtp_config(name, ack_mode)
        fixture['smtp'].update(overrides)
        write_server_config(config, fixture, resources)
        log = self.root / f'{name}.log'
        with log.open('wb') as output:
            proc = subprocess.Popen([str(self.probe.bin_dir / 'smtpsServer'), '-c', str(config)], cwd=self.root,
                                    env=self.probe.env, stdout=output, stderr=subprocess.STDOUT)
            server = MailServer(proc, log, name)

            def ready():
                if '本构建未启用 MariaDB 引擎' in log.read_text(encoding='utf-8', errors='replace'):
                    raise Unavailable('smtpsServer was built without the MariaDB connector')
                server.alive()
                try:
                    with socket.create_connection((LOOPBACK, port), timeout=.3) as sock:
                        with sock.makefile('rb') as greeting:
                            return greeting.readline(512).startswith(b'220 ')
                except OSError:
                    return False

            try:
                if reject:
                    require(proc.wait(timeout=20) > 0, 'invalid relay spool config did not fail startup')
                    yield server
                else:
                    wait_for(ready, f'{name} loopback greeting', timeout=20)
                    server.alive()
                    yield server
                    if not server.crashed:
                        server.alive()
            finally:
                stop(proc)

    @contextmanager
    def send_data(self, recipient, mime):
        require(re.fullmatch(r'[a-z0-9-]+@' + re.escape(SINK_DOMAIN), recipient),
                'recipient is not in the fixed loopback sink domain')
        smtp = smtplib.SMTP(LOOPBACK, self.probe.ports['smtp'], local_hostname=SOURCE_DOMAIN, timeout=25)
        try:
            smtp_expect(smtp.ehlo(), 250, 'ingress EHLO')
            require(smtp.has_extn('starttls') and not smtp.has_extn('auth'), 'unexpected pre-TLS relay policy')
            smtp_expect(smtp.starttls(context=self.tls_context), 220, 'ingress STARTTLS')
            smtp_expect(smtp.ehlo(), 250, 'ingress post-TLS EHLO')
            require(not smtp.has_extn('starttls') and not smtp.has_extn('auth'), 'unexpected post-TLS relay policy')
            smtp_expect(smtp.mail(SENDER), 250, 'ingress MAIL FROM')
            smtp_expect(smtp.rcpt(recipient), 250, 'ingress RCPT TO')
            smtp_expect(smtp.docmd('DATA'), 354, 'ingress DATA')
            # Split send from getreply so the caller can observe the lock
            # and ACK separately. The passed MIME excludes the framing CRLF.
            stuffed = re.sub(rb'(?m)^\.', b'..', mime)
            smtp.send(stuffed + b'\r\n.\r\n')
            yield smtp
        finally:
            smtp.close()


class Publication(NamedTuple):
    counts: tuple
    rows: tuple


def publication(probe):
    # Independent non-locking MVCC read, so an uncommitted mail or outbox row
    # cannot fake the publication promised by after_db_publish.
    counts, *rows = probe.sql(
        'SET TRANSACTION ISOLATION LEVEL REPEATABLE READ; START TRANSACTION READ ONLY; '
        'SELECT (SELECT COUNT(*) FROM mails),(SELECT COUNT(*) FROM mail_recipients),'
        '(SELECT COUNT(*) FROM mail_outbox),(SELECT COUNT(*) FROM mail_mailbox),'
        '(SELECT COUNT(*) FROM imap_mailbox_uid),(SELECT COUNT(*) FROM attachments); '
        'SELECT m.id,r.id,o.id,r.sender,r.recipient,m.subject,m.body_path FROM mails m '
        'JOIN mail_recipients r ON r.mail_id=m.id '
        'JOIN mail_outbox o ON o.mail_id=m.id AND o.sender=r.sender AND o.recipient=r.recipient '
        'ORDER BY m.id; COMMIT;', label='independent relay publication snapshot')
    return Publication(tuple(map(int, counts.split('\t'))), tuple(tuple(row.split('\t')) for row in rows))


def relay_message(label):
    require(re.fullmatch(r'[a-z0-9-]+', label), 'invalid relay message label')
    recipient, subject = f'{label}@{SINK_DOMAIN}', f'MariaDB relay fixture {label}'
    mime = (f'From: {SENDER}\r\nTo: {recipient}\r\nSubject: {subject}\r\n'
            'MIME-Version: 1.0\r\nContent-Type: text/plain; charset=us-ascii\r\n\r\n'
            f'MariaDB ordinary ACK {label}\r\n.dot transparency\r\n.\r\nlast line').encode('ascii')
    return recipient, subject, mime


def check_ordinary(probe, listener, mode):
    label = mode.replace('_', '-')
    case = RelayCase(probe, mode)
    recipient, subject, mime = relay_message(label)
    before, previous = publication(probe), outbox_rows(probe)
    early = mode == 'after_memory_enqueue'
    with case.smtp('ordinary', mode) as server:
        marker = f'SMTP inbound ACK: policy={mode} path={mode}'
        wait_for(lambda: marker in server.log.read_text(encoding='utf-8', errors='replace'),
                 f'{mode} ordinary queue startup marker')
        with ExitStack() as submission:
            with probe.hold_outbox_insert() as blocker:
                smtp = submission.enter_context(case.send_data(recipient, mime))
                sent_data = time.monotonic()
                if early:
                    smtp_expect(smtp.getreply(), 250, 'DATA while outbox INSERT is blocked')
                    ack = time.monotonic()
                try:
                    wait_for(lambda: probe.outbox_insert_wait(blocker), f'{mode} real InnoDB outbox INSERT wait')
                except RuntimeError:
                    waits = probe.sql('SELECT l.lock_table,l.lock_index,l.lock_type,t.trx_state,'
                                      "COALESCE(LEFT(t.trx_query,28),'') FROM information_schema.INNODB_LOCK_WAITS w "
                                      'JOIN information_schema.INNODB_LOCKS l ON l.lock_id=w.blocking_lock_id '
                                      'JOIN information_schema.INNODB_TRX t ON t.trx_id=w.requesting_trx_id;',
                                      label='lock failure diagnostics')
                    print(f'Fixture SQL counts: {publication(probe).counts}; lock edges: {waits}', file=sys.stderr)
                    lines = server.log.read_text(encoding='utf-8', errors='replace').splitlines()
                    for line in lines:
                        if any(token in line for token in ('errno=', 'database pool', 'MariaDbDriver', 'Persistence DB failure')):
                            print(line, file=sys.stderr)
                    raise
                require(publication(probe) == before and outbox_rows(probe) == previous,
                        'blocked outbox INSERT exposed a partial or premature publication')
                quiet_sink(listener)
                if not early:
                    require_no_data_reply(smtp)
                require(probe.outbox_insert_wait(blocker), 'actual outbox INSERT stopped waiting before lock release')
            if not early:
                smtp_expect(smtp.getreply(), 250, 'DATA after releasing the outbox lock')
                ack = time.monotonic()
                observed = publication(probe)  # No polling after a strict ACK.
            else:
                def committed():
                    server.alive()
                    state = publication(probe)
                    return state if state != before else None

                observed = wait_for(committed, 'queued relay committed after lock release')

        expected_counts = tuple(n + (i < 3) for i, n in enumerate(before.counts))
        require(observed.counts == expected_counts and len(observed.rows) == len(before.rows) + 1
                and observed.rows[:-1] == before.rows, 'expected exactly one atomic mail/recipient/outbox publication')
        mail, relation, outbox, sender, address, actual_subject, key = observed.rows[-1]
        body_path = case.root / 'mail' / mail
        require(min(int(mail), int(relation), int(outbox)) > 0 and (sender, address, actual_subject, key) ==
                (SENDER, recipient, subject, str(body_path)) and body_path.read_bytes() == mime,
                'relay publication did not retain the original envelope, subject and MIME body')

        def current_outbox():
            rows = outbox_rows(probe)
            require(len(rows) == len(previous) + 1 and rows[:-1] == previous,
                    'unexpected outbox additions or changes to earlier deliveries')
            row = rows[-1]
            require((row.id, row.mail_id, row.sender, row.recipient) == (int(outbox), int(mail), SENDER, recipient),
                    'outbox delivery is not the originally published relay identity')
            return row

        with receive(listener, server, recipient) as peer:
            check_sending(current_outbox(), 1, MAX_ATTEMPTS)
            peer.accept_data(mime)
            require(peer.body == mime + b'\r\n', 'loopback sink did not receive the exact MIME')
            peer.acknowledge()

            def delivered():
                server.alive()
                row = current_outbox()
                return row if row.status == SENT else None

            final = wait_for(delivered, 'sink final 250 recorded as SENT')
            # The outbox stores code/stage, not the peer's response text.
            require(final.attempts == 1 and final.sent and not final.owner_hex and not final.deadline
                    and final.response.split() == ['250', 'body'], 'outbox did not record the successful DATA result')
            quiet_sink(listener, timeout=.5)
        require(publication(probe) == observed and not list(case.root.glob('journal*')),
                'ordinary relay changed publication identities or wrote a journal')
        require('SMTP_DURABLE_' not in server.log.read_text(encoding='utf-8', errors='replace'),
                'ordinary relay unexpectedly enabled the experimental durable spool')
    quiet_sink(listener)
    timing = '250 while unpublished' if early else 'no reply while locked, then 250 with publication visible'
    print(f'PASS {mode}: {timing}; exact loopback sink body and one SENT attempt; '
          f'DATA-to-read-250 {(ack - sent_data) * 1000:.2f} ms', flush=True)


def check_durable(probe, listener):
    case = RelayCase(probe, 'relay-spool')
    case.provision_spool()
    recipient, subject, mime = relay_message('durable-restart')
    before, previous = publication(probe), outbox_rows(probe)

    def receipts():
        return probe.sql(f'SELECT `sequence`,mail_id,outcome FROM {RECEIPTS} ORDER BY `sequence`;',
                         label='private relay receipts')

    with case.smtp('no-trusted-sources', SPOOL_ACK, reject=True, trusted_relay_networks=[]):
        require(not receipts(), 'invalid relay config admitted work')
    with case.smtp('untrusted-source', SPOOL_ACK, trusted_relay_networks=['127.0.0.2']):
        with smtplib.SMTP(LOOPBACK, probe.ports['smtp'], local_hostname=SOURCE_DOMAIN, timeout=8) as client:
            smtp_expect(client.ehlo(), 250, 'untrusted EHLO')
            smtp_expect(client.mail(SENDER), 550, 'untrusted relay refused before RCPT')
    with case.smtp('before-sql-cut', SPOOL_ACK) as server, probe.hold_outbox_insert() as blocker:
        with case.send_data(recipient, mime) as client:
            smtp_expect(client.getreply(), 250, 'journal ACK while outbox publication is blocked')
            wait_for(lambda: probe.outbox_insert_wait(blocker), 'relay spool waiting on MariaDB outbox INSERT')
            require(publication(probe) == before and outbox_rows(probe) == previous and not receipts(),
                    'relay spool exposed a partial SQL transaction')
            server.crash_smtp()
    require(case.checkpoint() == (1, 0) and publication(probe) == before and not receipts(),
            'relay record did not remain pending after SIGKILL')
    old_journal = case.root / 'uncheckpointed'
    shutil.copytree(case.journal, old_journal)
    pending_record = (case.journal / 'publish-1.log').read_bytes()[:24]
    require(len(pending_record) == 24 and pending_record[:8] == b'PRPUBR01', 'wrong journal envelope')
    original_id = int.from_bytes(pending_record[16:24], 'big')
    require(original_id > 0, 'journal must retain the original mail ID')

    with case.smtp('recover', SPOOL_ACK) as server:
        with receive(listener, server, recipient) as peer:
            rows = outbox_rows(probe)
            require(len(rows) == len(previous) + 1 and rows[:-1] == previous and rows[-1].mail_id == original_id,
                    'recovery did not create the original forward task')
            check_sending(rows[-1], 1, MAX_ATTEMPTS)
            peer.accept_data(mime)
            require(peer.body == mime + b'\r\n', 'relayed routed body differs')
            peer.acknowledge()
        wait_for(lambda: outbox_rows(probe)[-1].status == SENT, 'recovered relay marked SENT')
        wait_for(lambda: case.checkpoint() == (1, 1), 'relay checkpoint drained')
        committed = publication(probe)
        require(committed.counts == tuple(n + (i < 3) for i, n in enumerate(before.counts)) and
                len(committed.rows) == len(before.rows) + 1 and committed.rows[:-1] == before.rows and
                receipts() == [f'1\t{original_id}\t1'], 'recovered relay did not publish one receipt and zero UID rows')
        mail, _, _, sender, address, actual_subject, key = committed.rows[-1]
        locator = re.fullmatch(rf'mail-store-v1/{STORE}/file-v1/{original_id}/([0-9a-f]{{32}})', key)
        require((int(mail), sender, address, actual_subject) == (original_id, SENDER, recipient, subject) and
                locator is not None and (case.body_source / f'{mail}-{locator[1]}').read_bytes() == mime,
                'the durable record did not retain its routed body and original envelope')

    # Model the lost-checkpoint window with real committed MariaDB rows. Do not
    # resubmit mail or let a stale journal repeat rows already marked SENT.
    sent = outbox_rows(probe)
    case.journal.rename(case.root / 'checkpointed')
    shutil.copytree(old_journal, case.journal)
    with case.smtp('receipt-replay', SPOOL_ACK) as server:
        wait_for(lambda: case.checkpoint() == (1, 1), 'authoritative MariaDB receipt replay')
        require(publication(probe) == committed and outbox_rows(probe) == sent and
                receipts() == [f'1\t{original_id}\t1'], 'exact receipt replay repeated publication')
        quiet_sink(listener, timeout=.5)
    print('PASS relay spool: 250 before SQL, SIGKILL recovery and exact receipt replay without a second outbox task', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_fixture_args(parser)
    parser.add_argument('--case', choices=('all', *ACK_MODES, SPOOL_ACK), default='all')
    args = parser.parse_args()
    with private_mariadb(args) as probe, probe.sink() as listener:
        for mode in ACK_MODES if args.case == 'all' else (args.case,):
            if mode != SPOOL_ACK:
                check_ordinary(probe, listener, mode)
        if args.case in ('all', SPOOL_ACK):
            check_durable(probe, listener)


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, interrupt)
    try:
        main()
    except Unavailable as exc:
        print(f'SKIP: {exc}', file=sys.stderr)
        sys.exit(SKIP)
    except KeyboardInterrupt:
        sys.exit(130)
    except (smtplib.SMTPException, subprocess.SubprocessError):
        print('FAIL: SMTP protocol or private child process failed or timed out', file=sys.stderr)
        sys.exit(1)
    except (KeyError, OSError, ValueError, RuntimeError) as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        sys.exit(1)
