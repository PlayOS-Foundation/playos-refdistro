################################################################################
# playos-device-profile — build-time validated device profile artifact (Sprint 87)
#
# Reads the selected profile from playos-reference-devices, validates it against
# the v1 contract and installs the normalized JSON plus its SHA-256 sidecar:
#
#   /usr/share/playos/device-profile.json
#   /usr/share/playos/device-profile.sha256
#
# The profile source is pinned in versions.lock (PLAYOS_REFERENCE_DEVICES_COMMIT)
# and cloned/checked out by `make setup` into src/playos-reference-devices.
################################################################################

PLAYOS_DEVICE_PROFILE_VERSION = 1
PLAYOS_DEVICE_PROFILE_SITE = $(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-reference-devices
PLAYOS_DEVICE_PROFILE_SITE_METHOD = local
PLAYOS_DEVICE_PROFILE_LICENSE = MIT
PLAYOS_DEVICE_PROFILE_DEPENDENCIES = host-python3
PLAYOS_DEVICE_PROFILE_ID = $(call qstrip,$(BR2_PLAYOS_DEVICE_PROFILE))

define PLAYOS_DEVICE_PROFILE_BUILD_CMDS
	if [ -z "$(PLAYOS_DEVICE_PROFILE_ID)" ]; then \
		echo "ERROR: BR2_PLAYOS_DEVICE_PROFILE is empty; select a profile in the target defconfig (Sprint 87)" >&2; \
		exit 1; \
	fi
	if [ ! -f "$(@D)/$(PLAYOS_DEVICE_PROFILE_ID)/device-profile.toml" ]; then \
		echo "ERROR: device profile '$(PLAYOS_DEVICE_PROFILE_ID)' not found under $(@D) (unknown profile id?)" >&2; \
		exit 1; \
	fi
	$(HOST_DIR)/bin/python3 "$(BR2_EXTERNAL_PlayOS_PATH)/../scripts/export-device-profile.py" \
		--profile "$(@D)/$(PLAYOS_DEVICE_PROFILE_ID)/device-profile.toml" \
		--expect-id "$(PLAYOS_DEVICE_PROFILE_ID)" \
		--output "$(@D)/device-profile.json" \
		--sha256 "$(@D)/device-profile.sha256"
endef

define PLAYOS_DEVICE_PROFILE_INSTALL_TARGET_CMDS
	mkdir -p $(TARGET_DIR)/usr/share/playos
	$(INSTALL) -m 0644 $(@D)/device-profile.json $(TARGET_DIR)/usr/share/playos/device-profile.json
	$(INSTALL) -m 0644 $(@D)/device-profile.sha256 $(TARGET_DIR)/usr/share/playos/device-profile.sha256
endef

$(eval $(generic-package))
