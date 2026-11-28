#!/usr/bin/env python3
"""Sample process CPU, RSS and kernel wait channels without perf privileges."""

import argparse
import json
import os
import time
from collections import Counter
from pathlib import Path


def process_ticks(pid):
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()
    return int(fields[11]) + int(fields[12])


def rss_kib(pid):
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1])
    return 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--pid", type=int, required=True)
    parser.add_argument("--interval", type=float, default=0.2)
    parser.add_argument("--output", required=True)
    parser.add_argument("--duration", type=float, default=0)
    args = parser.parse_args()
    states, channels = Counter(), Counter()
    cores = []
    rss = []
    samples = 0
    try:
        last_ticks, last_time = process_ticks(args.pid), time.monotonic()
        started = time.monotonic()
        while not args.duration or time.monotonic() - started < args.duration:
            time.sleep(args.interval)
            ticks, now = process_ticks(args.pid), time.monotonic()
            cores.append((ticks - last_ticks) / os.sysconf("SC_CLK_TCK") /
                         (now - last_time))
            last_ticks, last_time = ticks, now
            rss.append(rss_kib(args.pid))
            for task in Path(f"/proc/{args.pid}/task").iterdir():
                try:
                    fields = (task / "stat").read_text().rsplit(") ", 1)[1].split()
                    states[fields[0]] += 1
                    channels[(task / "wchan").read_text().strip()] += 1
                except (FileNotFoundError, ProcessLookupError):
                    continue
            samples += 1
    except (FileNotFoundError, ProcessLookupError, KeyboardInterrupt):
        pass
    result = {
        "samples": samples,
        "average_cpu_cores": round(sum(cores) / len(cores), 3) if cores else 0,
        "peak_cpu_cores": round(max(cores), 3) if cores else 0,
        "peak_rss_mib": round(max(rss) / 1024, 2) if rss else 0,
        "thread_state_samples": dict(states),
        "wait_channel_samples": dict(channels.most_common(12)),
    }
    Path(args.output).write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
