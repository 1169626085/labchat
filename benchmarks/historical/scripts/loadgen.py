#!/usr/bin/env python3
"""Protocol-level load generator for the LabChat TCP service."""

import argparse
import errno
import os
import selectors
import socket
import struct
import sys
import time


MAGIC = 0x4C434854
VERSION = 1
HEADER = struct.Struct(">IBBHIQ")
HEARTBEAT = 5
REGISTER = 9
LOGIN = 1


def make_frame(message_type: int, request_id: int, body: bytes) -> bytes:
    return HEADER.pack(MAGIC, VERSION, message_type, 0, len(body), request_id) + body


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=19999)
    parser.add_argument("--clients", type=int, default=100)
    parser.add_argument("--duration", type=float, default=30.0)
    parser.add_argument("--warmup", type=float, default=2.0)
    parser.add_argument("--prefix", default="load")
    parser.add_argument("--mode", choices=("heartbeat", "chat"), default="heartbeat")
    parser.add_argument("--payload-bytes", type=int, default=0,
                        help="heartbeat JSON string payload size")
    parser.add_argument("--batch", type=int, default=64,
                        help="maximum frames sent per writable callback")
    return parser.parse_args()


def connect_client(host: str, port: int, username: str, selector: selectors.BaseSelector):
    sock = socket.create_connection((host, port), timeout=5)
    sock.setblocking(False)
    register_body = ('{"username":"%s","password":"loadpass"}' % username).encode()
    login_body = ('{"username":"%s","password":"loadpass"}' % username).encode()
    sock.sendall(make_frame(REGISTER, 1, register_body) +
                 make_frame(LOGIN, 2, login_body))
    state = {"sock": sock, "rx": bytearray(), "sent": 0, "received": 0,
             "setup": True, "tx": bytearray()}
    selector.register(sock, selectors.EVENT_READ, state)
    return state


def drain(state) -> int:
    received = 0
    sock = state["sock"]
    while True:
        try:
            chunk = sock.recv(65536)
        except BlockingIOError:
            break
        except OSError as exc:
            if exc.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                break
            return received
        if not chunk:
            return received
        state["rx"].extend(chunk)
        while len(state["rx"]) >= HEADER.size:
            _, _, _, _, size, _ = HEADER.unpack_from(state["rx"])
            total = HEADER.size + size
            if len(state["rx"]) < total:
                break
            del state["rx"][:total]
            received += 1
    return received


def run(args: argparse.Namespace) -> int:
    selector = selectors.DefaultSelector()
    states = []
    start_id = (os.getpid() % 10000) * 10000
    for index in range(args.clients):
        username = "%s_%d_%d" % (args.prefix, start_id, index)
        try:
            states.append(connect_client(args.host, args.port, username, selector))
        except OSError as exc:
            print("connect failed after %d clients: %s" % (len(states), exc), file=sys.stderr)
            break

    if not states:
        return 2

    setup_deadline = time.monotonic() + max(args.warmup, 3.0)
    while time.monotonic() < setup_deadline:
        events = selector.select(0.05)
        for key, _ in events:
            state = key.data
            state["received"] += drain(state)
        if all(state["received"] >= 4 for state in states):
            break

    # The first frame sent by the service is "connected", followed by the
    # register/login responses and two empty-list notifications.
    for state in states:
        state["rx"].clear()
        state["setup"] = False
        selector.modify(state["sock"], selectors.EVENT_READ | selectors.EVENT_WRITE, state)

    warmup_deadline = time.monotonic() + args.warmup
    while time.monotonic() < warmup_deadline:
        events = selector.select(0.01)
        for key, mask in events:
            state = key.data
            if mask & selectors.EVENT_READ:
                state["received"] += drain(state)

    deadline = time.monotonic() + args.duration
    message_type = HEARTBEAT if args.mode == "heartbeat" else 3
    if args.mode == "heartbeat" and args.payload_bytes > 0:
        body = ('{"x":"%s"}' % ('x' * max(0, args.payload_bytes - 9))).encode()
    else:
        body = b"{}" if args.mode == "heartbeat" else b'{"text":"load"}'
    request_id = 10
    sent = 0
    received = 0
    while time.monotonic() < deadline:
        events = selector.select(0.005)
        if not events:
            continue
        for key, mask in events:
            state = key.data
            sock = state["sock"]
            if mask & selectors.EVENT_READ:
                count = drain(state)
                state["received"] += count
                received += count
            if mask & selectors.EVENT_WRITE:
                for _ in range(args.batch):
                    frame = make_frame(message_type, request_id, body)
                    request_id += 1
                    try:
                        written = sock.send(frame)
                    except BlockingIOError:
                        break
                    except OSError:
                        break
                    if written != len(frame):
                        break
                    state["sent"] += 1
                    sent += 1

    end = time.monotonic() + 1.0
    while time.monotonic() < end:
        for key, mask in selector.select(0.01):
            if mask & selectors.EVENT_READ:
                received += drain(key.data)

    for state in states:
        try:
            selector.unregister(state["sock"])
        except Exception:
            pass
        state["sock"].close()
    selector.close()
    elapsed = max(args.duration, 0.001)
    print("clients=%d duration=%.2f sent=%d recv=%d req_per_sec=%.0f recv_per_sec=%.0f" %
          (len(states), args.duration, sent, received, sent / elapsed, received / elapsed),
          flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(run(parse_args()))
