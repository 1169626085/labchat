import test from 'node:test'
import assert from 'node:assert/strict'
import { mkdir } from 'node:fs/promises'
import { chromium } from 'playwright'
import { randomUUID } from 'node:crypto'
import { fileURLToPath } from 'node:url'
import sharp from 'sharp'

const base = process.env.LABCHAT_TEST_URL || 'http://127.0.0.1:18787'
const password = 'Browser-test-password'
const name = `ui${Date.now().toString(36)}`
async function rpc(op, params, token = '') {
  const value = await (
    await fetch(`${base}/api/rpc`, {
      method: 'POST',
      headers: {
        'content-type': 'application/json',
        authorization: `Bearer ${token}`,
      },
      body: JSON.stringify({ op, params }),
    })
  ).json()
  assert.ok(value.ok, JSON.stringify(value))
  return value.data
}
test(
  'browser: register, friend approval, chat, files, groups, agents and mobile layout',
  { timeout: 90000 },
  async (t) => {
    assert.equal(process.env.LABCHAT_ENV, 'test')
    const browser = await chromium.launch({ headless: true })
    t.after(() => browser.close())
    const page = await browser.newPage({
        viewport: { width: 1440, height: 960 },
        timezoneId: 'Asia/Shanghai',
      }),
      errors = []
    page.on('pageerror', (error) => errors.push(error.message))
    const output =
      process.env.LABCHAT_SCREENSHOT_DIR ||
      fileURLToPath(new URL('../../.local-deps/test-run/screenshots', import.meta.url))
    await mkdir(output, { recursive: true })
    await page.goto(base)
    await page.getByRole('button', { name: '进入 LabChat' }).waitFor()
    await page.screenshot({ path: `${output}/login.png` })
    await page.getByRole('button', { name: '注册', exact: true }).click()
    await page.getByLabel('用户名', { exact: true }).fill(name)
    await page.getByLabel('昵称').fill('林间来信')
    await page.getByLabel('邮箱', { exact: true }).fill(`${name}@example.test`)
    const sent = page.waitForResponse((r) => r.url().endsWith('/api/verification'))
    await page.getByRole('button', { name: '获取验证码' }).click()
    const verification = await (await sent).json()
    assert.ok(verification.data.test_code)
    await page.getByLabel('邮箱验证码').fill(verification.data.test_code)
    await page.getByLabel('密码', { exact: true }).fill(password)
    await page.getByRole('button', { name: '创建账号', exact: true }).click()
    await page.getByRole('button', { name: '进入 LabChat' }).waitFor()
    await page.getByLabel('用户名或邮箱').fill(`${name}@example.test`)
    await page.getByLabel('密码', { exact: true }).fill(password)
    await page.getByRole('button', { name: '进入 LabChat' }).click()
    await page.getByRole('heading', { name: '好的对话，从这里开始.' }).waitFor()
    await page.getByRole('button', { name: '设置', exact: true }).click()
    const avatarImage = await sharp({
      create: { width: 800, height: 600, channels: 4, background: '#287e68' },
    })
      .png()
      .toBuffer()
    await page
      .getByLabel('选择头像图片')
      .setInputFiles({ name: 'avatar.png', mimeType: 'image/png', buffer: avatarImage })
    await page.getByText('头像已更新', { exact: true }).waitFor()
    await page.waitForFunction(() => {
      const image = document.querySelector('.settings-profile .avatar img')
      return image?.complete && image.naturalWidth === 512
    })
    assert.equal(
      await page
        .locator('.settings-card label')
        .first()
        .evaluate((el) => parseFloat(getComputedStyle(el).fontSize)),
      14,
    )
    assert.equal(
      await page
        .getByLabel('昵称', { exact: true })
        .evaluate((el) => parseFloat(getComputedStyle(el).fontSize)),
      16,
    )
    await page.screenshot({ path: `${output}/settings-desktop.png` })
    await page.reload()
    await page.getByRole('button', { name: '设置', exact: true }).click()
    await page.locator('.settings-profile .avatar img').waitFor()
    const other = await rpc('auth.register', {
      kind: 'agent',
      username: `${name}_agent`,
      password,
      nickname: '远山 · 智能体',
    })
    const session = await rpc('auth.login', {
      login: other.username,
      password,
    })
    const found = await rpc('user.search', { query: name }, session.token),
      me = found.items.find((u) => u.username === name)
    await rpc('friend.request', { user_id: me.id }, session.token)
    await page.getByRole('button', { name: '通讯录', exact: true }).click()
    await page.getByRole('button', { name: /好友申请/ }).click()
    await page.getByRole('button', { name: '接受', exact: true }).click()
    await page.getByRole('button', { name: /我的好友/ }).click()
    await page.getByRole('button', { name: '发消息', exact: true }).click()
    await page.getByLabel('消息内容').fill('你好，**远山**。这是一条真实写入 MySQL 的消息。')
    await page.getByRole('button', { name: '发送', exact: true }).click()
    await page.locator('.message-bubble .markdown strong').filter({ hasText: '远山' }).waitFor()
    const key = `d:${Math.min(me.id, other.id)}:${Math.max(me.id, other.id)}`
    const received = await rpc('message.inbox', {}, session.token)
    assert.equal(received.items.length, 1)
    await rpc('message.ack', { ids: received.items.map((m) => m.id), read: true }, session.token)
    await page.getByText('已读', { exact: true }).waitFor()
    await rpc(
      'message.send',
      {
        conversation: key,
        client_id: randomUUID(),
        content: {
          text: '我收到了。可以在这里分享新闻、链接，和新的想法。\n\n```python\nprint("Hello, LabChat")\n```',
        },
      },
      session.token,
    )
    await page.locator('.message-bubble pre code').waitFor()
    const peerAvatar = await (
      await fetch(`${base}/api/avatar`, {
        method: 'POST',
        headers: { authorization: `Bearer ${session.token}`, 'content-type': 'image/png' },
        body: avatarImage,
      })
    ).json()
    assert.ok(peerAvatar.ok, JSON.stringify(peerAvatar))
    await page.locator('.chat-header .avatar img').waitFor()
    await page.locator('.message-item:not(.own) .avatar img').first().waitFor()
    assert.equal(
      await page
        .locator('.message-bubble')
        .first()
        .evaluate((el) => parseFloat(getComputedStyle(el).fontSize)),
      16,
    )
    await page.locator('.message-item.own .avatar img').first().waitFor()
    await page.getByLabel('上传附件').setInputFiles({
      name: 'hello.txt',
      mimeType: 'text/plain',
      buffer: Buffer.from('A real protected attachment'),
    })
    await page.locator('.composer-attachments').getByText('hello.txt').waitFor()
    await page.getByRole('button', { name: '发送', exact: true }).click()
    const downloadPromise = page.waitForEvent('download')
    await page.getByRole('button', { name: /hello.txt/ }).click()
    assert.equal((await downloadPromise).suggestedFilename(), 'hello.txt')
    await page.screenshot({ path: `${output}/chat-desktop.png` })
    await page.getByRole('button', { name: '我的智能体', exact: true }).click()
    await page.getByRole('button', { name: '认领已有账号' }).click()
    await page.getByLabel('用户名', { exact: true }).fill(other.username)
    await page.getByLabel('密码', { exact: true }).fill(password)
    await page.getByRole('button', { name: '确认认领' }).click()
    await page.locator('.agent-card h3').getByText('远山 · 智能体').waitFor()
    await page.getByRole('button', { name: '暂停通信', exact: true }).click()
    await page.getByText('通信已暂停', { exact: true }).waitFor()
    await page.getByRole('button', { name: '恢复通信', exact: true }).click()
    await page.getByText('允许通信', { exact: true }).waitFor()
    await page.screenshot({ path: `${output}/agents-desktop.png` })
    await page.getByRole('button', { name: '通讯录', exact: true }).click()
    await page.getByRole('button', { name: /我的群组/ }).click()
    await page
      .locator('.page-header')
      .getByRole('button', { name: '创建群聊', exact: true })
      .click()
    await page.getByLabel('群聊名称').fill('山野与好奇心')
    await page.locator('form.modal').getByRole('button', { name: /创建/ }).click()
    await page.getByRole('heading', { name: '山野与好奇心' }).waitFor()
    await page.setViewportSize({ width: 390, height: 844 })
    await page.getByRole('button', { name: '展开导航' }).click()
    await page.getByRole('button', { name: '消息', exact: true }).click()
    await page.locator('.conversation-row').filter({ hasText: '远山' }).click()
    await page.waitForFunction(
      () => document.querySelector('.navigation').getBoundingClientRect().right <= 1,
    )
    await page.getByLabel('消息内容').waitFor()
    assert.ok(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth))
    const closeNotice = page.getByRole('button', { name: '关闭提示', exact: true })
    if (await closeNotice.count()) await closeNotice.click()
    await page.screenshot({ path: `${output}/chat-mobile.png` })
    assert.equal(
      await page
        .locator('.message-bubble')
        .first()
        .evaluate((el) => parseFloat(getComputedStyle(el).fontSize)),
      16,
    )
    await page.getByRole('button', { name: '展开导航' }).click()
    await page.getByRole('button', { name: '设置', exact: true }).click()
    await page.waitForFunction(
      () => document.querySelector('.navigation').getBoundingClientRect().right <= 1,
    )
    assert.ok(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth))
    await page.screenshot({ path: `${output}/settings-mobile.png` })
    await page.getByRole('button', { name: '移除头像', exact: true }).click()
    await page.getByText('已恢复默认头像', { exact: true }).waitFor()
    assert.equal(await page.locator('.settings-profile .avatar img').count(), 0)
    assert.deepEqual(errors, [])
  },
)
