#!/usr/bin/env python3
"""Real MySQL test. Requires an explicitly configured, EMPTY *_test database."""
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import time

ROOT = Path(__file__).resolve().parents[2]
DATABASE = os.environ["LABCHAT_MIGRATION_TEST_DATABASE"]
assert os.environ.get("LABCHAT_ENV") == "test" and DATABASE.endswith("_test")
PORT = int(os.environ.get("LABCHAT_MIGRATION_TEST_PORT", "19998"))
MYSQL = os.environ.get("LABCHAT_MYSQL_CLI", "mysql")
env = os.environ.copy()
env["MYSQL_PWD"] = env.get("LABCHAT_MYSQL_PASSWORD", "")


def sql(statement):
    return subprocess.check_output([MYSQL, "-h", env.get("LABCHAT_MYSQL_HOST", "127.0.0.1"), "-P", env.get("LABCHAT_MYSQL_PORT", "3306"), "-u", env.get("LABCHAT_MYSQL_USER", "root"), "-D", DATABASE, "-N", "-B"], input=statement.encode(), env=env).decode().strip()


def legacy_hash(password):
    first, second, mask = 1469598103934665603, 1099511628211, (1 << 64)-1
    for character in password.encode():
        first = ((first ^ character) * 1099511628211) & mask
        second = ((second ^ ((character + first) & mask)) * 1469598103934665603) & mask
    return f"{first:016x}{second:016x}"


def request(op, params=None, token=""):
    body = json.dumps({"op": op, "params": params or {}, "token": token}).encode()
    def exact(connection, size):
        result = b""
        while len(result) < size:
            data = connection.recv(size-len(result))
            assert data, "Unexpected disconnect"
            result += data
        return result
    with socket.create_connection(("127.0.0.1", PORT), timeout=10) as connection:
        connection.sendall(struct.pack("!IBBHIQ", 0x4c434854, 1, 40, 0, len(body), 1) + body)
        while True:
            header = exact(connection, 20)
            value = json.loads(exact(connection, struct.unpack("!I", header[8:12])[0]))
            if struct.unpack("!Q", header[12:20])[0] == 1: break
        assert value.get("ok"), value
        return value["data"]


def start():
    service_env = os.environ.copy(); service_env["LABCHAT_MYSQL_DATABASE"] = DATABASE
    service_env["LABCHAT_SERVER_HOST"] = "127.0.0.1"
    log = open(ROOT / "build/migration-test.log", "ab")
    process = subprocess.Popen([str(ROOT / "build/server/labchat"), str(PORT)], env=service_env, stdout=log, stderr=log)
    try:
        for _ in range(100):
            if process.poll() is not None: raise RuntimeError("Migration server failed; inspect build/migration-test.log")
            try:
                with socket.create_connection(("127.0.0.1", PORT), timeout=.1): return process
            except OSError: time.sleep(.05)
        raise RuntimeError("Startup timeout")
    except BaseException:
        process.terminate(); process.wait(timeout=10); raise


def main():
    assert not sql("SHOW TABLES"), "Use an empty, disposable test database"
    old_source = (ROOT / "server/storage/storage.cpp").read_text()
    statements = re.findall(r'"(CREATE TABLE IF NOT EXISTS [^"\n]+)"', old_source)
    assert len(statements) == 7
    for statement in statements: sql(statement)
    password = "old123"  # Legacy accounts may have passwords shorter than the new signup policy.
    sql(f"INSERT INTO users(id,username,password_hash) VALUES(1,'legacy_alice','{legacy_hash(password)}'),(2,'legacy_bob','{legacy_hash(password)}');"
        "INSERT INTO friend_requests(from_user_id,to_user_id,status) VALUES(1,2,'accepted');"
        "INSERT INTO rooms(id,name,owner_id) VALUES(1,'legacy group',1);"
        "INSERT INTO room_members(room_id,user_id,joined_at) VALUES(1,1,'2026-01-01'),(1,2,'2026-01-02');"
        "INSERT INTO messages(id,room_id,sender_id,recipient_id,body,created_at) VALUES(300,1,1,NULL,'before Bob joined','2026-01-01 12:00:00'),(301,NULL,1,2,'legacy private','2026-01-03'),(302,1,1,NULL,'after Bob joined','2026-01-03'),(303,NULL,1,NULL,'old lobby','2026-01-03');"
        "INSERT INTO offline_messages(user_id,message_id) VALUES(2,301),(2,302)")
    process = start()
    try:
        alice = request("auth.login", {"login": "legacy_alice", "password": password})
        bob = request("auth.login", {"login": "legacy_bob", "password": password})
        assert alice["user"]["id"] == 1
        assert request("friend.list", token=alice["token"])["items"][0]["id"] == 2
        group = request("message.history", {"conversation": "g:1"}, bob["token"])
        assert [message["id"] for message in group["items"]] == [302]
        assert sql("SELECT COUNT(*) FROM users") == "2"
        assert sql("SELECT COUNT(*) FROM lc_messages") == "3", "Lobby messages must not become private messages"
        assert sql("SELECT password_hash LIKE 'pbkdf2-sha256$%' FROM lc_accounts WHERE id=1") == "1"
        sent = request("message.send", {"conversation": "d:1:2", "client_id": "restart-test", "content": {"text": "must survive process restart"}}, alice["token"])
        # Reproduce the previous schemas before restarting, to exercise migrations 4 and 5.
        sql("ALTER TABLE lc_accounts DROP INDEX email, ADD UNIQUE INDEX email(email), DROP INDEX avatar, DROP COLUMN avatar_id; ALTER TABLE lc_attachments DROP COLUMN purpose; DELETE FROM lc_migrations WHERE version IN (4,5)")
        process.terminate(); process.wait(timeout=10)
        process = start()
        bob = request("auth.login", {"login": "legacy_bob", "password": password})
        inbox = request("message.inbox", token=bob["token"])
        assert sent["id"] in [m["id"] for m in inbox["items"]]
        assert sql("SELECT COUNT(*) FROM lc_accounts") == "2", "Migration rerun must be idempotent"
        assert sql("SELECT COUNT(*) FROM users") == "2", "Original data must remain intact"
        assert sql("SELECT NON_UNIQUE FROM information_schema.STATISTICS WHERE TABLE_SCHEMA=DATABASE() AND TABLE_NAME='lc_accounts' AND INDEX_NAME='email' LIMIT 1") == "1"
        assert sql("SELECT COUNT(*) FROM lc_migrations WHERE version=4") == "1"
        assert sql("SELECT COUNT(*) FROM lc_migrations WHERE version=5") == "1"
        assert request("account.me", token=bob["token"])["avatar_id"] == ""
        assert sql("SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE() AND TABLE_NAME='lc_attachments' AND COLUMN_NAME='purpose'") == "1"
        print(json.dumps({"migration": "passed", "legacy_password_upgrade": "passed", "group_boundary": "passed", "restart_inbox": "passed", "shared_email_migration": "passed", "avatar_migration": "passed", "original_tables_preserved": True}))
    finally:
        if process.poll() is None: process.terminate(); process.wait(timeout=10)


if __name__ == "__main__": main()
