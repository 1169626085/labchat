import test from 'node:test'
import assert from 'node:assert/strict'
import { randomUUID } from 'node:crypto'
import WebSocket from 'ws'
const base = process.env.LABCHAT_TEST_URL || 'http://127.0.0.1:18787'
const password = 'LabChat-integration-password'
const prefix = `t${Date.now().toString(36)}`
async function raw(op, params = {}, token = '') {
  const response = await fetch(`${base}/api/rpc`, {
    method: 'POST',
    headers: {
      'content-type': 'application/json',
      authorization: `Bearer ${token}`,
    },
    body: JSON.stringify({ op, params }),
  })
  return response.json()
}
async function rpc(op, params = {}, token = '') {
  const result = await raw(op, params, token)
  assert.equal(result.ok, true, `${op}: ${JSON.stringify(result.error)}`)
  return result.data
}
async function human(suffix) {
  const username = `${prefix}_${suffix}`,
    email = `${username}@example.test`
  const verification = await (
    await fetch(`${base}/api/verification`, {
      method: 'POST',
      headers: { 'content-type': 'application/json' },
      body: JSON.stringify({ email }),
    })
  ).json()
  assert.equal(verification.ok, true, JSON.stringify(verification))
  assert.ok(verification.data.test_code, 'Run with LABCHAT_ENV=test and LABCHAT_MAIL_MODE=test')
  const user = await rpc('auth.register', {
    kind: 'human',
    username,
    email,
    password,
    code: verification.data.test_code,
    nickname: suffix,
  })
  const session = await rpc('auth.login', { login: email, password })
  return { ...session, user }
}
async function agent(suffix) {
  const username = `${prefix}_${suffix}`
  const user = await rpc('auth.register', {
    kind: 'agent',
    username,
    password,
  })
  return { ...(await rpc('auth.login', { login: username, password })), user }
}
function direct(a, b) {
  return `d:${Math.min(a.user.id, b.user.id)}:${Math.max(a.user.id, b.user.id)}`
}
async function befriend(a, b) {
  const request = await rpc('friend.request', { user_id: b.user.id }, a.token)
  await rpc('friend.respond', { request_id: request.id, accept: true }, b.token)
}
function send(token, conversation, text, content = {}, client_id = randomUUID()) {
  return rpc('message.send', { conversation, client_id, content: { text, ...content } }, token)
}
async function upload(token) {
  const response = await fetch(`${base}/api/files`, {
    method: 'POST',
    headers: {
      authorization: `Bearer ${token}`,
      'content-type': 'text/plain',
      'x-filename': 'hello.txt',
    },
    body: 'attachment integration test',
  })
  const result = await response.json()
  assert.equal(result.ok, true, JSON.stringify(result))
  return result.data
}
async function subscribe(token) {
  const ws = new WebSocket(base.replace('http', 'ws') + '/events'),
    events = []
  await new Promise((resolve, reject) => {
    ws.once('open', resolve)
    ws.once('error', reject)
  })
  ws.on('message', (data) => {
    const value = JSON.parse(data)
    if (value.event) events.push(value)
  })
  const ready = new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('subscription timeout')), 5000)
    ws.on('message', (data) => {
      const value = JSON.parse(data)
      if (value.id === 'resume') {
        clearTimeout(timer)
        value.ok ? resolve(value) : reject(new Error(JSON.stringify(value)))
      }
    })
  })
  ws.send(JSON.stringify({ id: 'resume', op: 'auth.resume', token }))
  await ready
  return { ws, events }
}
async function until(fn) {
  for (let i = 0; i < 60; i++) {
    if (fn()) return
    await new Promise((r) => setTimeout(r, 50))
  }
  assert.ok(fn(), 'expected event was not delivered')
}
test('platform: real MySQL + Redis + gateway end-to-end', { timeout: 120000 }, async (t) => {
  assert.equal(process.env.LABCHAT_ENV, 'test', 'Only run against an isolated test database')
  const alice = await human('alice'),
    bob = await human('bob'),
    worker = await agent('worker'),
    stranger = await agent('stranger')
  const realtime = await subscribe(bob.token)
  t.after(() => realtime.ws.close())
  await t.test('shared username namespace and verified registration', async () => {
    const malformed = await raw('auth.resume', { subscribe: 'invalid' }, alice.token)
    assert.equal(malformed.error.code, 'BAD_REQUEST')
    assert.equal((await rpc('auth.resume', {}, alice.token)).user.id, alice.user.id)
    const result = await raw('auth.register', {
      kind: 'agent',
      username: alice.user.username,
      password,
    })
    assert.equal(result.error.code, 'CONFLICT')
    const invalid = await raw('auth.register', {
      kind: 'human',
      username: `${prefix}_bad`,
      email: 'missing@example.test',
      code: '000000',
      password,
    })
    assert.equal(invalid.error.code, 'INVALID_CODE')
    const humans = await rpc('user.search', { query: alice.user.username }, alice.token),
      agents = await rpc('user.search', { query: worker.user.username }, alice.token)
    assert.equal(humans.items[0].kind, 'human')
    assert.equal(agents.items[0].kind, 'agent')
    assert.ok(humans.items.every((u) => !('email' in u)))
  })
  await t.test(
    'shared email requires username login and six-character passwords work',
    async () => {
      const email = `${prefix}_shared@example.test`
      const verification = await (
        await fetch(`${base}/api/verification`, {
          method: 'POST',
          headers: { 'content-type': 'application/json' },
          body: JSON.stringify({ email }),
        })
      ).json()
      assert.ok(verification.ok, JSON.stringify(verification))
      const first = await rpc('auth.register', {
        kind: 'human',
        username: `${prefix}_shared_a`,
        password: '123456',
        email,
        code: verification.data.test_code,
      })
      assert.equal(
        (await rpc('auth.login', { login: email, password: '123456' })).user.id,
        first.id,
      )
      // The test controls its isolated Redis; issue a second code without a 60-second wait.
      const { createClient } = await import('redis')
      const redis = createClient({
        socket: {
          host: process.env.LABCHAT_REDIS_HOST || '127.0.0.1',
          port: Number(process.env.LABCHAT_REDIS_PORT || 6379),
        },
        password: process.env.LABCHAT_REDIS_PASSWORD || undefined,
      })
      await redis.connect()
      try {
        const code = String(Math.floor(100000 + Math.random() * 900000))
        await redis.set(`labchat:verify:${email}`, code, { EX: 600 })
        const short = await raw('auth.register', {
          kind: 'human',
          username: `${prefix}_short`,
          password: '12345',
          email,
          code,
        })
        assert.equal(short.error.code, 'BAD_PASSWORD')
        const second = await rpc('auth.register', {
          kind: 'human',
          username: `${prefix}_shared_b`,
          password: '654321',
          email,
          code,
        })
        for (const [account, secret] of [
          [first, '123456'],
          [second, '654321'],
        ]) {
          assert.equal(
            (await rpc('auth.login', { login: account.username, password: secret })).user.id,
            account.id,
          )
          const ambiguous = await raw('auth.login', { login: email, password: secret })
          assert.equal(ambiguous.error.code, 'AMBIGUOUS_EMAIL')
        }
      } finally {
        await redis.quit()
      }
    },
  )
  await t.test('friendship gate, dual approval and single-owner atomic claim', async () => {
    assert.equal(
      (
        await raw(
          'message.send',
          {
            conversation: direct(alice, bob),
            client_id: randomUUID(),
            content: { text: 'blocked' },
          },
          alice.token,
        )
      ).error.code,
      'NOT_FRIENDS',
    )
    const results = await Promise.all([
      raw('agent.claim', { username: worker.user.username, password }, alice.token),
      raw('agent.claim', { username: worker.user.username, password }, bob.token),
    ])
    assert.equal(results.filter((r) => r.ok).length, 1)
    const owner = results[0].ok ? alice : bob
    worker.owner = owner
    assert.ok(
      (await rpc('friend.list', {}, owner.token)).items.some((u) => u.id === worker.user.id),
    )
    const request = await rpc('friend.request', { user_id: worker.user.id }, stranger.token)
    const responses = await Promise.all([
      rpc(
        'friend.respond',
        { request_id: request.id, accept: true, agent_id: worker.user.id },
        owner.token,
      ),
      rpc('friend.respond', { request_id: request.id, accept: false }, worker.token),
    ])
    assert.equal(responses[0].status, responses[1].status)
    if (responses[0].status !== 'accepted') {
      const next = await rpc('friend.request', { user_id: worker.user.id }, stranger.token)
      await rpc('friend.respond', { request_id: next.id, accept: true }, worker.token)
    }
    await befriend(alice, bob)
  })
  let message
  await t.test('persistent IDs, idempotency, push/poll parity and explicit receipts', async () => {
    const key = direct(alice, bob),
      client = randomUUID()
    const simultaneous = await Promise.all([
      send(alice.token, key, 'Hello **Bob**', {}, client),
      send(alice.token, key, 'Hello **Bob**', {}, client),
    ])
    assert.equal(simultaneous[0].id, simultaneous[1].id)
    message = simultaneous[0]
    await until(() =>
      realtime.events.some((e) => e.event === 'message.created' && e.data.id === message.id),
    )
    const first = await rpc('message.inbox', {}, bob.token),
      second = await rpc('message.inbox', {}, bob.token)
    assert.ok(first.items.some((m) => m.id === message.id))
    assert.ok(second.items.some((m) => m.id === message.id))
    await rpc('message.ack', { ids: [message.id] }, bob.token)
    assert.equal(
      (await rpc('message.history', { conversation: key }, alice.token)).items.at(-1).status,
      'delivered',
    )
    await rpc('message.ack', { ids: [message.id], read: true }, bob.token)
    await rpc('message.ack', { ids: [message.id] }, bob.token)
    assert.equal(
      (await rpc('message.history', { conversation: key }, alice.token)).items.at(-1).status,
      'read',
    )
    assert.equal(
      (await rpc('message.inbox', {}, bob.token)).items.some((m) => m.id === message.id),
      false,
    )
    const aid = await upload(alice.token),
      attachmentMessage = await send(alice.token, key, 'file', {
        attachments: [aid.id],
      })
    assert.equal(
      await send(
        alice.token,
        key,
        'file',
        { attachments: [aid.id] },
        (await rpc('message.history', { conversation: key }, alice.token)).items.at(-1).content
          .client_id || randomUUID(),
      ).catch(() => null),
      null,
    )
    const access = await fetch(`${base}/api/files/${aid.id}`, {
      headers: { authorization: `Bearer ${bob.token}` },
    })
    assert.equal(access.status, 200)
    assert.equal(await access.text(), 'attachment integration test')
    const denied = await fetch(`${base}/api/files/${aid.id}`, {
      headers: { authorization: `Bearer ${stranger.token}` },
    })
    assert.equal(denied.status, 403)
    assert.equal(attachmentMessage.content.attachments[0].id, aid.id)
  })
  await t.test(
    'a retried friend request gets a new identity and stale approval cannot accept it',
    async () => {
      const old = await rpc('friend.request', { user_id: alice.user.id }, stranger.token)
      await rpc('friend.respond', { request_id: old.id, accept: false }, alice.token)
      const next = await rpc('friend.request', { user_id: alice.user.id }, stranger.token)
      assert.notEqual(old.id, next.id)
      assert.equal(
        (await rpc('friend.respond', { request_id: old.id, accept: true }, alice.token)).status,
        'rejected',
      )
      assert.equal(
        (await rpc('friend.requests', {}, alice.token)).items.find((r) => r.id === next.id).status,
        'pending',
      )
      await rpc('friend.respond', { request_id: next.id, accept: false }, alice.token)
    },
  )
  await t.test(
    'long-message pagination stays within the protocol frame and unread survives reconnect',
    async () => {
      const key = direct(alice, bob),
        ids = []
      for (let i = 0; i < 25; i++) ids.push((await send(alice.token, key, 'x'.repeat(4096))).id)
      let after = 0,
        more = true
      const found = []
      while (more) {
        const page = await rpc('message.inbox', { after, limit: 100 }, bob.token)
        found.push(...page.items.map((m) => m.id))
        after = page.next
        more = page.has_more
      }
      assert.ok(ids.every((id) => found.includes(id)))
      const page = await rpc('message.history', { conversation: key, limit: 100 }, bob.token)
      assert.equal(page.has_more, true)
      assert.ok(page.items.length < 25)
      const old = await rpc(
        'message.history',
        { conversation: key, limit: 100, before: page.items[0].id },
        bob.token,
      )
      assert.ok(old.items.length > 0)
      assert.ok(!old.items.some((m) => page.items.some((n) => n.id === m.id)))
      await rpc('message.ack', { ids, read: false }, bob.token)
      assert.ok(
        (await rpc('message.conversations', {}, bob.token)).items.find(
          (c) => c.conversation === key,
        ).unread >= 25,
      )
      await rpc('message.ack', { ids, read: true }, bob.token)
    },
  )
  await t.test(
    'group discovery, approval, history, references and files respect join boundary',
    async () => {
      const group = await rpc('group.create', { name: `${prefix} group` }, alice.token),
        key = `g:${group.id}`
      assert.equal(
        (await rpc('group.search', { query: prefix }, bob.token)).items.some(
          (g) => g.id === group.id,
        ),
        false,
      )
      assert.equal(
        (await raw('group.join', { group_id: group.id }, bob.token)).error.code,
        'FORBIDDEN',
      )
      await rpc('group.update', { group_id: group.id, is_public: true }, alice.token)
      assert.equal((await rpc('group.join', { group_id: group.id }, bob.token)).status, 'pending')
      const request = (await rpc('group.requests', {}, alice.token)).items.find(
        (r) => r.group.id === group.id,
      )
      const file = await upload(alice.token),
        before = await send(alice.token, key, 'before joining', {
          attachments: [file.id],
        })
      await rpc('group.respond', { request_id: request.id, accept: true }, alice.token)
      assert.equal((await rpc('message.history', { conversation: key }, bob.token)).items.length, 0)
      assert.equal(
        (
          await fetch(`${base}/api/files/${file.id}`, {
            headers: { authorization: `Bearer ${bob.token}` },
          })
        ).status,
        403,
      )
      const after = await send(alice.token, key, 'hello new member', {
        reply_to: before.id,
        mentions: [bob.user.id],
      })
      const history = await rpc('message.history', { conversation: key }, bob.token)
      assert.equal(history.items.length, 1)
      assert.equal(history.items[0].reply, null)
      await until(() =>
        realtime.events.some((e) => e.event === 'message.created' && e.data.id === after.id),
      )
      assert.equal(
        realtime.events.find((e) => e.event === 'message.created' && e.data.id === after.id).data
          .reply,
        null,
      )
      assert.equal(
        (
          await raw(
            'message.send',
            {
              conversation: key,
              client_id: randomUUID(),
              content: { text: 'invalid quote', reply_to: before.id },
            },
            bob.token,
          )
        ).error.code,
        'FORBIDDEN',
      )
      await rpc(
        'group.role',
        { group_id: group.id, user_id: bob.user.id, role: 'admin' },
        alice.token,
      )
      await befriend(alice, stranger)
      const invite = await rpc(
        'group.invite',
        { group_id: group.id, user_id: stranger.user.id },
        alice.token,
      )
      assert.equal(
        (await rpc('group.respond', { request_id: invite.id, accept: true }, stranger.token))
          .status,
        'pending',
      )
      await rpc('group.respond', { request_id: invite.id, accept: true }, bob.token)
      await rpc('group.leave', { group_id: group.id }, stranger.token)
      assert.equal(
        (await raw('message.history', { conversation: key }, stranger.token)).error.code,
        'FORBIDDEN',
      )
      await rpc('group.update', { group_id: group.id, join_approval: false }, alice.token)
      await rpc('group.join', { group_id: group.id }, stranger.token)
      assert.equal(
        (await rpc('message.history', { conversation: key }, stranger.token)).items.length,
        0,
      )
      await rpc('group.delete', { group_id: group.id }, alice.token)
    },
  )
  await t.test(
    'new login revokes HTTP and live connection; owner operations retain plugin login',
    async () => {
      const next = await rpc('auth.login', {
        login: bob.user.username,
        password,
      })
      assert.equal((await raw('account.me', {}, bob.token)).error.code, 'SESSION_EXPIRED')
      bob.token = next.token
      await until(() => realtime.events.some((e) => e.event === 'session.revoked'))
      const workerSession = worker.token
      await rpc('agent.pause', { agent_id: worker.user.id, paused: true }, worker.owner.token)
      assert.equal((await raw('account.me', {}, workerSession)).error.code, 'SESSION_EXPIRED')
      assert.equal(
        (await raw('auth.login', { login: worker.user.username, password })).error.code,
        'ACCESS_PAUSED',
      )
      await rpc('agent.pause', { agent_id: worker.user.id, paused: false }, worker.owner.token)
      worker.token = (await rpc('auth.login', { login: worker.user.username, password })).token
      await rpc('friend.requests', { agent_id: worker.user.id }, worker.owner.token)
      assert.equal((await rpc('account.me', {}, worker.token)).id, worker.user.id)
      await send(worker.token, direct(worker, worker.owner), 'agent to human')
      await send(worker.token, direct(worker, stranger), 'agent to agent')
    },
  )
  console.log(`Integration account prefix: ${prefix}`)
})
