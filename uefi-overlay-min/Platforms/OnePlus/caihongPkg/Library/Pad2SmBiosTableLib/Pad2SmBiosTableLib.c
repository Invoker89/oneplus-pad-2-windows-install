/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Open-source SMBIOS platform strings for OnePlus Pad 2 (SM8650P / caihong). */
#include <Library/SmBiosTableLib.h>

VOID
PlatformUpdateSmBiosTables (
  IN OUT EFI_SMBIOS_TABLES *SmBiosTables
  )
{
  if (SmBiosTables == NULL) {
    return;
  }
  if (SmBiosTables->Type1 != NULL) {
    SmBiosTables->Type1->Strings[5] = "SM8650P";
  }
  if (SmBiosTables->Type4 != NULL) {
    SmBiosTables->Type4->Strings[0] = "Qualcomm";
    SmBiosTables->Type4->Strings[1] = "Qualcomm";
  }
  if (SmBiosTables->Type17 != NULL) {
    SmBiosTables->Type17->Table.MemoryType = MemoryTypeLpddr5;
  }
}

VOID
PlatformSmBiosCleanUp (
  IN OUT EFI_SMBIOS_TABLES *SmBiosTables
  )
{
  (VOID)SmBiosTables;
}
