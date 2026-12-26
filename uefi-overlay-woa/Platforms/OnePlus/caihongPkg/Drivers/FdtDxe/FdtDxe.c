/** @file
  Install the bootloader-provided device tree as the EFI gFdtTableGuid
  configuration table, using the FDT HOB built by the SEC phase.

  TEMP debug: flush the frame-buffer log right after installing the FDT so
  the last log file snapshot shows whether FdtDxe completed before GLinkDxe.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/FileSystemInfo.h>
#include <Guid/Fdt.h>
#include <Guid/FdtHob.h>

#define LOG_BUFFER_BASE  0xA7605000ULL
#define LOG_BUFFER_SIZE  0x8000ULL
#define LOG_BUFFER_DATA  (LOG_BUFFER_BASE + 16)
#define LOG_MAGIC        0x474F4C4246ULL

STATIC
BOOLEAN
IsAllowedLogVolume (
  IN EFI_FILE_PROTOCOL  *Root
  )
{
  EFI_STATUS             St;
  UINTN                  Size = 0;
  EFI_FILE_SYSTEM_INFO   *Info;
  BOOLEAN                Ok = FALSE;

  St = Root->GetInfo (Root, &gEfiFileSystemInfoGuid, &Size, NULL);
  if ((St != EFI_BUFFER_TOO_SMALL) || (Size == 0)) {
    return FALSE;
  }
  Info = AllocatePool (Size);
  if (Info == NULL) {
    return FALSE;
  }
  St = Root->GetInfo (Root, &gEfiFileSystemInfoGuid, &Size, Info);
  if (!EFI_ERROR (St)) {
    Ok = (StrCmp (Info->VolumeLabel, L"PAD2ESP") == 0) ||
         (StrCmp (Info->VolumeLabel, L"ESP") == 0);
  }
  FreePool (Info);
  return Ok;
}

STATIC
VOID
FlushCheckpointLog (
  VOID
  )
{
  volatile UINT64                  *Magic    = (volatile UINT64 *)(UINTN)LOG_BUFFER_BASE;
  volatile UINT64                  *LengthP  = (volatile UINT64 *)(UINTN)(LOG_BUFFER_BASE + 8);
  UINTN                            Length;
  UINT8                            *Buffer;
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles = NULL;
  UINTN                            HandleCount = 0;
  UINTN                            Index;
  BOOLEAN                          Wrote = FALSE;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;

  if ((*Magic != LOG_MAGIC) || (*LengthP == 0)) {
    return;
  }
  Length = (UINTN)*LengthP;
  if (Length > (LOG_BUFFER_SIZE - 16)) {
    Length = (UINTN)(LOG_BUFFER_SIZE - 16);
  }
  Buffer = (UINT8 *)(UINTN)LOG_BUFFER_DATA;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Fs = NULL;
    Root = NULL;
    File = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || (Fs == NULL)) {
      continue;
    }
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || (Root == NULL)) {
      continue;
    }
    if (!IsAllowedLogVolume (Root)) {
      Root->Close (Root);
      continue;
    }
    if (!EFI_ERROR (Root->Open (Root, &File, L"\\woa-log.txt", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
      File->Delete (File);
      File = NULL;
    }
    Status = Root->Open (Root, &File, L"\\woa-log.txt", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
    if (!EFI_ERROR (Status) && (File != NULL)) {
      Status = File->SetPosition (File, 0);
      if (!EFI_ERROR (Status)) {
        Status = File->Write (File, &Length, Buffer);
      }
      if (!EFI_ERROR (Status)) {
        File->Flush (File);
        Wrote = TRUE;
      }
      File->Close (File);
    }
    Root->Close (Root);
    if (Wrote) {
      break;
    }
  }
  FreePool (Handles);
}

EFI_STATUS
EFIAPI
FdtDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  VOID        *Hob;
  VOID        *Fdt;
  UINT8       *Magic;
  EFI_STATUS  Status;

  Hob = GetFirstGuidHob (&gFdtHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) != sizeof (UINT64))) {
    DEBUG ((DEBUG_ERROR, "FdtDxe: no FDT HOB found\n"));
    FlushCheckpointLog ();
    return EFI_NOT_FOUND;
  }

  Fdt   = (VOID *)(UINTN)*(UINT64 *)GET_GUID_HOB_DATA (Hob);
  Magic = (UINT8 *)Fdt;

  //
  // Flat device tree magic 0xd00dfeed, stored big-endian.
  //
  if ((Fdt == NULL) ||
      (Magic[0] != 0xD0) || (Magic[1] != 0x0D) ||
      (Magic[2] != 0xFE) || (Magic[3] != 0xED)) {
    DEBUG ((DEBUG_ERROR, "FdtDxe: invalid device tree @ 0x%p\n", Fdt));
    FlushCheckpointLog ();
    return EFI_NOT_FOUND;
  }

  Status = gBS->InstallConfigurationTable (&gFdtTableGuid, Fdt);
  DEBUG ((DEBUG_ERROR, "CAIHONG CHECKPOINT: FdtDxe installed FDT @ %p status=%r, flushing log\n", Fdt, Status));
  FlushCheckpointLog ();
  return Status;
}
