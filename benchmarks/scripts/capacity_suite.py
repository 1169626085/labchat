#!/usr/bin/env python3
"""Own isolated database/Redis/server lifecycle; never load the user's .env.

Example: source scripts/dev-env.sh; python3 benchmarks/scripts/capacity_suite.py
All databases, credentials, uploads and test processes are removed in finally.
Only aggregate results, profiles and logs are kept under benchmarks/runs/.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import signal
import socket
import subprocess
import tempfile
import threading
import time
from collections import Counter

ROOT = Path(__file__).resolve().parents[2]
SERVICES = ROOT / '.local-deps/services/usr'
PERF = ROOT / '.local-deps/profiling/usr/lib/linux-tools-6.8.0-124/perf'
NODE = next(iter(sorted((ROOT / '.local-deps').glob('node-*-linux-x64/bin/node'))), Path('node'))


def wait_port(port, process):
    for _ in range(150):
        if process.poll() is not None:
            raise RuntimeError(f'process exited on {port}: {process.returncode}')
        try:
            with socket.create_connection(('127.0.0.1', port), .2):
                return
        except OSError:
            time.sleep(.1)
    raise TimeoutError(f'port {port}')


def proc_snapshot(pid):
    fields = Path(f'/proc/{pid}/stat').read_text().rsplit(') ', 1)[1].split()
    rss = next((int(x.split()[1]) for x in Path(f'/proc/{pid}/status').read_text().splitlines() if x.startswith('VmRSS:')), 0)
    return {'ticks': int(fields[11]) + int(fields[12]), 'rss_mib': rss / 1024}


class Suite:
    def __init__(self, args):
        self.args = args
        self.out = Path(args.output).resolve()
        self.out.mkdir(parents=True, exist_ok=False)
        self.temp = tempfile.TemporaryDirectory(prefix='labchat-capacity-', dir=ROOT / 'build')
        self.work = Path(self.temp.name)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(('LABCHAT_', 'MYSQL_'))}
        libs = [SERVICES / 'lib/x86_64-linux-gnu', ROOT / '.stage4-deps/usr/lib/x86_64-linux-gnu', ROOT / '.local-deps/profiling/usr/lib/x86_64-linux-gnu']
        self.env['LD_LIBRARY_PATH'] = ':'.join(map(str, libs))
        self.env.update({
            'LABCHAT_ENV': 'test', 'LABCHAT_MAIL_MODE': 'test',
            'LABCHAT_MYSQL_HOST': '127.0.0.1', 'LABCHAT_MYSQL_PORT': '13308',
            'LABCHAT_MYSQL_USER': 'labbench', 'LABCHAT_MYSQL_PASSWORD': 'capacity-test-only',
            'LABCHAT_MYSQL_DATABASE': 'platform_capacity_test', 'LABCHAT_MYSQL_POOL_SIZE': '8',
            'LABCHAT_MYSQL_BATCH_SIZE': '100', 'LABCHAT_MYSQL_BATCH_WAIT_MS': '5',
            'LABCHAT_DB_THREADS': '8', 'LABCHAT_IO_SHARDS': '2',
            'LABCHAT_REDIS_HOST': '127.0.0.1', 'LABCHAT_REDIS_PORT': '16379', 'LABCHAT_REDIS_PASSWORD': '',
            'LABCHAT_SERVER_HOST': '127.0.0.1',
            'LABCHAT_UPSTREAM_HOST': '127.0.0.1', 'LABCHAT_UPSTREAM_PORT': '19999',
            'LABCHAT_GATEWAY_HOST': '127.0.0.1', 'LABCHAT_GATEWAY_PORT': '18787',
            'LABCHAT_TEST_URL': 'http://127.0.0.1:18787',
            'LABCHAT_GATEWAY_SECRET': os.urandom(24).hex(), 'LABCHAT_AUTH_RATE_PER_MINUTE': '10000',
            'LABCHAT_UPLOAD_DIR': str(self.work / 'uploads'),
        })
        self.children = []
        self.active = {}
        self.results = []

    def spawn(self, name, command, env=None):
        log = open(self.out / f'{name}.log', 'w')
        p = subprocess.Popen(list(map(str, command)), env=env or self.env, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        log.close()
        self.children.append(p)
        return p

    def stop(self, p):
        if p is None or p.poll() is not None:
            return
        os.killpg(p.pid, signal.SIGTERM)
        try:
            p.wait(12)
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL)
            p.wait(3)

    def sql(self, query):
        return subprocess.check_output([str(SERVICES / 'bin/mariadb'), '--no-defaults', '-h127.0.0.1', '-P13308', '-uroot', '-N', '-B', '-e', query], env=self.env, text=True, timeout=15).strip()

    def start(self):
        for port in [13308, 16379, 19999, 18787, 19996]:
            with socket.socket() as sock:
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                sock.bind(('127.0.0.1', port))
        for name in ['mysql', 'redis', 'uploads']:
            (self.work / name).mkdir()
        with open(self.out / 'mysql-install.log', 'w') as log:
            subprocess.run([str(SERVICES / 'bin/mariadb-install-db'), '--no-defaults', f'--basedir={SERVICES}', f'--datadir={self.work / "mysql"}', '--auth-root-authentication-method=normal', '--skip-test-db'], env=self.env, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=45)
        self.active['mysql'] = self.spawn('mysql', [SERVICES / 'sbin/mariadbd', '--no-defaults', f'--basedir={SERVICES}', f'--datadir={self.work / "mysql"}', '--bind-address=127.0.0.1', '--port=13308', f'--socket={self.work / "mysql.sock"}', f'--pid-file={self.work / "mysql.pid"}', f'--user={os.environ.get("USER", "qing")}', '--skip-name-resolve', '--performance-schema=ON', '--innodb-buffer-pool-size=512M', '--innodb-flush-log-at-trx-commit=1', '--sync-binlog=1', '--log-bin=bench-bin', '--server-id=1'])
        wait_port(13308, self.active['mysql'])
        self.sql("CREATE DATABASE platform_capacity_test CHARACTER SET utf8mb4; CREATE DATABASE baseline_capacity_test CHARACTER SET utf8mb4; CREATE USER 'labbench'@'127.0.0.1' IDENTIFIED BY 'capacity-test-only'; GRANT ALL ON *.* TO 'labbench'@'127.0.0.1'; UPDATE performance_schema.setup_instruments SET ENABLED='YES',TIMED='YES' WHERE NAME LIKE 'wait/io/file/%' OR NAME LIKE 'wait/lock/%';")
        self.active['redis'] = self.spawn('redis', [SERVICES / 'bin/redis-server', '--bind', '127.0.0.1', '--port', '16379', '--dir', self.work / 'redis', '--save', '', '--appendonly', 'no'])
        wait_port(16379, self.active['redis'])
        self.start_platform('default')
        metadata = {'date': time.strftime('%Y-%m-%d %H:%M:%S %z'), 'kernel': platform.release(), 'cpu_count': os.cpu_count(),
            'cpu': subprocess.check_output(['lscpu'], text=True), 'mysql': self.sql('SELECT VERSION(),@@innodb_flush_log_at_trx_commit,@@sync_binlog,@@log_bin,@@performance_schema,@@innodb_buffer_pool_size;'),
            'node': subprocess.check_output([str(NODE), '--version'], text=True).strip(),
            'settings': {k: self.env[k] for k in ['LABCHAT_IO_SHARDS', 'LABCHAT_DB_THREADS', 'LABCHAT_MYSQL_POOL_SIZE', 'LABCHAT_MYSQL_BATCH_SIZE', 'LABCHAT_MYSQL_BATCH_WAIT_MS']},
            'binary_sha256': {v: hashlib.sha256((ROOT / f'build/{v}/labchat').read_bytes()).hexdigest() for v in ['server', 'baseline']},
            'workload': '16 identities (2 human, 14 agent), 8 friend pairs, four groups of 4, one group of 16; all sends wait for every intended peer event; login excluded; mixed 40% send,20% history,10% friends,10% search,10% groups,10% inbox plus ACK; common replaces inbox/ACK with friend requests, history 50; deterministic operation cycle; closed loop'}
        (self.out / 'environment.json').write_text(json.dumps(metadata, indent=2))

    def start_platform(self, label, **overrides):
        self.stop(self.active.pop('gateway', None))
        self.stop(self.active.pop('server', None))
        env = self.env | overrides
        self.active['server'] = self.spawn(f'server-{label}', [ROOT / 'build/server/labchat', '19999'], env)
        wait_port(19999, self.active['server'])
        self.active['gateway'] = self.spawn(f'gateway-{label}', [NODE, ROOT / 'web/gateway/server.mjs'], env)
        wait_port(18787, self.active['gateway'])
        time.sleep(.3)
        self.fixture = self.work / f'platform-{label}.json'
        self.load({'mode': 'setup', 'transport': 'tcp', 'actors': 16, 'fixture': str(self.fixture)}, f'setup-{label}')

    def load(self, options, name, profiling=False):
        env = self.env.copy()
        if options['transport'] == 'legacy':
            env['LABCHAT_UPSTREAM_PORT'] = '19996'
        if options.get('mode') == 'setup' or options.get('scenario') == 'connections':
            result = subprocess.run([str(NODE), 'benchmarks/scripts/capacity_load.mjs', json.dumps(options)], env=env, cwd=ROOT, capture_output=True, text=True, timeout=180)
            (self.out / f'{name}.client.log').write_text(result.stdout + result.stderr)
            if result.returncode:
                raise RuntimeError(f'{name}: {result.stderr[-2500:]}')
            parsed = json.loads(result.stdout.splitlines()[-1])
            (self.out / f'{name}.json').write_text(json.dumps(parsed, indent=2))
            return parsed
        options['synchronize'] = True
        child = subprocess.Popen([str(NODE), 'benchmarks/scripts/capacity_load.mjs', json.dumps(options)], env=env, cwd=ROOT, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True)
        self.children.append(child)
        first = child.stdout.readline()
        if not first or not json.loads(first).get('ready'):
            raise RuntimeError(f'{name} warmup failed: {child.stderr.read()[-2500:]}')
        database = 'baseline_capacity_test' if options['transport'] == 'legacy' else self.env['LABCHAT_MYSQL_DATABASE']
        table = 'messages' if options['transport'] == 'legacy' else 'lc_messages'
        count_sql = f'SELECT COUNT(*) FROM {database}.{table}'
        rows_before = int(self.sql(count_sql))
        self.sql('TRUNCATE performance_schema.events_statements_summary_by_digest; TRUNCATE performance_schema.events_waits_summary_global_by_event_name;')
        status_before = self.status()
        pids = {name: p.pid for name,p in self.active.items() if p.poll() is None}
        pids['client'] = child.pid
        before = {name: proc_snapshot(pid) for name,pid in pids.items()}
        channels, thread_cpu, peak_rss = Counter(), {}, Counter()
        done = threading.Event()
        def monitor():
            while not done.wait(.1):
                for name,pid in pids.items():
                    try:
                        peak_rss[name] = max(peak_rss[name], proc_snapshot(pid)['rss_mib'])
                        if name == 'server':
                            for path in Path(f'/proc/{pid}/task').iterdir():
                                fields = (path / 'stat').read_text().rsplit(') ', 1)[1].split()
                                ticks = int(fields[11]) + int(fields[12])
                                entry = thread_cpu.setdefault(path.name, {'min': ticks, 'max': ticks})
                                entry['max'] = ticks
                                channels[(path / 'wchan').read_text().strip()] += 1
                    except (OSError, ProcessLookupError):
                        pass
        monitor_thread = threading.Thread(target=monitor, daemon=True)
        monitor_thread.start()
        prof = None
        if profiling and PERF.exists():
            prof = self.spawn(f'{name}.perf', [PERF, 'record', '-e', 'task-clock:u', '-F', '99', '-g', '--call-graph', 'dwarf,8192', '-p', str(pids['server']), '-o', self.out / f'{name}.perf.data', '--', 'sleep', str(options['seconds'])])
        started = time.monotonic()
        child.stdin.write('start\n')
        child.stdin.flush()
        try:
            stdout, stderr = child.communicate(timeout=options['seconds'] + 65)
        except BaseException:
            self.stop(child)
            raise
        finally:
            done.set()
            monitor_thread.join(2)
        elapsed = time.monotonic() - started
        after = {name: proc_snapshot(pid) for name,pid in pids.items() if name != 'client'}
        status_after = self.status()
        rows_after = int(self.sql(count_sql))
        (self.out / f'{name}.client.log').write_text(first + stdout + stderr)
        if child.returncode:
            raise RuntimeError(f'{name}: {stderr[-2500:]}')
        result = json.loads(stdout.strip().splitlines()[-1])
        result['processes'] = {name: {'cpu_cores': round((after[name]['ticks'] - snap['ticks']) / os.sysconf('SC_CLK_TCK') / elapsed, 4), 'peak_rss_mib': peak_rss[name]} for name,snap in before.items() if name in after}
        result['server_thread_cpu_seconds'] = {tid: (s['max']-s['min'])/os.sysconf('SC_CLK_TCK') for tid,s in thread_cpu.items()}
        result['server_wait_channel_samples'] = dict(channels)
        result['mysql_status_delta'] = {key: status_after.get(key,0)-value for key,value in status_before.items()}
        result['persisted_messages'] = rows_after - rows_before
        result['persistence_matches_delivered'] = result['persisted_messages'] == result['sent_messages']
        query = "SELECT COUNT_STAR,SUM_TIMER_WAIT/1e12,SUM_LOCK_TIME/1e12,SUM_ROWS_EXAMINED,SUM_ROWS_SENT,DIGEST_TEXT FROM performance_schema.events_statements_summary_by_digest WHERE SCHEMA_NAME='" + database + "' ORDER BY SUM_TIMER_WAIT DESC LIMIT 40"
        (self.out / f'{name}.sql.tsv').write_text(self.sql(query) + '\n')
        query = "SELECT EVENT_NAME,COUNT_STAR,SUM_TIMER_WAIT/1e12 FROM performance_schema.events_waits_summary_global_by_event_name WHERE SUM_TIMER_WAIT>0 ORDER BY SUM_TIMER_WAIT DESC LIMIT 30"
        (self.out / f'{name}.waits.tsv').write_text(self.sql(query) + '\n')
        (self.out / f'{name}.json').write_text(json.dumps(result, ensure_ascii=False, indent=2))
        self.results.append({'name': name, **result})
        (self.out / 'results.json').write_text(json.dumps(self.results, ensure_ascii=False, indent=2))
        print(json.dumps({k: result[k] for k in ['transport','scenario','concurrency','success_qps','failed_requests','latency','message_qps','persistence_matches_delivered']}), flush=True)
        if not result['persistence_matches_delivered']:
            raise RuntimeError(f'{name}: delivered message count differs from committed database rows; see saved results')
        if prof:
            prof.wait(15)
            if prof.returncode == 0:
                with open(self.out / f'{name}.perf.script', 'w') as out:
                    subprocess.run([str(PERF), 'script', '-i', str(self.out / f'{name}.perf.data')], env=self.env, stdout=out, stderr=subprocess.DEVNULL, check=True)
                subprocess.run(['python3','benchmarks/historical/scripts/make_flamegraph.py', str(self.out / f'{name}.perf.script'),str(self.out / f'{name}.folded'),str(self.out / f'{name}.svg')], env=self.env, check=True)
        return result

    def status(self):
        keys = ['Com_select','Com_insert','Com_update','Com_commit','Com_rollback','Innodb_os_log_fsyncs','Innodb_log_waits','Innodb_row_lock_waits','Innodb_row_lock_time','Threads_running','Bytes_sent','Questions']
        output = self.sql('SHOW GLOBAL STATUS WHERE Variable_name IN (' + ','.join("'"+x+"'" for x in keys) + ')')
        return {k:int(v) for k,v in (line.split('\t') for line in output.splitlines())}

    def case(self, name, transport='tcp', scenario='mixed', concurrency=16, seconds=None, **extra):
        profiling = extra.pop('profile', False)
        return self.load({'fixture': str(self.fixture), 'transport': transport, 'scenario': scenario, 'concurrency': concurrency, 'seconds': seconds or self.args.seconds, **extra}, name, profiling=profiling)

    def run(self):
        self.start()
        if self.args.auth_only:
            for c in [1,8,16]:
                self.case(f'login-c{c}', scenario='login', concurrency=c, profile=c==16)
            return
        if self.args.connections_only:
            self.load({'fixture':str(self.fixture),'transport':'http','scenario':'connections','connections':1000,
                       'unique_accounts':True, 'process_ids':{name:p.pid for name,p in self.active.items()}}, 'ws-unique-1000')
            return
        if self.args.quick_check:
            self.case('smoke-tcp-mixed', concurrency=8, seconds=2)
            legacy_env = self.env | {'LABCHAT_MYSQL_DATABASE': 'baseline_capacity_test'}
            self.active['baseline'] = self.spawn('baseline', [ROOT / 'build/baseline/labchat','19996'], legacy_env)
            wait_port(19996,self.active['baseline'])
            self.fixture = self.work / 'baseline.json'
            self.load({'mode':'setup','transport':'legacy','actors':16,'fixture':str(self.fixture)}, 'setup-baseline')
            self.case('smoke-baseline-common', transport='legacy', scenario='common',concurrency=8,seconds=2,history_limit=50)
            self.start_platform('wait0', LABCHAT_MYSQL_BATCH_WAIT_MS='0')
            self.case('smoke-wait0', scenario='send',concurrency=32,seconds=2)
            return
        for c in [1, 4, 8, 16, 24, 32, 64]:
            self.case(f'http-mixed-c{c}', transport='http', concurrency=c)
        for c in [8, 16, 32, 64, 128]:
            self.case(f'tcp-mixed-c{c}', concurrency=c)
        self.case('tcp-mixed-c32-long', concurrency=32, seconds=self.args.long_seconds, profile=True)
        self.case('tcp-history10-c32', scenario='history', concurrency=32)
        self.case('tcp-history50-c32', scenario='history', concurrency=32, history_limit=50)
        self.case('tcp-group4-c32', scenario='group', concurrency=32)
        self.case('tcp-group16-c32', scenario='group', concurrency=32, large_group=True)
        self.case('tcp-conversations-c32', scenario='conversations', concurrency=32)
        self.case('tcp-send-c32', scenario='send', concurrency=32)
        self.case('tcp-send-idle1000-c32', scenario='send', concurrency=32, idle_connections=1000)
        self.load({'fixture': str(self.fixture), 'transport': 'http', 'scenario': 'connections', 'connections': 1000}, 'ws-connections-1000')
        for c in [1,8,16]:
            self.case(f'login-c{c}',scenario='login',concurrency=c,profile=c==16)
        # Same business operations / page size, same MySQL instance and durability.
        self.sql('CREATE DATABASE common_capacity_test CHARACTER SET utf8mb4;')
        self.env['LABCHAT_MYSQL_DATABASE'] = 'common_capacity_test'
        self.start_platform('common')
        for c in [8,32]:
            self.case(f'current-common50-c{c}', scenario='common', concurrency=c, history_limit=50)
        legacy_env = self.env | {'LABCHAT_MYSQL_DATABASE': 'baseline_capacity_test'}
        self.active['baseline'] = self.spawn('baseline', [ROOT / 'build/baseline/labchat','19996'], legacy_env)
        wait_port(19996,self.active['baseline'])
        current_fixture = self.fixture
        self.fixture = self.work / 'baseline.json'
        self.load({'mode':'setup','transport':'legacy','actors':16,'fixture':str(self.fixture)}, 'setup-baseline')
        assert self.sql("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA='baseline_capacity_test' AND TABLE_NAME='messages'") == '1', 'baseline must use persistent MySQL, not fallback memory'
        for c in [8,32]:
            self.case(f'baseline-common50-c{c}', transport='legacy',scenario='common',concurrency=c,history_limit=50)
        self.stop(self.active.pop('baseline'))
        # Repeat both variants to expose run-to-run variation, reversed order.
        self.active['baseline'] = self.spawn('baseline-repeat',[ROOT / 'build/baseline/labchat','19996'],legacy_env)
        wait_port(19996,self.active['baseline'])
        self.case('baseline-common50-c32-repeat',transport='legacy',scenario='common',concurrency=32,history_limit=50)
        self.stop(self.active.pop('baseline'))
        self.fixture = current_fixture
        self.case('current-common50-c32-repeat',scenario='common',concurrency=32,history_limit=50)
        # Isolate configuration effects; all changes are test process environments.
        self.env['LABCHAT_MYSQL_DATABASE'] = 'platform_capacity_test'
        self.start_platform('wait0', LABCHAT_MYSQL_BATCH_WAIT_MS='0')
        self.case('wait0-send-c32',scenario='send',concurrency=32)
        self.case('wait0-mixed-c32',concurrency=32)
        self.start_platform('workers16', LABCHAT_DB_THREADS='16',LABCHAT_MYSQL_POOL_SIZE='16')
        self.case('workers16-mixed-c32',concurrency=32)

    def cleanup(self):
        for child in reversed(self.children):
            self.stop(child)
        self.temp.cleanup()
        ports = {}
        for port in [13308,16379,19999,18787,19996]:
            with socket.socket() as sock:
                ports[str(port)] = sock.connect_ex(('127.0.0.1',port)) != 0
        (self.out / 'cleanup.json').write_text(json.dumps({'all_owned_processes_stopped': all(p.poll() is not None for p in self.children), 'temporary_data_removed': not self.work.exists(), 'ports_closed':ports}, indent=2))


def main():
    def terminate(_signum, _frame):
        raise KeyboardInterrupt('terminate requested; cleaning owned test processes')
    signal.signal(signal.SIGTERM, terminate)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', default='benchmarks/runs/capacity-20261110')
    parser.add_argument('--seconds',type=int,default=15)
    parser.add_argument('--long-seconds',type=int,default=60)
    parser.add_argument('--quick-check',action='store_true')
    parser.add_argument('--auth-only',action='store_true')
    parser.add_argument('--connections-only',action='store_true')
    args=parser.parse_args()
    suite=Suite(args)
    try:
        suite.run()
    finally:
        suite.cleanup()


if __name__ == '__main__':
    main()
