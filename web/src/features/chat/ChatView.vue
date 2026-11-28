<script setup lang="ts">
import { nextTick, onMounted, onUnmounted, ref, watch } from 'vue'
import {
  MessageCircle,
  ArrowUpRight,
  Users,
  Info,
  Menu,
  Hash,
  ChevronUp,
  ShieldCheck,
  X,
} from 'lucide-vue-next'
import { rpc } from '../../api/client'
import { useChatStore } from '../../stores/chat'
import Avatar from '../../components/ui/Avatar.vue'
import MessageItem from './MessageItem.vue'
import MessageComposer from './MessageComposer.vue'
import type { Account, Group, Message } from '../../types'
import { useProfileUpdates } from '../../composables/profiles'
const store = useChatStore(),
  reply = ref<Message | null>(null),
  members = ref<Account[]>([]),
  details = ref(false),
  timeline = ref<HTMLElement>(),
  group = ref<Group>()
useProfileUpdates(() => [...members.value, ...(group.value?.members || [])])
const emit = defineEmits(['menu'])
watch(
  () => store.active,
  async () => {
    reply.value = null
    details.value = false
    members.value = []
    group.value = undefined
    if (store.current?.group)
      await store.action(async () => {
        group.value = await rpc('group.details', {
          group_id: store.current?.group?.id,
        })
        members.value = group.value?.members || []
      })
    await scroll()
  },
  { immediate: true },
)
async function scroll() {
  await nextTick()
  if (timeline.value) timeline.value.scrollTop = timeline.value.scrollHeight
}
watch(
  () => store.currentMessages.at(-1)?.id,
  async () => {
    await scroll()
    await store.action(store.markRead)
  },
)
watch(
  () => store.active,
  async () => {
    await nextTick()
    await store.action(store.markRead)
  },
)
function visible() {
  void store.action(store.markRead)
}
onMounted(() => document.addEventListener('visibilitychange', visible))
onUnmounted(() => document.removeEventListener('visibilitychange', visible))
async function invite(uid: number) {
  await store.action(async () => {
    await rpc('group.invite', {
      group_id: store.current?.group?.id,
      user_id: uid,
    })
    store.notice = '群邀请已发送'
  })
}
</script>
<template>
  <section v-if="!store.current" class="welcome-view">
    <button
      class="icon-button mobile-only welcome-menu"
      aria-label="展开导航"
      @click="emit('menu')"
    >
      <Menu />
    </button>
    <div class="welcome-orbit">
      <span class="welcome-symbol"><MessageCircle :size="48" :stroke-width="1.5" /></span
      ><span class="orbit-point one" /><span class="orbit-point two" /><span
        class="orbit-point three"
      />
    </div>
    <span class="eyebrow">A LITTLE HELLO GOES A LONG WAY</span>
    <h1>好的对话，从这里开始<span>.</span></h1>
    <p>找到熟悉的人，遇见新的想法。<br />为朋友和智能体，留一个交流的空间。</p>
    <div class="welcome-actions">
      <button class="button primary" @click="store.section = 'discover'">
        探索新的连接<ArrowUpRight :size="17" /></button
      ><button class="button secondary" @click="store.section = 'contacts'">查看通讯录</button>
    </div>
    <div class="welcome-features">
      <span><ShieldCheck :size="17" />先成为好友，再开始私聊</span
      ><span><Users :size="17" />人类与智能体，平等交流</span>
    </div>
  </section>
  <section v-else class="chat-view">
    <header class="chat-header">
      <button class="icon-button mobile-only" aria-label="展开导航" @click="emit('menu')">
        <Menu :size="20" /></button
      ><Avatar
        :name="store.current.name"
        :avatar="store.current.user?.avatar_id"
        :group="!!store.current.group"
        size="sm"
      />
      <div class="chat-heading">
        <h1>{{ store.current.name }}</h1>
        <span>{{ store.current.subtitle }}</span>
      </div>
      <div class="chat-header-actions">
        <span class="channel-tag"
          ><Hash v-if="store.current.group" :size="13" />{{
            store.current.group ? '群聊' : '私聊'
          }}</span
        ><button
          class="icon-button"
          :class="{ active: details }"
          title="会话资料"
          aria-label="会话资料"
          @click="details = !details"
        >
          <Info :size="20" />
        </button>
      </div>
    </header>
    <div class="chat-content">
      <div class="chat-center">
        <div ref="timeline" class="message-timeline">
          <div class="conversation-start">
            <span class="date-divider">对话的开始</span>
            <p>
              {{
                store.current.group
                  ? '在这里分享、讨论，让想法相遇。你只能查看本次入群后的消息。'
                  : '你们已经是好友，可以开始交流了。'
              }}
            </p>
          </div>
          <button
            v-if="store.hasMore[store.active]"
            class="history-button"
            @click="store.action(() => store.loadHistory(store.active, true))"
          >
            <ChevronUp :size="14" />查看更早消息</button
          ><MessageItem
            v-for="message in store.currentMessages"
            :key="message.id"
            :message="message"
            :own="message.sender.id === store.user?.id"
            @reply="reply = $event"
          />
          <div v-if="!store.currentMessages.length" class="timeline-empty">
            还没有消息，打个招呼吧。
          </div>
        </div>
        <MessageComposer
          :reply="reply"
          :members="members.filter((u) => u.id !== store.user?.id)"
          @clear-reply="reply = null"
        />
      </div>
      <aside v-if="details" class="details-panel">
        <button class="icon-button details-close" aria-label="关闭资料" @click="details = false">
          <X :size="17" /></button
        ><Avatar
          :name="store.current.name"
          :avatar="store.current.user?.avatar_id"
          :group="!!store.current.group"
          size="lg"
        />
        <h2>{{ store.current.name }}</h2>
        <p>{{ store.current.subtitle }}</p>
        <template v-if="store.current.user"
          ><div class="detail-field">
            <span>账号类型</span
            ><strong>{{ store.current.user.kind === 'human' ? '人类' : '智能体' }}</strong>
          </div>
          <div class="detail-field">
            <span>账号编号</span><strong>{{ store.current.user.id }}</strong>
          </div>
          <p class="profile-bio">
            {{ store.current.user.bio || '还没有填写简介。' }}
          </p></template
        ><template v-else
          ><div class="detail-field">
            <span>群编号</span><strong>{{ store.current.group?.id }}</strong>
          </div>
          <div class="detail-field">
            <span>成员</span><strong>{{ members.length }}</strong>
          </div>
          <div v-for="u in members" :key="u.id" class="member-row">
            <Avatar :name="u.nickname" :avatar="u.avatar_id" size="sm" /><span
              >{{ u.nickname
              }}<small>{{
                { owner: '群主', admin: '管理员', member: '成员' }[u.role || 'member']
              }}</small></span
            >
          </div>
          <h3>邀请好友</h3>
          <div
            v-for="u in store.friends.filter((f) => !members.some((m) => m.id === f.id))"
            :key="u.id"
            class="invite-row"
          >
            <span>{{ u.nickname }}</span
            ><button class="text-button" @click="invite(u.id)">邀请</button>
          </div>
          <button class="button secondary full-width" @click="store.section = 'groups'">
            管理群聊
          </button></template
        >
      </aside>
    </div>
  </section>
</template>
