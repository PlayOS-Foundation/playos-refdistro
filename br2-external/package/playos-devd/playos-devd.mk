################################################################################
# playos-devd — Sprint 30 dev companion (dev images only)
################################################################################

PLAYOS_DEVD_VERSION = 0.1.0
PLAYOS_DEVD_SITE = $(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-devd
PLAYOS_DEVD_SITE_METHOD = local
PLAYOS_DEVD_INSTALL_STAGING = NO

PLAYOS_DEVD_CONF_OPTS = -DCMAKE_C_STANDARD=99

define PLAYOS_DEVD_INSTALL_DEV_METADATA
	mkdir -p $(TARGET_DIR)/etc/playos
	touch $(TARGET_DIR)/etc/playos/devd.enable
	{ \
	  echo "PLAYOS_VERSION=dev"; \
	  printf 'PLAYOS_SPEC_COMMIT=%s\n' "$$(sed -n 's/^PLAYOS_SPEC_COMMIT=\([0-9a-f]*\).*/\1/p' $(BR2_EXTERNAL_PlayOS_PATH)/../versions.lock)"; \
	  printf 'PLAYOS_SHELL_COMMIT=%s\n' "$$(sed -n 's/^PLAYOS_SHELL_COMMIT=\([0-9a-f]*\).*/\1/p' $(BR2_EXTERNAL_PlayOS_PATH)/../versions.lock)"; \
	  printf 'PLAYOS_KERNEL=%s\n' "$$(sed -n 's/^LINUX_VERSION=\(.*\)/\1/p' $(BR2_EXTERNAL_PlayOS_PATH)/../versions.lock)"; \
	  printf 'PLAYOS_BUILD_DATE=%s\n' "$$(date -u +%Y-%m-%dT%H:%M:%SZ)"; \
	} > $(TARGET_DIR)/etc/playos/build-info
endef
PLAYOS_DEVD_POST_INSTALL_TARGET_HOOKS += PLAYOS_DEVD_INSTALL_DEV_METADATA

$(eval $(cmake-package))
