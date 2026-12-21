FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}:"
S = "${UNPACKDIR}"
RDEPENDS:${PN} += "e2fsprogs-e2fsck psplash android-tools-adbd"

# Kernel log over USB serial during the initramfs, only with "asteroid.serial=N"
# on the kernel command line (see early-serial.sh).
SRC_URI += "file://early-serial.sh"

# Charge-only mode: a charger that switches the watch on does not start the
# system. Set to "1" in the machine configuration; exceptions go into
# /etc/charger-mode.conf (see charger-mode.sh).
CHARGER_MODE ??= "0"
SRC_URI += "file://charger-mode.sh"
RDEPENDS:${PN} += "${@'charger-face' if d.getVar('CHARGER_MODE') == '1' else ''}"

do_install:append() {
    install -m 0755 ${UNPACKDIR}/early-serial.sh ${D}/early-serial
    if [ "${CHARGER_MODE}" = "1" ]; then
        install -m 0755 ${UNPACKDIR}/charger-mode.sh ${D}/charger-mode
        install -d ${D}${sysconfdir}
        [ -e ${D}${sysconfdir}/charger-mode.conf ] || touch ${D}${sysconfdir}/charger-mode.conf
    fi
}

FILES:${PN} += "/early-serial /charger-mode ${sysconfdir}/charger-mode.conf"
