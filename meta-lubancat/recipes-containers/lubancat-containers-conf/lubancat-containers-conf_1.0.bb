SUMMARY = "podman 默认能力表补 NET_RAW 与跨 OTA 槽容器自启"
DESCRIPTION = "meta-virtualization 打包的 podman 不带 containers.conf,回退到的内置默认 \
能力表缺 NET_RAW:容器内 ping 报 permission denied,而 DNS/HTTP 出网实际正常,门与 \
现实错位(2026-09-19 实机验收定位)。本 recipe 显式给齐 podman 标准默认能力表,并预设 \
podman-restart.service 开机自启与 data 分区挂载守卫,避免 RAUC A/B 换槽后 \
--restart=always 容器停在 Exited 状态(不改动 podman 本体 recipe 以保持 sstate 命中)。"

LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

SRC_URI = "file://containers.conf \
           file://10-lubancat.conf"

S = "${WORKDIR}"

inherit features_check
REQUIRED_DISTRO_FEATURES = "systemd"

RDEPENDS:${PN} = "podman"

do_install() {
	install -d ${D}${sysconfdir}/containers
	install -m 0644 ${WORKDIR}/containers.conf ${D}${sysconfdir}/containers/containers.conf

	install -d ${D}${systemd_system_unitdir}/podman-restart.service.d
	install -m 0644 ${WORKDIR}/10-lubancat.conf \
		${D}${systemd_system_unitdir}/podman-restart.service.d/10-lubancat.conf

	install -d ${D}${sysconfdir}/systemd/system/default.target.wants
	ln -sf ${systemd_system_unitdir}/podman-restart.service \
		${D}${sysconfdir}/systemd/system/default.target.wants/podman-restart.service
}

FILES:${PN} = "\
	${sysconfdir}/containers/containers.conf \
	${systemd_system_unitdir}/podman-restart.service.d/10-lubancat.conf \
	${sysconfdir}/systemd/system/default.target.wants/podman-restart.service \
"
