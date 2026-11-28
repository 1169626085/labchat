import net from 'node:net'
import { EventEmitter } from 'node:events'
export class UpstreamError extends Error {
  constructor(code, message, status = 503) {
    super(message)
    this.code = code
    this.status = status
  }
}
export function encode(requestId, body) {
  const data = Buffer.from(JSON.stringify(body))
  if (data.length > 65536) throw new Error('请求过大')
  const frame = Buffer.alloc(20 + data.length)
  frame.writeUInt32BE(0x4c434854)
  frame[4] = 1
  frame[5] = 40
  frame.writeUInt32BE(data.length, 8)
  frame.writeBigUInt64BE(BigInt(requestId), 12)
  data.copy(frame, 20)
  return frame
}
export class Upstream extends EventEmitter {
  constructor({
    host = process.env.LABCHAT_UPSTREAM_HOST || '127.0.0.1',
    port = Number(process.env.LABCHAT_UPSTREAM_PORT || 9999),
    connectTimeoutMs = 3000,
    requestTimeoutMs = 15000,
    maxPending = 24,
  } = {}) {
    super()
    this.connected = false
    this.failure = null
    this.requestTimeoutMs = requestTimeoutMs
    this.maxPending = maxPending
    this.pending = new Map()
    this.sequence = 0
    this.buffer = Buffer.alloc(0)
    this.socket = net.createConnection({ host, port })
    this.socket.setNoDelay(true)
    this.ready = new Promise((resolve, reject) => {
      this.rejectReady = reject
      this.socket.once('connect', () => {
        clearTimeout(this.connectTimer)
        this.connected = true
        resolve()
      })
    })
    this.ready.catch(() => {})
    this.connectTimer = setTimeout(() => {
      this.fail(new UpstreamError('UPSTREAM_UNAVAILABLE', '连接聊天服务超时'))
    }, connectTimeoutMs)
    this.socket.on('data', (chunk) => {
      try {
        this.buffer = Buffer.concat([this.buffer, chunk])
        while (this.buffer.length >= 20) {
          if (this.buffer.readUInt32BE() !== 0x4c434854 || this.buffer[4] !== 1)
            throw new Error('无效协议')
          const length = this.buffer.readUInt32BE(8)
          if (length > 65536) throw new Error('响应过大')
          if (this.buffer.length < 20 + length) break
          const id = this.buffer.readBigUInt64BE(12).toString(),
            type = this.buffer[5]
          const body = JSON.parse(this.buffer.subarray(20, 20 + length).toString())
          this.buffer = this.buffer.subarray(20 + length)
          if (type === 42) this.emit('event', body)
          else if (this.pending.has(id)) {
            const pending = this.pending.get(id)
            this.pending.delete(id)
            clearTimeout(pending.timer)
            pending.resolve(type === 7 ? { ok: false, error: body } : body)
          }
        }
      } catch {
        this.fail(new UpstreamError('UPSTREAM_UNAVAILABLE', '聊天服务返回了无效响应'))
      }
    })
    this.socket.on('error', () => {
      this.fail(new UpstreamError('UPSTREAM_UNAVAILABLE', '无法连接聊天服务'))
    })
    this.socket.on('close', () => {
      this.fail(new UpstreamError('UPSTREAM_UNAVAILABLE', '聊天服务连接已断开'))
      this.emit('closed')
    })
  }
  async call(op, params = {}, token = '', { timeoutMs = this.requestTimeoutMs } = {}) {
    await this.ready
    if (this.failure) throw this.failure
    if (this.socket.destroyed) throw new UpstreamError('UPSTREAM_UNAVAILABLE', '聊天服务连接已断开')
    if (this.pending.size >= this.maxPending)
      throw new UpstreamError('UPSTREAM_BUSY', '聊天服务连接繁忙，请稍后重试')
    const id = String(++this.sequence),
      frame = encode(id, { op, params, token })
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        // The server may still be processing this request. Retire the connection
        // instead of reusing its slot and exceeding the server's in-flight cap.
        this.fail(new UpstreamError('UPSTREAM_TIMEOUT', '聊天服务响应超时', 504))
      }, timeoutMs)
      this.pending.set(id, { resolve, reject, timer })
      this.socket.write(frame)
    })
  }
  fail(error) {
    if (this.failure) return
    this.failure = error
    this.connected = false
    clearTimeout(this.connectTimer)
    this.rejectReady(error)
    for (const p of this.pending.values()) {
      clearTimeout(p.timer)
      p.reject(error)
    }
    this.pending.clear()
    this.socket.destroy()
  }
  close() {
    this.fail(new UpstreamError('UPSTREAM_UNAVAILABLE', '聊天服务连接已关闭'))
  }
}
