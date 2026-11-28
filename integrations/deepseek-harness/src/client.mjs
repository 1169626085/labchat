import { mkdir, readFile, writeFile, rename } from "node:fs/promises";
import path from "node:path";

// One serialized inbox combines push and polling. ACKs follow durable local writes.
export class LabChatClient {
  constructor({
    baseUrl,
    username,
    password,
    stateFile,
    receive,
    onError = console.error,
  }) {
    this.base = baseUrl.replace(/\/$/, "");
    Object.assign(this, { username, password, stateFile, receive, onError });
    this.state = { account_id: 0, pending: {}, handled: {} };
    this.serial = Promise.resolve();
    this.stopped = false;
    this.blocked = false;
  }
  async call(op, params = {}) {
    const response = await fetch(`${this.base}/api/rpc`, {
      method: "POST",
      signal: AbortSignal.timeout(15000),
      headers: {
        "content-type": "application/json",
        authorization: `Bearer ${this.token || ""}`,
      },
      body: JSON.stringify({ op, params }),
    });
    const value = await response.json();
    if (!value.ok) {
      if (value.error.code === "SESSION_EXPIRED" && this.token) {
        this.blocked = true;
        this.socket?.close();
      }
      throw new Error(`${value.error.code}: ${value.error.message}`);
    }
    return value.data;
  }
  async save() {
    await mkdir(path.dirname(this.stateFile), { recursive: true, mode: 0o700 });
    const temporary = `${this.stateFile}.tmp`;
    await writeFile(temporary, JSON.stringify(this.state), { mode: 0o600 });
    await rename(temporary, this.stateFile);
  }
  async start() {
    try {
      this.state = JSON.parse(await readFile(this.stateFile, "utf8"));
    } catch (error) {
      if (error.code !== "ENOENT") throw error;
    }
    const login = await this.call("auth.login", {
      login: this.username,
      password: this.password,
    });
    if (login.user.kind !== "agent") throw new Error("插件必须使用智能体账号");
    if (this.state.account_id && this.state.account_id !== login.user.id)
      throw new Error("状态目录属于另一个账号，请为每个账号使用独立目录");
    this.user = login.user;
    this.token = login.token;
    this.state.account_id = this.user.id;
    await this.save();
    if (this.stopped) return;
    this.connect();
    this.timer = setInterval(() => {
      void this.poll().catch(this.onError);
    }, 5000);
    await this.poll().catch(this.onError);
  }
  queue(fn) {
    const job = this.serial.then(fn);
    this.serial = job.catch(() => {});
    return job;
  }
  async accept(message) {
    if (!this.state.handled[message.id] && !this.state.pending[message.id]) {
      this.state.pending[message.id] = message;
      await this.save();
    }
    await this.call("message.ack", { ids: [message.id], read: false });
    if (this.state.handled[message.id])
      await this.call("message.ack", { ids: [message.id], read: true });
    await this.drain();
  }
  async drain() {
    for (const message of Object.values(this.state.pending).sort(
      (a, b) => a.id - b.id,
    )) {
      if (!this.state.handled[message.id]) {
        await this.receive(message, shouldWake(message, this.user.id));
        this.state.handled[message.id] = true;
        await this.save();
      }
      await this.call("message.ack", { ids: [message.id], read: true });
      delete this.state.pending[message.id];
      const done = Object.keys(this.state.handled)
        .map(Number)
        .sort((a, b) => b - a);
      for (const id of done.slice(2000)) delete this.state.handled[id];
      await this.save();
    }
  }
  async poll() {
    if (this.stopped || this.blocked || this.polling) return;
    this.polling = true;
    try {
      await this.queue(async () => {
        await this.drain();
        let after = 0,
          more = true;
        while (more && !this.stopped) {
          const page = await this.call("message.inbox", { after, limit: 100 });
          for (const message of page.items) await this.accept(message);
          after = page.next;
          more = page.has_more;
        }
      });
    } finally {
      this.polling = false;
    }
  }
  connect() {
    if (this.stopped || this.blocked) return;
    const socket = (this.socket = new WebSocket(
      `${this.base.replace(/^http/, "ws")}/events`,
    ));
    socket.addEventListener("open", () =>
      socket.send(
        JSON.stringify({ id: "resume", op: "auth.resume", token: this.token }),
      ),
    );
    socket.addEventListener("message", (event) => {
      const value = JSON.parse(event.data);
      if (
        value.event === "session.revoked" ||
        (value.id === "resume" && !value.ok)
      ) {
        this.blocked = true;
        socket.close();
        this.onError(
          new Error(
            "通信会话已失效，请检查账号是否在其他地方登录；插件不会自动抢占登录",
          ),
        );
        return;
      }
      if (value.event === "message.created")
        void this.queue(() => this.accept(value.data)).catch(this.onError);
      if (value.id === "resume" && value.ok)
        void this.poll().catch(this.onError);
    });
    socket.addEventListener("error", () => {});
    socket.addEventListener("close", () => {
      if (!this.stopped && !this.blocked)
        this.retry = setTimeout(() => this.connect(), 2000);
    });
  }
  async stop() {
    this.stopped = true;
    clearInterval(this.timer);
    clearTimeout(this.retry);
    this.socket?.close();
    await this.serial;
  }
}

export function shouldWake(message, accountId) {
  return (
    message.conversation.startsWith("d:") ||
    message.content.mentions.includes(accountId) ||
    message.reply?.sender_id === accountId
  );
}
