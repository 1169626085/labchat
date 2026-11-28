#!/usr/bin/env python3
"""Diagnose growth limits against isolated real MySQL/Redis and current code.

Uses the capacity suite's delivery/persistence checks and owns all test services.
Worker and batch-wait comparisons each rebuild the isolated application database.
"""
import argparse
import json
import re
import signal
import threading
import urllib.request

from capacity_suite import Suite


class GrowthSuite(Suite):
    label = 'default'

    def health(self):
        with urllib.request.urlopen('http://127.0.0.1:18787/health', timeout=2) as response:
            return json.load(response)

    def snapshot(self, name):
        tables = ['lc_accounts', 'lc_messages', 'lc_deliveries']
        result = {table: int(self.sql(f'SELECT COUNT(*) FROM platform_capacity_test.{table}'))
                  for table in tables}
        fixture = json.loads(self.fixture.read_text())
        uid = fixture['actors'][0]['user']['id']
        other = fixture['actors'][1]['user']['id']
        key = f'd:{min(uid, other)}:{max(uid, other)}'
        query = ("SELECT COUNT(*) FROM lc_deliveries d JOIN lc_messages m ON m.id=d.message_id "
                 f"WHERE d.user_id={uid} AND d.read_at IS NULL AND m.conversation='{key}' AND m.id>0")
        result['unread_count_explain_tsv'] = self.sql(
            'USE platform_capacity_test; EXPLAIN ' + query)
        (self.out / f'{name}.dataset.json').write_text(json.dumps(result, indent=2))

    def measured(self, name, *, allow_errors=False, **options):
        before = self.health()
        samples, sampling_errors = [], []
        done = threading.Event()

        def monitor():
            while not done.wait(.25):
                try:
                    pool = self.health()['upstream']
                    samples.append({'active': pool['in_flight'], 'queued': pool['queued']})
                except Exception as error:
                    sampling_errors.append(str(error))

        thread = threading.Thread(target=monitor, daemon=True)
        thread.start()
        try:
            result = self.case(name, **options)
        finally:
            done.set()
            thread.join(3)
        after = self.health()
        log = (self.out / f'server-{self.label}.log').read_text()
        checkpoints = re.findall(r'platform_message_batches=(\d+) messages=(\d+) max_batch=(\d+)', log)
        result.update({
            'gateway_health_before': before, 'gateway_health_after': after,
            'gateway_sampled_peaks': {key: max((s[key] for s in samples), default=0)
                                      for key in ['active', 'queued']},
            'health_sampling_errors': sampling_errors,
            'batch_checkpoint': dict(zip(['batches', 'messages', 'max_batch'],
                                         map(int, checkpoints[-1]))) if checkpoints else None,
            'server_configuration_label': self.label,
        })
        (self.out / f'{name}.json').write_text(json.dumps(result, ensure_ascii=False, indent=2))
        self.results[-1].update(result)
        (self.out / 'results.json').write_text(json.dumps(self.results, ensure_ascii=False, indent=2))
        assert after['upstream']['in_flight'] == 0 and after['upstream']['queued'] == 0
        if not allow_errors:
            assert result['failed_requests'] == 0, result['errors']
        return result

    def reset(self, label, **overrides):
        self.stop(self.active.pop('gateway', None))
        self.stop(self.active.pop('server', None))
        # This database exists only in the private, disposable MariaDB instance.
        self.sql('DROP DATABASE platform_capacity_test; CREATE DATABASE platform_capacity_test CHARACTER SET utf8mb4')
        self.label = label
        (self.out / f'{label}.settings.json').write_text(json.dumps({
            key: value for key, value in (self.env | overrides).items()
            if key in ['LABCHAT_DB_THREADS', 'LABCHAT_MYSQL_POOL_SIZE',
                       'LABCHAT_MYSQL_BATCH_SIZE', 'LABCHAT_MYSQL_BATCH_WAIT_MS', 'LABCHAT_IO_SHARDS']
        }, indent=2))
        self.start_platform(label, **overrides)

    def run(self):
        self.start()
        self.snapshot('small')
        self.measured('small-conversations-c32', scenario='conversations', concurrency=32)
        self.measured('base-send-c32', scenario='send', concurrency=32)
        self.measured('base-http-c128', transport='http', concurrency=128)
        for concurrency in [16, 64, 256, 512]:
            self.measured(f'http-c{concurrency}', transport='http', concurrency=concurrency,
                          allow_errors=concurrency == 512)
        self.measured('tcp-c128', concurrency=128, profile=True, seconds=10)
        for limit in [10, 50]:
            self.measured(f'history{limit}-c32', scenario='history', concurrency=32, history_limit=limit)
        self.measured('group4-c32', scenario='group', concurrency=32)
        self.measured('group16-c32', scenario='group', concurrency=32, large_group=True)
        self.measured('send-c32', scenario='send', concurrency=32)
        self.measured('send-idle1000-c32', scenario='send', concurrency=32, idle_connections=1000)
        self.snapshot('grown')
        self.measured('grown-conversations-c32', scenario='conversations', concurrency=32)
        for label, settings in [
            ('workers16', {'LABCHAT_DB_THREADS': '16', 'LABCHAT_MYSQL_POOL_SIZE': '16'}),
            ('wait0', {'LABCHAT_MYSQL_BATCH_WAIT_MS': '0'}),
            ('base-repeat', {}),
        ]:
            self.reset(label, **settings)
            self.measured(f'{label}-send-c32', scenario='send', concurrency=32)
            self.measured(f'{label}-http-c128', transport='http', concurrency=128)


def main():
    def terminate(_signum, _frame):
        raise KeyboardInterrupt('terminate requested; cleaning owned test processes')
    signal.signal(signal.SIGTERM, terminate)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', default='benchmarks/runs/growth-20261118')
    parser.add_argument('--seconds', type=int, default=8)
    args = parser.parse_args()
    suite = GrowthSuite(args)
    try:
        suite.run()
    finally:
        suite.cleanup()


if __name__ == '__main__':
    main()
