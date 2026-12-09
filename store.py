"""Durable cursors, task submissions, and pending WeChat deliveries."""

import hashlib
import json
import sqlite3
import time
import uuid
from contextlib import closing, contextmanager

from media import is_file
from wechat import chunks

LEGACY_NOTICES = (
    "已发给 Dots。",
    "Gmail 尚未确认发信，会继续查发件箱。",
    "暂时没有新的 Dots 回复。",
    "暂时没有新的 Dots 回复。仍有任务待 Gmail 确认。",
    "Dots 发来了邮件，请到 Gmail 查看正文或附件。",
    *(f"Gmail 拒绝发送这条消息（HTTP {code}）。" for code in (400, 404, 413, 422)),
)


def digest(*values):
    return hashlib.sha256(json.dumps(values, sort_keys=True).encode("utf-8")).hexdigest()


class Store:
    def __init__(self, path):
        self.path = path

    @contextmanager
    def connect(self):
        with closing(sqlite3.connect(self.path, timeout=15)) as db:
            db.row_factory = sqlite3.Row
            yield db

    def initialize(self, transport):
        with self.connect() as db:
            db.execute("PRAGMA journal_mode=WAL")
            db.executescript("""
                CREATE TABLE IF NOT EXISTS state (
                    key TEXT PRIMARY KEY,
                    value TEXT NOT NULL
                );
                CREATE TABLE IF NOT EXISTS wx_inbound (
                    source TEXT PRIMARY KEY
                );
                CREATE TABLE IF NOT EXISTS tasks (
                    id TEXT PRIMARY KEY,
                    text TEXT,
                    status TEXT NOT NULL,
                    gmail_id TEXT UNIQUE,
                    recheck_at REAL NOT NULL DEFAULT 0,
                    checks INTEGER NOT NULL DEFAULT 0
                );
                CREATE TABLE IF NOT EXISTS gmail_replies (
                    id TEXT PRIMARY KEY
                );
                CREATE TABLE IF NOT EXISTS task_files (
                    task_id TEXT NOT NULL,
                    position INTEGER NOT NULL,
                    descriptor TEXT NOT NULL,
                    PRIMARY KEY(task_id, position)
                );
                CREATE TABLE IF NOT EXISTS outbox (
                    sequence INTEGER PRIMARY KEY,
                    client_id TEXT NOT NULL UNIQUE,
                    text TEXT NOT NULL
                );
            """)
            with db:
                db.execute("BEGIN IMMEDIATE")
                version = db.execute("PRAGMA user_version").fetchone()[0]
                if version == 0:
                    # Earlier versions kept notices and Dotmail text in the same queue.
                    db.executemany("DELETE FROM outbox WHERE text = ?", ((text,) for text in LEGACY_NOTICES))
                if version < 2:
                    db.execute("ALTER TABLE outbox ADD COLUMN gmail_id TEXT")
                    db.execute("ALTER TABLE outbox ADD COLUMN filename TEXT")
                    db.execute("ALTER TABLE outbox ADD COLUMN file_position INTEGER")
                    db.execute("ALTER TABLE outbox ADD COLUMN prepared TEXT")
                    db.execute("ALTER TABLE outbox ADD COLUMN retry_at REAL NOT NULL DEFAULT 0")
                    db.execute("ALTER TABLE outbox ADD COLUMN attempts INTEGER NOT NULL DEFAULT 0")
                    db.execute("ALTER TABLE outbox ADD COLUMN rejected_context TEXT")
                    db.execute("CREATE INDEX IF NOT EXISTS outbox_mail_sequence ON outbox(gmail_id, sequence)")
                    db.execute("PRAGMA user_version = 2")
                if self.get(db, "transport") != transport:
                    db.execute("DELETE FROM state WHERE key IN ('cursor', 'context')")
                    self.set(db, "transport", transport)
                if self.get(db, "mail_start_ms") is None:
                    existing = self.get(db, "mail_since")
                    start_ms = int(float(existing) * 1000) if existing else time.time_ns() // 1_000_000
                    self.set(db, "mail_start_ms", str(start_ms))
                    self.set(db, "mail_since", str(start_ms / 1000))

    @staticmethod
    def get(db, key):
        row = db.execute("SELECT value FROM state WHERE key = ?", (key,)).fetchone()
        return row[0] if row else None

    @staticmethod
    def set(db, key, value):
        db.execute(
            "INSERT INTO state VALUES (?, ?) ON CONFLICT (key) DO UPDATE SET value = excluded.value",
            (key, value),
        )

    @staticmethod
    def enqueue(db, gmail_id, text, filenames):
        parts = ((part, None, None) for part in chunks(text))
        attachments = (("", filename, position) for position, filename in enumerate(filenames))
        db.executemany(
            "INSERT INTO outbox(client_id, gmail_id, text, filename, file_position) VALUES (?, ?, ?, ?, ?)",
            ((f"wechat-dots-{uuid.uuid4().hex}", gmail_id, *part)
             for group in (parts, attachments) for part in group),
        )

    def receive(self, db, result, wechat):
        accepted = False
        with db:
            for message in result.get("msgs") or []:
                if (
                    message.get("from_user_id") != wechat.owner
                    or message.get("group_id")
                    or message.get("message_type", 1) != 1
                    or message.get("message_state") == 1
                    or message.get("delete_time_ms")
                ):
                    continue
                items = message.get("item_list") or []
                source_id = next(
                    ((name, str(message[name])) for name in ("message_id", "seq", "client_id")
                     if message.get(name)),
                    message,
                )
                source = digest(wechat.bot_id, source_id)
                if not db.execute("INSERT OR IGNORE INTO wx_inbound VALUES (?)", (source,)).rowcount:
                    continue

                accepted = True
                token = message.get("context_token")
                if token:
                    now = time.time()
                    created = message.get("create_time_ms")
                    created = min(now, created / 1000) if isinstance(created, (float, int)) and created > 0 else now
                    context = self.get(db, "context")
                    if context is None or created >= json.loads(context)["created"]:
                        self.set(db, "context", json.dumps({
                            "token": token, "created": created, "source": source,
                        }))

                text_items = [
                    (item.get("text_item") or {}).get("text")
                    for item in items if item.get("type") == 1
                ]
                text = "\n".join(item for item in text_items if isinstance(item, str))
                files = [item for item in items if is_file(item)]
                if files or text.strip() not in ("", "查结果"):
                    task = f"wx-{uuid.uuid4().hex}"
                    db.execute("INSERT INTO tasks(id, text, status) VALUES (?, ?, 'queued')", (task, text))
                    db.executemany(
                        "INSERT INTO task_files(task_id, position, descriptor) VALUES (?, ?, ?)",
                        ((task, position, json.dumps({"type": item["type"], "file_item": item.get("file_item")}))
                         for position, item in enumerate(files)),
                    )

            if result.get("get_updates_buf"):
                self.set(db, "cursor", result["get_updates_buf"])
        return accepted

    def submit(self, db, task_id, gmail_id):
        with db:
            db.execute(
                "UPDATE tasks SET status = 'sent', gmail_id = ?, text = NULL WHERE id = ?",
                (gmail_id, task_id),
            )
            db.execute("DELETE FROM task_files WHERE task_id = ?", (task_id,))

    def reply(self, db, gmail_id, text, filenames):
        with db:
            if db.execute("INSERT OR IGNORE INTO gmail_replies VALUES (?)", (gmail_id,)).rowcount:
                self.enqueue(db, gmail_id, text, filenames)
