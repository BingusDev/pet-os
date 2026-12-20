# JACK IN protocol (v2)

The PET is a USB device; the PC sees a read-only drive (`PET-OS`, the app)
and a network adapter. `usb-gadget.sh` gives the PET `10.55.0.1` and the PC
`10.55.0.2` (no gateway, no DNS, so the PC never routes through the PET).

**The PC always dials out.** Nothing listens on the PC, so there is no firewall
prompt and nothing to remove afterwards.

| Port (on the PET) | Use |
|---|---|
| 7340 | Built-in Web HUD (HTTP `GET /` + RFC 6455 WebSocket `GET /ws`; `[jackin] web_hud=on`, `web_port=7340`) |
| 7341 | Control line: one JSON object per line, UTF-8 |
| 7342 | Share PC Internet: tunnels the PC dials back |
| 7344 / 7345 | Media relay (file streams + site proxy for Jellyfin/RomM) |
| 7346 | Two-way File Drop HTTP server (`[jackin] file_port=7346`, token-authenticated) |
| 7347 | Optional Wireless / Tailscale Jack In listener (`[jackin] lan_listen=<ip>`, `lan_port=7347`; strictly requires `[T]` trusted token) |
| 127.0.0.1:3128 | HTTP proxy for PET programs while sharing (not reachable from the PC); Terminal SSH uses `pet-os --proxy-connect` as `ProxyCommand` |

One PC session at a time; a newer control connection replaces the old one
(the app relaunching itself elevated, or switching between USB TCP, Web HUD, and LAN).

## Who decides what

Everything that can change the PC is decided **on the PC**, by the person at its
keyboard: Full Access, Request Admin (the Windows UAC prompt) and Share PC
Internet are buttons in the app. The PET can *ask* for them (`ask`), can *take
them away* (`drop`, `jackout`), and can send a command (`run`) that the app
judges by its access mode: **Read** runs only read-only commands (Get-*,
Test-*, sort/select/format, ipconfig, whoami, systeminfo, tasklist... on Windows;
ps, df, uname, ip, ifconfig, journalctl, etc. on macOS/Linux) and blocks a
secret-path denylist (`.ssh`, `.aws`, `.kube`, `.gnupg`, `.netrc`, browser
credential stores, `.pem`/`.key`, `jackin-trust*`, `SAM`/`NTDS.dit`, etc.),
**Ask** shows Yes/No for each one, **Full** runs them except destructive ones
(delete, kill, uninstall, registry/boot/account/security/policy changes,
anything it can't parse), which still get Yes/No. The app decides; the PET
never can.

Alice's command loop: when she answers a `chat`/`voice` with a `CMD:` line, the
PET sends it as `run` with `agent: true`, and the `result` goes back to her as
the next turn, until she answers without a command. After 25 commands (Full;
8 in Read/Ask) for one message the PET holds her next one and sends
`agent_more`; the PC asks "Keep going?" and answers `agent_more` `yes`. Read mode (`state` `mode: "read"`), `abort` or JACK OUT ends it. Every command, from either side, is shown in
the app's live log and on the PET. The PC's microphone records only while
the person holds the app's talk button; the PET can't start it.

Since rev29 the PET asks for nothing by default: a linked PC gets `control` and
`terminal` in the first `pet` line and may talk to Alice at once. [K] on the PET
takes that back for the session, or gives it again. `[jackin] ask_on_pet=on`
brings the rev27/rev28 gate back: `open`, keys, `chat` and `voice` are refused
(`denied`, or `alice` `ok: false` "Press [K] on the PET...") until [K] is
pressed, and Terminal needs its own [K] every session. What is said about [K]
below applies to that setting. The older `pc_control=` key is ignored.

Trusted PCs: [T] twice on the PET's Jack In screen makes a random token, stores
it in `[jackin] state_dir`/`jack-trusted.conf` (0600, at most 16 PCs) and sends
it to the PC (`trust`). A PC that shows a known token in `hello` gets chip
control and Alice at once, and its clock may set the PET's. Terminal still needs
its own [K] every session, and the PC's access mode (Read/Ask/Full) is still
chosen on the PC. [T] twice on a trusted PC forgets it.

Wireless / Tailscale Jack In: when `[jackin] lan_listen=<ip>` is configured, the
PET also listens on `<ip>:<lan_port>` (default 7347). Any connection arriving on
the LAN listener MUST present a valid `[T]` trust token in `hello` (paired over
USB first); untrusted LAN connections are immediately rejected with `jackout`.

Session reports: when a session ends (JACK OUT, the app closing, the cable
pulled) the PET writes `state_dir`/`jack-reports/<host>-<date>-<time>.txt`:
the PC, its scan, what Alice said and every command in the session log. The
scan is also kept as that PC's "last visit", shown and given to Alice at the
next link. `[jackin] reports=off` turns the reports off. The newest 200 are kept.

## PC → PET

| `t` | Fields | Meaning |
|---|---|---|
| `hello` | `host`, `os`, `user`, `admin`, `full`, `input`, `mode` (`read`/`ask`/`full`), `app`, `time`, `trust` | Session start (also after an elevated relaunch). `input`: true in Ask or Full (keys may be forwarded). `time`: the PC's clock in unix seconds; the PET (no battery clock) takes it from a trusted PC, or from any PC when its own clock is before September 2026. `trust`: the token the PET gave this PC with [T] (`""` if none) |
| `scan` | `cpu`, `ram` (% used), `disk`, `disk_free` (%), `startup`, `defender` (`on`/`off`/`?`), `defender_since`, `top` [`{name, mb}`], optional `reboot_pending` (bool), `battery` (%), `temp_c` (°C), `net_dns` (string), `errors` (24h count), `error_sample` (string) | Read-only scan results |
| `state` | `full`, `admin`, `net`, `input`, `mode`, optional `denied` (`"admin"` when UAC was cancelled) | Something changed on the PC |
| `open` | `chip` | Open a PC-capable chip (`terminal`, `jellyfin`, `retro`, `lan-tech`) on the PET. Ignored for any other id. Only honoured after [K] was pressed on the PET (`pet` `control: true`), and `terminal` only after its own [K] (`pet` `terminal: true`); otherwise the PET answers `denied` |
| `home` | | Leave the chip the PC opened (its player or game is stopped first) and go back to the PET's Jack In screen. The PC sends `open` or `home` one at a time: the PET always leaves the open chip before entering the next |
| `mirror` | `on` | Start (`true`) or stop (`false`) the PET screen mirror. The PET stops when no PC is linked |
| `key` | `k` | One key: `Left`, `Right`, `Up`, `Down`, `Enter`, `Escape`, `Backspace`, `Tab`. Dropped unless `input` is true and the PET granted control ([K]) |
| `char` | `c` | One UTF-8 character (1 to 4 bytes). Dropped unless `input` is true and the PET granted control |
| `pointer` | `x`, `y`, `b` (`down`/`up`) | A mouse button in the mirror, in PET pixels (`-1`/`-1`: release only). Same rule as `key` |
| `log` | `text`, `ok` | A command the app ran itself (scan steps) |
| `run_out` | `id`, `chunk` | Incremental streaming output chunk from an in-flight `run` command |
| `result` | `id`, `ok`, `out` (at most ~4 KB), optional `reason` (`"read-only"`: not run in Read mode; `"declined"`: No on the PC) | Result of a PET `run` |
| `snap` | `title`, `text`, optional `image` (base64 JPEG/PNG ≤ 512 KB, saved to `state_dir/jack-snaps/`), optional `ask` (bool: immediately ask Navi about it) | Opt-in active window/screen context snapshot attached to the next chat turn |
| `playbook` | `id` | Trigger one of the curated read-only Battle-Chip Playbooks (`net-triage`, `startup-audit`, `crash-triage`, `disk-audit`, `health-check`) |
| `clip` | `text` (≤ 64 KB) | Sync clipboard text from PC to PET |
| `lan_info` | `iface`, `ip`, `gateway`, `dns`, `devices`: [`{ip, mac, name}`] | Answer to `lan_scan`: PC network interface and ARP neighbor table for Reverse LAN Tech |
| `abort` | | Stop Alice's command loop |
| `agent_more` | `yes` | Answer to the PET's `agent_more`: true runs her held command and allows as many again |
| `net_fail` | `id` | The PC could not reach the host of `net_open` `id` |
| `chat` | `text`, optional `context` | Typed to Alice in the app; the PET asks the bridge |
| `voice` | `wav` (base64, 16 kHz mono 16-bit WAV, at most 15 s) | Spoken to Alice; the PET sends it to the bridge's voice route |
| `progress` | `item`, `pos` (seconds of show time), `paused`, `state`: `playing` / `stopped` / `ended` / `error` / `seek` / `handoff`, optional `error` | The PET's video playing in the app: sent every 10 s, and once when it stops. `seek` (only for a non-seekable `play`) asks the PET to restart the stream at `pos`. `handoff`: the stream went to a player that reports nothing back (no WMP, or the Mac/Linux client); the PET returns to its list and leaves the Jellyfin session and transcode running |
| `bye` | `why` | The app is closing |

## PET → PC

| `t` | Fields | Meaning |
|---|---|---|
| `ask` | `what`: `full` / `admin` / `net` | Highlights that button on the PC; nothing changes until it is clicked |
| `drop` | `what`: `full` / `net` | Turn that off (taking access away needs no click) |
| `run` | `id`, `cmd`, optional `agent` (true: from Alice's loop, shown in the chat) | Run one PowerShell/shell command, as the access mode allows (above) |
| `trust` | `token` | [T] pressed twice on the PET. 64 hex characters: keep it (Windows: DPAPI for this user, `%APPDATA%\PET-os\jackin-trust.dat`; Mac/Linux: `~/.config/pet-os/jackin-trust`, 0600) and send it as `hello` `trust` from now on. `""`: forget the token (the PET forgot this PC, or didn't know the token it was shown) |
| `pet` | `operator`, `control`, `terminal`, `trusted` | Sent after `hello` and whenever a grant changes: who runs the PET (`[jackin] operator=`, default the `[navi] owner`, else `Operator`; the app shows it as OPERATOR and on chat lines, never the Windows user), and what the PET lets this PC do. `control`: the PC may open and drive chips (on by default unless `[jackin] ask_on_pet=on`, or toggled with [K] on the PET). `terminal`: it may open Terminal (on by default unless `ask_on_pet=on`, when it needs its own [K] every session). `trusted`: the PET knew this PC's token, so `control` was on from the start. The PC's own `input` flag is never enough |
| `navi` | `name`, `art` | Sent once after `hello`: the PET's `[navi] name` and its `[navi] picture` as base64 (any image the PC can read; `""` when no picture is set, it can't be read, or it is over 1 MB). The app shows this name and picture instead of its packaged Alice and alice.png. An older PET sends no `navi`: keep Alice |
| `denied` | `what`: `control` / `terminal`, `chip` | An `open` was refused until [K] is pressed on the PET. When it is, the PET opens `chip` itself and sends `pet` with the new grants |
| `agent_more` | `steps`, `next` | The Navi hit the step cap; ask the operator "Keep going?" and reply `agent_more` |
| `agent_stop` | `why` | Alice's command loop ended early |
| `scan` | | Scan again |
| `lan_scan` | | Reverse LAN Tech: ask the PC for its interface, gateway, DNS, and ARP neighbor table (`lan_info`) |
| `clip` | `text` | Sync clipboard text from PET (`[P]`) to PC |
| `playbooks` | `list`: [`{id, name, desc}`] | Curated read-only Battle-Chip Playbooks offered by the PET, sent once after `hello` |
| `files` | `url`, `token`, `buckets` | Two-way File Drop endpoint and per-session 128-bit token, sent once `control` is granted |
| `net_open` | `id`, `host`, `port` | Sharing: dial `host:port`, then dial PET:7342 and send `tunnel <id>\n`; then pipe bytes both ways |
| `jackout` | `why` | Drop everything and close the app |
| `alice` | `ok`, `text`, `heard` (voice transcript), `cmd` (the command she is running next, or empty), `step` (1..25 in Full, 1..8 in Read/Ask; 0 = none) | Alice's answer to `chat` / `voice`; a `run` with `agent: true` follows when `cmd` is set |
| `chips` | `list`: [`{id, name, number, code, desc, art}`] | The PC-capable chips, sent once after `hello`. `art` is the small label PNG, base64 |
| `play` | `kind`: `video` / `game`, `item`, `title`, `url`; video: `start`, `base`, `length`, `seekable`, `direct_url` (empty unless `[jellyfin] pc_direct=on`: Jellyfin's own URL with an API key made for this play, which is an administrator key); game: `direct` | Play here instead of on the PET. `url` is on the PET's relay (below). Video: open it in the NOW PLAYING player, seek to `start`; show time = `base` + player position. Game: open `url` (via loopback `http://10.55.0.1` / `127.0.0.1` for secure context) in the NOW PLAYING embedded WebView2 on Windows (with a BROWSER pop-out button and default-browser fallback), or a dedicated app window / browser on macOS and Linux (`direct` is RomM's own URL, for the log) |
| `stop_play` | `item` | The PET stopped the video or left Retro (Esc on the PET, or it left the chip); no `progress` needed |
| `player` | `cmd`: `seek` / `volume` / `pause`, `by` | The PET's arrows and space while its video plays here |
| `frame` | `screen`, `w`, `h`, `y`, `n`, `rle` | Changed rows of the PET screen: `n` rows from row `y`. `rle` is base64 of run-length RGB565 (run `1..255` as one byte, then the pixel as two bytes, big-endian), row-major. A new `screen`, size or link starts with a full frame. Sent about 12 times a second while mirroring |

When the control line closes unexpectedly (unplugged, PET left the chip), the
Windows app drops back to Read mode, stops sharing and active jobs, returns to
HOME, and retries connecting until the PET reappears (while `jackout` closes the
window). The macOS/Linux client exits with status 1 on link loss.

## File Drop server (two-way transfer)

While a PC is linked and `control` is granted, the PET serves a sandboxed HTTP
file endpoint on `<active_listen>:<file_port>` (default `10.55.0.1:7346`). Every
request requires the per-session 128-bit random token via `X-Pet-Token` header
or `?token=`.

- `GET /list?bucket=<name>`: JSON list of files (`{bucket, writable, files:[{name, size, mtime}]}`)
- `GET /get/<bucket>/<file>`: stream-download a file
- `PUT /put/<bucket>/<file>` (or `POST`): stream-upload up to 64 MB (atomic `.tmp` rename) to writable buckets only
- `DELETE /del/<bucket>/<file>`: remove a file in a writable bucket
- Sandboxed buckets: `drop` (`state_dir/jack-drop`, rw), `roms` (`[retro] dir`, rw), `reports` (`state_dir/jack-reports`, ro), `snaps` (`state_dir/jack-snaps`, ro), `lan-reports` (`[lan-tech] report_dir`, ro). Filenames are strictly validated against traversal.

## Built-in Web HUD (zero-install browser client)

When `[jackin] web_hud=on` (default), slotting Jack In starts a non-blocking
single-threaded C++ HTTP + RFC 6455 WebSocket server on `http://10.55.0.1:7340`
(active only while Jack In is slotted; stops immediately on leave).

- `GET /` serves the self-contained MMBN Operator HUD (`jackin/web/index.html`,
  zero external CDN dependencies).
- `GET /ws` upgrades to WebSocket and carries the exact same JSON messages as
  port 7341 (`hello`, `pet`, `navi`, `chips`, `files`, `chat`, `voice`, `alice`,
  `open`, `home`, `mirror`, `frame`, `key`, `char`, `pointer`, `play`, `clip`,
  `bye`, `jackout`), enabling Navi chat/voice, chip mirroring, media playback,
  file transfer, and clipboard sync on locked-down machines where only a browser
  can run.

## Media relay (PET → PC playback)

While a PC is linked, Jellyfin and Retro play in the app, not on the PET. The
PET serves them on the link only (`[jackin] listen`), adding the server
credentials itself; the PC never sees the Jellyfin API key or the RomM token.

- `http://10.55.0.1:7344/m/<token>/<name>`: one upstream file (a Jellyfin direct
  stream for H.264 MP4/MKV with AAC/MP3 audio, else an H.264/AAC MP4 transcode).
  GET and HEAD, `Range` passed through. Unknown tokens get 404.
- `http://10.55.0.1:7345/__pet/<token>?go=<path>`: sets an HttpOnly cookie and
  redirects to `<path>`; every request with that cookie is forwarded to RomM's
  origin (Bearer token added, `Secure`/`Domain` stripped from cookies, `Location`
  made relative). `Upgrade: websocket` requests are tunneled bidirectionally to
  the upstream origin (`ws://` over TCP or `wss://` via `openssl s_client`,
  respecting Share PC Internet proxy settings).
- Tokens are 128-bit random and die with the link. Ports: `[jackin] media_port`
  (default 7344) and `media_port + 1`.

While the PC operates a chip, the PET's panel shows a Jack In card
("OPERATING <chip> from <PC>") on LVGL's top layer; the chip itself keeps
rendering on the screen the mirror captures. The PET's own keys are ignored
then, except [X] (jack out).

