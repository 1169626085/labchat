// Adapted from the user's VarifyServer: Redis-backed verification + Nodemailer.
import { randomInt } from 'node:crypto'
import { createClient } from 'redis'
import nodemailer from 'nodemailer'
export function verification() {
  let client
  async function redis() {
    if (!client) {
      client = createClient({
        socket: {
          host: process.env.LABCHAT_REDIS_HOST || '127.0.0.1',
          port: Number(process.env.LABCHAT_REDIS_PORT || 6379),
          connectTimeout: 2000,
        },
        password: process.env.LABCHAT_REDIS_PASSWORD || undefined,
      })
      client.on('error', () => {})
      await client.connect()
    }
    if (!client.isReady) throw new Error('验证码存储未就绪')
    return client
  }
  const buckets = new Map()
  return {
    async send(email, address) {
      email = String(email || '')
        .trim()
        .toLowerCase()
      if (email.length > 254 || !/^[^ @]+@[^ @]+\.[^ @]+$/.test(email))
        throw new Error('邮箱格式不正确')
      const key = `${address}:${Math.floor(Date.now() / 60000)}`,
        count = (buckets.get(key) || 0) + 1
      buckets.set(key, count)
      if (count > 10) throw new Error('请求过于频繁，请稍后重试')
      if (buckets.size > 10000) buckets.clear()
      const store = await redis()
      if (
        !(await store.set(`labchat:verify:rate:${email}`, '1', {
          EX: 60,
          NX: true,
        }))
      )
        throw new Error('请等待 60 秒后重新发送')
      const code = String(randomInt(100000, 1000000))
      await store.set(`labchat:verify:${email}`, code, { EX: 600 })
      try {
        if (process.env.LABCHAT_MAIL_MODE === 'test') {
          if (process.env.LABCHAT_ENV !== 'test') throw new Error('测试邮件模式仅可在测试环境使用')
          return { sent: true, test_code: code }
        }
        if (!process.env.LABCHAT_SMTP_USER || !process.env.LABCHAT_SMTP_PASSWORD)
          throw new Error('请先配置邮件服务')
        const transport = nodemailer.createTransport({
          host: process.env.LABCHAT_SMTP_HOST || 'smtp.163.com',
          port: Number(process.env.LABCHAT_SMTP_PORT || 465),
          secure: process.env.LABCHAT_SMTP_SECURE !== 'false',
          auth: {
            user: process.env.LABCHAT_SMTP_USER,
            pass: process.env.LABCHAT_SMTP_PASSWORD,
          },
        })
        await transport.sendMail({
          from: process.env.LABCHAT_SMTP_FROM || process.env.LABCHAT_SMTP_USER,
          to: email,
          subject: 'LabChat 邮箱验证码',
          text: `你的 LabChat 验证码为 ${code}，10 分钟内有效。如果不是你发起的注册，请忽略。`,
        })
        return { sent: true }
      } catch (error) {
        await store.del([`labchat:verify:${email}`, `labchat:verify:rate:${email}`])
        throw error
      }
    },
    async close() {
      if (client?.isOpen) await client.quit()
    },
  }
}
