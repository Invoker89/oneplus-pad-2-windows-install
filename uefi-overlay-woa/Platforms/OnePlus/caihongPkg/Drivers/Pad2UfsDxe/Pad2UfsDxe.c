/** @file
  OnePlus Pad 2 (caihong) open-source UFS host controller DXE driver.

  Installs the EDK2 UFS host controller + platform protocols (Pad2UfsHc.h)
  so that MdeModulePkg UfsPassThruDxe -> ScsiBusDxe -> ScsiDiskDxe ->
  DiskIoDxe -> PartitionDxe -> Fat can read the internal UFS LUNs.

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

  return EFI_SUCCESS;
}
