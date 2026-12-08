#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# JACK IN client for macOS and Linux. Needs nothing installed beyond what the
# system ships with (bash 3.2+, /dev/tcp, sed, awk, ps, df, grep, open/xdg-open;
# python3 enables Share PC Internet and the RomM 127.0.0.1 secure-context proxy;
# arecord/rec enables voice). Starts in Read mode by default; Ask mode (y/n per
# command) and Share PC Internet are opt-in keys. See README.txt.
#
#   bash jackin-client.sh
#
# Environment (for tests; the defaults are the PET):
#   JACKIN_PET          the PET's address on the USB network   (10.55.0.1)
#   JACKIN_PORT         control port                           (7341)
#   JACKIN_TUNNEL_PORT  Share PC Internet tunnel port          (7342)
#   JACKIN_OPENER       program that opens a URL               (open / xdg-open)
set -u
trap '' PIPE

PET_HOST=${JACKIN_PET:-10.55.0.1}
PET_PORT=${JACKIN_PORT:-7341}
PET_TUNNEL_PORT=${JACKIN_TUNNEL_PORT:-7342}
APP_NAME="jackin-sh 1.1"
EXIT_CODE=0
READER_PID=
STATE_DIR=
NAVI_FILE=
MODE_FILE=
NET_FILE=
PENDING_ID_FILE=
PENDING_CMD_FILE=
GAME_PROXY_PID=
GAME_PROXY_PORT=

case "$(uname -s)" in
    Darwin) OS=macos; OPENER=${JACKIN_OPENER:-open} ;;
    Linux) OS=linux; OPENER=${JACKIN_OPENER:-xdg-open} ;;
    *) echo "JACK IN: this client is for macOS and Linux only." >&2; exit 1 ;;
esac

# Rich PET-themed ANSI styling on interactive terminals; plain text when piped or NO_COLOR is set.
if [ -t 1 ] && [ -z "${NO_COLOR:-}" ]; then
    C_RST=$'\033[0m'
    C_DIM=$'\033[38;5;67m'
    C_CYAN=$'\033[1;38;5;81m'
    C_GOLD=$'\033[1;38;5;221m'
    C_PINK=$'\033[1;38;5;212m'
    C_GREEN=$'\033[1;38;5;84m'
    C_RED=$'\033[1;38;5;203m'
    C_BG_HEAD=$'\033[48;5;18;38;5;221;1m'
    IS_TTY=1
else
    C_RST="" C_DIM="" C_CYAN="" C_GOLD="" C_PINK="" C_GREEN="" C_RED="" C_BG_HEAD=""
    IS_TTY=0
fi

log() { printf '%s[%s]%s %s\n' "$C_DIM" "$(date +%H:%M:%S)" "$C_RST" "$*"; }

print_banner() {
    [ "$IS_TTY" -eq 1 ] || return 0
    printf '%s╔══════════════════════════════════════════════════════════════╗%s\n' "$C_CYAN" "$C_RST"
    printf '%s║%s  %s JACK IN! %s  %sPET-os Link%s  ·  %s%s:%s%s  ·  %sRead mode%s       %s║%s\n' \
        "$C_CYAN" "$C_RST" "$C_BG_HEAD" "$C_RST" "$C_CYAN" "$C_RST" "$C_GREEN" "$PET_HOST" "$PET_PORT" "$C_RST" "$C_GOLD" "$C_RST" "$C_CYAN" "$C_RST"
    printf '%s╚══════════════════════════════════════════════════════════════╝%s\n' "$C_CYAN" "$C_RST"
}

meter_bar() {
    local pct=${1:-0} level=${2:-0} col=$C_GREEN filled empty bar="" i
    [ "$level" -eq 1 ] && col=$C_GOLD
    [ "$level" -eq 2 ] && col=$C_RED
    case "$pct" in ''|*[!0-9]*) pct=0 ;; esac
    [ "$pct" -gt 100 ] && pct=100
    filled=$(( (pct + 5) / 10 ))
    empty=$(( 10 - filled ))
    i=0; while [ "$i" -lt "$filled" ]; do bar="${bar}#"; i=$((i + 1)); done
    i=0; while [ "$i" -lt "$empty" ]; do bar="${bar}-"; i=$((i + 1)); done
    printf '%s[%s]%s' "$col" "$bar" "$C_RST"
}

# JSON string literal for $1. Strips ASCII control characters (except \t -> space, \n -> \\n).
jstr() {
    printf '"%s"' "$(printf '%s' "$1" |
        tr '\t' ' ' |
        tr -d '\000-\011\013-\037\177' |
        sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' |
        awk 'BEGIN { ORS = "" } NR > 1 { printf "\\n" } { printf "%s", $0 }')"
}

# Extract top-level key $1 from a one-line JSON object $2 (mode: str or raw).
# Parses left-to-right respecting strings and nested objects/arrays instead of greedy regex.
json_field() {
    awk -v target="$1" -v mode="$3" '
    function skip_ws() {
        while (pos <= len && substr(s, pos, 1) ~ /[ \t\r\n]/) pos++
    }
    function read_str(   out, c, nx) {
        if (substr(s, pos, 1) != "\"") return ""
        pos++
        out = ""
        while (pos <= len) {
            c = substr(s, pos, 1)
            pos++
            if (c == "\\") {
                if (pos > len) break
                nx = substr(s, pos, 1)
                pos++
                if (nx == "n") out = out "\n"
                else if (nx == "t") out = out "\t"
                else if (nx == "r") out = out ""
                else out = out nx
            } else if (c == "\"") {
                return out
            } else {
                out = out c
            }
        }
        return out
    }
    function skip_str(   c) {
        pos++
        while (pos <= len) {
            c = substr(s, pos, 1)
            pos++
            if (c == "\\") { pos++; continue }
            if (c == "\"") return
        }
    }
    function skip_nested(   depth, c) {
        depth = 0
        while (pos <= len) {
            c = substr(s, pos, 1)
            if (c == "\"") { skip_str(); continue }
            if (c == "{" || c == "[") depth++
            else if (c == "}" || c == "]") { depth--; pos++; if (depth <= 0) return; continue }
            pos++
        }
    }
    {
        s = $0; len = length(s); pos = 1
        skip_ws()
        if (substr(s, pos, 1) != "{") exit
        pos++
        while (pos <= len) {
            skip_ws()
            if (substr(s, pos, 1) == "}") exit
            if (substr(s, pos, 1) != "\"") exit
            k = read_str()
            skip_ws()
            if (substr(s, pos, 1) != ":") exit
            pos++
            skip_ws()
            vstart = pos
            c = substr(s, pos, 1)
            if (c == "\"") {
                val = read_str()
                raw = substr(s, vstart, pos - vstart)
                if (k == target) {
                    if (mode == "str") printf "%s", val
                    else printf "%s", raw
                    exit
                }
            } else if (c == "{" || c == "[") {
                skip_nested()
                if (k == target && mode == "raw") {
                    printf "%s", substr(s, vstart, pos - vstart)
                    exit
                }
            } else {
                while (pos <= len && substr(s, pos, 1) !~ /[,} \t\r\n]/) pos++
                if (k == target && mode == "raw") {
                    printf "%s", substr(s, vstart, pos - vstart)
                    exit
                }
            }
            skip_ws()
            if (substr(s, pos, 1) == ",") pos++
        }
    }' <<EOF
$2
EOF
}

# String value of top-level key $1 in the one-line JSON object $2.
json_str() {
    json_field "$1" "$2" str
}

# Raw value (string with its quotes, number, or bool) of top-level key $1 in $2.
json_raw() {
    json_field "$1" "$2" raw
}

# Validate extracted JSON id matches ^("[^"\\]*"|[0-9]+|null)$ (no control chars).
valid_json_id() {
    local id=$1 inner
    case "$id" in
        null) return 0 ;;
        \"*\")
            inner=${id#\"}
            inner=${inner%\"}
            case "$inner" in
                *\"*|*\\*|*[[:cntrl:]]*) return 1 ;;
                *) return 0 ;;
            esac ;;
        ''|*[!0-9]*) return 1 ;;
        *) return 0 ;;
    esac
}

# Serialize writes to FD 3 so reader_loop and main shell never interleave JSON lines.
send() {
    local msg=$1 rc=0 tries=0
    if [ -n "${STATE_DIR:-}" ] && command -v flock >/dev/null 2>&1; then
        (
            flock -x 9 || exit 1
            printf '%s\n' "$msg" >&3 2>/dev/null
        ) 9>"$STATE_DIR/send.lock" || rc=$?
    elif [ -n "${STATE_DIR:-}" ]; then
        while ! mkdir "$STATE_DIR/send.lockdir" 2>/dev/null; do
            tries=$((tries + 1))
            [ "$tries" -ge 200 ] && break
            sleep 0.05 2>/dev/null || sleep 1
        done
        printf '%s\n' "$msg" >&3 2>/dev/null || rc=$?
        rmdir "$STATE_DIR/send.lockdir" 2>/dev/null || true
    else
        printf '%s\n' "$msg" >&3 2>/dev/null || rc=$?
    fi
    [ "$rc" -eq 0 ] || link_lost
}

# Asks the main shell to quit. Called from the reader, so it signals the main
# shell ($$ is the main PID in a background subshell too).
link_lost() {
    log "the link to the PET is gone (unplugged, or the PET left Jack In)."
    kill -USR1 $$ 2>/dev/null
    quit_for_sure
}

request_quit() {
    kill -TERM $$ 2>/dev/null
    quit_for_sure
}

# The main shell is usually sitting in `read` at the prompt, and an old bash
# (macOS ships 3.2) may not run its trap until Return is pressed. The trap
# handler kills this reader first, so getting here a second later means it never
# ran: end the main shell outright rather than leave a dead session open.
quit_for_sure() {
    sleep 1
    log "closed."
    kill -KILL $$ 2>/dev/null
}

host_name() {
    if [ "$OS" = macos ]; then
        scutil --get ComputerName 2>/dev/null || hostname -s
    else
        hostname -s 2>/dev/null || hostname
    fi
}

# [T] twice on the PET trusts this computer: the PET makes a token, this client
# keeps it (for this user only) and shows it back in every hello. The PET keeps
# the list and can forget this computer at any time.
TRUST_FILE=${JACKIN_TRUST_FILE:-${XDG_CONFIG_HOME:-$HOME/.config}/pet-os/jackin-trust}
# Before rev31 the app was called AlicePET: carry this computer's trust over once.
# The Navi's name; the PET sends its [navi] name after hello.
NAVI=Alice
OLD_TRUST_FILE=${XDG_CONFIG_HOME:-$HOME/.config}/alicepet/jackin-trust
if [ -z "${JACKIN_TRUST_FILE:-}" ] && [ ! -e "$TRUST_FILE" ] && [ -r "$OLD_TRUST_FILE" ]; then
    mkdir -p "$(dirname "$TRUST_FILE")" && (umask 077 && cp "$OLD_TRUST_FILE" "$TRUST_FILE") 2>/dev/null || true
fi

get_navi() {
    local n=""
    if [ -n "${NAVI_FILE:-}" ] && [ -r "$NAVI_FILE" ]; then
        IFS= read -r n <"$NAVI_FILE" 2>/dev/null || true
    fi
    printf '%s' "${n:-$NAVI}"
}

get_mode() {
    local m="read"
    if [ -n "${MODE_FILE:-}" ] && [ -r "$MODE_FILE" ]; then
        IFS= read -r m <"$MODE_FILE" 2>/dev/null || true
    fi
    [ "$m" = "ask" ] && printf 'ask' || printf 'read'
}

set_mode() {
    local m=$1
    [ -n "${MODE_FILE:-}" ] && printf '%s\n' "$m" >"$MODE_FILE.tmp" && mv -f "$MODE_FILE.tmp" "$MODE_FILE"
}

get_net() {
    local n="0"
    if [ -n "${NET_FILE:-}" ] && [ -r "$NET_FILE" ]; then
        IFS= read -r n <"$NET_FILE" 2>/dev/null || true
    fi
    [ "$n" = "1" ] && printf '1' || printf '0'
}

set_net() {
    local n=$1
    [ -n "${NET_FILE:-}" ] && printf '%s\n' "$n" >"$NET_FILE.tmp" && mv -f "$NET_FILE.tmp" "$NET_FILE"
}

send_state() {
    local m n full=false net=false
    m=$(get_mode)
    n=$(get_net)
    [ "$m" = "ask" ] && full=true
    [ "$n" = "1" ] && net=true
    send "{\"t\":\"state\",\"full\":$full,\"admin\":false,\"net\":$net,\"input\":false,\"mode\":\"$m\"}"
}

trust_token() {
    local token=""
    [ -r "$TRUST_FILE" ] && IFS= read -r token <"$TRUST_FILE"
    case "$token" in
        *[!0-9a-f]*) token="" ;;
    esac
    [ "${#token}" -eq 64 ] && printf '%s' "$token"
    return 0
}

save_trust() {
    local token=$1
    case "$token" in
        *[!0-9a-f]*) token="" ;;
    esac
    if [ "${#token}" -ne 64 ]; then
        rm -f "$TRUST_FILE"
        log "the PET no longer trusts this computer."
        return 0
    fi
    if mkdir -p "$(dirname "$TRUST_FILE")" && (umask 077 && printf '%s\n' "$token" >"$TRUST_FILE"); then
        log "the PET trusts this computer now: next time it needs no [K]."
    else
        log "the PET trusted this computer, but the token could not be saved here."
    fi
}

# `time` is this computer's clock: the PET has none of its own and only takes it
# from a computer it trusts, or when its own is certainly wrong.
hello_line() {
    printf '{"t":"hello","host":%s,"os":"%s","user":%s,"admin":false,"full":false,"input":false,"mode":"read","app":%s,"time":%s,"trust":"%s"}' \
        "$(jstr "$(host_name)")" "$OS" "$(jstr "$(id -un)")" "$(jstr "$APP_NAME")" "$(date +%s)" "$(trust_token)"
}

# ---- scan: read-only checks, the same fields the Windows app sends -----------

scan_log() {
    local ok=true
    [ "$2" = 0 ] || ok=false
    if [ "$ok" = true ]; then log "> $1"; else log "> $1   (failed)"; fi
    send "{\"t\":\"log\",\"text\":$(jstr "$1"),\"ok\":$ok}"
}

scan_cpu() {
    if [ "$OS" = macos ]; then
        top -l 2 -n 0 -s 1 2>/dev/null | awk '
            /CPU usage/ { for (i = 1; i <= NF; i++) if ($i == "idle") { v = $(i - 1); gsub("%", "", v); busy = int(100 - v) } }
            END { if (busy == "") exit 1; print busy }'
    else
        local s1 s2
        s1=$(awk '/^cpu / { print; exit }' /proc/stat 2>/dev/null) || return 1
        [ -n "$s1" ] || return 1
        sleep 1
        s2=$(awk '/^cpu / { print; exit }' /proc/stat 2>/dev/null) || return 1
        [ -n "$s2" ] || return 1
        printf '%s\n%s\n' "$s1" "$s2" | awk '
            NR == 1 { for (i = 2; i <= NF; i++) t1 += $i; i1 = $5 + $6 }
            NR == 2 { for (i = 2; i <= NF; i++) t2 += $i; i2 = $5 + $6 }
            END {
                dt = t2 - t1; di = i2 - i1
                if (dt <= 0) exit 1
                b = int(100 * (dt - di) / dt)
                if (b < 0) b = 0; if (b > 100) b = 100
                printf "%d", b
            }'
    fi
}

scan_ram() {
    if [ "$OS" = macos ]; then
        total=$(sysctl -n hw.memsize 2>/dev/null) || return 1
        vm_stat 2>/dev/null | awk -v total="$total" '
            /page size of/ { ps = $8 }
            /Pages active:/ { gsub(/\./, "", $3); a = $3 }
            /Pages wired down:/ { gsub(/\./, "", $4); w = $4 }
            /Pages occupied by compressor:/ { gsub(/\./, "", $5); c = $5 }
            END { if (ps == "" || total == "") exit 1; printf "%d", int(100 * (a + w + c) * ps / total) }'
    else
        awk '/^MemTotal:/ { t = $2 } /^MemAvailable:/ { a = $2 }
            END { if (t > 0) printf "%d", int(100 * (t - a) / t); else exit 1 }' /proc/meminfo
    fi
}

scan_disk_free() {
    df -Pk / 2>/dev/null | awk 'NR == 2 && $2 > 0 { printf "%d", int(100 * $4 / $2); found = 1 } END { exit !found }'
}

scan_startup() {
    if [ "$OS" = macos ]; then
        ls "$HOME/Library/LaunchAgents" 2>/dev/null | wc -l | tr -d ' '
    else
        ls "$HOME/.config/autostart" 2>/dev/null | wc -l | tr -d ' '
    fi
}

# Top five processes by resident memory, as {name, mb} objects separated by commas.
scan_top() {
    local sep=
    ps -axo rss=,comm= 2>/dev/null | sort -rn | head -5 |
        awk '{ rss = $1; sub(/^ *[0-9]+ +/, ""); n = $0; sub(/.*\//, "", n); printf "%s\t%d\n", n, int(rss / 1024) }' |
        while IFS='	' read -r name mb; do
            printf '%s{"name":%s,"mb":%s}' "$sep" "$(jstr "$name")" "$mb"
            sep=,
        done
}

do_scan() {
    local cpu ram free startup top rc
    cpu=$(scan_cpu 3>&-); rc=$?; if [ "$rc" -ne 0 ] || [ -z "$cpu" ]; then cpu=""; rc=1; fi; scan_log "CPU load" "$rc"
    ram=$(scan_ram 3>&-); rc=$?; if [ "$rc" -ne 0 ] || [ -z "$ram" ]; then ram=""; rc=1; fi; scan_log "memory in use" "$rc"
    free=$(scan_disk_free 3>&-); rc=$?; if [ "$rc" -ne 0 ] || [ -z "$free" ]; then free=""; rc=1; fi; scan_log "disk free on /" "$rc"
    startup=$(scan_startup 3>&-); rc=$?; if [ "$rc" -ne 0 ] || [ -z "$startup" ]; then startup=""; rc=1; fi; scan_log "login items" "$rc"
    top=$(scan_top 3>&-); rc=$?; if [ "$rc" -ne 0 ] || [ -z "$top" ]; then top=""; rc=1; fi; scan_log "processes by memory" "$rc"
    send "{\"t\":\"scan\",\"cpu\":${cpu:-null},\"ram\":${ram:-null},\"disk\":\"/\",\"disk_free\":${free:-null},\"startup\":${startup:-null},\"defender\":\"?\",\"top\":[${top}]}"
    if [ "$IS_TTY" -eq 1 ]; then
        local c_lvl=0 r_lvl=0 d_lvl=0 used=0
        [ -n "$cpu" ] && [ "$cpu" -ge 90 ] && c_lvl=2 || { [ -n "$cpu" ] && [ "$cpu" -ge 60 ] && c_lvl=1; }
        [ -n "$ram" ] && [ "$ram" -ge 90 ] && r_lvl=2 || { [ -n "$ram" ] && [ "$ram" -ge 60 ] && r_lvl=1; }
        if [ -n "$free" ]; then
            used=$((100 - free))
            [ "$free" -lt 10 ] && d_lvl=2 || { [ "$free" -lt 20 ] && d_lvl=1; }
        fi
        printf '  %sCPU%s %s %s%%   %sRAM%s %s %s%%   %sDISK%s %s %s%% free\n' \
            "$C_CYAN" "$C_RST" "$(meter_bar "${cpu:-0}" "$c_lvl")" "${cpu:-?}" \
            "$C_CYAN" "$C_RST" "$(meter_bar "${ram:-0}" "$r_lvl")" "${ram:-?}" \
            "$C_CYAN" "$C_RST" "$(meter_bar "$used" "$d_lvl")" "${free:-?}"
    fi
    log "scan done (read-only). Defender is Windows-only, so it shows as ?."
}

# ---- Share PC Internet (reverse TCP tunnel via python3) ----------------------

kill_tunnels() {
    local pid
    if [ -n "${STATE_DIR:-}" ] && [ -r "$STATE_DIR/tunnels.pids" ]; then
        while IFS= read -r pid; do
            [ -n "$pid" ] && kill "$pid" 2>/dev/null || true
        done <"$STATE_DIR/tunnels.pids"
        : >"$STATE_DIR/tunnels.pids"
    fi
}

handle_net_open() {
    local line=$1 id host port raw_id
    id=$(json_raw id "$line")
    valid_json_id "$id" || id=null
    raw_id=$(printf '%s' "$id" | tr -d '"')
    host=$(json_str host "$line")
    port=$(json_raw port "$line")
    if [ "$(get_net)" != "1" ]; then
        send "{\"t\":\"net_fail\",\"id\":$id}"
        log "PET asked to share this computer's Internet; sharing is off (press n to enable)."
        return 0
    fi
    if ! command -v python3 >/dev/null 2>&1; then
        send "{\"t\":\"net_fail\",\"id\":$id}"
        log "Share PC Internet needs python3 on this computer."
        return 0
    fi
    case "$port" in
        ''|*[!0-9]*)
            send "{\"t\":\"net_fail\",\"id\":$id}"
            return 0 ;;
    esac
    if [ -z "$host" ] || [ "$port" -lt 1 ] || [ "$port" -gt 65535 ]; then
        send "{\"t\":\"net_fail\",\"id\":$id}"
        return 0
    fi
    (
        python3 - "$raw_id" "$host" "$port" "$PET_HOST" "$PET_TUNNEL_PORT" "${JACKIN_TEST_ALLOW_LOOPBACK:-0}" <<'PY' 3>&-
import ipaddress, socket, sys, threading

tid, host, port_s, pet_host, tunnel_port_s, allow_lo = sys.argv[1:7]
port = int(port_s)
tunnel_port = int(tunnel_port_s)

def is_blocked(ip_str):
    if allow_lo == "1":
        return False
    ip = ipaddress.ip_address(ip_str)
    if ip.is_loopback or ip.is_unspecified or ip.is_link_local or ip.is_multicast:
        return True
    if ip_str == pet_host:
        return True
    return False

infos = socket.getaddrinfo(host, port, type=socket.SOCK_STREAM)
upstream = None
for fam, stype, proto, _, sa in infos:
    if is_blocked(sa[0]):
        sys.exit(2)
    try:
        s = socket.socket(fam, stype, proto)
        s.settimeout(10)
        s.connect(sa)
        s.settimeout(None)
        upstream = s
        break
    except OSError:
        try:
            s.close()
        except Exception:
            pass
if upstream is None:
    sys.exit(3)

try:
    tunnel = socket.create_connection((pet_host, tunnel_port), timeout=10)
    tunnel.settimeout(None)
    tunnel.sendall(f"tunnel {tid}\n".encode("ascii"))
except OSError:
    upstream.close()
    sys.exit(4)

def pipe(src, dst):
    try:
        while True:
            data = src.recv(16384)
            if not data:
                break
            dst.sendall(data)
        try:
            dst.shutdown(socket.SHUT_WR)
        except OSError:
            pass
    except OSError:
        try:
            dst.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

t1 = threading.Thread(target=pipe, args=(upstream, tunnel), daemon=True)
t2 = threading.Thread(target=pipe, args=(tunnel, upstream), daemon=True)
t1.start()
t2.start()
t1.join()
t2.join()
try:
    upstream.close()
except OSError:
    pass
try:
    tunnel.close()
except OSError:
    pass
PY
        rc=$?
        if [ "$rc" -ne 0 ]; then
            send "{\"t\":\"net_fail\",\"id\":$id}"
        fi
    ) </dev/null >/dev/null 2>&1 &
    printf '%s\n' "$!" >>"$STATE_DIR/tunnels.pids"
}

# ---- RomM local 127.0.0.1 secure-context proxy (via python3) -----------------

start_game_proxy() {
    local target_host=$1 target_port=$2
    command -v python3 >/dev/null 2>&1 || return 1
    if [ -n "$GAME_PROXY_PID" ] && kill -0 "$GAME_PROXY_PID" 2>/dev/null && [ -n "$GAME_PROXY_PORT" ]; then
        printf '%s' "$GAME_PROXY_PORT"
        return 0
    fi
    local port_file="$STATE_DIR/game-proxy.port"
    rm -f "$port_file"
    python3 - "$target_host" "$target_port" "$port_file" <<'PY' </dev/null >/dev/null 2>&1 3>&- &
import socket, sys, threading

target_host, target_port_s, port_file = sys.argv[1:4]
target_port = int(target_port_s)

srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", 0))
srv.listen(32)
local_port = srv.getsockname()[1]
with open(port_file, "w") as f:
    f.write(f"{local_port}\n")

def pipe(src, dst):
    try:
        while True:
            data = src.recv(16384)
            if not data:
                break
            dst.sendall(data)
        try:
            dst.shutdown(socket.SHUT_WR)
        except OSError:
            pass
    except OSError:
        pass

def handle(client):
    try:
        up = socket.create_connection((target_host, target_port), timeout=10)
    except OSError:
        client.close()
        return
    t1 = threading.Thread(target=pipe, args=(client, up), daemon=True)
    t2 = threading.Thread(target=pipe, args=(up, client), daemon=True)
    t1.start(); t2.start(); t1.join(); t2.join()
    for s in (client, up):
        try:
            s.close()
        except OSError:
            pass

while True:
    try:
        c, _ = srv.accept()
        threading.Thread(target=handle, args=(c,), daemon=True).start()
    except OSError:
        break
PY
    GAME_PROXY_PID=$!
    local tries=0
    while [ ! -s "$port_file" ] && [ "$tries" -lt 40 ]; do
        sleep 0.05 2>/dev/null || sleep 1
        tries=$((tries + 1))
    done
    if [ -s "$port_file" ]; then
        IFS= read -r GAME_PROXY_PORT <"$port_file"
        printf '%s' "$GAME_PROXY_PORT"
        return 0
    fi
    return 1
}

# ---- PET messages ------------------------------------------------------------

handle_alice() {
    local line=$1 text heard cmd ok navi
    navi=$(get_navi)
    text=$(json_str text "$line")
    heard=$(json_str heard "$line")
    cmd=$(json_str cmd "$line")
    ok=$(json_raw ok "$line")
    [ -n "$heard" ] && log "you (voice): $heard"
    if [ "$ok" = true ]; then log "${C_PINK}${navi}${C_RST}: $text"; else log "${C_RED}${navi} couldn't answer${C_RST}: $text"; fi
    if [ -n "$cmd" ]; then
        if [ "$(get_mode)" = "ask" ]; then
            log "$navi suggests: $cmd (will ask [y/N] if the PET runs it)"
        else
            log "$navi wants to run: $cmd (not run: Read mode; press a for Ask mode)"
        fi
    fi
}

clear_pending_run() {
    rm -f "$PENDING_ID_FILE" "$PENDING_CMD_FILE" 2>/dev/null || true
}

decline_pending_run() {
    local reason=${1:-declined} id
    if [ -r "$PENDING_ID_FILE" ]; then
        IFS= read -r id <"$PENDING_ID_FILE" 2>/dev/null || true
        clear_pending_run
        valid_json_id "$id" || id=null
        send "{\"t\":\"result\",\"id\":$id,\"ok\":false,\"reason\":$(jstr "$reason"),\"out\":\"\"}"
    fi
}

handle_run() {
    local id cmd
    id=$(json_raw id "$1")
    valid_json_id "$id" || id=null
    cmd=$(json_str cmd "$1")
    if [ "$(get_mode)" != "ask" ]; then
        log "PET asked to run: $cmd (not run: Read mode; press a for Ask mode)"
        send "{\"t\":\"result\",\"id\":$id,\"ok\":false,\"reason\":\"read-only\",\"out\":\"\"}"
        return 0
    fi
    if [ -r "$PENDING_ID_FILE" ]; then
        log "PET asked to run another command while one is waiting; declined."
        send "{\"t\":\"result\",\"id\":$id,\"ok\":false,\"reason\":\"busy\",\"out\":\"\"}"
        return 0
    fi
    printf '%s\n' "$id" >"$PENDING_ID_FILE"
    printf '%s\n' "$cmd" >"$PENDING_CMD_FILE"
    log "PET wants to run (Ask mode): $cmd"
    log "Type y and press Return to run it, or n to decline."
}

run_pending_command() {
    local id cmd out rc
    [ -r "$PENDING_ID_FILE" ] && [ -r "$PENDING_CMD_FILE" ] || return 0
    IFS= read -r id <"$PENDING_ID_FILE"
    cmd=$(cat "$PENDING_CMD_FILE")
    clear_pending_run
    valid_json_id "$id" || id=null
    log "> $cmd"
    if command -v timeout >/dev/null 2>&1; then
        out=$(timeout 30 /bin/sh -c "$cmd" </dev/null 2>&1 3>&- | head -c 16384); rc=$?
    else
        out=$(/bin/sh -c "$cmd" </dev/null 2>&1 3>&- | head -c 16384); rc=$?
    fi
    local ok=false
    [ "$rc" -eq 0 ] && ok=true
    [ -n "$out" ] && printf '%s\n' "$out"
    send "{\"t\":\"result\",\"id\":$id,\"ok\":$ok,\"out\":$(jstr "$out")}"
    send "{\"t\":\"log\",\"text\":$(jstr "$cmd"),\"ok\":$ok}"
}

valid_pet_url() {
    local url=$1 rest hostport host port
    [ -n "$url" ] || return 1
    case "$url" in
        -*|*[[:space:]]*|*[[:cntrl:]]*) return 1 ;;
        http://*) rest=${url#http://} ;;
        *) return 1 ;;
    esac
    case "$rest" in
        */*) hostport=${rest%%/*} ;;
        *) return 1 ;;
    esac
    case "$hostport" in
        *:*)
            host=${hostport%%:*}
            port=${hostport#*:}
            case "$port" in
                ''|*[!0-9]*) return 1 ;;
            esac ;;
        *) host=$hostport ;;
    esac
    [ "$host" = "10.55.0.1" ] || [ "$host" = "$PET_HOST" ]
}

open_url() {
    if ! command -v "$OPENER" >/dev/null 2>&1; then
        log "no $OPENER on this computer; can't open $1"
        return 1
    fi
    "$OPENER" "$1" </dev/null >/dev/null 2>&1 3>&- || log "$OPENER failed for $1"
}

handle_play() {
    local line=$1 kind title url direct item open rest hostport host port path lp
    kind=$(json_str kind "$line")
    title=$(json_str title "$line")
    url=$(json_str url "$line")
    direct=$(json_str direct "$line")
    item=$(json_str item "$line")
    [ -n "$url" ] || return 0
    if ! valid_pet_url "$url"; then
        log "play link isn't an http link on the PET ($url); not opening it"
        return 0
    fi
    if [ "$kind" = game ]; then
        open=$url
        rest=${url#http://}
        hostport=${rest%%/*}
        path="/${rest#*/}"
        case "$hostport" in
            *:*) host=${hostport%%:*}; port=${hostport#*:} ;;
            *) host=$hostport; port=80 ;;
        esac
        if [ "$host" != "127.0.0.1" ] && lp=$(start_game_proxy "$host" "$port"); then
            open="http://127.0.0.1:${lp}${path}"
        fi
        log "opening $title in your browser (RomM web player via the PET, $open)"
        open_url "$open"
        [ -n "$direct" ] && log "if it doesn't load, RomM itself: $direct"
        return 0
    fi
    log "playing $title in your default player. Pause, seek and volume aren't available from this client."
    open_url "$url"
    # Nothing reports back from the external player. "handoff" sends the PET back
    # to its list without telling Jellyfin the play stopped ("stopped" ended the
    # transcode the player had just started reading).
    send "{\"t\":\"progress\",\"item\":$(jstr "$item"),\"pos\":0,\"paused\":false,\"state\":\"handoff\"}"
}

handle_voice_record() {
    local wav="$STATE_DIR/voice.wav" rec_pid b64
    rm -f "$wav"
    if [ "$OS" = linux ] && command -v arecord >/dev/null 2>&1; then
        log "recording (press Return to stop, max 15 s)..."
        arecord -q -f S16_LE -r 16000 -c 1 -d 15 "$wav" </dev/null >/dev/null 2>&1 3>&- &
        rec_pid=$!
    elif command -v rec >/dev/null 2>&1; then
        log "recording (press Return to stop, max 15 s)..."
        rec -q -r 16000 -c 1 -b 16 -e signed-integer "$wav" trim 0 15 </dev/null >/dev/null 2>&1 3>&- &
        rec_pid=$!
    else
        log "voice needs arecord (Linux) or sox/rec (macOS: brew install sox). Use c to type instead."
        return 0
    fi
    IFS= read -r _ || true
    kill -INT "$rec_pid" 2>/dev/null || true
    wait "$rec_pid" 2>/dev/null || true
    if [ ! -s "$wav" ]; then
        rm -f "$wav"
        log "nothing recorded."
        return 0
    fi
    b64=$(base64 <"$wav" 2>/dev/null | tr -d '\r\n')
    rm -f "$wav"
    if [ -z "$b64" ]; then
        log "couldn't encode voice clip."
        return 0
    fi
    send "{\"t\":\"voice\",\"wav\":\"$b64\"}"
    log "sent voice clip to $(get_navi)..."
}

handle() {
    local line=$1 t what
    t=$(json_str t "$line")
    case "$t" in
        pet) log "operator: $(json_str operator "$line")" ;;
        navi)
            NAVI=$(json_str name "$line" | tr -cd '[:print:]' | cut -c1-12)
            [ -n "$NAVI" ] || NAVI=Alice
            if [ -n "${NAVI_FILE:-}" ]; then
                printf '%s\n' "$NAVI" >"$NAVI_FILE.tmp" && mv -f "$NAVI_FILE.tmp" "$NAVI_FILE"
            fi
            log "Navi: $NAVI" ;;
        trust) save_trust "$(json_str token "$line")" ;;
        denied) log "the PET wants [K] pressed on it before a chip opens for this computer." ;;
        chips)
            log "PET chips: $(printf '%s' "$line" | grep -o '"name":"[^"]*"' | sed 's/"name":"//; s/"$//' | paste -sd, -)" ;;
        alice) handle_alice "$line" ;;
        run) handle_run "$line" ;;
        scan) do_scan ;;
        ask)
            what=$(json_str what "$line")
            case "$what" in
                net) log "PET asks to share this computer's Internet. Press n and Return to allow it." ;;
                full) log "PET asks for Ask/Full access. Press a and Return to allow confirmed commands (y/n per command)." ;;
                *) log "PET asks for $what access (not supported on Mac/Linux; see README.txt)." ;;
            esac ;;
        drop)
            what=$(json_str what "$line")
            if [ "$what" = "net" ]; then
                set_net 0
                kill_tunnels
                log "PET turned off Share PC Internet."
            elif [ "$what" = "full" ]; then
                set_mode read
                decline_pending_run read-only
                log "PET switched back to Read mode."
            fi ;;
        agent_more)
            if [ "$(get_mode)" = "ask" ]; then
                send '{"t":"agent_more","yes":true}'
            else
                send '{"t":"agent_more","yes":false}'
                log "$(get_navi) wanted more steps; declined (Read mode)."
            fi ;;
        agent_stop) log "$(get_navi) stopped early: $(json_str why "$line")" ;;
        net_open) handle_net_open "$line" ;;
        play) handle_play "$line" ;;
        jackout)
            log "PET says jack out: $(json_str why "$line")"
            request_quit ;;
        *) ;;
    esac
}

reader_loop() {
    trap - EXIT
    local line
    while IFS= read -r line; do
        handle "$line"
    done <&3
    link_lost
}

# ---- keyboard ----------------------------------------------------------------

show_help() {
    local m n
    m=$(get_mode)
    n=$(get_net)
    log "mode: $m   share internet: $([ "$n" = "1" ] && echo on || echo off)"
    log "keys: c = chat with $(get_navi)   v = voice   s = scan   a = toggle Ask/Read   n = toggle Share Internet   h = help   q = jack out"
}

cleanup_state() {
    kill_tunnels
    [ -n "$GAME_PROXY_PID" ] && kill "$GAME_PROXY_PID" 2>/dev/null || true
    [ -n "${STATE_DIR:-}" ] && rm -rf "$STATE_DIR" 2>/dev/null || true
}

shutdown_now() {
    trap '' TERM INT HUP USR1
    [ -n "$READER_PID" ] && kill "$READER_PID" 2>/dev/null
    printf '{"t":"bye","why":"closed"}\n' >&3 2>/dev/null
    exec 3>&- 2>/dev/null
    cleanup_state
    log "closed."
    exit "$EXIT_CODE"
}

print_prompt() {
    if [ "$IS_TTY" -eq 1 ]; then
        local m n mcol=$C_GOLD ncol=$C_DIM ntxt="NET OFF"
        m=$(get_mode)
        n=$(get_net)
        [ "$m" = "ask" ] && mcol=$C_CYAN
        [ "$n" = "1" ] && { ncol=$C_GREEN; ntxt="NET ON"; }
        printf '%s[%s%s%s|%s%s%s]%s %s%s%s > ' "$C_DIM" "$mcol" "$(printf '%s' "$m" | tr 'a-z' 'A-Z')" "$C_DIM" "$ncol" "$ntxt" "$C_DIM" "$C_RST" "$C_PINK" "$(get_navi)" "$C_RST"
    else
        printf '> '
    fi
}

keyboard_loop() {
    local key text
    while print_prompt; IFS= read -r key; do
        case "$key" in
            y|Y)
                if [ -r "$PENDING_ID_FILE" ]; then
                    run_pending_command
                else
                    log "no command waiting (h for help)"
                fi ;;
            c|C)
                printf 'to %s: ' "$(get_navi)"
                IFS= read -r text || break
                if [ -n "$text" ]; then
                    send "{\"t\":\"chat\",\"text\":$(jstr "$text")}"
                    log "you: $text"
                fi ;;
            v|V) handle_voice_record ;;
            s|S) do_scan ;;
            a|A)
                if [ "$(get_mode)" = "ask" ]; then
                    set_mode read
                    decline_pending_run read-only
                    send_state
                    log "Read mode: commands from the PET will be declined."
                else
                    set_mode ask
                    send_state
                    log "Ask mode: commands from the PET will prompt [y/N] here before running."
                fi ;;
            n|N)
                if [ -r "$PENDING_ID_FILE" ]; then
                    decline_pending_run declined
                    log "command declined."
                elif [ "$(get_net)" = "1" ]; then
                    set_net 0
                    kill_tunnels
                    send_state
                    log "stopped sharing this computer's Internet."
                elif ! command -v python3 >/dev/null 2>&1; then
                    log "Share PC Internet needs python3 on this computer."
                else
                    set_net 1
                    send_state
                    log "sharing this computer's Internet with the PET."
                fi ;;
            h|H|'?') show_help ;;
            q|Q) shutdown_now ;;
            '') ;;
            *) log "unknown key: $key (h for help)" ;;
        esac
    done
}

main() {
    # Open once: a probe connection would use up the PET's only accept.
    if ! exec 3<>"/dev/tcp/$PET_HOST/$PET_PORT" 2>/dev/null; then
        log "can't reach the PET at $PET_HOST:$PET_PORT."
        log "Plug the PET's USB-C cable into this computer, wait a few seconds, and run this again."
        exit 1
    fi
    STATE_DIR=$(umask 077 && mktemp -d "${TMPDIR:-/tmp}/jackin-sh.XXXXXX")
    NAVI_FILE="$STATE_DIR/navi"
    MODE_FILE="$STATE_DIR/mode"
    NET_FILE="$STATE_DIR/net"
    PENDING_ID_FILE="$STATE_DIR/pending.id"
    PENDING_CMD_FILE="$STATE_DIR/pending.cmd"
    printf '%s\n' "$NAVI" >"$NAVI_FILE"
    printf 'read\n' >"$MODE_FILE"
    printf '0\n' >"$NET_FILE"
    : >"$STATE_DIR/tunnels.pids"

    if ! { ifconfig 2>/dev/null || ip -4 addr 2>/dev/null; } | grep -q '10\.55\.0\.'; then
        log "no 10.55.0.x address on this computer yet; the PET's network link may still be coming up."
    fi

    trap cleanup_state EXIT
    trap 'EXIT_CODE=1; shutdown_now' USR1
    trap 'shutdown_now' TERM INT HUP

    send "$(hello_line)"
    reader_loop &
    READER_PID=$!
    print_banner
    log "connected to the PET at $PET_HOST. Type h for keys."
    do_scan
    keyboard_loop
    # stdin closed (not a terminal): stay until the PET or the link ends.
    wait "$READER_PID" 2>/dev/null
    shutdown_now
}

main
