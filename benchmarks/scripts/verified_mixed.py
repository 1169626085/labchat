#!/usr/bin/env python3
"""Verified mixed LabChat workload against the framed TCP server."""

import argparse
import json
import random
import re
import select
import socket
import struct
import threading
import time
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


HEADER = struct.Struct(">IBBHIQ")
MAGIC = 0x4C434854
REGISTER, LOGIN, CHAT, HEARTBEAT = 9, 1, 3, 5
SEARCH, FRIEND_REQUEST, FRIEND_REQUESTS, FRIEND_RESPOND = 11, 13, 15, 16
ROOM_CREATE, ROOM_INVITE, ROOM_LIST, ROOM_JOIN = 17, 19, 21, 22
ROOM_INVITES, ROOM_INVITE_RESPOND, HISTORY, FRIEND_LIST = 24, 25, 26, 27
CHAT_MESSAGE, HEARTBEAT_ACK, ERROR, SYSTEM = 4, 6, 7, 8
REGISTER_RESULT, LOGIN_RESULT, FRIEND_REQUEST_RESULT, ROOM_CREATE_RESULT = 10, 2, 14, 18


def frame(message_type, request_id, body):
    encoded = json.dumps(body, separators=(",", ":"), ensure_ascii=False).encode()
    return HEADER.pack(MAGIC, 1, message_type, 0, len(encoded), request_id) + encoded


def percentile(values, fraction):
    if not values:
        return 0.0
    ordered = sorted(values)
    return round(ordered[min(len(ordered) - 1, int((len(ordered) - 1) * fraction))], 2)


class Stats:
    def __init__(self):
        self.lock = threading.Lock()
        self.counts = Counter()
        self.errors = Counter()
        self.latencies = defaultdict(list)
        self.pending_chat = {}
        self.pending_by_sender = Counter()
        self.sent_chat = Counter()
        self.received_frames = 0

    def record(self, operation, elapsed, error=None):
        with self.lock:
            if error:
                self.errors[operation] += 1
                self.errors[operation + ":" + error] += 1
            else:
                self.counts[operation] += 1
                self.latencies[operation].append(elapsed * 1000)

    def chat_sent(self, operation, text, sender):
        with self.lock:
            self.sent_chat[operation] += 1
            self.pending_chat[text] = (operation, time.monotonic(), sender)
            self.pending_by_sender[sender] += 1

    def pending_for(self, sender):
        with self.lock:
            return self.pending_by_sender[sender]

    def chat_received(self, text):
        with self.lock:
            pending = self.pending_chat.pop(text, None)
            if pending:
                operation, sent_at, sender = pending
                self.pending_by_sender[sender] -= 1
                self.counts[operation] += 1
                self.latencies[operation].append((time.monotonic() - sent_at) * 1000)

    def chat_failed(self, text, reason):
        with self.lock:
            pending = self.pending_chat.pop(text, None)
            if pending:
                self.pending_by_sender[pending[2]] -= 1
                self.errors[pending[0]] += 1
                self.errors[pending[0] + ":" + reason] += 1

    def frame_received(self):
        with self.lock:
            self.received_frames += 1

    def report(self, duration):
        with self.lock:
            operations = {}
            for name in sorted(set(self.counts) | set(self.sent_chat) |
                               {key for key in self.errors if ":" not in key}):
                latency = self.latencies[name]
                operations[name] = {
                    "completed": self.counts[name],
                    "errors": self.errors[name],
                    "qps": round(self.counts[name] / duration, 2),
                    "p50_ms": percentile(latency, 0.50),
                    "p95_ms": percentile(latency, 0.95),
                    "p99_ms": percentile(latency, 0.99),
                }
            return {
                "completed": sum(self.counts.values()),
                "qps": round(sum(self.counts.values()) / duration, 2),
                "sent_chat": dict(self.sent_chat),
                "unconfirmed_chat": len(self.pending_chat),
                "received_frames": self.received_frames,
                "errors": dict(self.errors),
                "operations": operations,
            }


class Client:
    def __init__(self, index, args, stats):
        self.index = index
        self.args = args
        self.stats = stats
        self.username = f"{args.prefix}{index:03d}"
        self.partner = ""
        self.room_id = 0
        self.socket = None
        self.buffer = bytearray()
        self.next_request_id = 100
        self.chat_requests = {}
        self.random = random.Random(args.seed + index)
        self.dead = False

    def connect(self):
        self.socket = socket.create_connection((self.args.host, self.args.port), 5)
        self.socket.settimeout(5)
        credentials = {"username": self.username, "password": "bench-password"}
        self.request("register", REGISTER, credentials, REGISTER_RESULT, setup=True)
        self.request("login", LOGIN, credentials, LOGIN_RESULT, setup=True)

    def close(self):
        if self.socket:
            self.socket.close()
            self.socket = None

    def send(self, message_type, body):
        self.next_request_id += 1
        request_id = self.next_request_id
        self.socket.sendall(frame(message_type, request_id, body))
        return request_id

    def read_frames(self, timeout):
        result = []
        deadline = time.monotonic() + timeout
        while True:
            while len(self.buffer) >= HEADER.size:
                magic, version, kind, flags, size, request_id = HEADER.unpack_from(self.buffer)
                if (magic, version, flags) != (MAGIC, 1, 0) or size > 65536:
                    raise RuntimeError("invalid response frame")
                if len(self.buffer) < HEADER.size + size:
                    break
                body = bytes(self.buffer[HEADER.size:HEADER.size + size])
                del self.buffer[:HEADER.size + size]
                self.stats.frame_received()
                try:
                    decoded = json.loads(body)
                except (ValueError, UnicodeDecodeError):
                    decoded = {}
                if kind == CHAT_MESSAGE and isinstance(decoded, dict):
                    self.stats.chat_received(decoded.get("text", ""))
                if kind == ERROR and request_id in self.chat_requests:
                    self.stats.chat_failed(self.chat_requests.pop(request_id),
                                           str(decoded.get("code", "server_error")))
                result.append((kind, request_id, decoded))
            if result or time.monotonic() >= deadline:
                return result
            readable, _, _ = select.select([self.socket], [], [],
                                           min(0.02, max(0, deadline - time.monotonic())))
            if readable:
                data = self.socket.recv(65536)
                if not data:
                    raise ConnectionError("server closed connection")
                self.buffer.extend(data)

    def request(self, operation, message_type, body, expected, setup=False):
        started = time.monotonic()
        try:
            request_id = self.send(message_type, body)
            deadline = started + self.args.response_timeout
            while time.monotonic() < deadline:
                for kind, response_id, decoded in self.read_frames(
                        max(0.001, deadline - time.monotonic())):
                    if response_id != request_id:
                        continue
                    if kind == ERROR:
                        raise RuntimeError(str(decoded.get("code", "server_error")))
                    if kind == expected:
                        if not setup:
                            self.stats.record(operation, time.monotonic() - started)
                        return decoded
            raise TimeoutError("response timeout")
        except Exception as error:
            if not setup:
                self.stats.record(operation, 0, type(error).__name__)
            self.dead = True
            raise

    def chat(self, direct):
        wait_until = time.monotonic() + self.args.response_timeout
        while self.stats.pending_for(self.index) >= self.args.max_pending_chat:
            if time.monotonic() >= wait_until:
                self.stats.record("chat_backlog", 0, "TimeoutError")
                self.dead = True
                raise TimeoutError("chat delivery backlog")
            self.read_frames(0.01)
        operation = "chat_direct" if direct else "chat_room"
        text = f"{self.args.prefix}:{self.index}:{self.next_request_id + 1}"
        body = {"to_username": self.partner, "text": text} if direct else {
            "room_id": self.room_id, "text": text}
        self.stats.chat_sent(operation, text, self.index)
        try:
            request_id = self.send(CHAT, body)
            self.chat_requests[request_id] = text
        except Exception as error:
            self.stats.chat_failed(text, type(error).__name__)
            self.dead = True
            raise

    def step(self):
        choice = self.random.random()
        if self.args.profile == "chat":
            if choice < 0.40:
                self.chat(True)
            elif choice < 0.80:
                self.chat(False)
            elif choice < 0.90:
                self.request("history_room", HISTORY, {"room_id": self.room_id}, SYSTEM)
            else:
                self.request("heartbeat", HEARTBEAT, {}, HEARTBEAT_ACK)
            return
        if choice < 0.25:
            self.chat(True)
        elif choice < 0.50:
            self.chat(False)
        elif choice < 0.60:
            self.request("user_search", SEARCH, {"query": self.args.prefix}, SYSTEM)
        elif choice < 0.69:
            self.request("friend_list", FRIEND_LIST, {}, SYSTEM)
        elif choice < 0.77:
            self.request("room_list", ROOM_LIST, {}, SYSTEM)
        elif choice < 0.83:
            self.request("friend_requests", FRIEND_REQUESTS, {}, SYSTEM)
        elif choice < 0.88:
            self.request("room_invites", ROOM_INVITES, {}, SYSTEM)
        elif choice < 0.93:
            self.request("history_direct", HISTORY,
                         {"to_username": self.partner}, SYSTEM)
        elif choice < 0.98:
            self.request("history_room", HISTORY, {"room_id": self.room_id}, SYSTEM)
        else:
            self.request("heartbeat", HEARTBEAT, {}, HEARTBEAT_ACK)

    def run(self, barrier, deadline):
        try:
            barrier.wait()
            while time.monotonic() < deadline and not self.dead:
                self.step()
                self.read_frames(0.001)
            grace = time.monotonic() + 2
            while time.monotonic() < grace and not self.dead:
                self.read_frames(0.01)
        except Exception:
            self.dead = True
        finally:
            self.close()


def setup(clients):
    with ThreadPoolExecutor(max_workers=min(8, len(clients))) as executor:
        list(executor.map(lambda client: client.connect(), clients))
    for left in range(0, len(clients), 2):
        first, second = clients[left:left + 2]
        first.partner = second.username
        second.partner = first.username
        result = first.request("friend_request", FRIEND_REQUEST,
                               {"username": second.username},
                               FRIEND_REQUEST_RESULT, setup=True)
        second.request("friend_respond", FRIEND_RESPOND,
                       {"request_id": result["request_id"], "accept": True},
                       SYSTEM, setup=True)
    result = clients[0].request("room_create", ROOM_CREATE,
                                {"name": "bench-" + clients[0].args.prefix},
                                ROOM_CREATE_RESULT, setup=True)
    room_id = result["room_id"]
    for client in clients[1:]:
        if client.index == 2:
            clients[0].request("room_invite", ROOM_INVITE,
                               {"room_id": room_id, "username": client.username},
                               SYSTEM, setup=True)
            invites = client.request("room_invites", ROOM_INVITES, {}, SYSTEM,
                                     setup=True)
            match = re.search(r"#(\d+)", invites.get("message", ""))
            if not match:
                raise RuntimeError("room invitation missing")
            client.request("room_invite_respond", ROOM_INVITE_RESPOND,
                           {"invite_id": int(match.group(1)), "accept": True},
                           SYSTEM, setup=True)
        else:
            client.request("room_join", ROOM_JOIN, {"room_id": room_id},
                           SYSTEM, setup=True)
    for client in clients:
        client.room_id = room_id


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=19999)
    parser.add_argument("--clients", type=int, default=32)
    parser.add_argument("--duration", type=float, default=40)
    parser.add_argument("--response-timeout", type=float, default=10)
    parser.add_argument("--max-pending-chat", type=int, default=2)
    parser.add_argument("--profile", choices=["mixed", "chat"], default="mixed")
    parser.add_argument("--prefix", required=True)
    parser.add_argument("--seed", type=int, default=20261029)
    parser.add_argument("--output", required=True)
    args = parser.parse_args()
    if args.clients < 4 or args.clients % 2 or not re.fullmatch(r"[a-z0-9_]{1,25}", args.prefix):
        parser.error("clients must be even and >= 4; prefix must be <=25 lowercase ASCII chars")
    stats = Stats()
    clients = [Client(index, args, stats) for index in range(args.clients)]
    try:
        setup(clients)
        time.sleep(0.3)
        barrier = threading.Barrier(len(clients) + 1)
        deadline = time.monotonic() + args.duration
        workers = [threading.Thread(target=client.run, args=(barrier, deadline))
                   for client in clients]
        for worker in workers:
            worker.start()
        barrier.wait()
        for worker in workers:
            worker.join()
        result = stats.report(args.duration)
        result.update({"clients": args.clients, "duration": args.duration,
                       "profile": args.profile, "prefix": args.prefix,
                       "dead_clients": sum(client.dead for client in clients)})
        Path(args.output).write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps({key: result[key] for key in
                          ("profile", "clients", "qps", "completed", "sent_chat",
                           "unconfirmed_chat", "dead_clients", "errors")}))
    finally:
        for client in clients:
            client.close()


if __name__ == "__main__":
    main()
