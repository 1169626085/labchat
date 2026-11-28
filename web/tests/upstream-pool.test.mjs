import test from 'node:test'
import assert from 'node:assert/strict'
import net from 'node:net'
import { once } from 'node:events'
import { setTimeout as delay } from 'node:timers/promises'
import { spawn } from 'node:child_process'
import { fileURLToPath } from 'node:url'
import { UpstreamPool, poolConfiguration } from '../gateway/transport/pool.mjs'

async function until(predicate) {
  for (let i = 0; i < 200; i++) {
    if (predicate()) return
    await delay(5)
  }
  assert.ok(predicate(), 'condition did not become true')
}

async function backend(t, onRequest) {
  const sockets = new Set(),
    received = [],
    peaks = new Map(),
    active = new Map()
  const server = net.createServer((socket) => {
    sockets.add(socket)
    active.set(socket, 0)
    socket.on('error', () => {})
    socket.on('close', () => sockets.delete(socket))
    let buffer = Buffer.alloc(0)
    socket.on('data', (chunk) => {
      buffer = Buffer.concat([buffer, chunk])
      while (buffer.length >= 20) {
        const length = buffer.readUInt32BE(8)
        if (buffer.length < 20 + length) break
        const id = buffer.readBigUInt64BE(12)
        const body = JSON.parse(buffer.subarray(20, 20 + length).toString())
        buffer = buffer.subarray(20 + length)
        active.set(socket, active.get(socket) + 1)
        peaks.set(socket, Math.max(peaks.get(socket) || 0, active.get(socket)))
        const request = {
          ...body,
          socket,
          id,
          reply(result = { ok: true, data: body }) {
            if (socket.destroyed) return
            const data = Buffer.from(JSON.stringify(result)),
              frame = Buffer.alloc(20 + data.length)
            frame.writeUInt32BE(0x4c434854)
            frame[4] = 1
            frame[5] = 41
            frame.writeUInt32BE(data.length, 8)
            frame.writeBigUInt64BE(id, 12)
            data.copy(frame, 20)
            active.set(socket, active.get(socket) - 1)
            socket.write(frame)
          },
        }
        received.push(request)
        onRequest?.(request)
      }
    })
  })
  server.listen(0, '127.0.0.1')
  await once(server, 'listening')
  t.after(async () => {
    for (const socket of sockets) socket.destroy()
    await new Promise((resolve) => server.close(resolve))
  })
  return { port: server.address().port, received, peaks, sockets }
}

async function poolFor(t, server, options = {}) {
  const pool = new UpstreamPool({ host: '127.0.0.1', port: server.port, ...options })
  t.after(() => pool.close())
  await pool.ready
  await Promise.all(pool.slots.map((s) => s.tcp.ready))
  return pool
}

test('128 requests use multiple connections, stay within per-connection caps and match replies', async (t) => {
  const server = await backend(t, (request) => {
    setTimeout(() => request.reply(), 5 + (request.params.index % 3))
  })
  const pool = await poolFor(t, server)
  const results = await Promise.all(
    Array.from({ length: 128 }, (_, index) => pool.call('echo', { index }, `identity-${index}`)),
  )
  assert.deepEqual(
    results.map((r) => r.data.params.index),
    Array.from({ length: 128 }, (_, i) => i),
  )
  assert.ok(results.every((r, i) => r.data.token === `identity-${i}`))
  assert.equal(server.peaks.size, 4)
  assert.ok([...server.peaks.values()].every((n) => n <= 24))
  assert.equal(pool.stats.peakActive, 96)
  assert.equal(pool.stats.peakQueued, 32)
  await until(() => pool.stats.in_flight === 0)
  assert.equal(pool.stats.completed, 128)
})

test('queue is FIFO and rejects excess work without sending it', async (t) => {
  const server = await backend(t)
  const pool = await poolFor(t, server, { size: 1, maxPending: 1, queueCapacity: 2 })
  const calls = [0, 1, 2].map((index) => pool.call('echo', { index }))
  await until(() => server.received.length === 1)
  await assert.rejects(pool.call('echo', { index: 3 }), {
    code: 'UPSTREAM_QUEUE_FULL',
    status: 503,
  })
  assert.equal(pool.stats.queued, 2)
  for (let i = 0; i < 3; i++) {
    await until(() => server.received.length === i + 1)
    assert.equal(server.received[i].params.index, i)
    server.received[i].reply()
  }
  await Promise.all(calls)
  assert.equal(server.received.length, 3)
  assert.equal(pool.stats.rejected, 1)
})

test('waiting timeout removes queued work and never sends it later', async (t) => {
  const server = await backend(t)
  const pool = await poolFor(t, server, { size: 1, maxPending: 1, queueTimeoutMs: 30 })
  const first = pool.call('hold')
  await until(() => server.received.length === 1)
  await assert.rejects(pool.call('must-not-send'), { code: 'UPSTREAM_QUEUE_TIMEOUT', status: 503 })
  assert.equal(pool.stats.queued, 0)
  server.received[0].reply()
  await first
  await delay(20)
  assert.equal(server.received.length, 1)
})

test('cancellation removes queued work but keeps a sent request occupying its slot', async (t) => {
  const server = await backend(t)
  const pool = await poolFor(t, server, { size: 1, maxPending: 1 })
  const active = new AbortController(),
    waiting = new AbortController()
  const first = pool.call('sent', {}, '', { signal: active.signal })
  const rejectedActive = assert.rejects(first, { code: 'UPSTREAM_ABORTED' })
  await until(() => server.received.length === 1)
  const second = pool.call('queued', {}, '', { signal: waiting.signal })
  const rejectedQueue = assert.rejects(second, { code: 'UPSTREAM_ABORTED' })
  waiting.abort()
  active.abort()
  await Promise.all([rejectedActive, rejectedQueue])
  const third = pool.call('after')
  await delay(20)
  assert.equal(server.received.length, 1)
  assert.equal(pool.stats.in_flight, 1)
  server.received[0].reply()
  await until(() => server.received.length === 2)
  assert.equal(server.received[1].op, 'after')
  server.received[1].reply()
  await third
})

test('request timeout retires its TCP connection and does not replay writes', async (t) => {
  const server = await backend(t)
  const pool = await poolFor(t, server, { size: 1, maxPending: 1, requestTimeoutMs: 80 })
  await assert.rejects(pool.call('message.send', { client_id: 'one-write' }), {
    code: 'UPSTREAM_TIMEOUT',
    status: 504,
  })
  await until(() => server.sockets.size === 0)
  assert.equal(server.received.length, 1)
  await delay(260)
  const next = pool.call('after-timeout')
  await until(() => server.received.length === 2)
  assert.equal(server.received[1].op, 'after-timeout')
  assert.notEqual(server.received[0].socket, server.received[1].socket)
  server.received[1].reply()
  await next
})

test('disconnect fails the sent request once and queued work reconnects', async (t) => {
  const server = await backend(t)
  const pool = await poolFor(t, server, { size: 1, maxPending: 1 })
  const sent = pool.call('message.send', { client_id: 'never-replay' })
  const rejected = assert.rejects(sent, { code: 'UPSTREAM_UNAVAILABLE' })
  const queued = pool.call('after-reconnect')
  await until(() => server.received.length === 1)
  server.received[0].socket.destroy()
  await rejected
  await until(() => server.received.length === 2)
  assert.equal(server.received[1].op, 'after-reconnect')
  server.received[1].reply()
  await queued
  assert.equal(server.received.filter((r) => r.op === 'message.send').length, 1)
})

test('closing the pool rejects both sent and queued calls and clears timers', async (t) => {
  const server = await backend(t)
  const pool = await poolFor(t, server, { size: 1, maxPending: 1 })
  const calls = [pool.call('active'), pool.call('queued')]
  const rejected = calls.map((p) => assert.rejects(p, { code: 'UPSTREAM_UNAVAILABLE' }))
  await until(() => server.received.length === 1)
  pool.close()
  await Promise.all(rejected)
  await assert.rejects(pool.call('closed'), { code: 'UPSTREAM_UNAVAILABLE' })
  await assert.rejects(pool.ready, { code: 'UPSTREAM_UNAVAILABLE' })
  assert.equal(pool.stats.queued, 0)
  await until(() => pool.stats.in_flight === 0)
})

test('configuration bounds prevent exceeding the C++ per-connection limit', () => {
  assert.equal(poolConfiguration({}).size, 4)
  for (const [name, value] of [
    ['LABCHAT_UPSTREAM_MAX_INFLIGHT', '32'],
    ['LABCHAT_UPSTREAM_POOL_SIZE', '0'],
    ['LABCHAT_UPSTREAM_QUEUE_CAPACITY', 'Infinity'],
    ['LABCHAT_UPSTREAM_QUEUE_TIMEOUT_MS', '1.5'],
  ])
    assert.throws(() => poolConfiguration({ [name]: value }), new RegExp(name))
})

test(
  'HTTP reports bounded overload as 503 and upstream response timeout as 504',
  { timeout: 10000 },
  async (t) => {
    const server = await backend(t, (request) => {
      if (request.op !== 'hold') request.reply()
    })
    const reserve = net.createServer().listen(0, '127.0.0.1')
    await once(reserve, 'listening')
    const port = reserve.address().port
    await new Promise((resolve) => reserve.close(resolve))
    const env = Object.fromEntries(
      Object.entries(process.env).filter(([key]) => !key.startsWith('LABCHAT_')),
    )
    Object.assign(env, {
      LABCHAT_UPSTREAM_HOST: '127.0.0.1',
      LABCHAT_UPSTREAM_PORT: String(server.port),
      LABCHAT_GATEWAY_HOST: '127.0.0.1',
      LABCHAT_GATEWAY_PORT: String(port),
      LABCHAT_UPSTREAM_POOL_SIZE: '1',
      LABCHAT_UPSTREAM_MAX_INFLIGHT: '1',
      LABCHAT_UPSTREAM_QUEUE_CAPACITY: '1',
      LABCHAT_UPSTREAM_QUEUE_TIMEOUT_MS: '100',
      LABCHAT_UPSTREAM_REQUEST_TIMEOUT_MS: '500',
    })
    const child = spawn(
      process.execPath,
      [fileURLToPath(new URL('../gateway/server.mjs', import.meta.url))],
      { env, stdio: 'pipe' },
    )
    let output = ''
    child.stdout.on('data', (data) => {
      output += data
    })
    child.stderr.on('data', (data) => {
      output += data
    })
    t.after(async () => {
      if (child.exitCode !== null) return
      const exited = once(child, 'exit')
      child.kill('SIGTERM')
      const timer = setTimeout(() => child.kill('SIGKILL'), 1500)
      await exited
      clearTimeout(timer)
    })
    await until(() => output.includes('LabChat gateway'))
    const base = `http://127.0.0.1:${port}`
    const rpc = (op, signal) =>
      fetch(`${base}/api/rpc`, {
        method: 'POST',
        headers: { 'content-type': 'application/json' },
        body: JSON.stringify({ op }),
        signal,
      })
    assert.equal((await fetch(`${base}/health`)).status, 200)
    const first = rpc('hold')
    await until(() => server.received.length === 1)
    const second = rpc('queued')
    // Wait for admission; querying health does not itself occupy a pool slot.
    for (let i = 0; i < 30; i++) {
      if ((await (await fetch(`${base}/health`)).json()).upstream.queued === 1) break
      await delay(2)
    }
    const overflow = await rpc('overflow')
    assert.equal(overflow.status, 503)
    assert.equal(overflow.headers.get('retry-after'), '1')
    assert.equal((await overflow.json()).error.code, 'UPSTREAM_QUEUE_FULL')
    const expired = await second
    assert.equal(expired.status, 503)
    assert.equal((await expired.json()).error.code, 'UPSTREAM_QUEUE_TIMEOUT')
    server.received[0].reply()
    assert.equal((await first).status, 200)
    assert.equal(server.received.length, 1)

    const timeout = await rpc('hold')
    assert.equal(timeout.status, 504)
    assert.equal((await timeout.json()).error.code, 'UPSTREAM_TIMEOUT')
    await delay(260)
    const recovered = await rpc('after-timeout')
    assert.equal(recovered.status, 200)
    assert.equal(server.received.filter((r) => r.op === 'hold').length, 2)
    assert.equal(server.received.length, 3)
  },
)
