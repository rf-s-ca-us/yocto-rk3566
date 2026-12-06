SUMMARY = "跨 OTA 槽保留反向 SSH 隧道 systemd 服务"
DESCRIPTION = "反向 SSH 的脚本、目标主机与私钥都存放在独立 data 分区 \
(/var/lib/containers/persistent/ssh),不进公开镜像。本包只提供通用 \
systemd unit 与开机自启,带 ConditionPathIsMountPoint 与 ConditionPathExists \
守卫:有脚本就自动拉起隧道,没有就静默跳过,避免 RAUC A/B 换槽后失联。"

LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

SRC_URI = "file://vps1-reverse-ssh.service"

S = "${WORKDIR}"

inherit systemd features_check
REQUIRED_DISTRO_FEATURES = "systemd"

RDEPENDS:${PN} = "openssh-ssh"

SYSTEMD_PACKAGES = "${PN}"
SYSTEMD_SERVICE:${PN} = "vps1-reverse-ssh.service"
SYSTEMD_AUTO_ENABLE = "enable"

do_install() {
	install -d ${D}${systemd_system_unitdir}
	install -m 0644 ${WORKDIR}/vps1-reverse-ssh.service \
		${D}${systemd_system_unitdir}/vps1-reverse-ssh.service
}

FILES:${PN} = "${systemd_system_unitdir}/vps1-reverse-ssh.service"
