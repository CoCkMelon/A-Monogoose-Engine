#!/bin/sh
# connect.sh - open a SOCKS proxy whose egress is the Colab relay's IP.
#
#   sh connect.sh <uuid>.trycloudflare.com relay.key [socks_port]
#
# Tunnel shape: ssh over Cloudflare's HTTPS edge. Both sides dial OUT on
# 443 (the client through `cloudflared access ssh`, the relay through a
# quick TCP tunnel) - no inbound ports anywhere. The relay runs sshd
# key-only; the SOCKS forward (-D) is what the rest of the tooling uses:
#
#   https_proxy=socks5h://127.0.0.1:1080 curl https://api.ipify.org
#   https_proxy=socks5h://127.0.0.1:1080 ./tiny-harness -P zen -p "..."
#
# Run it in the foreground (it holds the tunnel). Ctrl-C closes the relay.
set -eu

HOST="${1:?usage: connect.sh <relay-host> relay.key [port]}"
KEY="${2:-relay.key}"
PORT="${3:-1080}"

[ -f "$KEY" ] || { echo "connect.sh: no key file $KEY (paste the RELAY KEY from the notebook)" >&2; exit 2; }
chmod 600 "$KEY" 2>/dev/null || true

if ! command -v cloudflared >/dev/null 2>&1; then
    echo "connect.sh: fetching cloudflared..." >&2
    ARCH=$(uname -m)
    case "$ARCH" in
        x86_64)  CF=cloudflared-linux-amd64 ;;
        aarch64) CF=cloudflared-linux-arm64 ;;
        *) echo "connect.sh: unsupported arch $ARCH" >&2; exit 2 ;;
    esac
    mkdir -p "$HOME/.local/bin"
    curl -sSL -o "$HOME/.local/bin/cloudflared" \
        "https://github.com/cloudflare/cloudflared/releases/latest/download/$CF"
    chmod +x "$HOME/.local/bin/cloudflared"
    PATH="$HOME/.local/bin:$PATH"
fi

echo "connect.sh: SOCKS on 127.0.0.1:$PORT via $HOST (egress = the relay)" >&2
# ssh's raw errors on a dead tunnel ("websocket: bad handshake") read like
# a local failure; translate the two we actually hit
ssh -N -D "$PORT" \
    -o "ProxyCommand=cloudflared access ssh --hostname %h" \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
    -o ServerAliveInterval=30 -i "$KEY" root@"$HOST" 2> >(tee /tmp/connect-ssh.log >&2)
rc=$?
if grep -q "bad handshake\|Connection closed by remote host" /tmp/connect-ssh.log 2>/dev/null; then
    echo "connect.sh: the relay TUNNEL is down (the notebook cell stopped," >&2
    echo "  or quick-tunnel provisioning is rate-limited). Re-run the cell" >&2
    echo "  and use its fresh RELAY HOST + KEY." >&2
fi
exit $rc
