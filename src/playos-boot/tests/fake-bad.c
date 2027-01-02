/* SPDX-License-Identifier: MIT */
/* fake-bad.efi — test payload: StartImage returns an error. */
#include <efi.h>
#include <efilib.h>

EFI_STATUS
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *systab)
{
    (void)image;
    (void)systab;
    return EFI_ABORTED;
}
