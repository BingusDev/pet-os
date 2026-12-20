#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# JACK IN: turn the PET's USB-C port into a composite USB device for a PC:
#   - a read-only drive "PET-OS" holding the Jack In app (jackin.img)
#   - a read-write drive "PET-SHARE" (pet-share.img, FAT32) the PC drops files
#     on for the PET; `share-pull` copies them to ~/PC-Files on the PET
#   - a USB network link in the single configuration c.1: RNDIS for Windows
#     (with Microsoft OS descriptors so Windows binds its built-in driver) and
#     ECM for macOS/Linux (native drivers, no install). Both sit on bridge
#     br-jack at 10.55.0.1/30; dnsmasq hands the
#     PC 10.55.0.2 with no gateway and no DNS, so the PC never routes through
#     the PET. The PC app dials 10.55.0.1:7341.
#
#   usb-gadget.sh up      build the gadget and bind it (makes the image if missing
#                         or older than the app folder)
#   usb-gadget.sh down    unbind and remove everything this script created
#   usb-gadget.sh status
#   usb-gadget.sh image   (re)build the drive image from the app folder
#   usb-gadget.sh share-pull  copy PET-SHARE files to ~/PC-Files (read-only access
#                         to the image; eject on the PC first for freshest data)
#
# Needs root (configfs, ip, dnsmasq). The app runs it through sudo -n; see
# pet-os-jackin.sudoers. The port must be able to act as a device: on the
# CardputerZero that is `dtoverlay=dwc2,dr_mode=peripheral` in config.txt (otg
# stays in host mode there), the cable in USB-C2, and the USB-SW slider on C2.
# While the gadget is up, the USB-A ports and Ethernet behind the hub are off.
set -euo pipefail

G=/sys/kernel/config/usb_gadget/pet-os
if [ -n "${SUDO_USER:-}" ]; then
    APP_DIR=/usr/share/pet-os/jackin/windows
    UNIX_APP_DIR=/usr/share/pet-os/jackin/unix
    IMAGE=/var/lib/pet-os/jackin.img
else
    APP_DIR=${PETOS_JACKIN_APP:-/usr/share/pet-os/jackin/windows}
    UNIX_APP_DIR=${PETOS_JACKIN_UNIX_APP:-/usr/share/pet-os/jackin/unix}
    IMAGE=${PETOS_JACKIN_IMAGE:-/var/lib/pet-os/jackin.img}
fi
IMAGE_STAMP="${IMAGE}.sha256"
SHARE_IMAGE=${PETOS_SHARE_IMAGE:-/var/lib/pet-os/pet-share.img}
SHARE_MB=${PETOS_SHARE_MB:-4096}
IMAGE_MB=16
BRIDGE=br-jack
# USB-C mux LED: 1 = port acts as a device (gadget), 0 = hub/host. Written only if this sysfs LED exists.
USB_MUX_LED=/sys/class/leds/ext_usb_gpio_fun/brightness
PET_IP=10.55.0.1
PC_IP=10.55.0.2
PIDFILE=/run/pet-os-jackin-dnsmasq.pid
DNSMASQ_UNIT=pet-os-jackin-dnsmasq
LOCKFILE=/run/pet-os-jackin.lock

say() { echo "usb-gadget: $*" >&2; }
die() { say "$*"; exit 1; }

need_root() { [ "$(id -u)" -eq 0 ] || die "needs root"; }

app_hash() {
    find "$APP_DIR" "$UNIX_APP_DIR" -type f -print0 2>/dev/null |
        LC_ALL=C sort -z |
        xargs -0 sha256sum 2>/dev/null |
        sha256sum | awk '{print $1}'
}

stop_pidfile_dnsmasq() {
    local pid="" comm=""
    [ -f "$PIDFILE" ] || return 0
    IFS= read -r pid <"$PIDFILE" 2>/dev/null || true
    case "$pid" in
        ''|*[!0-9]*) ;;
        *)
            if [ -r "/proc/$pid/comm" ]; then
                IFS= read -r comm <"/proc/$pid/comm" 2>/dev/null || true
                if [ "$comm" = "dnsmasq" ]; then
                    kill "$pid" 2>/dev/null || true
                fi
            fi ;;
    esac
    rm -f "$PIDFILE"
}

make_image() {
    command -v mkfs.vfat >/dev/null || die "mkfs.vfat missing (apt install dosfstools)"
    command -v mcopy >/dev/null || die "mcopy missing (apt install mtools)"
    [ -d "$APP_DIR" ] || die "no app folder at $APP_DIR"
    [ -d "$UNIX_APP_DIR" ] || die "no mac/linux app folder at $UNIX_APP_DIR"
    mkdir -p "$(dirname "$IMAGE")"
    local tmp="$IMAGE.new"
    rm -f "$tmp"
    truncate -s "${IMAGE_MB}M" "$tmp"
    mkfs.vfat -n PET-OS "$tmp" >/dev/null
    # Copy the app folder's contents to the root of the drive.
    MTOOLS_SKIP_CHECK=1 mcopy -s -i "$tmp" "$APP_DIR"/* ::/
    # Mac/Linux launchers and clients at the root too; the README is renamed so it does not
    # replace the Windows one.
    MTOOLS_SKIP_CHECK=1 mcopy -i "$tmp" "$UNIX_APP_DIR/JackIn.command" "$UNIX_APP_DIR/JackIn.sh" "$UNIX_APP_DIR/jackin-client.sh" ::/
    if [ -f "$UNIX_APP_DIR/jackin-gui.py" ]; then
        MTOOLS_SKIP_CHECK=1 mcopy -i "$tmp" "$UNIX_APP_DIR/jackin-gui.py" ::/
    fi
    MTOOLS_SKIP_CHECK=1 mcopy -i "$tmp" "$UNIX_APP_DIR/README.txt" ::/README-MAC-LINUX.txt
    mv "$tmp" "$IMAGE"
    if command -v sha256sum >/dev/null 2>&1; then
        app_hash >"$IMAGE_STAMP" 2>/dev/null || true
    fi
    say "image $IMAGE from $APP_DIR and $UNIX_APP_DIR"
}

# One up/down/image at a time: the app starts `up` and `down` from separate
# threads, and two of them in the same configfs tree leave a half-built gadget.
LOCKED=0
# The share drive holds the PC's files: made once, never rebuilt or wiped.
make_share() {
    [ -f "$SHARE_IMAGE" ] && return 0
    command -v mkfs.vfat >/dev/null || die "mkfs.vfat missing (apt install dosfstools)"
    mkdir -p "$(dirname "$SHARE_IMAGE")"
    truncate -s "${SHARE_MB}M" "$SHARE_IMAGE.new"
    mkfs.vfat -F 32 -n PET-SHARE "$SHARE_IMAGE.new" >/dev/null
    mv "$SHARE_IMAGE.new" "$SHARE_IMAGE"
    say "share drive $SHARE_IMAGE (${SHARE_MB} MB, sparse)"
}

share_pull() {
    [ -f "$SHARE_IMAGE" ] || die "no share drive yet (run up once)"
    command -v mcopy >/dev/null || die "mcopy missing (apt install mtools)"
    local user=${SUDO_USER:-$(id -un)} dest
    dest=$(getent passwd "$user" | cut -d: -f6)/PC-Files
    mkdir -p "$dest"
    # mtools only reads the image; nothing on the PET mounts it, so the PC's
    # filesystem is never touched from this side.
    MTOOLS_SKIP_CHECK=1 mcopy -s -n -o -m -i "$SHARE_IMAGE" ::/ "$dest/" 2>/dev/null || true
    chown -R "$user": "$dest"
    say "copied PET-SHARE to $dest"
}

lock() {
    [ "$LOCKED" -eq 0 ] || return 0
    exec 9>"$LOCKFILE"
    flock -w 20 9 || die "another usb-gadget.sh is still running"
    LOCKED=1
}

# A gadget is only "up" when it is bound to the controller and the bridge is there.
gadget_ready() {
    [ -d "$G" ] && [ -n "$(cat "$G/UDC" 2>/dev/null)" ] && ip link show "$BRIDGE" >/dev/null 2>&1
}

udc_name() { ls /sys/class/udc 2>/dev/null | head -n1 || true; }

# 1 = USB-C mux to device, 0 = to hub. Skipped quietly when the LED is not on this board.
set_usb_mux() {
    if [ -e "$USB_MUX_LED" ]; then
        echo "$1" >"$USB_MUX_LED" 2>/dev/null || say "could not set $USB_MUX_LED to $1"
    fi
}

UP_UNFINISHED=0
undo_failed_up() {
    local rc=$?
    [ "$UP_UNFINISHED" -eq 1 ] || return 0
    UP_UNFINISHED=0
    set +e
    say "up failed (exit $rc); removing the half-built gadget"
    cd /
    down
    exit "$([ "$rc" -ne 0 ] && echo "$rc" || echo 1)"
}

up() {
    need_root
    lock
    if gadget_ready; then
        say "already up"
        return 0
    fi
    if [ -d "$G" ]; then
        # Left behind by an `up` that died part-way (killed, or the bind failed).
        say "found a half-built gadget; removing it and starting again"
        down
        [ ! -d "$G" ] || die "can't clear $G (reboot the PET to reset the USB port)"
    fi
    # From here any failure (set -e) takes the gadget back down, so a later
    # `up` never mistakes the leftovers for a working link.
    UP_UNFINISHED=1
    trap undo_failed_up EXIT
    local udc
    udc=$(udc_name)
    [ -n "$udc" ] || die "no USB device controller (add dtoverlay=dwc2,dr_mode=peripheral to config.txt and reboot)"
    # A new package puts a newer app in $APP_DIR (dpkg preserves mtime, updates ctime):
    # rebuild the drive on cnewer or content-hash mismatch so the PC always gets it.
    local need_img=0 cur_hash="" prev_hash=""
    if [ ! -f "$IMAGE" ] || [ -n "$(find "$APP_DIR" "$UNIX_APP_DIR" -cnewer "$IMAGE" -print -quit 2>/dev/null)" ]; then
        need_img=1
    elif command -v sha256sum >/dev/null 2>&1; then
        cur_hash=$(app_hash)
        [ -r "$IMAGE_STAMP" ] && IFS= read -r prev_hash <"$IMAGE_STAMP" || true
        [ -n "$cur_hash" ] && [ "$cur_hash" != "$prev_hash" ] && need_img=1
    fi
    if [ "$need_img" -eq 1 ]; then
        make_image
    fi
    make_share
    modprobe libcomposite 2>/dev/null || true
    mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config

    local serial
    serial=$(tr -d '\0' 2>/dev/null </proc/device-tree/serial-number || cat /etc/machine-id)
    serial=${serial: -12}

    mkdir -p "$G"
    cd "$G"
    echo 0x1d6b >idVendor   # Linux Foundation
    echo 0x0104 >idProduct  # Multifunction Composite Gadget
    echo 0x0100 >bcdDevice
    echo 0x0200 >bcdUSB
    echo 0xEF >bDeviceClass  # misc / IAD, so Windows groups the interfaces
    echo 0x02 >bDeviceSubClass
    echo 0x01 >bDeviceProtocol
    mkdir -p strings/0x409
    echo "$serial" >strings/0x409/serialnumber
    echo "PET-os" >strings/0x409/manufacturer
    echo "PET-os Jack In" >strings/0x409/product

    # Microsoft OS descriptors: Windows loads its RNDIS driver with no install.
    echo 1 >os_desc/use
    echo 0xcd >os_desc/b_vendor_code
    echo MSFT100 >os_desc/qw_sign

    mkdir -p functions/rndis.usb0
    echo RNDIS >functions/rndis.usb0/os_desc/interface.rndis/compatible_id
    echo 5162001 >functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id
    mkdir -p functions/ecm.usb1
    # Fixed MACs per PET, so the PC sees the same adapter every time.
    local h
    h=$(echo -n "$serial" | md5sum | cut -c1-10 | sed 's/\(..\)/\1:/g; s/:$//')
    echo "02:$h" >functions/rndis.usb0/host_addr
    echo "06:$h" >functions/rndis.usb0/dev_addr
    echo "0a:$h" >functions/ecm.usb1/host_addr
    echo "0e:$h" >functions/ecm.usb1/dev_addr

    mkdir -p functions/mass_storage.0
    echo 1 >functions/mass_storage.0/stall
    echo 1 >functions/mass_storage.0/lun.0/removable
    echo 1 >functions/mass_storage.0/lun.0/ro  # the PC can't change the app
    echo "$IMAGE" >functions/mass_storage.0/lun.0/file
    mkdir -p functions/mass_storage.0/lun.1
    echo 1 >functions/mass_storage.0/lun.1/removable
    echo 0 >functions/mass_storage.0/lun.1/ro  # PET-SHARE: the PC writes here
    echo "$SHARE_IMAGE" >functions/mass_storage.0/lun.1/file

    # One configuration only: Windows loads its composite driver (so the
    # drive shows up next to the network link) only for single-config
    # devices. Windows binds RNDIS, macOS/Linux bind ECM, both get the drive.
    mkdir -p configs/c.1/strings/0x409
    echo "RNDIS + ECM + drive" >configs/c.1/strings/0x409/configuration
    echo 250 >configs/c.1/MaxPower
    ln -s functions/rndis.usb0 configs/c.1/
    ln -s functions/ecm.usb1 configs/c.1/
    ln -s functions/mass_storage.0 configs/c.1/
    ln -s configs/c.1 os_desc/

    set_usb_mux 1
    echo "$udc" >UDC
    cd /

    # One address whichever link the PC picked; read kernel-assigned interface names.
    ip link add "$BRIDGE" type bridge 2>/dev/null || true
    local rndis_if="" ecm_if="" ifc attached=0
    for _ in $(seq 1 20); do
        [ -r "$G/functions/rndis.usb0/ifname" ] && rndis_if=$(tr -d '\r\n' <"$G/functions/rndis.usb0/ifname" 2>/dev/null || true)
        [ -r "$G/functions/ecm.usb1/ifname" ] && ecm_if=$(tr -d '\r\n' <"$G/functions/ecm.usb1/ifname" 2>/dev/null || true)
        if [ -n "$rndis_if" ] && [ -n "$ecm_if" ] &&
            ip link show "$rndis_if" >/dev/null 2>&1 && ip link show "$ecm_if" >/dev/null 2>&1; then
            break
        fi
        sleep 0.25
    done
    for ifc in "$rndis_if" "$ecm_if"; do
        [ -n "$ifc" ] || continue
        if ip link set "$ifc" master "$BRIDGE" 2>/dev/null && ip link set "$ifc" up 2>/dev/null; then
            attached=$((attached + 1))
        else
            say "no $ifc"
        fi
    done
    [ "$attached" -gt 0 ] || die "neither USB network interface attached to $BRIDGE"
    ip addr replace "$PET_IP/30" dev "$BRIDGE"
    ip link set "$BRIDGE" up

    if command -v dnsmasq >/dev/null; then
        # DHCP only: no DNS (port 0), no router, no DNS server option.
        set -- --conf-file=/dev/null --interface="$BRIDGE" --bind-interfaces --except-interface=lo \
            --port=0 --dhcp-range="$PC_IP,$PC_IP,255.255.255.252,10m" --dhcp-option=3 --dhcp-option=6 \
            --dhcp-authoritative --leasefile-ro
        if command -v systemd-run >/dev/null && [ -d /run/systemd/system ]; then
            # A transient unit makes dnsmasq a child of PID 1. Daemonized from here it
            # was orphaned onto APPLaunch (a child subreaper that never reaps), leaving
            # two <defunct> dnsmasq per Jack In.
            systemctl stop "$DNSMASQ_UNIT" 2>/dev/null || true
            systemctl reset-failed "$DNSMASQ_UNIT" 2>/dev/null || true
            systemd-run --quiet --collect --unit="$DNSMASQ_UNIT" \
                dnsmasq --keep-in-foreground "$@" 9>&- || die "dnsmasq failed to start"
        else
            stop_pidfile_dnsmasq
            dnsmasq "$@" --pid-file="$PIDFILE" 9>&- || die "dnsmasq failed to start"  # don't hand dnsmasq the lock
        fi
    else
        say "dnsmasq missing: set the PC's address to $PC_IP/30 by hand (apt install dnsmasq-base)"
    fi
    UP_UNFINISHED=0
    trap - EXIT
    say "up on $udc: drive + network at $PET_IP"
}

down() {
    need_root
    lock
    systemctl stop "$DNSMASQ_UNIT" 2>/dev/null || true
    stop_pidfile_dnsmasq
    ip link del "$BRIDGE" 2>/dev/null || true
    [ -d "$G" ] || { say "already down"; return 0; }
    cd "$G"
    echo "" >UDC 2>/dev/null || true
    set_usb_mux 0
    rm -f os_desc/c.1
    rm -f configs/c.1/rndis.usb0 configs/c.1/ecm.usb1 configs/c.1/mass_storage.0 configs/c.2/ecm.usb1 configs/c.2/mass_storage.0
    rmdir configs/c.1/strings/0x409 configs/c.2/strings/0x409 2>/dev/null || true
    rmdir configs/c.1 configs/c.2 2>/dev/null || true
    rmdir functions/mass_storage.0/lun.1 2>/dev/null || true
    rmdir functions/rndis.usb0 functions/ecm.usb1 functions/mass_storage.0 2>/dev/null || true
    rmdir strings/0x409 2>/dev/null || true
    cd /
    rmdir "$G" 2>/dev/null || say "could not remove $G (check with ls)"
    say "down"
}

status() {
    if [ -d "$G" ] && ! gadget_ready; then
        echo "gadget: half-built (run: usb-gadget.sh down)"
    elif [ -d "$G" ]; then
        echo "gadget: up (UDC $(cat "$G/UDC" 2>/dev/null || echo ?))"
        echo "state: $(cat /sys/class/udc/*/state 2>/dev/null | head -n1)"
        ip -br addr show "$BRIDGE" 2>/dev/null || true
    else
        echo "gadget: down"
    fi
    echo "udc: $(udc_name || true)"
    [ -f "$IMAGE" ] && echo "image: $IMAGE" || echo "image: missing"
    [ -f "$SHARE_IMAGE" ] && echo "share: $SHARE_IMAGE" || echo "share: missing"
}

case "${1:-}" in
up) up ;;
down) down ;;
status) status ;;
image) need_root; lock; make_image ;;
share-pull) need_root; share_pull ;;
*) echo "usage: $0 up|down|status|image|share-pull" >&2; exit 2 ;;
esac
