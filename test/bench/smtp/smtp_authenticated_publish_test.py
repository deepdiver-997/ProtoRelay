#!/usr/bin/env python3
"""Verify authenticated, strict SMTP publication and the durable spool exclusions.

Run from the agent worktree: python3 test/bench/smtp/smtp_authenticated_publish_test.py
Requires segment-enabled SMTP/IMAP binaries, MySQL with performance_schema lock
views, htpasswd with bcrypt, and openssl for the disposable loopback TLS certificate.
All services and observations use the private loopback fixture.
"""

import argparse
import base64
from contextlib import contextmanager
from pathlib import Path
import re
import secrets
import shutil
import smtplib
import ssl
import subprocess
import sys

sys.dont_write_bytecode = True
from smtp_durable_spool_test import (LOOPBACK, WORKTREE, SENDER, isolated_probe, require,
                                     smtp_expect, sql, wait_for)


def loopback_tls(case):
    cert, key, config = (case.root / name for name in ('tls-cert.pem', 'tls-key.pem', 'tls.cnf'))
    config.write_text('[req]\ndistinguished_name = dn\nprompt = no\n[dn]\nCN = SMTP release fixture\n'
                      '[server]\nbasicConstraints = critical,CA:FALSE\n'
                      'keyUsage = critical,digitalSignature,keyEncipherment\n'
                      f'extendedKeyUsage = serverAuth\nsubjectAltName = IP:{LOOPBACK}\n')
    result = subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-sha256', '-days', '1',
                             '-config', str(config), '-extensions', 'server', '-keyout', str(key), '-out', str(cert)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10, env=case.probe.env)
    require(result.returncode == 0, 'could not create the disposable loopback TLS certificate')
    key.chmod(0o600)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_verify_locations(cafile=str(cert))
    return (cert, key), context


@contextmanager
def smtp_client(case, context=None):
    smtp = smtplib.SMTP(LOOPBACK, case.probe.ports['smtp'], local_hostname='probe.test', timeout=10)
    try:
        smtp_expect(smtp.ehlo(), 250, 'initial EHLO')
        if context is not None:
            require(smtp.has_extn('starttls'), 'submission listener did not advertise STARTTLS')
            smtp_expect(smtp.starttls(context=context), 220, 'STARTTLS')
            require(isinstance(smtp.sock, ssl.SSLSocket) and smtp.sock.version() in ('TLSv1.2', 'TLSv1.3'),
                    'submission socket did not negotiate TLS')
            smtp_expect(smtp.ehlo(), 250, 'post-STARTTLS EHLO')
            require(not smtp.has_extn('starttls') and {'LOGIN', 'PLAIN'} <=
                    set(smtp.esmtp_features.get('auth', '').upper().split()),
                    'expected AUTH LOGIN and PLAIN, and no STARTTLS, after upgrade')
        yield smtp
    finally:
        smtp.close()


def b64(raw):
    return base64.b64encode(raw.encode('ascii')).decode('ascii')


def plain_token(address, password):
    return b64(f'\0{address}\0{password}')


def auth_login(smtp, address, password, expected, *, initial=False):
    if initial:
        reply = smtp.docmd('AUTH', f'LOGIN {b64(address)}')
    else:
        smtp_expect(smtp.docmd('AUTH', 'LOGIN'), 334, 'AUTH LOGIN username challenge')
        reply = smtp.docmd(b64(address))
    smtp_expect(reply, 334, 'AUTH LOGIN password challenge')
    smtp_expect(smtp.docmd(b64(password)), expected, 'AUTH LOGIN result')


def auth_plain(smtp, address, password, expected, *, challenge=False):
    token = plain_token(address, password)
    if challenge:
        smtp_expect(smtp.docmd('AUTH', 'PLAIN'), 334, 'AUTH PLAIN challenge')
        reply = smtp.docmd(token)
    else:
        reply = smtp.docmd('AUTH', f'PLAIN {token}')
    smtp_expect(reply, expected, 'AUTH PLAIN result')


def require_no_data_reply(smtp):
    # A TLS read distinguishes application data/EOF from handshake/control records.
    # Do not time out smtplib's buffered reader: it must read the later 250.
    sock = smtp.sock
    timeout = sock.gettimeout()
    try:
        sock.settimeout(.35)
        try:
            sock.recv(1)
        except TimeoutError:
            return
        raise RuntimeError('submission returned a DATA response or closed while the UID row was locked')
    finally:
        sock.settimeout(timeout)


def publication_snapshot(case, inboxes, *, sender=None, subject=None):
    # All observations, including both UID-state rows, are from one independent,
    # non-locking read view. This cannot see the blocked SMTP transaction's writes.
    ids = ','.join(str(inbox.mailbox_id) for inbox in inboxes)
    count = int(subject is not None)
    counts, *rows = sql(case.db,
        'SET TRANSACTION ISOLATION LEVEL REPEATABLE READ; START TRANSACTION READ ONLY; '
        'SELECT (SELECT COUNT(*) FROM mails),(SELECT COUNT(*) FROM mail_recipients),'
        '(SELECT COUNT(*) FROM mail_mailbox),(SELECT COUNT(*) FROM imap_mailbox_uid),'
        '(SELECT COUNT(*) FROM mail_outbox),(SELECT COUNT(*) FROM attachments); '
        'SELECT mailbox_id,uidvalidity,uidnext FROM imap_mailbox_state '
        f'WHERE mailbox_id IN ({ids}) ORDER BY mailbox_id; '
        'SELECT m.id,m.subject,m.body_path,r.id,r.sender,r.recipient,r.status,'
        'COALESCE(r.source_message_id,\'\'),mm.id,mm.user_id,mm.mailbox_id,mm.is_deleted,u.uid '
        'FROM mails m JOIN mail_recipients r ON r.mail_id=m.id '
        'JOIN users a ON a.mail_address=r.recipient '
        'JOIN mail_mailbox mm ON mm.mail_id=m.id AND mm.user_id=a.id '
        'JOIN imap_mailbox_uid u ON u.mail_mailbox_id=mm.id AND u.mailbox_id=mm.mailbox_id '
        'ORDER BY mm.mailbox_id; COMMIT;', label='multi-recipient publication snapshot')
    inboxes = sorted(inboxes, key=lambda inbox: inbox.mailbox_id)
    states, published = rows[:len(inboxes)], rows[len(inboxes):]
    copies = len(inboxes) * count
    require(tuple(map(int, counts.split('\t'))) == (count, copies, copies, copies, 0, 0),
            'unexpected DB row counts for mail, recipient, membership, UID, outbox or attachments')
    require([tuple(map(int, state.split('\t'))) for state in states] ==
            [(inbox.mailbox_id, inbox.uidvalidity, inbox.uidnext + count) for inbox in inboxes],
            'INBOX UIDNEXT or UIDVALIDITY did not match the expected publication state')
    require(len(published) == copies, 'unexpected number of joined recipient/INBOX/UID rows')
    if count:
        bodies, relations, memberships = set(), set(), set()
        for line, inbox in zip(published, inboxes):
            mail_id, actual_subject, key, relation, actual_sender, address, status, source_id, membership, \
                user_id, mailbox_id, deleted, uid = line.split('\t')
            require((actual_subject, actual_sender, address, status, source_id, deleted) ==
                    (subject, sender, inbox.address, '1', '', '0') and
                    (int(user_id), int(mailbox_id), int(uid)) == (inbox.user_id, inbox.mailbox_id, inbox.uidnext),
                    'published recipient or exact INBOX UID does not match the SMTP transaction')
            locator = re.fullmatch(r'local-segment-v1/[0-9a-f]{32}/[0-9]+/[1-9][0-9]*/([1-9][0-9]*)', key)
            require(locator is not None and locator[1] == mail_id and min(int(relation), int(membership)) > 0,
                    'publication did not use a committed segment locator and valid relation IDs')
            bodies.add((mail_id, key))
            relations.add(relation)
            memberships.add(membership)
        require(len(bodies) == 1 and len(relations) == len(memberships) == copies,
                'expected one common mail/body and distinct recipient and INBOX relations')
    return published


def check_authenticated_publish(probe):
    case = probe.new_case('authenticated-publish', recipient_label='submit-inbox-two')
    # Send to the unlocked inbox first; hold the second inbox's UID allocation.
    inboxes = (case.add_inbox('submit-inbox-one'), case.inbox)
    require(len({inbox.user_id for inbox in inboxes}) == len({inbox.mailbox_id for inbox in inboxes}) == 2,
            'submission recipients must have distinct existing local INBOXes')
    sender = case.add_inbox('submit-sender').address
    password, bad_password = probe.imap_password, 'bad-' + secrets.token_hex(18)
    tls_files, context = loopback_tls(case)
    subject = 'Authenticated after_db_publish to two INBOXes'
    mime = (f'From: {sender}\r\nTo: {inboxes[0].address}, {inboxes[1].address}\r\nSubject: {subject}\r\n'
            'MIME-Version: 1.0\r\nContent-Type: text/plain; charset=us-ascii\r\n\r\n'
            'Both INBOXes must expose this exact message.').encode('ascii')

    with case.server('smtp', 'strict', ack_mode='after_db_publish', require_auth=True, tls_files=tls_files) as server:
        with smtp_client(case, context) as smtp:
            smtp_expect(smtp.mail(sender), 530, 'MAIL before AUTH LOGIN')
            auth_login(smtp, sender, bad_password, 535)
            smtp_expect(smtp.mail(sender), 530, 'MAIL after failed AUTH LOGIN')
            auth_login(smtp, sender, password, 235, initial=True)
            smtp_expect(smtp.mail(sender), 250, 'MAIL after successful AUTH LOGIN')
            smtp_expect(smtp.rset(), 250, 'RSET after LOGIN control (no DATA)')
            smtp_expect(smtp.quit(), 221, 'LOGIN control QUIT')

        with smtp_client(case, context) as smtp:
            auth_plain(smtp, sender, bad_password, 535, challenge=True)
            smtp_expect(smtp.mail(sender), 530, 'MAIL after failed AUTH PLAIN')
            auth_plain(smtp, sender, password, 235)
            # Even a valid local address cannot override the authenticated envelope sender.
            smtp_expect(smtp.mail(inboxes[0].address), 250, 'authenticated MAIL FROM')
            for inbox in inboxes:
                smtp_expect(smtp.rcpt(inbox.address), 250, 'existing local RCPT TO')
            publication_snapshot(case, inboxes)
            with case.hold_uid_row() as blocker:
                smtp_expect(smtp.docmd('DATA'), 354, 'two-recipient DATA')
                smtp.send(mime + b'\r\n.\r\n')
                wait_for(lambda: case.uid_lock_wait(blocker), 'strict SMTP InnoDB wait on the second INBOX UID row')
                publication_snapshot(case, inboxes)
                require_no_data_reply(smtp)
                require(case.uid_lock_wait(blocker), 'SMTP stopped waiting before the UID lock was released')
            smtp_expect(smtp.getreply(), 250, 'final DATA after UID lock release')
            published = publication_snapshot(case, inboxes, sender=sender, subject=subject)
            smtp_expect(smtp.quit(), 221, 'successful submission QUIT')

        with case.server('imap', 'verify') as imap:
            for inbox in inboxes:
                require(case.read_imap_inbox(inbox, [inbox.uidnext]) == [mime],
                        'IMAP did not return the exact accepted MIME in both INBOXes')
        require(publication_snapshot(case, inboxes, sender=sender, subject=subject) == published,
                'published identities changed during IMAP verification')

    smtp_log, imap_log = server.log.read_bytes(), imap.log.read_bytes()
    for value in (password, bad_password):
        require(all(secret.encode('ascii') not in smtp_log and secret.encode('ascii') not in imap_log
                    for secret in (value, b64(value), plain_token(sender, value))),
                'fixture service logs contain authentication secrets')
    require(b'SMTP inbound ACK: policy=after_db_publish path=after_db_publish' in smtp_log and
            b'SMTP_DURABLE_' not in smtp_log and not list(case.root.glob('journal*')),
            'authenticated submission did not use the strict ordinary database publication path')
    print('PASS authenticated: verified STARTTLS, LOGIN/PLAIN failure and success, blocked DATA with no partial '
          'commit, then exact MIME and UIDs in two INBOXes; no credential leak in service logs', flush=True)


def check_spool_exclusions(probe):
    from smtp_durable_spool_batch_test import RECEIPT, RECEIPT_DDL

    case = probe.new_case('spool-negative')
    sql(case.db, RECEIPT_DDL, label='private SQL publication receipt setup')
    inboxes = (case.inbox, case.add_inbox('spool-negative-two'))
    first, second = (inbox.address for inbox in inboxes)
    profile = dict(spool=True, batch=1, connections=1, recipients=(first, second))
    for phase, incompatible in (('auth-on', {'require_auth': True}),
                                ('strict-ack', {'ack_mode': 'after_db_publish'})):
        with case.server('smtp', phase, expect_startup_failure=True, **profile, **incompatible) as rejected:
            log = rejected.log.read_bytes()
            require(b'SMTP durable spool requires the isolated loopback fixture' in log and
                    b'SMTP_DURABLE_BATCH_READY' not in log,
                    f'durable spool did not explicitly reject the {phase} configuration')

    with case.server('smtp', 'guarded-protocol', **profile) as server:
        ready = f'SMTP_DURABLE_BATCH_READY recipients={first},{second} batch=1 connections=1'.encode('ascii')
        wait_for(lambda: ready in server.log.read_bytes(), 'the spool to pin both existing local recipients')
        with smtp_client(case) as smtp:
            require(not smtp.has_extn('auth'), 'spool listener advertised AUTH')
            for mechanism in ('LOGIN', 'PLAIN'):
                reply = smtp.docmd('AUTH', mechanism)
                smtp_expect(reply, 502, f'spool AUTH {mechanism}')
                require(reply[1] == b'AUTH disabled for this listener', 'spool did not explicitly disable AUTH')

            # Prove the second target is valid as the only recipient before
            # testing that its rejection depends on already having a recipient.
            smtp_expect(smtp.mail(SENDER), 250, 'spool MAIL (second-recipient control)')
            smtp_expect(smtp.rcpt(second), 250, 'second target as the only RCPT')
            smtp_expect(smtp.rset(), 250, 'spool control RSET')
            smtp_expect(smtp.mail(SENDER), 250, 'spool MAIL (second-recipient guard)')
            smtp_expect(smtp.rcpt(first), 250, 'first spool RCPT')
            reply = smtp.rcpt(second)
            smtp_expect(reply, 550, 'second spool RCPT in one SMTP transaction')
            require(reply[1] == b'5.7.1 Only one pinned local recipient is allowed',
                    'second spool recipient was rejected for an unexpected reason')
            smtp_expect(smtp.rset(), 250, 'abandon the rejected multi-recipient transaction without DATA')
            smtp_expect(smtp.quit(), 221, 'spool QUIT')

        require(not any(server.markers(kind) for kind in ('ACK', 'PUBLISH_START', 'PUBLISHED')),
                'the rejected spool commands were acknowledged or published')
    publication_snapshot(case, inboxes)
    require(sql(case.db, f'SELECT COUNT(*) FROM {RECEIPT};', label='negative spool receipts') == ['0'] and
            not list((case.root / 'journal-batch').glob('publish-*.log')),
            'the rejected spool commands produced a journal record or publication receipt')
    print('PASS spool exclusions: rejected AUTH-enabled and strict-ACK configs, both AUTH commands, and a second '
          'valid pinned RCPT; no journal record, DB publication or UID change', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin-dir', type=Path, default=WORKTREE / 'build/segment')
    parser.add_argument('--case', choices=('all', 'authenticated', 'spool-negative'), default='all')
    args = parser.parse_args()
    if args.case != 'spool-negative':
        require(shutil.which('openssl'), 'openssl must be on PATH for the STARTTLS case')
    with isolated_probe(args.bin_dir) as probe:
        if args.case in ('all', 'authenticated'):
            check_authenticated_publish(probe)
        if args.case in ('all', 'spool-negative'):
            check_spool_exclusions(probe)


if __name__ == '__main__':
    main()
