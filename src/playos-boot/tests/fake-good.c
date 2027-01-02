/* SPDX-License-Identifier: MIT */
/* fake-good.efi — test payload: proves it ran, then powers off. */
#include <efi.h>
#include <efilib.h>

EFI_STATUS
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *systab)
{
    InitializeLib(image, systab);

    EFI_LOADED_IMAGE *li = NULL;
    if (EFI_ERROR(uefi_call_wrapper(BS->OpenProtocol, 6, image,
                                    &LoadedImageProtocol, (VOID **)&li,
                                    image, NULL,
                                    EFI_OPEN_PROTOCOL_GET_PROTOCOL)))
        return EFI_NOT_FOUND;

    EFI_FILE *root = LibOpenRoot(li->DeviceHandle);
    EFI_FILE *f = NULL;
    if (root &&
        !EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f,
                                     L"playos\\booted-a",
                                     EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE |
                                     EFI_FILE_MODE_CREATE, 0))) {
        UINTN len = 1;
        char mark = 'a';
        uefi_call_wrapper(f->Write, 3, f, &len, &mark);
        uefi_call_wrapper(f->Flush, 1, f);
        uefi_call_wrapper(f->Close, 1, f);
    }

    uefi_call_wrapper(RT->ResetSystem, 4, EfiResetShutdown, EFI_SUCCESS, 0,
                      NULL);
    return EFI_SUCCESS;
}
