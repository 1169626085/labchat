import { mkdir, writeFile, stat } from 'node:fs/promises'
import { createReadStream } from 'node:fs'
import { pipeline } from 'node:stream/promises'
import path from 'node:path'
import sharp from 'sharp'
import { uploadDirectory } from './files.mjs'
import { removeFile } from './cleanup.mjs'

const maxBytes = 5 * 1024 * 1024
const formats = new Set(['png', 'jpeg', 'webp', 'gif'])
let uploading = 0

async function retire(id) {
  if (id) await removeFile(id).catch(() => {}) // Orphan files are retried by hourly cleanup.
}

export async function avatars(request, response, upstream, token) {
  const url = new URL(request.url, 'http://localhost')
  if (request.method === 'DELETE' && url.pathname === '/api/avatar') {
    const result = await upstream.call('account.avatar', { id: '' }, token)
    if (!result.ok) return result
    await retire(result.data.retired_id)
    return { ok: true, data: result.data.user }
  }
  if (request.method === 'POST' && url.pathname === '/api/avatar') {
    const session = await upstream.call('account.me', {}, token)
    if (!session.ok) return session
    const size = Number(request.headers['content-length'])
    if (!Number.isSafeInteger(size) || size <= 0 || size > maxBytes)
      throw new Error('头像图片不能超过 5 MB')
    if (uploading >= 4) throw new Error('头像上传繁忙，请稍后重试')
    uploading++
    let id
    try {
      const chunks = []
      let received = 0
      for await (const chunk of request) {
        received += chunk.length
        if (received > size) throw new Error('图片大小不匹配')
        chunks.push(chunk)
      }
      if (received !== size) throw new Error('图片上传不完整')
      let image
      try {
        const input = sharp(Buffer.concat(chunks), {
          limitInputPixels: 20000000,
          failOn: 'warning',
        })
        const info = await input.metadata()
        if (!formats.has(info.format)) throw new Error('Unsupported image')
        image = await input
          .rotate()
          .resize(512, 512, { fit: 'cover' })
          .webp({ quality: 85 })
          .toBuffer()
      } catch {
        throw new Error('请选择有效的 JPG、PNG、WebP 或 GIF 图片，像素不超过 2000 万')
      }
      if (image.length > 1024 * 1024) throw new Error('图片处理后仍过大，请换一张图片')
      const staged = await upstream.call(
        'attachment.create',
        {
          filename: 'avatar.webp',
          content_type: 'image/webp',
          size: image.length,
          purpose: 'avatar',
        },
        token,
      )
      if (!staged.ok) return staged
      id = staged.data.id
      await mkdir(uploadDirectory, { recursive: true })
      await writeFile(path.join(uploadDirectory, id), image, { flag: 'wx', mode: 0o600 })
      const result = await upstream.call('account.avatar', { id }, token)
      if (!result.ok) throw new Error(result.error.message)
      id = undefined
      await retire(result.data.retired_id)
      return { ok: true, data: result.data.user }
    } catch (error) {
      if (id) {
        // A disconnected RPC may have committed. Only remove a file after the
        // server confirms that it is unused; active avatars cannot be discarded.
        const discarded = await upstream.call('attachment.discard', { id }, token).catch(() => null)
        if (discarded?.ok) await retire(id)
      }
      throw error
    } finally {
      uploading--
    }
  }
  if (request.method === 'GET' && /^\/api\/avatars\/[a-f0-9]{48}$/.test(url.pathname)) {
    const id = url.pathname.split('/').pop()
    const result = await upstream.call('avatar.get', { id }, token)
    if (!result.ok) return result
    const target = path.join(uploadDirectory, id)
    await stat(target)
    response.writeHead(200, {
      'content-type': 'image/webp',
      'content-length': result.data.size,
      'cache-control': 'private, max-age=86400, immutable',
      'x-content-type-options': 'nosniff',
    })
    await pipeline(createReadStream(target), response)
    return null
  }
  throw new Error('无效的头像请求')
}
