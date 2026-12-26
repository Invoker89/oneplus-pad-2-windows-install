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

//
// TEMP bring-up: minimal glink-native + pmic_glink/UCSI over SMEM+IPCC,
// ported from the RM9 MuChain reference for caihong (SM8650P).
//
#define CAIHONG_GLINK_IPCC_BASE     0x00406000ULL
#define CAIHONG_GLINK_SMEM_BASE     0x81D00000ULL
#define CAIHONG_GLINK_SMEM_SIZE     0x00200000ULL
#define CAIHONG_GLINK_RING_MASK     0x3FFFU
#define CAIHONG_GLINK_RING_SIZE     0x4000U
#define CAIHONG_GLINK_CH_RTR        0
#define CAIHONG_GLINK_CH_LOGS       1
#define CAIHONG_GLINK_CH_COUNT      2
#define CAIHONG_GLINK_MAX_RINT      16
#define CAIHONG_GLINK_MSG_MAX       1024
#define CAIHONG_GLINK_FEATURE_REUSE 0x00000001U
#define CAIHONG_GLINK_OWNER_UCSI    0x800BU
#define CAIHONG_GLINK_OWNER_ALT    0x800CU

typedef struct {
  CONST CHAR8  *Name;
  UINT16       LocalCid;
  UINT16       RemoteCid;
  BOOLEAN      GotOpenAck;
  BOOLEAN      GotOpen;
  BOOLEAN      IntentsAdvertised;
  UINT32       LocalIntentBase;
  UINT32       LocalIntentCount;
  UINT32       NextLocalIntent;
  UINT32       RemoteCount;
  struct {
    UINT32       Size;
    UINT32       Id;
    BOOLEAN      InUse;
  } Remote[CAIHONG_GLINK_MAX_RINT];
  UINT8        Asm[CAIHONG_GLINK_MSG_MAX];
  UINT32       AsmLen;
  BOOLEAN      AsmOverflow;
  UINT8        Msg[CAIHONG_GLINK_MSG_MAX];
  UINT32       MsgLen;
  UINT32       MsgSeq;
} CAIHONG_GLINK_CHANNEL;

STATIC volatile UINT32  *mCaihongGlinkD;
STATIC volatile UINT8   *mCaihongGlinkTx;
STATIC volatile UINT8   *mCaihongGlinkRx;
STATIC UINT32            mCaihongGlinkRxPos;
STATIC UINT32            mCaihongGlinkFeatures = CAIHONG_GLINK_FEATURE_REUSE;
STATIC UINT32            mCaihongGlinkNegFeatures;
STATIC BOOLEAN           mCaihongGlinkVersionAck;
STATIC CAIHONG_GLINK_CHANNEL mCaihongGlinkCh[CAIHONG_GLINK_CH_COUNT];

STATIC UINT8   mCaihongUcsiRx[64];
STATIC UINT32  mCaihongUcsiRxLen;
STATIC UINT32  mCaihongUcsiReadSeq;
STATIC UINT32  mCaihongUcsiReadRet;
STATIC UINT32  mCaihongUcsiWriteAckSeq;
STATIC UINT32  mCaihongUcsiWriteRet;
STATIC UINT32  mCaihongUcsiNotifySeq;
STATIC UINT32  mCaihongGlinkRxLogs;

STATIC UINT32
CaihongAsciiLen (
  IN CONST CHAR8  *S
  )
{
  UINT32  N = 0;
  while ((S != NULL) && (S[N] != 0)) {
    N++;
  }
  return N;
}

STATIC BOOLEAN
CaihongAsciiEq (
  IN CONST CHAR8  *A,
  IN CONST CHAR8  *B
  )
{
  UINT32  I;
  if ((A == NULL) || (B == NULL)) {
    return FALSE;
  }
  for (I = 0; ; I++) {
    if (A[I] != B[I]) {
      return FALSE;
    }
    if (A[I] == 0) {
      return TRUE;
    }
  }
}

STATIC UINT8 *
CaihongSmemItem (
  IN UINT16   Host1,
  IN UINT16   Item,
  OUT UINT32  *OutSize
  )
{
  UINT64  B = CAIHONG_GLINK_SMEM_BASE;
  UINT64  Sz = CAIHONG_GLINK_SMEM_SIZE;
  UINT8   *Pt = (UINT8 *)(UINTN)(B + Sz - 4096);
  UINT32  I, N = *(volatile UINT32 *)(Pt + 8);

  for (I = 0; (I < N) && (I < 32); I++) {
    UINT8   *E = Pt + 32 + 48 * I;
    UINT32  Off = *(volatile UINT32 *)(E + 0);
    UINT32  Size = *(volatile UINT32 *)(E + 4);
    UINT16  H0 = *(volatile UINT16 *)(E + 12);
    UINT16  H1 = *(volatile UINT16 *)(E + 14);
    if ((Off != 0) && (Size != 0) && (H0 == 0) && (H1 == Host1)) {
      UINT8   *H = (UINT8 *)(UINTN)(B + Off);
      UINT32  Free = *(volatile UINT32 *)(H + 8);
      UINT8   *Ent = H + 32;
      while (Ent < H + Free) {
        UINT16  Canary = *(volatile UINT16 *)Ent;
        UINT16  It = *(volatile UINT16 *)(Ent + 2);
        UINT32  ESize = *(volatile UINT32 *)(Ent + 4);
        UINT16  PadHdr = *(volatile UINT16 *)(Ent + 10);
        if (Canary != 0xA5A5) {
          break;
        }
        if (It == Item) {
          if (OutSize != NULL) {
            *OutSize = ESize;
          }
          return Ent + 16 + PadHdr;
        }
        Ent += 16 + PadHdr + ESize;
      }
    }
  }
  return NULL;
}

STATIC BOOLEAN
CaihongSmemAllocPrivate (
  IN  UINT16  Host1,
  IN  UINT16  Item,
  IN  UINT32  Size
  )
{
  UINT64  B = CAIHONG_GLINK_SMEM_BASE;
  UINT64  Sz = CAIHONG_GLINK_SMEM_SIZE;
  UINT8   *Pt = (UINT8 *)(UINTN)(B + Sz - 4096);
  UINT32  I, N = *(volatile UINT32 *)(Pt + 8);

  for (I = 0; (I < N) && (I < 32); I++) {
    UINT8   *E = Pt + 32 + 48 * I;
    UINT32  Off = *(volatile UINT32 *)(E + 0);
    UINT32  PartSize = *(volatile UINT32 *)(E + 4);
    UINT16  H0 = *(volatile UINT16 *)(E + 12);
    UINT16  H1 = *(volatile UINT16 *)(E + 14);
    UINT32  Cacheline = *(volatile UINT32 *)(E + 16);
    UINT8   *H;
    UINT32  Magic, HdrSize, FreeUnc, CachedOff, CacheEnd, Aligned;
    UINT8   *Ent;
    UINT32  EntOff;

    if ((Off == 0) || (PartSize == 0) || (H0 != 0) || (H1 != Host1)) {
      continue;
    }
    H = (UINT8 *)(UINTN)(B + Off);
    Magic = *(volatile UINT32 *)H;
    HdrSize = *(volatile UINT32 *)(H + 8);
    FreeUnc = *(volatile UINT32 *)(H + 12);
    CachedOff = *(volatile UINT32 *)(H + 16);
    DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: SMEM part host0=0 host1=%u off=0x%x size=0x%x cache=%u magic=%08x hdrsize=0x%x free=0x%x cached=0x%x\n",
      Host1, Off, PartSize, Cacheline, Magic, HdrSize, FreeUnc, CachedOff));
    if (Magic != 0x54525024U) { // "$PRT"
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: SMEM partition magic mismatch\n"));
      return FALSE;
    }
    if ((FreeUnc < 32) || (FreeUnc > PartSize)) {
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: SMEM free offset invalid\n"));
      return FALSE;
    }
    Ent = H + 32;
    while ((UINT32)(Ent - H) < FreeUnc) {
      UINT16  Canary = *(volatile UINT16 *)Ent;
      UINT16  It = *(volatile UINT16 *)(Ent + 2);
      UINT32  ESize = *(volatile UINT32 *)(Ent + 4);
      UINT16  PadHdr = *(volatile UINT16 *)(Ent + 10);
      if (Canary != 0xA5A5) {
        DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: SMEM bad canary 0x%x at 0x%x\n", Canary, (UINT32)(Ent - H)));
        return FALSE;
      }
      if (It == Item) {
        return TRUE;
      }
      if (ESize == 0) {
        return FALSE;
      }
      Ent += 16 + PadHdr + ESize;
    }
    if ((UINT32)(Ent - H) != FreeUnc) {
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: SMEM walk end 0x%x != free 0x%x\n", (UINT32)(Ent - H), FreeUnc));
      return FALSE;
    }
    Aligned = (Size + 7) & ~7U;
    CacheEnd = ((CachedOff >= 32) && (CachedOff <= PartSize)) ? CachedOff : PartSize;
    EntOff = (UINT32)(Ent - H);
    if ((EntOff + 16 + Aligned) > CacheEnd) {
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: SMEM no space item=%u off=0x%x end=0x%x cached=0x%x\n", Item, EntOff, EntOff + 16 + Aligned, CacheEnd));
      return FALSE;
    }
    *(volatile UINT16 *)(Ent + 0) = 0xA5A5;
    *(volatile UINT16 *)(Ent + 2) = Item;
    *(volatile UINT32 *)(Ent + 4) = Aligned;
    *(volatile UINT16 *)(Ent + 8) = 0;
    *(volatile UINT16 *)(Ent + 10) = 0;
    *(volatile UINT32 *)(Ent + 12) = 0;
    MemoryFence ();
    *(volatile UINT32 *)(H + 12) = FreeUnc + 16 + Aligned;
    MemoryFence ();
    DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: SMEM allocated item=%u size=0x%x off=0x%x\n", Item, Aligned, EntOff));
    return TRUE;
  }
  return FALSE;
}

STATIC UINT8 *
CaihongSmemItemOrAlloc (
  IN  UINT16  Host1,
  IN  UINT16  Item,
  IN  UINT32  Size,
  OUT UINT32  *OutSize
  )
{
  UINT8  *P;
  UINT32  Sz = 0;

  P = CaihongSmemItem (Host1, Item, &Sz);
  if (P != NULL) {
    if (OutSize != NULL) {
      *OutSize = Sz;
    }
    return P;
  }
  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: SMEM item %u missing, allocating size 0x%x\n", Item, Size));
  if (!CaihongSmemAllocPrivate (Host1, Item, Size)) {
    return NULL;
  }
  P = CaihongSmemItem (Host1, Item, &Sz);
  if ((P != NULL) && (OutSize != NULL)) {
    *OutSize = Sz;
  }
  return P;
}

STATIC UINT8
CaihongGlinkRxByte (
  IN UINT32  Off
  );

STATIC UINT32
CaihongGlinkRxWord (
  IN UINT32  Off
  )
{
  UINT32  V;
  V  = (UINT32)CaihongGlinkRxByte (Off);
  V |= (UINT32)CaihongGlinkRxByte (Off + 1) << 8;
  V |= (UINT32)CaihongGlinkRxByte (Off + 2) << 16;
  V |= (UINT32)CaihongGlinkRxByte (Off + 3) << 24;
  return V;
}

STATIC UINT8
CaihongGlinkRxByte (
  IN UINT32  Off
  )
{
  return *(volatile UINT8 *)(mCaihongGlinkRx + (Off & CAIHONG_GLINK_RING_MASK));
}

STATIC VOID
CaihongGlinkTxBytes (
  IN CONST UINT8  *Buf,
  IN UINT32       Len
  )
{
  UINT32  Head = mCaihongGlinkD[1] & CAIHONG_GLINK_RING_MASK;
  UINT32  Padded = (Len + 7) & ~7U;
  UINT32  I;

  for (I = 0; I < Padded; I += 4) {
    UINT32  W = 0;
    UINT32  J;
    for (J = 0; (J < 4) && ((I + J) < Len); J++) {
      W |= ((UINT32)Buf[I + J]) << (8 * J);
    }
    *(volatile UINT32 *)(mCaihongGlinkTx + Head) = W;
    Head = (Head + 4) & CAIHONG_GLINK_RING_MASK;
  }
  MemoryFence ();
  mCaihongGlinkD[1] = Head;
  MemoryFence ();
  MmioWrite32 ((UINTN)(CAIHONG_GLINK_IPCC_BASE + 0x0C), 0x00030000U);
}

STATIC VOID
CaihongGlinkSendHdr (
  IN UINT16  Cmd,
  IN UINT16  Param1,
  IN UINT32  Param2
  )
{
  UINT32  W[2];
  W[0] = (UINT32)Cmd | ((UINT32)Param1 << 16);
  W[1] = Param2;
  CaihongGlinkTxBytes ((CONST UINT8 *)W, sizeof (W));
}

STATIC INTN
CaihongGlinkFindLocal (
  IN UINT32  Cid
  )
{
  UINTN  I;
  for (I = 0; I < CAIHONG_GLINK_CH_COUNT; I++) {
    if (mCaihongGlinkCh[I].LocalCid == Cid) {
      return (INTN)I;
    }
  }
  return -1;
}

STATIC INTN
CaihongGlinkFindRemote (
  IN UINT32  Cid
  )
{
  UINTN  I;
  for (I = 0; I < CAIHONG_GLINK_CH_COUNT; I++) {
    if ((mCaihongGlinkCh[I].RemoteCid != 0xFFFF) && (mCaihongGlinkCh[I].RemoteCid == Cid)) {
      return (INTN)I;
    }
  }
  return -1;
}

STATIC INTN
CaihongGlinkFindByIntent (
  IN UINT32  Iid
  )
{
  UINTN  I;
  for (I = 0; I < CAIHONG_GLINK_CH_COUNT; I++) {
    if ((Iid >= mCaihongGlinkCh[I].LocalIntentBase) &&
        (Iid < mCaihongGlinkCh[I].LocalIntentBase + mCaihongGlinkCh[I].LocalIntentCount)) {
      return (INTN)I;
    }
  }
  return -1;
}

STATIC INTN
CaihongGlinkFindName (
  IN CONST CHAR8  *Name
  )
{
  UINTN  I;
  for (I = 0; I < CAIHONG_GLINK_CH_COUNT; I++) {
    if (CaihongAsciiEq (mCaihongGlinkCh[I].Name, Name)) {
      return (INTN)I;
    }
  }
  return -1;
}

STATIC VOID
CaihongGlinkSendOpen (
  IN UINTN  Ch
  )
{
  UINT8   Buf[96];
  UINT32  NameLen = CaihongAsciiLen (mCaihongGlinkCh[Ch].Name) + 1;
  UINT32  Total = 8 + ((NameLen + 7) & ~7U);

  ZeroMem (Buf, sizeof (Buf));
  *(UINT32 *)(Buf + 0) = 0x00000002U | ((UINT32)mCaihongGlinkCh[Ch].LocalCid << 16);
  *(UINT32 *)(Buf + 4) = NameLen;
  CopyMem (Buf + 8, mCaihongGlinkCh[Ch].Name, NameLen);
  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: OPEN ch=%u lcid=%u name=%a len=%u\n", (UINT32)Ch, (UINT32)mCaihongGlinkCh[Ch].LocalCid, mCaihongGlinkCh[Ch].Name, NameLen));
  CaihongGlinkTxBytes (Buf, Total);
}

STATIC VOID
CaihongGlinkAdvertiseIntent (
  IN UINTN   Ch,
  IN UINT32  Iid,
  IN UINT32  Size
  )
{
  UINT32  W[4];
  W[0] = 0x00000005U | ((UINT32)mCaihongGlinkCh[Ch].LocalCid << 16);
  W[1] = 1;
  W[2] = Size;
  W[3] = Iid;
  CaihongGlinkTxBytes ((CONST UINT8 *)W, sizeof (W));
}

STATIC VOID
CaihongGlinkAdvertiseBase (
  IN UINTN  Ch
  )
{
  UINT32  I;
  if (mCaihongGlinkCh[Ch].IntentsAdvertised) {
    return;
  }
  for (I = 0; I < mCaihongGlinkCh[Ch].LocalIntentCount; I++) {
    CaihongGlinkAdvertiseIntent (Ch, mCaihongGlinkCh[Ch].LocalIntentBase + I, 512);
  }
  mCaihongGlinkCh[Ch].IntentsAdvertised = TRUE;
  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: advertised %u local intents on ch=%u\n", mCaihongGlinkCh[Ch].LocalIntentCount, (UINT32)Ch));
}

STATIC VOID
CaihongGlinkMaybeReady (
  IN UINTN  Ch
  )
{
  if (mCaihongGlinkCh[Ch].GotOpenAck && mCaihongGlinkCh[Ch].GotOpen) {
    CaihongGlinkAdvertiseBase (Ch);
  }
}

STATIC VOID
CaihongGlinkHandleRxMsg (
  IN UINTN        Ch,
  IN CONST UINT8  *Msg,
  IN UINT32       Len
  )
{
  UINT32  Owner, Type, Opcode;

  if (Ch == CAIHONG_GLINK_CH_LOGS) {
    return;
  }
  if (Len < 12) {
    return;
  }
  Owner  = *(CONST UINT32 *)(Msg + 0);
  Type   = *(CONST UINT32 *)(Msg + 4);
  Opcode = *(CONST UINT32 *)(Msg + 8);
  if (mCaihongGlinkRxLogs < 40) {
    mCaihongGlinkRxLogs++;
    DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: RX ch=%u len=%u owner=%x type=%x op=%x\n", (UINT32)Ch, Len, Owner, Type, Opcode));
  }
  if (Owner == CAIHONG_GLINK_OWNER_UCSI) {
    if (Opcode == 0x11) {
      mCaihongUcsiRxLen = (Len > sizeof (mCaihongUcsiRx)) ? sizeof (mCaihongUcsiRx) : Len;
      CopyMem (mCaihongUcsiRx, Msg, mCaihongUcsiRxLen);
      mCaihongUcsiReadRet = (Len >= sizeof (mCaihongUcsiRx)) ? *(CONST UINT32 *)(Msg + 60) : 0xFFFFFFFFU;
      mCaihongUcsiReadSeq++;
    } else if (Opcode == 0x12) {
      mCaihongUcsiWriteRet = (Len >= 16) ? *(CONST UINT32 *)(Msg + 12) : 0xFFFFFFFFU;
      mCaihongUcsiWriteAckSeq++;
    } else if (Opcode == 0x13) {
      mCaihongUcsiNotifySeq++;
    }
  }
}

STATIC VOID
CaihongGlinkPoll (
  VOID
  )
{
  UINT32  Head = mCaihongGlinkD[3] & CAIHONG_GLINK_RING_MASK;

  while (mCaihongGlinkRxPos != Head) {
    UINT32  Avail = (Head - mCaihongGlinkRxPos) & CAIHONG_GLINK_RING_MASK;
    UINT32  W0, W1, Cmd, Param1, Param2, Adv = 8;

    if (Avail < 8) {
      break;
    }
    W0 = CaihongGlinkRxWord (mCaihongGlinkRxPos);
    W1 = CaihongGlinkRxWord (mCaihongGlinkRxPos + 4);
    Cmd = W0 & 0xFFFFU;
    Param1 = W0 >> 16;
    Param2 = W1;

    if (Cmd == 2) { // OPEN
      CHAR8   Name[64];
      UINT32  NameLen = Param2;
      UINT32  I;
      INTN    Ch;
      Adv = 8 + ((Param2 + 7) & ~7U);
      if (Avail < Adv) {
        break;
      }
      ZeroMem (Name, sizeof (Name));
      for (I = 0; (I < NameLen) && (I < sizeof (Name) - 1); I++) {
        Name[I] = (CHAR8)CaihongGlinkRxByte (mCaihongGlinkRxPos + 8 + I);
      }
      Ch = CaihongGlinkFindName (Name);
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: RX OPEN rcid=%u len=%u name=%a ch=%d\n", Param1, NameLen, Name, Ch));
      if (Ch >= 0) {
        mCaihongGlinkCh[Ch].RemoteCid = (UINT16)Param1;
        mCaihongGlinkCh[Ch].GotOpen = TRUE;
        CaihongGlinkSendHdr (4, (UINT16)Param1, 0); // OPEN_ACK echo remote cid
        CaihongGlinkMaybeReady ((UINTN)Ch);
      } else {
        CaihongGlinkSendHdr (4, (UINT16)Param1, 0);
      }
    } else if (Cmd == 4) { // OPEN_ACK
      INTN  Ch = CaihongGlinkFindLocal (Param1);
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: RX OPEN_ACK lcid=%u ch=%d\n", Param1, Ch));
      if (Ch >= 0) {
        mCaihongGlinkCh[Ch].GotOpenAck = TRUE;
        CaihongGlinkMaybeReady ((UINTN)Ch);
      }
    } else if (Cmd == 5) { // INTENT
      UINT32  Count = Param2;
      UINT32  I;
      INTN    Ch;
      Adv = 8 + Count * 8;
      if (Avail < Adv) {
        break;
      }
      Ch = CaihongGlinkFindRemote (Param1);
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: RX INTENT rcid=%u count=%u ch=%d\n", Param1, Count, Ch));
      if (Ch >= 0) {
        CAIHONG_GLINK_CHANNEL  *C = &mCaihongGlinkCh[Ch];
        for (I = 0; I < Count; I++) {
          UINT32  Size = CaihongGlinkRxWord (mCaihongGlinkRxPos + 8 + I * 8);
          UINT32  Iid = CaihongGlinkRxWord (mCaihongGlinkRxPos + 12 + I * 8);
          UINT32  J;
          BOOLEAN Found = FALSE;
          for (J = 0; J < C->RemoteCount; J++) {
            if (C->Remote[J].Id == Iid) {
              C->Remote[J].Size = Size;
              C->Remote[J].InUse = FALSE;
              Found = TRUE;
              break;
            }
          }
          if (!Found && (C->RemoteCount < CAIHONG_GLINK_MAX_RINT)) {
            C->Remote[C->RemoteCount].Size = Size;
            C->Remote[C->RemoteCount].Id = Iid;
            C->Remote[C->RemoteCount].InUse = FALSE;
            C->RemoteCount++;
          }
        }
      }
    } else if ((Cmd == 6) || (Cmd == 14)) { // RX_DONE(_W_REUSE)
      INTN  Ch = CaihongGlinkFindRemote (Param1);
      if (Ch >= 0) {
        CAIHONG_GLINK_CHANNEL  *C = &mCaihongGlinkCh[Ch];
        UINT32  I;
        for (I = 0; I < C->RemoteCount; I++) {
          if (C->Remote[I].Id == Param2) {
            C->Remote[I].InUse = FALSE;
            break;
          }
        }
      }
    } else if (Cmd == 7) { // RX_INTENT_REQ
      INTN  Ch = CaihongGlinkFindRemote (Param1);
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: RX INTENT_REQ rcid=%u size=%u ch=%d\n", Param1, Param2, Ch));
      if (Ch >= 0) {
        UINT32  NewId = mCaihongGlinkCh[Ch].NextLocalIntent++;
        UINT32  Size = (Param2 < 512) ? 512 : Param2;
        CaihongGlinkAdvertiseIntent ((UINTN)Ch, NewId, Size);
        CaihongGlinkSendHdr (8, mCaihongGlinkCh[Ch].LocalCid, 1);
      } else {
        CaihongGlinkSendHdr (8, 0, 0);
      }
    } else if (Cmd == 0) { // VERSION
      mCaihongGlinkNegFeatures = mCaihongGlinkFeatures & Param2;
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: RX VERSION ver=%u features=%x -> ack features=%x\n", Param1, Param2, mCaihongGlinkNegFeatures));
      CaihongGlinkSendHdr (1, 1, mCaihongGlinkNegFeatures);
    } else if (Cmd == 1) { // VERSION_ACK
      mCaihongGlinkVersionAck = TRUE;
      if (Param2 != mCaihongGlinkFeatures) {
        mCaihongGlinkNegFeatures = mCaihongGlinkFeatures & Param2;
        CaihongGlinkSendHdr (0, 1, mCaihongGlinkNegFeatures);
      }
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: RX VERSION_ACK ver=%u features=%x\n", Param1, Param2));
    } else if ((Cmd == 9) || (Cmd == 12)) { // TX_DATA / TX_DATA_CONT
      UINT32  Size, Left, I;
      INTN    Ch;
      if (Avail < 16) {
        break;
      }
      Size = CaihongGlinkRxWord (mCaihongGlinkRxPos + 8);
      Left = CaihongGlinkRxWord (mCaihongGlinkRxPos + 12);
      Adv = 16 + ((Size + 7) & ~7U);
      if (Avail < Adv) {
        break;
      }
      Ch = CaihongGlinkFindRemote (Param1);
      if (Ch < 0) {
        Ch = CaihongGlinkFindByIntent (Param2);
      }
      if (Ch >= 0) {
        CAIHONG_GLINK_CHANNEL  *C = &mCaihongGlinkCh[Ch];
        if (Ch != CAIHONG_GLINK_CH_LOGS) {
          for (I = 0; I < Size; I++) {
            if (C->AsmLen < sizeof (C->Asm)) {
              C->Asm[C->AsmLen++] = CaihongGlinkRxByte (mCaihongGlinkRxPos + 16 + I);
            } else {
              C->AsmOverflow = TRUE;
            }
          }
        }
        if (Left == 0) {
          UINT32  Rd[2];
          UINT32  Len = (Ch == CAIHONG_GLINK_CH_LOGS) ? 0 : C->AsmLen;
          if (Ch != CAIHONG_GLINK_CH_LOGS) {
            if (!C->AsmOverflow) {
              CopyMem (C->Msg, C->Asm, Len);
              C->MsgLen = Len;
              C->MsgSeq++;
            } else {
              C->MsgLen = 0;
            }
          }
          C->AsmLen = 0;
          C->AsmOverflow = FALSE;
          Rd[0] = 0x0000000EU | ((UINT32)C->LocalCid << 16);
          Rd[1] = Param2;
          CaihongGlinkTxBytes ((CONST UINT8 *)Rd, sizeof (Rd));
          if ((Ch != CAIHONG_GLINK_CH_LOGS) && (C->MsgLen >= 12)) {
            CaihongGlinkHandleRxMsg ((UINTN)Ch, C->Msg, C->MsgLen);
          }
        }
      } else {
        DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: RX TX_DATA no channel rcid=%u liid=%u size=%u left=%u\n", Param1, Param2, Size, Left));
      }
    } else if (Cmd == 10) { // TX_DATA_ZERO_COPY
      if (Avail < 24) {
        break;
      }
      Adv = 24;
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: RX ZERO_COPY ignored rcid=%u\n", Param1));
    } else if (Cmd == 13) { // READ_NOTIF
      Adv = 8;
    } else {
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: RX cmd=%u p1=%u p2=%u\n", Cmd, Param1, Param2));
      Adv = 8;
    }

    mCaihongGlinkRxPos = (mCaihongGlinkRxPos + Adv) & CAIHONG_GLINK_RING_MASK;
    mCaihongGlinkD[2] = mCaihongGlinkRxPos;
  }
  mCaihongGlinkD[2] = mCaihongGlinkRxPos;
}

STATIC VOID
CaihongGlinkDrain (
  IN UINT32  Ms
  )
{
  UINT32  I;
  for (I = 0; I < Ms * 10; I++) {
    CaihongGlinkPoll ();
    gBS->Stall (100);
  }
}

STATIC BOOLEAN
CaihongGlinkSendData (
  IN UINTN        Ch,
  IN CONST VOID   *Data,
  IN UINT32       Len
  )
{
  CAIHONG_GLINK_CHANNEL  *C = &mCaihongGlinkCh[Ch];
  UINT32                 T, I, Pick = 0xFFFFFFFFU;
  UINT8                  Buf[CAIHONG_GLINK_MSG_MAX + 32];

  if (Len > CAIHONG_GLINK_MSG_MAX) {
    return FALSE;
  }
  for (T = 0; T < 2000; T++) {
    CaihongGlinkPoll ();
    Pick = 0xFFFFFFFFU;
    for (I = 0; I < C->RemoteCount; I++) {
      if (!C->Remote[I].InUse && (C->Remote[I].Size >= Len)) {
        if ((Pick == 0xFFFFFFFFU) || (C->Remote[I].Size < C->Remote[Pick].Size)) {
          Pick = I;
        }
      }
    }
    if (Pick != 0xFFFFFFFFU) {
      break;
    }
    gBS->Stall (1000);
  }
  if (Pick == 0xFFFFFFFFU) {
    DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: no remote intent ch=%u len=%u rcount=%u\n", (UINT32)Ch, Len, C->RemoteCount));
    return FALSE;
  }
  C->Remote[Pick].InUse = TRUE;
  ZeroMem (Buf, sizeof (Buf));
  *(UINT32 *)(Buf + 0) = 0x00000009U | ((UINT32)C->LocalCid << 16);
  *(UINT32 *)(Buf + 4) = C->Remote[Pick].Id;
  *(UINT32 *)(Buf + 8) = Len;
  *(UINT32 *)(Buf + 12) = 0;
  CopyMem (Buf + 16, Data, Len);
  CaihongGlinkTxBytes (Buf, 16 + Len);
  return TRUE;
}

STATIC BOOLEAN
CaihongGlinkInit (
  VOID
  )
{
  UINT32  SzD = 0, SzTx = 0, SzRx = 0;
  UINT32  T, I;
  UINTN   Ch;

  ZeroMem (mCaihongGlinkCh, sizeof (mCaihongGlinkCh));
  mCaihongGlinkD = (volatile UINT32 *)CaihongSmemItemOrAlloc (2, 478, 32, &SzD);
  mCaihongGlinkTx = (volatile UINT8 *)CaihongSmemItemOrAlloc (2, 479, CAIHONG_GLINK_RING_SIZE, &SzTx);
  mCaihongGlinkRx = (volatile UINT8 *)CaihongSmemItemOrAlloc (2, 480, CAIHONG_GLINK_RING_SIZE, &SzRx);
  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: SMEM D=%p sz=0x%x Tx=%p sz=0x%x Rx=%p sz=0x%x\n",
    (VOID *)mCaihongGlinkD, SzD, (VOID *)mCaihongGlinkTx, SzTx, (VOID *)mCaihongGlinkRx, SzRx));
  CaihongFlushLog ();
  if ((mCaihongGlinkD == NULL) || (mCaihongGlinkTx == NULL) || (mCaihongGlinkRx == NULL) ||
      (SzD < 16) || (SzTx < CAIHONG_GLINK_RING_SIZE) || (SzRx < CAIHONG_GLINK_RING_SIZE)) {
    DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: SMEM items invalid\n"));
    return FALSE;
  }
  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: desc=%08x %08x %08x %08x\n", mCaihongGlinkD[0], mCaihongGlinkD[1], mCaihongGlinkD[2], mCaihongGlinkD[3]));
  mCaihongGlinkRxPos = mCaihongGlinkD[2] & CAIHONG_GLINK_RING_MASK;

  mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].Name = "PMIC_RTR_ADSP_APPS";
  mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].LocalCid = 8;
  mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].RemoteCid = 0xFFFF;
  mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].LocalIntentBase = 1;
  mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].LocalIntentCount = 6;
  mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].NextLocalIntent = 7;

  mCaihongGlinkCh[CAIHONG_GLINK_CH_LOGS].Name = "PMIC_LOGS_ADSP_APPS";
  mCaihongGlinkCh[CAIHONG_GLINK_CH_LOGS].LocalCid = 9;
  mCaihongGlinkCh[CAIHONG_GLINK_CH_LOGS].RemoteCid = 0xFFFF;
  mCaihongGlinkCh[CAIHONG_GLINK_CH_LOGS].LocalIntentBase = 0x21;
  mCaihongGlinkCh[CAIHONG_GLINK_CH_LOGS].LocalIntentCount = 2;
  mCaihongGlinkCh[CAIHONG_GLINK_CH_LOGS].NextLocalIntent = 0x23;

  mCaihongGlinkFeatures = CAIHONG_GLINK_FEATURE_REUSE;
  mCaihongGlinkNegFeatures = mCaihongGlinkFeatures;
  mCaihongGlinkVersionAck = FALSE;
  mCaihongUcsiReadSeq = 0;
  mCaihongUcsiWriteAckSeq = 0;
  mCaihongUcsiNotifySeq = 0;
  mCaihongUcsiReadRet = 0xFFFFFFFFU;
  mCaihongUcsiWriteRet = 0xFFFFFFFFU;
  mCaihongGlinkRxLogs = 0;

  CaihongGlinkSendHdr (0, 1, mCaihongGlinkFeatures); // VERSION
  for (Ch = 0; Ch < CAIHONG_GLINK_CH_COUNT; Ch++) {
    CaihongGlinkSendOpen (Ch);
  }
  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: version+open sent\n"));
  CaihongFlushLog ();

  for (T = 0; T < 5000; T++) {
    CaihongGlinkPoll ();
    if ((mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].GotOpenAck) &&
        (mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].GotOpen) &&
        (mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].IntentsAdvertised) &&
        (mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].RemoteCount > 0)) {
      break;
    }
    gBS->Stall (1000);
  }
  for (I = 0; I < CAIHONG_GLINK_CH_COUNT; I++) {
    DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: ch%u state ack=%u open=%u rcid=%u adv=%u rint=%u\n",
      I, (UINT32)mCaihongGlinkCh[I].GotOpenAck, (UINT32)mCaihongGlinkCh[I].GotOpen,
      (UINT32)mCaihongGlinkCh[I].RemoteCid, (UINT32)mCaihongGlinkCh[I].IntentsAdvertised,
      mCaihongGlinkCh[I].RemoteCount));
  }
  CaihongFlushLog ();
  if (!mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].GotOpenAck ||
      !mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].GotOpen ||
      (mCaihongGlinkCh[CAIHONG_GLINK_CH_RTR].RemoteCount == 0)) {
    DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: init FAILED\n"));
    return FALSE;
  }
  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: init OK\n"));
  return TRUE;
}

STATIC BOOLEAN
CaihongUcsiRead (
  OUT UINT8   *Out48,
  OUT UINT32  *OutCci
  )
{
  UINT32  Start = mCaihongUcsiReadSeq;
  UINT32  Rq[3];
  UINT32  T;

  Rq[0] = CAIHONG_GLINK_OWNER_UCSI;
  Rq[1] = 1;
  Rq[2] = 0x11;
  if (!CaihongGlinkSendData (CAIHONG_GLINK_CH_RTR, Rq, sizeof (Rq))) {
    return FALSE;
  }
  for (T = 0; T < 1200; T++) {
    CaihongGlinkPoll ();
    if (mCaihongUcsiReadSeq != Start) {
      CopyMem (Out48, mCaihongUcsiRx + 12, 48);
      if (OutCci != NULL) {
        *OutCci = *(UINT32 *)(Out48 + 4);
      }
      return TRUE;
    }
    gBS->Stall (1000);
  }
  return FALSE;
}

STATIC BOOLEAN
CaihongUcsiWriteRaw (
  IN  UINT64  Control,
  OUT UINT32  *OutRet
  )
{
  UINT8   Buf[64];
  UINT32  Start = mCaihongUcsiWriteAckSeq;
  UINT32  T;

  ZeroMem (Buf, sizeof (Buf));
  *(UINT32 *)(Buf + 0) = CAIHONG_GLINK_OWNER_UCSI;
  *(UINT32 *)(Buf + 4) = 1;
  *(UINT32 *)(Buf + 8) = 0x12;
  CopyMem (Buf + 20, &Control, 8);
  if (!CaihongGlinkSendData (CAIHONG_GLINK_CH_RTR, Buf, sizeof (Buf))) {
    return FALSE;
  }
  for (T = 0; T < 1500; T++) {
    CaihongGlinkPoll ();
    if (mCaihongUcsiWriteAckSeq != Start) {
      if (OutRet != NULL) {
        *OutRet = mCaihongUcsiWriteRet;
      }
      return (mCaihongUcsiWriteRet == 0);
    }
    gBS->Stall (1000);
  }
  return FALSE;
}

STATIC UINT32
CaihongUcsiCmd (
  IN CONST CHAR8  *Tag,
  IN UINT64       Control,
  OUT UINT8       *Out48
  )
{
  UINT8   B[48];
  UINT32  T, Cci = 0, Ret = 0xFFFFFFFFU;
  BOOLEAN Got = FALSE;

  ZeroMem (B, sizeof (B));
  if (!CaihongUcsiWriteRaw (Control, &Ret)) {
    DEBUG ((DEBUG_ERROR, "CAIHONG UCSI %a: write failed ret=%x\n", Tag, Ret));
    return 0xFFFFFFFFU;
  }
  for (T = 0; T < 30; T++) {
    gBS->Stall (100000);
    if (!CaihongUcsiRead (B, &Cci)) {
      continue;
    }
    Got = TRUE;
    if ((Cci & 0xC8000000U) != 0) {
      break;
    }
  }
  DEBUG ((DEBUG_ERROR, "CAIHONG UCSI %a: got=%u cci=%08x ver=%04x in=%08x %08x %08x %08x out=%08x\n",
    Tag, (UINT32)Got, Cci, *(UINT16 *)(B + 0), *(UINT32 *)(B + 16), *(UINT32 *)(B + 20),
    *(UINT32 *)(B + 24), *(UINT32 *)(B + 28), *(UINT32 *)(B + 32)));
  if (!Got) {
    return 0xFFFFFFFFU;
  }
  if (Out48 != NULL) {
    CopyMem (Out48, B, 48);
  }
  if ((Cci & 0x80000000U) != 0) {
    UINT32  AckRet = 0;
    (VOID)CaihongUcsiWriteRaw (0x04ULL | (1ULL << 17), &AckRet);
    gBS->Stall (200000);
    (VOID)CaihongUcsiRead (B, NULL);
  }
  return Cci;
}

STATIC UINT32
CaihongUcsiConnStatus (
  OUT UINT32  *W0,
  OUT UINT32  *W1
  )
{
  UINT8   B[48];
  UINT32  Cci = CaihongUcsiCmd ("conn-status", 0x12ULL | (1ULL << 16), B);
  *W0 = *(UINT32 *)(B + 16);
  *W1 = *(UINT32 *)(B + 20);
  return Cci;
}

STATIC VOID
CaihongMiniGlinkHost (
  VOID
  )
{
  UINT8   B[48];
  UINT32  T, W0 = 0xFFFFFFFFU, W1 = 0xFFFFFFFFU, L0 = 0xFFFFFFFFU, L1 = 0xFFFFFFFFU, Cci;
  UINT32  Pan[4];
  BOOLEAN Gone = FALSE, Attached = FALSE;

  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: host setup start\n"));
  CaihongFlushLog ();
  if (!CaihongGlinkInit ()) {
    CaihongFlushLog ();
    return;
  }

  Pan[0] = CAIHONG_GLINK_OWNER_ALT;
  Pan[1] = 1;
  Pan[2] = 0x15;
  Pan[3] = 1;
  (VOID)CaihongGlinkSendData (CAIHONG_GLINK_CH_RTR, Pan, sizeof (Pan));
  gBS->Stall (200000);
  (VOID)CaihongUcsiRead (B, NULL);
  (VOID)CaihongUcsiCmd ("ppm-reset", 0x01, B);
  (VOID)CaihongUcsiCmd ("notif-en", 0x05ULL | (0x8001ULL << 16), B);
  (VOID)CaihongUcsiCmd ("get-cap", 0x06, B);
  (VOID)CaihongUcsiCmd ("conn1-status", 0x12ULL | (1ULL << 16), B);
  (VOID)CaihongUcsiCmd ("conn2-status", 0x12ULL | (2ULL << 16), B);
  CaihongFlushLog ();

  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: waiting for PC cable detach\n"));
  CaihongFlushLog ();
  for (T = 0; T < 120; T++) {
    Cci = CaihongUcsiConnStatus (&W0, &W1);
    if ((W0 != L0) || (W1 != L1)) {
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: t=%u cci=%08x st=%08x %08x conn=%u pwr=%u op=%u\n",
        T, Cci, W0, W1, (W0 >> 19) & 1, (W0 >> 20) & 1, (W0 >> 16) & 7));
      L0 = W0;
      L1 = W1;
    }
    if ((Cci != 0xFFFFFFFFU) && (((W0 >> 19) & 1) == 0)) {
      Gone = TRUE;
      break;
    }
    CaihongGlinkDrain (500);
  }
  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: cable gone=%u -> SET_CCOM Rp / SET_PDR source / SET_UOR DFP\n", (UINT32)Gone));
  CaihongFlushLog ();
  (VOID)CaihongUcsiCmd ("ccom-rp", 0x08ULL | (1ULL << 16) | (1ULL << 23), B);
  (VOID)CaihongUcsiCmd ("pdr-source", 0x0BULL | (1ULL << 16) | (1ULL << 23), B);
  (VOID)CaihongUcsiCmd ("uor-dfp", 0x09ULL | (1ULL << 16) | (1ULL << 23), B);
  CaihongFlushLog ();

  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: waiting for device attach\n"));
  L0 = 0xFFFFFFFFU;
  L1 = 0xFFFFFFFFU;
  for (T = 0; T < 120; T++) {
    Cci = CaihongUcsiConnStatus (&W0, &W1);
    if ((W0 != L0) || (W1 != L1)) {
      DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: t=%u cci=%08x st=%08x %08x conn=%u pwr=%u op=%u\n",
        T, Cci, W0, W1, (W0 >> 19) & 1, (W0 >> 20) & 1, (W0 >> 16) & 7));
      L0 = W0;
      L1 = W1;
    }
    if ((Cci != 0xFFFFFFFFU) && (((W0 >> 19) & 1) != 0) && (((W0 >> 20) & 1) != 0)) {
      Attached = TRUE;
      break;
    }
    CaihongGlinkDrain (500);
  }
  DEBUG ((DEBUG_ERROR, "CAIHONG MINIGLINK: attached=%u end st=%08x %08x\n", (UINT32)Attached, W0, W1));
  CaihongFlushLog ();
  CaihongGlinkDrain (500);
}


STATIC BOOLEAN
CaihongImageContainsAscii (
  IN EFI_LOADED_IMAGE_PROTOCOL  *Img,
  IN CONST CHAR8                *Needle,
  IN UINTN                      NeedleLen
  )
{
  UINT8   *Base;
  UINTN   Size, I;

  if ((Img == NULL) || (Img->ImageBase == NULL) || (Img->ImageSize < NeedleLen)) {
    return FALSE;
  }
  Base = (UINT8 *)Img->ImageBase;
  Size = (UINTN)Img->ImageSize;
  for (I = 0; I + NeedleLen <= Size; I++) {
    if ((Base[I] == (UINT8)Needle[0]) &&
        (CompareMem (Base + I, Needle, NeedleLen) == 0)) {
      return TRUE;
    }
  }
  return FALSE;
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
        {
          BOOLEAN  ScanMatch = CaihongImageContainsAscii (Img, "ChargerLibTarget_GetBatteryCellType", sizeof ("ChargerLibTarget_GetBatteryCellType") - 1);
          if (((Path != NULL) &&
               ((StrStr (Path, L"4BCE7F36-428E-4393-99E3-7E0844404DBA") != NULL) ||
                (StrStr (Path, L"4bce7f36-428e-4393-99e3-7e0844404dba") != NULL) ||
                (StrStr (Path, L"QcomChargerDxeLA") != NULL))) || ScanMatch) {
          UINT8       *Base = (UINT8 *)Img->ImageBase;
          VOID        *SetOsFn = Base + 0x10a88;
          VOID        *MountFn = Base + 0xaa64;
          EFI_STATUS  St1 = EFI_NOT_READY, St2 = EFI_NOT_READY;
          DEBUG ((DEBUG_ERROR, "CAIHONG CHGFW: base=%p path=%s scan=%u\n", Base, Path != NULL ? Path : L"<scan>", (UINT32)ScanMatch));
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
                CaihongMiniGlinkHost ();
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
