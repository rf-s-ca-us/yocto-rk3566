SUMMARY = "Meetup 7 寸 MIPI 屏 RAUC A/B 真机升级状态与进度展示系统"
DESCRIPTION = "全屏直刷 /dev/fb0 的 C 状态展示守护进程（meetup-display）与脱离 SSH 会话的真实 RAUC 升级 CLI（meetup-ota），同时屏蔽自动定时升级与容器开机自启。"

LICENSE = "MIT & Apache-2.0"
LIC_FILES_CHKSUM = "file://${WORKDIR}/LICENSE;md5=78aacbba87ca7f29bc1dbf80dcf79957"

S = "${WORKDIR}"

MEETUP_UI_VERSION ?= "v1.0"
MEETUP_UI_THEME ?= "${@'verified' if d.getVar('MEETUP_UI_VERSION') == 'v1.1' else 'standby'}"
MEETUP_UI_SUBTITLE ?= "${@'OTA VERIFIED · HELLO SHENZHEN' if d.getVar('MEETUP_UI_VERSION') == 'v1.1' else 'RK3566 REMOTE READY'}"

SRC_URI = "file://LICENSE \
           file://Makefile \
           file://meetup-display.c \
           file://meetup-fonts.h \
           file://meetup-ota \
           file://meetup-ota-worker \
           file://meetup-display.service \
           file://99-meetup-disable.conf \
"

inherit systemd features_check
REQUIRED_DISTRO_FEATURES = "systemd"

RDEPENDS:${PN} = "rauc libubootenv-bin curl"

SYSTEMD_PACKAGES = "${PN}"
SYSTEMD_SERVICE:${PN} = "meetup-display.service"
SYSTEMD_AUTO_ENABLE = "enable"

do_compile() {
	oe_runmake CC="${CC}" CFLAGS="${CFLAGS}" LDFLAGS="${LDFLAGS}" meetup-display
}

do_install[vardeps] += "MEETUP_UI_VERSION MEETUP_UI_THEME MEETUP_UI_SUBTITLE"

do_install() {
	install -D -m 0755 ${B}/meetup-display ${D}${bindir}/meetup-display
	install -D -m 0755 ${WORKDIR}/meetup-ota ${D}/usr/local/bin/meetup-ota
	install -D -m 0755 ${WORKDIR}/meetup-ota-worker ${D}${libexecdir}/meetup-demo/meetup-ota-worker

	install -d ${D}${sysconfdir}
	printf '{"version":"%s","theme":"%s","subtitle":"%s"}\n' \
		"${MEETUP_UI_VERSION}" "${MEETUP_UI_THEME}" "${MEETUP_UI_SUBTITLE}" \
		> ${D}${sysconfdir}/meetup-ui.json
	chmod 0644 ${D}${sysconfdir}/meetup-ui.json

	install -D -m 0644 ${WORKDIR}/meetup-display.service \
		${D}${systemd_system_unitdir}/meetup-display.service

	install -D -m 0644 ${WORKDIR}/99-meetup-disable.conf \
		${D}${sysconfdir}/systemd/system/podman-restart.service.d/99-meetup-disable.conf

	install -d ${D}${sysconfdir}/systemd/system
	ln -s /dev/null ${D}${sysconfdir}/systemd/system/lubancat-ota.timer
}

FILES:${PN} = "\
	${bindir}/meetup-display \
	/usr/local/bin/meetup-ota \
	${libexecdir}/meetup-demo/meetup-ota-worker \
	${sysconfdir}/meetup-ui.json \
	${systemd_system_unitdir}/meetup-display.service \
	${sysconfdir}/systemd/system/podman-restart.service.d/99-meetup-disable.conf \
	${sysconfdir}/systemd/system/lubancat-ota.timer \
"
