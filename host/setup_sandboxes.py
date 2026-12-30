#!/usr/bin/env python3
"""Connect Docker sandboxes to the display. Run this on the host.

  setup_sandboxes.py --url http://192.168.1.50 --account work
                                  all running sandboxes; asks for the key once
  setup_sandboxes.py              again, with the remembered address and key
  setup_sandboxes.py NAME...      only these (starts them if stopped)
  setup_sandboxes.py --dry-run    show what would be set up

Safe to repeat: run it again after creating a sandbox or updating the script.
"""
import argparse
import json
import socket
import subprocess
import sys
from pathlib import Path

import claude_monitor as cm

SCRIPT = Path(cm.__file__).resolve()
# Runs inside the sandbox. Stdin: one line of settings, then the hook script.
INSTALL = """
set -e
[ -d "$HOME/.claude" ] || { echo "no Claude Code here, skipped"; exit 0; }
command -v python3 >/dev/null || { echo "python3 is missing"; exit 1; }
IFS= read -r options
mkdir -p "$HOME/.claude-monitor"
cat > "$HOME/.claude-monitor/claude_monitor.py"
printf '%s' "$options" | python3 "$HOME/.claude-monitor/claude_monitor.py" install --json
"""


def running_sandboxes():
    out = subprocess.run(["sbx", "ls", "--json"], capture_output=True, text=True)
    if out.returncode:
        sys.exit(f"sbx ls failed: {out.stderr.strip()}")
    data = json.loads(out.stdout or "[]")
    if isinstance(data, dict):
        data = next((v for v in data.values() if isinstance(v, list)), [])
    rows = [{str(k).lower(): v for k, v in d.items()} for d in data]
    if any("name" not in r or "status" not in r for r in rows):
        sys.exit("unexpected `sbx ls --json` output; pass the sandbox names instead")
    return [r["name"] for r in rows if str(r["status"]).lower() == "running"]


def main():
    p = argparse.ArgumentParser(description="Connect Docker sandboxes to the display")
    p.add_argument("names", nargs="*")
    cm.add_options(p)
    p.add_argument("--dry-run", action="store_true")
    a = p.parse_args()
    names = a.names or running_sandboxes()
    if not names:
        sys.exit("no running sandboxes")
    if a.dry_run:
        print("\n".join(names))
        return
    saved_path = cm.HOME_DIR / "setup.json"
    saved = json.loads(saved_path.read_text()) if saved_path.exists() else {}
    url = a.url or saved.get("url") or input("Display address (http://...): ").strip()
    if "://" not in url:
        url = "http://" + url
    key = a.key or saved.get("key") or input("Key from the display's Wi-Fi screen: ").strip()
    host = a.host or saved.get("host") or socket.gethostname().split(".")[0]
    cm.write_private(saved_path, json.dumps({"url": url, "key": key, "host": host}))
    # account and private stay as they are in a sandbox unless given here.
    options = {"url": url, "key": key, "host": host[:12], "tz": cm.local_tz() or None,
               "account": a.account, "private": a.private}
    failed = False
    for name in names:
        r = subprocess.run(["sbx", "exec", "-i", name, "sh", "-c", INSTALL],
                           input=json.dumps(options) + "\n" + SCRIPT.read_text(),
                           capture_output=True, text=True)
        result = (r.stdout if r.returncode == 0 else r.stderr or r.stdout).strip()
        print(f"{name}: {result or f'failed, exit code {r.returncode}'}")
        failed |= r.returncode != 0
    sys.exit(failed)


if __name__ == "__main__":
    main()
