#!/usr/bin/env python3
"""colab/relay.py - the Colab half of the relay, driven over mayfly.chat.

WHAT IT IS. A Google Colab VM is a clean network egress point. This
script turns one into an SSH relay that the working machine reaches
through Cloudflare's HTTPS edge, and wires the whole thing to a Mayfly
Chat channel so nothing has to be copy-pasted between machines:

  - sshd (key-only, root, no passwords) on the Colab VM;
  - a cloudflared quick TCP tunnel in front of it, supervised (quick
    tunnels drop; the supervisor re-provisions and announces each new
    host on the channel);
  - the relay posts RELAY HOST + RELAY KEY to the channel and then
    answers commands posted there (!cmd, !status, !key, !script, !quit),
    so the operator (or an agent) drives it without touching the VM.

WHERE IT RUNS. Colab, and only Colab: the guard below refuses anywhere
else. This is load-bearing - an earlier revision happily ran in a
sandbox and its tunnel served that sandbox's localhost instead of
Colab, which is a failure that looks like success until the client
half mysteriously cannot connect.

THE CHANNEL. The full mayfly URL (with #key) is the only credential and
is embedded below at delivery time. Everyone holding it has root on the
relay: post commands, read output, delete the channel.

MAYFLY PROTOCOL. The single-file client (static/client.py) does the
crypto; this script drives it with the documented recovery rules: read
every page before posting, post with the final cursor, on a conflict
nothing was appended (re-read and repost), and NEVER blind-retry an
ambiguous post - verify by reading first. Commands that arrive inside a
conflict reply are queued, never dropped.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import time

# ---- delivery configuration -------------------------------------------
MAYFLY_URL = os.environ.get("RELAY_CHANNEL_URL", "https://mayfly.chat/c/huVmI_YkwoM4luLHTM2ZJg#rpZq0eVQuj79E0RPXaW5uYHw3DQnNmbIrODPrYYB4Ww")
NAME = "ColabRelay"
CLIENT = os.environ.get("RELAY_CLIENT", "/content/mayfly_client.py")

def importlib_util_find(name):
    import importlib.util
    return importlib.util.find_spec(name)

# ---- the guard --------------------------------------------------------
def require_colab() -> None:
    in_colab = os.path.isdir("/content") and (
        importlib_util_find("google.colab") is not None
        or os.environ.get("COLAB_RELEASE_TAG")
    )
    if not in_colab:
        sys.exit("relay.py: refusing to run - this is not a Google Colab "
                 "runtime. (Running it elsewhere makes the tunnel serve "
                 "the wrong host; run the notebook on Colab.)")

def sh(cmd, check=True):
    return subprocess.run(cmd, shell=True, check=check)

# ---- the relay half ---------------------------------------------------
def setup_ssh() -> None:
    os.makedirs("/run/sshd", exist_ok=True)
    if not shutil.which("sshd"):
        sh("DEBIAN_FRONTEND=noninteractive apt-get update -qq "
           "</dev/null >/dev/null 2>&1 || true")
        sh("DEBIAN_FRONTEND=noninteractive timeout 180 apt-get install -y -qq "
           "openssh-server </dev/null >/dev/null 2>&1")
    sh("ssh-keygen -A >/dev/null 2>&1")
    os.makedirs("/root/.ssh", exist_ok=True)
    if not os.path.exists("/root/.ssh/id_ed25519"):
        sh('ssh-keygen -t ed25519 -N "" -q -f /root/.ssh/id_ed25519')
    pub = open("/root/.ssh/id_ed25519.pub").read().strip()
    auth = "/root/.ssh/authorized_keys"
    have = open(auth).read() if os.path.exists(auth) else ""
    if pub not in have:
        with open(auth, "a") as f:
            f.write(pub + "\n")
    os.chmod(auth, 0o600)
    sh("sed -i 's/^#*\\s*PermitRootLogin.*/PermitRootLogin prohibit-password/' "
       "/etc/ssh/sshd_config")
    sh("sed -i 's/^#*\\s*PasswordAuthentication.*/PasswordAuthentication no/' "
       "/etc/ssh/sshd_config")
    # Colab's sshd config listens on 127.0.0.1:2222 - the tunnel targets
    # :22, where nothing listens ("Connection refused" at kex). Start our
    # own instance explicitly on 0.0.0.0:22 and leave theirs on 2222.
    sh("/usr/sbin/sshd -p 22 -o ListenAddress=0.0.0.0 -o ListenAddress=:: "
       ">/dev/null 2>&1 || /usr/sbin/sshd -p 22 >/dev/null 2>&1")
    # and PROVE the banner before claiming sshd is up: a running daemon
    # that is not serving the tunnel's port is exactly the failure this
    # guard exists for
    r = subprocess.run("timeout 3 bash -c 'exec 3</dev/tcp/127.0.0.1/22; "
                       "head -c 4 <&3'", shell=True, capture_output=True,
                       text=True)
    if "SSH" not in r.stdout:
        sys.exit("relay.py: sshd is not serving port 22 (banner check "
                 "failed) - the tunnel would deliver nothing")

def setup_cloudflared() -> None:
    if not shutil.which("cloudflared"):
        sh("timeout 120 wget -q -O /usr/local/bin/cloudflared "
           "https://github.com/cloudflare/cloudflared/releases/latest/"
           "download/cloudflared-linux-amd64 "
           "|| timeout 120 curl -sSL -o /usr/local/bin/cloudflared "
           "https://github.com/cloudflare/cloudflared/releases/latest/"
           "download/cloudflared-linux-amd64")
        sh("chmod +x /usr/local/bin/cloudflared")

def current_host() -> str:
    try:
        m = re.search(r"([a-z0-9-]+\.trycloudflare\.com)",
                      open("/tmp/cloudflared.log").read())
        return m.group(1) if m else ""
    except OSError:
        return ""

def ensure_tunnel() -> str:
    """Start/restart the quick tunnel until a host exists. Prints every
    fresh host; the caller announces on the channel. Returns the host."""
    host = current_host()
    if host:
        return host
    while True:
        with open("/tmp/cloudflared.log", "w") as log:
            p = subprocess.Popen(["cloudflared", "tunnel", "--url",
                                  "tcp://localhost:22"],
                                 stdout=log, stderr=subprocess.STDOUT)
        deadline = time.time() + 60
        while p.poll() is None and time.time() < deadline:
            time.sleep(3)
            host = current_host()
            if host:
                print(f"TUNNEL: {host}", flush=True)
                return host
        print("TUNNEL: provisioning failed or dropped - retrying in 5s",
              flush=True)
        time.sleep(5)

# ---- the mayfly half --------------------------------------------------
def mayfly(*args, stdin=None):
    return subprocess.run([sys.executable, CLIENT, MAYFLY_URL, *args],
                          capture_output=True, text=True, input=stdin)

def read_all(cursor):
    """Drain every page from `cursor`; return (messages, new_cursor)."""
    msgs, cur = [], cursor
    while True:
        r = mayfly("read", "--last", str(cur))
        if r.returncode != 0 or not r.stdout:
            if r.stderr.strip():
                print(f"mayfly read failed: {r.stderr.strip()[:200]}",
                      file=sys.stderr)
            return msgs, cur
        page = json.loads(r.stdout)
        msgs += page.get("messages", [])
        cur = page.get("last", cur)
        if not page.get("more"):
            return msgs, cur

def post(cursor, text):
    """CAS-post with the documented recovery rules. Returns
    (new_cursor, extra_messages): extra_messages arrived in a conflict
    reply and must be processed - never dropped. Never blind-retries."""
    extra = []
    for _ in range(5):
        r = mayfly("post", "--from", NAME, "--last", str(cursor),
                   stdin=text + "\n")
        if r.returncode == 0 and r.stdout:
            out = json.loads(r.stdout)
            if out.get("posted"):
                return out.get("last", cursor), extra
        if r.stdout:  # conflict: nothing appended; carry the news, repost
            out = json.loads(r.stdout)
            extra += out.get("messages", [])
            _, cursor = read_all(out.get("last", cursor))
            continue
        if r.stderr and '"posted":null' in r.stderr:
            # ambiguous: the post MAY have committed - verify, never resend
            msgs, cursor = read_all(cursor)
            extra += msgs
            if any(m.get("text") == text for m in msgs):
                return cursor, extra
            continue
        break
    print(f"mayfly post failed permanently: {(r.stderr or r.stdout or '')[:200]}",
          file=sys.stderr)
    return cursor, extra

class Bus:
    """The channel, with a queue so conflict-carried commands are not
    lost and every post updates the cursor."""
    def __init__(self):
        self.cursor = -1
        self.queue = []

    def send(self, text):
        self.cursor, extra = post(self.cursor, text)
        self.queue += extra

    def poll(self):
        msgs, self.cursor = read_all(self.cursor)
        self.queue += msgs
        out, self.queue = self.queue, []
        return out

# ---- command handling -------------------------------------------------
def run_command(cmd: str) -> str:
    try:
        r = subprocess.run(cmd, shell=True, capture_output=True, text=True,
                           timeout=180)
        out = (r.stdout + r.stderr)[-3000:]
        return (f"(exit {r.returncode})\n{out}" if out
                else f"(exit {r.returncode}, no output)")
    except subprocess.TimeoutExpired:
        return "(timed out after 180s)"

def say(msg: str) -> None:
    """Progress line: unbuffered locally AND on the channel - the cell
    output stays silent while setup blocks, so the channel is the only
    remote observability we have."""
    print(msg, flush=True)


def main() -> None:
    require_colab()
    if MAYFLY_URL.startswith("@"):
        sys.exit("relay.py: no channel URL embedded - run the published "
                 "notebook or set RELAY_CHANNEL_URL")
    say("setup: installing cryptography")
    sh("pip install -q cryptography >/dev/null 2>&1 || true")
    if not os.path.exists(CLIENT):
        say("setup: fetching the mayfly client")
        sh(f'wget -q -T 30 -O {CLIENT} https://mayfly.chat/static/client.py '
           f'|| curl -sS -m 30 -o {CLIENT} https://mayfly.chat/static/client.py')

    bus = Bus()
    bus.poll()  # catch up before the first post
    bus.send("/title Colab SSH relay")
    bus.send("setup: relay starting (Colab)")

    say("setup: sshd")
    bus.send("setup: sshd")
    setup_ssh()
    key = open("/root/.ssh/id_ed25519").read()

    say("setup: cloudflared")
    bus.send("setup: cloudflared")
    setup_cloudflared()

    say("setup: tunnel")
    host = ensure_tunnel()
    bus.send(f"RELAY HOST: {host}\nRELAY KEY:\n{key}")
    say(f"relay live on {host}; commands on the mayfly channel")

    while True:
        for m in bus.poll():
            if m.get("from") == NAME:
                continue
            text = (m.get("text") or "").strip()
            mid = m.get("id", 0)
            if text == "!ping":
                bus.send(f"/re {mid} pong")
            elif text == "!host":
                bus.send(f"/re {mid} RELAY HOST: {current_host() or '(down)'}")
            elif text == "!key":
                bus.send(f"/re {mid} {key}")
            elif text == "!status":
                h = current_host()
                bus.send(f"/re {mid} tunnel={'up ' + h if h else 'DOWN'}")
            elif text == "!script":
                body = open(__file__).read()
                bus.send(f"/re {mid} " + body[:14000])
            elif text.startswith("!cmd "):
                bus.send(f"/re {mid} {run_command(text[5:])}")
            elif text == "!quit":
                bus.send(f"/re {mid} relay stopping")
                return
        if not current_host():
            host = ensure_tunnel()
            bus.send(f"RELAY HOST: {host} (re-provisioned)")
        time.sleep(4)

if __name__ == "__main__":
    main()
