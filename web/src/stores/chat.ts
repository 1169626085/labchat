import { computed, ref } from 'vue'
import { defineStore } from 'pinia'
import { ApiError, getToken, rpc, setToken } from '../api/client'
import { realtime } from '../composables/realtime'
import type {
  Account,
  Conversation,
  FriendRequest,
  Group,
  GroupRequest,
  Message,
  PlatformEvent,
} from '../types'
export const useChatStore = defineStore('chat', () => {
  const user = ref<Account | null>(null),
    connected = ref(false),
    loading = ref(true),
    error = ref(''),
    notice = ref('')
  const friends = ref<Account[]>([]),
    groups = ref<Group[]>([]),
    agents = ref<Account[]>([]),
    requests = ref<FriendRequest[]>([]),
    groupRequests = ref<GroupRequest[]>([])
  const messages = ref<Record<string, Message[]>>({}),
    unread = ref<Record<string, number>>({}),
    active = ref(''),
    section = ref('chat')
  const hasMore = ref<Record<string, boolean>>({})
  const profileUpdate = ref<(Partial<Account> & { id: number }) | null>(null)
  let stop: (() => void) | undefined,
    poll: ReturnType<typeof setInterval> | undefined,
    fetching = false,
    refreshing: Promise<void> | undefined,
    markingRead = false,
    receiptTimer: ReturnType<typeof setTimeout> | undefined
  const pendingReceipts = new Map<number, Message>()
  let receiptSending = false
  const conversations = computed<Conversation[]>(() => {
    if (!user.value) return []
    const all: Conversation[] = [
      ...friends.value.map((u) => ({
        key: direct(u.id),
        name: u.nickname,
        subtitle: `@${u.username}`,
        user: u,
        unread: unread.value[direct(u.id)] || 0,
      })),
      ...groups.value.map((g) => ({
        key: `g:${g.id}`,
        name: g.name,
        subtitle: `${g.member_count} 位成员`,
        group: g,
        unread: unread.value[`g:${g.id}`] || 0,
      })),
    ]
    return all
      .map((c) => ({ ...c, last: messages.value[c.key]?.at(-1) }))
      .sort((a, b) => (b.last?.id || 0) - (a.last?.id || 0))
  })
  const current = computed(() => conversations.value.find((c) => c.key === active.value))
  const currentMessages = computed(() => messages.value[active.value] || [])
  const pending = computed(() => requests.value.length + groupRequests.value.length)
  function direct(id: number) {
    return `d:${Math.min(user.value?.id || 0, id)}:${Math.max(user.value?.id || 0, id)}`
  }
  function report(e: unknown) {
    error.value = e instanceof Error ? e.message : '操作失败'
    if (e instanceof ApiError && e.code === 'SESSION_EXPIRED') clear()
  }
  async function action<T>(fn: () => Promise<T>): Promise<T | undefined> {
    error.value = ''
    try {
      return await fn()
    } catch (e) {
      report(e)
    }
  }
  function merge(message: Message, incoming = false) {
    const list = (messages.value[message.conversation] ||= []),
      index = list.findIndex((m) => m.id === message.id)
    if (index >= 0) {
      if (list[index].status === 'read') message.status = 'read'
      list[index] = message
    } else {
      list.push(message)
      list.sort((a, b) => a.id - b.id)
      if (incoming)
        unread.value[message.conversation] = (unread.value[message.conversation] || 0) + 1
    }
  }
  async function refresh() {
    if (refreshing) return refreshing
    refreshing = (async () => {
      const [f, g, a, r, gr, summaries] = await Promise.all([
        rpc('friend.list'),
        rpc('group.list'),
        rpc('agent.list'),
        rpc('friend.requests'),
        rpc('group.requests'),
        conversationPages(),
      ])
      friends.value = f.items
      groups.value = g.items
      agents.value = a.items
      requests.value = r.items
      groupRequests.value = gr.items
      for (const item of summaries.items) {
        if (item.last) merge(item.last)
        unread.value[item.conversation] = item.unread
      }
      const allowed = new Set([
        ...f.items.map((u: Account) => direct(u.id)),
        ...g.items.map((g: Group) => `g:${g.id}`),
      ])
      for (const key of Object.keys(messages.value))
        if (!allowed.has(key)) {
          delete messages.value[key]
          delete unread.value[key]
        }
      if (active.value && !allowed.has(active.value)) active.value = ''
    })().finally(() => {
      refreshing = undefined
    })
    return refreshing
  }
  async function conversationPages() {
    const items: { conversation: string; unread: number; last: Message | null }[] = []
    let cursor = {}
    for (;;) {
      const page = await rpc('message.conversations', { limit: 100, ...cursor })
      items.push(...page.items)
      if (!page.has_more || !page.next) return { items }
      cursor = page.next
    }
  }
  async function acknowledge(items: Message[], read = false) {
    const own = user.value?.id,
      selected = items.filter((m) => m.sender.id !== own && (!read || m.status !== 'read')),
      ids = selected.map((m) => m.id)
    for (let offset = 0; offset < ids.length; offset += 100)
      await rpc('message.ack', { ids: ids.slice(offset, offset + 100), read })
    if (read)
      for (const m of selected) {
        m.status = 'read'
        unread.value[m.conversation] = Math.max(0, (unread.value[m.conversation] || 0) - 1)
      }
  }
  async function fetchInbox() {
    if (fetching || !user.value) return
    fetching = true
    try {
      let next = 0,
        more = true,
        received = false
      while (more) {
        const result = await rpc('message.inbox', { after: next, limit: 50 })
        if (result.items.length) received = true
        for (const message of result.items) merge(message)
        await acknowledge(result.items)
        next = result.next
        more = result.has_more
      }
      if (received) await refresh()
    } finally {
      fetching = false
    }
  }
  async function onEvent(event: PlatformEvent) {
    if (event.event === 'profile.changed') {
      applyProfile(event.data.user)
      return
    }
    if (event.event === 'message.created') {
      merge(event.data, true)
      pendingReceipts.set(event.data.id, event.data)
      if (!receiptTimer) receiptTimer = setTimeout(() => void flushReceipts(), 30)
      return
    }
    if (event.event === 'message.receipt') {
      for (const list of Object.values(messages.value)) {
        const m = list.find((m) => m.id === event.data.id)
        if (m && (m.status !== 'read' || event.data.status === 'read')) m.status = event.data.status
      }
      return
    }
    if (event.event.endsWith('.changed')) await action(refresh)
  }
  async function flushReceipts() {
    receiptTimer = undefined
    if (receiptSending || !user.value || !pendingReceipts.size) return
    receiptSending = true
    const batch = [...pendingReceipts.values()].slice(0, 100)
    const session = getToken()
    try {
      await acknowledge(batch)
      if (getToken() === session) for (const message of batch) pendingReceipts.delete(message.id)
    } catch (e) {
      // The periodic inbox pull also recovers confirmations after reconnect.
      if (getToken() === session) report(e)
    } finally {
      receiptSending = false
      if (pendingReceipts.size && user.value)
        receiptTimer = setTimeout(() => void flushReceipts(), 100)
    }
  }
  function applyProfile(profile: Partial<Account> & { id: number }) {
    profileUpdate.value = { ...profile }
    function patch(account: Account) {
      if (account.id === profile.id) Object.assign(account, profile)
    }
    if (user.value) patch(user.value)
    for (const account of [...friends.value, ...agents.value]) patch(account)
    for (const request of requests.value) patch(request.from)
    for (const request of groupRequests.value) patch(request.user)
    for (const group of groups.value) for (const member of group.members || []) patch(member)
    for (const list of Object.values(messages.value))
      for (const message of list) patch(message.sender)
  }
  function start() {
    stop?.()
    clearInterval(poll)
    stop = realtime(
      (e) => {
        void onEvent(e)
      },
      (value) => {
        connected.value = value
      },
      () => {
        clear()
        error.value = '登录已失效或账号在其他设备登录，请重新登录'
      },
      async () => {
        await refresh()
        await fetchInbox()
        if (active.value) await loadHistory(active.value)
      },
    )
    poll = setInterval(() => {
      if (user.value) void action(fetchInbox)
    }, 15000)
  }
  function clear() {
    stop?.()
    clearInterval(poll)
    clearTimeout(receiptTimer)
    receiptTimer = undefined
    pendingReceipts.clear()
    setToken('')
    user.value = null
    connected.value = false
    friends.value = []
    groups.value = []
    agents.value = []
    requests.value = []
    groupRequests.value = []
    messages.value = {}
    unread.value = {}
    active.value = ''
    section.value = 'chat'
    profileUpdate.value = null
  }
  async function init() {
    try {
      if (getToken()) {
        user.value = (await rpc('auth.resume')).user
        await refresh()
        start()
      }
    } catch (e) {
      clear()
      report(e)
    } finally {
      loading.value = false
    }
  }
  async function login(login: string, password: string) {
    const result = await rpc('auth.login', { login, password })
    setToken(result.token)
    user.value = result.user
    await refresh()
    start()
  }
  async function logout() {
    try {
      await rpc('auth.logout')
    } finally {
      clear()
    }
  }
  async function loadHistory(key: string, older = false) {
    const before = older ? messages.value[key]?.[0]?.id : undefined
    const result = await rpc('message.history', {
      conversation: key,
      limit: 50,
      ...(before ? { before } : {}),
    })
    for (const m of result.items) merge(m)
    hasMore.value[key] = result.has_more
    if (key === active.value && section.value === 'chat') await markRead()
  }
  async function select(key: string) {
    active.value = key
    section.value = 'chat'
    await action(() => loadHistory(key))
  }
  async function markRead() {
    if (markingRead || document.visibilityState !== 'visible' || section.value !== 'chat') return
    markingRead = true
    try {
      while (
        currentMessages.value.some((m) => m.sender.id !== user.value?.id && m.status !== 'read')
      )
        await acknowledge(currentMessages.value, true)
    } finally {
      markingRead = false
    }
  }
  async function send(
    text: string,
    attachments: string[],
    reply: number,
    mentions: number[],
    clientId: string,
  ) {
    const message = await rpc<Message>('message.send', {
      conversation: active.value,
      client_id: clientId,
      content: { text, attachments, reply_to: reply, mentions },
    })
    merge(message)
    return message
  }
  return {
    user,
    connected,
    loading,
    error,
    notice,
    friends,
    groups,
    agents,
    requests,
    groupRequests,
    messages,
    unread,
    active,
    section,
    hasMore,
    profileUpdate,
    conversations,
    current,
    currentMessages,
    pending,
    init,
    login,
    logout,
    refresh,
    applyProfile,
    select,
    send,
    markRead,
    action,
    direct,
    loadHistory,
    report,
  }
})
