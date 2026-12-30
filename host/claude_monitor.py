#!/usr/bin/env python3
"""Show Claude Code session status on an ESP32 display.

  claude_monitor.py install [options]  add hooks and status line to
                                       ~/.claude/settings.json (see --help)
  claude_monitor.py run [--port P]     USB mode: pass updates on to the display
  claude_monitor.py weather CITY       choose the city for the weather screen
  claude_monitor.py settings [options] screen rotation and night brightness
  claude_monitor.py forget ACCOUNT     remove an account from the usage screen
  claude_monitor.py update FILE        install new firmware over Wi-Fi
  claude_monitor.py hook               called by Claude Code hooks (JSON on stdin)
  claude_monitor.py status             called as the status line command

Hooks send small updates to the display over Wi-Fi, signed with the key shown on
its Wi-Fi screen, or to `run` on this computer when no display address is set.

Sent: project folder name, state, a short line on the current tool (file name,
command or question, with likely secrets masked), model, context, cost and usage
limits. Prompts, replies and file contents are not. With --private the line on
the current tool is left out too. `run` needs pyserial, the rest only the stdlib.
"""
import argparse
import glob
import hashlib
import hmac
import json
import os
import queue
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HOME_DIR = Path(os.environ.get("CLAUDE_MONITOR_DIR") or Path.home() / ".claude-monitor")
LOCAL_PORT = 8791
WORKING, DONE, NEEDS = "w", "d", "n"
EVENTS = ("SessionStart", "UserPromptSubmit", "PreToolUse", "PostToolUse",
          "PermissionRequest", "Notification", "Stop", "StopFailure",
          "SessionEnd")
NEEDS_NOTIFICATIONS = ("permission_prompt", "elicitation_dialog",
                       "elicitation_url_dialog", "agent_needs_input")
CONFIG_KEYS = ("url", "key", "host", "tz", "private")
TEXT_MAX = 90
RETRY_SECONDS = 60


def ascii_text(value, size):
    return str(value or "").encode("ascii", "replace").decode()[:size]


def state_for(event):
    """Return the new state, or None when the event changes nothing."""
    name = event.get("hook_event_name")
    if name == "PreToolUse":
        return NEEDS if event.get("tool_name") == "AskUserQuestion" else WORKING
    if name in ("UserPromptSubmit", "PostToolUse"):
        return WORKING
    if name in ("SessionStart", "Stop", "StopFailure"):
        # SessionStart also fires on compaction, in the middle of a turn.
        return None if event.get("source") == "compact" else DONE
    if name == "PermissionRequest":
        return NEEDS
    if name == "Notification" and event.get("notification_type") in NEEDS_NOTIFICATIONS:
        return NEEDS
    return None


SECRET_PATTERNS = (
    (re.compile(r"(?i)(authorization:?|bearer)\s+(basic\s+|bearer\s+)?[^\s\"']+"), r"\1 ***"),
    (re.compile(r"(?i)([\w-]*(?:token|key|secret|passw(?:or)?d)[\w-]*)(\s*[=:]\s*|\s+)[^\s\"']+"),
     r"\1\2***"),
    (re.compile(r"://[^/\s:@]+:[^/\s@]+@"), "://***@"),
    (re.compile(r"[A-Za-z0-9_\-]{32,}"), "***"),
)


def clean(text):
    text = " ".join(str(text or "").split())
    for pattern, repl in SECRET_PATTERNS:
        text = pattern.sub(repl, text)
    return ascii_text(text, TEXT_MAX)


def describe(event, asking=False):
    """One short line on what a tool call does, or what Claude is asking."""
    tool = str(event.get("tool_name") or "")
    args = event.get("tool_input")
    args = args if isinstance(args, dict) else {}
    if tool == "AskUserQuestion":
        questions = args.get("questions") or [{}]
        return clean(questions[0].get("question") or "Has a question")
    if tool == "Bash":
        if asking:
            return clean(f"Run: {args.get('command', '')}")
        return clean(args.get("description") or args.get("command"))
    path = args.get("file_path") or args.get("notebook_path")
    verb = {"Edit": "Edit", "Write": "Write", "NotebookEdit": "Edit", "Read": "Read"}.get(tool)
    if verb and path:
        return clean(f"{verb} {os.path.basename(str(path))}")
    if tool in ("Grep", "Glob"):
        return "Search files"
    if tool == "WebFetch":
        return clean(f"Fetch {urllib.parse.urlparse(str(args.get('url', ''))).hostname or 'page'}")
    if tool == "WebSearch":
        return "Search the web"
    if tool in ("Agent", "Task"):
        return clean(f"Agent: {args.get('description', '')}")
    if tool == "ExitPlanMode":
        return "Approve the plan" if asking else "Plan ready"
    if tool.startswith("mcp__"):
        return clean(tool.split("__")[-1].replace("_", " "))
    return clean(tool)


def session_key(session):
    return hashlib.sha256(str(session).encode()).hexdigest()[:8]


def reduce_event(event):
    """Strip a hook event down to the only fields that are stored or sent."""
    session = event.get("session_id")
    if not session:
        return None
    name = event.get("hook_event_name")
    state = "end" if name == "SessionEnd" else state_for(event)
    if state is None:
        return None
    text = ""
    if state == NEEDS:
        # Notifications carry only a generic message; "" keeps a better text.
        text = describe(event, asking=True) if event.get("tool_name") else ""
    elif state == WORKING:
        text = describe(event) if name == "PreToolUse" else "Thinking"
    return {"key": session_key(session), "state": state, "text": text,
            "name": ascii_text(os.path.basename(event.get("cwd") or "") or "claude", 20)}


def number(value):
    ok = isinstance(value, (int, float)) and not isinstance(value, bool)
    return value if ok and 0 <= value < 1e11 else None


def reduce_status(data):
    """Pick the displayed numbers out of the status line JSON."""
    def dig(*path):
        d = data
        for k in path:
            d = d.get(k) if isinstance(d, dict) else None
        return d
    if not data.get("session_id"):
        return None
    limits = {}
    for name in ("five_hour", "seven_day"):
        pct = number(dig("rate_limits", name, "used_percentage"))
        if pct is not None:
            limits[name] = [pct, number(dig("rate_limits", name, "resets_at"))]
    return {"key": session_key(data["session_id"]),
            "model": clean(dig("model", "display_name"))[:20],
            "ctx": number(dig("context_window", "used_percentage")),
            "cost": number(dig("cost", "total_cost_usd")),
            "limits": limits}


def load_config(name="config.json"):
    try:
        d = json.loads((HOME_DIR / name).read_text())
        return d if isinstance(d, dict) else {}
    except (OSError, ValueError):
        return {}


def write_private(path, text):
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=path.parent, suffix=".tmp")  # mode 0600
    with os.fdopen(fd, "w") as f:
        f.write(text)
    os.replace(tmp, path)


def sign(config, message):
    return hmac.new(config["key"].encode(), message, hashlib.sha256).hexdigest()


def post(update, config, timeout=2):
    body = json.dumps({**update, "ts": int(time.time())}).encode()
    headers = {"Content-Type": "application/json", "X-Claude-Monitor": "1"}
    if config.get("key"):
        headers["X-Signature"] = sign(config, body)
    url = config.get("url") or f"http://127.0.0.1:{LOCAL_PORT}"
    req = urllib.request.Request(url.rstrip("/") + "/update", data=body, headers=headers)
    urllib.request.urlopen(req, timeout=timeout).close()


def flag(words, name):
    """The value after `name` in a command line, or None."""
    return words[words.index(name) + 1] if name in words[:-1] else None


def send(update, account=None):
    if update is None:
        return
    # When the display is off, do not make every tool call wait for it.
    down = HOME_DIR / "down"
    try:
        if 0 <= time.time() - down.stat().st_mtime < RETRY_SECONDS:
            return
    except OSError:
        pass
    config = load_config()
    if config.get("private") and "text" in update:
        update = {**update, "text": ""}
    # The variable is for switching accounts without separate config folders.
    account = os.environ.get("CLAUDE_MONITOR_ACCOUNT") or account
    if account:
        config["account"] = ascii_text(account, 12)
    for name in ("account", "host", "tz"):
        if config.get(name):
            update[name] = config[name]
    try:
        post(update, config)
    except Exception:
        write_private(down, "")
        raise
    down.unlink(missing_ok=True)


def status_line(raw, then, account=None):
    """Forward usage data, then run the status line command we replaced."""
    try:
        update = reduce_status(json.loads(raw))
        if update:
            # The status line redraws often: send changes, or every 30 seconds.
            cache = Path(tempfile.gettempdir()) / f"claude-monitor-{os.getuid()}-{update['key']}"
            body = json.dumps(update)
            fresh = cache.exists() and time.time() - cache.stat().st_mtime < 30
            if not (fresh and cache.read_text() == body):
                send(update, account)
                cache.write_text(body)
    except Exception:
        pass  # stderr and errors would disturb the status line
    if then:
        return subprocess.run(then, shell=True, input=raw, text=True).returncode
    return 0


def make_handler(updates):
    class Handler(BaseHTTPRequestHandler):
        timeout = 5

        def do_POST(self):
            # The custom header stops web pages from posting here cross-origin.
            if self.path != "/update" or self.headers.get("X-Claude-Monitor") != "1":
                return self.reply(403)
            try:
                size = int(self.headers.get("Content-Length", ""))
                update = json.loads(self.rfile.read(size)) if 0 < size <= 2000 else None
            except ValueError:
                update = None
            if not isinstance(update, dict) or "now" in update:
                return self.reply(400)
            try:
                updates.put_nowait(update)
            except queue.Full:
                return self.reply(503)
            self.reply(204)

        def reply(self, code):
            self.send_response(code)
            self.send_header("Content-Length", "0")
            self.end_headers()

        def log_message(self, *args):
            pass

    return Handler


def listen(port, updates):
    server = ThreadingHTTPServer(("127.0.0.1", port), make_handler(updates))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def find_port():
    ports = sorted(glob.glob("/dev/ttyUSB*") + glob.glob("/dev/ttyACM*")
                   + glob.glob("/dev/cu.usbserial*") + glob.glob("/dev/cu.wchusbserial*"))
    return ports[0] if ports else None


def local_tz():
    """This computer's time zone as a POSIX string, such as CET-1CEST,M3.5.0,M10.5.0/3."""
    try:
        last = Path("/etc/localtime").read_bytes().rstrip(b"\n").rsplit(b"\n", 1)[1].decode()
        if re.fullmatch(r"[\w<>+\-:,./]{3,47}", last):
            return last
    except (OSError, IndexError, UnicodeDecodeError):
        pass
    return ""


def run(port_arg, listen_port):
    try:
        import serial
    except ImportError:
        sys.exit("pyserial is missing: pip install pyserial")
    updates = queue.Queue(maxsize=200)
    try:
        listen(listen_port, updates)
    except OSError as e:
        sys.exit(f"cannot listen on 127.0.0.1:{listen_port}: {e}")
    print(f"listening on 127.0.0.1:{listen_port}", flush=True)
    tz, waiting = local_tz(), False
    while True:
        port = port_arg or find_port()
        try:
            if not port:
                raise OSError("no serial port found")
            link = serial.serial_for_url(port, 115200, timeout=0, write_timeout=2,
                                         do_not_open=True)
            link.dtr = link.rts = False  # do not hold the ESP32 in reset
            link.open()
            with link:
                print(f"connected to {port}", flush=True)
                waiting, clock_at = False, 0.0
                while True:
                    if time.monotonic() - clock_at >= 2 or not clock_at:
                        clock_at = time.monotonic()
                        line = {"now": int(time.time()), "tz": tz}
                    else:
                        try:
                            line = updates.get(timeout=0.2)
                        except queue.Empty:
                            line = None
                    if line:
                        link.write(json.dumps(line, separators=(",", ":")).encode() + b"\n")
                    link.read(4096)  # drain device logs
        except OSError as e:  # includes serial.SerialException
            if not waiting:
                print(f"waiting for display: {e}", flush=True)
            waiting = True
            time.sleep(2)


def install(options):
    """Add our hooks and status line to the user settings, keeping the rest."""
    # setup.json holds what was entered for setup_sandboxes.py on this computer.
    config = {**load_config("setup.json"), **load_config(),
              **{k: options[k] for k in CONFIG_KEYS if options.get(k) is not None}}
    if config.get("url") and "://" not in config["url"]:
        config["url"] = "http://" + config["url"]
    if config.get("url") and not config.get("key"):
        sys.exit("--key is missing: it is on the display's Wi-Fi screen")
    write_private(HOME_DIR / "config.json", json.dumps(config, indent=2) + "\n")
    # Run a copy, so that moving or deleting the repository breaks nothing.
    source, target = Path(__file__).resolve(), HOME_DIR.resolve() / "claude_monitor.py"
    if source != target:
        shutil.copyfile(source, target)
    script = shlex.quote(str(target))
    folder = options.get("config_dir") or os.environ.get("CLAUDE_CONFIG_DIR") or "~/.claude"
    settings = Path(folder).expanduser() / "settings.json"
    data = json.loads(settings.read_text()) if settings.exists() else {}
    hooks = data.setdefault("hooks", {})
    line = data.get("statusLine") or {"type": "command"}
    then = line.get("command", "")
    account = options.get("account")
    if "claude_monitor.py" in then:  # reinstall: recover the account and wrapped command
        words = shlex.split(then)
        account = account if account is not None else flag(words, "--account")
        then = flag(words, "--then") or ""
    # Kept in the command, as each config folder can have its own account.
    account = f" --account {shlex.quote(account)}" if account else ""
    entry = {"hooks": [{"type": "command", "timeout": 5,
                        # Exit code 2 would block the tool, and python uses it too.
                        "command": f"python3 {script} hook{account} || true"}]}
    for event in EVENTS:
        kept = [g for g in hooks.get(event, [])
                if not any("claude_monitor.py" in h.get("command", "")
                           for h in g.get("hooks", []))]
        hooks[event] = kept + [entry]
    cmd = f"python3 {script} status{account}"
    if then:
        cmd += f" --then {shlex.quote(then)}"
    data["statusLine"] = {**line, "command": cmd}
    settings.parent.mkdir(parents=True, exist_ok=True)
    backup = settings.with_name("settings.json.claude-monitor.bak")
    if settings.exists() and not backup.exists():  # keep the original
        shutil.copy2(settings, backup)
    settings.write_text(json.dumps(data, indent=2) + "\n")
    (HOME_DIR / "down").unlink(missing_ok=True)
    try:
        post({"ping": 1}, config, timeout=6)
        return "ready"
    except OSError as e:
        return f"installed, but {explain(e)}"


def explain(e):
    if isinstance(e, urllib.error.HTTPError):
        return f"the display answered: {e.code} {e.read(80).decode(errors='replace').strip()}"
    return f"could not reach the display: {e}"


def display_config():
    return {**load_config("setup.json"), **load_config()}


def command(message, done):
    try:
        post(message, display_config(), timeout=6)
    except OSError as e:
        sys.exit(explain(e))
    print(done)


def change_settings(a):
    new = {k: v for k, v in (("rotate", a.rotate), ("level", a.night_level)) if v is not None}
    if a.night == "off":
        new.update({"from": 0, "to": 0})
    elif a.night:
        m = re.fullmatch(r"(\d{1,2})-(\d{1,2})", a.night)
        if not m:
            sys.exit("--night takes hours such as 22-7, or off")
        new.update({"from": int(m[1]), "to": int(m[2])})
    if not new:
        sys.exit("nothing to change, see: claude_monitor.py settings --help")
    command({"settings": new}, "settings changed")


def update_firmware(path):
    config = display_config()
    if not (config.get("url") and config.get("key")):
        sys.exit("run install or setup_sandboxes.py first: updates need the address and key")
    data = Path(path).read_bytes()
    # App images start with 0xE9 and carry this marker; full flash images do not.
    if data[:1] != b"\xe9" or data[32:36] != b"\x32\x54\xcd\xab":
        sys.exit(f"{path} is not an app image, use monitor-app.bin or firmware.bin")
    now, digest = str(int(time.time())), hashlib.sha256(data).hexdigest()
    req = urllib.request.Request(
        config["url"].rstrip("/") + "/firmware", data=data,
        headers={"Content-Type": "application/octet-stream", "X-Time": now, "X-SHA256": digest,
                 "X-Signature": sign(config, f"firmware:{now}:{digest}".encode())})
    print(f"sending {len(data) // 1024} KB...", flush=True)
    try:
        with urllib.request.urlopen(req, timeout=120) as r:
            print(r.read().decode().strip())
    except OSError as e:
        sys.exit(explain(e))


def add_options(p):
    p.add_argument("--url", help="display address, such as http://192.168.1.50")
    p.add_argument("--key", help="key from the display's Wi-Fi screen")
    p.add_argument("--account", help="name for this Claude subscription, such as work")
    p.add_argument("--host", help="name for this computer")
    p.add_argument("--private", action=argparse.BooleanOptionalAction, default=None,
                   help="do not send commands, file names or questions")


def main():
    # Hooks must never fail: Claude Code treats exit code 2 as "block this tool".
    if sys.argv[1:2] == ["hook"]:
        try:
            send(reduce_event(json.load(sys.stdin)), flag(sys.argv, "--account"))
        except Exception as e:
            print(f"claude_monitor: {e}", file=sys.stderr)
        return
    p = argparse.ArgumentParser(description="Claude Code status display")
    sub = p.add_subparsers(dest="cmd", required=True)
    i = sub.add_parser("install", help="add the hooks to Claude Code on this computer")
    add_options(i)
    i.add_argument("--config-dir", help="Claude config folder, default: "
                   "$CLAUDE_CONFIG_DIR or ~/.claude")
    i.add_argument("--json", action="store_true", help="read the options as JSON from stdin")
    s = sub.add_parser("status")
    s.add_argument("--account")
    s.add_argument("--then")
    w = sub.add_parser("weather", help="choose the city for the weather screen")
    w.add_argument("city", nargs="+")
    s = sub.add_parser("settings", help="screen rotation and night brightness")
    s.add_argument("--rotate", type=int, metavar="SECONDS", help="time per screen, 0 = off")
    s.add_argument("--night", metavar="FROM-TO", help="hours to dim, such as 22-7, or off")
    s.add_argument("--night-level", type=int, metavar="PERCENT", help="brightness at night")
    sub.add_parser("forget", help="remove an account from the usage screen").add_argument("account")
    sub.add_parser("update", help="install new firmware over Wi-Fi").add_argument("file")
    r = sub.add_parser("run", help="USB mode: pass updates on to the display")
    r.add_argument("--port", help="serial port, default: autodetect")
    r.add_argument("--listen", type=int, default=LOCAL_PORT, metavar="PORT")
    a, _ = p.parse_known_args()
    if a.cmd == "status":
        sys.exit(status_line(sys.stdin.read(), a.then, a.account))
    elif a.cmd == "install":
        options = json.load(sys.stdin) if a.json else {**vars(a), "tz": local_tz() or None}
        print(install(options))
    elif a.cmd == "weather":
        city = " ".join(a.city)[:32]
        command({"city": city}, f"weather city set to {city}")
    elif a.cmd == "settings":
        change_settings(a)
    elif a.cmd == "forget":
        command({"forget": a.account}, f"{a.account} removed")
    elif a.cmd == "update":
        update_firmware(a.file)
    else:
        try:
            run(a.port, a.listen)
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
