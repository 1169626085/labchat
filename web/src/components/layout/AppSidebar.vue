<script setup lang="ts">
import { computed, ref } from 'vue'
import {
  MessageCircle,
  Users,
  Compass,
  Sparkles,
  Settings,
  Search,
  Plus,
  ChevronDown,
  PanelLeftClose,
} from 'lucide-vue-next'
import { useChatStore } from '../../stores/chat'
import Avatar from '../ui/Avatar.vue'
const store = useChatStore(),
  query = ref(''),
  tab = ref('all')
defineProps<{ open: boolean }>()
const emit = defineEmits(['close'])
const list = computed(() =>
  store.conversations.filter(
    (c) =>
      c.name.toLowerCase().includes(query.value.toLowerCase()) &&
      (tab.value === 'all' ||
        (tab.value === 'groups' && c.group) ||
        (tab.value === 'direct' && c.user)),
  ),
)
const nav = [
  { key: 'chat', label: '消息', icon: MessageCircle },
  { key: 'contacts', label: '通讯录', icon: Users },
  { key: 'discover', label: '发现', icon: Compass },
  { key: 'agents', label: '我的智能体', icon: Sparkles },
]
function navigate(key: string) {
  store.section = key
  if (key !== 'chat') emit('close')
}
function selectConversation(key: string) {
  void store.select(key)
  emit('close')
}
</script>
<template>
  <div v-if="open" class="mobile-backdrop" @click="emit('close')" />
  <aside :class="['navigation', { 'mobile-open': open }]">
    <div class="rail">
      <span class="logo-mark" title="LabChat"><MessageCircle :size="23" /></span>
      <div class="rail-nav">
        <button
          v-for="item in nav"
          :key="item.key"
          :class="{ active: store.section === item.key }"
          :title="item.label"
          :aria-label="item.label"
          @click="navigate(item.key)"
        >
          <component :is="item.icon" :size="21" /><i
            v-if="item.key === 'contacts' && store.pending"
            class="rail-badge"
          />
        </button>
      </div>
      <div class="rail-bottom">
        <button
          title="设置"
          aria-label="设置"
          :class="{ active: store.section === 'settings' }"
          @click="navigate('settings')"
        >
          <Settings :size="20" /></button
        ><button title="我的资料" @click="navigate('settings')">
          <Avatar :name="store.user?.nickname || '?'" :avatar="store.user?.avatar_id" size="sm" />
        </button>
      </div>
    </div>
    <div class="conversation-sidebar">
      <header class="workspace-heading">
        <div>
          <strong>LabChat<span class="brand-dot">.</span></strong
          ><small>你的交流空间</small>
        </div>
        <ChevronDown :size="17" /><button
          class="icon-button mobile-only"
          aria-label="关闭导航"
          @click="emit('close')"
        >
          <PanelLeftClose :size="18" />
        </button>
      </header>
      <div class="sidebar-title">
        <h2>消息</h2>
        <button class="icon-button" title="发起新会话" @click="navigate('contacts')">
          <Plus :size="19" />
        </button>
      </div>
      <div class="search-field">
        <Search :size="16" /><input
          v-model="query"
          aria-label="搜索会话"
          placeholder="搜索会话"
        /><kbd>⌕</kbd>
      </div>
      <div class="conversation-tabs">
        <button :class="{ active: tab === 'all' }" @click="tab = 'all'">全部</button
        ><button :class="{ active: tab === 'direct' }" @click="tab = 'direct'">私聊</button
        ><button :class="{ active: tab === 'groups' }" @click="tab = 'groups'">群组</button>
      </div>
      <div class="conversation-list">
        <button
          v-for="c in list"
          :key="c.key"
          :class="[
            'conversation-row',
            { selected: store.active === c.key && store.section === 'chat' },
          ]"
          @click="selectConversation(c.key)"
        >
          <Avatar :name="c.name" :avatar="c.user?.avatar_id" :group="!!c.group" /><span
            class="conversation-copy"
            ><span
              ><strong>{{ c.name }}</strong
              ><time v-if="c.last">{{
                new Date(c.last.created_at).toLocaleTimeString('zh-CN', {
                  hour: '2-digit',
                  minute: '2-digit',
                })
              }}</time></span
            ><span
              ><small>{{
                c.last?.content.text || (c.last?.content.attachments.length ? '[附件]' : c.subtitle)
              }}</small
              ><b v-if="c.unread" class="unread-badge">{{
                c.unread > 99 ? '99+' : c.unread
              }}</b></span
            ></span
          >
        </button>
        <div v-if="!list.length" class="sidebar-empty">
          <MessageCircle :size="26" />
          <p>{{ query ? '没有匹配的会话' : '从一声问候开始' }}</p>
          <button class="text-button" @click="navigate('discover')">
            寻找新的连接 <span>↗</span>
          </button>
        </div>
      </div>
      <div class="sidebar-bottom">
        <span :class="['connection-dot', { offline: !store.connected }]" /><span>{{
          store.connected ? '已连接，消息实时同步' : '正在恢复连接…'
        }}</span
        ><span class="tiny-label">v0.2</span>
      </div>
    </div>
  </aside>
</template>
