SUMMARY = "RK3566 二轴硬件 PWM 云台字符设备驱动 (/dev/gimbal)"
DESCRIPTION = "树外 platform+misc 内核模块，消费设备树绑定的两路硬件 PWM \
(pan=PWM12_M1, tilt=PWM13_M1)，在内核态集中做 50Hz 脉宽换算与机械限位保护。"

LICENSE = "GPL-2.0-only"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/GPL-2.0-only;md5=801f80980d171dd6425610833a22dbe6"

SRC_URI = " \
    file://gimbal_pwm.c \
    file://gimbal.h \
    file://Makefile \
"

S = "${WORKDIR}"

inherit module

do_install() {
    install -d ${D}${nonarch_base_libdir}/modules/${KERNEL_VERSION}/extra
    install -m 0644 ${B}/gimbal_pwm.ko \
        ${D}${nonarch_base_libdir}/modules/${KERNEL_VERSION}/extra/
}

RPROVIDES:${PN} += "kernel-module-gimbal-pwm"
KERNEL_MODULE_AUTOLOAD += "gimbal_pwm"
