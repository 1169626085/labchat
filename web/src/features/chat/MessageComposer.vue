<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { Paperclip, Send, AtSign, X, LoaderCircle, Reply, File } from 'lucide-vue-next'
import { upload, rpc } from '../../api/client'
import { useChatStore } from '../../stores/chat'
import type { Account, Attachment, Message } from '../../types'
const props = defineProps<{ reply: Message | null; members: Account[] }>(),
  emit = defineEmits(['clear-reply'])
const store = useChatStore(),
  draft = ref(''),
  attachments = ref<Attachment[]>([]),
  mentions = ref<number[]>([]),
  mentionMenu = ref(false),
  busy = ref(false),
  input = ref<HTMLInputElement>(),
  clientId = ref(crypto.randomUUID())
const canSend = computed(() => !busy.value && !!(draft.value.trim() || attachments.value.length))
watch(
  () => store.active,
  () => {
    draft.value = ''
    attachments.value = []
    mentions.value = []
    clientId.value = crypto.randomUUID()
    emit('clear-reply')
  },
)
async function files(event: Event) {
  const selected = (event.target as HTMLInputElement).files
  if (!selected) return
  busy.value = true
  await store.action(async () => {
    for (const f of Array.from(selected)) {
      if (attachments.value.length >= 8) throw new Error('每条消息最多 8 个附件')
      attachments.value.push(await upload(f))
    }
  })
  busy.value = false
  if (input.value) input.value.value = ''
}
async function remove(a: Attachment) {
  attachments.value = attachments.value.filter((item) => item.id !== a.id)
  await store.action(() => rpc('attachment.discard', { id: a.id }))
}
async function send() {
  if (!canSend.value) return
  busy.value = true
  const result = await store.action(() =>
    store.send(
      draft.value.trim(),
      attachments.value.map((a) => a.id),
      props.reply?.id || 0,
      mentions.value,
      clientId.value,
    ),
  )
  if (result) {
    draft.value = ''
    attachments.value = []
    mentions.value = []
    clientId.value = crypto.randomUUID()
    emit('clear-reply')
  }
  busy.value = false
}
function mention(u: Account) {
  if (!mentions.value.includes(u.id)) mentions.value.push(u.id)
  draft.value += `@${u.nickname} `
  mentionMenu.value = false
}
</script>
<template>
  <div class="composer-wrap">
    <div class="composer">
      <div v-if="reply" class="composer-reply">
        <Reply :size="15" /><span
          >回复 {{ reply.sender.nickname }}：{{ reply.content.text || '[附件]' }}</span
        ><button class="icon-button" aria-label="取消引用" @click="emit('clear-reply')">
          <X :size="15" />
        </button>
      </div>
      <div v-if="attachments.length" class="composer-attachments">
        <span v-for="a in attachments" :key="a.id"
          ><File :size="14" />{{ a.filename
          }}<button aria-label="移除附件" @click="remove(a)">
            <X :size="13" /></button
        ></span>
      </div>
      <textarea
        v-model="draft"
        :placeholder="`发送消息给 ${store.current?.name || '会话'}…`"
        aria-label="消息内容"
        rows="2"
        maxlength="4096"
        @keydown.enter.exact.prevent="send"
      />
      <div class="composer-toolbar">
        <div>
          <input
            ref="input"
            class="visually-hidden"
            type="file"
            multiple
            aria-label="上传附件"
            @change="files"
          /><button
            class="icon-button"
            title="发送图片或文件"
            aria-label="发送图片或文件"
            :disabled="busy"
            @click="input?.click()"
          >
            <Paperclip :size="19" />
          </button>
          <div v-if="members.length" class="mention-picker">
            <button
              class="icon-button"
              title="提及群成员"
              aria-label="提及群成员"
              @click="mentionMenu = !mentionMenu"
            >
              <AtSign :size="19" />
            </button>
            <div v-if="mentionMenu" class="mention-menu">
              <button v-for="u in members" :key="u.id" @click="mention(u)">
                {{ u.nickname }}<small>@{{ u.username }}</small>
              </button>
            </div>
          </div>
          <span class="composer-format">Markdown</span>
        </div>
        <button class="send-button" :disabled="!canSend" @click="send">
          <LoaderCircle v-if="busy" class="spin" :size="16" /><Send v-else :size="16" /><span
            >发送</span
          >
        </button>
      </div>
    </div>
    <div class="composer-hint">Enter 发送 · Shift + Enter 换行<span>让对话自然发生</span></div>
  </div>
</template>
