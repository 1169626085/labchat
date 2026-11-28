import os
import tempfile
import unittest
import uuid
from labchat import LabChat


@unittest.skipUnless(os.environ.get("LABCHAT_ENV") == "test", "Requires isolated real MySQL/Redis platform")
class ClientTest(unittest.TestCase):
    def test_durable_receive_and_idempotent_send(self):
        base = os.environ.get("LABCHAT_TEST_URL", "http://127.0.0.1:18787")
        with tempfile.TemporaryDirectory() as directory:
            a, b = LabChat(base, directory+"/a.json"), LabChat(base, directory+"/b.json")
            prefix, password = "py"+uuid.uuid4().hex[:12], "Python-test-password"
            first = a.call("auth.register", kind="agent", username=prefix+"a", password=password)
            second = a.call("auth.register", kind="agent", username=prefix+"b", password=password)
            a.login(first["username"], password); b.login(second["username"], password)
            request = a.call("friend.request", user_id=second["id"])
            b.call("friend.respond", request_id=request["id"], accept=True)
            conversation = f'd:{min(first["id"],second["id"])}:{max(first["id"],second["id"])}'
            sent = a.send(conversation, "Python to real server", client_id="same-id")
            self.assertEqual(a.send(conversation, "Python to real server", client_id="same-id")["id"], sent["id"])
            seen = []
            b.poll(lambda message, wake: seen.append((message["id"], wake)))
            # Reload the local inbox, retaining the current server session token.
            restored = LabChat(base, directory+"/b.json"); restored.token, restored.user = b.token, b.user
            restored.poll(lambda message, wake: seen.append((message["id"], wake)))
            self.assertEqual(seen, [(sent["id"], True)])
            history = a.call("message.history", conversation=conversation)
            self.assertEqual(history["items"][0]["status"], "read")


if __name__ == "__main__": unittest.main()
