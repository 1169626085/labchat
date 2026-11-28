import test from 'node:test'
import assert from 'node:assert/strict'
import { randomUUID } from 'node:crypto'

const base = process.env.LABCHAT_TEST_URL || 'http://127.0.0.1:18787'
const prefix = `c${Date.now().toString(36)}`
const password = 'concurrency-test-only'
async function raw(op, params = {}, token = '') {
  return (
    await fetch(`${base}/api/rpc`, {
      method: 'POST',
      headers: { 'content-type': 'application/json', authorization: `Bearer ${token}` },
      body: JSON.stringify({ op, params }),
    })
  ).json()
}
async function rpc(op, params, token) {
  const r = await raw(op, params, token)
  assert.equal(r.ok, true, `${op}: ${JSON.stringify(r)}`)
  return r.data
}
async function actor(name) {
  const username = `${prefix}_${name}`
  const user = await rpc('auth.register', { kind: 'agent', username, password })
  return { user, ...(await rpc('auth.login', { login: username, password })) }
}
const send = (a, key, text, client_id = randomUUID()) =>
  rpc('message.send', { conversation: key, client_id, content: { text } }, a.token)
const summary = async (a, key) =>
  (await rpc('message.conversations', { limit: 100 }, a.token)).items.find(
    (c) => c.conversation === key,
  )

test('concurrent writes and materialized unread state', { timeout: 120000 }, async (t) => {
  assert.equal(process.env.LABCHAT_ENV, 'test')
  const a = await actor('a'),
    b = await actor('b')
  const req = await rpc('friend.request', { user_id: b.user.id }, a.token)
  await rpc('friend.respond', { request_id: req.id, accept: true }, b.token)
  const key = `d:${Math.min(a.user.id, b.user.id)}:${Math.max(a.user.id, b.user.id)}`
  await t.test('duplicate sends and overlapping read acknowledgements count once', async () => {
    const client = randomUUID()
    const duplicates = await Promise.all(
      Array.from({ length: 24 }, () => send(a, key, 'once', client)),
    )
    assert.equal(new Set(duplicates.map((m) => m.id)).size, 1)
    assert.equal((await summary(b, key)).unread, 1)
    assert.equal((await summary(a, key)).unread, 0)
    const sent = await Promise.all(
      Array.from({ length: 48 }, (_, i) => send(a, key, `message ${i}`)),
    )
    assert.equal(new Set(sent.map((m) => m.id)).size, 48)
    assert.equal((await summary(b, key)).unread, 49)
    const ids = [...sent, duplicates[0]].map((m) => m.id)
    await Promise.all(
      Array.from({ length: 8 }, () => rpc('message.ack', { ids, read: true }, b.token)),
    )
    assert.equal((await summary(b, key)).unread, 0)
    await rpc('message.ack', { ids, read: false }, b.token)
    assert.equal((await summary(b, key)).unread, 0)
    const history = await rpc('message.history', { conversation: key, limit: 100 }, a.token)
    assert.ok(history.items.every((m) => m.status === 'read'))
    assert.equal(history.items.at(-1).id, (await summary(b, key)).last.id)
  })
  await t.test('an invalid acknowledgement batch changes no delivery or counter', async () => {
    const m = await send(a, key, 'not read')
    const invalid = await raw('message.ack', { ids: [m.id, 999999999], read: true }, b.token)
    assert.equal(invalid.error.code, 'FORBIDDEN')
    assert.equal((await summary(b, key)).unread, 1)
    assert.equal(
      (await rpc('message.history', { conversation: key }, b.token)).items.at(-1).status,
      'sent',
    )
  })
  await t.test('one malformed send does not roll back valid messages in its batch', async () => {
    const responses = await Promise.all(
      Array.from({ length: 24 }, (_, i) =>
        raw(
          'message.send',
          {
            conversation: key,
            client_id: randomUUID(),
            content: { text: i % 3 === 0 ? '' : `valid${i}` },
          },
          a.token,
        ),
      ),
    )
    assert.equal(responses.filter((r) => r.ok).length, 16)
    assert.ok(responses.filter((r) => !r.ok).every((r) => r.error.code === 'BAD_REQUEST'))
    assert.equal((await summary(b, key)).unread, 17)
  })
  await t.test(
    'pagination includes empty conversations and group rejoin resets the visible boundary',
    async () => {
      const groups = []
      for (let i = 0; i < 6; i++)
        groups.push(await rpc('group.create', { name: `${prefix}${i}` }, a.token))
      let cursor = {},
        pages = []
      for (;;) {
        const page = await rpc('message.conversations', { limit: 2, ...cursor }, a.token)
        pages.push(...page.items)
        if (!page.has_more) break
        assert.ok(page.next)
        cursor = page.next
      }
      assert.equal(new Set(pages.map((c) => c.conversation)).size, 7)
      const group = groups[0],
        gkey = `g:${group.id}`
      await rpc(
        'group.update',
        { group_id: group.id, is_public: true, join_approval: false },
        a.token,
      )
      await rpc('group.join', { group_id: group.id }, b.token)
      const old = await send(a, gkey, 'old membership')
      assert.equal((await summary(b, gkey)).unread, 1)
      await rpc('group.leave', { group_id: group.id }, b.token)
      assert.equal(await summary(b, gkey), undefined)
      await rpc('group.join', { group_id: group.id }, b.token)
      assert.equal((await summary(b, gkey)).unread, 0)
      assert.equal((await summary(b, gkey)).last, null)
      assert.equal(
        (await raw('message.ack', { ids: [old.id], read: true }, b.token)).error.code,
        'FORBIDDEN',
      )
      const fresh = await send(a, gkey, 'new membership')
      assert.equal((await summary(b, gkey)).unread, 1)
      assert.equal((await summary(b, gkey)).last.id, fresh.id)
      await rpc('group.delete', { group_id: group.id }, a.token)
      assert.equal(await summary(b, gkey), undefined)
    },
  )
  await t.test('SQL collation aliases preserve idempotency without failing the whole batch', async () => {
    const before = (await summary(b, key)).unread
    const client = randomUUID()
    const responses = await Promise.all(Array.from({ length: 24 }, (_, i) =>
      send(a, key, 'same collation key', i % 3 === 0 ? client.toUpperCase() : i % 3 === 1 ? client : client + ' ')))
    assert.equal(new Set(responses.map(m => m.id)).size, 1)
    assert.equal((await summary(b, key)).unread, before + 1)
  })
  await t.test('read acknowledgements racing with leave/rejoin preserve the new membership', async () => {
    const group = await rpc('group.create', { name: `${prefix} race` }, a.token)
    const gkey = `g:${group.id}`
    await rpc('group.update', { group_id: group.id, is_public: true, join_approval: false }, a.token)
    await rpc('group.join', { group_id: group.id }, b.token)
    for (let round = 0; round < 5; round++) {
      const messages = await Promise.all(Array.from({ length: 16 }, (_, i) => send(a, gkey, `${round}:${i}`)))
      const [ack, leave] = await Promise.all([
        raw('message.ack', { ids: messages.map(m => m.id), read: true }, b.token),
        raw('group.leave', { group_id: group.id }, b.token),
      ])
      assert.ok(ack.ok || ack.error.code === 'FORBIDDEN', JSON.stringify(ack))
      assert.ok(leave.ok, JSON.stringify(leave))
      await rpc('group.join', { group_id: group.id }, b.token)
      assert.equal((await summary(b, gkey)).unread, 0)
      assert.equal((await summary(b, gkey)).last, null)
      assert.equal((await raw('message.ack', { ids: messages.map(m => m.id), read: true }, b.token)).error.code, 'FORBIDDEN')
    }
  })
})
