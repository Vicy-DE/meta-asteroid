SUMMARY = "Screen of the Wi-Fi recovery"
DESCRIPTION = "Draws two rings (download and write), the AsteroidOS logo, the \
name and password of the access point and a status line into the framebuffer."
# The letters are outlines from the Roboto font (Apache-2.0), the logo is from
# asteroid-launcher (BSD-3-Clause).
LICENSE = "MIT & Apache-2.0 & BSD-3-Clause"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302 \
                    file://${COMMON_LICENSE_DIR}/Apache-2.0;md5=89aea4e17d99a7cacdbeed46a0096b10 \
                    file://${COMMON_LICENSE_DIR}/BSD-3-Clause;md5=550794465ba0ec5312d6919e203a55f9"

SRC_URI = "file://recovery-face.c \
           file://roboto-ascii.h \
           file://asteroid-logo.h"
S = "${UNPACKDIR}"

do_compile() {
    ${CC} ${CFLAGS} ${LDFLAGS} -o ${B}/recovery-face ${S}/recovery-face.c -lm
}

do_install() {
    install -Dm 0755 ${B}/recovery-face ${D}${bindir}/recovery-face
}
