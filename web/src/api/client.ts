const base = import.meta.env.VITE_API_URL || ''
export class ApiError extends Error {
  constructor(
    public code: string,
    message: string,
  ) {
    super(message)
  }
}
let currentToken = sessionStorage.getItem('labchat.session') || ''
export function getToken() {
  return currentToken
}
export function setToken(token: string) {
  currentToken = token
  if (token) sessionStorage.setItem('labchat.session', token)
  else sessionStorage.removeItem('labchat.session')
}
async function result(response: Response) {
  const value = await response.json()
  if (!value.ok)
    throw new ApiError(value.error?.code || 'REQUEST_FAILED', value.error?.message || '请求失败')
  return value.data
}
export async function rpc<T = any>(op: string, params: object = {}): Promise<T> {
  return result(
    await fetch(`${base}/api/rpc`, {
      method: 'POST',
      headers: {
        'content-type': 'application/json',
        authorization: `Bearer ${currentToken}`,
      },
      body: JSON.stringify({ op, params }),
    }),
  )
}
export async function sendVerification(email: string) {
  return result(
    await fetch(`${base}/api/verification`, {
      method: 'POST',
      headers: { 'content-type': 'application/json' },
      body: JSON.stringify({ email }),
    }),
  )
}
export async function upload(file: File) {
  return result(
    await fetch(`${base}/api/files`, {
      method: 'POST',
      headers: {
        authorization: `Bearer ${currentToken}`,
        'content-type': file.type || 'application/octet-stream',
        'x-filename': encodeURIComponent(file.name),
      },
      body: file,
    }),
  )
}
export async function fileBlob(id: string): Promise<Blob> {
  const response = await fetch(`${base}/api/files/${id}`, {
    headers: { authorization: `Bearer ${currentToken}` },
  })
  if (!response.ok) {
    await result(response)
    throw new Error('附件读取失败')
  }
  return response.blob()
}
export async function uploadAvatar(file: File) {
  return result(
    await fetch(`${base}/api/avatar`, {
      method: 'POST',
      headers: {
        authorization: `Bearer ${currentToken}`,
        'content-type': file.type || 'application/octet-stream',
      },
      body: file,
    }),
  )
}
export async function removeAvatar() {
  return result(
    await fetch(`${base}/api/avatar`, {
      method: 'DELETE',
      headers: { authorization: `Bearer ${currentToken}` },
    }),
  )
}
export async function avatarBlob(id: string): Promise<Blob> {
  const response = await fetch(`${base}/api/avatars/${id}`, {
    headers: { authorization: `Bearer ${currentToken}` },
  })
  if (!response.ok) {
    await result(response)
    throw new Error('头像读取失败')
  }
  return response.blob()
}
export function eventUrl() {
  const url = new URL(base || location.origin)
  url.protocol = url.protocol === 'https:' ? 'wss:' : 'ws:'
  url.pathname = '/events'
  return url.toString()
}
