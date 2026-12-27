################################################################################
# playos-store-worker — PlayOS Store device client worker (Sprint 24)
################################################################################

PLAYOS_STORE_WORKER_VERSION = 1.0.0
PLAYOS_STORE_WORKER_SITE = $(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-marketplace/worker
PLAYOS_STORE_WORKER_SITE_METHOD = local
PLAYOS_STORE_WORKER_DEPENDENCIES = libcurl ca-certificates playos-runtime
PLAYOS_STORE_WORKER_INSTALL_STAGING = NO

PLAYOS_STORE_WORKER_CONF_OPTS = \
	-DCMAKE_C_STANDARD=99 \
	-DCMAKE_BUILD_TYPE=Release \
	-DBUILD_TESTS=OFF \
	-DPLAYOS_RUNTIME_DIR=$(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-runtime \
	-DPLAYOS_VERIFY_INCLUDE_DIR=$(STAGING_DIR)/usr/include \
	-DPLAYOS_VERIFY_LIB=$(STAGING_DIR)/usr/lib/libplayos-verify.a

define PLAYOS_STORE_WORKER_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/playos-store-worker $(TARGET_DIR)/usr/bin/playos-store-worker
	$(INSTALL) -D -m 0644 $(BR2_EXTERNAL_PlayOS_PATH)/package/playos-store-worker/stores-default.json \
		$(TARGET_DIR)/usr/share/playos/stores-default.json
endef

$(eval $(cmake-package))
