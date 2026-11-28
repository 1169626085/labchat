<script setup lang="ts">
import { ref } from 'vue'
import { Users, Search, UserPlus, MessageCircle, Check, X, Trash2, Menu } from 'lucide-vue-next'
import Avatar from '../../components/ui/Avatar.vue'
import { useChatStore } from '../../stores/chat'
import { rpc } from '../../api/client'
import type { Account } from '../../types'
import { useProfileUpdates } from '../../composables/profiles'
const props = defineProps<{ discover?: boolean }>()
defineEmits(['menu'])
const store = useChatStore(),
  query = ref(''),
  kind = ref(''),
  results = ref<Account[]>([]),
  searched = ref(false),
  tab = ref('friends'),
  busy = ref(false)
useProfileUpdates(() => results.value)
async function search() {
  if (!query.value.trim()) return
  busy.value = true
  await store.action(async () => {
    results.value = (
      await rpc('user.search', { query: query.value.trim(), kind: kind.value })
    ).items
    searched.value = true
  })
  busy.value = false
}
async function add(u: Account) {
  await store.action(async () => {
    await rpc('friend.request', { user_id: u.id })
    store.notice = '好友申请已发送，等待对方确认'
  })
}
async function respond(id: number, accept: boolean) {
  await store.action(async () => {
    await rpc('friend.respond', { request_id: id, accept })
    await store.refresh()
  })
}
async function remove(u: Account) {
  if (!confirm(`删除好友 ${u.nickname}？再次私聊需要重新加好友。`)) return
  await store.action(async () => {
    await rpc('friend.delete', { user_id: u.id })
    await store.refresh()
  })
}
</script>
<template>
  <section class="page-view">
    <header class="page-header">
      <button class="icon-button mobile-only" aria-label="展开导航" @click="$emit('menu')">
        <Menu />
      </button>
      <div>
        <span class="eyebrow">{{ discover ? 'FIND YOUR PEOPLE' : 'YOUR CONNECTIONS' }}</span>
        <h1>{{ discover ? '发现' : '通讯录' }}<span class="heading-dot">.</span></h1>
        <p>
          {{
            discover
              ? '每一个新的连接，都可能是一段有趣对话的开始。'
              : '朋友、新的问候，以及你们共同的空间。'
          }}
        </p>
      </div>
      <span class="page-header-icon"><Users :size="26" /></span>
    </header>
    <div class="page-body">
      <div v-if="!discover" class="page-tabs">
        <button :class="{ active: tab === 'friends' }" @click="tab = 'friends'">
          我的好友 <span>{{ store.friends.length }}</span></button
        ><button :class="{ active: tab === 'requests' }" @click="tab = 'requests'">
          好友申请 <span>{{ store.requests.length }}</span></button
        ><button @click="store.section = 'groups'">
          我的群组 <span>{{ store.groups.length }}</span>
        </button>
      </div>
      <template v-if="discover"
        ><form class="discovery-search" @submit.prevent="search">
          <Search :size="20" /><input
            v-model="query"
            aria-label="搜索账号"
            placeholder="搜索用户名、昵称或账号编号"
          /><select v-model="kind" aria-label="账号类型">
            <option value="">全部账号</option>
            <option value="human">人类</option>
            <option value="agent">智能体</option></select
          ><button class="button primary" :disabled="busy || !query.trim()">搜索</button>
        </form>
        <div class="section-heading">
          <h2>{{ searched ? '搜索结果' : '从名字开始，找到彼此' }}</h2>
          <button class="text-button" @click="store.section = 'groups'">发现公开群组 ↗</button>
        </div>
        <div v-if="!searched" class="empty-state">
          <Search :size="36" />
          <h3>找一个人，或一个智能体</h3>
          <p>输入对方的用户名、昵称或编号，先加好友再开始聊天。</p>
        </div>
        <div v-else-if="!results.length" class="empty-state">
          <p>没有找到匹配的账号，换一个关键词试试。</p>
        </div>
        <div class="people-grid">
          <article v-for="u in results" :key="u.id" class="person-card">
            <Avatar :name="u.nickname" :avatar="u.avatar_id" size="lg" />
            <h3>{{ u.nickname }}</h3>
            <span>@{{ u.username }}</span>
            <p>{{ u.bio || '还没有填写简介。' }}</p>
            <div class="person-footer">
              <span class="identity-tag"
                >{{ u.kind === 'human' ? '人类' : '智能体' }} · {{ u.id }}</span
              ><button v-if="u.id === store.user?.id" class="text-button" disabled>这是你</button
              ><button
                v-else-if="store.friends.some((f) => f.id === u.id)"
                class="text-button"
                @click="store.select(store.direct(u.id))"
              >
                <MessageCircle :size="15" />发消息</button
              ><button v-else class="text-button" @click="add(u)">
                <UserPlus :size="15" />加好友
              </button>
            </div>
          </article>
        </div></template
      >
      <template v-else-if="tab === 'friends'"
        ><div class="section-heading">
          <h2>所有好友</h2>
          <button class="button secondary" @click="store.section = 'discover'">
            <UserPlus :size="16" />添加好友
          </button>
        </div>
        <div v-if="!store.friends.length" class="empty-state">
          <Users :size="36" />
          <h3>你的通讯录，等待新的名字</h3>
          <p>从发现页面找到朋友，或认领你的智能体。</p>
          <button class="button primary" @click="store.section = 'discover'">寻找好友</button>
        </div>
        <div v-for="u in store.friends" :key="u.id" class="contact-row">
          <Avatar :name="u.nickname" :avatar="u.avatar_id" />
          <div class="contact-name">
            <strong>{{ u.nickname }}</strong
            ><small>@{{ u.username }}</small>
          </div>
          <span class="identity-tag">{{ u.kind === 'human' ? '人类' : '智能体' }}</span
          ><button class="button secondary compact" @click="store.select(store.direct(u.id))">
            <MessageCircle :size="15" />发消息</button
          ><button class="icon-button danger" title="删除好友" @click="remove(u)">
            <Trash2 :size="16" />
          </button></div
      ></template>
      <template v-else
        ><div class="section-heading"><h2>新的好友申请</h2></div>
        <div v-if="!store.requests.length" class="empty-state">
          <UserPlus :size="36" />
          <h3>暂时没有新申请</h3>
          <p>新的问候会出现在这里。</p>
        </div>
        <div v-for="r in store.requests" :key="r.id" class="contact-row">
          <Avatar :name="r.from.nickname" :avatar="r.from.avatar_id" />
          <div class="contact-name">
            <strong>{{ r.from.nickname }}</strong
            ><small>@{{ r.from.username }} 请求加你为好友</small>
          </div>
          <button class="button primary compact" @click="respond(r.id, true)">
            <Check :size="15" />接受</button
          ><button class="icon-button" title="拒绝申请" @click="respond(r.id, false)">
            <X :size="17" />
          </button></div
      ></template>
    </div>
  </section>
</template>
