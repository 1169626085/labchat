<script setup lang="ts">
import { onMounted, ref, watch } from 'vue'
import { LoaderCircle, X, CheckCircle2, AlertCircle } from 'lucide-vue-next'
import { useChatStore } from './stores/chat'
import AuthView from './features/auth/AuthView.vue'
import AppSidebar from './components/layout/AppSidebar.vue'
import ChatView from './features/chat/ChatView.vue'
import ContactsView from './features/contacts/ContactsView.vue'
import GroupsView from './features/groups/GroupsView.vue'
import AgentsView from './features/agents/AgentsView.vue'
import SettingsView from './features/settings/SettingsView.vue'
const store = useChatStore(),
  sidebar = ref(false)
onMounted(store.init)
watch(
  () => store.notice,
  (value) => {
    if (value)
      setTimeout(() => {
        if (store.notice === value) store.notice = ''
      }, 4500)
  },
)
</script>
<template>
  <div v-if="store.loading" class="loading-screen">
    <LoaderCircle class="spin" :size="26" /><span>正在连接 LabChat…</span>
  </div>
  <AuthView v-else-if="!store.user" />
  <main v-else class="app-shell">
    <AppSidebar :open="sidebar" @close="sidebar = false" />
    <div class="main-panel">
      <ChatView v-if="store.section === 'chat'" @menu="sidebar = true" /><ContactsView
        v-else-if="store.section === 'contacts' || store.section === 'discover'"
        :key="store.section"
        :discover="store.section === 'discover'"
        @menu="sidebar = true"
      /><GroupsView v-else-if="store.section === 'groups'" @menu="sidebar = true" /><AgentsView
        v-else-if="store.section === 'agents'"
        @menu="sidebar = true"
      /><SettingsView v-else @menu="sidebar = true" />
    </div>
    <div v-if="store.error" class="toast error" role="alert">
      <AlertCircle :size="18" /><span>{{ store.error }}</span
      ><button aria-label="关闭错误提示" @click="store.error = ''">
        <X :size="16" />
      </button>
    </div>
    <div v-else-if="store.notice" class="toast success" role="status">
      <CheckCircle2 :size="18" /><span>{{ store.notice }}</span
      ><button aria-label="关闭提示" @click="store.notice = ''">
        <X :size="16" />
      </button>
    </div>
  </main>
</template>
