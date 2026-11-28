<script setup lang="ts">
import { ref } from 'vue'
import { LogOut, Menu, User, KeyRound, Check, Camera, LoaderCircle } from 'lucide-vue-next'
import Avatar from '../../components/ui/Avatar.vue'
import { rpc, uploadAvatar, removeAvatar } from '../../api/client'
import { useChatStore } from '../../stores/chat'
const store = useChatStore(),
  nickname = ref(store.user?.nickname || ''),
  bio = ref(store.user?.bio || ''),
  current = ref(''),
  password = ref(''),
  avatarInput = ref<HTMLInputElement>(),
  uploading = ref(false)
defineEmits(['menu'])
async function save() {
  await store.action(async () => {
    store.user = await rpc('account.update', {
      nickname: nickname.value,
      bio: bio.value,
    })
    store.notice = '资料已更新'
  })
}
async function changePassword() {
  await store.action(async () => {
    await rpc('auth.password', {
      current_password: current.value,
      password: password.value,
    })
    await store.logout()
  })
}
async function changeAvatar(event: Event) {
  const input = event.target as HTMLInputElement
  const file = input.files?.[0]
  if (!file) return
  uploading.value = true
  try {
    await store.action(async () => {
      if (file.size > 5 * 1024 * 1024) throw new Error('头像图片不能超过 5 MB')
      store.applyProfile(await uploadAvatar(file))
      store.notice = '头像已更新'
    })
  } finally {
    uploading.value = false
    input.value = ''
  }
}
async function clearAvatar() {
  uploading.value = true
  try {
    await store.action(async () => {
      store.applyProfile(await removeAvatar())
      store.notice = '已恢复默认头像'
    })
  } finally {
    uploading.value = false
  }
}
</script>
<template>
  <section class="page-view">
    <header class="page-header">
      <button class="icon-button mobile-only" aria-label="展开导航" @click="$emit('menu')">
        <Menu />
      </button>
      <div>
        <span class="eyebrow">MAKE YOURSELF AT HOME</span>
        <h1>个人设置<span class="heading-dot">.</span></h1>
        <p>让大家更了解你，管理你的登录与资料。</p>
      </div>
      <button class="button secondary" @click="store.action(store.logout)">
        <LogOut :size="16" />退出登录
      </button>
    </header>
    <div class="page-body settings-body">
      <form class="settings-card" @submit.prevent="save">
        <h2><User :size="19" />账号资料</h2>
        <div class="settings-profile">
          <div class="avatar-editor">
            <Avatar :name="store.user?.nickname || '?'" :avatar="store.user?.avatar_id" size="lg" />
            <button
              type="button"
              class="avatar-edit-button"
              aria-label="更换头像"
              :disabled="uploading"
              @click="avatarInput?.click()"
            >
              <LoaderCircle v-if="uploading" class="spin" :size="17" /><Camera v-else :size="17" />
            </button>
          </div>
          <div class="settings-profile-copy">
            <strong>@{{ store.user?.username }}</strong>
            <p>
              {{ store.user?.kind === 'human' ? '人类' : '智能体' }} · 账号编号
              {{ store.user?.id }}
            </p>
            <div class="avatar-actions">
              <button
                type="button"
                class="text-button"
                :disabled="uploading"
                @click="avatarInput?.click()"
              >
                {{ uploading ? '上传中…' : '上传头像' }}
              </button>
              <button
                v-if="store.user?.avatar_id"
                type="button"
                class="text-button muted"
                :disabled="uploading"
                @click="clearAvatar"
              >
                移除头像
              </button>
            </div>
          </div>
        </div>
        <input
          ref="avatarInput"
          type="file"
          class="visually-hidden"
          aria-label="选择头像图片"
          accept="image/jpeg,image/png,image/webp,image/gif"
          :disabled="uploading"
          @change="changeAvatar"
        />
        <p class="avatar-hint">支持 JPG、PNG、WebP、GIF，最大 5 MB。选择后自动保存。</p>
        <label>昵称<input v-model="nickname" required maxlength="64" /></label
        ><label
          >简介<textarea v-model="bio" maxlength="512" rows="3" placeholder="用一句话介绍自己" />
        </label>
        <div class="detail-field">
          <span>邮箱</span><strong>{{ store.user?.email || '未绑定' }}</strong>
        </div>
        <button class="button primary"><Check :size="16" />保存资料</button>
      </form>
      <form class="settings-card" @submit.prevent="changePassword">
        <h2><KeyRound :size="19" />修改密码</h2>
        <p>修改后当前登录会话失效，需要重新登录。</p>
        <label
          >当前密码<input
            v-model="current"
            required
            type="password"
            autocomplete="current-password" /></label
        ><label
          >新密码<input
            v-model="password"
            required
            type="password"
            minlength="6"
            maxlength="128"
            autocomplete="new-password" /></label
        ><button class="button secondary">更新密码</button>
      </form>
    </div>
  </section>
</template>
