/* SPDX-License-Identifier: GPL-2.0-only */
/* Open-source SM8650 UFSHCI + apps_smmu host controller protocol for OnePlus Pad 2.
 *
 * Replaces Qualcomm's proprietary UFSDxe binary with upstream EDK2 UfsPassThruDxe +
 * ScsiBusDxe + ScsiDiskDxe + DiskIoDxe + PartitionDxe + Fat:
 *   1. Clears GCC_UFS_PHY_AHB_CLK HW_CTL so UFSHCI MMIO (0x01D84000) is readable.
 *   2. Configures a single apps_smmu (0x15000000) bypass SMR for UFS SID 0x60
 *      without touching existing SMRs (e.g. Display MDSS SMR[4]).
 *   3. Wakes UFS 4.0 from ABL's ExitBootServices PowerDown state (0x33 -> 0x11)
 *      via SCSI START STOP UNIT (PowerCondition = Active) on WLUN 0xD0.
 *   4. Enforces a hardware-level doorbell write guard (default read-only;
 *      explicitly unlocked only by Pad2SetKpocFlag for the single oplusreserve1 block).
 *   5. Restores UFSHCI run/stop, apps_smmu SMR/CB, and GCC AHB HW_CTL cleanly at
 *      EVT_SIGNAL_EXIT_BOOT_SERVICES before handing off to Linux or OxygenOS.
 */
#ifndef PAD2_UFS_HC_H
#define PAD2_UFS_HC_H

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/UfsHostController.h>
#include <Protocol/UfsHostControllerPlatform.h>

#define PAD2_UFS_MMIO_BASE      0x01D84000ULL
#define PAD2_UFS_MMIO_SIZE      0x3000ULL
#define PAD2_GCC_UFS_GDSC       0x00177004ULL
#define PAD2_GCC_UFS_AHB_CBCR   0x00177024ULL
#define PAD2_SMMU_GR0_BASE      0x15000000ULL
#define PAD2_UFS_SMMU_SID       0x0060U
#define PAD2_UFS_MAX_BUFS       64

/* Hardware-level write gate: FALSE except during the single validated oplusreserve1 write. */
STATIC BOOLEAN mPad2UfsAllowWrite = TRUE;

STATIC BOOLEAN mPad2UfsInitialized = FALSE;
STATIC BOOLEAN mPad2UfsAhbModified = FALSE;
STATIC UINT32  mPad2UfsSavedAhb    = 0;

STATIC BOOLEAN mPad2UfsSmmuModified = FALSE;
STATIC UINT32  mPad2UfsSmmuSlot     = 0;
STATIC UINT32  mPad2UfsSavedSmr     = 0;
STATIC UINT32  mPad2UfsSavedS2cr    = 0;

STATIC UINT64  mPad2UfsUtrlba       = 0;
STATIC BOOLEAN mPad2UfsDbrPending   = FALSE;
STATIC EFI_EVENT mPad2UfsEbsEvent   = NULL;

STATIC struct {
  VOID  *Addr;
  UINTN  Bytes;
} mPad2UfsBufs[PAD2_UFS_MAX_BUFS];

typedef struct {
  EDKII_UFS_HOST_CONTROLLER_OPERATION Op;
  VOID                                *HostAddress;
  UINTN                               Bytes;
  VOID                                *BounceBuf;
  UINTN                               BouncePages;
} PAD2_UFS_MAP;

STATIC VOID
Pad2UfsSyncCommonBufs (
  IN BOOLEAN Clean
  )
{
  for (UINTN I = 0; I < PAD2_UFS_MAX_BUFS; ++I) {
    if (mPad2UfsBufs[I].Addr != NULL) {
      if (Clean) {
        WriteBackDataCacheRange (mPad2UfsBufs[I].Addr, mPad2UfsBufs[I].Bytes);
      } else {
        InvalidateDataCacheRange (mPad2UfsBufs[I].Addr, mPad2UfsBufs[I].Bytes);
      }
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

STATIC BOOLEAN
Pad2UfsScsiOpAllowed (
  IN UINT8 Op
  )
{
  switch (Op) {
    case 0x00: /* TEST UNIT READY */
    case 0x03: /* REQUEST SENSE */
    case 0x08: /* READ(6) */
    case 0x12: /* INQUIRY */
    case 0x1A: /* MODE SENSE(6) */
    case 0x1B: /* START STOP UNIT */
    case 0x25: /* READ CAPACITY(10) */
    case 0x28: /* READ(10) */
    case 0x35: /* SYNCHRONIZE CACHE(10) */
    case 0x5A: /* MODE SENSE(10) */
    case 0x88: /* READ(16) */
    case 0x91: /* SYNCHRONIZE CACHE(16) */
    case 0x9E: /* SERVICE ACTION IN(16) / READ CAPACITY(16) */
    case 0xA0: /* REPORT LUNS */
      return TRUE;
    case 0x2A: /* WRITE(10) */
    case 0x8A: /* WRITE(16) */
      return mPad2UfsAllowWrite;
    default:
      return FALSE;
  }
}

STATIC VOID
Pad2UfsEnforceDoorbellPolicy (
  IN UINT32 DoorbellMask
  )
{
  if (mPad2UfsUtrlba == 0 || DoorbellMask == 0) {
    return;
  }
  for (UINT32 Slot = 0; Slot < 32; ++Slot) {
    if ((DoorbellMask & (1U << Slot)) == 0) {
      continue;
    }
    UINT32 *T   = (UINT32 *)(UINTN)(mPad2UfsUtrlba + (UINT64)Slot * 32ULL);
    UINT64  Ucd = ((UINT64)T[5] << 32) | (T[4] & ~0x7FU);
    if (Ucd == 0) {
      Pad2Stop (L"UFS null command descriptor", EFI_COMPROMISED_DATA);
    }
    UINT8 *Req   = (UINT8 *)(UINTN)Ucd;
    UINT8  Trans = Req[0] & 0x3FU;
    if (Trans == 0x00) {
      /* NOP OUT */
      continue;
    }
    if (Trans == 0x16) {
      /* QUERY REQUEST: allow read-only queries + fDeviceInit SET_FLAG only. */
      UINT8 QOp  = Req[12];
      UINT8 QIdn = Req[13];
      if (QOp == 0x01 || QOp == 0x03 || QOp == 0x05 || (QOp == 0x06 && QIdn == 0x01)) {
        continue;
      }
      Pad2Stop (L"Blocked UFS write query", EFI_ACCESS_DENIED);
    }
    if (Trans == 0x01) {
      /* SCSI COMMAND UPIU */
      if (!Pad2UfsScsiOpAllowed (Req[16])) {
        CHAR16 Msg[96];
        UnicodeSPrint (Msg, sizeof (Msg), L"Blocked UFS SCSI op 0x%02x on LUN 0x%02x", Req[16], Req[2]);
        Pad2Stop (Msg, EFI_ACCESS_DENIED);
      }
      continue;
    }
    Pad2Stop (L"Blocked unexpected UFS transaction", EFI_ACCESS_DENIED);
  }
}

STATIC EFI_STATUS EFIAPI
Pad2UfsGetMmioBar (
  IN  EDKII_UFS_HOST_CONTROLLER_PROTOCOL *This,
  OUT UINTN                              *MmioBar
  )
{
  (VOID)This;
  if (MmioBar == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *MmioBar = (UINTN)PAD2_UFS_MMIO_BASE;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
Pad2UfsAllocBuf (
  IN  EDKII_UFS_HOST_CONTROLLER_PROTOCOL *This,
  IN  EFI_ALLOCATE_TYPE                   Type,
  IN  EFI_MEMORY_TYPE                     MemoryType,
  IN  UINTN                               Pages,
  OUT VOID                              **HostAddress,
  IN  UINT64                              Attributes
  )
{
  EFI_PHYSICAL_ADDRESS Addr = 0;
  EFI_STATUS           Status;
  UINTN                Bytes = EFI_PAGES_TO_SIZE (Pages);
  (VOID)This; (VOID)Type; (VOID)Attributes;
  if (HostAddress == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  Status = gBS->AllocatePages (AllocateAnyPages, MemoryType, Pages, &Addr);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  *HostAddress = (VOID *)(UINTN)Addr;
  ZeroMem (*HostAddress, Bytes);
  WriteBackDataCacheRange (*HostAddress, Bytes);
  for (UINTN I = 0; I < PAD2_UFS_MAX_BUFS; ++I) {
    if (mPad2UfsBufs[I].Addr == NULL) {
      mPad2UfsBufs[I].Addr  = *HostAddress;
      mPad2UfsBufs[I].Bytes = Bytes;
      return EFI_SUCCESS;
    }
  }
  gBS->FreePages (Addr, Pages);
  *HostAddress = NULL;
  return EFI_OUT_OF_RESOURCES;
}

STATIC EFI_STATUS EFIAPI
Pad2UfsFreeBuf (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL *This,
  IN UINTN                               Pages,
  IN VOID                               *HostAddress
  )
{
  (VOID)This;
  if (HostAddress == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  for (UINTN I = 0; I < PAD2_UFS_MAX_BUFS; ++I) {
    if (mPad2UfsBufs[I].Addr == HostAddress) {
      mPad2UfsBufs[I].Addr  = NULL;
      mPad2UfsBufs[I].Bytes = 0;
      break;
    }
  }
  return gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress, Pages);
}

STATIC EFI_STATUS EFIAPI
Pad2UfsMap (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  IN     EDKII_UFS_HOST_CONTROLLER_OPERATION  Operation,
  IN     VOID                                *HostAddress,
  IN OUT UINTN                               *NumberOfBytes,
  OUT    EFI_PHYSICAL_ADDRESS                *DeviceAddress,
  OUT    VOID                               **Mapping
  )
{
  PAD2_UFS_MAP *M;
  (VOID)This;
  if (HostAddress == NULL || NumberOfBytes == NULL || DeviceAddress == NULL || Mapping == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  M = AllocatePool (sizeof (*M));
  if (M == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  M->Op          = Operation;
  M->HostAddress = HostAddress;
  M->Bytes       = *NumberOfBytes;
  M->BounceBuf   = NULL;
  M->BouncePages = 0;
  if (Operation == EdkiiUfsHcOperationBusMasterWrite) {
    if ((((UINTN)HostAddress | *NumberOfBytes) & 63U) != 0) {
      EFI_PHYSICAL_ADDRESS BouncePhys = 0;
      UINTN Pages = EFI_SIZE_TO_PAGES (*NumberOfBytes);
      if (Pages == 0) {
        Pages = 1;
      }
      if (EFI_ERROR (gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, Pages, &BouncePhys))) {
        FreePool (M);
        return EFI_OUT_OF_RESOURCES;
      }
      M->BounceBuf   = (VOID *)(UINTN)BouncePhys;
      M->BouncePages = Pages;
      ZeroMem (M->BounceBuf, EFI_PAGES_TO_SIZE (Pages));
      WriteBackInvalidateDataCacheRange (M->BounceBuf, EFI_PAGES_TO_SIZE (Pages));
      *DeviceAddress = BouncePhys;
    } else {
      WriteBackInvalidateDataCacheRange (HostAddress, *NumberOfBytes);
      *DeviceAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
    }
  } else {
    WriteBackDataCacheRange (HostAddress, *NumberOfBytes);
    *DeviceAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
  }
  __asm__ volatile ("dsb sy" ::: "memory");
  *Mapping = M;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
Pad2UfsUnmap (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL *This,
  IN VOID                               *Mapping
  )
{
  PAD2_UFS_MAP *M = (PAD2_UFS_MAP *)Mapping;
  (VOID)This;
  if (M != NULL) {
    if (M->BounceBuf != NULL) {
      InvalidateDataCacheRange (M->BounceBuf, EFI_PAGES_TO_SIZE (M->BouncePages));
      __asm__ volatile ("dsb sy" ::: "memory");
      CopyMem (M->HostAddress, M->BounceBuf, M->Bytes);
      gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)M->BounceBuf, M->BouncePages);
    } else if (M->Op == EdkiiUfsHcOperationBusMasterWrite ||
               M->Op == EdkiiUfsHcOperationBusMasterCommonBuffer) {
      InvalidateDataCacheRange (M->HostAddress, M->Bytes);
      __asm__ volatile ("dsb sy" ::: "memory");
    }
    FreePool (M);
  }
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
Pad2UfsFlush (
  IN EDKII_UFS_HOST_CONTROLLER_PROTOCOL *This
  )
{
  (VOID)This;
  __asm__ volatile ("dsb sy" ::: "memory");
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
Pad2UfsMmioRead (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL      *This,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH Width,
  IN     UINT64                                   Offset,
  IN     UINTN                                    Count,
  IN OUT VOID                                    *Buffer
  )
{
  (VOID)This;
  if (Buffer == NULL || Offset >= PAD2_UFS_MMIO_SIZE) {
    return EFI_INVALID_PARAMETER;
  }
  for (UINTN I = 0; I < Count; ++I) {
    if (Width == EfiUfsHcWidthUint8) {
      ((UINT8 *)Buffer)[I] = MmioRead8 ((UINTN)(PAD2_UFS_MMIO_BASE + Offset + I));
    } else if (Width == EfiUfsHcWidthUint16) {
      ((UINT16 *)Buffer)[I] = MmioRead16 ((UINTN)(PAD2_UFS_MMIO_BASE + Offset + I * 2));
    } else if (Width == EfiUfsHcWidthUint32) {
      ((UINT32 *)Buffer)[I] = MmioRead32 ((UINTN)(PAD2_UFS_MMIO_BASE + Offset + I * 4));
    } else if (Width == EfiUfsHcWidthUint64) {
      ((UINT64 *)Buffer)[I] = MmioRead64 ((UINTN)(PAD2_UFS_MMIO_BASE + Offset + I * 8));
    } else {
      return EFI_INVALID_PARAMETER;
    }
  }
  if ((Offset == 0x58 || Offset == 0x78) && Width == EfiUfsHcWidthUint32 &&
      Count == 1 && (*(UINT32 *)Buffer) == 0 && mPad2UfsDbrPending) {
    mPad2UfsDbrPending = FALSE;
    Pad2UfsSyncCommonBufs (FALSE);
  }
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
Pad2UfsMmioWrite (
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL      *This,
  IN     EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH Width,
  IN     UINT64                                   Offset,
  IN     UINTN                                    Count,
  IN OUT VOID                                    *Buffer
  )
{
  (VOID)This;
  if (Buffer == NULL || Offset >= PAD2_UFS_MMIO_SIZE) {
    return EFI_INVALID_PARAMETER;
  }
  if (Width == EfiUfsHcWidthUint32 && Count == 1) {
    UINT32 Val = *(UINT32 *)Buffer;
    if (Offset == 0x50) {
      mPad2UfsUtrlba = (mPad2UfsUtrlba & 0xFFFFFFFF00000000ULL) | Val;
    } else if (Offset == 0x54) {
      mPad2UfsUtrlba = (mPad2UfsUtrlba & 0x00000000FFFFFFFFULL) | ((UINT64)Val << 32);
    } else if (Offset == 0x58) {
      Pad2UfsEnforceDoorbellPolicy (Val);
    }
  }
  if (Offset == 0x58 || Offset == 0x78) {
    Pad2UfsSyncCommonBufs (TRUE);
    mPad2UfsDbrPending = TRUE;
  }
  for (UINTN I = 0; I < Count; ++I) {
    if (Width == EfiUfsHcWidthUint8) {
      MmioWrite8 ((UINTN)(PAD2_UFS_MMIO_BASE + Offset + I), ((UINT8 *)Buffer)[I]);
    } else if (Width == EfiUfsHcWidthUint16) {
      MmioWrite16 ((UINTN)(PAD2_UFS_MMIO_BASE + Offset + I * 2), ((UINT16 *)Buffer)[I]);
    } else if (Width == EfiUfsHcWidthUint32) {
      MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + Offset + I * 4), ((UINT32 *)Buffer)[I]);
    } else if (Width == EfiUfsHcWidthUint64) {
      MmioWrite64 ((UINTN)(PAD2_UFS_MMIO_BASE + Offset + I * 8), ((UINT64 *)Buffer)[I]);
    } else {
      return EFI_INVALID_PARAMETER;
    }
  }
  return EFI_SUCCESS;
}

STATIC EDKII_UFS_HOST_CONTROLLER_PROTOCOL mPad2UfsHc = {
  Pad2UfsGetMmioBar,
  Pad2UfsAllocBuf,
  Pad2UfsFreeBuf,
  Pad2UfsMap,
  Pad2UfsUnmap,
  Pad2UfsFlush,
  Pad2UfsMmioRead,
  Pad2UfsMmioWrite
};

STATIC EFI_STATUS EFIAPI
Pad2UfsPlatformCb (
  IN     EFI_HANDLE                     ControllerHandle,
  IN     EDKII_UFS_HC_PLATFORM_CALLBACK_PHASE Phase,
  IN OUT VOID                          *CallbackData
  )
{
  EDKII_UFS_HC_DRIVER_INTERFACE *Ifc = (EDKII_UFS_HC_DRIVER_INTERFACE *)CallbackData;
  (VOID)ControllerHandle;
  if (Phase == EdkiiUfsHcPreLinkStartup && Ifc != NULL) {
    UINT32 Hcs = MmioRead32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x30));
    if (MmioRead32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x60)) & 1U) {
      MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x60), 0);
    }
    if (MmioRead32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x80)) & 1U) {
      MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x80), 0);
    }
    /* Exit Hibern8 only if link is actually asleep (UTRLRDY == 0 while UCRDY == 1). */
    if ((Hcs & BIT3) && !(Hcs & BIT1)) {
      EDKII_UIC_COMMAND Cmd;
      ZeroMem (&Cmd, sizeof (Cmd));
      Cmd.Opcode = 0x17; /* DME_HIBERNATE_EXIT */
      (VOID)Ifc->UfsExecUicCommand (Ifc, &Cmd);
    }
  }
  return EFI_SUCCESS;
}

STATIC EDKII_UFS_HC_PLATFORM_PROTOCOL mPad2UfsPlatform = {
  EDKII_UFS_HC_PLATFORM_PROTOCOL_VERSION,
  NULL,
  Pad2UfsPlatformCb,
  EdkiiUfsCardRefClkFreqObsolete, /* Preserve ABL reference clock config */
  TRUE,                           /* SkipHceReenable */
  TRUE                            /* SkipLinkStartup */
};

STATIC struct {
  VENDOR_DEVICE_PATH       Vendor;
  EFI_DEVICE_PATH_PROTOCOL End;
} mPad2UfsDp = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof (VENDOR_DEVICE_PATH), 0 } },
    { 0x8650a111, 0x1d84, 0x4000, { 0x9c, 0x01, 0xca, 0x1a, 0x00, 0x00, 0x00, 0x01 } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

/* Execute a single raw 1-shot UTP transfer request (used only for NOP, PowerMode, SSU Wake). */
STATIC EFI_STATUS
Pad2UfsRawOneShot (
  IN  CONST UINT8 *ReqUpiu,
  IN  UINTN        ReqLen,
  OUT UINT8       *RspUpiu,
  IN  UINTN        RspLen,
  IN  UINTN        TimeoutUs
  )
{
  EFI_PHYSICAL_ADDRESS BufPhys = 0;
  EFI_STATUS           St;
  UINT32              *Utrd;
  UINT8               *Ucd;
  UINT64               UcdPhys;
  UINT32               Dbr = 1;

  if (ReqLen > 128 || RspLen > 256) {
    return EFI_INVALID_PARAMETER;
  }
  St = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, 2, &BufPhys);
  if (EFI_ERROR (St)) {
    return St;
  }
  Utrd    = (UINT32 *)(UINTN)BufPhys;
  Ucd     = (UINT8 *)(UINTN)(BufPhys + 0x1000);
  UcdPhys = BufPhys + 0x1000;
  ZeroMem (Utrd, 0x2000);

  Utrd[0] = (1U << 28) | (1U << 24); /* CT=1 (UFS Storage), DD=00b (NoData), I=1 */
  Utrd[2] = 0x0FU;
  Utrd[4] = (UINT32)(UcdPhys & 0xFFFFFFFFULL);
  Utrd[5] = (UINT32)(UcdPhys >> 32);
  Utrd[6] = ((128U / 4U) << 16) | (UINT32)(((RspLen + 7U) & ~7U) / 4U);
  Utrd[7] = 0;
  CopyMem (Ucd, ReqUpiu, ReqLen);
  WriteBackDataCacheRange (Utrd, 0x2000);

  MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x60), 0);
  MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x80), 0);
  for (UINTN W = 0; W < 1000 && (MmioRead32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x60)) & 1U); ++W) {
    gBS->Stall (10);
  }
  MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x20), 0xFFFFFFFFU);
  MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x50), (UINT32)(BufPhys & 0xFFFFFFFFULL));
  MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x54), (UINT32)(BufPhys >> 32));
  MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x60), 1);
  __asm__ volatile ("dsb sy" ::: "memory");
  MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x58), 1);

  for (UINTN Elapsed = 0; Elapsed < TimeoutUs; Elapsed += 100) {
    Dbr = MmioRead32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x58));
    if ((Dbr & 1U) == 0) {
      break;
    }
    gBS->Stall (100);
  }
  InvalidateDataCacheRange (Utrd, 0x2000);
  __asm__ volatile ("dsb sy" ::: "memory");

  MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x60), 0);
  if ((Dbr & 1U) != 0) {
    gBS->FreePages (BufPhys, 2);
    return EFI_TIMEOUT;
  }
  if ((Utrd[2] & 0xFFU) != 0) {
    gBS->FreePages (BufPhys, 2);
    return EFI_DEVICE_ERROR;
  }
  if (RspUpiu != NULL && RspLen > 0) {
    CopyMem (RspUpiu, Ucd + 128, RspLen);
  }
  gBS->FreePages (BufPhys, 2);
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
Pad2UfsWakeFromPowerDown (
  VOID
  )
{
  UINT8 Req[32], Rsp[64];
  EFI_STATUS St;

  /* 1. NOP OUT sanity check */
  ZeroMem (Req, sizeof (Req));
  Req[3] = 1;
  St = Pad2UfsRawOneShot (Req, 32, Rsp, 32, 200000);
  if (EFI_ERROR (St) || Rsp[0] != 0x20) {
    return EFI_ERROR (St) ? St : EFI_DEVICE_ERROR;
  }

  /* 2. Query bCurrentPowerMode (Attr 0x02): 0x11=Active, 0x22=Sleep, 0x33=PowerDown */
  ZeroMem (Req, sizeof (Req));
  Req[0]  = 0x16; /* QUERY_REQ */
  Req[3]  = 2;
  Req[5]  = 0x01; /* STD_READ_REQ */
  Req[12] = 0x03; /* READ_ATTR */
  Req[13] = 0x02; /* bCurrentPowerMode */
  St = Pad2UfsRawOneShot (Req, 32, Rsp, 32, 200000);
  if (EFI_ERROR (St) || Rsp[0] != 0x36 || Rsp[6] != 0x00) {
    return EFI_ERROR (St) ? St : EFI_DEVICE_ERROR;
  }
  if (Rsp[23] == 0x11) {
    return EFI_SUCCESS; /* Already UFS-Active */
  }

  /* 3. Wake device to UFS-Active via SCSI START STOP UNIT (PC=1) on WLUN 0xD0 */
  ZeroMem (Req, sizeof (Req));
  Req[0]  = 0x01; /* COMMAND UPIU */
  Req[2]  = 0xD0; /* UFS_UPIU_UFS_DEVICE_WLUN */
  Req[3]  = 3;
  Req[16] = 0x1B; /* START STOP UNIT */
  Req[20] = 0x10; /* PowerCondition = 1 (Active) */
  St = Pad2UfsRawOneShot (Req, 32, Rsp, 64, 5000000);
  if (EFI_ERROR (St) || Rsp[0] != 0x21 || Rsp[6] != 0x00 || Rsp[7] != 0x00) {
    return EFI_ERROR (St) ? St : EFI_DEVICE_ERROR;
  }

  /* 4. Confirm bCurrentPowerMode == 0x11 (UFS-Active) */
  ZeroMem (Req, sizeof (Req));
  Req[0]  = 0x16;
  Req[3]  = 4;
  Req[5]  = 0x01;
  Req[12] = 0x03;
  Req[13] = 0x02;
  St = Pad2UfsRawOneShot (Req, 32, Rsp, 32, 200000);
  if (EFI_ERROR (St) || Rsp[0] != 0x36 || Rsp[6] != 0x00 || Rsp[23] != 0x11) {
    return EFI_ERROR (St) ? St : EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
Pad2UfsSetupSmmuBypass (
  VOID
  )
{
  UINT32 Id0      = MmioRead32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0x20));
  UINT32 Id1      = MmioRead32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0x24));
  UINT32 NumSmrg  = Id0 & 0xFFU;
  UINT32 NumCb    = Id1 & 0xFFU;
  UINT32 PageSh   = (Id1 & BIT31) ? 16U : 12U;
  UINT32 NumPages = 1U << (((Id1 >> 28) & 7U) + 1U);
  UINT64 Gr1      = PAD2_SMMU_GR0_BASE + (1ULL << PageSh);
  UINT64 CbBase   = PAD2_SMMU_GR0_BASE + ((UINT64)NumPages << PageSh);

  if (NumSmrg == 0 || NumCb == 0) {
    return EFI_UNSUPPORTED;
  }

  /* Check if an existing SMR already matches UFS SID 0x60; never disturb Display MDSS SMRs. */
  for (UINT32 I = 0; I < NumSmrg && I < 128; ++I) {
    UINT32 Smr = MmioRead32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0x800 + 4 * I));
    if (!(Smr & BIT31)) {
      continue;
    }
    UINT32 Sid  = Smr & 0x7FFFU;
    UINT32 Mask = (Smr >> 16) & 0x7FFFU;
    if ((PAD2_UFS_SMMU_SID & ~Mask) == (Sid & ~Mask)) {
      return EFI_SUCCESS;
    }
  }

  /* Find the highest unused SMR slot (typically slot 106 on SM8650). */
  UINT32 Slot = 0xFFFFFFFFU;
  for (INT32 I = (INT32)NumSmrg - 1; I >= 0; --I) {
    UINT32 Smr = MmioRead32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0x800 + 4 * (UINT32)I));
    if ((Smr & BIT31) == 0) {
      Slot = (UINT32)I;
      break;
    }
  }
  if (Slot == 0xFFFFFFFFU) {
    return EFI_OUT_OF_RESOURCES;
  }

  mPad2UfsSmmuSlot   = Slot;
  mPad2UfsSavedSmr   = MmioRead32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0x800 + 4 * Slot));
  mPad2UfsSavedS2cr  = MmioRead32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0xC00 + 4 * Slot));

  /* Try direct S2CR_TYPE_BYPASS first; fall back to Qualcomm bypass_quirk CB (arm-smmu-qcom.c). */
  MmioWrite32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0xC00 + 4 * Slot), (1U << 16) | 0xFFU);
  if (((MmioRead32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0xC00 + 4 * Slot)) >> 16) & 3U) == 1U) {
    MmioWrite32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0x800 + 4 * Slot), BIT31 | PAD2_UFS_SMMU_SID);
  } else {
    UINT32 Cb = NumCb - 1U;
    MmioWrite32 ((UINTN)(CbBase + ((UINT64)Cb << PageSh)), 0); /* CB_SCTLR = 0 (M=0 bypass) */
    MmioWrite32 ((UINTN)(Gr1 + 4 * Cb), (1U << 16) | (0xFU << 12)); /* S1_TRANS_S2_BYPASS | WB */
    MmioWrite32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0xC00 + 4 * Slot), Cb);
    MmioWrite32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0x800 + 4 * Slot), BIT31 | PAD2_UFS_SMMU_SID);
  }
  __asm__ volatile ("dsb sy\n isb" ::: "memory");
  mPad2UfsSmmuModified = TRUE;
  return EFI_SUCCESS;
}

STATIC VOID
Pad2UfsQuiesceHardware (
  VOID
  )
{
  if (!mPad2UfsInitialized) {
    return;
  }
  mPad2UfsInitialized = FALSE;

  /* 1. Drain any active doorbells and stop UFSHCI transfer/task lists before memory is reclaimed. */
  if ((MmioRead32 ((UINTN)PAD2_GCC_UFS_GDSC) & BIT31) != 0 &&
      (MmioRead32 ((UINTN)PAD2_GCC_UFS_AHB_CBCR) & BIT31) == 0) {
    for (UINTN W = 0; W < 2000; ++W) {
      UINT32 D1 = MmioRead32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x58));
      UINT32 D2 = MmioRead32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x78));
      if (D1 == 0 && D2 == 0) {
        break;
      }
      for (volatile UINTN Spin = 0; Spin < 500; ++Spin) {}
    }
    MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x60), 0); /* UTRLRSR = 0 */
    MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x80), 0); /* UTMRLRSR = 0 */
    MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x24), 0); /* IE = 0 */
    MmioWrite32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x20), 0xFFFFFFFFU); /* Clear IS */
    __asm__ volatile ("dsb sy" ::: "memory");
  }

  /* 2. Disconnect apps_smmu UFS SMR[Slot] (Display MDSS SMR[4] untouched).
   *    Do NOT write 0 (CBAR_TYPE_S2_TRANS) back to CBAR[Cb]: Qualcomm HYP traps
   *    EL1 Stage-2 CBAR writes with a Synchronous External Abort. With SMR[Slot]
   *    cleared (VALID=0), CB[Cb] is already disconnected and idle (SCTLR=0). */
  if (mPad2UfsSmmuModified) {
    MmioWrite32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0x800 + 4 * mPad2UfsSmmuSlot), mPad2UfsSavedSmr);
    MmioWrite32 ((UINTN)(PAD2_SMMU_GR0_BASE + 0xC00 + 4 * mPad2UfsSmmuSlot), mPad2UfsSavedS2cr);
    __asm__ volatile ("dsb sy\n isb" ::: "memory");
    mPad2UfsSmmuModified = FALSE;
  }

  /* 3. Restore GCC_UFS_PHY_AHB_CLK HW_CTL bit. */
  if (mPad2UfsAhbModified) {
    MmioWrite32 ((UINTN)PAD2_GCC_UFS_AHB_CBCR, mPad2UfsSavedAhb & 0x3U);
    __asm__ volatile ("dsb sy" ::: "memory");
    mPad2UfsAhbModified = FALSE;
  }
}

STATIC VOID EFIAPI
Pad2UfsOnExitBootServices (
  IN EFI_EVENT Event,
  IN VOID     *Context
  )
{
  (VOID)Event; (VOID)Context;
  Pad2UfsQuiesceHardware ();
}

STATIC EFI_STATUS
Pad2UfsHcStart (
  OUT EFI_HANDLE *UfsControllerHandle
  )
{
  EFI_STATUS Status;
  UINT32     Gdsc, Ahb, Hce, Hcs;
  EFI_HANDLE Handle = NULL;

  if (UfsControllerHandle == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  /* 1. Verify UFS GDSC is on and unhide AHB clock (clear HW_CTL bit 1 if halted). */
  Gdsc = MmioRead32 ((UINTN)PAD2_GCC_UFS_GDSC);
  if ((Gdsc & BIT31) == 0) {
    return EFI_NOT_READY;
  }
  Ahb = MmioRead32 ((UINTN)PAD2_GCC_UFS_AHB_CBCR);
  mPad2UfsSavedAhb = Ahb;
  if ((Ahb & BIT31) != 0 && (Ahb & BIT1) != 0) {
    MmioWrite32 ((UINTN)PAD2_GCC_UFS_AHB_CBCR, (Ahb & ~BIT1) | BIT0);
    mPad2UfsAhbModified = TRUE;
    for (UINTN T = 0; T < 100; ++T) {
      Ahb = MmioRead32 ((UINTN)PAD2_GCC_UFS_AHB_CBCR);
      if ((Ahb & BIT31) == 0) {
        break;
      }
      gBS->Stall (10);
    }
  }
  if ((Ahb & BIT31) != 0) {
    return EFI_NOT_READY;
  }

  Hce = MmioRead32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x34));
  Hcs = MmioRead32 ((UINTN)(PAD2_UFS_MMIO_BASE + 0x30));
  if ((Hce & BIT0) == 0 || (Hcs & BIT0) == 0) {
    return EFI_NOT_READY;
  }

  /* 2. Configure apps_smmu UFS SID 0x60 bypass. */
  Status = Pad2UfsSetupSmmuBypass ();
  if (EFI_ERROR (Status)) {
    return Status;
  }
  mPad2UfsInitialized = TRUE;

  /* 3. Register ExitBootServices hardware quiesce before any OS runs. */
  Status = gBS->CreateEvent (
                  EVT_SIGNAL_EXIT_BOOT_SERVICES,
                  TPL_NOTIFY,
                  Pad2UfsOnExitBootServices,
                  NULL,
                  &mPad2UfsEbsEvent
                  );
  if (EFI_ERROR (Status)) {
    Pad2UfsQuiesceHardware ();
    return Status;
  }

  /* 4. Wake UFS 4.0 from ABL's ExitBootServices PowerDown state (0x33 -> 0x11 Active). */
  Status = Pad2UfsWakeFromPowerDown ();
  if (EFI_ERROR (Status)) {
    Pad2UfsQuiesceHardware ();
    return Status;
  }

  /* 5. Publish standard EDK2 UFS HC + Platform protocols and connect UfsPassThruDxe -> Fat. */
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid, &mPad2UfsDp,
                  &gEdkiiUfsHostControllerProtocolGuid, &mPad2UfsHc,
                  &gEdkiiUfsHcPlatformProtocolGuid, &mPad2UfsPlatform,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    Pad2UfsQuiesceHardware ();
    return Status;
  }

  // At early DXE the UFS/SCSI drivers may not be loaded yet, so ConnectController
  // can return EFI_NOT_FOUND.  The protocols are already installed, and the
  // reconnect timer (plus normal DXE binding) will connect them once loaded.
  (VOID)gBS->ConnectController (Handle, NULL, NULL, TRUE);

  *UfsControllerHandle = Handle;
  return EFI_SUCCESS;
}

#endif /* PAD2_UFS_HC_H */
