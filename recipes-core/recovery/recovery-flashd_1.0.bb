SUMMARY = "Receives images with adb sideload and writes them to flash"
DESCRIPTION = "Speaks the adb protocol over TCP, only for sideload and reboot. \
Writes boot images and root file systems, single or as a tar file with \
SHA256SUMS, to the two partitions named on its command line and reads them \
back."
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

DEPENDS = "zlib"

SRC_URI = "file://recovery-flashd.c \
           file://sha256.h"
S = "${UNPACKDIR}"

do_compile() {
    ${CC} ${CFLAGS} -D_FILE_OFFSET_BITS=64 ${LDFLAGS} -pthread -o ${B}/recovery-flashd ${S}/recovery-flashd.c -lz
}

do_install() {
    install -Dm 0755 ${B}/recovery-flashd ${D}${bindir}/recovery-flashd
}
