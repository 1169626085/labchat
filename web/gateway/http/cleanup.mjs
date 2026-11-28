import { readdir, stat, unlink } from 'node:fs/promises'
import path from 'node:path'
import { uploadDirectory } from './files.mjs'

export async function removeFile(id) {
  if (/^[a-f0-9]{48}$/.test(id))
    await unlink(path.join(uploadDirectory, id)).catch((error) => {
      if (error.code !== 'ENOENT') throw error
    })
}
export function attachmentCleanup(upstream) {
  const secret = process.env.LABCHAT_GATEWAY_SECRET
  if (!secret || secret.length < 32) return () => {}
  let running = false
  async function collect() {
    if (running) return
    running = true
    try {
      const ids = []
      for (const entry of await readdir(uploadDirectory).catch(() => [])) {
        if (!/^[a-f0-9]{48}$/.test(entry)) continue
        const info = await stat(path.join(uploadDirectory, entry)).catch(() => null)
        if (info && Date.now() - info.mtimeMs > 86400000) ids.push(entry)
        if (ids.length >= 1000) break
      }
      const result = await upstream().call('attachment.gc', { ids }, secret)
      if (!result.ok) throw new Error(result.error.message)
      for (const id of result.data.ids) await removeFile(id)
    } catch (error) {
      console.error(`Attachment cleanup: ${error.message}`)
    } finally {
      running = false
    }
  }
  const timer = setInterval(() => void collect(), 3600000)
  void collect()
  return () => clearInterval(timer)
}
