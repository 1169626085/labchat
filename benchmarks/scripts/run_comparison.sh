#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"
source scripts/dev-env.sh >/dev/null

export LABCHAT_IO_SHARDS=8
export LABCHAT_IO_QUEUE_CAPACITY=65536
export LABCHAT_DB_THREADS=8
export LABCHAT_MYSQL_POOL_SIZE=8
export LABCHAT_REDIS_HOST=127.0.0.1
export LABCHAT_REDIS_PORT=16379
export LABCHAT_REDIS_PASSWORD=""
export MYSQL_PWD="$LABCHAT_MYSQL_PASSWORD"

BENCH_MYSQL_MODE="${BENCH_MYSQL_MODE:-live}"
if [[ "$BENCH_MYSQL_MODE" == memory ]]; then
    export LABCHAT_MYSQL_HOST=127.0.0.1
    export LABCHAT_MYSQL_PORT=1
elif [[ "$BENCH_MYSQL_MODE" != live ]]; then
    printf 'BENCH_MYSQL_MODE must be live or memory\n' >&2
    exit 2
fi

BENCH_CLIENTS="${BENCH_CLIENTS:-32}"
MIXED_DURATION="${MIXED_DURATION:-40}"
CHAT_DURATION="${CHAT_DURATION:-25}"
BENCH_SCHEDULE="${BENCH_SCHEDULE:-baseline:mixed current:mixed current:mixed baseline:mixed baseline:chat current:chat}"
RUN_NAME="${RUN_NAME:-$(TZ=Asia/Shanghai date +%Y%m%d-%H%M%S)}"
RUN_DIR="$ROOT/benchmarks/runs/$RUN_NAME"
mkdir -p "$RUN_DIR" "$ROOT/build/tools"
cmake -E create_symlink "$ROOT/.stage4-deps/usr/bin/redis-check-rdb" \
    "$ROOT/build/tools/redis-server"

server_pid=""
redis_pid=""
sample_pid=""
prefixes=()

mysql_query() {
    mysql -h "$LABCHAT_MYSQL_HOST" -P "$LABCHAT_MYSQL_PORT" \
        -u "$LABCHAT_MYSQL_USER" -D "$LABCHAT_MYSQL_DATABASE" -N -e "$1"
}

cleanup_fixture() {
    [[ "$BENCH_MYSQL_MODE" == memory ]] && return 0
    local prefix="$1"
    [[ "$prefix" =~ ^[a-z0-9_]+$ ]] || return 1
    local ids="(SELECT id FROM users WHERE LEFT(username, CHAR_LENGTH('$prefix'))='$prefix')"
    local rooms="(SELECT id FROM rooms WHERE owner_id IN $ids)"
    mysql_query "START TRANSACTION;
        DELETE FROM offline_messages WHERE message_id IN
            (SELECT id FROM messages WHERE sender_id IN $ids) OR user_id IN $ids;
        DELETE FROM messages WHERE sender_id IN $ids OR recipient_id IN $ids;
        DELETE FROM room_invites WHERE room_id IN $rooms OR inviter_id IN $ids OR invitee_id IN $ids;
        DELETE FROM room_members WHERE room_id IN $rooms OR user_id IN $ids;
        DELETE FROM rooms WHERE owner_id IN $ids;
        DELETE FROM friend_requests WHERE from_user_id IN $ids OR to_user_id IN $ids;
        DELETE FROM users WHERE LEFT(username, CHAR_LENGTH('$prefix'))='$prefix';
        COMMIT;" >/dev/null
}

stop_server() {
    if [[ -n "$server_pid" ]] && kill -0 "$server_pid" 2>/dev/null; then
        kill -TERM "$server_pid" 2>/dev/null || true
        for _ in {1..100}; do
            if ! kill -0 "$server_pid" 2>/dev/null; then
                break
            fi
            sleep 0.1
        done
        if kill -0 "$server_pid" 2>/dev/null; then
            kill -KILL "$server_pid" 2>/dev/null || true
        fi
        wait "$server_pid" 2>/dev/null || true
    fi
    server_pid=""
    if [[ -n "$sample_pid" ]]; then
        wait "$sample_pid" 2>/dev/null || true
        sample_pid=""
    fi
}

cleanup() {
    stop_server
    for prefix in "${prefixes[@]}"; do
        cleanup_fixture "$prefix" || printf 'cleanup failed for %s\n' "$prefix" >&2
    done
    if [[ -n "$redis_pid" ]]; then
        redis-cli -h 127.0.0.1 -p 16379 shutdown nosave >/dev/null 2>&1 || true
        wait "$redis_pid" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

"$ROOT/build/tools/redis-server" --bind 127.0.0.1 --port 16379 \
    --save "" --appendonly no --loglevel warning >"$RUN_DIR/redis.log" 2>&1 &
redis_pid=$!
for _ in {1..50}; do
    if redis-cli -h 127.0.0.1 -p 16379 ping 2>/dev/null | rg -q '^PONG$'; then
        break
    fi
    sleep 0.1
done
redis-cli -h 127.0.0.1 -p 16379 ping | rg -q '^PONG$'

read -r -a schedule <<< "$BENCH_SCHEDULE"
for index in "${!schedule[@]}"; do
    variant="${schedule[$index]%:*}"
    profile="${schedule[$index]#*:}"
    if [[ "$variant" != baseline && "$variant" != current ]] ||
       [[ "$profile" != mixed && "$profile" != chat ]]; then
        printf 'invalid schedule item: %s\n' "${schedule[$index]}" >&2
        exit 2
    fi
    duration="$MIXED_DURATION"
    [[ "$profile" == chat ]] && duration="$CHAT_DURATION"
    prefix="bm${RUN_NAME//[^0-9]/}${index}_"
    prefixes+=("$prefix")
    case "$variant" in
        baseline) binary="$ROOT/build/baseline/labchat" ;;
        current) binary="$ROOT/build/server/labchat" ;;
    esac
    name="${index}-${variant}-${profile}"
    printf 'running %s for %ss with %s clients\n' "$name" "$duration" "$BENCH_CLIENTS"
    "$binary" 19999 >"$RUN_DIR/$name.server.log" 2>&1 &
    server_pid=$!
    for _ in {1..100}; do
        if timeout 1 bash -c '</dev/tcp/127.0.0.1/19999' >/dev/null 2>&1; then
            break
        fi
        if ! kill -0 "$server_pid" 2>/dev/null; then
            tail -30 "$RUN_DIR/$name.server.log" >&2
            exit 1
        fi
        sleep 0.1
    done
    python3 benchmarks/scripts/sample_process.py --pid "$server_pid" \
        --output "$RUN_DIR/$name.process.json" &
    sample_pid=$!
    python3 benchmarks/scripts/verified_mixed.py --clients "$BENCH_CLIENTS" \
        --duration "$duration" --profile "$profile" --prefix "$prefix" \
        --output "$RUN_DIR/$name.client.json" \
        >"$RUN_DIR/$name.client.log"
    sleep 1
    stop_server
    if [[ "$BENCH_MYSQL_MODE" == live ]]; then
        mysql_query "SELECT COUNT(*) FROM messages WHERE sender_id IN
            (SELECT id FROM users WHERE LEFT(username, CHAR_LENGTH('$prefix'))='$prefix')" \
            >"$RUN_DIR/$name.mysql_messages.txt"
    else
        printf 'memory\n' >"$RUN_DIR/$name.mysql_messages.txt"
    fi
    cleanup_fixture "$prefix"
    printf '%s: ' "$name"
    python3 - "$RUN_DIR/$name.client.json" "$RUN_DIR/$name.mysql_messages.txt" <<'PY'
import json,sys
result=json.load(open(sys.argv[1]))
persisted=open(sys.argv[2]).read().strip()
print(f"completed_qps={result['qps']} completed={result['completed']} "
      f"chat_sent={sum(result['sent_chat'].values())} "
      f"chat_confirmed={sum(result['operations'].get(name, {}).get('completed', 0) for name in ('chat_direct', 'chat_room'))} "
      f"mysql_messages={persisted} dead_clients={result['dead_clients']}")
PY
done

printf 'results: %s\n' "$RUN_DIR"
