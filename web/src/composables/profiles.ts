import { watch } from 'vue'
import { useChatStore } from '../stores/chat'
import type { Account } from '../types'

// Open search results and group details hold their own profile snapshots.
export function useProfileUpdates(accounts: () => Account[]) {
  const store = useChatStore()
  watch(
    () => store.profileUpdate,
    (update) => {
      if (!update) return
      for (const account of accounts()) {
        if (account.id === update.id) Object.assign(account, update)
      }
    },
  )
}
