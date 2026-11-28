import test from 'node:test'
import assert from 'node:assert/strict'
import { randomUUID } from 'node:crypto'
import { stat, writeFile, unlink } from 'node:fs/promises'
import { execFileSync } from 'node:child_process'
import path from 'node:path'
import sharp from 'sharp'
import { Upstream } from '../gateway/transport/tcp.mjs'

const base = process.env.LABCHAT_TEST_URL || 'http://127.0.0.1:18787'
const prefix = `av${Date.now().toString(36)}`
async function raw(op, params = {}, token = '') {
  return (
    await fetch(`${base}/api/rpc`, {
      method: 'POST',
      headers: { 'content-type': 'application/json', authorization: `Bearer ${token}` },
      body: JSON.stringify({ op, params }),
    })
  ).json()
}
async function rpc(op, params = {}, token = '') {
  const result = await raw(op, params, token)
  assert.ok(result.ok, JSON.stringify(result))
  return result.data
}
async function upload(image, token, type = 'image/png') {
  return (
    await fetch(`${base}/api/avatar`, {
      method: 'POST',
      headers: { authorization: `Bearer ${token}`, 'content-type': type },
      body: image,
    })
  ).json()
}
async function get(id, token = '') {
  return fetch(`${base}/api/avatars/${id}`, { headers: { authorization: `Bearer ${token}` } })
}
async function account(suffix) {
  const username = `${prefix}_${suffix}`,
    password = 'Avatar-test-password'
  await rpc('auth.register', { kind: 'agent', username, password })
  return rpc('auth.login', { login: username, password })
}
test(
  'avatars: actual upload, authorization, publication, replacement and cleanup',
  { timeout: 60000 },
  async (t) => {
    assert.equal(process.env.LABCHAT_ENV, 'test')
    assert.ok(process.env.LABCHAT_MYSQL_DATABASE?.endsWith('_test'))
    const alice = await account('alice'),
      bob = await account('bob')
    const request = await rpc('friend.request', { user_id: bob.user.id }, alice.token)
    await rpc('friend.respond', { request_id: request.id, accept: true }, bob.token)
    const image = await sharp({
      create: { width: 900, height: 600, channels: 4, background: '#287e68' },
    })
      .png()
      .toBuffer()
    let current
    const backend = new Upstream()
    t.after(() => backend.close())
    await t.test('rejects unauthenticated, fake images, SVG and oversized input', async () => {
      assert.equal((await upload(image, '')).error.code, 'SESSION_EXPIRED')
      for (const invalid of [
        Buffer.from('not a PNG'),
        Buffer.from('<svg xmlns="http://www.w3.org/2000/svg" width="20" height="20"/>'),
        Buffer.alloc(5 * 1024 * 1024 + 1),
      ]) {
        const result = await upload(invalid, alice.token)
        assert.equal(result.ok, false)
      }
      assert.equal((await rpc('account.me', {}, alice.token)).avatar_id, '')
    })
    await t.test(
      'stores a square image and publishes it in profiles with authenticated access',
      async () => {
        const uploaded = await upload(image, alice.token, 'application/octet-stream')
        assert.ok(uploaded.ok, JSON.stringify(uploaded))
        current = uploaded.data.avatar_id
        assert.match(current, /^[a-f0-9]{48}$/)
        assert.equal((await rpc('account.me', {}, alice.token)).avatar_id, current)
        assert.equal(
          (await rpc('friend.list', {}, bob.token)).items.find((u) => u.id === alice.user.id)
            .avatar_id,
          current,
        )
        assert.equal((await get(current)).status, 401)
        const downloaded = await get(current, bob.token)
        assert.ok(downloaded.ok)
        assert.equal(downloaded.headers.get('content-type'), 'image/webp')
        const metadata = await sharp(Buffer.from(await downloaded.arrayBuffer())).metadata()
        assert.equal(metadata.format, 'webp')
        assert.equal(metadata.width, 512)
        assert.equal(metadata.height, 512)
      },
    )
    await t.test(
      'prevents taking another avatar, discarding it, or attaching it to a chat',
      async () => {
        assert.equal(
          (await backend.call('account.avatar', { id: current }, bob.token)).error.code,
          'FORBIDDEN',
        )
        assert.equal(
          (await raw('attachment.discard', { id: current }, alice.token)).error.code,
          'FORBIDDEN',
        )
        assert.equal((await raw('account.avatar', { id: current }, bob.token)).ok, false)
        const conversation = `d:${Math.min(alice.user.id, bob.user.id)}:${Math.max(alice.user.id, bob.user.id)}`
        const attached = await raw(
          'message.send',
          {
            conversation,
            client_id: randomUUID(),
            content: { text: 'not a message attachment', attachments: [current] },
          },
          alice.token,
        )
        assert.equal(attached.error.code, 'FORBIDDEN')
      },
    )
    await t.test('expired-upload cleanup preserves the current avatar', async () => {
      const pending = await backend.call(
        'attachment.create',
        {
          filename: 'avatar.webp',
          content_type: 'image/webp',
          size: 100,
          purpose: 'avatar',
        },
        alice.token,
      )
      assert.ok(pending.ok)
      const pendingId = pending.data.id
      const directory = process.env.LABCHAT_UPLOAD_DIR
      await writeFile(path.join(directory, pendingId), 'interrupted avatar upload')
      execFileSync(
        process.env.LABCHAT_MYSQL_CLI || 'mysql',
        [
          '--no-defaults',
          '-h',
          process.env.LABCHAT_MYSQL_HOST,
          '-P',
          process.env.LABCHAT_MYSQL_PORT,
          '-u',
          process.env.LABCHAT_MYSQL_USER,
          '-D',
          process.env.LABCHAT_MYSQL_DATABASE,
          '-e',
          `UPDATE lc_attachments SET created_at=CURRENT_TIMESTAMP-INTERVAL 2 DAY WHERE id IN ('${current}','${pendingId}')`,
        ],
        { env: { ...process.env, MYSQL_PWD: process.env.LABCHAT_MYSQL_PASSWORD || '' } },
      )
      const gc = await backend.call(
        'attachment.gc',
        { ids: [] },
        process.env.LABCHAT_GATEWAY_SECRET,
      )
      assert.ok(gc.ok, JSON.stringify(gc))
      assert.ok(gc.data.ids.includes(pendingId))
      assert.ok(!gc.data.ids.includes(current))
      await unlink(path.join(directory, pendingId))
      assert.ok((await get(current, bob.token)).ok)
    })
    await t.test(
      'replacement and removal delete retired files and restore the default',
      async () => {
        const previous = current
        const next = await upload(image, alice.token)
        assert.ok(next.ok, JSON.stringify(next))
        current = next.data.avatar_id
        assert.notEqual(current, previous)
        assert.equal((await get(previous, bob.token)).ok, false)
        await assert.rejects(stat(path.join(process.env.LABCHAT_UPLOAD_DIR, previous)), {
          code: 'ENOENT',
        })
        const removed = await (
          await fetch(`${base}/api/avatar`, {
            method: 'DELETE',
            headers: { authorization: `Bearer ${alice.token}` },
          })
        ).json()
        assert.ok(removed.ok)
        assert.equal(removed.data.avatar_id, '')
        assert.equal((await rpc('account.me', {}, alice.token)).avatar_id, '')
        assert.equal((await get(current, bob.token)).ok, false)
        await assert.rejects(stat(path.join(process.env.LABCHAT_UPLOAD_DIR, current)), {
          code: 'ENOENT',
        })
      },
    )
  },
)
