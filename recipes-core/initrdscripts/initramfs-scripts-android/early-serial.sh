#!/bin/sh
# Kernel log on a USB serial port (CDC ACM) while the initramfs runs.
#
# Off unless the kernel command line has "asteroid.serial=N". The host then
# gets a /dev/ttyACM* that prints the kernel log from its first line, and
# everything the initramfs writes to /dev/ttyprintk. N is how many seconds
# the boot may wait for a USB host before it goes on (0: do not wait).
#
#   early-serial start   create the gadget and start sending
#   early-serial stop    remove it, so that the USB controller is free again
#
# Needs CONFIG_USB_CONFIGFS_ACM, and CONFIG_TTY_PRINTK for the messages of the
# initramfs. The gadget exists only once this script runs: earlier messages
# are sent from the log buffer, and a kernel that stops before the initramfs
# shows nothing here.
#
# On the host, read the port with a program that opens it once and in raw
# mode (picocom, or "(stty raw -echo; cat) < /dev/ttyACM0"). Whatever opens
# the port first gets the log, so keep ModemManager away from it. Unplugging
# and plugging in again sends the whole log again.
#
# While it runs the USB controller is taken: adbd in the initramfs
# (debug-ramdisk) cannot be used at the same time.

CONFIGFS=/sys/kernel/config
# The gadget of the running system (usb-moded, android-gadget-setup). It is
# emptied but not deleted at the end: the Android configfs code in vendor
# kernels keeps a pointer to the first gadget's device, and the next gadget
# with an NCM or MIDI function would use it after it is freed.
GADGET=$CONFIGFS/usb_gadget/g1
TTY=/dev/ttyGS0
PIDFILE=/run/early-serial.pid

wait_for() {
    # $1: seconds, rest: command that succeeds when there is nothing to wait for
    tries=$(($1 * 10))
    shift
    until "$@"; do
        [ $tries -gt 0 ] || return 1
        tries=$((tries - 1))
        usleep 100000
    done
}

find_udc() {
    for udc in /sys/class/udc/*; do
        [ -e "$udc" ] && return 0
    done
    return 1
}

connected() {
    [ "$(cat "$udc/state" 2>/dev/null)" = configured ]
}

send_log() {
    # A disconnect hangs up the port and ends cat, and so does falling behind
    # the log buffer. Start again from the oldest message then: a host that
    # connects late still gets the whole log.
    while :; do
        # raw: no echo, or the host's own output would come back.
        stty -F $TTY raw -echo 2>/dev/null && cat /dev/kmsg > $TTY 2>/dev/null
        sleep 1
    done
}

start() {
    mountpoint -q $CONFIGFS || mount -t configfs none $CONFIGFS || return 1
    wait_for 3 find_udc || return 1

    mkdir -p $GADGET/strings/0x409 $GADGET/configs/c.1/strings/0x409 || return 1
    # Linux-USB CDC ACM serial gadget
    echo 0x0525 > $GADGET/idVendor
    echo 0xa4a7 > $GADGET/idProduct
    echo AsteroidOS > $GADGET/strings/0x409/manufacturer
    echo "Early boot log" > $GADGET/strings/0x409/product
    echo "Early boot log" > $GADGET/configs/c.1/strings/0x409/configuration
    # Fails when the kernel has no ACM function.
    mkdir $GADGET/functions/acm.usb0 || return 1
    ln -s $GADGET/functions/acm.usb0 $GADGET/configs/c.1/ || return 1

    send_log &
    echo $! > $PIDFILE
    echo "${udc##*/}" > $GADGET/UDC || return 1
    wait_for "$1" connected
    return 0
}

empty_gadget() {
    # Unbinding also ends a write that waits for the host.
    echo "" > $GADGET/UDC 2>/dev/null
    if [ -r $PIDFILE ]; then
        read -r pid < $PIDFILE
        # The loop and its cat; both, or the loop would start another one.
        kill "$pid" $(pgrep -P "$pid") 2>/dev/null
        rm -f $PIDFILE
    fi
    rm -f $GADGET/configs/c.1/acm.usb0
    # The kernel waits here until nobody has the port open.
    rmdir $GADGET/functions/acm.usb0 $GADGET/configs/c.1/strings/0x409 \
        $GADGET/configs/c.1 2>/dev/null
}

stop() {
    # Not started, or the gadget belongs to somebody else.
    [ -r $PIDFILE ] || return 0
    # Let the last messages out.
    find_udc && connected && sleep 1
    # The boot must not depend on the clean-up: the controller is free after
    # its first step.
    empty_gadget &
    emptier=$!
    wait_for 3 emptied
}

emptied() {
    ! kill -0 $emptier 2>/dev/null
}

case "$1" in
    start)
        for word in $(cat /proc/cmdline); do
            case "$word" in
                asteroid.serial=[0-9]*)
                    start "${word#*=}" || { empty_gadget; exit 1; }
                    ;;
            esac
        done
        ;;
    stop)
        stop
        ;;
    *)
        echo "usage: $0 start|stop" >&2
        exit 2
        ;;
esac
