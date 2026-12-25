################################################################################
# playos-devd — Sprint 30 dev companion (dev images only)
################################################################################

PLAYOS_DEVD_VERSION = 0.1.0
PLAYOS_DEVD_SITE = $(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-devd
PLAYOS_DEVD_SITE_METHOD = local
PLAYOS_DEVD_INSTALL_STAGING = NO
PLAYOS_DEVD_DEPENDENCIES = playos-platform-api

PLAYOS_DEVD_CONF_OPTS = -DCMAKE_C_STANDARD=99

define PLAYOS_DEVD_INSTALL_DEV_METADATA
	mkdir -p $(TARGET_DIR)/etc/playos
	touch $(TARGET_DIR)/etc/playos/devd.enable
	# /etc/playos/build-info is written by board/common/post-build.sh for every
	# image since S23.2; devd must not write it too.
endef
PLAYOS_DEVD_POST_INSTALL_TARGET_HOOKS += PLAYOS_DEVD_INSTALL_DEV_METADATA

$(eval $(cmake-package))
