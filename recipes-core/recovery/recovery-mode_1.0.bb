SUMMARY = "Wi-Fi recovery that runs in the initramfs"
DESCRIPTION = "Opens an access point, shows its name and password on the watch \
and writes what adb sideload sends. Machines support it with a bbappend that \
installs /etc/recovery.conf (see recovery-mode.sh) and sets \
COMPATIBLE_MACHINE."
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

SRC_URI = "file://recovery-mode.sh"
S = "${UNPACKDIR}"

PACKAGE_ARCH = "${MACHINE_ARCH}"
COMPATIBLE_MACHINE = "(^$)"

do_install() {
    install -Dm 0755 ${S}/recovery-mode.sh ${D}/recovery-mode
}

FILES:${PN} = "/recovery-mode ${sysconfdir}/recovery.conf"
RDEPENDS:${PN} = "recovery-face recovery-flashd wpa-supplicant"
