################################################################################
# playos-samples — reference sample games (Sprint 6)
#
# The samples (audio-sine, audio-module, controller-visualizer,
# rotating-squares, bullet-hell, colors-palette, background-scrolling,
# bunnymark, spotlight, fog, cel-shading, invaders) each ship their own
# CMakeLists.txt targeting an
# executable named `game`, so they
# cannot be pulled in with `add_subdirectory` — a cmake-package would collide
# on the target name. Instead we build each one directly with the cross
# toolchain via generic-package, then install it into the read-only rootfs at
# /usr/share/playos/games/<app-id>/. On first boot playos-init seeds these
# into the writable data partition under /data/games/<app-id>/.
#
# rotating-squares additionally links the shared libraylib (playos-raylib
# package) to exercise the PLATFORM_PLAYOS Wayland/EGL/GLES2 backend.
# audio-module is the first sample to ship a runtime resource (its .xm module
# under resources/), which is installed alongside bin/game and seeded into
# /data/games/<app-id>/ by playos-init's recursive copy_tree.
################################################################################

PLAYOS_SAMPLES_VERSION = 0.1.0
PLAYOS_SAMPLES_SITE = $(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-samples
PLAYOS_SAMPLES_SITE_METHOD = local
PLAYOS_SAMPLES_DEPENDENCIES = playos-platform-api playos-raylib wayland wayland-protocols
# Sprint 64: optional header-only PERF telemetry for the benchmark samples. The
# image build compiles samples directly (no SDK export); playos_perf.h is a
# mirror of playos-tools/sdk/perf/playos_perf.h kept in this package directory.
PLAYOS_SAMPLES_PERF_FLAGS = -DPLAYOS_HAVE_PERF=1 \
	-I$(BR2_EXTERNAL_PlayOS_PATH)/package/playos-samples
ifeq ($(BR2_PACKAGE_LIBGLVND),y)
PLAYOS_SAMPLES_DEPENDENCIES += libglvnd
endif
ifeq ($(BR2_PACKAGE_VULKAN_LOADER),y)
PLAYOS_SAMPLES_DEPENDENCIES += vulkan-loader
endif

# Build each sample with the target (musl) toolchain. The toolchain wrapper
# adds --sysroot=$(STAGING_DIR), so <playos/playos.h> and -lplayos resolve
# against the staging tree automatically.
define PLAYOS_SAMPLES_BUILD_CMDS
	mkdir -p $(@D)/audio-sine/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/audio-sine/bin/game $(@D)/audio-sine/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/rotating-squares/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/rotating-squares/bin/game $(@D)/rotating-squares/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/controller-visualizer/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/controller-visualizer/bin/game $(@D)/controller-visualizer/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/audio-module/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/audio-module/bin/game $(@D)/audio-module/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/bullet-hell/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 $(PLAYOS_SAMPLES_PERF_FLAGS) \
		-D_POSIX_C_SOURCE=199309L \
		-o $(@D)/bullet-hell/bin/game $(@D)/bullet-hell/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/colors-palette/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/colors-palette/bin/game $(@D)/colors-palette/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/background-scrolling/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/background-scrolling/bin/game $(@D)/background-scrolling/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/bunnymark/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 $(PLAYOS_SAMPLES_PERF_FLAGS) \
		-D_POSIX_C_SOURCE=199309L \
		-o $(@D)/bunnymark/bin/game $(@D)/bunnymark/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/spotlight/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/spotlight/bin/game $(@D)/spotlight/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/fog/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/fog/bin/game $(@D)/fog/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/cel-shading/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 $(PLAYOS_SAMPLES_PERF_FLAGS) \
		-D_POSIX_C_SOURCE=199309L \
		-o $(@D)/cel-shading/bin/game $(@D)/cel-shading/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1
	mkdir -p $(@D)/invaders/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/invaders/bin/game $(@D)/invaders/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1

	mkdir -p $(@D)/touch-demo/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/touch-demo/bin/game $(@D)/touch-demo/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1

	mkdir -p $(@D)/osk-demo/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 \
		-o $(@D)/osk-demo/bin/game $(@D)/osk-demo/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1

	mkdir -p $(@D)/metracker/bin
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 -I$(@D)/metracker/vendor \
		-o $(@D)/metracker/bin/game $(@D)/metracker/src/main.c \
		$(TARGET_LDFLAGS) -lraylib -lplayos -lm || exit 1

	mkdir -p $(@D)/gen $(@D)/gl-wsi-demo/bin $(@D)/vulkan-wsi-demo/bin
	$(HOST_DIR)/bin/wayland-scanner client-header \
		$(STAGING_DIR)/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml \
		$(@D)/gen/xdg-shell-client-protocol.h || exit 1
	$(HOST_DIR)/bin/wayland-scanner private-code \
		$(STAGING_DIR)/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml \
		$(@D)/gen/xdg-shell-protocol.c || exit 1
	if [ "$(BR2_PACKAGE_LIBGLVND)" = "y" ]; then \
		$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 $(PLAYOS_SAMPLES_PERF_FLAGS) -I$(@D)/gen \
			-o $(@D)/gl-wsi-demo/bin/game \
			$(@D)/gl-wsi-demo/src/main.c $(@D)/gen/xdg-shell-protocol.c \
			$(TARGET_LDFLAGS) -lplayos -lEGL -lGLESv2 -lwayland-client -lwayland-egl -lm || exit 1; \
	fi
	if [ "$(BR2_PACKAGE_VULKAN_LOADER)" = "y" ]; then \
		$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 $(PLAYOS_SAMPLES_PERF_FLAGS) -I$(@D)/gen \
			-o $(@D)/vulkan-wsi-demo/bin/game \
			$(@D)/vulkan-wsi-demo/src/main.c $(@D)/gen/xdg-shell-protocol.c \
			$(TARGET_LDFLAGS) -lplayos -lvulkan -lwayland-client -lm || exit 1; \
	fi
endef

# Install each sample into the read-only library seed location. playos-init
# copies these into /data/games/<app-id>/ on the first boot of a fresh data
# partition, so the shipped titles appear in the on-device library.
define PLAYOS_SAMPLES_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/audio-sine/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-audio/bin/game
	$(INSTALL) -D -m 0644 $(@D)/audio-sine/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-audio/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/audio-sine/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-audio/assets/icon.png

	$(INSTALL) -D -m 0755 $(@D)/rotating-squares/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-rotating-squares/bin/game
	$(INSTALL) -D -m 0644 $(@D)/rotating-squares/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-rotating-squares/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/rotating-squares/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-rotating-squares/assets/icon.png

	$(INSTALL) -D -m 0755 $(@D)/controller-visualizer/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-controller-visualizer/bin/game
	$(INSTALL) -D -m 0644 $(@D)/controller-visualizer/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-controller-visualizer/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/controller-visualizer/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-controller-visualizer/assets/icon.png

	$(INSTALL) -D -m 0755 $(@D)/audio-module/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-audio-module/bin/game
	$(INSTALL) -D -m 0644 $(@D)/audio-module/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-audio-module/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/audio-module/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-audio-module/assets/icon.png
	$(INSTALL) -D -m 0644 $(@D)/audio-module/resources/mini1111.xm \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-audio-module/resources/mini1111.xm

	$(INSTALL) -D -m 0755 $(@D)/bullet-hell/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-bullet-hell/bin/game
	$(INSTALL) -D -m 0644 $(@D)/bullet-hell/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-bullet-hell/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/bullet-hell/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-bullet-hell/assets/icon.png

	$(INSTALL) -D -m 0755 $(@D)/colors-palette/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-colors-palette/bin/game
	$(INSTALL) -D -m 0644 $(@D)/colors-palette/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-colors-palette/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/colors-palette/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-colors-palette/assets/icon.png

	$(INSTALL) -D -m 0755 $(@D)/background-scrolling/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-background-scrolling/bin/game
	$(INSTALL) -D -m 0644 $(@D)/background-scrolling/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-background-scrolling/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/background-scrolling/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-background-scrolling/assets/icon.png
	$(INSTALL) -D -m 0644 $(@D)/background-scrolling/resources/cyberpunk_street_background.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-background-scrolling/resources/cyberpunk_street_background.png
	$(INSTALL) -D -m 0644 $(@D)/background-scrolling/resources/cyberpunk_street_midground.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-background-scrolling/resources/cyberpunk_street_midground.png
	$(INSTALL) -D -m 0644 $(@D)/background-scrolling/resources/cyberpunk_street_foreground.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-background-scrolling/resources/cyberpunk_street_foreground.png

	$(INSTALL) -D -m 0755 $(@D)/bunnymark/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-bunnymark/bin/game
	$(INSTALL) -D -m 0644 $(@D)/bunnymark/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-bunnymark/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/bunnymark/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-bunnymark/assets/icon.png
	$(INSTALL) -D -m 0644 $(@D)/bunnymark/resources/raybunny.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-bunnymark/resources/raybunny.png

	$(INSTALL) -D -m 0755 $(@D)/spotlight/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-spotlight/bin/game
	$(INSTALL) -D -m 0644 $(@D)/spotlight/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-spotlight/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/spotlight/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-spotlight/assets/icon.png
	$(INSTALL) -D -m 0644 $(@D)/spotlight/resources/spotlight.fs \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-spotlight/resources/spotlight.fs
	$(INSTALL) -D -m 0644 $(@D)/spotlight/resources/raysan.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-spotlight/resources/raysan.png

	$(INSTALL) -D -m 0755 $(@D)/fog/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-fog/bin/game
	$(INSTALL) -D -m 0644 $(@D)/fog/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-fog/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/fog/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-fog/assets/icon.png
	$(INSTALL) -D -m 0644 $(@D)/fog/resources/lighting.vs \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-fog/resources/lighting.vs
	$(INSTALL) -D -m 0644 $(@D)/fog/resources/fog.fs \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-fog/resources/fog.fs
	$(INSTALL) -D -m 0644 $(@D)/fog/resources/texel_checker.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-fog/resources/texel_checker.png

	$(INSTALL) -D -m 0755 $(@D)/cel-shading/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-cel-shading/bin/game
	$(INSTALL) -D -m 0644 $(@D)/cel-shading/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-cel-shading/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/cel-shading/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-cel-shading/assets/icon.png
	$(INSTALL) -D -m 0644 $(@D)/cel-shading/resources/old_car_new.glb \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-cel-shading/resources/old_car_new.glb
	$(INSTALL) -D -m 0644 $(@D)/cel-shading/resources/cel.vs \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-cel-shading/resources/cel.vs
	$(INSTALL) -D -m 0644 $(@D)/cel-shading/resources/cel.fs \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-cel-shading/resources/cel.fs
	$(INSTALL) -D -m 0644 $(@D)/cel-shading/resources/outline_hull.vs \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-cel-shading/resources/outline_hull.vs
	$(INSTALL) -D -m 0644 $(@D)/cel-shading/resources/outline_hull.fs \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-cel-shading/resources/outline_hull.fs

	$(INSTALL) -D -m 0755 $(@D)/invaders/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-invaders/bin/game
	$(INSTALL) -D -m 0644 $(@D)/invaders/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-invaders/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/invaders/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-invaders/assets/icon.png

	$(INSTALL) -D -m 0755 $(@D)/touch-demo/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.touchdemo/bin/game
	$(INSTALL) -D -m 0644 $(@D)/touch-demo/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.touchdemo/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/touch-demo/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.touchdemo/assets/icon.png

	$(INSTALL) -D -m 0755 $(@D)/osk-demo/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-osk/bin/game
	$(INSTALL) -D -m 0644 $(@D)/osk-demo/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-osk/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/osk-demo/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-osk/assets/icon.png

	$(INSTALL) -D -m 0755 $(@D)/metracker/bin/game \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-metracker/bin/game
	$(INSTALL) -D -m 0644 $(@D)/metracker/manifest.json \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-metracker/manifest.json
	$(INSTALL) -D -m 0644 $(@D)/metracker/assets/icon.png \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-metracker/assets/icon.png
	$(INSTALL) -D -m 0644 $(@D)/metracker/resources/mods/demo.mod \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-metracker/resources/mods/demo.mod
	$(INSTALL) -D -m 0644 $(@D)/metracker/resources/mods/the_cure_for_sanity.mod \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-metracker/resources/mods/the_cure_for_sanity.mod
	$(INSTALL) -D -m 0644 $(@D)/metracker/resources/mods/axelf.mod \
		$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-metracker/resources/mods/axelf.mod

	if [ "$(BR2_PACKAGE_LIBGLVND)" = "y" ]; then \
		$(INSTALL) -D -m 0755 $(@D)/gl-wsi-demo/bin/game \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-gl-wsi/bin/game; \
		$(INSTALL) -D -m 0644 $(@D)/gl-wsi-demo/manifest.json \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-gl-wsi/manifest.json; \
		$(INSTALL) -D -m 0644 $(@D)/gl-wsi-demo/assets/icon.png \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-gl-wsi/assets/icon.png; \
		$(INSTALL) -D -m 0644 $(@D)/gl-wsi-demo/resources/quad_gles3.vs \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-gl-wsi/resources/quad_gles3.vs; \
		$(INSTALL) -D -m 0644 $(@D)/gl-wsi-demo/resources/quad_gles3.fs \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-gl-wsi/resources/quad_gles3.fs; \
		$(INSTALL) -D -m 0644 $(@D)/gl-wsi-demo/resources/quad_gl46.vs \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-gl-wsi/resources/quad_gl46.vs; \
		$(INSTALL) -D -m 0644 $(@D)/gl-wsi-demo/resources/quad_gl46.fs \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-gl-wsi/resources/quad_gl46.fs; \
	fi
	if [ "$(BR2_PACKAGE_VULKAN_LOADER)" = "y" ]; then \
		$(INSTALL) -D -m 0755 $(@D)/vulkan-wsi-demo/bin/game \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-vulkan-wsi/bin/game; \
		$(INSTALL) -D -m 0644 $(@D)/vulkan-wsi-demo/manifest.json \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-vulkan-wsi/manifest.json; \
		$(INSTALL) -D -m 0644 $(@D)/vulkan-wsi-demo/assets/icon.png \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-vulkan-wsi/assets/icon.png; \
		$(INSTALL) -D -m 0644 $(@D)/vulkan-wsi-demo/resources/tri.vert.spv \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-vulkan-wsi/resources/tri.vert.spv; \
		$(INSTALL) -D -m 0644 $(@D)/vulkan-wsi-demo/resources/tri.frag.spv \
			$(TARGET_DIR)/usr/share/playos/games/com.playos.sample-vulkan-wsi/resources/tri.frag.spv; \
	fi
endef

$(eval $(generic-package))
