import { performance } from 'node:perf_hooks'
import { Upstream, UpstreamError } from './tcp.mjs'

function integer(env, name, fallback, maximum) {
  const value = env[name] === undefined ? fallback : Number(env[name])
  if (!Number.isSafeInteger(value) || value < 1 || value > maximum)
    throw new Error(`${name} 必须是 1–${maximum} 之间的整数`)
  return value
}

export function poolConfiguration(env = process.env) {
  return {
    size: integer(env, 'LABCHAT_UPSTREAM_POOL_SIZE', 4, 32),
    // C++ permits 32 per connection; leave room below that limit.
    maxPending: integer(env, 'LABCHAT_UPSTREAM_MAX_INFLIGHT', 24, 24),
    queueCapacity: integer(env, 'LABCHAT_UPSTREAM_QUEUE_CAPACITY', 256, 4096),
    queueTimeoutMs: integer(env, 'LABCHAT_UPSTREAM_QUEUE_TIMEOUT_MS', 2000, 30000),
    requestTimeoutMs: integer(env, 'LABCHAT_UPSTREAM_REQUEST_TIMEOUT_MS', 15000, 30000),
    connectTimeoutMs: integer(env, 'LABCHAT_UPSTREAM_CONNECT_TIMEOUT_MS', 3000, 30000),
  }
}

export class UpstreamPool {
  constructor(options = {}) {
    const config = { ...poolConfiguration(), ...options }
    this.config = config
    this.slots = Array.from({ length: config.size }, () => ({ tcp: null, active: 0, retryAt: 0 }))
    this.queue = []
    this.closed = false
    this.draining = false
    this.counters = {
      accepted: 0,
      completed: 0,
      failed: 0,
      rejected: 0,
      expired: 0,
      aborted: 0,
      peakQueued: 0,
      peakActive: 0,
    }
  }

  get stats() {
    return {
      connections: this.slots.filter((s) => s.tcp).length,
      connected: this.slots.filter((s) => s.tcp?.connected).length,
      in_flight: this.slots.reduce((n, s) => n + s.active, 0),
      queued: this.queue.length,
      active_limit: this.config.size * this.config.maxPending,
      queue_capacity: this.config.queueCapacity,
      ...this.counters,
    }
  }

  get ready() {
    if (this.closed) return Promise.reject(this.closedError())
    this.connect()
    const connections = this.slots.flatMap((s) => (s.tcp ? [s.tcp.ready] : []))
    return Promise.any(connections).catch(() => {
      throw new UpstreamError('UPSTREAM_UNAVAILABLE', '无法连接聊天服务')
    })
  }

  closedError() {
    return new UpstreamError('UPSTREAM_UNAVAILABLE', '网关上游连接池已关闭')
  }

  connect() {
    if (this.closed) return
    const now = performance.now()
    for (const slot of this.slots) {
      if (slot.tcp || slot.active || now < slot.retryAt) continue
      const tcp = new Upstream(this.config)
      slot.tcp = tcp
      tcp.ready.then(
        () => this.drain(),
        () => {},
      )
      tcp.once('closed', () => {
        if (slot.tcp !== tcp) return
        slot.tcp = null
        slot.retryAt = performance.now() + 250
        this.drain()
      })
    }
  }

  call(op, params = {}, token = '', { signal } = {}) {
    if (this.closed) return Promise.reject(this.closedError())
    if (signal?.aborted)
      return Promise.reject(new UpstreamError('UPSTREAM_ABORTED', '请求已取消', 499))
    this.drain()
    if (this.queue.length >= this.config.queueCapacity) {
      this.counters.rejected++
      return Promise.reject(new UpstreamError('UPSTREAM_QUEUE_FULL', '服务繁忙，请稍后重试'))
    }
    return new Promise((resolve, reject) => {
      const job = {
        op,
        params,
        token,
        queued: true,
        settled: false,
        deadline: performance.now() + this.config.requestTimeoutMs,
        queueDeadline:
          performance.now() + Math.min(this.config.queueTimeoutMs, this.config.requestTimeoutMs),
      }
      job.settle = (error, result) => {
        if (job.settled) return
        job.settled = true
        clearTimeout(job.timer)
        signal?.removeEventListener('abort', job.abort)
        if (error) reject(error)
        else resolve(result)
      }
      job.abort = () => {
        this.counters.aborted++
        if (job.queued) this.remove(job)
        // Sent work cannot be undone. Keep its connection slot until its reply
        // or connection failure; never resubmit it on another connection.
        job.settle(new UpstreamError('UPSTREAM_ABORTED', '请求已取消', 499))
      }
      signal?.addEventListener('abort', job.abort, { once: true })
      job.timer = setTimeout(
        () => {
          this.remove(job)
          this.counters.expired++
          job.settle(new UpstreamError('UPSTREAM_QUEUE_TIMEOUT', '等待聊天服务超时，请稍后重试'))
        },
        Math.min(this.config.queueTimeoutMs, this.config.requestTimeoutMs),
      )
      this.queue.push(job)
      this.counters.accepted++
      this.drain()
      this.counters.peakQueued = Math.max(this.counters.peakQueued, this.queue.length)
    })
  }

  remove(job) {
    const index = this.queue.indexOf(job)
    if (index !== -1) this.queue.splice(index, 1)
    job.queued = false
    if (!this.queue.length) clearTimeout(this.retryTimer)
  }

  drain() {
    if (this.closed || this.draining || !this.queue.length) return
    this.draining = true
    try {
      clearTimeout(this.retryTimer)
      this.connect()
      while (this.queue.length) {
        const slot = this.slots
          .filter((s) => s.tcp?.connected && !s.tcp.failure && s.active < this.config.maxPending)
          .sort((a, b) => a.active - b.active)[0]
        if (!slot) break
        const job = this.queue.shift()
        job.queued = false
        clearTimeout(job.timer)
        const remaining = job.deadline - performance.now()
        if (remaining <= 0 || performance.now() >= job.queueDeadline) {
          this.counters.expired++
          job.settle(new UpstreamError('UPSTREAM_QUEUE_TIMEOUT', '等待聊天服务超时，请稍后重试'))
          continue
        }
        slot.active++
        this.counters.peakActive = Math.max(this.counters.peakActive, this.stats.in_flight)
        slot.tcp
          .call(job.op, job.params, job.token, { timeoutMs: remaining })
          .then(
            (result) => {
              this.counters.completed++
              job.settle(null, result)
            },
            (error) => {
              this.counters.failed++
              job.settle(error)
            },
          )
          .finally(() => {
            slot.active--
            this.drain()
          })
      }
      if (this.queue.length && this.slots.some((s) => !s.tcp))
        this.retryTimer = setTimeout(() => this.drain(), 250)
    } finally {
      this.draining = false
    }
  }

  close() {
    if (this.closed) return
    this.closed = true
    clearTimeout(this.retryTimer)
    for (const job of this.queue) {
      job.queued = false
      job.settle(this.closedError())
    }
    this.queue = []
    for (const slot of this.slots) slot.tcp?.close()
  }
}
