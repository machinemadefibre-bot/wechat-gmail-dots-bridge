"""Run the bridge and reconcile deliveries across restarts."""

import json
import logging
import os
import signal
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager

from common import BridgeError, ServiceError, read_json, strings
from gmail import Gmail, gmail_headers, is_dot_reply
from media import download_file, prepare_file
from store import Store, digest
from wechat import REPLY_WINDOW, WeChat

LOG = logging.getLogger("wechat-dots-bridge")
MAIL_POLL_INTERVAL = 12
MAIL_SEARCH_OVERLAP = 3600


@contextmanager
def process_lock(path):
    with path.open("a+b") as lock:
        try:
            if os.name == "nt":
                import msvcrt

                lock.seek(0)
                msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl

                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            raise BridgeError("此数据目录已有一个转发进程在运行。") from None
        yield


def receive_wechat(store, wechat, stop, wake):
    with store.connect() as db:
        try:
            wechat.post("msg/notifystart", {}, timeout=10)
        except ServiceError as exc:
            LOG.warning("%s", exc)

        delay = 2
        while not stop.is_set():
            try:
                result = wechat.poll(store.get(db, "cursor") or "")
                if store.receive(db, result, wechat):
                    wake.set()
                delay = 2
            except ServiceError as exc:
                LOG.warning("%s", exc)
                stop.wait(3600 if exc.code == -14 else delay)
                delay = min(delay * 2, 120)


def retry_at(attempts):
    return time.time() + min(MAIL_POLL_INTERVAL * 2 ** min(attempts, 9), 3600)


def task_files(db, task_id):
    rows = db.execute("""
        SELECT descriptor FROM task_files WHERE task_id = ? ORDER BY position
    """, (task_id,)).fetchall()
    return [download_file(json.loads(row["descriptor"])) for row in rows]


def submit_tasks(store, db, gmail, stop):
    tasks = db.execute("""
        SELECT id, text, checks FROM tasks
        WHERE status = 'queued' AND recheck_at <= ? ORDER BY rowid
    """, (time.time(),)).fetchall()
    for task in tasks:
        if stop.is_set():
            return
        task_id = task["id"]
        try:
            files = task_files(db, task_id)
        except ServiceError as exc:
            LOG.warning("%s", exc)
            with db:
                db.execute("UPDATE tasks SET recheck_at = ?, checks = checks + 1 WHERE id = ?",
                           (retry_at(task["checks"]), task_id))
            continue
        access = gmail.token()
        # Persist the ambiguous state before making the external side effect.
        with db:
            db.execute(
                "UPDATE tasks SET status = 'unknown', recheck_at = ?, checks = 0 WHERE id = ?",
                (time.time() + MAIL_POLL_INTERVAL, task_id),
            )

        try:
            sent = gmail.send(task_id, task["text"], access, files)
        except ServiceError as exc:
            retry = exc.status in (401, 403, 429)
            with db:
                if retry:
                    db.execute("UPDATE tasks SET status = 'queued' WHERE id = ?", (task_id,))
                elif exc.status in (400, 404, 413, 422):
                    db.execute("UPDATE tasks SET status = 'failed' WHERE id = ?", (task_id,))
                    db.execute("DELETE FROM task_files WHERE task_id = ?", (task_id,))
            if retry:
                raise
            LOG.warning("%s", exc)
            continue

        if not sent.get("id"):
            LOG.warning("Gmail 发信未返回邮件标识。")
            continue
        store.submit(db, task_id, sent["id"])


def reconcile_tasks(store, db, gmail, stop):
    tasks = db.execute("""
        SELECT id, checks FROM tasks
        WHERE status = 'unknown' AND recheck_at <= ?
        ORDER BY recheck_at
    """, (time.time(),)).fetchall()
    for task in tasks:
        if stop.is_set():
            return
        task_id = task["id"]
        sent = gmail.recover_sent(task_id)
        if sent:
            gmail_id, = strings(sent, "id")
            store.submit(db, task_id, gmail_id)
        else:
            if task["checks"] == 0:
                LOG.warning("Gmail 尚未确认发信，会继续查发件箱。")
            with db:
                db.execute(
                    "UPDATE tasks SET recheck_at = ?, checks = checks + 1 WHERE id = ?",
                    (retry_at(task["checks"]), task_id),
                )


def collect_replies(store, db, gmail, stop):
    scan_start = time.time()
    begin_ms = int(store.get(db, "mail_start_ms"))
    since = float(store.get(db, "mail_since"))
    query = f"from:{gmail.dotmail} after:{int(since)}"
    matches = []
    for entry in gmail.list_messages(query):
        if stop.is_set():
            return
        msg_id = entry["id"]
        if db.execute("SELECT 1 FROM gmail_replies WHERE id = ?", (msg_id,)).fetchone():
            continue
        message = gmail.metadata(msg_id)
        if message is None or {"TRASH", "SPAM", "SENT"}.intersection(message.get("labelIds", ())):
            continue
        headers = gmail_headers(message)
        received = int(message.get("internalDate", 0))
        if received > begin_ms and is_dot_reply(headers, gmail.dotmail, gmail.account):
            matches.append((received, msg_id))

    for _, msg_id in sorted(matches):
        if stop.is_set():
            return
        reply = gmail.read_reply(msg_id)
        if reply is not None:
            text, files = reply
            store.reply(db, msg_id, text, [filename for filename, _ in files])

    with db:
        store.set(db, "mail_since", str(max(since, scan_start - MAIL_SEARCH_OVERLAP)))


def deliver(store, db, wechat, gmail, stop, blocked_source):
    source_mail = None
    source_files = ()
    while not stop.is_set():
        context = store.get(db, "context")
        if not context:
            return blocked_source
        context = json.loads(context)
        if blocked_source == context["source"] or time.time() - context["created"] >= REPLY_WINDOW:
            return blocked_source
        pending = db.execute("""
            SELECT * FROM outbox AS pending
            WHERE retry_at <= ?
            AND pending.rejected_context IS NOT ?
            AND NOT EXISTS (
                SELECT 1 FROM outbox AS earlier
                WHERE earlier.gmail_id = pending.gmail_id AND earlier.sequence < pending.sequence
            )
            ORDER BY sequence LIMIT 1
        """, (time.time(), context["source"])).fetchone()
        if pending is None:
            return blocked_source
        sending = False
        try:
            if pending["filename"] is None:
                sending = True
                wechat.send(context["token"], pending["client_id"], pending["text"])
            else:
                item = json.loads(pending["prepared"]) if pending["prepared"] else None
                if item is None:
                    if pending["gmail_id"] != source_mail:
                        original = gmail.read_reply(pending["gmail_id"])
                        source_mail = pending["gmail_id"]
                        source_files = original[1] if original is not None else ()
                    position = pending["file_position"]
                    if position >= len(source_files) or source_files[position][0] != pending["filename"]:
                        raise ServiceError("Gmail", detail="无法从原邮件读取待转发附件。")
                    filename, content = source_files[position]
                    item = prepare_file(wechat, filename, content)
                    with db:
                        db.execute("UPDATE outbox SET prepared = ? WHERE sequence = ?",
                                   (json.dumps(item), pending["sequence"]))
                sending = True
                wechat.send_item(context["token"], pending["client_id"], item)
        except ServiceError as exc:
            if exc.code == -3 and sending:
                LOG.warning("微信拒绝当前会话的回复，等待下一条微信消息。")
                if pending["filename"] is None:
                    return context["source"]
                with db:
                    db.execute("UPDATE outbox SET rejected_context = ? WHERE sequence = ?",
                               (context["source"], pending["sequence"]))
                continue
            if pending["filename"] is not None and exc.code != -14:
                LOG.warning("%s", exc)
                with db:
                    db.execute("UPDATE outbox SET retry_at = ?, attempts = attempts + 1 WHERE sequence = ?",
                               (retry_at(pending["attempts"]), pending["sequence"]))
                continue
            raise
        with db:
            db.execute("DELETE FROM outbox WHERE sequence = ?", (pending["sequence"],))
        stop.wait(0.3)
    return blocked_source


def run(data):
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    gmail = Gmail(read_json(data / "gmail.json"))
    wechat = WeChat(data / "wechat.json")
    binding = digest(gmail.account.casefold(), gmail.dotmail.casefold(), wechat.owner)[:24]
    store = Store(data / f"bridge-{binding}.sqlite3")
    stop = threading.Event()
    wake = threading.Event()

    def stop_service(*_):
        stop.set()
        wake.set()

    signal.signal(signal.SIGTERM, stop_service)
    signal.signal(signal.SIGINT, stop_service)
    with process_lock(data / "bridge.lock"), store.connect() as db, ThreadPoolExecutor(1) as threads:
        store.initialize(digest(wechat.bot_id, wechat.token))
        receiver = threads.submit(receive_wechat, store, wechat, stop, wake)
        LOG.info("转发服务已启动。")
        checked = False
        mail_jobs = {
            collect_replies: (0, 2),
            submit_tasks: (0, 2),
            reconcile_tasks: (0, 2),
        }
        delivery_due = 0
        delivery_delay = 2
        blocked_source = None
        try:
            while not stop.is_set():
                wake.clear()
                if receiver.done():
                    receiver.result()
                    raise BridgeError("微信轮询意外停止。")

                if time.monotonic() >= delivery_due:
                    try:
                        blocked_source = deliver(store, db, wechat, gmail, stop, blocked_source)
                        delivery_delay = 2
                    except ServiceError as exc:
                        LOG.warning("%s", exc)
                        delivery_due = time.monotonic() + (3600 if exc.code == -14 else delivery_delay)
                        delivery_delay = min(delivery_delay * 2, 120)

                for operation, (due, delay) in mail_jobs.items():
                    if stop.is_set() or time.monotonic() < due:
                        continue
                    try:
                        if not checked:
                            gmail.check_account()
                            checked = True
                        operation(store, db, gmail, stop)
                        mail_jobs[operation] = (time.monotonic() + MAIL_POLL_INTERVAL, 2)
                    except ServiceError as exc:
                        LOG.warning("%s", exc)
                        retry = (time.monotonic() + delay, min(delay * 2, 120))
                        mail_jobs[operation] = retry
                        if not checked:
                            mail_jobs = dict.fromkeys(mail_jobs, retry)
                    break
                wake.wait(1)
        finally:
            stop.set()
