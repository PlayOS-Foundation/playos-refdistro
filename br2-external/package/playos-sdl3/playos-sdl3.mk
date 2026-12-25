################################################################################
# playos-sdl3 — SDL3 3.4.20 configured for PlayOS (Sprint 104)
#
# A distinct br2-external package reusing the pinned Buildroot SDL3 source and
# hash: upstream package/sdl3 is desktop-flavoured (X11-gated OpenGL, libudev
# on, virtual joystick option never passed, no ALSA dependency). PlayOS wants
# Wayland + EGL desktop GL/GLES + ALSA, no X11/KMSDRM/Pulse/PipeWire/JACK/
# sndio/OSS/DBus/libdecor/libudev, and the virtual-joystick driver on.
#
# SDL3 3.4.20 declares SDL_VIRTUAL_JOYSTICK as
#   cmake_dependent_option(... ON SDL_HIDAPI OFF)
# so SDL_HIDAPI must stay ON as its gate; SDL_HIDAPI_JOYSTICK and
# SDL_HIDAPI_LIBUSB are disabled so no HIDAPI gamepad drivers/libusb are
# linked (hidapi falls back to its inotify path with SDL_LIBUDEV=OFF).
################################################################################

PLAYOS_SDL3_VERSION = 3.4.20
PLAYOS_SDL3_SOURCE = SDL3-$(PLAYOS_SDL3_VERSION).tar.gz
PLAYOS_SDL3_SITE = http://www.libsdl.org/release
PLAYOS_SDL3_LICENSE = Zlib
PLAYOS_SDL3_LICENSE_FILES = LICENSE.txt
PLAYOS_SDL3_CPE_ID_VENDOR = libsdl
PLAYOS_SDL3_CPE_ID_PRODUCT = simple_directmedia_layer
PLAYOS_SDL3_INSTALL_STAGING = YES

PLAYOS_SDL3_DEPENDENCIES = \
	host-pkgconf \
	alsa-lib \
	libegl \
	libgles \
	libxkbcommon \
	wayland \
	wayland-protocols

ifeq ($(BR2_PACKAGE_HAS_LIBGL),y)
PLAYOS_SDL3_DEPENDENCIES += libgl
endif

PLAYOS_SDL3_CONF_OPTS = \
	-DSDL_ALSA=ON \
	-DSDL_DBUS=OFF \
	-DSDL_DUMMYVIDEO=OFF \
	-DSDL_EXAMPLES=OFF \
	-DSDL_HIDAPI=ON \
	-DSDL_HIDAPI_JOYSTICK=OFF \
	-DSDL_HIDAPI_LIBUSB=OFF \
	-DSDL_IBUS=OFF \
	-DSDL_INSTALL_DOCS=OFF \
	-DSDL_JACK=OFF \
	-DSDL_JOYSTICK_MFI=OFF \
	-DSDL_KMSDRM=OFF \
	-DSDL_LIBUDEV=OFF \
	-DSDL_OFFSCREEN=OFF \
	-DSDL_OPENGLES=ON \
	-DSDL_OSS=OFF \
	-DSDL_PIPEWIRE=OFF \
	-DSDL_PULSEAUDIO=OFF \
	-DSDL_RENDER_D3D=OFF \
	-DSDL_RPATH=OFF \
	-DSDL_SHARED=ON \
	-DSDL_SNDIO=OFF \
	-DSDL_STATIC=ON \
	-DSDL_TEST_LIBRARY=OFF \
	-DSDL_TESTS=OFF \
	-DSDL_UNIX_CONSOLE_BUILD=ON \
	-DSDL_VIRTUAL_JOYSTICK=ON \
	-DSDL_VIVANTE=OFF \
	-DSDL_VULKAN=OFF \
	-DSDL_WAYLAND=ON \
	-DSDL_WAYLAND_LIBDECOR=OFF \
	-DSDL_X11=OFF

ifeq ($(BR2_PACKAGE_HAS_LIBGL),y)
PLAYOS_SDL3_CONF_OPTS += -DSDL_OPENGL=ON
else
PLAYOS_SDL3_CONF_OPTS += -DSDL_OPENGL=OFF
endif

# SDL installs its licence copy on the target; Buildroot legal-info keeps the
# licence in the source tree, and upstream sdl3 drops the target copy too.
define PLAYOS_SDL3_REMOVE_LICENSES
	rm -rf $(TARGET_DIR)/usr/share/licenses/SDL3 \
		$(TARGET_DIR)/usr/share/licenses/playos-sdl3
endef
PLAYOS_SDL3_POST_INSTALL_TARGET_HOOKS += PLAYOS_SDL3_REMOVE_LICENSES

$(eval $(cmake-package))
