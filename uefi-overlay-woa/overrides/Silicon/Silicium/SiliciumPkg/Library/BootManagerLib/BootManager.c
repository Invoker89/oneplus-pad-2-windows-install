/**
  Copyright (C) DuoWoA authors. All rights reserved.
  Copyright (C) Microsoft Corporation. All rights reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/PcdLib.h>
#include <Library/DebugLib.h>
#include <Library/AcpiTableUpdateLib.h>
#include <Library/DeviceBootManagerLib.h>
#include <Library/PlatformBootManagerLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/SecureBootHandlerLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/MsBootOptionsLib.h>
#include <Library/BootGraphicsLib.h>
#include <Library/BootGraphics.h>
#include <Library/PrintLib.h>
#include <Library/DevicePathLib.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/DriverBinding.h>
#include <Protocol/PciIo.h>
#include <Protocol/Usb2HostController.h>
#include <Protocol/UsbIo.h>
#include <Guid/FileSystemInfo.h>

#include <Configuration/BootDevices.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/IoLib.h>
#include <Library/PrintLib.h>

//
// TEMP diagnostic: issue one raw SMC call without any retry loop.
// Args[0] = x0 (function id), Args[1..5] = x1..x5.
//
STATIC
VOID
CaihongSmcProbe (
  IN UINT64  *Args,
  OUT UINT64 *Out
  )
{
  register UINT64  X0 __asm__ ("x0") = Args[0];
  register UINT64  X1 __asm__ ("x1") = Args[1];
  register UINT64  X2 __asm__ ("x2") = Args[2];
  register UINT64  X3 __asm__ ("x3") = Args[3];
  register UINT64  X4 __asm__ ("x4") = Args[4];
  register UINT64  X5 __asm__ ("x5") = Args[5];
  UINT64           *Dst = Out;

  __asm__ volatile (
    "smc #0"
    : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3), "+r" (X4), "+r" (X5)
    :
    : "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory"
    );

  Dst[0] = X0;
  Dst[1] = X1;
  Dst[2] = X2;
  Dst[3] = X3;
  Dst[4] = X4;
  Dst[5] = X5;
}

STATIC
UINT64
CaihongGetDaif (
  VOID
  )
{
  UINT64  V;

  __asm__ volatile ("mrs %0, daif" : "=r" (V));
  return V;
}

STATIC
VOID
CaihongSetDaif (
  IN UINT64  V
  )
{
  __asm__ volatile ("msr daif, %0" : : "r" (V) : "memory");
}

STATIC
VOID
CaihongUnmaskIrq (
  VOID
  )
{
  __asm__ volatile ("msr daifclr, #2\nisb" : : : "memory");
}

STATIC
VOID
CaihongLogIrqState (
  IN CONST CHAR8  *Tag
  )
{
  DEBUG ((
    DEBUG_ERROR,
    "CAIHONG IRQ %a: daif=%lx GICD[pending 0..3]=%08x %08x %08x %08x GICR[pending0..1]=%08x %08x\n",
    Tag,
    CaihongGetDaif (),
    MmioRead32 (0x17100200),
    MmioRead32 (0x17100204),
    MmioRead32 (0x17100208),
    MmioRead32 (0x1710020C),
    MmioRead32 (0x17150200),
    MmioRead32 (0x17150204)
    ));
}

//
// Stop dead on a forbidden UFS access (hardware doorbell write guard).
// Defined before Pad2UfsHc.h, which calls it.
//
STATIC
VOID
Pad2Stop (
  IN CHAR16      *Stage,
  IN EFI_STATUS  Status
  )
{
  CHAR16 Buffer[192];

  UnicodeSPrint (
    Buffer,
    sizeof (Buffer),
    L"\r\nPAD2 UFS GUARD STOP: %s failed: %r\r\n",
    Stage,
    Status
    );
  if (gST != NULL && gST->ConOut != NULL) {
    gST->ConOut->OutputString (gST->ConOut, Buffer);
  }
  DEBUG ((DEBUG_ERROR, "PAD2 UFS GUARD STOP: %s (%r)\n", Stage, Status));
  CpuDeadLoop ();
}

#include "Pad2UfsHc.h"

#include <Protocol/SimpleFileSystem.h>

//
// Write a small marker file directly through SimpleFileSystem (works in
// RELEASE builds where DEBUG output is compiled out).  Tries every volume.
//
STATIC
BOOLEAN
CaihongIsAllowedLogVolume (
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
CaihongWriteMarker (
  IN CHAR16  *Name,
  IN CHAR16  *Text
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles = NULL;
  UINTN                            HandleCount = 0;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;
  UINTN                            Len;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }
  for (Index = 0; Index < HandleCount; Index++) {
    Fs = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || (Fs == NULL)) {
      continue;
    }
    Root = NULL;
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || (Root == NULL)) {
      continue;
    }
    if (!CaihongIsAllowedLogVolume (Root)) {
      Root->Close (Root);
      continue;
    }
    File = NULL;
    if (!EFI_ERROR (Root->Open (Root, &File, Name, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0)) && (File != NULL)) {
      Len = StrLen (Text) * sizeof (CHAR16);
      File->SetPosition (File, 0);
      File->Write (File, &Len, Text);
      File->Flush (File);
      File->Close (File);
    }
    Root->Close (Root);
  }
  if (Handles != NULL) {
    FreePool (Handles);
  }
}

//
// Synchronously flush the frame-buffer debug log buffer to \woa-log.txt on
// every SimpleFileSystem volume (internal ESP debug build + external SSD).
// Called at BDS entry (no timer, no TPL_CALLBACK re-entrancy).
//
#define CAIHONG_LOG_BUFFER_BASE  0xA7605000ULL
#define CAIHONG_LOG_BUFFER_SIZE  0x8000ULL
#define CAIHONG_LOG_BUFFER_DATA  (CAIHONG_LOG_BUFFER_BASE + 16)
#define CAIHONG_LOG_MAGIC        0x474F4C4246ULL

STATIC
VOID
CaihongFlushLog (
  VOID
  )
{
  volatile UINT64                  *Magic   = (volatile UINT64 *)(UINTN)CAIHONG_LOG_BUFFER_BASE;
  volatile UINT64                  *LengthP = (volatile UINT64 *)(UINTN)(CAIHONG_LOG_BUFFER_BASE + 8);
  UINTN                            Length;
  UINT8                            *Buffer;
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles = NULL;
  UINTN                            HandleCount = 0;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;

  if (*Magic != CAIHONG_LOG_MAGIC) {
    return;
  }
  Length = (UINTN)*LengthP;
  if (Length == 0) {
    return;
  }
  if (Length > (CAIHONG_LOG_BUFFER_SIZE - 16)) {
    Length = (UINTN)(CAIHONG_LOG_BUFFER_SIZE - 16);
  }
  Buffer = (UINT8 *)(UINTN)CAIHONG_LOG_BUFFER_DATA;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }
  for (Index = 0; Index < HandleCount; Index++) {
    Fs = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || (Fs == NULL)) {
      continue;
    }
    Root = NULL;
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || (Root == NULL)) {
      continue;
    }
    if (!CaihongIsAllowedLogVolume (Root)) {
      Root->Close (Root);
      continue;
    }
    File = NULL;
    if (!EFI_ERROR (Root->Open (Root, &File, L"\\woa-log.txt", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0)) && (File != NULL)) {
      UINTN WriteLen = Length;
      File->SetPosition (File, 0);
      File->Write (File, &WriteLen, Buffer);
      File->Flush (File);
      File->Close (File);
    }
    Root->Close (Root);
  }
  if (Handles != NULL) {
    FreePool (Handles);
  }
}

STATIC EFI_STATUS  mCaihongUfsStatus = EFI_NOT_STARTED;
STATIC UINT32      mCaihongUfsGdsc   = 0;
STATIC UINT32      mCaihongUfsAhb    = 0;
STATIC UINT32      mCaihongUfsHce    = 0;
STATIC UINT32      mCaihongUfsHcs    = 0;

STATIC
VOID
CaihongPrint (
  IN CHAR16  *Text
  )
{
  if ((gST != NULL) && (gST->ConOut != NULL)) {
    gST->ConOut->OutputString (gST->ConOut, Text);
  }
}

#include "BootManager.h"

//
// Global Variables
//
STATIC UINTN XPos = 0;
STATIC UINTN YPos = 0;

//
// BDS Combo Message
//
STATIC CONST CHAR8 *ComboMessage = "[Volume Up] Boot Manager";

VOID
EFIAPI
PlatformBootManagerBeforeConsole ()
{
  DEBUG ((DEBUG_ERROR, "CAIHONG_BDS: BeforeConsole enter\n"));
  CaihongFlushLog ();
  CaihongWriteMarker (L"\\woa-stage.txt", L"STAGE 1: BeforeConsole entry\r\n");

  // TEMP debug: shortened stall (was 20 s)
  if (gST != NULL && gST->ConOut != NULL) {
    gST->ConOut->OutputString (gST->ConOut, L"\r\nCAIHONG BDS REACHED - pausing 20s for photo...\r\n");
  }
  gBS->Stall (2000000);
  CaihongWriteMarker (L"\\woa-stage.txt", L"STAGE 2: after stall\r\n");

  //
  // Bring up the caihong UFS host controller here, at BDS stage, exactly like
  // the proven pad2-os Shelf does (all other DXE drivers are already loaded).
  //
  {
    STATIC BOOLEAN UfsProbed = FALSE;

    if (!UfsProbed) {
      EFI_HANDLE  UfsHandle = NULL;
      EFI_STATUS  UfsStatus;
      CHAR16      Msg[128];

      UfsProbed = TRUE;
      mCaihongUfsGdsc = MmioRead32 (0x00177004U);
      mCaihongUfsAhb  = MmioRead32 (0x00177024U);
      mCaihongUfsHce  = MmioRead32 (0x01D84034U);
      mCaihongUfsHcs  = MmioRead32 (0x01D84030U);
      // TEMP: UFS is started early by Pad2UfsDxe before ClockDxe (debug logging)
      (VOID)&Pad2UfsHcStart;
      UfsStatus = EFI_SUCCESS;
      mCaihongUfsStatus = UfsStatus;
      DEBUG ((DEBUG_ERROR, "CAIHONG_BDS: UFS probe -> %r handle=%p\n", UfsStatus, UfsHandle));
      UnicodeSPrint (Msg, sizeof (Msg), L"CAIHONG UFS probe: %r handle=%p\r\n", UfsStatus, UfsHandle);
      CaihongPrint (Msg);
      CaihongWriteMarker (L"\\woa-ufs.txt", Msg);
      CaihongWriteMarker (L"\\woa-stage.txt", L"STAGE 3: after UFS probe marker\r\n");
    }
  }

  // Signal End Of DXE
  EfiEventGroupSignal (&gEfiEndOfDxeEventGroupGuid);

  // Dispatch Deferred Images
  EfiBootManagerDispatchDeferredImages ();

  // Register Boot Options
  MsBootOptionsLibRegisterDefaultBootOptions ();

  // Register Console Variables
  EfiBootManagerUpdateConsoleVariable (ConIn,  (EFI_DEVICE_PATH_PROTOCOL *)&KeypadDevicePath,  NULL);
  EfiBootManagerUpdateConsoleVariable (ConOut, (EFI_DEVICE_PATH_PROTOCOL *)&DisplayDevicePath, NULL);
  EfiBootManagerUpdateConsoleVariable (ErrOut, (EFI_DEVICE_PATH_PROTOCOL *)&DisplayDevicePath, NULL);

  CaihongWriteMarker (L"\\woa-stage.txt", L"STAGE 4: before DeviceBeforeConsole\r\n");
  // Execute Secondary Before Console
  DeviceBootManagerBeforeConsole (NULL, NULL);
  CaihongWriteMarker (L"\\woa-stage.txt", L"STAGE 5: after DeviceBeforeConsole\r\n");
}

VOID
PostGopSetup (OUT EFI_GRAPHICS_OUTPUT_PROTOCOL **GopProtocol)
{
  EFI_STATUS                    Status;
  EFI_GRAPHICS_OUTPUT_PROTOCOL *LocalGopProtocol;

  // Verify Parameters
  if (GopProtocol == NULL) {
    return;
  }

  // Locate GOP Protocol
  Status = gBS->HandleProtocol (gST->ConsoleOutHandle, &gEfiGraphicsOutputProtocolGuid, (VOID *)&LocalGopProtocol);
  if (EFI_ERROR (Status) && Status != EFI_UNSUPPORTED) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Locate GOP Protocol from Handle! Status = %r\n", __FUNCTION__, Status));
    return;
  }

  // Check Status
  if (Status == EFI_UNSUPPORTED) {
    // Locate GOP Protocol
    Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID *)&LocalGopProtocol);
    if (EFI_ERROR (Status)) {
      DEBUG ((EFI_D_ERROR, "%a: Failed to Locate GOP Protocol! Status = %r\n", __FUNCTION__, Status));
      return;
    }

    // Install GOP Protocol
    Status = gBS->InstallProtocolInterface (&gST->ConsoleOutHandle, &gEfiGraphicsOutputProtocolGuid, EFI_NATIVE_INTERFACE, LocalGopProtocol);
    if (EFI_ERROR (Status)) {
      DEBUG ((EFI_D_ERROR, "%a: Failed to Install GOP Protocol onto \"ConsoleOutHandle\"! Status = %r\n", __FUNCTION__, Status));
    }
  }

  // Pass GOP Protocol
  *GopProtocol = LocalGopProtocol;
}

VOID
EFIAPI
PlatformBootManagerAfterConsole ()
{
  EFI_STATUS                    Status      = EFI_SUCCESS;
  EFI_GRAPHICS_OUTPUT_PROTOCOL *GopProtocol = NULL;

  (VOID)Status;

  DEBUG ((DEBUG_ERROR, "CAIHONG_BDS: AfterConsole enter\n"));
  CaihongFlushLog ();
  {
    EFI_HANDLE  *ImgHandles = NULL;
    UINTN       ImgCount = 0;
    EFI_STATUS  ImgSt = gBS->LocateHandleBuffer (ByProtocol, &gEfiLoadedImageProtocolGuid, NULL, &ImgCount, &ImgHandles);
    DEBUG ((DEBUG_ERROR, "CAIHONG CHGFW: img locate=%r n=%d\n", ImgSt, (UINT32)ImgCount));
    if (!EFI_ERROR (ImgSt) && (ImgHandles != NULL)) {
      for (UINTN Ii = 0; Ii < ImgCount; Ii++) {
        EFI_LOADED_IMAGE_PROTOCOL  *Img = NULL;
        CHAR16                     *Path = NULL;
        if (!EFI_ERROR (gBS->HandleProtocol (ImgHandles[Ii], &gEfiLoadedImageProtocolGuid, (VOID **)&Img)) && (Img != NULL) && (Img->FilePath != NULL)) {
          Path = ConvertDevicePathToText (Img->FilePath, TRUE, FALSE);
        }
        if ((Path != NULL) && ((StrStr (Path, L"4BCE7F36-428E-4393-99E3-7E0844404DBA") != NULL) || (StrStr (Path, L"4bce7f36-428e-4393-99e3-7e0844404dba") != NULL) || (StrStr (Path, L"QcomChargerDxeLA") != NULL))) {
          UINT8       *Base = (UINT8 *)Img->ImageBase;
          VOID        *SetOsFn = Base + 0x10a88;
          VOID        *MountFn = Base + 0xaa64;
          EFI_STATUS  St1 = EFI_NOT_READY, St2 = EFI_NOT_READY;
          DEBUG ((DEBUG_ERROR, "CAIHONG CHGFW: base=%p path=%s\n", Base, Path));
          CaihongFlushLog ();
          St1 = ((EFI_STATUS (*)(UINT32))SetOsFn)(0);
          DEBUG ((DEBUG_ERROR, "CAIHONG CHGFW: SetOS(0) -> %r\n", St1));
          CaihongFlushLog ();
          St2 = ((EFI_STATUS (*)(CHAR16 *))MountFn)(L"modem_a");
          DEBUG ((DEBUG_ERROR, "CAIHONG CHGFW: MountFatPartition(modem_a) -> %r\n", St2));
          CaihongFlushLog ();
          if (!EFI_ERROR (St2)) {
            EFI_GUID    PilGuid = { 0x1f4f1da3, 0x4d8d, 0x4894, { 0xba, 0x2a, 0x13, 0xd3, 0x20, 0x7f, 0x97, 0x39 } };
            VOID        *PilProto = NULL;
            EFI_STATUS  PilLoc = gBS->LocateProtocol (&PilGuid, NULL, &PilProto);
            DEBUG ((DEBUG_ERROR, "CAIHONG CHGFW: PIL locate=%r proto=%p\n", PilLoc, PilProto));
            CaihongFlushLog ();
            if (!EFI_ERROR (PilLoc) && (PilProto != NULL)) {
              VOID        *PilLoad = *(VOID **)((UINT8 *)PilProto + 8);
              EFI_STATUS  PilSt = EFI_NOT_READY;
              BOOLEAN     ManualTried = FALSE;
              UINT8       *PilBase = NULL;
              for (UINTN Pi = 0; Pi < ImgCount; Pi++) {
                EFI_LOADED_IMAGE_PROTOCOL  *PImg = NULL;
                if (!EFI_ERROR (gBS->HandleProtocol (ImgHandles[Pi], &gEfiLoadedImageProtocolGuid, (VOID **)&PImg)) && (PImg != NULL)) {
                  if (((UINT8 *)PilProto >= (UINT8 *)PImg->ImageBase) && ((UINT8 *)PilProto < (UINT8 *)PImg->ImageBase + PImg->ImageSize)) {
                    PilBase = (UINT8 *)PImg->ImageBase;
                    break;
                  }
                }
              }
              DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: base=%p proto=%p\n", PilBase, PilProto));
              CaihongFlushLog ();
              if (PilBase != NULL) {
                VOID    *DtbCtx = ((VOID *(*)(CHAR16 *))(PilBase + 0x4294))(L"FULL_ADSP_DTB");
                VOID    *AdspCtx;
                UINT32  DtbSt = 0xFFFFFFFF;
                DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: Find DTB ctx=%p\n", DtbCtx));
                CaihongFlushLog ();
                if (DtbCtx != NULL) {
                  DtbSt = ((UINT32 (*)(VOID *))(PilBase + 0x1880))(DtbCtx);
                  DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: Load DTB status=%x\n", DtbSt));
                  CaihongFlushLog ();
                }
                AdspCtx = ((VOID *(*)(CHAR16 *))(PilBase + 0x4294))(L"FULL_ADSP");
                DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: Find ADSP ctx=%p\n", AdspCtx));
                CaihongFlushLog ();
                if ((AdspCtx != NULL) && (DtbSt == 0)) {
                  VOID    *Inst = NULL;
                  UINT32  St;
                  UINT32  CallOffs[5] = { 0x08, 0x10, 0x18, 0x20, 0x28 };
                  ManualTried = TRUE;
                  St = ((UINT32 (*)(VOID *, VOID **))(PilBase + 0x4038))(AdspCtx, &Inst);
                  DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: Create ADSP inst status=%x inst=%p\n", St, Inst));
                  CaihongFlushLog ();
                  if ((St == 0) && (Inst != NULL)) {
                    VOID    *Cfg  = *(VOID **)Inst;
                    VOID    *Priv = *((VOID **)Inst + 1);
                    UINT32  Type = *(UINT32 *)((UINT8 *)Cfg + 8);
                    UINT8   *Vt  = NULL;
                    if (Type == 1) {
                      Vt = PilBase + 0x13150;
                    } else if (Type == 3) {
                      Vt = PilBase + 0x13108;
                    } else if (Type == 2) {
                      Vt = PilBase + 0x130c0;
                    }
                    DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: Cfg=%p Priv=%p Type=%u Vt=%p\n", Cfg, Priv, Type, Vt));
                    CaihongFlushLog ();
                    St = ((UINT32 (*)(CHAR16 *))(PilBase + 0x4fe0))(L"FULL_ADSP");
                    DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: InitFull ADSP status=%x\n", St));
                    CaihongFlushLog ();
                    if ((St == 0) && (Vt != NULL)) {
                      for (UINTN Si = 0; Si < 5; Si++) {
                        VOID    *Fn = *(VOID **)(Vt + CallOffs[Si]);
                        UINT32  StepSt;
                        DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: Call +%x fn=%p\n", CallOffs[Si], Fn));
                        CaihongFlushLog ();
                        if (Fn == NULL) {
                          St = 0;
                          continue;
                        }
                        StepSt = ((UINT32 (*)(VOID *))Fn)(Inst);
                        DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: Call +%x status=%x\n", CallOffs[Si], StepSt));
                        CaihongFlushLog ();
                        St = StepSt;
                        if (St != 0) {
                          break;
                        }
                      }
                    }
                    if ((St == 0) && (Vt != NULL)) {
                      EFI_GUID    ProxyGuid = { 0x36fe27e1, 0x33e9, 0x45ad, { 0x98, 0xda, 0xc8, 0x84, 0x38, 0xca, 0x88, 0x16 } };
                      VOID        *Proxy = NULL;
                      EFI_STATUS  ProxyLoc;
                      VOID        *EvFn = NULL;
                      UINT32      EvSt = 0;
                      UINT32      Subsys = 0;
                      UINT64      Pa = 0;
                      UINT64      Sz = 0;
                      UINT64      ScmSt = 0;
                      DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage proxy locate begin\n"));
                      CaihongFlushLog ();
                      ProxyLoc = gBS->LocateProtocol (&ProxyGuid, NULL, &Proxy);
                      DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage proxy locate=%r iface=%p\n", ProxyLoc, Proxy));
                      CaihongFlushLog ();
                      if (!EFI_ERROR (ProxyLoc) && (Proxy != NULL)) {
                        EvFn = *(VOID **)((UINT8 *)Proxy + 8);
                        DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage proxy ev1 enter fn=%p\n", EvFn));
                        CaihongFlushLog ();
                        if (EvFn != NULL) {
                          EvSt = ((UINT32 (*)(UINT32, VOID *))EvFn)(1, NULL);
                        }
                        DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage proxy ev1 status=%x\n", EvSt));
                        CaihongFlushLog ();
                        if (EvSt != 0) {
                          St = 7;
                        }
                      }
                      if (St == 0) {
                        Subsys = *(UINT32 *)((UINT8 *)Cfg + 0xec);
                        if (Priv != NULL) {
                          Pa = *(UINT64 *)Priv;
                          Sz = *(UINT64 *)((UINT8 *)Priv + 8);
                        }
                        UINT64      SmcArgs[6];
                        UINT64      SmcOut[6];
                        UINT64      DaifOrig;
                        UINT64      UnlockSt = 0;
                        UINT8       UnlockFlag;
                        UINTN       Attempt;
                        DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage SCM begin subsys=%u pa=%lx sz=%lx\n", Subsys, Pa, Sz));
                        CaihongFlushLog ();
                        ((VOID (*)(UINT64, UINT64))(PilBase + 0x8cac))(Pa, Sz);
                        DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage cache flush done\n"));
                        CaihongFlushLog ();
                        DaifOrig = CaihongGetDaif ();
                        CaihongLogIrqState ("pre");
                        CaihongFlushLog ();
                        SmcArgs[0] = 0x42000205ULL;
                        SmcArgs[1] = 1;
                        SmcArgs[2] = Subsys;
                        SmcArgs[3] = 0;
                        SmcArgs[4] = 0;
                        SmcArgs[5] = 0;
                        DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage raw SMC enter\n"));
                        CaihongFlushLog ();
                        CaihongSmcProbe (SmcArgs, SmcOut);
                        DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage raw SMC x0=%lx x1=%lx x2=%lx x3=%lx\n", SmcOut[0], SmcOut[1], SmcOut[2], SmcOut[3]));
                        CaihongFlushLog ();
                        ScmSt = SmcOut[0];
                        if (ScmSt == 1) {
                          for (Attempt = 0; (Attempt < 3) && (ScmSt == 1); Attempt++) {
                            CaihongUnmaskIrq ();
                            gBS->Stall (100000);
                            DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage resume %u after unmask/stall\n", (UINT32)Attempt));
                            CaihongLogIrqState ("resume");
                            CaihongFlushLog ();
                            SmcArgs[0] = 1;
                            SmcArgs[1] = 1;
                            SmcArgs[2] = Subsys;
                            SmcArgs[3] = 0;
                            SmcArgs[4] = 0;
                            SmcArgs[5] = 0;
                            CaihongSmcProbe (SmcArgs, SmcOut);
                            DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage resume %u x0=%lx x1=%lx x2=%lx x3=%lx\n", (UINT32)Attempt, SmcOut[0], SmcOut[1], SmcOut[2], SmcOut[3]));
                            CaihongFlushLog ();
                            ScmSt = SmcOut[0];
                          }
                        }
                        CaihongSetDaif (DaifOrig);
                        if ((ScmSt != 0) && (ScmSt != 0xFFFFFFFFFFFFFFF3ULL)) {
                          St = 7;
                        } else if (ScmSt != 0) {
                          DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage auth status=%lx treated as ALREADY_DONE\n", ScmSt));
                          CaihongFlushLog ();
                        }
                        if (St == 0) {
                          UnlockFlag = *(UINT8 *)((UINT8 *)Cfg + 0x101);
                          DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage unlock flag=%u\n", UnlockFlag));
                          CaihongFlushLog ();
                          if (UnlockFlag != 0) {
                            DaifOrig = CaihongGetDaif ();
                            SmcArgs[0] = 0x42000206ULL;
                            SmcArgs[1] = 1;
                            SmcArgs[2] = Subsys;
                            SmcArgs[3] = 0;
                            SmcArgs[4] = 0;
                            SmcArgs[5] = 0;
                            DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage unlock raw SMC enter\n"));
                            CaihongFlushLog ();
                            CaihongSmcProbe (SmcArgs, SmcOut);
                            DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage unlock raw SMC x0=%lx x1=%lx x2=%lx x3=%lx\n", SmcOut[0], SmcOut[1], SmcOut[2], SmcOut[3]));
                            CaihongFlushLog ();
                            UnlockSt = SmcOut[0];
                            if (UnlockSt == 1) {
                              for (Attempt = 0; (Attempt < 3) && (UnlockSt == 1); Attempt++) {
                                CaihongUnmaskIrq ();
                                gBS->Stall (100000);
                                DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage unlock resume %u after unmask/stall\n", (UINT32)Attempt));
                                CaihongLogIrqState ("unlock");
                                CaihongFlushLog ();
                                SmcArgs[0] = 1;
                                SmcArgs[1] = 1;
                                SmcArgs[2] = Subsys;
                                SmcArgs[3] = 0;
                                SmcArgs[4] = 0;
                                SmcArgs[5] = 0;
                                CaihongSmcProbe (SmcArgs, SmcOut);
                                DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage unlock resume %u x0=%lx x1=%lx x2=%lx x3=%lx\n", (UINT32)Attempt, SmcOut[0], SmcOut[1], SmcOut[2], SmcOut[3]));
                                CaihongFlushLog ();
                                UnlockSt = SmcOut[0];
                              }
                            }
                            CaihongSetDaif (DaifOrig);
                            DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage unlock final x0=%lx\n", UnlockSt));
                            CaihongFlushLog ();
                            if ((UnlockSt != 0) && (UnlockSt != 0xFFFFFFFFFFFFFFF3ULL)) {
                              St = 7;
                            }
                            *(UINT8 *)((UINT8 *)Cfg + 0x101) = 0;
                          }
                        }
                      }
                      if (St == 0) {
                        if (EvFn != NULL) {
                          EvSt = ((UINT32 (*)(UINT32, VOID *))EvFn)(2, NULL);
                          DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage proxy ev2 status=%x\n", EvSt));
                          CaihongFlushLog ();
                          if (EvSt != 0) {
                            St = 7;
                          }
                        }
                      }
                      if (St == 0) {
                        VOID    *PostFn = *(VOID **)(Vt + 0x38);
                        UINT32  PostSt = 0;
                        DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage PostLoad enter fn=%p\n", PostFn));
                        CaihongFlushLog ();
                        if (PostFn != NULL) {
                          PostSt = ((UINT32 (*)(VOID *))PostFn)(Inst);
                        }
                        DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: AuthStage PostLoad status=%x\n", PostSt));
                        CaihongFlushLog ();
                        St = PostSt;
                      }
                    }
                    if (St == 0) {
                      if (Priv != NULL) {
                        *(UINT32 *)((UINT8 *)Priv + 0x2c) = 1;
                      }
                      PilSt = EFI_SUCCESS;
                      DEBUG ((DEBUG_ERROR, "CAIHONG PILSTAGE: manual ADSP OK\n"));
                      CaihongFlushLog ();
                    } else {
                      PilSt = EFI_DEVICE_ERROR;
                    }
                  }
                }
              }
              if ((PilLoad != NULL) && !ManualTried) {
                PilSt = ((EFI_STATUS (*)(CHAR16 *))PilLoad)(L"FULL_ADSP");
              }
              DEBUG ((DEBUG_ERROR, "CAIHONG CHGFW: PIL FULL_ADSP -> %r\n", PilSt));
              CaihongFlushLog ();
              if (!EFI_ERROR (PilSt)) {
                EFI_GUID    PmicGuid = { 0x7429eb07, 0xf2e3, 0x4a6b, { 0xaa, 0x96, 0xc9, 0x09, 0xcd, 0x95, 0x6e, 0xf7 } };
                VOID        *Pmic = NULL;
                EFI_STATUS  PmicLoc;
                gBS->Stall (3000000);
                DEBUG ((DEBUG_ERROR, "CAIHONG CHGFW: stall after PIL done\n"));
                CaihongFlushLog ();
                PmicLoc = gBS->LocateProtocol (&PmicGuid, NULL, &Pmic);
                DEBUG ((DEBUG_ERROR, "CAIHONG GLINK: locate=%r iface=%p\n", PmicLoc, Pmic));
                CaihongFlushLog ();
                if (!EFI_ERROR (PmicLoc) && (Pmic != NULL)) {
                  UINT64  Rev = *(UINT64 *)Pmic;
                  UINTN   ConnectOff = 0;
                  UINTN   StatusOff  = 0;
                  VOID    *ConnectFn = NULL;
                  VOID    *StatusFn  = NULL;
                  UINTN   Cr = MAX_UINTN;
                  if (Rev >= 0x00010007ULL) {
                    ConnectOff = 0x40;
                    StatusOff  = 0x48;
                  } else if (Rev == 0x00010001ULL) {
                    ConnectOff = 0x30;
                    StatusOff  = 0x38;
                  }
                  DEBUG ((DEBUG_ERROR, "CAIHONG GLINK: rev=%lx connectOff=%x statusOff=%x\n", Rev, (UINT32)ConnectOff, (UINT32)StatusOff));
                  CaihongFlushLog ();
                  if (ConnectOff != 0) {
                    ConnectFn = *(VOID **)((UINT8 *)Pmic + ConnectOff);
                  }
                  if (StatusOff != 0) {
                    StatusFn = *(VOID **)((UINT8 *)Pmic + StatusOff);
                  }
                  if (ConnectFn != NULL) {
                    DEBUG ((DEBUG_ERROR, "CAIHONG GLINK: Connect enter fn=%p\n", ConnectFn));
                    CaihongFlushLog ();
                    Cr = ((UINTN (*)(VOID))ConnectFn)();
                    DEBUG ((DEBUG_ERROR, "CAIHONG GLINK: Connect -> %lx\n", Cr));
                    CaihongFlushLog ();
                  }
                  if (StatusFn != NULL) {
                    for (UINTN Gi = 0; Gi < 20; Gi++) {
                      UINT8   Open = 0xEE;
                      UINTN   Sr;
                      gBS->Stall (1000000);
                      Sr = ((UINTN (*)(UINT8 *))StatusFn)(&Open);
                      DEBUG ((DEBUG_ERROR, "CAIHONG GLINK: status %u -> %lx open=%u\n", (UINT32)Gi, Sr, Open));
                      CaihongFlushLog ();
                      if ((Sr == 0) && (Open == 1)) {
                        break;
                      }
                    }
                  }
                }
              }
            }
          }
        }
        if (Path != NULL) {
          FreePool (Path);
        }
      }
      FreePool (ImgHandles);
    }
  }
  {
    EFI_GUID    UsbCfgGuid = { 0xe722b03f, 0xb250, 0x42ce, { 0x8e, 0xbd, 0x5b, 0xd5, 0x18, 0x12, 0xd0, 0x37 } };
    EFI_HANDLE  *UsbCfgHandles = NULL;
    UINTN       UsbCfgCount = 0;
    EFI_STATUS  UsbCfgStatus = gBS->LocateHandleBuffer (ByProtocol, &UsbCfgGuid, NULL, &UsbCfgCount, &UsbCfgHandles);
    DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: locate=%r count=%d\n", UsbCfgStatus, (UINT32)UsbCfgCount));
    if (!EFI_ERROR (UsbCfgStatus) && (UsbCfgHandles != NULL)) {
      for (UINTN Ui = 0; Ui < UsbCfgCount; Ui++) {
        VOID        *Proto = NULL;
        EFI_STATUS  Ps = gBS->HandleProtocol (UsbCfgHandles[Ui], &UsbCfgGuid, &Proto);
        if (!EFI_ERROR (Ps) && (Proto != NULL)) {
          UINT32  *W = (UINT32 *)Proto;
          DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: proto=%p w[0x80..0x9c]=%08x %08x %08x %08x %08x %08x %08x %08x\n",
            Proto, W[0x80 / 4], W[0x84 / 4], W[0x88 / 4], W[0x8c / 4], W[0x90 / 4], W[0x94 / 4], W[0x98 / 4], W[0x9c / 4]));
          // TEMP experiment: XhciPciEmulation Supported() requires field +0x8c == 1
          DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: forcing w[0x8c] from %08x to 00000001\n", W[0x8c / 4]));
          {
            UINT32     CoreArg = W[0x88 / 4];
            VOID       *CfgFnPtr = *(VOID **)((UINT8 *)Proto + 0x10);
            EFI_STATUS CfgStatus = EFI_NOT_READY;
            W[0x8c / 4] = 1;
            if (CfgFnPtr != NULL) {
              CfgStatus = ((EFI_STATUS (*)(VOID *, UINT32, UINT32))CfgFnPtr)(Proto, 1, CoreArg);
              DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: ConfigUsb(1,%d) -> %r\n", CoreArg, CfgStatus));
              if (EFI_ERROR (CfgStatus)) {
                CfgStatus = ((EFI_STATUS (*)(VOID *, UINT32, UINT32))CfgFnPtr)(Proto, 1, 0);
                DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: ConfigUsb(1,0) -> %r\n", CfgStatus));
                if (!EFI_ERROR (CfgStatus)) {
                  W[0x88 / 4] = 0;
                  DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: set w[0x88]=0 for Xhci Start\n"));
                }
              }
            }
          }
        }
        EFI_STATUS Cs = gBS->ConnectController (UsbCfgHandles[Ui], NULL, NULL, TRUE);
        DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: connect[%d]=%r\n", (UINT32)Ui, Cs));
        if (!EFI_ERROR (Cs)) {
          for (UINTN Pass = 0; Pass < 2; Pass++) {
            EFI_HANDLE  *All = NULL;
            UINTN       AllCount = 0;
            UINTN       Connected = 0;
            if (!EFI_ERROR (gBS->LocateHandleBuffer (AllHandles, NULL, NULL, &AllCount, &All)) && (All != NULL)) {
              for (UINTN Ai = 0; Ai < AllCount; Ai++) {
                if (!EFI_ERROR (gBS->ConnectController (All[Ai], NULL, NULL, TRUE))) {
                  Connected++;
                }
              }
              DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: connect-all pass %d handles=%d connected=%d\n", (UINT32)Pass, (UINT32)AllCount, (UINT32)Connected));
              FreePool (All);
            }
          }
          {
            EFI_HANDLE  *PciHandles = NULL;
            UINTN       PciCount = 0;
            EFI_HANDLE  *UsbHcHandles = NULL;
            UINTN       UsbHcCount = 0;
            EFI_STATUS  PciSt = gBS->LocateHandleBuffer (ByProtocol, &gEfiPciIoProtocolGuid, NULL, &PciCount, &PciHandles);
            EFI_STATUS  HcSt = gBS->LocateHandleBuffer (ByProtocol, &gEfiUsb2HcProtocolGuid, NULL, &UsbHcCount, &UsbHcHandles);
            DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: pciio=%r n=%d usb2hc=%r n=%d\n", PciSt, (UINT32)PciCount, HcSt, (UINT32)UsbHcCount));
            if (UsbHcHandles != NULL) {
              for (UINTN Ui = 0; Ui < UsbHcCount; Ui++) {
                EFI_DEVICE_PATH_PROTOCOL  *Dp = NULL;
                if (!EFI_ERROR (gBS->HandleProtocol (UsbHcHandles[Ui], &gEfiDevicePathProtocolGuid, (VOID **)&Dp)) && (Dp != NULL)) {
                  CHAR16  *DpTxt = ConvertDevicePathToText (Dp, TRUE, FALSE);
                  DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: usb2hc[%d] handle=%p path=%s\n", (UINT32)Ui, UsbHcHandles[Ui], DpTxt != NULL ? DpTxt : L"<null>"));
                  if (DpTxt != NULL) {
                    FreePool (DpTxt);
                  }
                }
              }
            }
            if (!EFI_ERROR (HcSt) && (UsbHcHandles != NULL) && (UsbHcCount > 0)) {
              EFI_USB2_HC_PROTOCOL  *Hc = NULL;
              if (!EFI_ERROR (gBS->HandleProtocol (UsbHcHandles[0], &gEfiUsb2HcProtocolGuid, (VOID **)&Hc)) && (Hc != NULL)) {
                UINT8            MaxSpeed = 0;
                UINT8            Ports = 0;
                UINT8            Is64 = 0;
                EFI_USB_HC_STATE State = 0;
                EFI_STATUS       S1 = Hc->GetCapability (Hc, &MaxSpeed, &Ports, &Is64);
                EFI_STATUS       S2 = Hc->GetState (Hc, &State);
                DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: HC cap=%r max=%d ports=%d 64=%d getstate=%r state=%d\n", S1, MaxSpeed, Ports, Is64, S2, State));
                {
                  EFI_STATUS S3 = Hc->SetState (Hc, EfiUsbHcStateOperational);
                  DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: HC SetState(Operational)=%r\n", S3));
                  if (!EFI_ERROR (S3)) {
                    EFI_STATUS S4 = Hc->GetState (Hc, &State);
                    DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: HC getstate2=%r state=%d\n", S4, State));
                    {
                      EFI_GUID    VbGuid = { 0xe722b03f, 0xb250, 0x42ce, { 0x8e, 0xbd, 0x5b, 0xd5, 0x18, 0x12, 0xd0, 0x37 } };
                      EFI_HANDLE  *VbHandles = NULL;
                      UINTN       VbCount = 0;
                      if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &VbGuid, NULL, &VbCount, &VbHandles)) && (VbHandles != NULL) && (VbCount > 0)) {
                        VOID  *VbProto = NULL;
                        if (!EFI_ERROR (gBS->HandleProtocol (VbHandles[0], &VbGuid, &VbProto)) && (VbProto != NULL)) {
                          VOID        *VbFn = *(VOID **)((UINT8 *)VbProto + 0xa0);
                          VOID        *VbStateFn = *(VOID **)((UINT8 *)VbProto + 0x98);
                          EFI_STATUS  VbSt = EFI_NOT_READY;
                          UINT32      VbState = 0xdeadbeef;
                          EFI_STATUS  VbStateSt = EFI_NOT_READY;
                          if (VbFn != NULL) {
                            VbSt = ((EFI_STATUS (*)(VOID *, UINT32))VbFn)(VbProto, 0);
                          }
                          if (VbStateFn != NULL) {
                            VbStateSt = ((EFI_STATUS (*)(VOID *, UINT32, UINT32 *))VbStateFn)(VbProto, 0, &VbState);
                          }
                          DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: EnableVbus(core=0) fn=%p -> %r getvbus=%r/%08x\n", VbFn, VbSt, VbStateSt, VbState));
                        }
                        FreePool (VbHandles);
                      }
                    }
                    {
                      EFI_GUID    PwrGuid = { 0xe07df17e, 0xe79e, 0x4150, { 0x93, 0x78, 0x50, 0x62, 0x3a, 0x14, 0x99, 0x4a } };
                      EFI_HANDLE  *PwrHandles = NULL;
                      UINTN       PwrCount = 0;
                      if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &PwrGuid, NULL, &PwrCount, &PwrHandles)) && (PwrHandles != NULL) && (PwrCount > 0)) {
                        VOID  *PwrProto = NULL;
                        if (!EFI_ERROR (gBS->HandleProtocol (PwrHandles[0], &PwrGuid, &PwrProto)) && (PwrProto != NULL)) {
                          VOID        *CurFn = *(VOID **)((UINT8 *)PwrProto + 0x48);
                          VOID        *VbFn2 = *(VOID **)((UINT8 *)PwrProto + 0x50);
                          VOID        *VdFn = *(VOID **)((UINT8 *)PwrProto + 0x10);
                          VOID        *SokFn = *(VOID **)((UINT8 *)PwrProto + 0x18);
                          VOID        *TcFn = *(VOID **)((UINT8 *)PwrProto + 0x30);
                          EFI_STATUS  CurSt = EFI_NOT_READY;
                          EFI_STATUS  VbSt2 = EFI_NOT_READY;
                          UINT32      Vd1 = 0xdeadbeef, Vd2 = 0xdeadbeef, Sok1 = 0xdeadbeef, Sok2 = 0xdeadbeef, Tc = 0xdeadbeef;
                          EFI_STATUS  VdSt1 = EFI_NOT_READY, SokSt1 = EFI_NOT_READY, TcSt = EFI_NOT_READY;
                          if (VdFn != NULL) VdSt1 = ((EFI_STATUS (*)(UINT32, UINT32 *))VdFn)(0, &Vd1);
                          if (SokFn != NULL) SokSt1 = ((EFI_STATUS (*)(UINT32, UINT32 *))SokFn)(0, &Sok1);
                          if (TcFn != NULL) TcSt = ((EFI_STATUS (*)(UINT32, UINT32 *))TcFn)(0, &Tc);
                          DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: Pwr pre vd=%r/%08x sok=%r/%08x tc=%r st=%08x\n", VdSt1, Vd1, SokSt1, Sok1, TcSt, Tc));
                          if (CurFn != NULL) {
                            CurSt = ((EFI_STATUS (*)(UINT32, UINT32))CurFn)(0, 1500);
                          }
                          if (VbFn2 != NULL) {
                            VbSt2 = ((EFI_STATUS (*)(UINT32, UINT32))VbFn2)(0, 1);
                          }
                          gBS->Stall (500000);
                          {
                            EFI_STATUS VdSt2 = EFI_NOT_READY, SokSt2 = EFI_NOT_READY;
                            if (VdFn != NULL) VdSt2 = ((EFI_STATUS (*)(UINT32, UINT32 *))VdFn)(0, &Vd2);
                            if (SokFn != NULL) SokSt2 = ((EFI_STATUS (*)(UINT32, UINT32 *))SokFn)(0, &Sok2);
                            DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: UsbPwrCtrl SetSrcMax(1500)=%r SetVbusEn(1)=%r proto=%p post vd=%r/%08x sok=%r/%08x\n", CurSt, VbSt2, PwrProto, VdSt2, Vd2, SokSt2, Sok2));
                          }
                        }
                        FreePool (PwrHandles);
                      } else {
                        DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: UsbPwrCtrl protocol not found\n"));
                      }
                    }
                    gBS->Stall (1000000);
                    for (UINT8 Pi = 0; Pi < Ports && Pi < 4; Pi++) {
                      EFI_USB_PORT_STATUS Pst;
                      EFI_STATUS          S5 = Hc->GetRootHubPortStatus (Hc, Pi, &Pst);
                      DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: HC port[%d] st=%r status=%04x change=%04x raw=%08x\n", Pi, S5, Pst.PortStatus, Pst.PortChangeStatus, MmioRead32 (0x0A600420U + 0x10U * Pi)));
                    }
                    for (UINTN Pass = 0; Pass < 3; Pass++) {
                      EFI_STATUS C = gBS->ConnectController (UsbHcHandles[0], NULL, NULL, TRUE);
                      DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: HC connect-root pass %d -> %r\n", (UINT32)Pass, C));
                      gBS->Stall (300000);
                    }
                    {
                      EFI_HANDLE  *H = NULL;
                      UINTN       N = 0;
                      EFI_STATUS  U = gBS->LocateHandleBuffer (ByProtocol, &gEfiUsbIoProtocolGuid, NULL, &N, &H);
                      DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: after connect UsbIo=%r n=%d\n", U, (UINT32)N));
                      if (H != NULL) {
                        FreePool (H);
                      }
                      H = NULL; N = 0;
                      U = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &N, &H);
                      DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: after connect BlockIo=%r n=%d\n", U, (UINT32)N));
                      if (H != NULL) {
                        FreePool (H);
                      }
                      H = NULL; N = 0;
                      U = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &N, &H);
                      DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: after connect SimpleFS=%r n=%d\n", U, (UINT32)N));
                      if (H != NULL) {
                        FreePool (H);
                      }
                    }
                  }
                }
              }
              {
                EFI_PCI_IO_PROTOCOL  *Pi = NULL;
                UINT32               Bar0 = 0;
                UINT32               PciReg = 0;
                if (!EFI_ERROR (gBS->HandleProtocol (UsbHcHandles[0], &gEfiPciIoProtocolGuid, (VOID **)&Pi)) && (Pi != NULL)) {
                  EFI_STATUS S = Pi->Pci.Read (Pi, EfiPciIoWidthUint32, 0x10, 1, &Bar0);
                  EFI_STATUS S2 = Pi->Mem.Read (Pi, EfiPciIoWidthUint32, 0, 0x20, 1, &PciReg);
                  UINT32     CmdBefore = MmioRead32 (0x0A600020U);
                  UINT32     StsBefore = MmioRead32 (0x0A600024U);
                  DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: pciio BAR0=%08x (rd=%r) mem[0x20]=%08x (rd=%r) before cmd=%08x sts=%08x\n", Bar0, S, PciReg, S2, CmdBefore, StsBefore));
                  MmioWrite32 (0x0A600020U, CmdBefore | 1U);
                  gBS->Stall (200000);
                  DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: direct cmd|RUN -> cmd=%08x sts=%08x dctl=%08x gctl=%08x\n", MmioRead32 (0x0A600020U), MmioRead32 (0x0A600024U), MmioRead32 (0x0A60C704U), MmioRead32 (0x0A60C110U)));
                }
              }
            }
            if (UsbHcHandles != NULL) {
              FreePool (UsbHcHandles);
            }
            if (!EFI_ERROR (PciSt) && (PciHandles != NULL)) {
              EFI_HANDLE  *BindHandles = NULL;
              UINTN       BindCount = 0;
              if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiDriverBindingProtocolGuid, NULL, &BindCount, &BindHandles))) {
                for (UINTN Bi = 0; Bi < BindCount; Bi++) {
                  EFI_DRIVER_BINDING_PROTOCOL  *Db = NULL;
                  EFI_LOADED_IMAGE_PROTOCOL    *Li = NULL;
                  CHAR16                       *Path = NULL;
                  if (EFI_ERROR (gBS->HandleProtocol (BindHandles[Bi], &gEfiDriverBindingProtocolGuid, (VOID **)&Db)) || (Db == NULL)) {
                    continue;
                  }
                  if (!EFI_ERROR (gBS->HandleProtocol (Db->ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Li)) && (Li != NULL) && (Li->FilePath != NULL)) {
                    Path = ConvertDevicePathToText (Li->FilePath, TRUE, FALSE);
                  }
                  DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: bind[%d] drv=%p img=%p ver=%u path=%s\n", (UINT32)Bi, Db, Li != NULL ? Li->ImageBase : NULL, (UINT32)Db->Version, Path != NULL ? Path : L"<null>"));
                  if ((Path != NULL) && ((StrStr (Path, L"hci") != NULL) || (StrStr (Path, L"HCI") != NULL))) {
                    DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: found xHCI binding %p path=%s\n", Db, Path));
                    for (UINTN Pi = 0; Pi < PciCount; Pi++) {
                      EFI_STATUS Ds = Db->Start (Db, PciHandles[Pi], NULL);
                      DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG: xHCI.Start(pci[%d])=%r\n", (UINT32)Pi, Ds));
                    }
                  }
                  if (Path != NULL) {
                    FreePool (Path);
                  }
                }
                FreePool (BindHandles);
              }
              FreePool (PciHandles);
            }
          }
        }
      }
      FreePool (UsbCfgHandles);
    }
  }
  {
    UINT32  UsbBase = 0x0A600000U;
    UINT32  Cap     = MmioRead32 (UsbBase + 0x0000);
    UINT32  Op      = UsbBase + (Cap & 0xFFU);
    DEBUG ((
      DEBUG_ERROR,
      "CAIHONG XHCI: cap=%08x hcs1=%08x hcc=%08x op=%08x cmd=%08x sts=%08x p0=%08x p1=%08x gctl=%08x dcfg=%08x dctl=%08x\n",
      Cap,
      MmioRead32 (UsbBase + 0x0004),
      MmioRead32 (UsbBase + 0x0010),
      Op,
      MmioRead32 (Op + 0x00),
      MmioRead32 (Op + 0x04),
      MmioRead32 (Op + 0x400),
      MmioRead32 (Op + 0x410),
      MmioRead32 (UsbBase + 0xC110),
      MmioRead32 (UsbBase + 0xC700),
      MmioRead32 (UsbBase + 0xC704)
      ));
  }
  CaihongWriteMarker (L"\\woa-stage.txt", L"STAGE 6: AfterConsole enter\r\n");
  Print (L"CAIHONG UFS: st=%r gdsc=%x ahb=%x hce=%x hcs=%x\n", mCaihongUfsStatus, mCaihongUfsGdsc, mCaihongUfsAhb, mCaihongUfsHce, mCaihongUfsHcs);
  {
    EFI_HANDLE  *H = NULL;
    UINTN       N = 0;
    EFI_STATUS  S1 = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &N, &H);
    Print (L"CAIHONG BlockIo: st=%r n=%x\n", S1, (UINT32)N);
    if (H != NULL) { FreePool (H); H = NULL; }
    N = 0;
    S1 = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &N, &H);
    Print (L"CAIHONG SimpleFS: st=%r n=%x\n", S1, (UINT32)N);
    if (H != NULL) { FreePool (H); }
  }
  CaihongWriteMarker (L"\\woa-after.txt", L"CAIHONG BDS reached AfterConsole\r\n");

  // Post Setup GOP
  PostGopSetup (&GopProtocol);

  // Display Boot Logo: disabled in caihong debug builds so the UEFI log stays on screen
  DEBUG ((DEBUG_ERROR, "CAIHONG_BDS: skip boot logo, keeping console text\n"));

  // Register Key Callback
  Status = RegisterKeyCallback ((EFI_DEVICE_PATH_PROTOCOL *)&KeypadDevicePath);
  if (!EFI_ERROR (Status) && GopProtocol != NULL) {
    // Set Screen Resolution
    UINT32 ScreenWidth  = GopProtocol->Mode->Info->HorizontalResolution;
    UINT32 ScreenHeight = GopProtocol->Mode->Info->VerticalResolution;

    // Set Combo Message Position
    XPos = (ScreenWidth - AsciiStrLen (ComboMessage) * EFI_GLYPH_WIDTH) / 2;
    YPos = ScreenHeight * 48 / 50;
  }

  CaihongFlushLog ();
  CaihongWriteMarker (L"\\woa-stage.txt", L"STAGE 7: before DeviceAfterConsole\r\n");

  // Execute Secondary After Console
  DeviceBootManagerAfterConsole ();
  CaihongWriteMarker (L"\\woa-stage.txt", L"STAGE 8: after DeviceAfterConsole\r\n");
}

VOID
EFIAPI
PlatformBootManagerOnDemandConInConnect ()
{
  // Execute Secondary On Demand
  DeviceBootManagerOnDemandConInConnect ();
}

VOID
EFIAPI
PlatformBootManagerProcessBootCompletion (OUT EFI_BOOT_MANAGER_LOAD_OPTION *BootOption)
{
  return;
}

VOID
EFIAPI
PlatformBootManagerPriorityBoot (IN OUT UINT16 **BootNext)
{
  EFI_STATUS                   Status;
  EFI_BOOT_MANAGER_LOAD_OPTION LoadOption;
  BOOLEAN                      BootManagerFlag;

  // Unregister Key Callback
  UnregisterKeyCallback ();

  // Get Boot Manager Flag
  BootManagerFlag = EnterBootManager ();
  if (BootManagerFlag == FALSE) {
    return;
  }

  // Get Boot Manager Load Option
  Status = MsBootOptionsLibGetBootManagerMenu (&LoadOption, NULL);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to get Boot Manager Load Option! Status = %r", __FUNCTION__, Status));
    return;
  }

  // Execute Boot Manager Load Option
  EfiBootManagerBoot           (&LoadOption);
  EfiBootManagerFreeLoadOption (&LoadOption);
}

VOID
EFIAPI
PlatformBootManagerWaitCallback (IN UINT16 TimeoutRemain)
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL Color;

  // Verify Combo Message Position
  if (XPos == 0 && YPos == 0) {
    return;
  }

  // Get Timeout Time
  UINT16 Timeout = PcdGet16 (PcdPlatformBootTimeOut);

  // Check Remaining Timeout
  if (TimeoutRemain == Timeout || TimeoutRemain == 0) {
    // Set Draw Color
    UINT8 DrawColor = (TimeoutRemain == Timeout) ? 0xFF : 0x00;

    // Set GOP Draw Color
    Color.Red = Color.Green = Color.Blue = DrawColor;

    // Print Combo Message
    AsciiPrintXY (XPos, YPos, &Color, NULL, ComboMessage);
  }
}

VOID
EFIAPI
PlatformBootManagerUnableToBoot ()
{
  CaihongWriteMarker (L"\\woa-stage.txt", L"STAGE 9: UnableToBoot entry\r\n");
  // Execute Secondary Unable To Boot
  DeviceBootManagerUnableToBoot ();

  DEBUG ((DEBUG_ERROR, "CAIHONG_BDS: UnableToBoot (no boot option succeeded)\n"));
  CaihongWriteMarker (L"\\woa-unable.txt", L"CAIHONG BDS reached UnableToBoot\r\n");
  Print (L"CAIHONG UFS(final): st=%r gdsc=%x ahb=%x hce=%x hcs=%x\n", mCaihongUfsStatus, mCaihongUfsGdsc, mCaihongUfsAhb, mCaihongUfsHce, mCaihongUfsHcs);
  DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG(final): cmd=%08x sts=%08x p0=%08x p1=%08x\n", MmioRead32 (0x0A600020U), MmioRead32 (0x0A600024U), MmioRead32 (0x0A600420U), MmioRead32 (0x0A600430U)));
  {
    EFI_HANDLE  *H = NULL;
    UINTN       N = 0;
    EFI_STATUS  U = gBS->LocateHandleBuffer (ByProtocol, &gEfiUsbIoProtocolGuid, NULL, &N, &H);
    DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG(final): UsbIo=%r n=%d\n", U, (UINT32)N));
    if (H != NULL) { FreePool (H); }
    H = NULL; N = 0;
    U = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &N, &H);
    DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG(final): BlockIo=%r n=%d\n", U, (UINT32)N));
    if (H != NULL) { FreePool (H); }
    H = NULL; N = 0;
    U = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &N, &H);
    DEBUG ((DEBUG_ERROR, "CAIHONG USBCFG(final): SimpleFS=%r n=%d\n", U, (UINT32)N));
    if (H != NULL) { FreePool (H); }
  }
  Print (L"No Operating System Found! Please make sure that an OS is Installed.\n");
  CaihongFlushLog ();

  // Wait 30s
  gBS->Stall (30000000);

  // Shutdown
  gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);

  // Do Cpu Dead Loop
  CpuDeadLoop ();
}

VOID
EFIAPI
PlatformBootManagerBdsEntry ()
{
  EFI_STATUS Status;

  // Setup Secure Boot
  Status = SetupSecureBoot ();
  ASSERT_EFI_ERROR (Status);

  // Update ACPI Tables
  UpdateAcpiTables ();

  // Execute Secondary BDS Entry
  DeviceBootManagerBdsEntry ();
}
