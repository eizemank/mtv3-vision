#!/bin/sh

set -eu

CONFIGFS=/sys/kernel/config
ROOT=$CONFIGFS/usb_gadget
G=$ROOT/seesharp
USB_ADDRESS=${USB_ADDRESS:-192.168.7.2/24}
# The host gets this address by DHCP, so Windows needs no manual setup.
USB_HOST_ADDRESS=${USB_HOST_ADDRESS:-192.168.7.1}
USB_NETMASK=${USB_NETMASK:-255.255.255.0}
DHCP_PID=/run/mtv3-usb-dnsmasq.pid
DHCP_LEASES=/run/mtv3-usb-dnsmasq.leases
ADB_FFS=/dev/usb-ffs/adb

fail() {
    echo "usb gadget: $*" >&2
    exit 1
}

mount_configfs() {
    [ -d "$ROOT" ] && return
    mkdir -p "$CONFIGFS"
    grep -qs " $CONFIGFS configfs " /proc/mounts ||
        mount -t configfs none "$CONFIGFS"
    [ -d "$ROOT" ] || fail "CONFIG_USB_CONFIGFS is not available"
}

# The Rockchip adbd listens on TCP 5555 only when it also finds a FunctionFS
# endpoint, so an ffs.adb instance is created and mounted but never linked into
# the configuration: the host sees no ADB interface, "adb connect" works.
stop_adb() {
    killall adbd 2>/dev/null || true
    for attempt in 1 2 3 4 5; do
        grep -qs " $ADB_FFS functionfs " /proc/mounts || return 0
        umount "$ADB_FFS" 2>/dev/null || sleep 1
    done
}

start_adb() {
    command -v adbd >/dev/null 2>&1 || return 0
    mkdir -p "$G/functions/ffs.adb" "$ADB_FFS" || return 0
    grep -qs " $ADB_FFS functionfs " /proc/mounts ||
        mount -o uid=2000,gid=2000 -t functionfs adb "$ADB_FFS" || {
            echo "usb gadget: cannot mount FunctionFS, adbd not started" >&2
            return 0
        }
    pidof adbd >/dev/null 2>&1 ||
        start-stop-daemon --start --quiet --background --exec "$(command -v adbd)"
}

# The Rockchip 4.19 kernel supports a single configfs gadget (it registers a
# fixed "android0" device per gadget), so the stock S50usbdevice gadget has to
# be removed, not just unbound, before this one can be created.
remove_foreign_gadgets() {
    for gadget in "$ROOT"/*; do
        [ -d "$gadget" ] || continue
        [ "$gadget" != "$G" ] || continue
        stop_adb
        if [ -s "$gadget/UDC" ]; then
            printf '\n' > "$gadget/UDC" || true
        fi
        for link in "$gadget"/os_desc/* "$gadget"/configs/*/*; do
            if [ -L "$link" ]; then rm -f "$link"; fi
        done
        for dir in "$gadget"/configs/*/strings/* "$gadget"/configs/* \
                   "$gadget"/functions/* "$gadget"/strings/*; do
            if [ -d "$dir" ]; then rmdir "$dir" 2>/dev/null || true; fi
        done
        rmdir "$gadget" || fail "cannot remove USB gadget ${gadget##*/}"
    done
}

# The RNDIS netdev is usb0 on mainline kernels and eth0 on the Rockchip 4.19 kernel,
# so the name is read back from configfs instead of being assumed.
usb_iface() {
    cat "$G/functions/rndis.usb0/ifname" 2>/dev/null || true
}

stop_dhcp() {
    [ -s "$DHCP_PID" ] && kill "$(cat "$DHCP_PID")" 2>/dev/null || true
    rm -f "$DHCP_PID"
}

# One-address DHCP pool for the host. No router and no DNS are offered (options 3
# and 6 sent empty), so the USB link never becomes the host's default route.
start_dhcp() {
    stop_dhcp
    command -v dnsmasq >/dev/null 2>&1 || {
        echo "usb gadget: dnsmasq not found, set $USB_HOST_ADDRESS on the host manually" >&2
        return 0
    }
    dnsmasq --interface="$1" --bind-interfaces --port=0 \
        --dhcp-range="$USB_HOST_ADDRESS,$USB_HOST_ADDRESS,$USB_NETMASK,12h" \
        --dhcp-option=3 --dhcp-option=6 \
        --dhcp-leasefile="$DHCP_LEASES" --pid-file="$DHCP_PID" ||
        echo "usb gadget: dnsmasq failed to start" >&2
}

stop_gadget() {
    stop_dhcp
    stop_adb
    IFACE=$(usb_iface)
    if [ -e "$G/UDC" ] && [ -s "$G/UDC" ]; then
        printf '\n' > "$G/UDC"
    fi
    case "$IFACE" in
        ""|*%*) ;;
        *) ip link set "$IFACE" down 2>/dev/null || true ;;
    esac
}

serial_number() {
    for source in /sys/firmware/devicetree/base/serial-number \
                  /proc/device-tree/serial-number /etc/machine-id; do
        if [ -r "$source" ]; then
            tr -d '\000\r\n' < "$source"
            return
        fi
    done
    echo RV1126
}

start_gadget() {
    [ "$(id -u)" = 0 ] || fail "root privileges are required"
    modprobe libcomposite 2>/dev/null || true
    mount_configfs
    remove_foreign_gadgets

    mkdir -p "$G"
    cd "$G"
    echo 0x1d6b > idVendor
    echo 0x0104 > idProduct
    echo 0x0200 > bcdUSB
    # bcdDevice is bumped whenever the descriptors change: Windows caches the
    # MS OS descriptor per VID/PID/bcdDevice and would keep the old layout.
    echo 0x0101 > bcdDevice
    # Composite device with interface association descriptors.
    echo 0xEF > bDeviceClass
    echo 0x02 > bDeviceSubClass
    echo 0x01 > bDeviceProtocol

    mkdir -p strings/0x409
    serial_number > strings/0x409/serialnumber
    echo "MTV3" > strings/0x409/manufacturer
    echo "SeeSharp Vision RV1126" > strings/0x409/product

    mkdir -p configs/c.1/strings/0x409
    echo "CDC ACM stream and RNDIS Ethernet" > configs/c.1/strings/0x409/configuration
    echo 250 > configs/c.1/MaxPower

    # Functions are linked in interface order, and Windows only starts its RNDIS
    # driver when RNDIS is the first interface; drop links left by an earlier run.
    rm -f configs/c.1/rndis.usb0 configs/c.1/acm.usb0

    mkdir -p functions/rndis.usb0
    echo "02:00:00:00:07:02" > functions/rndis.usb0/dev_addr
    echo "02:00:00:00:07:01" > functions/rndis.usb0/host_addr
    # Wireless controller / RNDIS, which the Windows inbox driver matches. The values
    # are bare hex: kernel 4.19 parses these attributes with "%02hhx", so "0xE0"
    # is read as 0.
    [ ! -e functions/rndis.usb0/class ] || echo e0 > functions/rndis.usb0/class
    [ ! -e functions/rndis.usb0/subclass ] || echo 01 > functions/rndis.usb0/subclass
    [ ! -e functions/rndis.usb0/protocol ] || echo 03 > functions/rndis.usb0/protocol
    if [ -d functions/rndis.usb0/os_desc/interface.rndis ]; then
        echo RNDIS > functions/rndis.usb0/os_desc/interface.rndis/compatible_id
        echo 5162001 > functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id
    fi
    ln -s "$G/functions/rndis.usb0" "$G/configs/c.1/rndis.usb0"

    mkdir -p functions/acm.usb0
    ln -s "$G/functions/acm.usb0" "$G/configs/c.1/acm.usb0"

    mkdir -p os_desc
    echo 1 > os_desc/use
    echo 0xcd > os_desc/b_vendor_code
    echo MSFT100 > os_desc/qw_sign
    [ -e "$G/os_desc/c.1" ] || ln -s "$G/configs/c.1" "$G/os_desc/c.1"

    UDC=$(ls /sys/class/udc 2>/dev/null | head -n 1)
    [ -n "$UDC" ] || fail "no USB device controller; check OTG/device-tree mode"
    echo "$UDC" > UDC

    IFACE=
    for attempt in 1 2 3 4 5; do
        IFACE=$(usb_iface)
        [ -n "$IFACE" ] && [ -e "/sys/class/net/$IFACE" ] && [ -e /dev/ttyGS0 ] && break
        sleep 1
    done
    [ -e /dev/ttyGS0 ] || fail "CDC ACM device /dev/ttyGS0 was not created"
    [ -n "$IFACE" ] && [ -e "/sys/class/net/$IFACE" ] ||
        fail "RNDIS network interface was not created"
    ip link set "$IFACE" up
    ip address replace "$USB_ADDRESS" dev "$IFACE"
    start_dhcp "$IFACE"
    start_adb
    echo "usb gadget: /dev/ttyGS0 and $IFACE ($USB_ADDRESS) are ready"
}

case "${1:-start}" in
    start) start_gadget ;;
    stop) mount_configfs; stop_gadget ;;
    restart) mount_configfs; stop_gadget; start_gadget ;;
    status)
        [ -e "$G/UDC" ] && cat "$G/UDC" || true
        [ -e /dev/ttyGS0 ] && echo /dev/ttyGS0
        IFACE=$(usb_iface)
        [ -n "$IFACE" ] && [ -e "/sys/class/net/$IFACE" ] && ip address show dev "$IFACE"
        ;;
    *) fail "usage: $0 {start|stop|restart|status}" ;;
esac
