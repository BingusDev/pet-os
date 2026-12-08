#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# JACK IN client for macOS and Linux. Needs nothing installed: bash (3.2 or
# later), its /dev/tcp, sed, awk, ps, df, grep, and open (macOS) or xdg-open
# (Linux). It runs in Read mode: it never sends keys, never runs the PET's
# commands and never shares this computer's Internet. README.txt lists the gaps.
#
#   bash jackin-client.sh
#
# Environment (for tests; the defaults are the PET):
#   JACKIN_PET     the PET's address on the USB network   (10.55.0.1)
#   JACKIN_PORT    control port                           (7341)
#   JACKIN_OPENER  program that opens a URL               (open / xdg-open)
set -u
trap '' PIPE

PET_HOST=${JACKIN_PET:-10.55.0.1}
PET_PORT=${JACKIN_PORT:-7341}
APP_NAME="jackin-sh 1.0"
EXIT_CODE=0
READER_PID=
STATE_DIR=
NAVI_FILE=

case "$(uname -s)" in
    Darwin) OS=macos; OPENER=${JACKIN_OPENER:-open} ;;
    Linux) OS=linux; OPENER=${JACKIN_OPENER:-xdg-open} ;;
    *) echo "JACK IN: this client is for macOS and Linux only." >&2; exit 1 ;;
esac

log() { printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*"; }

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
    log "scan done (read-only). Defender is Windows-only, so it shows as ?."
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
    if [ "$ok" = true ]; then log "$navi: $text"; else log "$navi couldn't answer: $text"; fi
    [ -n "$cmd" ] && log "$navi wants to run: $cmd (not run: this client runs no PET commands)"
}

handle_run() {
    local id cmd
    id=$(json_raw id "$1")
    valid_json_id "$id" || id=null
    cmd=$(json_str cmd "$1")
    log "PET asked to run: $cmd (not run: this client stays in Read mode)"
    send "{\"t\":\"result\",\"id\":$id,\"ok\":false,\"reason\":\"read-only\",\"out\":\"\"}"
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
    local line=$1 kind title url direct item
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
        log "opening $title in your browser (RomM web player via the PET)"
        open_url "$url"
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

handle() {
    local line=$1 t id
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
        ask) log "PET asks for $(json_str what "$line") access. This client can't grant it and stays in Read mode (see README.txt)." ;;
        agent_more)
            send '{"t":"agent_more","yes":false}'
            log "$(get_navi) wanted more steps; declined (no commands run here)." ;;
        agent_stop) log "$(get_navi) stopped early: $(json_str why "$line")" ;;
        net_open)
            id=$(json_raw id "$line")
            valid_json_id "$id" || id=null
            send "{\"t\":\"net_fail\",\"id\":$id}"
            log "PET asked to share this computer's Internet; the Mac/Linux client doesn't do that (see README.txt)." ;;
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
    log "keys: c = say something to $(get_navi)   s = scan again   h = this help   q = jack out"
}

cleanup_state() {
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

keyboard_loop() {
    local key text
    while printf '> '; IFS= read -r key; do
        case "$key" in
            c|C)
                printf 'to %s: ' "$(get_navi)"
                IFS= read -r text || break
                if [ -n "$text" ]; then
                    send "{\"t\":\"chat\",\"text\":$(jstr "$text")}"
                    log "you: $text"
                fi ;;
            s|S) do_scan ;;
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
    printf '%s\n' "$NAVI" >"$NAVI_FILE"

    if ! { ifconfig 2>/dev/null || ip -4 addr 2>/dev/null; } | grep -q '10\.55\.0\.'; then
        log "no 10.55.0.x address on this computer yet; the PET's network link may still be coming up."
    fi

    trap cleanup_state EXIT
    trap 'EXIT_CODE=1; shutdown_now' USR1
    trap 'shutdown_now' TERM INT HUP

    send "$(hello_line)"
    reader_loop &
    READER_PID=$!
    log "connected to the PET at $PET_HOST. Type h for keys."
    do_scan
    keyboard_loop
    # stdin closed (not a terminal): stay until the PET or the link ends.
    wait "$READER_PID" 2>/dev/null
    shutdown_now
}

main
