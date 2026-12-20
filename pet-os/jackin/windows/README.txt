PET-os Jack In
================

Double-click JackIn.cmd. Nothing is installed. The only files it leaves are
small diagnostics in %TEMP% (JackIn-*.txt, JackIn-timing.log, and a
JackIn-WebView2 cache folder when playing Retro games).

- Access modes in the top bar:
  * READ (default): runs a read-only scan (CPU, memory, disk, startup apps,
    Defender, top programs) and only allows safe read-only checks.
  * ASK: lets you type into mirrored PET chips and asks Yes/No before running
    each PET PowerShell command as you.
  * FULL: runs PET PowerShell commands automatically with no Yes/No prompts,
    including destructive ones. Click READ at any time to go back to read-only.
- Run as admin... (in the left sidebar) shows the normal Windows UAC prompt.
  Nothing gets admin unless you click Yes.
- NET (in the top bar) lets the PET borrow this PC's internet while it is on
  (click STOP to turn it off).
- Chips (Jellyfin, Retro, LAN Tech, Terminal) and chat with your Navi work from
  this window as soon as it is linked. Jellyfin videos and Retro games play
  right inside the window (Retro uses Windows' built-in Edge WebView2, with a
  BROWSER button to pop out to a tab or fall back if WebView2 is absent).
  [K] on the PET takes chip control away for the session. If the PET is set to
  ask first (ask_on_pet=on in its settings), the window tells you when it is
  waiting for [K].
- [T] twice on the PET while linked trusts this PC (for your Windows account
  only): its clock may then set the PET's. [T] twice again forgets it.
- When you jack out, the PET saves a short text report of the visit (the scan,
  what your Navi said, every command that ran).
- Chat with your Navi: type in the box and press Enter, or hold MIC (or hold
  F9) and speak (up to 15 s). The mic records only while you hold it. Voice
  replies are muted by default; click the speaker button next to MIC to hear
  answers aloud.
- Every command appears in the live log (LOG button on HOME).
- JACK OUT (or closing the window) ends the session. Unplugging the PET drops
  access back to READ and waits for it to reconnect.
