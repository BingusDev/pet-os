#!/usr/bin/env bash
# Start the Talk-to-Alice bridge for PET-os (cardputer-pet-terminal bridge/server.mjs).
#
# It reuses that project's .env (PET_BRIDGE_TOKEN, names) if there is one, but always
# talks to its own OpenClaw session (PET_SESSION_KEY, default agent:main:pet; delivery:
# none), never the chat session that .env's OPENCLAW_SESSION_KEY points at, so PET
# chats stay off Telegram and other channels.
#
# Your own Navi: PET_NAVI_NAME (default Alice) is the name the AI answers as, and
# PET_SESSION_KEY=agent:<your agent id>:pet picks another OpenClaw agent.
#
#   BIND_HOST=<mac tailscale ip> bin/pet-bridge.sh     tailnet only (for the device)
#   bin/pet-bridge.sh                                  127.0.0.1 only (desktop testing)
#   BIND_HOST=0.0.0.0 bin/pet-bridge.sh                every interface (LAN too)
#
# The bridge drives Alice (agent main, full tools), so any non-loopback bind
# requires PET_BRIDGE_TOKEN (in .env or the environment); the device sends it
# from /etc/pet-os.conf [bridge] token=.
#
# Push-to-talk: POST /api/pet/voice transcribes locally with openai-whisper
# (PET_VOICE_MODEL, default large-v3-turbo) and asks the same session.
#
# Foreground process; stop with Ctrl-C. No LaunchAgent is installed.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BRIDGE_ROOT="${BRIDGE_ROOT:-$HERE/../vendor/cardputer-pet-terminal}"
cd "$BRIDGE_ROOT"

CALLER_TOKEN="${PET_BRIDGE_TOKEN:-}"
# Names come from the caller's environment only, never from .env (which may name another Navi).
NAVI_NAME="${PET_NAVI_NAME:-Alice}"
DEVICE_NAME="${PET_DEVICE_NAME:-PET-os}"
if [[ -f .env ]]; then
  while IFS= read -r line || [[ -n "$line" ]]; do
    line="${line%$'\r'}"
    [[ -z "$line" || "$line" == \#* || "$line" != *=* ]] && continue
    key="${line%%=*}"
    value="${line#*=}"
    [[ "$key" =~ ^[A-Za-z_][A-Za-z0-9_]*$ ]] || continue
    if [[ ${#value} -ge 2 && "$value" == \"*\" ]]; then
      value="${value:1:${#value}-2}"
    elif [[ ${#value} -ge 2 && "$value" == \'*\' ]]; then
      value="${value:1:${#value}-2}"
    fi
    export "$key=$value"
  done < .env
fi

# A token from the caller's environment wins over .env (whose value is currently empty).
if [[ -n "$CALLER_TOKEN" ]]; then export PET_BRIDGE_TOKEN="$CALLER_TOKEN"; fi
SESSION_KEY="${PET_SESSION_KEY:-agent:main:pet}"
export OPENCLAW_SESSION_KEY="$SESSION_KEY"
export PET_SESSION_COMMANDS=0
export PET_ARTIFACT_DIR="${PET_ARTIFACT_DIR_PET_OS:-/tmp/pet-os-bridge}"
export PET_SESSION_STATE_PATH="$PET_ARTIFACT_DIR/session-state.json"
export PET_NAVI_NAME="$NAVI_NAME"
export PET_DEVICE_NAME="$DEVICE_NAME"

export BIND_HOST="${BIND_HOST:-127.0.0.1}"
if [[ "$BIND_HOST" != "127.0.0.1" && -z "${PET_BRIDGE_TOKEN:-}" ]]; then
  echo "Refusing to listen on $BIND_HOST without PET_BRIDGE_TOKEN (generate one: openssl rand -hex 24)." >&2
  exit 1
fi

# Create the session once; delivery stays "none", so replies are only read back by the bridge.
SESSION_PARAMS="$(node -e 'process.stdout.write(JSON.stringify({ key: process.argv[1] }))' -- "$SESSION_KEY")"
openclaw gateway call sessions.create --json --params "$SESSION_PARAMS" >/dev/null 2>&1 || true

# voice-route.mjs adds POST /api/pet/voice (local whisper -> same session); see that file.
exec node --import "$HERE/bind-host.mjs" --import "$HERE/voice-route.mjs" bridge/server.mjs
