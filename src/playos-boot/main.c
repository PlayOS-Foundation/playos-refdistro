/*
 * playos-boot — minimal EFI boot manager (Sprint 46, ADR-0016).
 *
 * Reads playos/boot-slot, counts unproven boots, chainloads
 * EFI/playos/boot-{a,b}.efi, and falls back to the other slot after three
 * attempts or an immediate StartImage error.
 *
 * No shell, no network, no JSON, no crypto. SPDX-License-Identifier: MIT
 */

#include <efi.h>
#include <efilib.h>

#include "boot_logic.h"

#define SLOT_PATH     L"playos\\boot-slot"
#define SLOT_TMP      L"playos\\boot-slot.tmp"
#define ATTEMPT_PATH  L"playos\\boot-attempts"
#define ATTEMPT_TMP   L"playos\\boot-attempts.tmp"
#define FAILED_PATH   L"playos\\boot-failed"
#define FAILED_TMP    L"playos\\boot-failed.tmp"
#define PAYLOAD_A     L"\\EFI\\playos\\boot-a.efi"
#define PAYLOAD_B     L"\\EFI\\playos\\boot-b.efi"

static EFI_FILE *g_root;
static EFI_GUID g_file_info_id = EFI_FILE_INFO_ID;

static EFI_STATUS
open_file(EFI_FILE *dir, CHAR16 *path, UINT64 mode, EFI_FILE **out)
{
    return uefi_call_wrapper(dir->Open, 5, dir, out, path, mode, 0);
}

static int
file_exists(CHAR16 *path)
{
    EFI_FILE *f = NULL;
    if (EFI_ERROR(open_file(g_root, path, EFI_FILE_MODE_READ, &f)))
        return 0;
    uefi_call_wrapper(f->Close, 1, f);
    return 1;
}

static int
read_small(CHAR16 *path, char *buf, UINTN cap)
{
    EFI_FILE *f = NULL;
    UINTN size = cap - 1;

    if (cap < 2 || EFI_ERROR(open_file(g_root, path, EFI_FILE_MODE_READ, &f)))
        return -1;
    EFI_STATUS st = uefi_call_wrapper(f->Read, 3, f, &size, buf);
    uefi_call_wrapper(f->Close, 1, f);
    if (EFI_ERROR(st))
        return -1;
    buf[size] = '\0';
    return (int)size;
}

static void
delete_file(CHAR16 *path)
{
    EFI_FILE *f = NULL;
    if (!EFI_ERROR(open_file(g_root, path,
                             EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, &f)))
        uefi_call_wrapper(f->Delete, 1, f);
}

static EFI_STATUS
truncate_file(EFI_FILE *f)
{
    EFI_FILE_INFO info;
    ZeroMem(&info, sizeof(info));
    info.FileSize = 0;
    return uefi_call_wrapper(f->SetInfo, 4, f, &g_file_info_id,
                             sizeof(info), &info);
}

static EFI_STATUS
write_raw(CHAR16 *path, const char *data, UINTN len)
{
    EFI_FILE *f = NULL;
    EFI_STATUS st = open_file(g_root, path,
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE |
                              EFI_FILE_MODE_CREATE, &f);
    if (EFI_ERROR(st))
        return st;
    (void)truncate_file(f);
    UINTN n = len;
    st = uefi_call_wrapper(f->Write, 3, f, &n, (VOID *)data);
    if (!EFI_ERROR(st))
        st = uefi_call_wrapper(f->Flush, 1, f);
    uefi_call_wrapper(f->Close, 1, f);
    return st;
}

static EFI_STATUS
rename_file(CHAR16 *from, CHAR16 *to)
{
    EFI_FILE *f = NULL;
    EFI_STATUS st = open_file(g_root, from,
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, &f);
    if (EFI_ERROR(st))
        return st;

    UINTN len = SIZE_OF_EFI_FILE_INFO + StrSize(to);
    EFI_FILE_INFO *info = AllocatePool(len);
    if (!info) {
        uefi_call_wrapper(f->Close, 1, f);
        return EFI_OUT_OF_RESOURCES;
    }
    ZeroMem(info, len);
    info->Size = len;
    StrCpy(info->FileName, to);
    st = uefi_call_wrapper(f->SetInfo, 4, f, &g_file_info_id, len, info);
    FreePool(info);
    uefi_call_wrapper(f->Close, 1, f);
    return st;
}

/* Write via temp + rename; fall back to a direct flushed write if the FAT
 * driver refuses the rename. Both are safe here: the files are 2–3 bytes and
 * a torn parse is treated as 0 by the logic. */
static void
write_small(CHAR16 *path, CHAR16 *tmp, const char *data, UINTN len)
{
    if (!EFI_ERROR(write_raw(tmp, data, len)) &&
        !EFI_ERROR(rename_file(tmp, path)))
        return;
    delete_file(tmp);
    (void)write_raw(path, data, len);
}

static void
write_slot(char slot)
{
    char buf[2] = { slot, '\n' };
    write_small(SLOT_PATH, SLOT_TMP, buf, sizeof(buf));
}

static void
write_attempts(int attempts)
{
    char buf[8];
    int n = 0;
    if (attempts >= 10)
        buf[n++] = (char)('0' + (attempts / 10));
    buf[n++] = (char)('0' + (attempts % 10));
    buf[n++] = '\n';
    write_small(ATTEMPT_PATH, ATTEMPT_TMP, buf, (UINTN)n);
}

static void
mark_failed(char slot)
{
    char buf[2] = { slot, '\n' };
    write_small(FAILED_PATH, FAILED_TMP, buf, sizeof(buf));
}

static EFI_STATUS
chainload(EFI_HANDLE image, CHAR16 *payload)
{
    EFI_LOADED_IMAGE *li = NULL;
    EFI_STATUS st = uefi_call_wrapper(
        BS->OpenProtocol, 6, image, &LoadedImageProtocol, (VOID **)&li,
        image, NULL, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    if (EFI_ERROR(st) || !li)
        return EFI_NOT_FOUND;

    EFI_DEVICE_PATH *dp = FileDevicePath(li->DeviceHandle, payload);
    if (!dp)
        return EFI_OUT_OF_RESOURCES;

    EFI_HANDLE child = NULL;
    st = uefi_call_wrapper(BS->LoadImage, 6, FALSE, image, dp, NULL, 0,
                           &child);
    FreePool(dp);
    if (EFI_ERROR(st))
        return st;
    return uefi_call_wrapper(BS->StartImage, 3, child, NULL, NULL);
}

static void
fail_no_slot(void)
{
    Print(L"PlayOS: no bootable slot - insert USB recovery\r\n");
}

EFI_STATUS
EFIAPI
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *systab)
{
    InitializeLib(image, systab);
    Print(L"PlayOS boot manager\r\n");

    EFI_LOADED_IMAGE *li = NULL;
    EFI_STATUS st = uefi_call_wrapper(
        BS->OpenProtocol, 6, image, &LoadedImageProtocol, (VOID **)&li,
        image, NULL, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
    if (EFI_ERROR(st) || !li)
        return EFI_NOT_FOUND;

    g_root = LibOpenRoot(li->DeviceHandle);
    if (!g_root) {
        Print(L"PlayOS: cannot open the ESP volume\r\n");
        return EFI_NOT_FOUND;
    }

    char buf[32];
    char slot = 0;
    int n = read_small(SLOT_PATH, buf, sizeof(buf));
    if (n > 0)
        slot = buf[0];

    int has_a = file_exists(PAYLOAD_A);
    int has_b = file_exists(PAYLOAD_B);
    Print(L"PlayOS boot: slot=%c a=%d b=%d\r\n",
          playos_boot_slot_valid(slot) ? slot : '-', has_a, has_b);

    if (!playos_boot_slot_valid(slot)) {
        slot = playos_boot_choose_slot(has_a, has_b);
        if (!slot) {
            fail_no_slot();
            return EFI_NOT_FOUND;
        }
        write_slot(slot);
    }

    int attempts = 0;
    n = read_small(ATTEMPT_PATH, buf, sizeof(buf));
    if (n > 0)
        attempts = playos_boot_attempts_parse(buf);
    if (attempts < 0)
        attempts = 0;

    if (playos_boot_should_failover(attempts)) {
        char other = playos_boot_slot_other(slot);
        int other_ok = (other == 'a') ? has_a : has_b;
        if (!other_ok) {
            fail_no_slot();
            return EFI_NOT_FOUND;
        }
        mark_failed(slot);
        write_slot(other);
        write_attempts(0);
        slot = other;
    } else {
        write_attempts(playos_boot_next_attempts(attempts));
    }

    st = chainload(image, slot == 'a' ? PAYLOAD_A : PAYLOAD_B);
    if (EFI_ERROR(st)) {
        char other = playos_boot_slot_other(slot);
        int other_ok = (other == 'a') ? has_a : has_b;
        if (other_ok) {
            mark_failed(slot);
            write_slot(other);
            write_attempts(0);
            st = chainload(image, other == 'a' ? PAYLOAD_A : PAYLOAD_B);
        }
        if (EFI_ERROR(st))
            fail_no_slot();
    }
    return st;
}
