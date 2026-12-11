SUMMARY = "Daemon and tool for watch co-processors, second displays and hands"
DESCRIPTION = "asteroid-seconddisplayd drives the co-processor of a watch through \
the org.asteroid.SecondDisplay session D-Bus service. On hoki it can hand the \
clock to the BG co-processor and power Linux off (timepiece mode), and, once \
enabled, let the BG draw the always-on display while the SoC suspends."
HOMEPAGE = "https://github.com/Vicy-DE/asteroid-coprocessor"
LICENSE = "GPL-3.0-only & GPL-3.0-or-later"
LIC_FILES_CHKSUM = "file://LICENSE;md5=84dcc94da3adb52b53ae4fa38fe49e5d"

SRC_URI = "git://github.com/Vicy-DE/asteroid-coprocessor.git;protocol=https;branch=hoki-lowpower"
SRCREV = "954162514ec80df75b4d83c91cf2fff166b32032"
PV = "1.0.0+git"

inherit qt6-cmake pkgconfig

# libgbinder enables the hoki backend, mlite keeps the settings in dconf.
DEPENDS += "qtbase glib-2.0 libgbinder mlite"

# libhybris is in the sysroot of every hybris watch, as it provides EGL for
# Qt. Only the catfish and rubyfish backend uses it; leave it out so the
# daemon does not load libhybris elsewhere.
EXTRA_OECMAKE += " \
    -DSYSTEMD_USER_UNIT_DIR=${systemd_user_unitdir} \
    -DWITH_HYBRIS=OFF \
"

do_install:append() {
    install -d ${D}${systemd_user_unitdir}/default.target.wants ${D}${systemd_user_unitdir}/timers.target.wants
    ln -sf ../asteroid-seconddisplayd.service ${D}${systemd_user_unitdir}/default.target.wants/
    ln -sf ../asteroid-seconddisplay-sync-time.timer ${D}${systemd_user_unitdir}/timers.target.wants/
}

FILES:${PN} += " \
    ${systemd_user_unitdir} \
    ${datadir}/dbus-1/services \
    ${datadir}/asteroid-seconddisplay \
"
