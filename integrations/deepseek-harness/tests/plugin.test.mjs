import test from "node:test";
import assert from "node:assert/strict";
import { randomUUID } from "node:crypto";
import { mkdtemp, rm, readFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import path from "node:path";
import { defineTool } from "@deepseek-ai/dsh-tools";
import { createUserMessage } from "@deepseek-ai/dsh-llm";
import { install } from "../src/adapter.mjs";

const base = process.env.LABCHAT_TEST_URL || "http://127.0.0.1:18787";
async function call(op, params = {}, token = "") {
  const result = await (
    await fetch(`${base}/api/rpc`, {
      method: "POST",
      headers: {
        "content-type": "application/json",
        authorization: `Bearer ${token}`,
      },
      body: JSON.stringify({ op, params }),
    })
  ).json();
  assert.ok(result.ok, JSON.stringify(result));
  return result.data;
}
async function until(fn) {
  for (let i = 0; i < 100; i++) {
    if (fn()) return;
    await new Promise((r) => setTimeout(r, 50));
  }
  assert.ok(fn(), "Expected Harness input was not delivered");
}

test(
  "Harness native tool factories + real platform: wake rules, durable inbox, retry and session loss",
  { timeout: 30000 },
  async (t) => {
    assert.equal(process.env.LABCHAT_ENV, "test");
    const prefix = `hp${Date.now().toString(36)}`,
      password = "Harness-test-password";
    const worker = await call("auth.register", {
      kind: "agent",
      username: `${prefix}_worker`,
      password,
    });
    const peer = await call("auth.register", {
      kind: "agent",
      username: `${prefix}_peer`,
      password,
    });
    const peerSession = await call("auth.login", {
      login: peer.username,
      password,
    });
    const directory = await mkdtemp(path.join(tmpdir(), "labchat-plugin-"));
    t.after(() => rm(directory, { recursive: true, force: true }));
    process.env.LABCHAT_AGENT_USERNAME = worker.username;
    process.env.LABCHAT_AGENT_PASSWORD = password;
    const inputs = [],
      errors = [],
      tools = new Map(),
      disposers = [];
    // Harness Agent boundary fixture; native defineTool/createUserMessage execute unchanged.
    const agent = {
      session: {},
      inbox: { nextTurn: [], nextStep: [] },
      send(message, target, wakeup) {
        inputs.push({ message, wakeup });
        this.inbox[target === "next-turn" ? "nextTurn" : "nextStep"].push(
          message,
        );
      },
    };
    let flushAllowed = true;
    const ctx = {
      tools: {
        register(tool) {
          tools.set(tool.name, tool);
        },
      },
      agents: {
        get() {
          return agent;
        },
      },
      sessions: {
        async flush() {
          return flushAllowed;
        },
      },
      effect(fn) {
        disposers.push(fn());
      },
      logger: {
        warn(message) {
          errors.push(message);
        },
      },
    };
    const stateFile = path.join(directory, "inbox.json");
    const client = install(
      ctx,
      { baseUrl: base, sessionId: "contract-session", stateFile },
      { defineTool, createUserMessage },
    );
    t.after(() => client.stop());
    await until(() => client.user && client.token);
    const request = await call(
      "friend.request",
      { user_id: worker.id },
      peerSession.token,
    );
    const toolCall = (operation, params) =>
      tools
        .get("labchat_call")
        .execute({ operation, params_json: JSON.stringify(params) }, {});
    await toolCall("friend.respond", { request_id: request.id, accept: true });
    const key = `d:${Math.min(worker.id, peer.id)}:${Math.max(worker.id, peer.id)}`;
    const send = (conversation, text, content = {}) =>
      call(
        "message.send",
        {
          conversation,
          client_id: randomUUID(),
          content: { text, ...content },
        },
        peerSession.token,
      );
    const direct = await send(key, "私聊触发");
    await until(() =>
      inputs.some((i) => i.message.id.endsWith(`:${direct.id}`)),
    );
    assert.equal(inputs.at(-1).wakeup, true);
    await client.poll();
    await client.poll();
    assert.equal(inputs.length, 1);
    const group = await call(
      "group.create",
      { name: "Harness integration" },
      peerSession.token,
    );
    await call(
      "group.update",
      {
        group_id: group.id,
        name: group.name,
        is_public: true,
        join_approval: false,
        invite_approval: false,
      },
      peerSession.token,
    );
    await toolCall("group.join", { group_id: group.id });
    const g = `g:${group.id}`;
    const ordinary = await send(g, "普通群聊保存上下文");
    await until(() =>
      inputs.some((i) => i.message.id.endsWith(`:${ordinary.id}`)),
    );
    assert.equal(inputs.at(-1).wakeup, false);
    const mention = await send(g, "@ 智能体", { mentions: [worker.id] });
    await until(() =>
      inputs.some((i) => i.message.id.endsWith(`:${mention.id}`)),
    );
    assert.equal(inputs.at(-1).wakeup, true);
    const outgoing = JSON.parse(
      await tools
        .get("labchat_send")
        .execute(
          { conversation: g, text: "来自原生工具", client_id: randomUUID() },
          {},
        ),
    );
    const quoted = await send(g, "引用智能体", { reply_to: outgoing.id });
    await until(() =>
      inputs.some((i) => i.message.id.endsWith(`:${quoted.id}`)),
    );
    assert.equal(inputs.at(-1).wakeup, true);
    flushAllowed = false;
    const pending = await send(key, "先持久化再确认已读");
    await until(() => errors.some((e) => e.includes("持久保存")));
    const durable = JSON.parse(await readFile(stateFile, "utf8"));
    assert.ok(durable.pending[pending.id]);
    assert.ok(!durable.handled[pending.id]);
    flushAllowed = true;
    await client.poll();
    assert.equal(
      inputs.filter((i) => i.message.id.endsWith(`:${pending.id}`)).length,
      1,
    );
    const history = await call(
      "message.history",
      { conversation: key },
      peerSession.token,
    );
    assert.equal(history.items.find((m) => m.id === pending.id).status, "read");
    await call("auth.login", { login: worker.username, password });
    await until(() => client.blocked);
    assert.equal(client.blocked, true);
    await client.stop();
  },
);
