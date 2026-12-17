################################################################################
# playos-raylib-gl43 — Raylib 6.0 with the PlayOS Wayland/EGL desktop GL 4.3 backend
#
# Second variant of the single vendored raylib source. The ES3 variant
# (libraylib.so.600, headers + raylib.pc + cmake files) is built by
# playos-raylib; this package builds only the GL43 shared library and installs
# it as libraylib-gl43.so.600 alongside it. Selected by playos-raylib so every
# image that ships raylib ships both variants.
################################################################################

PLAYOS_RAYLIB_GL43_VERSION = 6.0.0
PLAYOS_RAYLIB_GL43_SITE = $(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-raylib
PLAYOS_RAYLIB_GL43_SITE_METHOD = local
PLAYOS_RAYLIB_GL43_INSTALL_STAGING = YES
PLAYOS_RAYLIB_GL43_DEPENDENCIES = wayland wayland-protocols mesa3d alsa-lib playos-platform-api

PLAYOS_RAYLIB_GL43_CONF_OPTS = \
	-DPLAYOS_RAYLIB_SOURCE_DIR=$(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-shell/external/raylib \
	-DPLAYOS_RAYLIB_GL=gl43

define PLAYOS_RAYLIB_GL43_INSTALL_STAGING_CMDS
	$(INSTALL) -D -m 0755 $(@D)/raylib/raylib/libraylib-gl43.so.6.0.0 \
		$(STAGING_DIR)/usr/lib/libraylib-gl43.so.6.0.0
	ln -sf libraylib-gl43.so.6.0.0 $(STAGING_DIR)/usr/lib/libraylib-gl43.so.600
	ln -sf libraylib-gl43.so.600 $(STAGING_DIR)/usr/lib/libraylib-gl43.so
endef

define PLAYOS_RAYLIB_GL43_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/raylib/raylib/libraylib-gl43.so.6.0.0 \
		$(TARGET_DIR)/usr/lib/libraylib-gl43.so.6.0.0
	ln -sf libraylib-gl43.so.6.0.0 $(TARGET_DIR)/usr/lib/libraylib-gl43.so.600
	ln -sf libraylib-gl43.so.600 $(TARGET_DIR)/usr/lib/libraylib-gl43.so
endef

$(eval $(cmake-package))
