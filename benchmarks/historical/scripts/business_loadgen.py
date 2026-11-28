#!/usr/bin/env python3
"""Business workload generator for the LabChat framed TCP protocol.

The workload deliberately uses the real registration, login, friend, room,
message and history paths. It keeps one connection per worker and records
request latency for operations that have a request-correlated response.
"""

import argparse
import json
import os
import random
import re
import select
import socket
import statistics
import struct
import threading
import time
from collections import Counter, defaultdict


MAGIC = 0x4C434854
VERSION = 1
HEADER = struct.Struct(">IBBHIQ")
MAX_BODY = 64 * 1024

LOGIN = 1
CHAT_SEND = 3
HEARTBEAT = 5
REGISTER = 9
USER_SEARCH = 11
FRIEND_REQUEST = 13
FRIEND_REQUESTS = 15
FRIEND_RESPOND = 16
ROOM_CREATE = 17
ROOM_INVITE = 19
ROOM_LIST = 21
ROOM_JOIN = 22
ROOM_INVITES = 24
ROOM_INVITE_RESPOND = 25
CHAT_HISTORY = 26
FRIEND_LIST = 27

SYSTEM = 8
REGISTER_RESULT = 10
FRIEND_REQUEST_RESULT = 14
ROOM_CREATE_RESULT = 18
LOGIN_RESULT = 2


def make_frame(message_type, request_id, body):
    return HEADER.pack(MAGIC, VERSION, message_type, 0, len(body), request_id) + body


def decode_frames(buffer):
    frames = []
    while len(buffer) >= HEADER.size:
        magic, version, message_type, flags, size, request_id = HEADER.unpack_from(buffer)
        if magic != MAGIC or version != VERSION or flags != 0 or size > MAX_BODY:
            raise RuntimeError("invalid protocol frame")
        total = HEADER.size + size
        if len(buffer) < total:
            break
        body = bytes(buffer[HEADER.size:total])
        del buffer[:total]
        frames.append((message_type, request_id, body))
    return frames


class Stats:
    def __init__(self):
        self.lock = threading.Lock()
        self.counts = Counter()
        self.errors = Counter()
        self.latencies = defaultdict(list)
        self.sent_frames = 0
        self.received_frames = 0

    def record(self, operation, elapsed, ok=True, error=""):
        with self.lock:
            self.counts[operation] += 1
            if not ok:
                self.errors[operation] += 1
            self.latencies[operation].append(elapsed * 1000.0)
            if error:
                self.errors[operation + ":" + error] += 1

    def sent(self):
        with self.lock:
            self.sent_frames += 1

    def received(self, count):
        with self.lock:
            self.received_frames += count


class Client:
    def __init__(self, args, index, username, password, stats):
        self.args = args
        self.index = index
        self.username = username
        self.password = password
        self.stats = stats
        self.sock = None
        self.rx = bytearray()
        self.request_id = 100
        self.room_id = 0
        self.peer_username = ""
        self.dead = False
        self.random = random.Random(args.seed + index)

    def next_id(self):
        self.request_id += 1
        return self.request_id

    def send(self, message_type, body, request_id=None):
        if request_id is None:
            request_id = self.next_id()
        payload = body if isinstance(body, bytes) else body.encode()
        self.sock.sendall(make_frame(message_type, request_id, payload))
        self.stats.sent()
        return request_id

    def poll_frames(self, timeout):
        deadline = time.monotonic() + timeout
        frames = []
        while True:
            frames.extend(decode_frames(self.rx))
            if frames:
                self.stats.received(len(frames))
                return frames
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return []
            readable, _, _ = select.select([self.sock], [], [], min(remaining, 0.05))
            if not readable:
                continue
            chunk = self.sock.recv(65536)
            if not chunk:
                self.dead = True
                return []
            self.rx.extend(chunk)

    def wait_for(self, request_id, accepted_types, timeout=None):
        timeout = self.args.response_timeout if timeout is None else timeout
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            frames = self.poll_frames(max(0.001, deadline - time.monotonic()))
            if not frames:
                continue
            for message_type, frame_request_id, body in frames:
                if frame_request_id == request_id and message_type in accepted_types:
                    return message_type, body
        raise TimeoutError("response timeout")

    def request(self, operation, message_type, body, accepted_types):
        started = time.monotonic()
        try:
            request_id = self.send(message_type, body)
            response_type, response_body = self.wait_for(request_id, accepted_types)
            parsed = None
            try:
                parsed = json.loads(response_body.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                parsed = {}
            if response_type == 7 or (isinstance(parsed, dict) and parsed.get("ok") is False):
                raise RuntimeError(str(parsed))
            self.stats.record(operation, time.monotonic() - started, True)
            return parsed, response_body
        except Exception as exc:
            self.stats.record(operation, time.monotonic() - started, False, type(exc).__name__)
            if isinstance(exc, (BrokenPipeError, ConnectionError, TimeoutError, OSError)):
                self.dead = True
            return {}, b""

    def connect_and_login(self):
        self.sock = socket.create_connection((self.args.host, self.args.port), timeout=5)
        self.sock.setblocking(False)
        register_body = json.dumps({"username": self.username, "password": self.password},
                                    separators=(",", ":")).encode()
        self.request("register", REGISTER, register_body, {REGISTER_RESULT})
        self.request("login", LOGIN, register_body, {LOGIN_RESULT})
        # Drain the welcome, friend-list and room-invite notifications.
        self.poll_frames(0.05)

    def close(self):
        if self.sock:
            try:
                self.sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self.sock.close()

    def setup_friend(self, peer_username):
        self.peer_username = peer_username
        result, _ = self.request(
            "friend_request", FRIEND_REQUEST,
            json.dumps({"username": peer_username}, separators=(",", ":")),
            {FRIEND_REQUEST_RESULT})
        return int(result.get("request_id", 0)) if result else 0

    def accept_friend(self, request_id):
        self.request(
            "friend_respond", FRIEND_RESPOND,
            json.dumps({"request_id": request_id, "accept": True}, separators=(",", ":")),
            {SYSTEM})

    def create_room(self):
        result, _ = self.request(
            "room_create", ROOM_CREATE,
            json.dumps({"name": "load-room-" + str(os.getpid())}, separators=(",", ":")),
            {ROOM_CREATE_RESULT})
        self.room_id = int(result.get("room_id", 0)) if result else 0
        return self.room_id

    def join_room(self, room_id):
        self.room_id = room_id
        self.request(
            "room_join", ROOM_JOIN,
            json.dumps({"room_id": room_id}, separators=(",", ":")),
            {SYSTEM})

    def invite_room(self, room_id, username):
        self.request(
            "room_invite", ROOM_INVITE,
            json.dumps({"room_id": room_id, "username": username}, separators=(",", ":")),
            {SYSTEM})

    def accept_room_invite(self, invite_id):
        self.request(
            "room_invite_respond", ROOM_INVITE_RESPOND,
            json.dumps({"invite_id": invite_id, "accept": True}, separators=(",", ":")),
            {SYSTEM})

    def send_chat(self, direct=False):
        if direct and self.peer_username:
            body = {"to_username": self.peer_username, "text": "business-direct"}
            operation = "chat_direct"
        elif self.room_id:
            body = {"room_id": self.room_id, "text": "business-room"}
            operation = "chat_room"
        else:
            body = {"text": "business-lobby"}
            operation = "chat_lobby"
        started = time.monotonic()
        try:
            self.send(CHAT_SEND, json.dumps(body, separators=(",", ":")))
            self.stats.record(operation, time.monotonic() - started, True)
        except Exception as exc:
            self.stats.record(operation, time.monotonic() - started, False, type(exc).__name__)
            self.dead = True

    def do_one(self):
        if self.args.chat_heavy:
            choice = self.random.random()
            if choice < 0.82:
                self.send_chat(direct=False)
            elif choice < 0.94:
                body = {"room_id": self.room_id} if self.room_id else {"to_username": self.peer_username}
                self.request("chat_history", CHAT_HISTORY,
                             json.dumps(body, separators=(",", ":")), {SYSTEM})
            else:
                self.request("heartbeat", HEARTBEAT, '{}', {6})
            return
        choice = self.random.random()
        if choice < 0.30:
            self.send_chat(direct=self.index == 0)
        elif choice < 0.55:
            self.send_chat(direct=False)
        elif choice < 0.65:
            self.request("user_search", USER_SEARCH, '{"query":"biz"}', {SYSTEM})
        elif choice < 0.73:
            self.request("friend_list", FRIEND_LIST, '{}', {SYSTEM})
        elif choice < 0.80:
            self.request("room_list", ROOM_LIST, '{}', {SYSTEM})
        elif choice < 0.87:
            self.request("friend_requests", FRIEND_REQUESTS, '{}', {SYSTEM})
        elif choice < 0.92:
            self.request("room_invites", ROOM_INVITES, '{}', {SYSTEM})
        elif choice < 0.97:
            body = {"room_id": self.room_id} if self.room_id else {"to_username": self.peer_username}
            self.request("chat_history", CHAT_HISTORY,
                         json.dumps(body, separators=(",", ":")), {SYSTEM})
        else:
            self.request("heartbeat", HEARTBEAT, '{}', {6})

    def run(self, start_barrier, deadline):
        try:
            if self.sock is None:
                self.connect_and_login()
            start_barrier.wait()
            while time.monotonic() < deadline and not self.dead:
                self.do_one()
                # Keep outbound notifications flowing without allowing old
                # chat frames to dominate the response path.
                self.poll_frames(0.001)
        except Exception as exc:
            self.stats.record("worker", 0.0, False, type(exc).__name__)
        finally:
            self.close()


def percentile(values, fraction):
    if not values:
        return 0.0
    values = sorted(values)
    index = min(len(values) - 1, int((len(values) - 1) * fraction))
    return values[index]


def parse_args():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=19999)
    parser.add_argument("--clients", type=int, default=32)
    parser.add_argument("--duration", type=float, default=60.0)
    parser.add_argument("--prefix", default="biz")
    parser.add_argument("--password", default="loadpass")
    parser.add_argument("--seed", type=int, default=20261013)
    parser.add_argument("--response-timeout", type=float, default=3.0)
    parser.add_argument("--chat-heavy", action="store_true",
                        help="use room broadcast as the dominant workload")
    return parser.parse_args()


def main():
    args = parse_args()
    stats = Stats()
    suffix = "%d_%d" % (os.getpid(), int(time.time()))
    clients = [Client(args, i, "%s_%s_%03d" % (args.prefix, suffix, i),
                      args.password, stats) for i in range(args.clients)]
    start_barrier = threading.Barrier(args.clients + 1)
    setup_errors = []

    def setup_one(client):
        try:
            client.connect_and_login()
        except Exception as exc:
            setup_errors.append((client.index, type(exc).__name__, str(exc)))

    setup_threads = [threading.Thread(target=setup_one, args=(client,)) for client in clients]
    for thread in setup_threads:
        thread.start()
    for thread in setup_threads:
        thread.join()
    clients = [client for client in clients if client.sock is not None and client.index not in {e[0] for e in setup_errors}]
    if len(clients) < 2:
        print("setup failed: %s" % setup_errors)
        return 2

    # Establish one real friend pair, then create one real room and join all
    # clients. These setup calls are included in the report but excluded from
    # the steady-state duration denominator.
    friend_request_id = clients[0].setup_friend(clients[1].username)
    if friend_request_id:
        clients[1].accept_friend(friend_request_id)
    room_id = clients[0].create_room()
    if room_id:
        invitee = clients[2] if len(clients) >= 3 else None
        joiners = clients[1:] if invitee is None else clients[1:2] + clients[3:]
        for client in joiners:
            client.join_room(room_id)
        if invitee is not None:
            clients[0].invite_room(room_id, invitee.username)
            _, invite_body = invitee.request("room_invites", ROOM_INVITES, '{}', {SYSTEM})
            match = re.search(rb"#(\d+)", invite_body)
            if match:
                invitee.accept_room_invite(int(match.group(1)))
    for client in clients:
        client.room_id = room_id

    start_barrier = threading.Barrier(len(clients) + 1)
    deadline = time.monotonic() + args.duration
    threads = [threading.Thread(target=client.run, args=(start_barrier, deadline))
               for client in clients]
    for thread in threads:
        thread.start()
    start_barrier.wait()
    for thread in threads:
        thread.join()
    for client in clients:
        client.close()

    print("clients=%d duration=%.2f setup_errors=%d sent_frames=%d received_frames=%d" %
          (len(clients), args.duration, len(setup_errors), stats.sent_frames,
           stats.received_frames))
    print("operation,total,errors,qps,p50_ms,p95_ms,p99_ms")
    for operation in sorted(stats.counts):
        total = stats.counts[operation]
        errors = stats.errors[operation]
        values = stats.latencies[operation]
        print("%s,%d,%d,%.2f,%.2f,%.2f,%.2f" %
              (operation, total, errors, total / max(args.duration, 0.001),
               percentile(values, 0.50), percentile(values, 0.95),
               percentile(values, 0.99)))
    if setup_errors:
        print("setup_error_details=%r" % setup_errors[:10])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
