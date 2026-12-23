SUMMARY = "Asteroid's virtual keyboard"
HOMEPAGE = "https://github.com/AsteroidOS/asteroid-virtualkeyboard"
LICENSE = "GPL-3.0-only"
LIC_FILES_CHKSUM = "file://LICENSE;md5=1ebbd3e34237af26da5dc08a4e440464"

SRC_URI = "git://github.com/Vicy-DE/asteroid-virtualkeyboard.git;protocol=https;branch=round-keyboard"
SRCREV = "25d437e0c9608b851df6d0a5f5f0521c1b74c31c"
PV = "1.0+git${SRCPV}"

inherit qt6-cmake

DEPENDS += "qml-asteroid qttools-native qtdeclarative-native"

RDEPENDS:${PN} += "qml-asteroid qtvirtualkeyboard-qmlplugins qtsvg-plugins"

FILES:${PN} += "/usr/lib/qml/QtQuick/VirtualKeyboard/Styles/watch/ ${datadir}/asteroid-virtualkeyboard"
