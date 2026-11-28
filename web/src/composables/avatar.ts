import { ref, watch } from 'vue'
import { avatarBlob } from '../api/client'

interface ImageEntry {
  users: number
  url: string
  ready: Promise<string>
}
const images = new Map<string, ImageEntry>()

// A sender can appear in dozens of messages. Share its in-flight request and
// release the blob once the last visible avatar stops using it.
function acquire(id: string) {
  let entry = images.get(id)
  if (!entry) {
    const created: ImageEntry = { users: 0, url: '', ready: Promise.resolve('') }
    created.ready = avatarBlob(id).then((blob) => {
      if (created.users) created.url = URL.createObjectURL(blob)
      return created.url
    })
    entry = created
    images.set(id, entry)
  }
  entry.users++
  const active = entry
  return {
    ready: active.ready,
    release() {
      if (--active.users === 0) {
        images.delete(id)
        if (active.url) URL.revokeObjectURL(active.url)
      }
    },
  }
}

export function useAvatar(id: () => string | undefined) {
  const source = ref('')
  watch(
    id,
    (value, _, cleanup) => {
      source.value = ''
      if (!value || !/^[a-f0-9]{48}$/.test(value)) return
      const image = acquire(value)
      let cancelled = false
      cleanup(() => {
        cancelled = true
        image.release()
      })
      image.ready
        .then((url) => {
          if (!cancelled) source.value = url
        })
        .catch(() => {})
    },
    { immediate: true },
  )
  return source
}
