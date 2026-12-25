################################################################################
# playos-account — PlayOSUniverse account daemon (Sprint 25)
################################################################################

PLAYOS_ACCOUNT_VERSION = 0.1.0
PLAYOS_ACCOUNT_SITE = $(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-cloud/daemon
PLAYOS_ACCOUNT_SITE_METHOD = local
PLAYOS_ACCOUNT_DEPENDENCIES = libcurl ca-certificates
PLAYOS_ACCOUNT_INSTALL_STAGING = NO

PLAYOS_ACCOUNT_CONF_OPTS = \
	-DCMAKE_C_STANDARD=99 \
	-DCMAKE_BUILD_TYPE=Release \
	-DPLAYOS_IPC_DIR=$(TOPDIR)/../src/playos-init/ipc \
	-DPLAYOS_STORE_DIR=$(TOPDIR)/../src/playos-runtime/src \
	-DPLAYOS_STORE_INCLUDE_DIR=$(TOPDIR)/../src/playos-runtime/include \
	-DPLAYOS_ACCOUNT_BUILD_TESTS=OFF

$(eval $(cmake-package))
