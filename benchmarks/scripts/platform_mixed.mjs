// Run only against an isolated test database; includes setup writes.
import { randomUUID } from "node:crypto";
import { writeFile, readFile } from "node:fs/promises";
import { performance } from "node:perf_hooks";
import assert from "node:assert/strict";

assert.equal(
  process.env.LABCHAT_ENV,
  "test",
  "Use an isolated test environment",
);
const base = process.env.LABCHAT_TEST_URL || "http://127.0.0.1:18787";
const duration = Number(process.env.LABCHAT_BENCH_SECONDS || 10);
const concurrency = Number(process.env.LABCHAT_BENCH_CONCURRENCY || 8);
const prefix = `bm${Date.now().toString(36)}`,
  password = "Benchmark-test-password";
const metrics = {},
  failures = {},
  actors = [];
let requests = 0;
async function rpc(op, params = {}, token = "", measure = false) {
  const start = performance.now();
  try {
    const result = await (
      await fetch(`${base}/api/rpc`, {
        method: "POST",
        headers: {
          "content-type": "application/json",
          authorization: `Bearer ${token}`,
        },
        signal: AbortSignal.timeout(20000),
        body: JSON.stringify({ op, params }),
      })
    ).json();
    if (!result.ok) throw new Error(result.error.code);
    if (measure) (metrics[op] ||= []).push(performance.now() - start);
    return result.data;
  } catch (error) {
    if (measure) failures[error.message] = (failures[error.message] || 0) + 1;
    throw error;
  } finally {
    if (measure) requests++;
  }
}
for (let i = 0; i < 4; i++) {
  const username = `${prefix}_${i}`,
    email = `${username}@example.test`;
  let params = { kind: "agent", username, password };
  if (i < 2) {
    const verification = await (
      await fetch(`${base}/api/verification`, {
        method: "POST",
        headers: { "content-type": "application/json" },
        body: JSON.stringify({ email }),
      })
    ).json();
    assert.ok(verification.data?.test_code, JSON.stringify(verification));
    params = {
      ...params,
      kind: "human",
      email,
      code: verification.data.test_code,
    };
  }
  await rpc("auth.register", params);
  actors.push(await rpc("auth.login", { login: username, password }));
}
for (let i = 0; i < 4; i++)
  for (let j = i + 1; j < 4; j++) {
    const request = await rpc(
      "friend.request",
      { user_id: actors[j].user.id },
      actors[i].token,
    );
    await rpc(
      "friend.respond",
      { request_id: request.id, accept: true },
      actors[j].token,
    );
  }
const group = await rpc(
  "group.create",
  { name: "Mixed business benchmark" },
  actors[0].token,
);
await rpc(
  "group.update",
  {
    group_id: group.id,
    is_public: true,
    join_approval: false,
    invite_approval: false,
  },
  actors[0].token,
);
for (const actor of actors.slice(1))
  await rpc("group.join", { group_id: group.id }, actor.token);
const processIds = JSON.parse(process.env.LABCHAT_BENCH_PIDS || "{}");
async function cpuSnapshot() {
  const result = {};
  for (const [name, pid] of Object.entries(processIds)) {
    try {
      const f = (await readFile(`/proc/${pid}/stat`, "utf8"))
        .split(") ")[1]
        .split(" ");
      result[name] = Number(f[11]) + Number(f[12]);
    } catch {}
  }
  return result;
}
const cpuBefore = await cpuSnapshot(),
  started = performance.now(),
  deadline = started + duration * 1000;
await Promise.all(
  Array.from({ length: concurrency }, async (_, worker) => {
    let iteration = worker;
    while (performance.now() < deadline) {
      const actor = actors[worker % 4],
        other = actors[(worker + 1) % 4],
        key = `d:${Math.min(actor.user.id, other.user.id)}:${Math.max(actor.user.id, other.user.id)}`;
      try {
        switch (iteration++ % 10) {
          case 0:
          case 1:
            await rpc(
              "message.send",
              {
                conversation: key,
                client_id: randomUUID(),
                content: { text: "Mixed private message: human / agent" },
              },
              actor.token,
              true,
            );
            break;
          case 2:
          case 3:
            await rpc(
              "message.send",
              {
                conversation: `g:${group.id}`,
                client_id: randomUUID(),
                content: {
                  text: "Mixed group message, persisted then delivered",
                },
              },
              actor.token,
              true,
            );
            break;
          case 4:
          case 5:
            await rpc(
              "message.history",
              {
                conversation: iteration % 2 ? key : `g:${group.id}`,
                limit: 10,
              },
              actor.token,
              true,
            );
            break;
          case 6:
            await rpc("friend.list", {}, actor.token, true);
            break;
          case 7:
            await rpc(
              "user.search",
              { query: other.user.username },
              actor.token,
              true,
            );
            break;
          case 8:
            await rpc("group.list", {}, actor.token, true);
            break;
          case 9: {
            const inbox = await rpc(
              "message.inbox",
              { limit: 20 },
              actor.token,
              true,
            );
            if (inbox.items.length)
              await rpc(
                "message.ack",
                { ids: inbox.items.map((m) => m.id), read: true },
                actor.token,
                true,
              );
            break;
          }
        }
      } catch {
        /* Errors are counted and reported. */
      }
    }
  }),
);
const elapsed = (performance.now() - started) / 1000,
  cpuAfter = await cpuSnapshot();
function stats(values) {
  const sorted = [...values].sort((a, b) => a - b);
  return {
    count: values.length,
    p50_ms: Number(sorted[Math.floor(sorted.length * 0.5)].toFixed(2)),
    p95_ms: Number(sorted[Math.floor(sorted.length * 0.95)].toFixed(2)),
    mean_ms: Number(
      (values.reduce((a, b) => a + b, 0) / values.length).toFixed(2),
    ),
  };
}
const all = Object.values(metrics).flat(),
  result = {
    version: 2,
    base,
    concurrency,
    elapsed_seconds: elapsed,
    completed_requests: requests,
    successful_requests: all.length,
    failed_requests: requests - all.length,
    qps: Number((all.length / elapsed).toFixed(2)),
    latency: stats(all),
    operations: Object.fromEntries(
      Object.entries(metrics).map(([op, values]) => [op, stats(values)]),
    ),
    errors: failures,
    cpu_cores: Object.fromEntries(
      Object.keys(cpuBefore).map((name) => [
        name,
        Number(
          (
            (cpuAfter[name] - cpuBefore[name]) /
            Number(process.env.LABCHAT_CPU_HZ || 100) /
            elapsed
          ).toFixed(3),
        ),
      ]),
    ),
    account_prefix: prefix,
  };
console.log(JSON.stringify(result, null, 2));
if (process.env.LABCHAT_BENCH_OUTPUT)
  await writeFile(
    process.env.LABCHAT_BENCH_OUTPUT,
    JSON.stringify(result, null, 2) + "\n",
  );
assert.equal(result.failed_requests, 0);
