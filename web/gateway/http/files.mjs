import { mkdir, open, unlink, stat } from 'node:fs/promises'
import { createReadStream } from 'node:fs'
import { pipeline } from 'node:stream/promises'
import path from 'node:path'
import { fileURLToPath } from 'node:url'
export const uploadDirectory = path.resolve(
  process.env.LABCHAT_UPLOAD_DIR ||
    fileURLToPath(new URL('../../../data/uploads/', import.meta.url)),
)
const imageTypes = new Set(['image/png', 'image/jpeg', 'image/webp', 'image/gif'])
export async function files(request, response, upstream, token) {
  await mkdir(uploadDirectory, { recursive: true })
  const url = new URL(request.url, 'http://localhost')
  if (request.method === 'POST' && url.pathname === '/api/files') {
    const size = Number(request.headers['content-length']),
      filename = decodeURIComponent(request.headers['x-filename'] || 'file')
        .replace(/[\r\n\0]/g, '')
        .slice(0, 255)
    if (!Number.isSafeInteger(size) || size <= 0 || size > 10 * 1024 * 1024)
      throw new Error('文件大小需在 1 字节至 10 MiB 之间')
    const content_type = request.headers['content-type'] || 'application/octet-stream'
    const result = await upstream.call('attachment.create', { filename, content_type, size }, token)
    if (!result.ok) return result
    const target = path.join(uploadDirectory, result.data.id)
    let handle
    try {
      handle = await open(target, 'wx', 0o600)
      let received = 0
      for await (const chunk of request) {
        received += chunk.length
        if (received > size) throw new Error('文件大小不匹配')
        await handle.writeFile(chunk)
      }
      if (received !== size) throw new Error('文件上传不完整')
      await handle.close()
      return result
    } catch (error) {
      await handle?.close().catch(() => {})
      await unlink(target).catch(() => {})
      await upstream.call('attachment.discard', { id: result.data.id }, token).catch(() => {})
      throw error
    }
  }
  if (request.method === 'GET' && /^\/api\/files\/[a-f0-9]{48}$/.test(url.pathname)) {
    const id = url.pathname.split('/').pop(),
      result = await upstream.call('attachment.get', { id }, token)
    if (!result.ok) return result
    const target = path.join(uploadDirectory, id)
    await stat(target)
    const inline =
      imageTypes.has(result.data.content_type) && url.searchParams.get('download') !== '1'
    response.writeHead(200, {
      'content-type': inline ? result.data.content_type : 'application/octet-stream',
      'content-length': result.data.size,
      'content-disposition': `${inline ? 'inline' : 'attachment'}; filename*=UTF-8''${encodeURIComponent(result.data.filename)}`,
      'cache-control': 'private, no-store',
      'x-content-type-options': 'nosniff',
    })
    await pipeline(createReadStream(target), response)
    return null
  }
  throw new Error('无效的文件请求')
}
