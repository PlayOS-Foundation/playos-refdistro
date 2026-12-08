################################################################################
# playos-update-fetch — libcurl download helper for internet updates (S23.3)
#
# The only process with an HTTP client. init speaks policy over control.sock;
# this helper turns URLs into bytes and reports what happened.
################################################################################

PLAYOS_UPDATE_FETCH_VERSION = 0.1.0
PLAYOS_UPDATE_FETCH_SITE = $(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-update-fetch
PLAYOS_UPDATE_FETCH_SITE_METHOD = local
PLAYOS_UPDATE_FETCH_DEPENDENCIES = libcurl ca-certificates playos-init
PLAYOS_UPDATE_FETCH_INSTALL_STAGING = NO

PLAYOS_UPDATE_FETCH_CONF_OPTS = \
	-DCMAKE_C_STANDARD=99 \
	-DPLAYOS_IPC_DIR=$(TOPDIR)/../src/playos-init/ipc

$(eval $(cmake-package))
