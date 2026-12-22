#!/bin/sh
# Wi-Fi recovery: runs in the initramfs of the recovery image.
#
# Opens an access point named <machine>-AP-<4 random hex digits> with a new
# password at every start, shows both on the screen (recovery-face), and
# writes what "adb sideload" sends to the boot or the root file system
# partition (recovery-flashd). It needs nothing from the installed system.
#
#   adb connect 192.168.77.1:5555
#   adb sideload asteroid-image-<machine>.rootfs.ext4
#
# Holding the power key for two seconds restarts the watch.
#
# The machine describes itself in /etc/recovery.conf:
#   RECOVERY_NAME      development name of the watch
#   RECOVERY_BOOT      boot partition
#   RECOVERY_USERDATA  partition with the root file system
#   RECOVERY_KEY_DEV   input device with the power key
#   RECOVERY_BACKLIGHT, RECOVERY_BRIGHTNESS
#   recovery_wifi      shell function that loads firmware and driver and
#                      sets WLAN to the name of the interface

. /etc/recovery.conf

ADDRESS=192.168.77.1
PORT=5555
RUN=/run/recovery
mkdir -p $RUN

info() { echo "recovery: $*" > /dev/kmsg; }

restart() {
    sync
    reboot -f
    echo b > /proc/sysrq-trigger
    sleep 10
}

# For tests: restart after N seconds, whatever happens.
timeout=$(sed -n 's/.*asteroid\.recovery\.timeout=\([0-9]*\).*/\1/p' /proc/cmdline)
[ -n "$timeout" ] && ( sleep "$timeout"; info "timeout"; sync; echo b > /proc/sysrq-trigger ) &

# $1 random characters out of $2, which must not have ranges in it.
random() {
    r=
    while [ ${#r} -lt "$1" ]; do
        r=$r$(dd if=/dev/urandom bs=64 count=1 2>/dev/null | tr -dc "$2")
    done
    echo "$r" | cut -c1-"$1"
}

### Screen ###

mkfifo $RUN/face
rotation=0
[ -r /etc/rotation ] && read rotation < /etc/rotation
recovery-face -a "$rotation" < $RUN/face 2> /dev/kmsg &
exec 6<> $RUN/face
sleep 1
for pid in $(pidof psplash); do kill $pid; done
[ -w "$RECOVERY_BACKLIGHT" ] && echo "$RECOVERY_BRIGHTNESS" > "$RECOVERY_BACKLIGHT"
show() { echo "$*" >&6; }
fatal() {
    info "$*"
    show state error
    show "status $*"
}

### Power key ###

(
    # One 16-byte input_event per read: type and code, then the value.
    while :; do
        set -- $(dd bs=16 count=1 2>/dev/null | hexdump -v -e '1/4 "%u " 1/4 "%u " 1/2 "%u " 1/2 "%u " 1/4 "%d\n"')
        [ $# = 5 ] || break
        [ "$3 $4" = "1 116" ] || continue
        if [ "$5" = 1 ]; then
            down=$(($1 * 1000 + $2 / 1000))
        elif [ -n "$down" ] && [ $(($1 * 1000 + $2 / 1000 - down)) -ge 2000 ]; then
            # Never in the middle of writing.
            [ -e $RUN/busy ] && continue
            info "power key held, restarting"
            show status Restarting
            restart
        fi
    done
) < "$RECOVERY_KEY_DEV" &

### Access point ###

info "starting Wi-Fi"
show status Starting Wi-Fi
recovery_wifi
i=0
while [ $i -lt 30 ] && [ ! -e "/sys/class/net/${WLAN:-none}" ]; do sleep 1; i=$((i + 1)); done
if [ ! -e "/sys/class/net/${WLAN:-none}" ]; then
    fatal No Wi-Fi
    while :; do sleep 60; done
fi

SSID=$RECOVERY_NAME-AP-$(random 4 0123456789ABCDEF)
# Without characters that look alike.
PASS=$(random 8 abcdefghjkmnpqrstuvwxyz23456789)

( umask 077; cat > $RUN/ap.conf <<EOC
network={
    ssid="$SSID"
    mode=2
    frequency=2437
    proto=RSN
    key_mgmt=WPA-PSK
    pairwise=CCMP
    group=CCMP
    psk="$PASS"
}
EOC
)
cat > $RUN/udhcpd.conf <<EOC
interface $WLAN
start 192.168.77.100
end 192.168.77.120
option subnet 255.255.255.0
option lease 3600
lease_file $RUN/leases
pidfile $RUN/udhcpd.pid
EOC
: > $RUN/leases

ip link set lo up
ip addr add $ADDRESS/24 dev "$WLAN"
( wpa_supplicant -i "$WLAN" -D nl80211 -c $RUN/ap.conf 2>&1 | while read -r line; do
    info "wpa: $line"
    case "$line" in
        *AP-ENABLED*) : > $RUN/ap ;;
        *AP-STA-CONNECTED*) show state connected; show status Connected ;;
        *AP-STA-DISCONNECTED*) [ -e $RUN/busy ] || { show state idle; show "status $ADDRESS"; } ;;
    esac
done ) &
i=0
while [ $i -lt 20 ] && [ ! -e $RUN/ap ]; do sleep 1; i=$((i + 1)); done
if [ ! -e $RUN/ap ]; then
    fatal No access point
    while :; do sleep 60; done
fi
ip link set "$WLAN" up
udhcpd -f $RUN/udhcpd.conf 2> /dev/kmsg &
info "access point $SSID is up${timeout:+, password $PASS}"
show "ssid $SSID"
show "pass $PASS"
show "status $ADDRESS"
show state idle

### Flashing ###

command -v recovery-flashd > /dev/null || { info "no recovery-flashd"; while :; do sleep 60; done; }
while :; do
    {
        recovery-flashd --listen "$ADDRESS:$PORT" --name "$RECOVERY_NAME" \
            --device "$RECOVERY_NAME" --model "$RECOVERY_NAME recovery" \
            --boot "$RECOVERY_BOOT" --userdata "$RECOVERY_USERDATA" 2> /dev/kmsg
        echo "exit $?"
    } | while read -r event; do
        case "$event" in
            "state busy" | "state verify") : > $RUN/busy ;;
            "state "*) rm -f $RUN/busy ;;
            # adb reboot, with or without a target
            "exit 1"[0-9]) restart ;;
        esac
        case "$event" in
            exit*) info "recovery-flashd ended: $event" ;;
            state* | status*) info "$event"; show "$event" ;;
            *) show "$event" ;;
        esac
        [ "$event" = "state done" ] && show status Hold button to start
    done
    rm -f $RUN/busy
    sleep 2
done
