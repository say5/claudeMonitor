import hashlib
import hmac
import json
import os
import pty
import queue
import shlex
import subprocess
import sys
import tempfile
import time
import tty
import unittest
import urllib.error
import urllib.request
from pathlib import Path

import claude_monitor as cm

SCRIPT = str(Path(cm.__file__).resolve())


def reduce(name, **kw):
    return cm.reduce_event({"hook_event_name": name, "session_id": "a", "cwd": "/x/proj", **kw})


class MonitorTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        self.dir = self.home / ".claude-monitor"
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(("CLAUDE_MONITOR", "CLAUDE_CONFIG"))}
        self.env.update(HOME=tmp.name, TMPDIR=tmp.name)
        self.updates = queue.Queue()

    def serve(self):
        server = cm.listen(0, self.updates)
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        return f"http://127.0.0.1:{server.server_port}"

    def cli(self, *args, data=""):
        return subprocess.run([sys.executable, SCRIPT, *args], input=data, text=True,
                              env=self.env, capture_output=True)

    def configure(self, **config):
        cm.write_private(self.dir / "config.json", json.dumps(config))

    def test_states(self):
        for name, kw, want in [
            ("SessionStart", {"source": "startup"}, "d"), ("UserPromptSubmit", {}, "w"),
            ("PreToolUse", {"tool_name": "Bash"}, "w"), ("PermissionRequest", {}, "n"),
            ("PreToolUse", {"tool_name": "AskUserQuestion"}, "n"), ("PostToolUse", {}, "w"),
            ("Notification", {"notification_type": "permission_prompt"}, "n"),
            ("Notification", {"notification_type": "agent_needs_input"}, "n"),
            ("Stop", {}, "d"), ("StopFailure", {}, "d"), ("SessionEnd", {}, "end"),
        ]:
            self.assertEqual(reduce(name, **kw)["state"], want, name)
        self.assertIsNone(reduce("SessionStart", source="compact"))
        self.assertIsNone(reduce("Notification", notification_type="idle_prompt"))

    def test_texts(self):
        def text(name, tool, **args):
            return reduce(name, tool_name=tool, tool_input=args)["text"]
        self.assertEqual(text("PreToolUse", "Edit", file_path="/a/main.cpp"), "Edit main.cpp")
        self.assertEqual(text("PermissionRequest", "Bash", command="git push"), "Run: git push")
        self.assertEqual(text("PreToolUse", "AskUserQuestion",
                              questions=[{"question": "Which one?"}]), "Which one?")
        self.assertEqual(reduce("PostToolUse", tool_name="Edit")["text"], "Thinking")
        self.assertEqual(reduce("Notification", notification_type="permission_prompt",
                                message="generic")["text"], "")

    def test_secrets_are_masked(self):
        for raw in ("curl -H 'Authorization: Bearer abc.S3CRET'", "API_KEY=S3CRET run",
                    "login --password S3CRET", "git clone https://me:S3CRET@host/x",
                    "echo S3CRET" + "a1" * 20):
            self.assertNotIn("S3CRET", cm.clean(raw), raw)
        self.assertEqual(cm.clean("npm test"), "npm test")

    def test_status(self):
        u = cm.reduce_status({"session_id": "a", "model": {"display_name": "Opus"},
                              "context_window": {"used_percentage": 71.4},
                              "cost": {"total_cost_usd": 1.84},
                              "rate_limits": {"five_hour": {"used_percentage": 62, "resets_at": 5}}})
        self.assertEqual((u["model"], u["ctx"], u["cost"], u["limits"]),
                         ("Opus", 71.4, 1.84, {"five_hour": [62, 5]}))
        self.assertEqual(cm.reduce_status({"session_id": "a"})["limits"], {})

    def test_hook_sends_signed_update(self):
        self.configure(url=self.serve(), key="k3y", account="work", host="laptop", tz="UTC0")
        r = self.cli("hook", data=json.dumps({
            "hook_event_name": "PermissionRequest", "session_id": "z", "cwd": "/x/demo",
            "tool_name": "Bash", "tool_input": {"command": "ls"}, "prompt": "SECRET"}))
        self.assertEqual((r.returncode, r.stderr), (0, ""))
        u = self.updates.get_nowait()
        self.assertEqual({k: u[k] for k in ("name", "state", "text", "account", "host", "tz")},
                         {"name": "demo", "state": "n", "text": "Run: ls", "account": "work",
                          "host": "laptop", "tz": "UTC0"})
        self.assertNotIn("SECRET", json.dumps(u))

    def test_signature_matches_body(self):
        sent = []
        original = urllib.request.urlopen
        self.addCleanup(setattr, urllib.request, "urlopen", original)
        urllib.request.urlopen = lambda req, timeout: sent.append(req) or open(os.devnull)
        cm.post({"ping": 1}, {"url": "http://h", "key": "k3y"})
        req = sent[0]
        self.assertEqual(req.get_header("X-signature"),
                         hmac.new(b"k3y", req.data, hashlib.sha256).hexdigest())

    def test_private_drops_text(self):
        self.configure(url=self.serve(), private=True)
        self.cli("hook", data=json.dumps({
            "hook_event_name": "PreToolUse", "session_id": "z", "cwd": "/x/demo",
            "tool_name": "Bash", "tool_input": {"command": "ls"}}))
        u = self.updates.get_nowait()
        self.assertEqual((u["name"], u["state"], u["text"]), ("demo", "w", ""))

    def test_hook_never_fails_and_backs_off(self):
        self.configure(url="http://127.0.0.1:1")
        for data in ("", "nope", "[]", "{}"):
            r = self.cli("hook", "--unknown", data=data)
            self.assertEqual((r.returncode, r.stdout), (0, ""), data)
        ev = json.dumps({"hook_event_name": "Stop", "session_id": "q"})
        self.assertIn("claude_monitor", self.cli("hook", data=ev).stderr)
        self.assertEqual(self.cli("hook", data=ev).stderr, "")  # skipped for a while
        self.configure(url=self.serve())
        os.utime(self.dir / "down", (0, 0))
        self.cli("hook", data=ev)
        self.assertEqual(self.updates.qsize(), 1)
        self.assertFalse((self.dir / "down").exists())

    def test_relay_rejects_bad_requests(self):
        url = self.serve()

        def post(body, headers):
            req = urllib.request.Request(url + "/update", data=body, headers=headers)
            with self.assertRaises(urllib.error.HTTPError) as c:
                urllib.request.urlopen(req, timeout=3)
            c.exception.close()
            return c.exception.code
        ok = {"X-Claude-Monitor": "1"}
        self.assertEqual(post(b"{}", {}), 403)
        for body in (b"[]", b"nope", b'{"now":1}', b"x" * 5000):
            self.assertEqual(post(body, ok), 400)

    def test_usb_end_to_end(self):
        master, slave = pty.openpty()
        tty.setraw(slave)
        os.set_blocking(master, False)
        with subprocess.Popen([sys.executable, SCRIPT, "run", "--listen", "0",
                               "--port", os.ttyname(slave)], env=self.env,
                              stdout=subprocess.PIPE, text=True) as p:
            try:
                p.stdout.readline()
                buf, end = b"", time.time() + 8
                while b"\n" not in buf:
                    self.assertLess(time.time(), end)
                    try:
                        buf += os.read(master, 4096)
                    except BlockingIOError:
                        time.sleep(0.05)
                first = json.loads(buf.splitlines()[0])
                self.assertLess(abs(first["now"] - time.time()), 10)
            finally:
                p.kill()
        os.close(master)
        os.close(slave)

    def test_install_keeps_settings_and_repeats(self):
        f = self.home / ".claude" / "settings.json"
        f.parent.mkdir()
        mine = {"hooks": [{"type": "command", "command": "mine"}]}
        old = {"hooks": [{"type": "command", "command": "python3 /o/claude_monitor.py hook --url x"}]}
        original = json.dumps({"theme": "dark", "hooks": {"Stop": [mine, old]},
                               "statusLine": {"type": "command", "command": "my 'line'"}})
        f.write_text(original)
        url = self.serve()
        r = self.cli("install", "--url", url, "--key", "k", "--account", "work")
        self.assertEqual((r.stdout.strip(), r.stderr), ("ready", ""))
        r = self.cli("install", "--json", data=json.dumps({"host": "pc", "account": None}))
        self.assertEqual(r.stdout.strip(), "ready")
        self.assertEqual(self.updates.get_nowait()["ping"], 1)
        config = json.loads((self.dir / "config.json").read_text())
        self.assertEqual((config["host"], config["key"]), ("pc", "k"))
        self.assertEqual((self.dir / "config.json").stat().st_mode & 0o777, 0o600)
        d = json.loads(f.read_text())
        self.assertEqual((d["theme"], d["hooks"]["Stop"][0]), ("dark", mine))
        self.assertEqual({k: len(v) for k, v in d["hooks"].items()},
                         {e: 2 if e == "Stop" else 1 for e in cm.EVENTS})
        hook = d["hooks"]["PreToolUse"][0]["hooks"][0]["command"]
        self.assertEqual(subprocess.run(hook, shell=True, input="x", text=True, env=self.env,
                                        stderr=subprocess.DEVNULL).returncode, 0)
        (self.dir / "claude_monitor.py").unlink()  # even a missing script must not block tools
        self.assertEqual(subprocess.run(hook, shell=True, input="x", text=True, env=self.env,
                                        stderr=subprocess.DEVNULL).returncode, 0)
        words = shlex.split(d["statusLine"]["command"])
        self.assertEqual(cm.flag(words, "--account"), "work")  # kept by the second install
        self.assertEqual((words[-2:], words.count("--then")), (["--then", "my 'line'"], 1))
        self.assertEqual(f.with_name("settings.json.claude-monitor.bak").read_text(), original)

    def test_install_reuses_sandbox_setup(self):
        self.assertIn("--key is missing", self.cli("install", "--url", "h").stderr)
        url = self.serve()
        cm.write_private(self.dir / "setup.json", json.dumps({"url": url, "key": "k", "host": "pc"}))
        self.assertEqual(self.cli("install", "--account", "me").stdout.strip(), "ready")
        config = json.loads((self.dir / "config.json").read_text())
        self.assertEqual([config[k] for k in ("url", "key", "host")], [url, "k", "pc"])

    def test_several_accounts(self):
        url = self.serve()
        self.cli("install", "--url", url, "--key", "k", "--account", "work")
        self.env["CLAUDE_CONFIG_DIR"] = str(self.home / "claude two")
        self.cli("install", "--account", "personal")
        self.cli("install", "--account", "third", "--config-dir", str(self.home / "three"))
        data = json.dumps({"hook_event_name": "Stop", "session_id": "q",
                           "rate_limits": {"five_hour": {"used_percentage": 5}}})
        while not self.updates.empty():
            self.updates.get()

        def accounts(folder):
            d = json.loads((self.home / folder / "settings.json").read_text())
            commands = [d["hooks"]["Stop"][0]["hooks"][0]["command"], d["statusLine"]["command"]]
            for c in commands:
                subprocess.run(c, shell=True, input=data, text=True, env=self.env, check=True)
                for f in self.home.glob("claude-monitor-*"):
                    f.unlink()  # forget what the status line sent last
            return [self.updates.get_nowait()["account"] for _ in commands]
        self.assertEqual(accounts(".claude"), ["work"] * 2)
        self.assertEqual(accounts("claude two"), ["personal"] * 2)
        self.assertEqual(accounts("three"), ["third"] * 2)
        self.env["CLAUDE_MONITOR_ACCOUNT"] = "token"
        self.assertEqual(accounts(".claude"), ["token"] * 2)

    def test_display_commands(self):
        self.configure(url=self.serve(), key="k")
        self.assertEqual(self.cli("settings", "--rotate", "0", "--night", "23-6").returncode, 0)
        self.assertEqual(self.updates.get_nowait()["settings"], {"rotate": 0, "from": 23, "to": 6})
        self.assertEqual(self.cli("forget", "old").stdout.strip(), "old removed")
        self.assertEqual(self.updates.get_nowait()["forget"], "old")
        self.assertIn("--night takes", self.cli("settings", "--night", "late").stderr)
        bad = self.home / "full.bin"
        bad.write_bytes(b"\xff" * 100)
        self.assertIn("not an app image", self.cli("update", str(bad)).stderr)

    def test_status_command_runs_the_original(self):
        self.configure(url=self.serve())
        for data in ('{"session_id":"a"}', "nope"):
            r = self.cli("status", "--then", "cat; exit 3", data=data)
            self.assertEqual((r.stdout, r.returncode, r.stderr), (data, 3, ""))
        self.assertEqual(self.updates.qsize(), 1)


if __name__ == "__main__":
    unittest.main()
