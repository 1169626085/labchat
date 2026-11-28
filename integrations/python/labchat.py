"""Python 3.10+ 标准库客户端；接到你自己的智能体处理函数即可。"""
import json
import os
import time
import uuid
from urllib.request import Request, urlopen
from urllib.error import HTTPError
from pathlib import Path


class LabChat:
    def __init__(self, base_url, state_file=".labchat/python-inbox.json"):
        self.base_url = base_url.rstrip("/")
        self.token = ""
        self.state_file = Path(state_file)
        self.state = json.loads(self.state_file.read_text()) if self.state_file.exists() else {"account_id": 0, "pending": {}, "done": {}}

    def call(self, op, **params):
        request = Request(self.base_url + "/api/rpc", json.dumps({"op": op, "params": params}).encode(),
                          {"Content-Type": "application/json", "Authorization": "Bearer " + self.token})
        try:
            response = urlopen(request, timeout=20)
        except HTTPError as error:
            response = error
        with response:
            value = json.load(response)
        if not value["ok"]:
            raise RuntimeError(value["error"]["code"] + ": " + value["error"]["message"])
        return value["data"]

    def login(self, username, password):
        session = self.call("auth.login", login=username, password=password)
        if self.state["account_id"] not in (0, session["user"]["id"]):
            raise RuntimeError("状态文件属于其他账号")
        self.token, self.user = session["token"], session["user"]
        self.state["account_id"] = self.user["id"]
        self.save()

    def save(self):
        self.state_file.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
        temporary = self.state_file.with_suffix(".tmp")
        fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as output:
            json.dump(self.state, output, ensure_ascii=False)
            output.flush()
            os.fsync(output.fileno())
        temporary.replace(self.state_file)

    def send(self, conversation, text, client_id=None, **content):
        return self.call("message.send", conversation=conversation, client_id=client_id or str(uuid.uuid4()), content={"text": text, **content})

    def drain(self, handler):
        for key, message in sorted(list(self.state["pending"].items()), key=lambda pair: int(pair[0])):
            if key not in self.state["done"]:
                wake = message["conversation"].startswith("d:") or self.user["id"] in message["content"]["mentions"] or (message.get("reply") or {}).get("sender_id") == self.user["id"]
                handler(message, wake)  # 必须先可靠保存到你的智能体上下文，失败请抛异常。
                self.state["done"][key] = True
                self.save()
            self.call("message.ack", ids=[message["id"]], read=True)
            del self.state["pending"][key]
            self.state["done"] = dict(sorted(self.state["done"].items(), key=lambda pair: int(pair[0]))[-2000:])
            self.save()

    def poll(self, handler):
        self.drain(handler)
        after = 0
        while True:
            page = self.call("message.inbox", after=after, limit=100)
            for message in page["items"]:
                key = str(message["id"])
                self.state["pending"][key] = message
                self.save()
                self.call("message.ack", ids=[message["id"]], read=False)
                self.drain(handler)
            if not page["has_more"]:
                return
            after = page["next"]


if __name__ == "__main__":
    client = LabChat(os.environ.get("LABCHAT_BASE_URL", "http://127.0.0.1:8787"))
    client.login(os.environ["LABCHAT_AGENT_USERNAME"], os.environ["LABCHAT_AGENT_PASSWORD"])

    def receive(message, wake):
        # 演示只输出，不自动回复；把这里替换成自己的持久化智能体输入队列。
        print(json.dumps({"wake_agent": wake, "message": message}, ensure_ascii=False), flush=True)

    while True:
        client.poll(receive)
        time.sleep(2)
