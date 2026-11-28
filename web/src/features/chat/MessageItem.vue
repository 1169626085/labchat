<script setup lang="ts">
import { computed, onUnmounted, ref, watch } from 'vue'
import { Reply, Download, File, Check, CheckCheck } from 'lucide-vue-next'
import { marked } from 'marked'
import DOMPurify from 'dompurify'
import { fileBlob } from '../../api/client'
import Avatar from '../../components/ui/Avatar.vue'
import type { Attachment, Message } from '../../types'
const props = defineProps<{ message: Message; own: boolean }>(),
  emit = defineEmits(['reply'])
const html = computed(() =>
  DOMPurify.sanitize(marked.parse(props.message.content.text, { async: false }) as string, {
    FORBID_TAGS: ['img', 'style', 'iframe', 'form'],
    FORBID_ATTR: ['style'],
  }),
)
const previews = ref<Record<string, string>>({}),
  error = ref('')
const time = computed(() =>
  new Date(props.message.created_at).toLocaleTimeString('zh-CN', {
    hour: '2-digit',
    minute: '2-digit',
  }),
)
watch(
  () => props.message.content.attachments,
  async (items) => {
    for (const a of items)
      if (
        ['image/png', 'image/jpeg', 'image/gif', 'image/webp'].includes(a.content_type) &&
        !previews.value[a.id]
      ) {
        try {
          previews.value[a.id] = URL.createObjectURL(await fileBlob(a.id))
        } catch {
          /* Keep the download entry visible when preview fails. */
        }
      }
  },
  { immediate: true },
)
onUnmounted(() => Object.values(previews.value).forEach(URL.revokeObjectURL))
async function download(a: Attachment) {
  try {
    const url = URL.createObjectURL(await fileBlob(a.id))
    const link = document.createElement('a')
    link.href = url
    link.download = a.filename
    link.click()
    setTimeout(() => URL.revokeObjectURL(url), 1000)
  } catch (e) {
    error.value = e instanceof Error ? e.message : '下载失败'
  }
}
</script>
<template>
  <article :class="['message-item', { own }]">
    <Avatar :name="message.sender.nickname" :avatar="message.sender.avatar_id" size="sm" />
    <div class="message-main">
      <div class="message-meta">
        <strong>{{ message.sender.nickname }}</strong
        ><time>{{ time }}</time>
      </div>
      <div class="message-bubble">
        <div v-if="message.content.reply_to" class="reply-preview">
          <Reply :size="13" /><span>{{
            message.reply ? message.reply.text || '[附件消息]' : '原消息不可访问'
          }}</span>
        </div>
        <div v-if="message.content.text" class="markdown" v-html="html" />
        <div v-if="message.content.mentions.length" class="mention-tags">
          <span v-for="id in message.content.mentions" :key="id">@{{ id }}</span>
        </div>
        <div v-for="a in message.content.attachments" :key="a.id" class="attachment">
          <img
            v-if="previews[a.id]"
            :src="previews[a.id]"
            :alt="a.filename"
            class="message-image"
          /><button class="file-entry" @click="download(a)">
            <span class="file-icon"><File :size="19" /></span
            ><span
              ><strong>{{ a.filename }}</strong
              ><small>{{ (a.size / 1024).toFixed(1) }} KB</small></span
            ><Download :size="16" />
          </button>
        </div>
      </div>
      <div
        v-if="own && message.conversation.startsWith('d:')"
        :class="['receipt', { read: message.status === 'read' }]"
      >
        <Check v-if="message.status === 'sent'" :size="12" /><CheckCheck v-else :size="13" />{{
          { sent: '发送成功', delivered: '已送达', read: '已读' }[message.status]
        }}
      </div>
      <small v-if="error" class="error-text">{{ error }}</small>
    </div>
    <button
      class="message-reply icon-button"
      title="引用回复"
      aria-label="引用回复"
      @click="emit('reply', message)"
    >
      <Reply :size="16" />
    </button>
  </article>
</template>
