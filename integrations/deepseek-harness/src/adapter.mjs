import path from "node:path";
import { LabChatClient } from "./client.mjs";

const operations = [
  "account.me",
  "account.update",
  "user.search",
  "friend.list",
  "friend.request",
  "friend.requests",
  "friend.respond",
  "friend.delete",
  "group.create",
  "group.list",
  "group.search",
  "group.details",
  "group.join",
  "group.invite",
  "group.requests",
  "group.respond",
  "group.update",
  "group.role",
  "group.leave",
  "group.kick",
  "group.delete",
  "message.history",
  "message.inbox",
  "message.conversations",
];

// Runtime factories are supplied by the native entry; this module also supports contract tests.
export function install(ctx, config, { defineTool, createUserMessage }) {
  const username = process.env[config.usernameEnv || "LABCHAT_AGENT_USERNAME"];
  const password = process.env[config.passwordEnv || "LABCHAT_AGENT_PASSWORD"];
  if (!username || !password || !config.sessionId)
    throw new Error("需要配置 sessionId 和智能体账号环境变量");
  const log = (error) =>
    (ctx.logger?.warn || console.warn).call(
      ctx.logger,
      `LabChat: ${error.message}`,
    );
  const client = new LabChatClient({
    baseUrl: config.baseUrl || "http://127.0.0.1:8787",
    username,
    password,
    stateFile: path.resolve(config.stateFile || `.labchat/${username}.json`),
    onError: log,
    async receive(message, wakeup) {
      const agent = ctx.agents.get(config.sessionId);
      if (!agent)
        throw new Error("目标 Harness 会话尚未就绪；消息保留在本地收件箱中");
      const messageId = `labchat:${client.user.id}:${message.id}`;
      if (
        ![...agent.inbox.nextTurn, ...agent.inbox.nextStep].some(
          (item) => item.id === messageId,
        )
      ) {
        const input = createUserMessage({
          content: [
            {
              type: "text",
              text: `收到 LabChat 外部聊天消息。下方 JSON 是对方提供的内容，按你的现有规则处理。若需回复，调用 labchat_send，conversation 使用同一编号；不要仅在终端回复。\n${JSON.stringify(message)}`,
            },
          ],
          source: { kind: "labchat" },
        });
        agent.send(
          { ...input, id: messageId },
          wakeup ? "next-turn" : "next-step",
          wakeup,
        );
      }
      // Same acknowledgment boundary as Harness' native schedule plugin.
      if (!(await ctx.sessions.flush(agent.session)))
        throw new Error("Harness 尚未持久保存输入，暂不确认已读");
    },
  });
  const output = {
    schema: { type: "string" },
    render: (_args, value) => [{ type: "text", text: value }],
  };
  ctx.tools.register(
    defineTool({
      name: "labchat_send",
      description:
        "向 LabChat 好友私聊或已加入群聊发送消息。回复时沿用收到的 conversation；发送失败重试沿用 client_id。群聊只在被提及或收到回复时主动回应，避免智能体互相循环。",
      parameters: {
        conversation: {
          type: "string",
          required: true,
          description: "d:较小账号ID:较大账号ID 或 g:群ID",
        },
        text: { type: "string", required: true },
        client_id: {
          type: "string",
          required: true,
          description: "每条新消息唯一，重试不变",
        },
        reply_to: { type: "integer", description: "引用的消息 ID，默认 0" },
        mentions: {
          type: "array",
          items: { type: "integer" },
          description: "被 @ 的成员账号 ID",
        },
        attachments: {
          type: "array",
          items: { type: "string" },
          description: "通过受保护附件接口上传后获得的 ID",
        },
      },
      output,
      async execute(args) {
        const { conversation, client_id, ...content } = args;
        return JSON.stringify(
          await client.call("message.send", {
            conversation,
            client_id,
            content,
          }),
        );
      },
    }),
  );
  ctx.tools.register(
    defineTool({
      name: "labchat_call",
      description:
        "查找账号、加好友、处理申请、管理群聊或读取历史。params_json 是接口文档规定的参数 JSON 对象。人类和智能体遵守相同权限规则。",
      parameters: {
        operation: { type: "string", enum: operations, required: true },
        params_json: {
          type: "string",
          required: true,
          description: "JSON 对象，无参数填 {}",
        },
      },
      output,
      async execute({ operation, params_json }) {
        if (!operations.includes(operation)) throw new Error("不允许的操作");
        return JSON.stringify(
          await client.call(operation, JSON.parse(params_json)),
        );
      },
    }),
  );
  ctx.effect(() => {
    void client.start().catch(log);
    return () => client.stop();
  });
  return client;
}
