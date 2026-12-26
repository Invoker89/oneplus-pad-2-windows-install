/** @file
  TEMP debug: preload FULL_ADSP via PIL before GLinkDxe starts.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/FileSystemInfo.h>

#define LOG_BUFFER_BASE  0xA7605000ULL
#define LOG_BUFFER_SIZE  0x8000ULL
#define LOG_BUFFER_DATA  (LOG_BUFFER_BASE + 16)
#define LOG_MAGIC        0x474F4C4246ULL

#define PIL_GUID { 0x1f4f1da3, 0x4d8d, 0x4894, { 0xba, 0x2a, 0x13, 0xd3, 0x20, 0x7f, 0x97, 0x39 } }
#define PROXY_GUID { 0x36fe27e1, 0x33e9, 0x45ad, { 0x98, 0xda, 0xc8, 0x84, 0x38, 0xca, 0x88, 0x16 } }

STATIC
VOID
PreloadFlush (
  VOID
  )
{
  volatile UINT64                  *Magic = (volatile UINT64 *)(UINTN)LOG_BUFFER_BASE;
  volatile UINT64                  *LengthP = (volatile UINT64 *)(UINTN)(LOG_BUFFER_BASE + 8);
  UINTN                            Length;
  UINT8                            *Buffer;
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles = NULL;
  UINTN                            HandleCount = 0;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;
  EFI_FILE_SYSTEM_INFO             *Info;

  if ((*Magic != LOG_MAGIC) || (*LengthP == 0)) {
    return;
  }
  Length = (UINTN)*LengthP;
  if (Length > (LOG_BUFFER_SIZE - 16)) {
    Length = (UINTN)(LOG_BUFFER_SIZE - 16);
  }
  Buffer = (UINT8 *)(UINTN)LOG_BUFFER_DATA;
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return;
  }
  for (Index = 0; Index < HandleCount; Index++) {
    Fs = NULL; Root = NULL; File = NULL; Info = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || (Fs == NULL)) {
      continue;
    }
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || (Root == NULL)) {
      continue;
    }
    {
      UINTN  Size = 0;
      Status = Root->GetInfo (Root, &gEfiFileSystemInfoGuid, &Size, NULL);
      if ((Status == EFI_BUFFER_TOO_SMALL) && (Size != 0)) {
        Info = AllocatePool (Size);
        if (Info != NULL) {
          Status = Root->GetInfo (Root, &gEfiFileSystemInfoGuid, &Size, Info);
          if (!EFI_ERROR (Status) &&
              ((StrCmp (Info->VolumeLabel, L"PAD2ESP") != 0) && (StrCmp (Info->VolumeLabel, L"ESP") != 0))) {
            FreePool (Info);
            Root->Close (Root);
            continue;
          }
          if (Info != NULL) {
            FreePool (Info);
          }
        }
      } else {
        Root->Close (Root);
        continue;
      }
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
      }
      File->Close (File);
    }
    Root->Close (Root);
    break;
  }
  FreePool (Handles);
}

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
  Dst[0] = X0; Dst[1] = X1; Dst[2] = X2; Dst[3] = X3; Dst[4] = X4; Dst[5] = X5;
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
UINT64
CaihongScmCmd (
  IN UINT32  Cmd,
  IN UINT32  Subsys
  )
{
  UINT64  Args[6];
  UINT64  Out[6];
  UINT64  DaifOrig;
  UINTN   Attempt;

  Args[0] = 0x40000000ULL | (UINT64)Cmd;
  Args[1] = 1;
  Args[2] = Subsys;
  Args[3] = 0;
  Args[4] = 0;
  Args[5] = 0;
  DaifOrig = CaihongGetDaif ();
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: SCM cmd=%x subsys=%u enter daif=%lx\n", Cmd, Subsys, DaifOrig));
  PreloadFlush ();
  CaihongSmcProbe (Args, Out);
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: SCM cmd=%x raw x0=%lx x1=%lx x2=%lx x3=%lx\n", Cmd, Out[0], Out[1], Out[2], Out[3]));
  PreloadFlush ();
  for (Attempt = 0; (Attempt < 3) && (Out[0] == 1); Attempt++) {
    __asm__ volatile ("msr daifclr, #2\nisb" : : : "memory");
    gBS->Stall (100000);
    Args[0] = 1;
    Args[1] = 1;
    Args[2] = Subsys;
    Args[3] = 0;
    Args[4] = 0;
    Args[5] = 0;
    DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: SCM cmd=%x resume %u enter\n", Cmd, (UINT32)Attempt));
    PreloadFlush ();
    CaihongSmcProbe (Args, Out);
    DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: SCM cmd=%x resume %u x0=%lx x1=%lx\n", Cmd, (UINT32)Attempt, Out[0], Out[1]));
    PreloadFlush ();
  }
  CaihongSetDaif (DaifOrig);
  return Out[0];
}

EFI_STATUS
EFIAPI
PilPreloadDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_GUID                    PilGuid = PIL_GUID;
  EFI_GUID                    ProxyGuid = PROXY_GUID;
  VOID                        *PilProto = NULL;
  EFI_STATUS                  PilLoc;
  UINT8                       *PilBase = NULL;
  EFI_HANDLE                  *ImgHandles = NULL;
  UINTN                       ImgCount = 0;
  VOID                        *DtbCtx = NULL;
  VOID                        *AdspCtx = NULL;
  VOID                        *Inst = NULL;
  VOID                        *Cfg = NULL;
  VOID                        *Priv = NULL;
  VOID                        *Proxy = NULL;
  EFI_STATUS                  ProxyLoc;
  VOID                        *EvFn = NULL;
  UINT32                      CallOffs[5] = { 0x08, 0x10, 0x18, 0x20, 0x28 };
  UINT32                      DtbSt = 0xFFFFFFFF;
  UINT32                      St = 0xFFFFFFFF;
  UINT32                      StepSt;
  UINT32                      Type = 0;
  UINT32                      Subsys = 1;
  UINT32                      EvSt = 0;
  UINT8                       *Vt = NULL;
  UINT64                      ScmSt = 0;
  UINTN                       Index;
  BOOLEAN                     Ok = FALSE;

  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: start\n"));
  PreloadFlush ();
  PilLoc = gBS->LocateProtocol (&PilGuid, NULL, &PilProto);
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: PIL locate=%r proto=%p\n", PilLoc, PilProto));
  PreloadFlush ();
  if (EFI_ERROR (PilLoc) || (PilProto == NULL)) {
    return EFI_SUCCESS;
  }
  gBS->LocateHandleBuffer (ByProtocol, &gEfiLoadedImageProtocolGuid, NULL, &ImgCount, &ImgHandles);
  for (Index = 0; Index < ImgCount; Index++) {
    EFI_LOADED_IMAGE_PROTOCOL  *PImg = NULL;
    if (!EFI_ERROR (gBS->HandleProtocol (ImgHandles[Index], &gEfiLoadedImageProtocolGuid, (VOID **)&PImg)) && (PImg != NULL)) {
      if (((UINT8 *)PilProto >= (UINT8 *)PImg->ImageBase) &&
          ((UINT8 *)PilProto < (UINT8 *)PImg->ImageBase + PImg->ImageSize)) {
        PilBase = (UINT8 *)PImg->ImageBase;
        break;
      }
    }
  }
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: PilBase=%p\n", PilBase));
  PreloadFlush ();
  if (PilBase == NULL) {
    return EFI_SUCCESS;
  }

  DtbCtx = ((VOID *(*)(CHAR16 *))(PilBase + 0x4294))(L"FULL_ADSP_DTB");
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: DTB ctx=%p\n", DtbCtx));
  PreloadFlush ();
  if (DtbCtx != NULL) {
    DtbSt = ((UINT32 (*)(VOID *))(PilBase + 0x1880))(DtbCtx);
    DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: DTB load status=%x\n", DtbSt));
    PreloadFlush ();
  }
  AdspCtx = ((VOID *(*)(CHAR16 *))(PilBase + 0x4294))(L"FULL_ADSP");
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: ADSP ctx=%p\n", AdspCtx));
  PreloadFlush ();
  if ((DtbSt != 0) || (AdspCtx == NULL)) {
    goto Done;
  }

  St = ((UINT32 (*)(VOID *, VOID **))(PilBase + 0x4038))(AdspCtx, &Inst);
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: Create inst status=%x inst=%p\n", St, Inst));
  PreloadFlush ();
  if ((St != 0) || (Inst == NULL)) {
    goto Done;
  }
  Cfg = *(VOID **)Inst;
  Priv = *((VOID **)Inst + 1);
  Type = *(UINT32 *)((UINT8 *)Cfg + 8);
  if (Type == 1) {
    Vt = PilBase + 0x13150;
  } else if (Type == 3) {
    Vt = PilBase + 0x13108;
  } else if (Type == 2) {
    Vt = PilBase + 0x130c0;
  }
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: Cfg=%p Priv=%p Type=%u Vt=%p\n", Cfg, Priv, Type, Vt));
  PreloadFlush ();
  St = ((UINT32 (*)(CHAR16 *))(PilBase + 0x4fe0))(L"FULL_ADSP");
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: InitFull status=%x\n", St));
  PreloadFlush ();
  if ((St != 0) || (Vt == NULL)) {
    goto Done;
  }
  for (Index = 0; Index < 5; Index++) {
    VOID    *Fn = *(VOID **)(Vt + CallOffs[Index]);
    if (Fn == NULL) {
      continue;
    }
    StepSt = ((UINT32 (*)(VOID *))Fn)(Inst);
    DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: Call +%x status=%x\n", CallOffs[Index], StepSt));
    PreloadFlush ();
    if (StepSt != 0) {
      St = StepSt;
      goto Done;
    }
  }

  ProxyLoc = gBS->LocateProtocol (&ProxyGuid, NULL, &Proxy);
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: proxy locate=%r iface=%p\n", ProxyLoc, Proxy));
  PreloadFlush ();
  if (!EFI_ERROR (ProxyLoc) && (Proxy != NULL)) {
    EvFn = *(VOID **)((UINT8 *)Proxy + 8);
    if (EvFn != NULL) {
      EvSt = ((UINT32 (*)(UINT32, VOID *))EvFn)(1, NULL);
    }
    DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: proxy ev1 status=%x\n", EvSt));
    PreloadFlush ();
    if (EvSt != 0) {
      St = 7;
      goto Done;
    }
  }
  Subsys = *(UINT32 *)((UINT8 *)Cfg + 0xec);
  ScmSt = CaihongScmCmd (0x02000205, Subsys);
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: auth final x0=%lx\n", ScmSt));
  PreloadFlush ();
  if ((ScmSt != 0) && (ScmSt != 0xFFFFFFFFFFFFFFF3ULL)) {
    St = 7;
    goto Done;
  }
  if (*(UINT8 *)((UINT8 *)Cfg + 0x101) != 0) {
    ScmSt = CaihongScmCmd (0x02000206, Subsys);
    DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: unlock final x0=%lx\n", ScmSt));
    PreloadFlush ();
    if ((ScmSt != 0) && (ScmSt != 0xFFFFFFFFFFFFFFF3ULL)) {
      St = 7;
      goto Done;
    }
    *(UINT8 *)((UINT8 *)Cfg + 0x101) = 0;
  }
  if (EvFn != NULL) {
    EvSt = ((UINT32 (*)(UINT32, VOID *))EvFn)(2, NULL);
    DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: proxy ev2 status=%x\n", EvSt));
    PreloadFlush ();
    if (EvSt != 0) {
      St = 7;
      goto Done;
    }
  }
  {
    VOID    *PostFn = *(VOID **)(Vt + 0x38);
    UINT32  PostSt = 0;
    if (PostFn != NULL) {
      PostSt = ((UINT32 (*)(VOID *))PostFn)(Inst);
    }
    DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: PostLoad status=%x\n", PostSt));
    PreloadFlush ();
    if (PostSt != 0) {
      St = PostSt;
      goto Done;
    }
  }
  if (Priv != NULL) {
    *(UINT32 *)((UINT8 *)Priv + 0x2c) = 1;
  }
  Ok = TRUE;

Done:
  DEBUG ((DEBUG_ERROR, "CAIHONG PRELOAD: result=%s St=%x\n", Ok ? "OK" : "FAIL", St));
  PreloadFlush ();
  if (ImgHandles != NULL) {
    FreePool (ImgHandles);
  }
  return EFI_SUCCESS;
}
