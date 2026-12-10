"""Low-rate sequential SMTP / read-only IMAP probe for a fresh loopback fixture."""

from collections import Counter
from email import policy
from email.parser import BytesHeaderParser
import imaplib
import math
import pathlib
import re
import secrets
import smtplib
import stat
import threading
import time


_HOST = "127.0.0.1"
_SEND_INTERVAL = 0.040
_IMAP_POLL_INTERVAL = 0.005
_LOG_POLL_INTERVAL = 0.050
_IO_TIMEOUT = 2.0
_SETUP_TIMEOUT = 5.0
_DRAIN_TIMEOUT = 5.0
_LOG_LIMIT = 1024 * 1024
_BODY = b"hi\r\n"  # Stock smtp_client.cpp's attachment-free payload.
_QUEUE_ID = re.compile(rb"\bqueued as ([A-Za-z0-9]+)\s*$", re.IGNORECASE)
_LOG_LINE = re.compile(
    rb"\bpostfix(?:-[\w-]+)?/(?:[\w-]+/)*(smtpd|cleanup|qmgr|local)"
    rb"\[\d+\]: ([A-Za-z0-9]+): (.*)"
)
_LOG_MARKS = ("smtpd", "cleanup", "qmgr_active", "local_sent", "qmgr_removed")
_NUMBER = rb"\d+(?:\.\d+)?"
_DELAY = re.compile(rb"(?:^|, )delay=(" + _NUMBER + rb")(?=,|$)")
_DELAYS = re.compile(rb"(?:^|, )delays=(" + rb"/".join([_NUMBER] * 4) + rb")(?=,|$)")


def _ms(start, end):
    return (end - start) / 1_000_000


def _search(inbox, refresh=False):
    start = time.monotonic_ns()
    if refresh and inbox.select("INBOX", readonly=True)[0] != "OK":
        raise imaplib.IMAP4.error("EXAMINE refresh")
    status, data = inbox.uid("SEARCH", None, "ALL")
    uids = {uid for row in data if row for uid in row.split()}
    if status != "OK" or any(not re.fullmatch(rb"[1-9]\d*", uid) for uid in uids):
        raise imaplib.IMAP4.error("UID SEARCH")
    return start, uids


def _fetch(inbox, uid):
    status, data = inbox.uid("FETCH", uid, "(UID BODY.PEEK[])")
    finished = time.monotonic_ns()
    if status != "OK":
        return None
    for index, row in enumerate(data):
        if not isinstance(row, tuple):
            continue
        prefix, raw = row
        if not re.search(rb"\bBODY\[\] \{\d+\}$", prefix, re.IGNORECASE):
            continue
        suffix = data[index + 1] if index + 1 < len(data) else None
        metadata = prefix + b" " + (suffix if isinstance(suffix, bytes) else b"")
        if not re.search(rb"(?:^|[ (])UID " + uid + rb"(?=[ )])", metadata, re.IGNORECASE):
            continue
        header, separator, body = raw.replace(b"\r\n", b"\n").partition(b"\n\n")
        subjects = BytesHeaderParser(policy=policy.default).parsebytes(header).get_all("Subject", [])
        subject = str(subjects[0]) if len(subjects) == 1 else None
        # Match the exact one-line body. ProtoRelay can consume the ending CRLF
        # as part of the SMTP terminator; Maildir preserves the line ending.
        return finished, subject, bool(separator and body in (b"hi", b"hi\n"))
    return None


class _Observer:
    def __init__(self, port, recipient, password, subjects, refresh):
        self.ready = threading.Event()
        self.stop = threading.Event()
        self.empty = False
        self.error = None
        self.observed = {}
        self.lock = threading.Lock()
        self.thread = threading.Thread(
            target=self._run, args=(port, recipient, password, subjects, refresh), daemon=True
        )

    def _run(self, port, recipient, password, subjects, refresh):
        inbox = None
        stage = "connect"
        try:
            inbox = imaplib.IMAP4(_HOST, port, timeout=_IO_TIMEOUT)
            inbox.debug = 0
            stage = "login"
            inbox.login(recipient, password)
            stage = "select"
            if inbox.select("INBOX", readonly=True)[0] != "OK":
                raise imaplib.IMAP4.error("EXAMINE")
            stage = "initial_search"
            previous_search, uids = _search(inbox)
            if uids:
                self.error = "INBOX was not empty; no SMTP transactions were started"
                return
            self.empty = True
            self.ready.set()
            pending, checked = {}, set()
            while not self.stop.wait(_IMAP_POLL_INTERVAL):
                stage = "search"
                search_start, uids = _search(inbox, refresh)
                if len(uids) > len(subjects):
                    self.error = "more UIDs than probe messages in INBOX"
                    return
                for uid in uids - checked - pending.keys():
                    # The previous SEARCH could have sampled its result any time
                    # after its command began. Its reply time is not a lower bound.
                    pending[uid] = previous_search
                previous_search = search_start
                for uid in sorted(uids & pending.keys(), key=int):
                    if self.stop.is_set():
                        return
                    stage = "fetch"
                    fetched = _fetch(inbox, uid)
                    if fetched is None:
                        continue  # A UID alone is not proof of readable content.
                    finished, subject, body_matches = fetched
                    if not body_matches or subject not in subjects or subject in self.observed:
                        self.error = "unexpected, mismatched, or duplicate marker in INBOX"
                        return
                    with self.lock:
                        self.observed[subject] = (uid.decode("ascii"), pending.pop(uid), finished)
                    checked.add(uid)
                if len(self.observed) == len(subjects):
                    return
        except (imaplib.IMAP4.error, OSError, ValueError) as exc:
            # Never return server text from LOGIN or include credentials in diagnostics.
            self.error = f"{stage}: {type(exc).__name__}"
        finally:
            self.ready.set()
            if inbox is not None:
                try:
                    inbox.shutdown()
                except OSError:
                    pass

    def finish(self, deadline):
        self.thread.join(max(0.0, deadline - time.monotonic()))
        self.stop.set()
        with self.lock:
            observed = {subject: bounds for subject, bounds in self.observed.items()
                        if bounds[2] <= int(deadline * 1_000_000_000)}
            return observed, self.error


class _PostfixLog:
    def __init__(self, path):
        self.path = path
        self.identity = None
        self.offset = 0
        self.error = None
        if path is not None:
            try:
                info = self._stat()
                self.identity = (info.st_dev, info.st_ino)
                self.offset = info.st_size
            except FileNotFoundError:
                pass  # The fixture may create the log after probe startup.
            except OSError as exc:
                self.error = type(exc).__name__

    def _stat(self):
        info = self.path.stat()
        if not stat.S_ISREG(info.st_mode):
            raise OSError("Postfix log is not a regular file")
        return info

    def drain(self, ids, deadline):
        found = {qid: {} for qid in ids}
        if self.path is None:
            return found, "not_requested"
        if not ids:
            return found, "no_unambiguous_queue_ids"
        pending = b""
        total = 0
        while not self.error:
            try:
                info = self._stat()
                identity = (info.st_dev, info.st_ino)
                if self.identity is None:
                    self.identity = identity
                if self.identity != identity or info.st_size < self.offset:
                    self.error = "log replaced or truncated after baseline"
                    break
                read_size = min(info.st_size - self.offset, _LOG_LIMIT - total)
                if read_size:
                    with self.path.open("rb") as stream:
                        stream.seek(self.offset)
                        chunk = stream.read(read_size)
                    self.offset += len(chunk)
                    total += len(chunk)
                    *lines, pending = (pending + chunk).split(b"\n")
                    for line in lines:
                        self._record(found, line.rstrip(b"\r"))
                if all(len(marks) == len(_LOG_MARKS) for marks in found.values()):
                    repeated = any(None in marks.values() for marks in found.values())
                    return found, "ambiguous" if repeated else "drained"
                if total == _LOG_LIMIT:
                    self.error = "log byte limit reached"
                    break
            except FileNotFoundError:
                pass
            except OSError as exc:
                self.error = type(exc).__name__
                break
            left = deadline - time.monotonic()
            if left <= 0:
                return found, "deadline" if self.identity is not None else "not_found"
            time.sleep(min(_LOG_POLL_INTERVAL, left))
        return found, "unavailable"

    @staticmethod
    def _record(found, line):
        match = _LOG_LINE.search(line)
        if not match:
            return
        daemon, raw_qid, text = match.groups()
        marks = found.get(raw_qid.decode("ascii"))
        if marks is None:
            return
        delay = delays = None
        if daemon == b"smtpd" and text.startswith(b"client="):
            name = "smtpd"
        elif daemon == b"cleanup" and text.startswith(b"message-id="):
            name = "cleanup"
        elif daemon == b"qmgr" and text.endswith(b"(queue active)"):
            name = "qmgr_active"
        elif daemon == b"local" and re.search(rb"(?:^|, )status=sent(?: |$)", text):
            name = "local_sent"
            delay_match, delays_match = _DELAY.search(text), _DELAYS.search(text)
            if delay_match:
                delay = float(delay_match[1])
            if delays_match:
                delays = [float(value) for value in delays_match[1].split(b"/")]
        elif daemon == b"qmgr" and text == b"removed":
            name = "qmgr_removed"
        else:
            return
        # More than one occurrence is ambiguous, not an invitation to pair by time.
        marks[name] = (delay, delays) if name not in marks else None


def _send(port, recipient, sender, password, subjects):
    samples = []
    smtp = smtplib.SMTP(local_hostname="localhost", timeout=_IO_TIMEOUT)
    stage = "connect"
    try:
        code, _ = smtp.connect(_HOST, port)
        if code != 220:
            return samples, {"stage": stage, "code": code}
        stage = "greeting"
        smtp.ehlo_or_helo_if_needed()
        next_start = time.monotonic()
        for subject in subjects:
            time.sleep(max(0.0, next_start - time.monotonic()))
            next_start = time.monotonic() + _SEND_INTERVAL
            sample = dict(subject=subject, mail_ms=None, rcpt_ms=None, data_354_ms=None,
                          data_ack_ms=None, data_reply=None, queue_id=None)
            samples.append(sample)
            data = f"From: {sender}\r\nTo: {recipient}\r\nSubject: {subject}\r\n\r\n".encode("ascii")
            for stage, metric, call, expected in (
                ("mail", "mail_ms", lambda: smtp.mail(sender), 250),
                ("rcpt", "rcpt_ms", lambda: smtp.rcpt(recipient), 250),
                ("data", "data_354_ms", lambda: smtp.docmd("DATA"), 354),
            ):
                start = time.monotonic_ns()
                code, _ = call()
                end = time.monotonic_ns()
                if code != expected:
                    return samples, {"stage": stage, "code": code}
                sample[metric] = _ms(start, end)
            stage = "data_write"
            sample["_write_start"] = time.monotonic_ns()
            smtp.send(data + _BODY + b".\r\n")
            sample["_terminator"] = time.monotonic_ns()
            stage = "data_ack"
            code, response = smtp.getreply()
            end = time.monotonic_ns()
            if code != 250:
                return samples, {"stage": stage, "code": code}
            sample["_ack"] = end
            sample["data_ack_ms"] = _ms(sample["_terminator"], end)
            reply = f"250 {response.decode('ascii', errors='replace')}"
            sample["data_reply"] = reply.replace(password, "[redacted]") if password else reply
            match = _QUEUE_ID.search(response)
            if match:
                sample["queue_id"] = match[1].decode("ascii")
        try:
            smtp.quit()
        except OSError:
            pass  # Closing the session cannot undo a confirmed transaction.
        return samples, None
    except (smtplib.SMTPException, OSError) as exc:
        return samples, {"stage": stage, "error": type(exc).__name__,
                         "acceptance_unknown": stage in ("data_write", "data_ack")}
    finally:
        smtp.close()  # No reconnect or replay, even if acceptance was indeterminate.


def _visibility(sample, observed):
    # Times are signed. Sending and observing overlap: a message can be verified
    # before the SMTP client has read its 250 (or even before send() returns).
    write_start = sample.pop("_write_start", None)
    terminator = sample.pop("_terminator", None)
    ack = sample.pop("_ack", None)
    if observed is None or write_start is None:
        return None
    uid, last_negative, verified = observed
    lower = max(write_start, last_negative)
    return dict(
        uid=uid, width_ms=_ms(lower, verified),
        after_terminator_lower_ms=_ms(terminator, lower) if terminator is not None else None,
        after_terminator_upper_ms=_ms(terminator, verified) if terminator is not None else None,
        after_ack_lower_ms=_ms(ack, lower) if ack is not None else None,
        after_ack_upper_ms=_ms(ack, verified) if ack is not None else None,
        ack_order=(None if ack is None else "before_ack" if verified < ack else
                   "after_ack" if lower > ack else "overlaps_ack"),
    )


def _percentiles(values):
    ordered = sorted(value for value in values if value is not None)
    n = len(ordered)
    return dict(n=n, **{f"p{p}": ordered[math.ceil(n * p / 100) - 1] if n else None
                        for p in (50, 95, 99)})


def diagnose(smtp_port: int, imap_port: int, recipient: str, sender: str,
             password: str, count: int, postfix_log: pathlib.Path | None, *, refresh=False) -> dict:
    """Return JSON-ready samples and nearest-rank latency summaries (milliseconds).

    Use an isolated, empty INBOX with ``recipient`` as the IMAP login. Only
    loopback services are contacted. The optional normal Postfix text log must
    be appended during this call. Its queue-ID marks do not measure queue fsync.
    ``count`` is capped at 32; 16–32 samples are recommended for this diagnostic.
    """
    if not 1 <= count <= 32:
        raise ValueError("count must be between 1 and 32")
    if not all(1 <= port <= 65535 for port in (smtp_port, imap_port)):
        raise ValueError("invalid loopback port")
    if not all(re.fullmatch(r"[A-Za-z0-9_.+%-]+@[A-Za-z0-9.-]+", addr)
               for addr in (recipient, sender)):
        raise ValueError("sender and recipient must be plain ASCII fixture addresses")
    if any(char in password for char in "\r\n\0"):
        raise ValueError("invalid IMAP password characters")

    token = secrets.token_hex(8)
    subjects = [f"bench-{token}-{index:02d}" for index in range(count)]
    log = _PostfixLog(postfix_log)
    observer = _Observer(imap_port, recipient, password, set(subjects), refresh)
    observer.thread.start()
    ready = observer.ready.wait(_SETUP_TIMEOUT)
    samples, smtp_error = [], None
    try:
        if ready and observer.empty and not observer.error:
            samples, smtp_error = _send(smtp_port, recipient, sender, password, subjects)
        deadline = time.monotonic()
        if samples:
            if smtp_error is None:  # Do not count QUIT latency in the drain budget.
                deadline = samples[-1]["_ack"] / 1_000_000_000
            deadline += _DRAIN_TIMEOUT
        queue_counts = Counter(sample["queue_id"] for sample in samples if sample["queue_id"])
        found, log_status = log.drain({qid for qid, n in queue_counts.items() if n == 1}, deadline)
        observed, imap_error = observer.finish(deadline)
    finally:
        observer.stop.set()
    if not ready:
        imap_error = "IMAP setup deadline reached; no SMTP transactions were started"

    for sample in samples:
        sample["visibility"] = _visibility(sample, observed.get(sample["subject"]))
        qid = sample["queue_id"]
        marks = found.get(qid, {})
        repeated = [name for name, value in marks.items() if value is None]
        usable = {} if repeated else marks
        delay, delays = usable.get("local_sent", (None, None))
        missing = [name for name in _LOG_MARKS if name not in usable]
        sample["postfix"] = dict(
            status=("not_requested" if postfix_log is None else
                    "no_queue_id" if qid is None else
                    "ambiguous" if queue_counts[qid] > 1 or repeated else
                    "complete" if not missing else "partial" if usable else "missing"),
            marks={name: name in usable for name in _LOG_MARKS},
            missing_marks=missing, repeated_marks=repeated, delay_s=delay, delays_s=delays,
        )
    visible = [sample["visibility"] for sample in samples if sample["visibility"] is not None]
    accepted = [sample for sample in samples if sample["data_ack_ms"] is not None]
    percentiles = {key: _percentiles(sample[key] for sample in samples)
                   for key in ("mail_ms", "rcpt_ms", "data_354_ms", "data_ack_ms")}
    for key in ("width_ms", "after_terminator_lower_ms", "after_terminator_upper_ms",
                "after_ack_lower_ms", "after_ack_upper_ms"):
        percentiles[f"visibility_{key}"] = _percentiles(item[key] for item in visible)
    percentiles["postfix_delay_ms"] = _percentiles(
        delay * 1000 for sample in samples if (delay := sample["postfix"]["delay_s"]) is not None
    )
    for index, component in enumerate("abcd"):
        percentiles[f"postfix_delays_{component}_ms"] = _percentiles(
            delays[index] * 1000 for sample in samples
            if (delays := sample["postfix"]["delays_s"]) is not None
        )
    return dict(
        counts=dict(requested=count, attempted=len(samples), accepted=len(accepted), visible=len(visible),
                    accepted_not_visible=sum(sample["visibility"] is None for sample in accepted),
                    visibility_ack_order=dict(Counter(item["ack_order"] or "no_ack" for item in visible)),
                    postfix_queue_ids=sum(queue_counts.values()),
                    postfix_complete=sum(sample["postfix"]["status"] == "complete" for sample in samples),
                    postfix_marks={name: sum(s["postfix"]["marks"][name] for s in samples)
                                   for name in _LOG_MARKS}),
        percentiles=percentiles,
        resolution=dict(monotonic_clock_ms=1000 * time.get_clock_info("monotonic").resolution,
                        smtp_min_start_interval_ms=1000 * _SEND_INTERVAL,
                        imap_poll_interval_ms=1000 * _IMAP_POLL_INTERVAL,
                        imap_refresh="EXAMINE + UID SEARCH" if refresh else "UID SEARCH in selected mailbox",
                        postfix_log_poll_interval_ms=1000 * _LOG_POLL_INTERVAL,
                        post_send_drain_timeout_s=_DRAIN_TIMEOUT,
                        imap_bounds="last negative SEARCH start or DATA write start, to verified FETCH end"),
        samples=samples, smtp_error=smtp_error, imap_error=imap_error,
        postfix_log=dict(status=log_status, error=log.error),
    )
