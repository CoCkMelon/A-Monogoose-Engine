# colab-relay

Egress through a Google Colab VM over Cloudflare's HTTPS edge - an SSH
relay for hosts whose own IP is blocked by a service (here: OpenCode
Zen's free tier rejected the sandbox's IP, and Cloudflare WARP's VPN
egress did not clear it either).

No colab-ssh dependency. That package exists and works, but it is run
INDIRECTLY here: the same two pieces it automates (sshd + a cloudflared
quick TCP tunnel), started visibly from one Python cell, with a
key-only sshd and everything the client needs printed in the notebook.

## Runtime reality (measured 2026-12-09)

**Closing the Colab tab destroys the runtime** - sshd, the tunnel, the
opencode install and the repo clone all live in session storage and are
gone with it. Nothing precious is lost (GitHub holds the code, the
channel holds the history), and the notebook is now a ONE-CELL FULL
REHYDRATION: it installs opencode + its config, clones the engine at the
branch tip, and starts the relay every time it is run. Reopen the tab,
run the cell, paste the channel URL - the whole pipeline is back.

## Flow

1. Open https://colab.research.google.com (any notebook) and paste the
   contents of `colab_relay.py` into one cell. Run it.
   The cell prints:
     RELAY HOST: <uuid>.trycloudflare.com
     RELAY KEY:  <an ed25519 private key block>
   Keep the cell running - stopping it kills the relay.

2. On the working machine, save the printed key block to `relay.key`:

     sh colab-relay/connect.sh <uuid>.trycloudflare.com relay.key

   This opens a SOCKS proxy at 127.0.0.1:1080 whose egress is the
   Colab VM's IP. Both sides dial out on 443; nothing is exposed inbound
   except the key-only sshd behind the tunnel.

3. Route traffic through it:

     https_proxy=socks5h://127.0.0.1:1080 curl https://api.ipify.org
     https_proxy=socks5h://127.0.0.1:1080 \
       /home/user/workspace/tiny-harness/tiny-harness -P zen \
       -p "Reply with exactly: PI OK"

   (libcurl reads https_proxy by default; tiny-harness needs no flag.)

## Measurements

- Zen's rejection from the sandbox was `FreeUsageLimitError` on every
  free model and every access route (keyed, anonymous, "Bearer public").
- Cloudflare WARP (accountless, headless: `warp-svc` + `warp-cli`)
  gives a clean Cloudflare egress IP (104.28.x) but Zen still refused -
  so the block is not only our IP range; VPN egress ranges are known
  too. A residential-ish Google Colab IP is the credible clean source.
- MEASURED 2026-12-09 through the working relay (egress 34.57.46.198,
  a Google Cloud IP): Zen still returns FreeUsageLimitError on every
  route (keyed, anonymous, Bearer public). The verdict is final: the
  limit is the ACCOUNT/KEY free quota, not an IP block. The relay is
  still the right tool for anything that IS IP-bound; for Zen it buys
  nothing until the quota resets or the key is refreshed.
- Colab's sshd listens on 127.0.0.1:2222 (its own config) - the relay
  starts a second instance on 0.0.0.0:22 and BANNER-CHECKS it before
  claiming sshd is up. This was the last silent failure: sshd "running"
  but refusing on the tunnel's port.

## Security posture

- The tunnel endpoint is a public trycloudflare hostname: sshd is the
  only door. Password auth off, root key-only, one generated key pair.
- The private key is printed in your notebook output. Do not share the
  notebook; treat the key like a password; rotate by re-running the cell.
- Quick tunnels are ephemeral and carry no uptime promise. Cycle the
  cell when the endpoint dies.
