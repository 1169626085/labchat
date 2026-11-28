#!/usr/bin/env python3
"""Repeatable same-size business load against a selected server binary."""
import argparse
import hashlib
import json
from pathlib import Path
import signal
import subprocess
import socket
import time

from growth_probe import GrowthSuite
from capacity_suite import ROOT, NODE, SERVICES, wait_port


class OptimizationSuite(GrowthSuite):
    def __init__(self, args):
        super().__init__(args)
        self.env['PATH'] = f'{SERVICES / "bin"}:{NODE.parent}:' + self.env.get('PATH', '')
        self.env['LABCHAT_MYSQL_CLI'] = str(SERVICES / 'bin/mariadb')
        if args.cluster_only:
            self.env['LABCHAT_CLUSTER_ENABLED'] = 'true'

    def cleanup(self):
        super().cleanup()
        if self.args.cluster_only:
            path = self.out / 'cleanup.json'
            result = json.loads(path.read_text())
            for port in [19998, 18788]:
                with socket.socket() as sock:
                    result['ports_closed'][str(port)] = sock.connect_ex(('127.0.0.1', port)) != 0
            path.write_text(json.dumps(result, indent=2))
    def spawn(self, name, command, env=None):
        if name.startswith('server-'):
            command = [self.args.binary, '19999']
        return super().spawn(name, command, env)

    def start(self):
        super().start()
        path = self.out / 'environment.json'
        metadata = json.loads(path.read_text())
        metadata['selected_binary'] = str(self.args.binary)
        metadata['selected_binary_sha256'] = hashlib.sha256(self.args.binary.read_bytes()).hexdigest()
        path.write_text(json.dumps(metadata, indent=2))

    def seed_history(self):
        self.sql('USE platform_capacity_test; CREATE TEMPORARY TABLE seed_messages AS SELECT * FROM lc_messages; '
                 'CREATE TABLE bench_seed_messages AS SELECT * FROM lc_messages; '
                 'CREATE TABLE bench_seed_deliveries AS SELECT * FROM lc_deliveries;')
        for n in range(1, 50):
            self.sql(f"USE platform_capacity_test; INSERT INTO lc_messages(conversation,sender_id,client_id,body) "
                     f"SELECT conversation,sender_id,CONCAT('seed{n}:',id),body FROM bench_seed_messages; "
                     f"INSERT INTO lc_deliveries(message_id,user_id) SELECT m.id,d.user_id FROM bench_seed_deliveries d "
                     f"JOIN lc_messages m ON m.sender_id=(SELECT sender_id FROM bench_seed_messages WHERE id=d.message_id) "
                     f"AND m.client_id=CONCAT('seed{n}:',d.message_id);")
        self.sql('USE platform_capacity_test; DROP TABLE bench_seed_messages,bench_seed_deliveries;')
        # Direct SQL seeding bypasses the application write path. Rebuild its
        # derived summaries, if present, from exactly the seeded source rows.
        if self.sql("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA='platform_capacity_test' AND TABLE_NAME='lc_conversation_state'") == '1':
            self.sql('USE platform_capacity_test; TRUNCATE lc_conversation_state; ' +
                     (ROOT / 'benchmarks/scripts/rebuild_summaries.sql').read_text())
        self.snapshot('seeded')

    def run(self):
        if self.args.cluster_only:
            for port in [19998, 18788]:
                with socket.socket() as sock:
                    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                    sock.bind(('127.0.0.1', port))
        if self.args.migration_only:
            updated = self.args.binary
            self.args.binary = ROOT / 'build/verification/growth-before-20261118/labchat'
            self.start()
            self.seed_history()
            expected = (ROOT / 'benchmarks/scripts/rebuild_summaries.sql').read_text()
            expected = expected[expected.index('SELECT k.user_id'):expected.index('ON DUPLICATE KEY')]
            expected = expected.replace('COALESCE(MAX(m.id),0),COUNT(d.message_id)',
                                        'COALESCE(MAX(m.id),0) AS last_message_id,COUNT(d.message_id) AS unread')
            self.sql('USE platform_capacity_test; CREATE TABLE bench_expected_states AS ' + expected)
            signature = 'SELECT COUNT(*),SUM(id),SUM(CRC32(CONCAT_WS(CHAR(31),conversation,sender_id,client_id,body))) FROM platform_capacity_test.lc_messages'
            before = self.sql(signature)
            self.stop(self.active.pop('gateway'))
            self.stop(self.active.pop('server'))
            self.args.binary = updated
            for restart in range(2):
                self.stop(self.active.pop('server', None))
                self.active['server'] = self.spawn(f'server-migration{restart}', [updated, '19999'])
                wait_port(19999, self.active['server'])
                for _ in range(300):
                    if self.sql('SELECT COUNT(*) FROM platform_capacity_test.lc_migrations WHERE version=6') == '1': break
                    time.sleep(.1)
                else: raise TimeoutError('migration 6')
                assert self.sql(signature) == before
                differences = self.sql('USE platform_capacity_test; SELECT COUNT(*) FROM bench_expected_states e '
                    'LEFT JOIN lc_conversation_state s ON s.user_id=e.user_id AND s.conversation=e.conversation '
                    'WHERE s.user_id IS NULL OR e.last_message_id<>s.last_message_id OR e.unread<>s.unread')
                assert differences == '0', differences
                assert self.sql('SELECT COUNT(*) FROM platform_capacity_test.bench_expected_states') == self.sql('SELECT COUNT(*) FROM platform_capacity_test.lc_conversation_state')
            (self.out / 'migration.json').write_text(json.dumps({'source_messages': before.split('\t')[0],
                'message_signature_preserved': True, 'summaries_match_historical_source': True, 'restart_is_idempotent': True}, indent=2))
            return
        self.start()
        if self.args.cluster_only:
            env = self.env | {'LABCHAT_UPSTREAM_PORT': '19998', 'LABCHAT_GATEWAY_PORT': '18788',
                              'LABCHAT_REQUEST_CAPACITY': '64', 'LABCHAT_DB_QUEUE_CAPACITY': '32'}
            self.active['server2'] = super().spawn('second-server', [self.args.binary, '19998'], env)
            wait_port(19998, self.active['server2'])
            self.active['gateway2'] = super().spawn('second-gateway', [NODE, ROOT / 'web/gateway/server.mjs'], env)
            wait_port(18788, self.active['gateway2'])
            env['LABCHAT_TEST_URL_2'] = 'http://127.0.0.1:18788'
            env['LABCHAT_CLUSTER_SESSION_FILE'] = str(self.work / 'cluster-session.json')
            with open(self.out / 'cluster-tests.log', 'w') as log:
                subprocess.run([str(NODE), '--test', '--test-concurrency=1', 'web/tests/cluster.test.mjs'],
                               cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=90)
            batch = self.measured('batch100-group16-c256', scenario='group', concurrency=256,
                                  large_group=True, seconds=5)
            log = (self.out / 'server-default.log').read_text()
            import re
            sizes = [int(value) for value in re.findall(r'max_batch=(\d+)', log)]
            assert max(sizes, default=0) == 100, sizes
            self.stop(self.active.pop('gateway'))
            self.stop(self.active.pop('server'))
            self.active['server'] = self.spawn('server-restart', [self.args.binary, '19999'])
            wait_port(19999, self.active['server'])
            self.active['gateway'] = self.spawn('gateway-restart', [NODE, ROOT / 'web/gateway/server.mjs'])
            wait_port(18787, self.active['gateway'])
            with open(self.out / 'restart-tests.log', 'w') as log:
                subprocess.run([str(NODE), '--input-type=module', '-e', '''
import {readFile} from 'node:fs/promises';
import assert from 'node:assert/strict';
const session = JSON.parse(await readFile(process.env.LABCHAT_CLUSTER_SESSION_FILE));
for (const base of [process.env.LABCHAT_TEST_URL, process.env.LABCHAT_TEST_URL_2]) {
  const result = await (await fetch(base+'/api/rpc', {method:'POST',headers:{'content-type':'application/json',authorization:'Bearer '+session.token},body:JSON.stringify({op:'auth.resume'})})).json();
  assert.ok(result.ok); assert.equal(result.data.user.id,session.id);
}
console.log('Shared session survives a C++ process restart on both instances.');
'''], cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=15)
            return
        if not self.args.quick:
            self.seed_history()
        for limit in [10, 50]:
            self.measured(f'history{limit}-c32', scenario='history', concurrency=32, history_limit=limit)
        self.measured('conversations-c32', scenario='conversations', concurrency=32)
        self.measured('send-c32', scenario='send', concurrency=32)
        for c in ([64] if self.args.quick else [16, 64, 128, 256]):
            self.measured(f'http-c{c}', transport='http', concurrency=c)
        if not self.args.quick:
            self.measured('group4-c32', scenario='group', concurrency=32)
            self.measured('group16-c32', scenario='group', concurrency=32, large_group=True)
            self.measured('send-idle1000-c32', scenario='send', concurrency=32, idle_connections=1000)
            if self.args.long_seconds:
                self.measured('http-c128-long', transport='http', concurrency=128,
                              seconds=self.args.long_seconds, profile=True)
        if self.args.integration:
            with open(self.out / 'integration.log', 'w') as log:
                subprocess.run([str(NODE), '--test', '--test-concurrency=1',
                                'web/tests/platform.test.mjs', 'web/tests/avatar.test.mjs',
                                'web/tests/concurrency.test.mjs'], cwd=ROOT, env=self.env,
                               stdout=log, stderr=subprocess.STDOUT, check=True, timeout=240)


def main():
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True)
    parser.add_argument('--binary', type=Path, default=ROOT / 'build/server/labchat')
    parser.add_argument('--seconds', type=int, default=8)
    parser.add_argument('--long-seconds', type=int, default=0)
    parser.add_argument('--quick', action='store_true')
    parser.add_argument('--integration', action='store_true')
    parser.add_argument('--cluster-only', action='store_true')
    parser.add_argument('--migration-only', action='store_true')
    args = parser.parse_args()
    args.binary = args.binary.resolve()
    suite = OptimizationSuite(args)
    try:
        suite.run()
    finally:
        suite.cleanup()


if __name__ == '__main__':
    main()
