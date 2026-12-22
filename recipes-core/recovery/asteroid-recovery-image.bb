# The Wi-Fi recovery as a boot image for the recovery partition:
#   bitbake asteroid-recovery-image
#   -> ${DISTRO}-${MACHINE}-recovery.img
# It is the normal initramfs with recovery-mode in it, and the kernel and
# command line of the machine's boot image.
require recipes-core/images/initramfs-android-image.bb

SUMMARY = "Recovery with its own Wi-Fi access point and adb sideload"
export IMAGE_BASENAME = "asteroid-recovery-image"

IMAGE_INSTALL += "recovery-mode"

# Kernel modules depend on the kernel image, which the boot image has already.
drop_kernel_image() {
    rm -rf ${IMAGE_ROOTFS}/boot
}
ROOTFS_POSTPROCESS_COMMAND += "drop_kernel_image"

# Size of the recovery partition in bytes, 0 to skip the check.
RECOVERY_PARTITION_SIZE ??= "0"

REPLACE_RAMDISK := "${THISDIR}/files/replace-ramdisk.py"

do_recovery_bootimg[depends] += "virtual/kernel:do_deploy"
do_recovery_bootimg[file-checksums] += "${REPLACE_RAMDISK}:True"
do_recovery_bootimg() {
    python3 ${REPLACE_RAMDISK} ${DEPLOY_DIR_IMAGE}/${DISTRO}-${MACHINE}-boot.img \
        ${IMGDEPLOYDIR}/${IMAGE_LINK_NAME}.cpio.gz \
        ${IMGDEPLOYDIR}/${DISTRO}-${MACHINE}-recovery.img ${RECOVERY_PARTITION_SIZE}
}
addtask recovery_bootimg after do_image_cpio before do_image_complete
