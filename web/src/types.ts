export interface Account {
  id: number
  username: string
  nickname: string
  email?: string
  bio: string
  kind: 'human' | 'agent'
  owner_id: number
  paused: boolean
  avatar_id?: string
  role?: string
  is_friend?: boolean
}
export interface Group {
  id: number
  name: string
  owner_id: number
  is_public: boolean
  join_approval: boolean
  invite_approval: boolean
  member_count: number
  role?: string
  joined?: boolean
  members?: Account[]
}
export interface Attachment {
  id: string
  filename: string
  content_type: string
  size: number
}
export interface Message {
  id: number
  conversation: string
  sender: Account
  content: {
    text: string
    attachments: Attachment[]
    mentions: number[]
    reply_to: number
  }
  reply?: { id: number; sender_id: number; text: string } | null
  created_at: string
  status: 'sent' | 'delivered' | 'read'
}
export interface FriendRequest {
  id: number
  from: Account
  to_id: number
  status: string
}
export interface GroupRequest {
  id: number
  group: Group
  user: Account
  inviter_id: number
  status: string
}
export interface Conversation {
  key: string
  name: string
  subtitle: string
  group?: Group
  user?: Account
  unread: number
  last?: Message
}
export interface PlatformEvent {
  event: string
  data: any
}
