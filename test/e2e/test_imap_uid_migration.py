#!/usr/bin/env python3
"""Run the IMAP UID cutover against a disposable local MySQL instance."""

import argparse
from contextlib import contextmanager
from email.message import EmailMessage
import imaplib
import json
import os
import re
import secrets
import select
import smtplib
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from mail_config_fixture import resources_config, server_config, write_server_config


ROOT = Path(__file__).resolve().parents[2]
SQL_DIR = ROOT / "config/sql"
FIRST_MAIL = 2128477049055084544
LAST_UID = 4294967294

LEGACY_SCHEMA = """
CREATE TABLE users (
    id BIGINT PRIMARY KEY, mail_address VARCHAR(255) NOT NULL UNIQUE
) ENGINE=InnoDB;
CREATE TABLE mailboxes (
    id BIGINT PRIMARY KEY AUTO_INCREMENT, user_id BIGINT NOT NULL, box_type INT,
    FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE
) ENGINE=InnoDB;
CREATE TABLE mails (
    id BIGINT PRIMARY KEY, body_path VARCHAR(255)
) ENGINE=InnoDB;
CREATE TABLE mail_mailbox (
    id BIGINT PRIMARY KEY AUTO_INCREMENT, mail_id BIGINT NOT NULL,
    mailbox_id BIGINT NOT NULL, user_id BIGINT NOT NULL,
    UNIQUE KEY uk_mail_box_user (mail_id, mailbox_id, user_id),
    INDEX idx_mailbox_id (mailbox_id),
    FOREIGN KEY (mail_id) REFERENCES mails(id) ON DELETE CASCADE,
    FOREIGN KEY (mailbox_id) REFERENCES mailboxes(id) ON DELETE CASCADE,
    FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE
) ENGINE=InnoDB;
CREATE TABLE mailbox_uidnext (
    mailbox_id BIGINT UNSIGNED PRIMARY KEY, uidnext BIGINT UNSIGNED NOT NULL
) ENGINE=InnoDB;
"""


class Mysql:
    def __init__(self, temp, database, port=None):
        self.temp = temp
        self.database = database
        self.port = port
        self.socket = temp / "mysql.sock"
        self.datadir = temp / "data"
        self.log = temp / "mysqld.log"
        self.server = ["mysqld", "--no-defaults", f"--datadir={self.datadir}",
                       f"--log-error={self.log}"]
        self.password = secrets.token_hex(16)
        self.env = dict(os.environ, MYSQL_PWD=self.password)
        self.client = ["mysql", "--no-defaults", "--protocol=socket", f"--socket={self.socket}",
                       "--user=root", "--batch", "--skip-column-names", "--unbuffered"]
        self.command = [*self.client, f"--database={database}"]

    def __enter__(self):
        self.datadir.mkdir()
        try:
            subprocess.run([*self.server, "--initialize-insecure"], timeout=120, check=True)
            init = self.temp / "init.sql"
            init.write_text(f"ALTER USER 'root'@'localhost' IDENTIFIED BY '{self.password}';\n")
            network = (["--bind-address=127.0.0.1", f"--port={self.port}"] if self.port else ["--skip-networking"])
            self.process = subprocess.Popen([*self.server, *network, "--mysqlx=OFF", f"--init-file={init}",
                                             f"--socket={self.socket}", f"--pid-file={self.temp / 'mysql.pid'}"])
            for _ in range(150):
                if self.process.poll() is not None:
                    break
                if self.socket.exists() and self.execute("SELECT 1;", database=False, check=False).returncode == 0:
                    return self
                time.sleep(0.1)
            raise RuntimeError("isolated MySQL did not become ready")
        except Exception:
            self.__exit__(*sys.exc_info())
            raise

    def __exit__(self, kind, value, traceback):
        if hasattr(self, "process") and self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
        if kind is not None and self.log.exists():
            print(self.log.read_text()[-6000:])

    def execute(self, sql, *, database=True, check=True):
        result = subprocess.run(self.command if database else self.client,
                                input=sql, capture_output=True, text=True, timeout=30, env=self.env)
        if check and result.returncode:
            raise RuntimeError(result.stderr)
        return result

    def rows(self, sql):
        return self.execute(sql).stdout.strip().splitlines()

    def reset(self):
        # This server was created by this test and has no network listener.
        self.execute(f"DROP DATABASE IF EXISTS `{self.database}`; CREATE DATABASE `{self.database}`;",
                     database=False)


def link(mail_id, mailbox=90):
    return f"INSERT INTO mail_mailbox (mail_id,mailbox_id,user_id) VALUES ({mail_id},{mailbox},44)"


def mailbox_uids(db):
    return db.rows("SELECT mm.mail_id,u.uid FROM imap_mailbox_uid u "
                   "JOIN mail_mailbox mm ON mm.id=u.mail_mailbox_id "
                   "WHERE u.mailbox_id=90 ORDER BY u.uid;")


def migrate_legacy(db):
    db.reset()
    db.execute(LEGACY_SCHEMA)
    mail_rows = ",".join(f"({FIRST_MAIL + i},'probe/{i}')" for i in range(10))
    db.execute("INSERT INTO users VALUES (44,'uid-probe@example.test'); "
               "INSERT INTO mailboxes VALUES (90,44,1),(91,44,2); "
               "ALTER TABLE mailboxes AUTO_INCREMENT=500; "
               f"INSERT INTO mails VALUES {mail_rows}; "
               f"INSERT INTO mail_mailbox VALUES (100,{FIRST_MAIL + 1},90,44),(80,{FIRST_MAIL},90,44); "
               f"INSERT INTO mailbox_uidnext VALUES (90,{FIRST_MAIL + 10});")
    migration = (SQL_DIR / "migration_imap_uid32.sql").read_text()
    db.execute(migration)
    epochs = db.rows("SELECT mailbox_id,uidvalidity,uidnext FROM imap_mailbox_state ORDER BY mailbox_id;")
    assert len(epochs) == 2, epochs
    inbox, sent = (tuple(map(int, row.split())) for row in epochs)
    assert inbox[0] == 90 and sent[0] == 91 and inbox[2] == 3 and sent[2] == 1, epochs
    assert min(inbox[1], sent[1]) > 499 and inbox[1] != sent[1], epochs
    assert mailbox_uids(db) == [f"{FIRST_MAIL}\t1", f"{FIRST_MAIL + 1}\t2"]
    assert db.rows("SELECT uidnext FROM mailbox_uidnext WHERE mailbox_id=90;") == [str(FIRST_MAIL + 10)]
    assert db.rows(f"SELECT body_path FROM mails WHERE id={FIRST_MAIL};") == ["probe/0"]

    duplicate = link(FIRST_MAIL) + " ON DUPLICATE KEY UPDATE id=mail_mailbox.id"
    assert db.rows(duplicate + "; SELECT ROW_COUNT();") == ["0"]
    db.execute("START TRANSACTION; " + link(FIRST_MAIL + 2) + "; ROLLBACK;")
    assert db.rows("SELECT uidnext FROM imap_mailbox_state WHERE mailbox_id=90;") == ["3"]
    assert not db.rows(f"SELECT id FROM mail_mailbox WHERE mail_id={FIRST_MAIL + 2};")

    with subprocess.Popen(db.command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, env=db.env) as writer:
        try:
            writer.stdin.write("START TRANSACTION; " + link(FIRST_MAIL + 2) + "; SELECT 'held';\n")
            writer.stdin.flush()
            assert select.select([writer.stdout], [], [], 5)[0], "first transaction did not respond"
            assert writer.stdout.readline().strip() == "held"
            blocked = db.execute("SET innodb_lock_wait_timeout=1; " + link(FIRST_MAIL + 3) + ";", check=False)
            assert blocked.returncode and "1205" in blocked.stderr, blocked.stderr
            assert db.rows("SELECT uidnext FROM imap_mailbox_state WHERE mailbox_id=90;") == ["3"]
            writer.stdin.write("COMMIT;\n")
            writer.stdin.close()
            writer.stdin = None
            _, error = writer.communicate(timeout=5)
            assert writer.returncode == 0, error
        finally:
            if writer.poll() is None:
                writer.kill()
    db.execute(link(FIRST_MAIL + 3) + ";")
    assert mailbox_uids(db)[-2:] == [f"{FIRST_MAIL + 2}\t3", f"{FIRST_MAIL + 3}\t4"]
    db.execute(f"DELETE FROM mail_mailbox WHERE mail_id={FIRST_MAIL + 3};")
    assert not db.rows("SELECT uid FROM imap_mailbox_uid WHERE mailbox_id=90 AND uid=4;")
    assert db.rows("SELECT uidnext FROM imap_mailbox_state WHERE mailbox_id=90;") == ["5"]

    db.execute("INSERT INTO mailboxes (user_id,box_type) VALUES (44,3);")
    before = db.rows("SELECT mailbox_id,uidvalidity,uidnext FROM imap_mailbox_state ORDER BY mailbox_id;")
    assert before[-1].startswith("500\t") and before[-1].endswith("\t1"), before
    db.execute(migration)
    assert db.rows("SELECT mailbox_id,uidvalidity,uidnext FROM imap_mailbox_state ORDER BY mailbox_id;") == before
    assert mailbox_uids(db)[-1] == f"{FIRST_MAIL + 2}\t3"

    db.execute("DELETE FROM imap_mailbox_uid WHERE mail_mailbox_id=80;")
    broken = db.execute(migration, check=False)
    assert broken.returncode and "incomplete or invalid UID map" in broken.stderr, broken.stderr
    assert db.rows("SELECT ready FROM imap_uid_schema WHERE id=1;") == ["0"]
    assert db.execute(link(FIRST_MAIL + 4) + ";", check=False).returncode
    db.execute("INSERT INTO imap_mailbox_uid VALUES (80,90,1);")
    db.execute(migration)
    assert db.rows("SELECT ready FROM imap_uid_schema WHERE id=1;") == ["1"]

    # Two rows with only one UID remaining: the whole statement must roll back.
    db.execute(f"UPDATE imap_mailbox_state SET uidnext={LAST_UID} WHERE mailbox_id=91;")
    batch = (f"INSERT INTO mail_mailbox (mail_id,mailbox_id,user_id) "
             f"VALUES ({FIRST_MAIL},91,44),({FIRST_MAIL + 1},91,44) "
             "ON DUPLICATE KEY UPDATE id=mail_mailbox.id;")
    exhausted = db.execute(batch, check=False)
    assert exhausted.returncode and "45000" in exhausted.stderr, exhausted.stderr
    assert not db.rows("SELECT id FROM mail_mailbox WHERE mailbox_id=91;")
    assert db.rows("SELECT uidnext FROM imap_mailbox_state WHERE mailbox_id=91;") == [str(LAST_UID)]
    db.execute(link(FIRST_MAIL, 91) + ";")
    assert db.rows("SELECT uidnext FROM imap_mailbox_state WHERE mailbox_id=91;") == [str(LAST_UID + 1)]
    assert db.rows("SELECT uid FROM imap_mailbox_uid WHERE mailbox_id=91;") == [str(LAST_UID)]
    assert db.execute(link(FIRST_MAIL + 1, 91) + ";", check=False).returncode
    print("PASS legacy migration, safe rerun, visibility lock, rollback, duplicate, expunge and exhaustion")


def check_bootstrap(db, filename):
    db.reset()
    schema = (SQL_DIR / filename).read_text()
    db.execute(schema)
    db.execute("INSERT INTO users (id,mail_address,password,name) VALUES (44,'uid-probe@example.test','test','UID probe'); "
               f"INSERT INTO mails (id,subject,body_path) VALUES ({FIRST_MAIL},'UID probe','probe/body');")
    # Actual SMTP shape: reads mailboxes while only the separate UID state is locked.
    sql = ("INSERT INTO mail_mailbox (mail_id,mailbox_id,user_id) "
           f"SELECT {FIRST_MAIL},mb.id,u.id FROM users u JOIN mailboxes mb ON mb.user_id=u.id AND mb.box_type=1 "
           "WHERE u.id=44 ON DUPLICATE KEY UPDATE id=mail_mailbox.id;")
    assert db.rows(sql + "SELECT ROW_COUNT();") == ["1"]
    assert db.rows(sql + "SELECT ROW_COUNT();") == ["0"]
    assert db.rows("SELECT u.uid,s.uidnext FROM imap_mailbox_uid u "
                   "JOIN imap_mailbox_state s ON s.mailbox_id=u.mailbox_id;") == ["1\t2"]
    print(f"PASS fresh schema {filename} and SMTP membership insert")


@contextmanager
def mail_server(db, binary, port):
    cfg = db.temp / f"{binary}.json"
    protocol = 'smtp' if binary == 'smtpsServer' else 'imap'
    listener = dict(type='tcp', port=port)
    options = None
    if protocol == 'smtp':
        listener.update(auth_policy='off', advertise_starttls=False)
        options = dict(inbound_ack_mode='after_persist', external_delivery_enabled=False, dnsbl_enabled=False,
                       inbound_auth_policy='off', inbound_spf_mode='off', inbound_dkim_mode='off',
                       inbound_dmarc_mode='off', persist_min_available_memory_mb=0)
    config = server_config(protocol, [listener], perf_mode=True, options=options,
                           transport=dict(address='127.0.0.1', metrics={'enabled': False},
                                          io_thread_count=2, worker_thread_count=2, intrusion_detection_enabled=False,
                                          log_to_console=True, log_to_file=False))
    resources = resources_config(system_domain='uid.test', use_database=True, db_config_file=str(db.temp / 'db.json'),
                                 storage={'provider': 'local', 'local': {'mail_path': str(db.temp / 'mail'),
                                          'attachment_path': str(db.temp / 'attachments')}})
    write_server_config(cfg, config, resources)
    log_path = db.temp / f"{binary}.log"
    with log_path.open("w") as log:
        server = subprocess.Popen([str(ROOT / "build" / binary), "-c", str(cfg)],
                                  cwd=db.temp, stdout=log, stderr=subprocess.STDOUT)
        try:
            for _ in range(120):
                if server.poll() is not None:
                    break
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                        break
                except OSError:
                    time.sleep(0.1)
            else:
                raise RuntimeError(f"{binary} did not listen on loopback")
            if server.poll() is not None:
                raise RuntimeError(f"{binary} stopped during startup")
            yield
        except Exception:
            print(log_path.read_text()[-6000:])
            raise
        finally:
            if server.poll() is None:
                server.terminate()
                try:
                    server.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait(timeout=5)


def check_wire(db, smtp_port, imap_port):
    db.reset()
    db.execute((SQL_DIR / "create_tables.sql").read_text())
    login = "uid-probe@uid.test"
    other = "uid-other@uid.test"
    password = "uid-test-" + secrets.token_hex(16)
    db.execute(f"INSERT INTO users (mail_address,password,name) "
               f"VALUES ('{login}','{password}','UID probe'),('{other}','{password}','UID probe 2'); "
               f"CREATE USER 'uid_probe'@'127.0.0.1' IDENTIFIED BY '{password}'; "
               f"GRANT ALL ON `{db.database}`.* TO 'uid_probe'@'127.0.0.1';")
    (db.temp / "db.json").write_text(json.dumps({
        "achieve": "mysql", "host": "127.0.0.1", "port": db.port, "database": db.database,
        "user": "uid_probe", "password": password, "initial_pool_size": 2, "max_pool_size": 4,
    }))

    def ok(result):
        status, data = result
        assert status == "OK", (status, data)
        return data

    def state(client, mailbox, next_uid, messages=None):
        data = ok(client.status(mailbox, "(UIDVALIDITY UIDNEXT MESSAGES)"))[0]
        assert re.search(rb"UIDNEXT (\d+)", data).group(1) == str(next_uid).encode(), data
        if messages is not None:
            assert re.search(rb"MESSAGES (\d+)", data).group(1) == str(messages).encode(), data
        return int(re.search(rb"UIDVALIDITY (\d+)", data).group(1))

    with mail_server(db, "imapsServer", imap_port), mail_server(db, "smtpsServer", smtp_port):
        with imaplib.IMAP4("127.0.0.1", imap_port, timeout=6) as client:
            ok(client.login(login, password))
            inbox_epoch = state(client, "INBOX", 1, messages=0)
            message = EmailMessage()
            message["From"] = "uid-source@example.test"
            message["To"] = f"{login}, {other}"
            message["Subject"] = "uid-smtp-probe"
            message.set_content("verify stable mailbox UIDs")
            with smtplib.SMTP("127.0.0.1", smtp_port, timeout=6) as smtp:
                assert smtp.send_message(message) == {}
            for _ in range(50):
                if db.rows("SELECT uid FROM imap_mailbox_uid ORDER BY mailbox_id;") == ["1", "1"]:
                    break
                time.sleep(0.1)
            else:
                raise AssertionError("SMTP delivery not committed")
            assert state(client, "INBOX", 2, messages=1) == inbox_epoch
            ok(client.create("UidArchive"))
            ok(client.select("INBOX"))
            assert ok(client.uid("SEARCH", None, "ALL")) == [b"1"]
            fetch = ok(client.uid("FETCH", "1", "(UID BODY.PEEK[HEADER.FIELDS (SUBJECT)])"))
            assert any(isinstance(item, tuple) and b"uid-smtp-probe" in item[1] for item in fetch), fetch

            archive_epoch = state(client, "UidArchive", 1)
            result = ok(client.append("UidArchive", None, None, b"Subject: uid-append-probe\r\n\r\nbody\r\n"))
            assert any(f"[APPENDUID {archive_epoch} 1]".encode() in item for item in result), result
            assert state(client, "UidArchive", 2) == archive_epoch != inbox_epoch
            ok(client.uid("COPY", "1", "UidArchive"))
            assert state(client, "UidArchive", 3) == archive_epoch
            ok(client.uid("COPY", "1", "UidArchive"))
            ok(client.xatom("MOVE", "1", "UidArchive"))
            assert state(client, "UidArchive", 3) == archive_epoch
            ok(client.expunge())
            ok(client.select("INBOX"))
            assert client.response("UIDNEXT")[1] == [b"2"]
            assert ok(client.uid("SEARCH", None, "ALL")) == [b""]
            ok(client.select("UidArchive", readonly=True))
            assert client.response("UIDVALIDITY")[1] == [str(archive_epoch).encode()]
            assert ok(client.uid("SEARCH", None, "ALL")) == [b"1 2"]
            for uid_set in ("*:2", "4294967295:*"):
                assert ok(client.uid("FETCH", uid_set, "(UID)")) == [b"2 (UID 2)"], uid_set
    print("PASS loopback SMTP, SELECT/STATUS/EXAMINE, APPENDUID, UID FETCH/COPY, MOVE and EXPUNGE")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--protocol", action="store_true", help="also exercise the built SMTP and IMAP binaries")
    args = parser.parse_args()
    database = os.environ.get("AGENT_DB", "")
    scratch = os.environ.get("AGENT_TMP_ROOT", "")
    if not re.fullmatch(r"mail_agent_[0-9]+", database) or not scratch:
        raise SystemExit("Load the worktree's .agent-env before running this test")
    port = int(os.environ["AGENT_PORT_BASE"]) + 95 if args.protocol else None
    Path(scratch).mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="imap_uid_", dir=scratch) as tmp:
        with Mysql(Path(tmp), database, port) as db:
            migrate_legacy(db)
            check_bootstrap(db, "create_tables.sql")
            check_bootstrap(db, "create_tables_mail2.sql")
            if args.protocol:
                check_wire(db, int(os.environ["AGENT_PORT_SMTP_TCP"]), int(os.environ["AGENT_PORT_IMAP_TCP"]))


if __name__ == "__main__":
    main()
