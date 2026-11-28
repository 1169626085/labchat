import http from 'node:http'
import { readFile, stat } from 'node:fs/promises'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
import { WebSocketServer } from 'ws'
import { Upstream, UpstreamError } from './transport/tcp.mjs'
import { UpstreamPool } from './transport/pool.mjs'
import { verification } from './auth/verification.mjs'
import { files } from './http/files.mjs'
import { avatars } from './http/avatars.mjs'
import { attachmentCleanup, removeFile } from './http/cleanup.mjs'

const port = Number(process.env.LABCHAT_GATEWAY_PORT || 8787)
const mail = verification(),
  peers = new Set(),
  buckets = new Map()
const publicCalls = new Set(['auth.register', 'auth.login'])
const internalCalls = new Set(['attachment.create', 'attachment.gc', 'account.avatar'])
const origins = new Set(
  (process.env.LABCHAT_ALLOWED_ORIGINS || 'http://localhost:5173,http://127.0.0.1:5173').split(','),
)
const root = path.resolve(fileURLToPath(new URL('../dist/', import.meta.url)))
const shared = new UpstreamPool()
function upstream() {
  return shared
}
function json(response, status, value) {
  response.writeHead(status, {
    'content-type': 'application/json; charset=utf-8',
    'cache-control': 'no-store',
  })
  response.end(JSON.stringify(value))
}
function token(request) {
  return String(request.headers.authorization || '').replace(/^Bearer /, '')
}
function allowed(request) {
  const origin = request.headers.origin
  return (
    !origin ||
    origins.has(origin) ||
    origin === `http://${request.headers.host}` ||
    origin === `https://${request.headers.host}`
  )
}
function throttle(request, op) {
  if (!publicCalls.has(op)) return
  const key = `${request.socket.remoteAddress}:${Math.floor(Date.now() / 60000)}`,
    n = (buckets.get(key) || 0) + 1
  buckets.set(key, n)
  if (buckets.size > 10000) buckets.clear()
  if (n > Number(process.env.LABCHAT_AUTH_RATE_PER_MINUTE || 30))
    throw new Error('登录或注册过于频繁，请稍后重试')
}
async function body(request) {
  let size = 0,
    chunks = []
  for await (const chunk of request) {
    size += chunk.length
    if (size > 60 * 1024) throw new Error('请求过大')
    chunks.push(chunk)
  }
  return JSON.parse(Buffer.concat(chunks).toString())
}
const server = http.createServer(async (request, response) => {
  const controller = new AbortController()
  const abort = () => {
    if (!response.writableEnded) controller.abort()
  }
  request.once('aborted', abort)
  response.once('close', abort)
  const rpc = {
    call: (op, params, token) => shared.call(op, params, token, { signal: controller.signal }),
  }
  try {
    if (!allowed(request))
      return json(response, 403, {
        ok: false,
        error: { code: 'ORIGIN_DENIED', message: '此来源未获授权' },
      })
    if (request.headers.origin) {
      response.setHeader('access-control-allow-origin', request.headers.origin)
      response.setHeader('vary', 'Origin')
    }
    if (request.method === 'OPTIONS') {
      response.writeHead(204, {
        'access-control-allow-methods': 'GET,POST,DELETE,OPTIONS',
        'access-control-allow-headers': 'authorization,content-type,x-filename',
      })
      return response.end()
    }
    const url = new URL(request.url, 'http://localhost')
    if (url.pathname === '/health') {
      await upstream().ready
      return json(response, 200, {
        ok: true,
        service: 'labchat',
        version: 2,
        upstream: shared.stats,
      })
    }
    if (request.method === 'POST' && url.pathname === '/api/verification')
      return json(response, 200, {
        ok: true,
        data: await mail.send((await body(request)).email, request.socket.remoteAddress),
      })
    if (request.method === 'POST' && url.pathname === '/api/rpc') {
      const input = await body(request)
      if (typeof input.op !== 'string' || internalCalls.has(input.op)) throw new Error('无效操作')
      throttle(request, input.op)
      const result = await rpc.call(input.op, input.params || {}, token(request))
      if (result.ok && input.op === 'attachment.discard') await removeFile(input.params.id)
      return json(
        response,
        result.ok ? 200 : result.error.code === 'SESSION_EXPIRED' ? 401 : 400,
        result,
      )
    }
    if (url.pathname === '/api/avatar' || url.pathname.startsWith('/api/avatars/')) {
      const result = await avatars(request, response, rpc, token(request))
      if (result)
        json(
          response,
          result.ok ? 200 : result.error.code === 'SESSION_EXPIRED' ? 401 : 403,
          result,
        )
      return
    }
    if (url.pathname.startsWith('/api/files')) {
      const result = await files(request, response, rpc, token(request))
      if (result) json(response, result.ok ? 200 : 403, result)
      return
    }
    if (request.method === 'GET' && !url.pathname.startsWith('/api/')) {
      const filename = path.resolve(root, '.' + decodeURIComponent(url.pathname))
      if (!filename.startsWith(root + path.sep) && filename !== root) throw new Error('无效路径')
      let target = filename
      try {
        if (!(await stat(target)).isFile()) target = path.join(root, 'index.html')
      } catch {
        target = path.join(root, 'index.html')
      }
      const data = await readFile(target),
        types = {
          '.html': 'text/html',
          '.js': 'text/javascript',
          '.css': 'text/css',
          '.svg': 'image/svg+xml',
        }
      response.writeHead(200, {
        'content-type': types[path.extname(target)] || 'application/octet-stream',
      })
      return response.end(data)
    }
    json(response, 404, {
      ok: false,
      error: { code: 'NOT_FOUND', message: '接口不存在' },
    })
  } catch (error) {
    if (response.destroyed) return
    if (!response.headersSent && error instanceof UpstreamError && error.status === 503)
      response.setHeader('retry-after', '1')
    if (!response.headersSent)
      json(response, error instanceof UpstreamError ? error.status : 400, {
        ok: false,
        error: {
          code: error instanceof UpstreamError ? error.code : 'REQUEST_FAILED',
          message: error.message,
        },
      })
    else response.destroy()
  } finally {
    request.removeListener('aborted', abort)
    response.removeListener('close', abort)
  }
})
server.requestTimeout = 30000
const wss = new WebSocketServer({ noServer: true, maxPayload: 64 * 1024 })
server.on('upgrade', (request, socket, head) => {
  if (!allowed(request) || request.url !== '/events') return socket.destroy()
  wss.handleUpgrade(request, socket, head, (ws) => wss.emit('connection', ws))
})
wss.on('connection', (socket) => {
  const tcp = new Upstream()
  peers.add(socket)
  let inFlight = 0
  const timer = setTimeout(() => socket.close(4001, '请先登录'), 10000)
  tcp.on('event', (event) => {
    if (socket.readyState !== socket.OPEN) return
    socket.send(JSON.stringify(event))
    if (event.event === 'session.revoked') socket.close(4001, '登录已失效')
  })
  tcp.on('closed', () => socket.close(1011, '聊天服务连接已断开'))
  socket.on('message', async (raw) => {
    let id
    try {
      const input = JSON.parse(raw)
      id = input.id
      if (input.op === 'ping') return socket.send(JSON.stringify({ id, ok: true, data: {} }))
      if (input.op !== 'auth.resume' || ++inFlight > 1)
        throw new Error('实时连接仅用于恢复会话和收取事件')
      const result = await tcp.call('auth.resume', { subscribe: true }, input.token)
      socket.send(JSON.stringify({ id, ...result }))
      if (result.ok) clearTimeout(timer)
    } catch (error) {
      socket.send(
        JSON.stringify({
          id,
          ok: false,
          error: { code: 'REQUEST_FAILED', message: error.message },
        }),
      )
    } finally {
      inFlight = 0
    }
  })
  const keepalive = setInterval(() => {
    if (!tcp.socket.destroyed) {
      const frame = Buffer.alloc(20)
      frame.writeUInt32BE(0x4c434854)
      frame[4] = 1
      frame[5] = 5
      tcp.socket.write(frame)
    }
    socket.ping()
  }, 20000)
  socket.on('close', () => {
    clearTimeout(timer)
    clearInterval(keepalive)
    peers.delete(socket)
    tcp.close()
  })
  socket.on('error', () => {})
})
server.listen(port, process.env.LABCHAT_GATEWAY_HOST || '127.0.0.1', () =>
  console.log(`LabChat gateway :${port}`),
)
const stopCleanup = attachmentCleanup(upstream)
async function shutdown() {
  stopCleanup()
  for (const socket of peers) socket.terminate()
  shared.close()
  await mail.close().catch(() => {})
  server.close(() => process.exit(0))
}
process.once('SIGINT', shutdown)
process.once('SIGTERM', shutdown)
