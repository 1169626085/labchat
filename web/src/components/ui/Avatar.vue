<script setup lang="ts">
import { useAvatar } from '../../composables/avatar'
const props = withDefaults(
  defineProps<{ name: string; avatar?: string; size?: 'sm' | 'md' | 'lg'; group?: boolean }>(),
  {
    size: 'md',
  },
)
const source = useAvatar(() => (props.group ? undefined : props.avatar))
function tone(name: string) {
  let n = 0
  for (const c of name) n += c.charCodeAt(0)
  return n % 6
}
</script>
<template>
  <span :class="['avatar', `avatar-${size}`, `tone-${tone(name)}`, { 'group-avatar': group }]">
    <img v-if="source" :src="source" :alt="`${name} 的头像`" @error="source = ''" />
    <template v-else>{{ group ? '#' : name.slice(0, 1).toUpperCase() }}</template>
  </span>
</template>
