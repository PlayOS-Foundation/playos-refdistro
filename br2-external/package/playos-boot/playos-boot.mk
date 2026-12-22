################################################################################
#
# playos-boot — EFI boot manager (Sprint 46, ADR-0016)
#
################################################################################

PLAYOS_BOOT_VERSION = 1.0.0
PLAYOS_BOOT_SITE = $(BR2_EXTERNAL_PlayOS_PATH)/../src/playos-boot
PLAYOS_BOOT_SITE_METHOD = local
PLAYOS_BOOT_LICENSE = MIT
PLAYOS_BOOT_DEPENDENCIES = gnu-efi

PLAYOS_BOOT_EFI_INC = \
	-I$(STAGING_DIR)/usr/include/efi \
	-I$(STAGING_DIR)/usr/include/efi/x86_64 \
	-I$(STAGING_DIR)/usr/include/efi/protocol

PLAYOS_BOOT_CFLAGS = \
	$(TARGET_CFLAGS) \
	-fno-stack-protector -fpic -fshort-wchar -mno-red-zone \
	-DGNU_EFI_USE_MS_ABI

define PLAYOS_BOOT_BUILD_CMDS
	$(TARGET_CC) $(PLAYOS_BOOT_CFLAGS) $(PLAYOS_BOOT_EFI_INC) \
		-c $(@D)/main.c -o $(@D)/main.o
	$(TARGET_CC) $(PLAYOS_BOOT_CFLAGS) $(PLAYOS_BOOT_EFI_INC) \
		-c $(@D)/boot_logic.c -o $(@D)/boot_logic.o
	$(TARGET_CROSS)ld -nostdlib -znocombreloc -shared -Bsymbolic \
		-T $(STAGING_DIR)/usr/lib/elf_x86_64_efi.lds \
		$(STAGING_DIR)/usr/lib/crt0-efi-x86_64.o \
		$(@D)/main.o $(@D)/boot_logic.o \
		-L$(STAGING_DIR)/usr/lib -lefi -lgnuefi \
		-o $(@D)/playos-boot.so
	$(TARGET_CROSS)objcopy \
		-j .text -j .sdata -j .data -j .dynamic -j .dynsym \
		-j .rel -j .rela -j .reloc -j .rodata -j .data.rel.ro \
		--output-target=efi-app-x86_64 \
		$(@D)/playos-boot.so $(@D)/playos-boot.efi
endef

define PLAYOS_BOOT_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0644 $(@D)/playos-boot.efi \
		$(TARGET_DIR)/usr/lib/playos/bootx64.efi
endef

$(eval $(generic-package))
