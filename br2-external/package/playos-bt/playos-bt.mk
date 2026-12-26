################################################################################
# playos-bt — PlayOS Bluetooth bridge daemon (Sprint 99, ADR-0025)
#
# The only PlayOS process besides bluetoothd that talks to the private
# trusted-zone D-Bus. It re-exposes Bluetooth as the same JSON-over-SOCK_SEQPACKET
# protocol the rest of PlayOS uses, on /run/playos/bt/bridge.sock
# (root:playos-trusted, 0660). Games are not in playos-trusted, so they can
# never reach the bus or the bridge.
################################################################################

PLAYOS_BT_VERSION = 0.1.0
PLAYOS_BT_SITE = $(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-bt
PLAYOS_BT_SITE_METHOD = local
PLAYOS_BT_DEPENDENCIES = dbus
PLAYOS_BT_INSTALL_STAGING = NO

# IPC framing/server sources are shared from playos-init (same tree), exactly as
# playos-runtime does — a local site is copied into output/build, so pass the
# real path.
PLAYOS_BT_CONF_OPTS = \
	-DCMAKE_C_STANDARD=99 \
	-DPLAYOS_IPC_DIR=$(TOPDIR)/../src/playos-init/ipc

$(eval $(cmake-package))
