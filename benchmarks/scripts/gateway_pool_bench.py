#!/usr/bin/env python3
"""Compare gateways with the same C++ process, real MySQL/Redis and workload.

The optional --before-gateway points to a saved gateway/server.mjs tree.
That tree needs access to the project's web/node_modules (e.g. a symlink).
Without it, only the updated gateway is tested. Own services/data are cleaned.
"""
import argparse
import json
import signal
import subprocess
import urllib.request
from pathlib import Path

from capacity_suite import Suite, ROOT, NODE, wait_port


class GatewaySuite(Suite):
    def __init__(self, args):
        super().__init__(args)
        self.current = ROOT / 'web/gateway/server.mjs'
        self.entry = Path(args.before_gateway).resolve() if args.before_gateway else self.current
        if not self.entry.is_file():
            raise FileNotFoundError(self.entry)

    def spawn(self, name, command, env=None):
        if name.startswith('gateway-'):
            command = [NODE, self.entry]
        return super().spawn(name, command, env)

    def health(self):
        with urllib.request.urlopen('http://127.0.0.1:18787/health', timeout=5) as response:
            return json.load(response)

    def restart_gateway(self, label, entry):
        self.stop(self.active.pop('gateway', None))
        self.entry = entry
        self.active['gateway'] = self.spawn(f'gateway-{label}', [NODE, entry])
        wait_port(18787, self.active['gateway'])
        self.health()

    def measured_case(self, label, concurrency, seconds=None):
        before = self.health()
        result = self.case(label, transport='http', concurrency=concurrency, seconds=seconds)
        after = self.health()
        result['gateway_health_before'] = before
        result['gateway_health_after'] = after
        (self.out / f'{label}.json').write_text(json.dumps(result, ensure_ascii=False, indent=2))
        self.results[-1].update(result)
        (self.out / 'results.json').write_text(json.dumps(self.results, ensure_ascii=False, indent=2))
        if 'upstream' in after:
            pool = after['upstream']
            assert pool['in_flight'] == 0 and pool['queued'] == 0, pool
            assert pool['peakActive'] <= pool['active_limit'], pool
            assert pool['peakQueued'] <= pool['queue_capacity'], pool
            assert result['failed_requests'] == 0, result['errors']
        return result

    def run(self):
        self.start()
        before_entry = self.entry
        if self.args.before_gateway:
            for c in [16, 32, 64]:
                self.measured_case(f'before-c{c}', c)
            self.restart_gateway('pool', self.current)
        for c in [16, 32, 64, 128, 256]:
            self.measured_case(f'pool-c{c}', c)
        self.measured_case('pool-c64-long', 64, self.args.long_seconds)
        if self.args.before_gateway:
            self.restart_gateway('before-repeat', before_entry)
            for c in [32, 64]:
                self.measured_case(f'before-c{c}-repeat', c)
            self.restart_gateway('pool-repeat', self.current)
            for c in [32, 64]:
                self.measured_case(f'pool-c{c}-repeat', c)
        # Exercise browser-facing attachment/account and WS operations through
        # the pool, after load, using the same isolated live MySQL and Redis.
        with open(self.out / 'integration-tests.log', 'w') as log:
            subprocess.run([str(NODE), '--test', '--test-concurrency=1',
                            'web/tests/platform.test.mjs', 'web/tests/avatar.test.mjs'],
                           cwd=ROOT, env=self.env, stdout=log, stderr=subprocess.STDOUT,
                           check=True, timeout=180)


def main():
    def terminate(_signum, _frame):
        raise KeyboardInterrupt('terminate requested; cleaning owned test processes')
    signal.signal(signal.SIGTERM, terminate)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', default='benchmarks/runs/gateway-pool-20261111')
    parser.add_argument('--before-gateway')
    parser.add_argument('--seconds', type=int, default=15)
    parser.add_argument('--long-seconds', type=int, default=60)
    args = parser.parse_args()
    suite = GatewaySuite(args)
    try:
        suite.run()
    finally:
        suite.cleanup()


if __name__ == '__main__':
    main()
