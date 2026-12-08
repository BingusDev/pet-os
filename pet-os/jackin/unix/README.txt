JACK IN for macOS and Linux
===========================

Plug the PET's USB-C cable into this computer. The PET shows up as a USB
network adapter and a read-only drive named PET-OS. Nothing is installed.
The client uses only what the system already has: bash, sed, awk, ps, df,
open (macOS) or xdg-open (Linux), plus python3 when present for Share PC
Internet and the RomM 127.0.0.1 secure-context proxy.

Start it
--------
macOS: open the PET-OS drive and double-click JackIn.command. The first time,
       right-click it and choose Open. Terminal opens and connects. If macOS
       refuses to run it, open Terminal and type
       bash /Volumes/PET-OS/JackIn.command (drag the file into the window
       to fill in the path), then press Return.

Linux: bash /media/$USER/PET-OS/JackIn.sh
       (or wherever your desktop mounted the drive).

Keys (type the letter, then Return)
-----------------------------------
  c   say something to your Navi (it answers in this window)
  v   voice push-to-talk (needs arecord on Linux or sox/rec on macOS)
  s   scan again (read-only: CPU, memory, disk, login items, top processes)
  a   toggle Ask / Read mode (starts in Read; Ask prompts [y/N] per command)
  n   toggle Share PC Internet (starts off; needs python3; also declines a waiting command)
  y   confirm a waiting command in Ask mode
  h   help (shows current mode and Share Internet state)
  q   jack out

The PET can also ask your Navi to show things, play a movie in your default
player, or open a RomM game in your browser (proxied over 127.0.0.1 when
python3 is installed so browser cores get a secure context).

Chat with your Navi works as soon as the client is linked (unless the PET is
set to ask first with ask_on_pet=on; then press [K] on the PET). [T] twice on
the PET while linked trusts this computer (the token is kept in
~/.config/pet-os/jackin-trust, for your user only): its clock may then set
the PET's. [T] twice again forgets it.

Safe defaults
-------------
This client always starts in Read mode with Share PC Internet off. It never
runs a PET command unless you press `a` for Ask mode and explicitly confirm
each command with `y`, and it never shares this computer's Internet unless
you press `n`. In Share PC Internet mode, loopback, link-local, and the PET's
own address are refused.

Remaining gaps vs the Windows app
---------------------------------
- GUI window, PET screen mirror, and remote keyboard/mouse control of PET
  chips: Windows only.
- Request Admin (UAC elevation): Windows only.
- Video: no pause, seek or volume from the PET's arrows; the file opens in
  your default player and the PET goes back to its list.
- Scan: Defender status is Windows-only and shows as "?".

Troubleshooting
---------------
- "can't reach the PET": the cable is not in the PET's USB-C port that the
  setup uses, the PET is off, or the PET is in its own menu. Wait a few
  seconds and run again.
- "no 10.55.0.x address": check the network adapter exists (macOS: System
  Settings > Network; Linux: ip -4 addr). It can take a few seconds.
- The drive or launcher won't open: that is the file-permission rule of a
  FAT drive; use the bash command above.
