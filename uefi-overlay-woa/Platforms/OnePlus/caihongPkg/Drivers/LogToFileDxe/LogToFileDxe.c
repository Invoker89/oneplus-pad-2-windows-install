/** @file
  LogToFileDxe - flush the frame-buffer debug log buffer to \woa-log.txt on
  any writable SimpleFileSystem volume (the FAT ESP on the internal UFS).

  The FrameBufferSerialPortLib mirror writes DEBUG output into the fixed
  Log_Buffer region (0xA7605000, 32 KiB).  This driver polls all SimpleFS
  handles every 2 seconds (plus on ReadyToBoot / ExitBootServices) and writes
  the captured text to \woa-log.txt.  It intentionally does not depend on
  SimpleFileSystem in its depex so it can start before storage is up.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/DebugLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/BaseLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiLib.h>

#include <Protocol/SimpleFileSystem.h>
#include <Guid/EventGroup.h>
#include <Guid/FileSystemInfo.h>

#define LOG_BUFFER_BASE  0xA7605000ULL
#define LOG_BUFFER_SIZE  0x8000ULL
#define LOG_BUFFER_DATA  (LOG_BUFFER_BASE + 16)
#define LOG_MAGIC        0x474F4C4246ULL

STATIC CHAR16  mLogPath[] = L"\\woa-log.txt";
STATIC BOOLEAN mAnnounced = FALSE;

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
    // ONLY the internal caihong ESP and the external SSD ESP may be written.
    // NEVER modem/bluetooth/mdtp/logfs (they share the same SimpleFS stack).
    Ok = (StrCmp (Info->VolumeLabel, L"PAD2ESP") == 0) ||
         (StrCmp (Info->VolumeLabel, L"ESP") == 0);
  }
  FreePool (Info);
  return Ok;
}

STATIC
EFI_STATUS
FlushLogToFile (
  VOID
  )
{
  volatile UINT64 *Magic    = (volatile UINT64 *)(UINTN)LOG_BUFFER_BASE;
  volatile UINT64 *LengthP  = (volatile UINT64 *)(UINTN)(LOG_BUFFER_BASE + 8);
  UINTN           Length;
  UINT8           *Buffer;
  EFI_STATUS      Status;
  EFI_HANDLE      *Handles = NULL;
  UINTN           HandleCount = 0;
  BOOLEAN         Wrote = FALSE;
  UINTN           Index;

  if (*Magic != LOG_MAGIC) {
    return EFI_NOT_READY;
  }

  Length = (UINTN)*LengthP;
  if (Length == 0) {
    return EFI_NOT_READY;
  }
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
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs   = NULL;
    EFI_FILE_PROTOCOL                *Root = NULL;
    EFI_FILE_PROTOCOL                *File = NULL;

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

    // Remove an older log so a shorter new snapshot leaves no stale tail.
    if (!EFI_ERROR (Root->Open (Root, &File, mLogPath, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
      File->Delete (File);
      File = NULL;
    }

    Status = Root->Open (Root, &File, mLogPath, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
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

  if (Wrote) {
    if (!mAnnounced) {
      mAnnounced = TRUE;
      DEBUG ((DEBUG_ERROR, "LogToFileDxe: log flushed to \\woa-log.txt\n"));
    }
    return EFI_SUCCESS;
  }
  return EFI_NOT_FOUND;
}

STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  FlushLogToFile ();
}

STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  FlushLogToFile ();
}

STATIC
VOID
EFIAPI
OnTimerTick (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  FlushLogToFile ();
}

EFI_STATUS
EFIAPI
LogToFileDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_EVENT   ReadyToBootEvent = NULL;
  EFI_EVENT   ExitBootServicesEvent = NULL;
  EFI_EVENT   TimerEvent = NULL;
  EFI_STATUS  Status;

  FlushLogToFile ();

  EfiCreateEventReadyToBootEx (
    TPL_CALLBACK,
    OnReadyToBoot,
    NULL,
    &ReadyToBootEvent
    );

  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_CALLBACK,
         OnExitBootServices,
         NULL,
         &gEfiEventExitBootServicesGuid,
         &ExitBootServicesEvent
         );

  // TEMP debug: 1 Hz flush at TPL_APPLICATION to locate the GLinkDxe/FdtDxe hang.
  Status = gBS->CreateEvent (
                   EVT_TIMER | EVT_NOTIFY_SIGNAL,
                   TPL_APPLICATION,
                   OnTimerTick,
                   NULL,
                   &TimerEvent
                   );
  if (!EFI_ERROR (Status) && (TimerEvent != NULL)) {
    gBS->SetTimer (TimerEvent, TimerPeriodic, 1000000);
  }

  // TEMP debug: give storage time to enumerate, then flush before later drivers
  // (ClockDxe etc) can crash the system.
  gBS->Stall (4000000);
  FlushLogToFile ();

  return EFI_SUCCESS;
}
