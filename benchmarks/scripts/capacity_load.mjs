// Closed-loop, bounded concurrency load generator. Use only isolated test services.
// Successful RPCs are counted once; a group fanout never multiplies the QPS.
import net from 'node:net'
import http from 'node:http'
import { readFile, writeFile } from 'node:fs/promises'
import { performance, monitorEventLoopDelay } from 'node:perf_hooks'
import { randomUUID } from 'node:crypto'
import { createRequire } from 'node:module'

const require = createRequire(new URL('../../web/package.json', import.meta.url))
const WebSocket = require('ws')
if (process.env.LABCHAT_ENV !== 'test') throw Error('LABCHAT_ENV=test required')
const options = JSON.parse(process.argv[2])
const port = Number(process.env.LABCHAT_UPSTREAM_PORT || 19999)
const base = new URL(process.env.LABCHAT_TEST_URL || 'http://127.0.0.1:18787')
const agent = new http.Agent({ keepAlive: true, maxSockets: 512 })
const pause = ms => new Promise(resolve => setTimeout(resolve, ms))
const delivery = new Map()
let messageEvents = 0
function event(body, receiver) {
  const message = body.event === 'message.created' ? body.data : body
  const text = message?.content?.text ?? message?.text
  if (!text) return
  messageEvents++
  const waiting = delivery.get(text)
  if (waiting && waiting.receivers.delete(receiver) && waiting.receivers.size === 0) {
    delivery.delete(text)
    clearTimeout(waiting.timer)
    waiting.resolve()
  }
}
function expectDelivery(text, receivers) {
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      delivery.delete(text)
      reject(Error('DELIVERY_TIMEOUT'))
    }, 15000)
    delivery.set(text, { receivers: new Set(receivers), resolve, timer })
  })
}
class Tcp {
  constructor() {
    this.sequence = 0
    this.pending = new Map()
    this.buffer = Buffer.alloc(0)
    this.socket = net.createConnection({ host: '127.0.0.1', port })
    this.socket.setNoDelay(true)
    this.ready = new Promise((resolve, reject) => {
      this.socket.once('connect', resolve)
      this.socket.once('error', reject)
    })
    this.socket.on('error', () => {})
    this.socket.on('close', () => {
      for (const p of this.pending.values()) {
        clearTimeout(p.timer)
        p.reject(Error('TCP_CLOSED'))
      }
      this.pending.clear()
    })
    this.socket.on('data', chunk => {
      this.buffer = Buffer.concat([this.buffer, chunk])
      while (this.buffer.length >= 20) {
        if (this.buffer.readUInt32BE() !== 0x4c434854) return this.socket.destroy()
        const size = this.buffer.readUInt32BE(8)
        if (size > 65536) return this.socket.destroy()
        if (this.buffer.length < 20 + size) break
        const id = Number(this.buffer.readBigUInt64BE(12)), type = this.buffer[5]
        const body = JSON.parse(this.buffer.subarray(20, 20 + size).toString())
        this.buffer = this.buffer.subarray(20 + size)
        if (type === 42 || type === 4) event(body, this.receiver)
        const p = this.pending.get(id)
        if (!p || (p.expected && type !== p.expected && type !== 7)) continue
        this.pending.delete(id)
        clearTimeout(p.timer)
        if (type === 7) p.reject(Error(body.code || 'LEGACY_ERROR'))
        else p.resolve(body)
      }
    })
  }
  async call(body, type = 40, expected = 41, oneWay = false) {
    await this.ready
    const id = ++this.sequence, data = Buffer.from(JSON.stringify(body))
    const frame = Buffer.alloc(20 + data.length)
    frame.writeUInt32BE(0x4c434854)
    frame[4] = 1
    frame[5] = type
    frame.writeUInt32BE(data.length, 8)
    frame.writeBigUInt64BE(BigInt(id), 12)
    data.copy(frame, 20)
    if (oneWay) { this.socket.write(frame); return }
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id)
        reject(Error('RPC_TIMEOUT'))
      }, 15000)
      this.pending.set(id, { resolve, reject, timer, expected })
      this.socket.write(frame)
    })
  }
  close() { this.socket.destroy() }
}
function httpCall(path, body, token = '') {
  const data = JSON.stringify(body)
  return new Promise((resolve, reject) => {
    const request = http.request(new URL(path, base), {
      agent, method: 'POST', headers: {
        'content-type': 'application/json', 'content-length': Buffer.byteLength(data),
        authorization: `Bearer ${token}`,
      },
    }, response => {
      const chunks = []
      response.on('data', chunk => chunks.push(chunk))
      response.on('end', () => {
        try { resolve(JSON.parse(Buffer.concat(chunks).toString())) }
        catch { reject(Error('HTTP_INVALID_JSON')) }
      })
      response.on('error', reject)
    })
    request.setTimeout(20000, () => request.destroy(Error('HTTP_TIMEOUT')))
    request.on('error', reject)
    request.end(data)
  })
}
function unwrap(result) {
  if (!result.ok) throw Error(`${result.error?.code}:${result.error?.message}`)
  return result.data
}
async function rpc(tcp, transport, actor, op, params = {}) {
  const request = { op, params, token: actor?.token || '' }
  return unwrap(transport === 'http'
    ? await httpCall('/api/rpc', request, request.token) : await tcp.call(request))
}
async function websocket(actor) {
  const ws = new WebSocket(new URL('/events', base).toString().replace('http:', 'ws:'))
  await new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(Error('WS_SETUP_TIMEOUT')), 15000)
    ws.on('error', reject)
    ws.once('open', () => ws.send(JSON.stringify({ id: 'resume', op: 'auth.resume', token: actor.token })))
    ws.on('message', raw => {
      const body = JSON.parse(raw)
      if (body.id === 'resume') {
        clearTimeout(timer)
        if (body.ok) resolve()
        else reject(Error(JSON.stringify(body)))
      } else event(body, actor.user.id)
    })
  })
  return ws
}
async function setup() {
  const legacy = options.transport === 'legacy', peers = [], actors = []
  const prefix = `cap${Date.now().toString(36)}`, password = 'capacity-test-only'
  try {
    for (let i = 0; i < options.actors; i++) {
      const tcp = new Tcp()
      peers.push(tcp)
      const username = `${prefix}_${i}`
      if (legacy) {
        unwrap(await tcp.call({ username, password }, 9, 10))
        const login = await tcp.call({ username, password }, 1, 2)
        if (!login.ok) throw Error(JSON.stringify(login))
        actors.push({ user: { username, id: login.user_id }, password })
      } else {
        const params = { kind: 'agent', username, password }
        if (i < 2) {
          params.kind = 'human'
          params.email = `${username}@example.test`
          params.code = unwrap(await httpCall('/api/verification', { email: params.email })).test_code
        }
        await rpc(tcp, 'tcp', null, 'auth.register', params)
        const login = await rpc(tcp, 'tcp', null, 'auth.login', { login: username, password })
        actors.push({ ...login, password })
      }
    }
    for (let i = 0; i < actors.length; i += 2) {
      if (legacy) {
        const request = await peers[i].call({ username: actors[i + 1].user.username }, 13, 14)
        await peers[i + 1].call({ request_id: request.request_id, accept: true }, 16, 8)
      } else {
        const request = await rpc(peers[i], 'tcp', actors[i], 'friend.request', { user_id: actors[i + 1].user.id })
        await rpc(peers[i + 1], 'tcp', actors[i + 1], 'friend.respond', { request_id: request.id, accept: true })
      }
    }
    for (let i = 0; i < actors.length; i += 4) {
      let id
      if (legacy) id = (await peers[i].call({ name: `capacity_${i}` }, 17, 18)).room_id
      else {
        id = (await rpc(peers[i], 'tcp', actors[i], 'group.create', { name: `capacity_${i}` })).id
        await rpc(peers[i], 'tcp', actors[i], 'group.update', { group_id: id, is_public: true, join_approval: false, invite_approval: false })
      }
      for (let j = i; j < i + 4; j++) {
        if (j > i) {
          if (legacy) await peers[j].call({ room_id: id }, 22, 8)
          else await rpc(peers[j], 'tcp', actors[j], 'group.join', { group_id: id })
        }
        actors[j].group = id
      }
    }
    if (!legacy) {
      const id = (await rpc(peers[0], 'tcp', actors[0], 'group.create', { name: 'fanout_all' })).id
      await rpc(peers[0], 'tcp', actors[0], 'group.update', { group_id: id, is_public: true, join_approval: false })
      for (const [i, actor] of actors.entries()) {
        if (i) await rpc(peers[i], 'tcp', actor, 'group.join', { group_id: id })
        actor.large_group = id
      }
    }
    // Both versions start with full history pages, using the same 600 messages.
    for (let i = 0; i < actors.length; i++) peers[i].receiver = actors[i].user.id
    for (let i = 0; i < actors.length; i += 2) {
      for (let n = 0; n < 50; n++) {
        const text = `${prefix}:seed-private:${i}:${n}:` + 'real chat payload '.repeat(5)
        if (legacy) {
          const arrived = expectDelivery(text, [actors[i + 1].user.id])
          await peers[i].call({ to_username: actors[i + 1].user.username, text }, 3, 4, true)
          await arrived
        } else await rpc(peers[i], 'tcp', actors[i], 'message.send', {
          conversation: `d:${actors[i].user.id}:${actors[i + 1].user.id}`,
          client_id: randomUUID(), content: { text },
        })
      }
    }
    for (let i = 0; i < actors.length; i += 4) {
      for (let n = 0; n < 50; n++) {
        const text = `${prefix}:seed-group:${i}:${n}:` + 'real chat payload '.repeat(5)
        if (legacy) {
          const arrived = expectDelivery(text, actors.slice(i, i + 4).map(a => a.user.id))
          await peers[i].call({ room_id: actors[i].group, text }, 3, 4, true)
          await arrived
        } else await rpc(peers[i], 'tcp', actors[i], 'message.send', {
          conversation: `g:${actors[i].group}`, client_id: randomUUID(), content: { text },
        })
      }
    }
    await writeFile(options.fixture, JSON.stringify({ prefix, actors }, null, 2), { mode: 0o600 })
    console.log(JSON.stringify({ setup: true, transport: options.transport, accounts: actors.length, prefix }))
  } finally { peers.forEach(t => t.close()) }
}
function stats(values) {
  if (!values.length) return { count: 0 }
  values.sort((a, b) => a - b)
  const q = p => +values[Math.floor((values.length - 1) * p)].toFixed(3)
  return { count: values.length, p50_ms: q(.5), p95_ms: q(.95), p99_ms: q(.99),
    max_ms: values.at(-1), mean_ms: values.reduce((a, b) => a + b, 0) / values.length }
}
async function run() {
  const { actors, prefix } = JSON.parse(await readFile(options.fixture, 'utf8'))
  const peers = [], websockets = [], idle = [], metrics = {}, errors = {}, failedLatency = []
  const legacy = options.transport === 'legacy', transport = options.transport
  let eventsStart = 0, sentMessages = 0, measured = false, requests = 0
  const delay = monitorEventLoopDelay({ resolution: 10 })
  async function record(name, call) {
    const start = performance.now()
    try {
      const result = await call()
      if (measured) { (metrics[name] ||= []).push(performance.now() - start); requests++ }
      return result
    } catch (error) {
      if (!measured) throw error
      const key = `${name}:${error.message}`
      errors[key] = (errors[key] || 0) + 1
      failedLatency.push(performance.now() - start)
      requests++
      // Bound overload traffic; every rejected attempt remains visible in errors/QPS.
      await pause(10)
    }
  }
  try {
    for (const actor of actors) {
      const tcp = new Tcp()
      peers.push(tcp)
      if (legacy) {
        const login = await tcp.call({ username: actor.user.username, password: actor.password }, 1, 2)
        if (!login.ok) throw Error(JSON.stringify(login))
      } else if (options.scenario === 'login') await tcp.ready
      else if (transport === 'http') websockets.push(await websocket(actor))
      else await rpc(tcp, 'tcp', actor, 'auth.resume', { subscribe: true })
      tcp.receiver = actor.user.id
    }
    if (options.scenario === 'connections') {
      const setupStarted = performance.now(), connectionActors = []
      if (options.unique_accounts) {
        let next = 0
        await Promise.all(Array.from({ length: 8 }, async (_, worker) => {
          while (next < options.connections) {
            const i = next++, username = `${prefix}_idle_${i}`, password = 'capacity-connection-only'
            await rpc(peers[worker], 'tcp', null, 'auth.register', { kind: 'agent', username, password })
            connectionActors[i] = await rpc(peers[worker], 'tcp', null, 'auth.login', { login: username, password })
          }
        }))
      }
      const setupSeconds = (performance.now() - setupStarted) / 1000
      const before = process.memoryUsage().rss
      const started = performance.now()
      for (let n = 0; n < options.connections; n += 16) {
        const batch = Array.from({ length: Math.min(16, options.connections - n) }, (_, j) => websocket(options.unique_accounts ? connectionActors[n + j] : actors[(n + j) % actors.length]))
        websockets.push(...await Promise.all(batch))
      }
      await pause(2000)
      const resources = {}
      for (const [name, pid] of Object.entries(options.process_ids || {})) {
        const status = await readFile(`/proc/${pid}/status`, 'utf8')
        resources[name] = { rss_mib: Number(status.match(/^VmRSS:\s+(\d+)/m)[1]) / 1024,
          threads: Number(status.match(/^Threads:\s+(\d+)/m)[1]) }
      }
      console.log(JSON.stringify({ ...options, opened: options.connections, total_websockets: websockets.length,
        distinct_identities: options.unique_accounts ? connectionActors.length : actors.length,
        registration_login_seconds: setupSeconds, resources,
        seconds: (performance.now() - started) / 1000,
        client_rss_delta_mib: (process.memoryUsage().rss - before) / 1048576 }))
      return
    }
    if (options.idle_connections) {
      for (let n = 0; n < options.idle_connections; n += 32) {
        const batch = Array.from({ length: Math.min(32, options.idle_connections - n) }, () => new Tcp())
        idle.push(...batch)
        await Promise.all(batch.map(t => t.ready))
      }
    }
    async function step(worker, iteration) {
      const index = worker % actors.length, actor = actors[index], other = actors[index ^ 1], tcp = peers[index]
      const directKey = `d:${Math.min(actor.user.id, other.user.id)}:${Math.max(actor.user.id, other.user.id)}`
      let slot = iteration % 10
      if (options.scenario === 'send') slot = 0
      if (options.scenario === 'group') slot = 2
      if (options.scenario === 'history') slot = 4
      if (options.scenario === 'conversations') slot = 10
      if (options.scenario === 'login') slot = 11
      if (slot < 4) {
        const group = slot >= 2, groupId = options.large_group ? actor.large_group : actor.group
        await record(group ? 'send_group' : 'send_private', async () => {
          const text = `${prefix}:${randomUUID()}:` + '真实聊天消息 / agent message '.repeat(3)
          const targets = group ? actors.filter(a => (options.large_group || a.group === actor.group) && (legacy || a.user.id !== actor.user.id)) : [other]
          const arrival = expectDelivery(text, targets.map(a => a.user.id))
          // Observe failures immediately, including an RPC rejected before delivery.
          arrival.catch(() => {})
          try {
            if (legacy) await tcp.call(group ? { room_id: groupId, text } : { to_username: other.user.username, text }, 3, 4, true)
            else await rpc(tcp, transport, actor, 'message.send', {
              conversation: group ? `g:${groupId}` : directKey,
              client_id: randomUUID(), content: { text },
            })
            await arrival
            if (measured) sentMessages++
          } catch (error) {
            const pending = delivery.get(text)
            if (pending) { clearTimeout(pending.timer); delivery.delete(text); pending.resolve() }
            throw error
          }
        })
      } else if (slot < 6) {
        const group = slot === 5
        await record(group ? 'history_group' : 'history_private', () => legacy
          ? tcp.call(group ? { room_id: actor.group } : { to_username: other.user.username }, 26, 8)
          : rpc(tcp, transport, actor, 'message.history', { conversation: group ? `g:${actor.group}` : directKey, limit: options.history_limit || 10 }))
      } else if (slot === 6) await record('friend_list', () => legacy ? tcp.call({}, 27, 8) : rpc(tcp, transport, actor, 'friend.list'))
      else if (slot === 7) await record('user_search', () => legacy ? tcp.call({ query: other.user.username }, 11, 8) : rpc(tcp, transport, actor, 'user.search', { query: other.user.username }))
      else if (slot === 8) await record('group_list', () => legacy ? tcp.call({}, 21, 8) : rpc(tcp, transport, actor, 'group.list'))
      else if (slot === 10) await record('conversations', () => rpc(tcp, transport, actor, 'message.conversations'))
      else if (slot === 11) await record('login', () => rpc(tcp, transport, actor, 'auth.login', { login: actor.user.username, password: actor.password }))
      else if (options.scenario === 'common') await record('friend_requests', () => legacy ? tcp.call({}, 15, 8) : rpc(tcp, transport, actor, 'friend.requests'))
      else {
        const inbox = await record('inbox', () => rpc(tcp, transport, actor, 'message.inbox', { limit: 20 }))
        if (inbox?.items.length) await record('ack', () => rpc(tcp, transport, actor, 'message.ack', { ids: inbox.items.map(m => m.id), read: true }))
      }
    }
    // Warm caches / connections using the same operations before timing.
    await Promise.all(Array.from({ length: Math.min(16, options.concurrency) }, async (_, w) => {
      for (let i = 0; i < (options.scenario === 'login' ? 1 : 10); i++) await step(w, w + i)
    }))
    if (options.synchronize) {
      console.log(JSON.stringify({ ready: true }))
      await new Promise(resolve => process.stdin.once('data', resolve))
      process.stdin.pause()
    }
    eventsStart = messageEvents
    delay.enable()
    const cpuStart = process.cpuUsage(), start = performance.now(), deadline = start + options.seconds * 1000
    measured = true
    await Promise.all(Array.from({ length: options.concurrency }, async (_, w) => {
      let i = w
      while (performance.now() < deadline) await step(w, i++)
    }))
    measured = false
    const elapsed = (performance.now() - start) / 1000, cpu = process.cpuUsage(cpuStart)
    delay.disable()
    const successes = Object.values(metrics).flat()
    const result = { ...options, accounts: actors.length, elapsed_seconds: elapsed,
      requests, successful_requests: successes.length, failed_requests: failedLatency.length,
      success_qps: successes.length / elapsed, failure_rate: failedLatency.length / requests,
      latency: stats(successes), failed_latency: stats(failedLatency), operations: Object.fromEntries(Object.entries(metrics).map(([k,v]) => [k, stats(v)])),
      errors, sent_messages: sentMessages, message_qps: sentMessages / elapsed,
      message_events: messageEvents - eventsStart, pending_deliveries: delivery.size,
      client_cpu_cores: (cpu.user + cpu.system) / 1e6 / elapsed,
      client_eventloop_p99_ms: delay.percentile(99) / 1e6, client_rss_mib: process.memoryUsage().rss / 1048576 }
    console.log(JSON.stringify(result))
  } finally {
    for (const p of delivery.values()) { clearTimeout(p.timer); p.resolve() }
    delivery.clear()
    websockets.forEach(ws => ws.terminate())
    peers.concat(idle).forEach(tcp => tcp.close())
  }
}
try { if (options.mode === 'setup') await setup(); else await run() }
finally { agent.destroy() }
