import { eventUrl, getToken } from '../api/client'
import type { PlatformEvent } from '../types'
export function realtime(
  onEvent: (event: PlatformEvent) => void,
  onStatus: (connected: boolean) => void,
  onRevoked: () => void,
  onReady: () => Promise<void>,
) {
  let socket: WebSocket | undefined,
    retry: ReturnType<typeof setTimeout> | undefined,
    heartbeat: ReturnType<typeof setInterval> | undefined,
    stopped = false
  function connect() {
    if (stopped || !getToken()) return
    socket = new WebSocket(eventUrl())
    socket.onopen = () =>
      socket?.send(JSON.stringify({ id: 'resume', op: 'auth.resume', token: getToken() }))
    socket.onmessage = (e) => {
      const value = JSON.parse(e.data)
      if (value.id === 'resume') {
        if (!value.ok) {
          stopped = true
          onRevoked()
          socket?.close()
          return
        }
        onStatus(true)
        onReady().catch(() => {})
        clearInterval(heartbeat)
        heartbeat = setInterval(() => {
          if (socket?.readyState === WebSocket.OPEN)
            socket.send(JSON.stringify({ op: 'ping', id: 'heartbeat' }))
        }, 25000)
      } else if (value.event === 'session.revoked') {
        stopped = true
        onRevoked()
        socket?.close()
      } else if (value.event) onEvent(value)
    }
    socket.onclose = (e) => {
      clearInterval(heartbeat)
      onStatus(false)
      if (e.code === 4001) {
        stopped = true
        onRevoked()
      }
      if (!stopped) retry = setTimeout(connect, 2000)
    }
    socket.onerror = () => socket?.close()
  }
  connect()
  return () => {
    stopped = true
    clearTimeout(retry)
    clearInterval(heartbeat)
    socket?.close()
  }
}
