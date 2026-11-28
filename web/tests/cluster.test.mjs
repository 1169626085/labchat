import test from 'node:test'
import assert from 'node:assert/strict'
import { randomUUID } from 'node:crypto'
import WebSocket from 'ws'
import { writeFile } from 'node:fs/promises'

const first = process.env.LABCHAT_TEST_URL,
  second = process.env.LABCHAT_TEST_URL_2
async function raw(base, op, params = {}, token = '') {
  return (
    await fetch(`${base}/api/rpc`, {
      method: 'POST',
      headers: { 'content-type': 'application/json', authorization: `Bearer ${token}` },
      body: JSON.stringify({ op, params }),
    })
  ).json()
}
async function rpc(base, op, params, token) {
  const r = await raw(base, op, params, token)
  assert.ok(r.ok, JSON.stringify(r))
  return r.data
}
async function actor(base, name) {
  const username = `cluster_${Date.now().toString(36)}_${name}`,
    password = 'cluster-test-only'
  await rpc(base, 'auth.register', { kind: 'agent', username, password })
  return { ...(await rpc(base, 'auth.login', { login: username, password })), username, password }
}
async function subscribe(base, token) {
  const ws = new WebSocket(base.replace('http', 'ws') + '/events'),
    events = []
  await new Promise((resolve, reject) => {
    ws.once('open', resolve)
    ws.once('error', reject)
  })
  ws.on('message', (data) => events.push(JSON.parse(data)))
  ws.send(JSON.stringify({ id: 'resume', op: 'auth.resume', token }))
  await until(() => events.some((e) => e.id === 'resume' && e.ok))
  return { ws, events }
}
async function until(fn) {
  for (let i = 0; i < 100; i++) {
    if (fn()) return
    await new Promise((r) => setTimeout(r, 30))
  }
  assert.ok(fn(), 'cross-instance event did not arrive')
}
test(
  'two C++ instances share sessions, idempotency, unread state and live delivery',
  { skip: !second, timeout: 60000 },
  async (t) => {
    assert.equal(process.env.LABCHAT_ENV, 'test')
    const a = await actor(first, 'a'),
      b = await actor(second, 'b')
    assert.equal((await rpc(second, 'auth.resume', {}, a.token)).user.id, a.user.id)
    assert.equal((await rpc(first, 'auth.resume', {}, b.token)).user.id, b.user.id)
    const request = await rpc(first, 'friend.request', { user_id: b.user.id }, a.token)
    await rpc(second, 'friend.respond', { request_id: request.id, accept: true }, b.token)
    const as = await subscribe(first, a.token),
      bs = await subscribe(second, b.token)
    t.after(() => {
      as.ws.terminate()
      bs.ws.terminate()
    })
    const key = `d:${Math.min(a.user.id, b.user.id)}:${Math.max(a.user.id, b.user.id)}`
    const client = randomUUID()
    const sends = await Promise.all(
      Array.from({ length: 16 }, (_, i) =>
        rpc(
          i % 2 ? first : second,
          'message.send',
          { conversation: key, client_id: client, content: { text: 'one durable message' } },
          a.token,
        ),
      ),
    )
    assert.equal(new Set(sends.map((m) => m.id)).size, 1)
    await until(() =>
      bs.events.some((e) => e.event === 'message.created' && e.data.id === sends[0].id),
    )
    assert.equal(
      bs.events.filter((e) => e.event === 'message.created' && e.data.id === sends[0].id).length,
      1,
    )
    assert.equal(
      (await rpc(second, 'message.conversations', {}, b.token)).items.find(
        (c) => c.conversation === key,
      ).unread,
      1,
    )
    await Promise.all(
      [first, second].map((base) =>
        rpc(base, 'message.ack', { ids: [sends[0].id], read: true }, b.token),
      ),
    )
    assert.equal(
      (await rpc(first, 'message.conversations', {}, b.token)).items.find(
        (c) => c.conversation === key,
      ).unread,
      0,
    )
    await until(() =>
      as.events.some((e) => e.event === 'message.receipt' && e.data.status === 'read'),
    )
    const replacement = await rpc(first, 'auth.login', { login: b.username, password: b.password })
    await until(() => bs.ws.readyState === WebSocket.CLOSED)
    assert.equal((await raw(second, 'auth.resume', {}, b.token)).error.code, 'SESSION_EXPIRED')
    assert.equal((await rpc(second, 'auth.resume', {}, replacement.token)).user.id, b.user.id)
    await rpc(second, 'auth.logout', {}, replacement.token)
    assert.equal(
      (await raw(first, 'auth.resume', {}, replacement.token)).error.code,
      'SESSION_EXPIRED',
    )
    // Hashing runs long enough to reliably fill the deliberately small second
    // instance's admission limit. Duplicate registration creates no new account.
    const overload = await Promise.all(
      Array.from({ length: 256 }, () =>
        raw(second, 'auth.register', { kind: 'agent', username: a.username, password: a.password }),
      ),
    )
    assert.ok(
      overload.some((r) => !r.ok && r.error.code === 'BUSY'),
      'bounded C++ admission rejects overload',
    )
    assert.ok(overload.every((r) => !r.ok && ['BUSY', 'CONFLICT'].includes(r.error.code)))
    assert.equal((await rpc(second, 'account.me', {}, a.token)).id, a.user.id)
    if (process.env.LABCHAT_CLUSTER_SESSION_FILE)
      await writeFile(
        process.env.LABCHAT_CLUSTER_SESSION_FILE,
        JSON.stringify({ token: a.token, id: a.user.id }),
        { mode: 0o600 },
      )
  },
)
