SUMMARY = "Asteroid's heart rate monitor app"
HOMEPAGE = "https://github.com/AsteroidOS/asteroid-hrm.git"
LICENSE = "GPL-3.0-only"
LIC_FILES_CHKSUM = "file://LICENSE;md5=84dcc94da3adb52b53ae4fa38fe49e5d"

SRC_URI = "git://github.com/Vicy-DE/asteroid-hrm.git;protocol=https;branch=spo2"
SRCREV = "cbfa819b55da4baac6ce0d4c08b9a10e8298bb07"
PV = "2.1+10+git"

require asteroid-app.inc

DEPENDS += "qtsensors"
