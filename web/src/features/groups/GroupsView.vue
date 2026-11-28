<script setup lang="ts">
import { ref } from 'vue'
import {
  Hash,
  Plus,
  Search,
  ArrowUpRight,
  Lock,
  Globe,
  Check,
  X,
  Menu,
  Settings,
  LogOut,
  Trash2,
} from 'lucide-vue-next'
import Avatar from '../../components/ui/Avatar.vue'
import { rpc } from '../../api/client'
import { useChatStore } from '../../stores/chat'
import type { Group } from '../../types'
import { useProfileUpdates } from '../../composables/profiles'
const store = useChatStore(),
  name = ref(''),
  query = ref(''),
  searchResults = ref<Group[]>([]),
  searching = ref(false),
  createOpen = ref(false),
  editing = ref<Group | null>(null)
useProfileUpdates(() => editing.value?.members || [])
defineEmits(['menu'])
async function create() {
  await store.action(async () => {
    const g = await rpc<Group>('group.create', { name: name.value })
    await store.refresh()
    createOpen.value = false
    name.value = ''
    await store.select(`g:${g.id}`)
  })
}
async function search() {
  if (!query.value.trim()) return
  await store.action(async () => {
    searchResults.value = (await rpc('group.search', { query: query.value })).items
    searching.value = true
  })
}
async function join(g: Group) {
  await store.action(async () => {
    const result = await rpc('group.join', { group_id: g.id })
    store.notice = result.status === 'pending' ? '申请已发送，等待管理员批准' : '已加入群聊'
    await store.refresh()
  })
}
async function respond(id: number, accept: boolean) {
  await store.action(async () => {
    await rpc('group.respond', { request_id: id, accept })
    await store.refresh()
  })
}
async function edit(g: Group) {
  await store.action(async () => {
    editing.value = await rpc('group.details', { group_id: g.id })
  })
}
async function save() {
  if (!editing.value) return
  await store.action(async () => {
    await rpc('group.update', {
      group_id: editing.value!.id,
      name: editing.value!.name,
      is_public: editing.value!.is_public,
      join_approval: editing.value!.join_approval,
      invite_approval: editing.value!.invite_approval,
    })
    await store.refresh()
    editing.value = null
    store.notice = '群设置已保存'
  })
}
async function role(uid: number, next: string) {
  await store.action(async () => {
    await rpc('group.role', {
      group_id: editing.value!.id,
      user_id: uid,
      role: next,
    })
    await edit(editing.value!)
  })
}
async function kick(uid: number) {
  if (!confirm('确定移除此成员？')) return
  await store.action(async () => {
    await rpc('group.kick', { group_id: editing.value!.id, user_id: uid })
    await edit(editing.value!)
  })
}
async function leave(g: Group) {
  const owner = g.role === 'owner'
  if (
    !confirm(
      owner
        ? '确定解散此群？此操作不能撤销。'
        : '确定退出此群？重新加入后只能查看新的入群时间之后的消息。',
    )
  )
    return
  await store.action(async () => {
    await rpc(owner ? 'group.delete' : 'group.leave', { group_id: g.id })
    await store.refresh()
    editing.value = null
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
        <span class="eyebrow">ROOM FOR MORE IDEAS</span>
        <h1>群组<span class="heading-dot">.</span></h1>
        <p>找到共同的话题，让更多想法加入对话。</p>
      </div>
      <button class="button primary" @click="createOpen = true"><Plus :size="17" />创建群聊</button>
    </header>
    <div class="page-body">
      <form class="discovery-search" @submit.prevent="search">
        <Search :size="19" /><input
          v-model="query"
          aria-label="搜索公开群组"
          placeholder="搜索公开群的名称或编号"
        /><button class="button secondary">搜索群组</button>
      </form>
      <template v-if="searching"
        ><div class="section-heading">
          <h2>公开群搜索结果</h2>
          <button class="text-button" @click="searching = false">收起</button>
        </div>
        <p v-if="!searchResults.length" class="muted">没有匹配的公开群。</p>
        <div v-for="g in searchResults" :key="g.id" class="contact-row">
          <Avatar :name="g.name" group />
          <div class="contact-name">
            <strong>{{ g.name }}</strong
            ><small>{{ g.member_count }} 位成员 · #{{ g.id }}</small>
          </div>
          <button
            class="button secondary compact"
            @click="g.joined ? store.select(`g:${g.id}`) : join(g)"
          >
            {{ store.groups.some((x) => x.id === g.id) ? '打开' : '加入群聊' }}
          </button>
        </div></template
      >
      <div v-if="store.groupRequests.length" class="group-invitations">
        <div class="section-heading">
          <h2>
            邀请与入群申请
            <span class="unread-badge">{{ store.groupRequests.length }}</span>
          </h2>
        </div>
        <div v-for="r in store.groupRequests" :key="r.id" class="contact-row">
          <Avatar :name="r.group.name" group />
          <div class="contact-name">
            <strong>{{ r.group.name }}</strong
            ><small>{{
              r.status === 'invited' ? '你收到一个群聊邀请' : `${r.user.nickname} 申请加入此群`
            }}</small>
          </div>
          <button class="button primary compact" @click="respond(r.id, true)">
            <Check :size="15" />{{ r.status === 'invited' ? '接受' : '批准' }}</button
          ><button class="icon-button" title="拒绝" @click="respond(r.id, false)">
            <X :size="17" />
          </button>
        </div>
      </div>
      <div class="section-heading">
        <h2>
          我的群组 <span class="count-label">{{ store.groups.length }}</span>
        </h2>
      </div>
      <div v-if="!store.groups.length" class="empty-state">
        <Hash :size="36" />
        <h3>给共同的兴趣一个空间</h3>
        <p>创建一个群聊邀请好友，或搜索公开群加入讨论。</p>
        <button class="button secondary" @click="createOpen = true">
          <Plus :size="16" />创建群聊
        </button>
      </div>
      <div class="group-grid">
        <article v-for="g in store.groups" :key="g.id" class="group-card">
          <div class="group-card-top">
            <Avatar :name="g.name" group /><span class="identity-tag"
              ><Globe v-if="g.is_public" :size="12" /><Lock v-else :size="12" />{{
                g.is_public ? '公开群' : '不公开'
              }}</span
            >
          </div>
          <h3>{{ g.name }}</h3>
          <p>{{ g.member_count }} 位成员 · #{{ g.id }}</p>
          <div class="group-card-footer">
            <button class="text-button" @click="store.select(`g:${g.id}`)">
              进入群聊<ArrowUpRight :size="16" /></button
            ><button class="icon-button" title="群设置" @click="edit(g)">
              <Settings :size="17" />
            </button>
          </div>
        </article>
      </div>
    </div>
    <div v-if="createOpen" class="modal-backdrop" @click.self="createOpen = false">
      <form class="modal" @submit.prevent="create">
        <div class="modal-header">
          <h2>创建一个新空间</h2>
          <button class="icon-button" type="button" aria-label="关闭" @click="createOpen = false">
            <X :size="20" />
          </button>
        </div>
        <p>邀请好友，让对话有自己的地方。</p>
        <label
          >群聊名称<input
            v-model="name"
            required
            maxlength="100"
            autofocus
            placeholder="例如：周末灵感俱乐部"
        /></label>
        <p class="field-hint">默认不公开，加入需要审批。创建后可在群设置中调整。</p>
        <button class="button primary full-width">创建群聊</button>
      </form>
    </div>
    <div v-if="editing" class="modal-backdrop" @click.self="editing = null">
      <form class="modal wide" @submit.prevent="save">
        <div class="modal-header">
          <h2>群聊资料与管理</h2>
          <button type="button" class="icon-button" aria-label="关闭" @click="editing = null">
            <X :size="20" />
          </button>
        </div>
        <label
          >群聊名称<input
            v-model="editing.name"
            :disabled="editing.role !== 'owner'"
            required
            maxlength="100" /></label
        ><template v-if="editing.role === 'owner'"
          ><label class="toggle-field"
            ><span>允许被搜索<small>开启后其他账号可以发现此群</small></span
            ><input v-model="editing.is_public" type="checkbox" /></label
          ><label class="toggle-field"
            ><span>主动入群需要审批</span
            ><input v-model="editing.join_approval" type="checkbox" /></label
          ><label class="toggle-field"
            ><span>受邀者接受后仍需审批</span
            ><input v-model="editing.invite_approval" type="checkbox" /></label
          ><button class="button primary full-width">保存设置</button></template
        >
        <h3>群成员</h3>
        <div class="modal-members">
          <div v-for="m in editing.members" :key="m.id" class="member-row">
            <Avatar :name="m.nickname" :avatar="m.avatar_id" size="sm" /><span
              >{{ m.nickname }}<small>{{ m.role }}</small></span
            ><template v-if="editing.role === 'owner' && m.role !== 'owner'"
              ><button
                type="button"
                class="text-button"
                @click="role(m.id, m.role === 'admin' ? 'member' : 'admin')"
              >
                {{ m.role === 'admin' ? '取消管理' : '设为管理' }}
              </button></template
            ><button
              v-if="
                (editing.role === 'owner' || (editing.role === 'admin' && m.role === 'member')) &&
                m.id !== store.user?.id
              "
              type="button"
              class="icon-button danger"
              title="移除成员"
              @click="kick(m.id)"
            >
              <X :size="15" />
            </button>
          </div>
        </div>
        <button type="button" class="button danger-button full-width" @click="leave(editing)">
          <Trash2 v-if="editing.role === 'owner'" :size="16" /><LogOut v-else :size="16" />{{
            editing.role === 'owner' ? '解散群聊' : '退出群聊'
          }}
        </button>
      </form>
    </div>
  </section>
</template>
