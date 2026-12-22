/** @file
  OnePlus Pad 2 (caihong) open-source UFS host controller DXE driver.

  Installs the EDK2 UFS host controller + platform protocols (Pad2UfsHc.h)
  so that MdeModulePkg UfsPassThruDxe -> ScsiBusDxe -> ScsiDiskDxe ->
  DiskIoDxe -> PartitionDxe -> Fat can read the internal UFS LUNs.
  A periodic reconnect timer keeps calling ConnectController so UfsPassThruDxe
  binds even if it is dispatched after this driver.

  SPDX-License-Identifier: GPL-2.0-only
**/

#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/BaseLib.h>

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

STATIC EFI_HANDLE mUfsHandle = NULL;
STATIC EFI_EVENT  mReconnectTimer = NULL;
STATIC UINTN      mReconnectTicks = 0;

STATIC
VOID
EFIAPI
Pad2UfsReconnectTick (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mReconnectTicks >= 20) {
    gBS->SetTimer (mReconnectTimer, TimerCancel, 0);
    gBS->CloseEvent (mReconnectTimer);
    mReconnectTimer = NULL;
    DEBUG ((DEBUG_ERROR, "Pad2UfsDxe: reconnect timer stopped\n"));
    return;
  }

  gBS->ConnectController (mUfsHandle, NULL, NULL, TRUE);
  if (mReconnectTicks < 3) {
    DEBUG ((DEBUG_ERROR, "Pad2UfsDxe: reconnect attempt\n"));
  }
  mReconnectTicks++;
}

EFI_STATUS
EFIAPI
Pad2UfsDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE Handle = NULL;
  EFI_STATUS Status;

  Status = Pad2UfsHcStart (&Handle);
  DEBUG ((DEBUG_ERROR, "Pad2UfsDxe: Pad2UfsHcStart -> %r handle=%p\n", Status, Handle));
  if (EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  mUfsHandle = Handle;
  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  Pad2UfsReconnectTick,
                  NULL,
                  &mReconnectTimer
                  );
  if (!EFI_ERROR (Status)) {
    gBS->SetTimer (mReconnectTimer, TimerPeriodic, 10 * 1000 * 1000);
  }

  return EFI_SUCCESS;
}
