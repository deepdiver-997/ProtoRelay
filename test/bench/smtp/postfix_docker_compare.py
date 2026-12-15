#!/usr/bin/env python3
"""Run the local SMTP/IMAP comparison inside the disposable offline lab only."""

import argparse
from collections import Counter
from contextlib import contextmanager, ExitStack
import crypt
import imaplib
import itertools
import json
import os
from pathlib import Path
import pwd
import re
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from smtp_pipeline_bench import run_smtp_load

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from mail_config_fixture import resources_config, server_config, write_server_config

LAB = Path('/lab')
ROOT = LAB / 'comparison'
SRC = LAB / 'src'
BUILD = SRC / 'build'
KIT = LAB / 'dbkit'
LOOPBACK = '127.0.0.1'
DOMAIN = 'test.local'
SCHEMA = 'mail_agent_4'
SENDER = 'sender@synthetic.invalid'
PROTO_SMTP, PROTO_IMAP = 20436, 20434
PF_SMTP, PF_IMAP = 25, 143
ACCOUNTS = [f'bench{i:02d}@{DOMAIN}' for i in range(64)]
LOG = ROOT / 'postfix.log'
DB_ENV = dict(os.environ, LD_LIBRARY_PATH=f'{KIT}/libs:{KIT}/lib64/mysql/private')


def emit(event, **fields):
    print(json.dumps(dict(event=event, **fields)), flush=True)


def run(*argv, env=None, text=None, timeout=25):
    return subprocess.run(argv, input=text, text=True, env=env, check=True, timeout=timeout,
                          capture_output=True).stdout


def wait_socket(port, process):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline and process.poll() is None:
        try:
            with socket.create_connection((LOOPBACK, port), timeout=.3) as sock:
                if sock.recv(512):
                    return
        except OSError:
            pass
        time.sleep(.05)
    raise RuntimeError(f'lab service on loopback:{port} did not start')


@contextmanager
def service(argv, log, port=0, env=None, stop=None):
    with log.open('ab') as output:
        proc = subprocess.Popen(argv, stdout=output, stderr=subprocess.STDOUT, env=env, cwd=ROOT)
        try:
            if port:
                wait_socket(port, proc)
            yield proc
        finally:
            if proc.poll() is None:
                if stop:
                    try:
                        run(*stop)
                    finally:
                        if proc.poll() is None:
                            proc.terminate()
                else:
                    proc.terminate()
                try:
                    proc.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
                    raise RuntimeError(f'lab service needs forced shutdown: {argv[0]}')


def make_system_users():
    for address in ACCOUNTS:
        name = address.split('@')[0]
        home = ROOT / 'homes' / name
        try:
            user = pwd.getpwnam(name)
        except KeyError:
            run('useradd', '-m', '-d', str(home), '-s', '/usr/sbin/nologin', name)
            user = pwd.getpwnam(name)
        if Path(user.pw_dir) != home:
            raise RuntimeError('unexpected existing benchmark account home')


def setup_postfix(password):
    make_system_users()
    queue = ROOT / 'postfix-queue'
    if not queue.exists():
        shutil.copytree('/var/spool/postfix', queue, symlinks=True, copy_function=shutil.copy2)
        # copytree does not preserve ownership; take it from the package's spool template.
        for old in Path('/var/spool/postfix').rglob('*'):
            st = old.lstat()
            os.chown(queue / old.relative_to('/var/spool/postfix'), st.st_uid, st.st_gid, follow_symlinks=False)
    settings = dict(myhostname=f'mx.{DOMAIN}', mydomain=DOMAIN, mydestination=f'{DOMAIN}, localhost',
                    queue_directory=str(queue), inet_interfaces=LOOPBACK, inet_protocols='ipv4',
                    mynetworks='127.0.0.0/8', relay_domains='', relayhost='', transport_maps='',
                    virtual_alias_maps='', virtual_mailbox_domains='', alias_maps='', alias_database='',
                    smtpd_tls_security_level='none', smtp_tls_security_level='none', smtpd_sasl_auth_enable='no',
                    smtpd_relay_restrictions='reject_unauth_destination', home_mailbox='Maildir/',
                    maillog_file_prefixes=str(ROOT), maillog_file=str(LOG), smtpd_client_port_logging='yes')
    run('postconf', '-e', *(f'{k}={v}' for k, v in settings.items()))
    run('postfix', 'check')
    dove = ROOT / 'dovecot.conf'
    dove.write_text(f'''protocols = imap
listen = {LOOPBACK}
base_dir = {ROOT}/dovecot-run
log_path = {ROOT}/dovecot.log
ssl = no
disable_plaintext_auth = no
auth_mechanisms = plain login
auth_username_format = %Ln
mail_location = maildir:~/Maildir
passdb {{
  driver = static
  args = password={{PLAIN}}{password}
}}
userdb {{
  driver = passwd
}}
''')
    os.chmod(dove, 0o600)
    return dove


def reset_maildirs():
    # Only these disposable homes are accepted by make_system_users().
    for address in ACCOUNTS:
        home = ROOT / 'homes' / address.split('@')[0]
        maildir = home / 'Maildir'
        if maildir.is_dir() and not maildir.is_symlink():
            shutil.rmtree(maildir)


@contextmanager
def postfix_stack(dove, trace=None):
    reset_maildirs()
    command = ['postfix', 'start-fg']
    if trace:
        command = ['strace', '-ff', '-T', '-e', 'trace=execve,fsync,fdatasync', '-o', str(trace)] + command
    with service(command, ROOT/'postfix-master.log', PF_SMTP, stop=['postfix', 'stop']):
        with service(['dovecot', '-F', '-c', str(dove)], ROOT/'dovecot-master.log', PF_IMAP):
            if run('postqueue', '-j').strip():
                raise RuntimeError('expected empty lab Postfix queue')
            yield PF_SMTP, PF_IMAP


class Mysql:
    def __init__(self):
        self.data = ROOT / 'mysql-data'
        self.state = ROOT / 'mysql-run'
        self.socket = self.state / 'mysql.sock'
        self.command = [str(KIT/'bin/mysqld'), '--no-defaults', f'--basedir={KIT}',
                        f'--datadir={self.data}', f'--lc-messages-dir={KIT}/share',
                        f'--plugin-dir={KIT}/lib64/mysql/plugin', '--user=prbenchdb']
        self.client = [str(KIT/'bin/mysql'), '--no-defaults', '--protocol=SOCKET', f'--socket={self.socket}',
                       '--user=root', '--batch', '--skip-column-names']
        self.password = secrets.token_hex(18)
        self.log = ROOT/'mysql.log'

    def sql(self, text, db=None):
        return run(*self.client, *([db] if db else []), env=DB_ENV, text=text)

    def init(self, password):
        config_path = ROOT / 'db.json'
        if config_path.is_file():
            self.password = json.loads(config_path.read_text())['password']
            return
        try:
            user = pwd.getpwnam('prbenchdb')
        except KeyError:
            run('useradd', '--system', '-M', '-s', '/usr/sbin/nologin', 'prbenchdb')
            user = pwd.getpwnam('prbenchdb')
        self.data.mkdir(mode=0o700, exist_ok=True)
        self.state.mkdir(mode=0o700, exist_ok=True)
        for path in (self.data, self.state):
            os.chown(path, user.pw_uid, user.pw_gid)
        self.log.touch()
        os.chown(self.log, user.pw_uid, user.pw_gid)
        if not (self.data/'mysql').is_dir():
            run(*self.command, f'--log-error={self.log}', '--initialize-insecure', env=DB_ENV, timeout=60)
        with self.serve():
            self.sql(f"CREATE DATABASE `{SCHEMA}`; CREATE USER 'pbench'@'127.0.0.1' IDENTIFIED BY '{self.password}';"
                     f"GRANT ALL ON `{SCHEMA}`.* TO 'pbench'@'127.0.0.1';")
            self.sql((SRC/'config/sql/create_tables.sql').read_text(), SCHEMA)
            hashed = crypt.crypt(password, crypt.mksalt(crypt.METHOD_BLOWFISH, rounds=16))
            values = ','.join(f"('{address}','{hashed}','docker benchmark')" for address in ACCOUNTS)
            self.sql(f'INSERT INTO users(mail_address,password,name) VALUES {values};', SCHEMA)
        config_path.write_text(json.dumps(dict(achieve='mysql', database=SCHEMA, host=LOOPBACK, port=3306,
                                               user='pbench', password=self.password, initial_pool_size=8,
                                               max_pool_size=8)))
        os.chmod(config_path, 0o600)

    @contextmanager
    def serve(self):
        opts = [f'--socket={self.socket}', '--port=3306', f'--bind-address={LOOPBACK}', '--mysqlx=OFF',
                '--skip-name-resolve', '--secure-file-priv=NULL', f'--pid-file={self.state}/mysql.pid', f'--log-error={self.log}',
                '--innodb-buffer-pool-size=256M', '--innodb-flush-log-at-trx-commit=1', '--sync-binlog=1']
        with service(self.command + opts, self.log, env=DB_ENV) as proc:
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline and proc.poll() is None:
                if self.socket.exists():
                    try:
                        row = self.sql('SELECT @@datadir,@@bind_address,@@port;').strip().split('\t')
                    except subprocess.CalledProcessError:
                        pass
                    else:
                        if row != [str(self.data)+'/', LOOPBACK, '3306']:
                            raise RuntimeError('MySQL instance identity mismatch')
                        break
                time.sleep(.05)
            else:
                raise RuntimeError('private MySQL did not become ready')
            yield


@contextmanager
def proto_stack(mysql, mode, work):
    with ExitStack() as stack:
        stack.enter_context(mysql.serve())
        mysql.sql('DELETE FROM mails;', SCHEMA)
        for protocol, port in [('smtp', PROTO_SMTP), ('imap', PROTO_IMAP)]:
            is_smtp = protocol == 'smtp'
            name = 'smtpsServer' if is_smtp else 'imapsServer'
            listener = {'type': 'tcp', 'port': port}
            options = None
            if is_smtp:
                listener['auth_policy'] = 'off'
                options = dict(inbound_ack_mode='after_persist', external_delivery_enabled=False,
                               reject_unauthenticated_local_sender=False, inbound_mime_parse_limit_bytes=0,
                               inbound_spf_mode='off', inbound_dkim_mode='off', inbound_dmarc_mode='off',
                               dnsbl_enabled=False, persist_min_available_memory_mb=0)
            config = server_config(protocol, [listener], perf_mode=is_smtp, options=options,
                                   snowflake_worker_id=2 if is_smtp else 20, snowflake_datacenter_id=0,
                                   transport=dict(address=LOOPBACK, io_thread_count=2, worker_thread_count=4,
                                                  metrics={'enabled': False}, intrusion_detection_enabled=False,
                                                  log_level='info', log_to_console=True, log_to_file=False))
            resources = resources_config(system_name=f'benchmark-{protocol}', system_domain=DOMAIN,
                                         use_database=True, db_config_file=str(ROOT / 'db.json'),
                                         storage=dict(provider='local', local=dict(mail_path=str(work / 'mail'),
                                                      attachment_path=str(work / 'attachments'), commit_mode='offload',
                                                      max_pending_commits=256)))
            config_path = work / f'{protocol}.json'
            write_server_config(config_path, config, resources)
            env = dict(os.environ)
            env.pop('PROTORELAY_SMTP_DB_EXPERIMENT', None)
            if is_smtp and mode == 'multi':
                env['PROTORELAY_SMTP_DB_EXPERIMENT'] = 'batch-4-multi-row'
            if is_smtp and work.name.startswith('diagnostic-'):
                env['PROTORELAY_SMTP_TIMING_EVERY'] = '1'
            stack.enter_context(service([str(BUILD/name), '-c', str(config_path)], work/f'{protocol}.log', port, env=env))
        yield PROTO_SMTP, PROTO_IMAP


def imap_count(port, account, password, sample):
    with imaplib.IMAP4(LOOPBACK, port, timeout=4) as imap:
        imap.login(account, password)
        if imap.select('INBOX', readonly=True)[0] != 'OK':
            raise RuntimeError('cannot read benchmark INBOX')
        status, rows = imap.uid('SEARCH', None, 'ALL')
        if status != 'OK' or len(rows) != 1:
            raise RuntimeError('invalid UID SEARCH result')
        uids = rows[0].split() if rows[0] else []
        if len(set(uids)) != len(uids) or any(not uid.isdigit() or int(uid) < 1 for uid in uids):
            raise RuntimeError('invalid IMAP UID set')
        if sample and uids:
            status, rows = imap.uid('FETCH', uids[-1], '(BODY.PEEK[])')
            chunks = [part[1] for part in rows if isinstance(part, tuple) and isinstance(part[1], bytes)]
            if status != 'OK' or len(chunks) != 1 or b'Subject: b' not in chunks[0] or not chunks[0].rstrip(b'\r\n').endswith(b'hi'):
                raise RuntimeError('benchmark body could not be read back by IMAP')
        return len(uids)


def verify_mailboxes(port, expected, password, sample):
    deadline = time.monotonic() + 20
    for account, count in expected.items():
        while time.monotonic() < deadline:
            actual = imap_count(port, account, password, sample)
            if actual == count:
                break
            if actual > count:
                raise RuntimeError(f'mailbox contains {actual}, expected at most {count}')
            time.sleep(.01)
        else:
            raise RuntimeError('mailbox did not contain all confirmed messages after drain')


def load(port, work, recipients, count, clients, rate):
    return run_smtp_load(BUILD/'smtp_client', port, work, dict(os.environ), clients, count, SENDER,
                         recipients, offered_rate=rate, connection_stats=rate is not None)


def expected_counts(recipients, count, clients):
    # Match smtp_client.cpp's per-lane quota and (lane + index) recipient rotation.
    return Counter(recipients[(lane+i) % len(recipients)]
                   for lane in range(clients) for i in range(count//clients+(lane<count % clients)))


def postfix_log_totals(offset):
    with LOG.open('rb') as log:
        log.seek(offset)
        lines = log.read().decode(errors='replace')
    qids = re.findall(r'postfix/smtpd\[\d+\]: (\w+): client=', lines)
    delivered = re.findall(r'postfix/local\[\d+\]: (\w+): .* status=sent \(delivered to maildir\)', lines)
    if len(set(qids)) != len(qids) or len(set(delivered)) != len(delivered) or set(qids) != set(delivered):
        raise RuntimeError(f'Postfix queue ID membership mismatch ({len(qids)} accepted, {len(delivered)} delivered)')
    return len(delivered)


def take_case(mode, distribution, rate, run_number, mysql, dove, password, smoke=False, count_override=None):
    work = Path(tempfile.mkdtemp(prefix=f'case-{run_number}-{mode}-{distribution}-{rate}-', dir=ROOT))
    stack = postfix_stack(dove) if mode == 'postfix' else proto_stack(mysql, mode, work)
    clients, count = (8, 64) if smoke else (64, count_override or 4096)
    recipients = ACCOUNTS[:1] if distribution == 'hot' else ACCOUNTS[:clients]
    emit('case_start', mode=mode, shape=distribution, rate=rate, round=run_number)
    with stack as (smtp, imap):
        load(smtp, work, recipients, len(recipients), 1, None)
        verify_mailboxes(imap, Counter({r: 1 for r in recipients}), password, False)
        offset = LOG.stat().st_size if mode == 'postfix' else 0
        result = load(smtp, work, recipients, count, clients, rate)
        expected = expected_counts(recipients, count, clients)
        verify_mailboxes(imap, expected + Counter({r: 1 for r in recipients}), password, True)
        if mode == 'postfix':
            deadline = time.monotonic() + 4
            while run('postqueue', '-j').strip():
                if time.monotonic() >= deadline:
                    raise RuntimeError('Postfix did not drain the lab queue')
                time.sleep(.03)
            if postfix_log_totals(offset) != count:
                raise RuntimeError('Postfix logfile did not reconcile with confirmed workload')
        else:
            expected_n = str(count + len(recipients))
            if mysql.sql('SELECT COUNT(DISTINCT id) FROM mails;', SCHEMA).strip() != expected_n or \
                    mysql.sql('SELECT COUNT(*) FROM mail_outbox;', SCHEMA).strip() != '0':
                raise RuntimeError('ProtoRelay MySQL did not reconcile with mailboxes and SMTP replies')
    if mode == 'multi':
        matches = re.findall(r'SMTP_META_BATCH[^\n]+', (work/'smtp.log').read_text())
        if len(matches) != 1:
            raise RuntimeError('expected one ProtoRelay metadata batch shutdown summary')
        result['batch'] = dict((k, int(v)) for k, v in re.findall(r'(\w+)=(\d+)', matches[0]))
        if result['batch']['records'] != count+len(recipients) or result['batch']['bypassed'] or \
                result['batch']['failed'] or result['batch']['statements'] != 3*result['batch']['commits']:
            raise RuntimeError('ProtoRelay optimized SQL lane was not exercised cleanly')
    emit('case_result', mode=mode, shape=distribution, rate=rate, round=run_number,
         verified=count, warmup=len(recipients), smtp=result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    phase = parser.add_mutually_exclusive_group()
    phase.add_argument('--smoke', action='store_true')
    phase.add_argument('--diagnostic', action='store_true')
    phase.add_argument('--calibration', action='store_true', help='low-rate matched 1,024-message hot cohort')
    parser.add_argument('--trace-postfix', action='store_true', help='strace a separate Postfix diagnostic only')
    parser.add_argument('--refresh-imap', action='store_true', help='re-EXAMINE on each diagnostic poll')
    args = parser.parse_args()
    if (args.trace_postfix or args.refresh_imap) and not args.diagnostic:
        parser.error('trace and refresh options require --diagnostic')
    interfaces = [name for _, name in socket.if_nameindex()
                  if int((Path('/sys/class/net')/name/'flags').read_text(), 16) & 1]
    if not Path('/.dockerenv').is_file() or os.geteuid() != 0 or interfaces != ['lo'] \
            or Path('/var/run/docker.sock').exists():
        raise RuntimeError('requires a disposable root container with only loopback, no Docker socket')
    ROOT.mkdir(exist_ok=True)
    (ROOT/'homes').mkdir(exist_ok=True)
    password_file = ROOT/'mailbox-password'
    if not password_file.is_file():
        password_file.write_text(secrets.token_hex(16))
        os.chmod(password_file, 0o600)
    password = password_file.read_text()
    dove = setup_postfix(password)
    mysql = Mysql()
    mysql.init(password)
    emit('versions', postfix=run('postconf','-h','mail_version').strip(), dovecot=run('dovecot','--version').strip(),
         mysql=run(str(KIT/'bin/mysql'),'--version',env=DB_ENV).strip(), active_interfaces=interfaces)
    if args.diagnostic:
        from postfix_compare_probe import diagnose
        for mode in (('postfix',) if args.trace_postfix else ('postfix', 'stock', 'multi')):
            work = Path(tempfile.mkdtemp(prefix=f'diagnostic-{mode}-', dir=ROOT))
            trace = work / 'sync.trace' if args.trace_postfix else None
            stack = postfix_stack(dove, trace=trace) if mode == 'postfix' else proto_stack(mysql, mode, work)
            with stack as (smtp, imap):
                result = diagnose(smtp, imap, ACCOUNTS[0], SENDER, password, 24,
                                  LOG if mode == 'postfix' else None, refresh=args.refresh_imap)
                emit('diagnostic', mode=mode, trace=str(trace) if trace else None, work=str(work), **result)
                if result['counts']['accepted'] != 24 or result['counts']['visible'] != 24:
                    raise RuntimeError(f'incomplete diagnostic: {mode}')
    elif args.smoke:
        for mode in ('postfix', 'stock', 'multi'):
            take_case(mode, 'spread', 1000, 0, mysql, dove, password, smoke=True)
    elif args.calibration:
        for mode in ('postfix', 'stock', 'multi'):
            take_case(mode, 'hot', 300, 0, mysql, dove, password, count_override=1024)
    else:
        cells = list(itertools.product(('hot','spread'), (1500, 3500), ('postfix','stock','multi')))
        invalid = 0
        for round_no, order in [(1, cells), (2, reversed(cells))]:
            for shape, rate, mode in order:
                try:
                    take_case(mode, shape, rate, round_no, mysql, dove, password, False)
                except (RuntimeError, OSError, subprocess.SubprocessError, imaplib.IMAP4.error) as error:
                    invalid += 1
                    emit('case_invalid', mode=mode, shape=shape, rate=rate, round=round_no,
                         error=f'{type(error).__name__}: {error}')
        emit('matrix_end', invalid=invalid)
        if invalid:
            raise SystemExit(1)


if __name__ == '__main__':
    main()
