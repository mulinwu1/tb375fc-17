/** @file
  TB375FC: find the boot-image payload FAT volume in DRAM and publish it.

  Why this driver exists
  ----------------------
  UniXNURamDiskDxe learns the ramdisk range from the device tree the vendor
  bootloader hands over in x0, through a GUID HOB that Mu-Silicium SEC never
  builds on MT6897 (Sec/AArch64/ModuleEntryPoint.S replaces x0 with the stack
  base before the C entry). UniXNU then falls back to its built-in menu, which
  has no payload entry, and BDS ends with "failed to find an operating system".

  Two facts measured on the unit on 2026-12-06/07:
    - publishing the fixed window 0x66F00000 + 62 MiB is not enough: the menu
      keeps showing the built-in configuration, so that window does not hold a
      FAT volume in this boot path;
    - the FD cannot rely on any DTB handoff, because there is none.

  This driver therefore locates the payload by its contents: it scans DRAM for
  a FAT boot sector (0x55AA at offset 510 with "FAT16"/"FAT32" at 54/82) whose
  volume label is TB375FC, and publishes that sector as a read-only Block I/O
  device. DiskIoDxe -> PartitionDxe -> Fat -> SimpleFileSystem then expose
  \EFI\UniXNU\unixnu.toml to UniXNU.

  The fixed window is tried first so a board that does load the ramdisk there
  costs one sector read. Keep TB375FC_PAYLOAD_BYTES in step with board.toml
  [payload] size_mib.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

#define TB375FC_RAMDISK_BASE   0x66F00000ULL
#define TB375FC_PAYLOAD_BYTES  0x03E00000ULL   /* board.toml [payload] size_mib = 62 */
#define TB375FC_BLOCK_SIZE     512U

#define TB375FC_SCAN_START     0x40000000ULL
#define TB375FC_SCAN_END       0x80000000ULL
#define TB375FC_LABEL          "TB375FC"

STATIC EFI_BLOCK_IO_MEDIA  mMedia;
STATIC UINT8               mRawDevicePath[sizeof (VENDOR_DEVICE_PATH) + sizeof (EFI_DEVICE_PATH_PROTOCOL)];
STATIC UINT64              mVolumeBase;

STATIC
EFI_STATUS
EFIAPI
RamDiskReadBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  OUT VOID                  *Buffer
  );

STATIC
EFI_STATUS
EFIAPI
RamDiskWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  );

STATIC
EFI_STATUS
EFIAPI
RamDiskFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  );

STATIC EFI_BLOCK_IO_PROTOCOL  mBlockIo = {
  EFI_BLOCK_IO_PROTOCOL_REVISION,
  &mMedia,
  (EFI_BLOCK_RESET)     RamDiskFlushBlocks,
  RamDiskReadBlocks,
  RamDiskWriteBlocks,
  RamDiskFlushBlocks
};

/**
  Check whether Address starts a FAT boot sector carrying the payload label.

  @param[in]  Address  Candidate sector address.
  @param[out] Size     Volume size in bytes when the sector matches.

  @retval TRUE   The sector is a FAT boot sector labelled TB375FC.
  @retval FALSE  Anything else.
**/
STATIC
BOOLEAN
IsPayloadFat (
  IN  UINTN   Address,
  OUT UINT64  *Size
  )
{
  UINT8   Sector[TB375FC_BLOCK_SIZE];
  UINT16  Signature;
  UINT16  SectorCount16;
  UINT32  SectorCount32;
  UINTN   Index;
  BOOLEAN LabelFound;

  if (((Address & (TB375FC_BLOCK_SIZE - 1)) != 0) || (Address > 0xFFFFFFFFFFULL)) {
    return FALSE;
  }

  CopyMem (Sector, (VOID *)Address, TB375FC_BLOCK_SIZE);

  Signature = (UINT16)(Sector[510] | (Sector[511] << 8));
  if (Signature != 0xAA55) {
    return FALSE;
  }

  /* FAT16 keeps the label at 0x2B, FAT32 at 0x47. */
  LabelFound = FALSE;
  for (Index = 0; Index < sizeof (TB375FC_LABEL) - 1; Index++) {
    if (Sector[0x2B + Index] != (UINT8)TB375FC_LABEL[Index]) {
      LabelFound = FALSE;
      break;
    }

    LabelFound = TRUE;
  }

  if (!LabelFound) {
    for (Index = 0; Index < sizeof (TB375FC_LABEL) - 1; Index++) {
      if (Sector[0x47 + Index] != (UINT8)TB375FC_LABEL[Index]) {
        LabelFound = FALSE;
        break;
      }

      LabelFound = TRUE;
    }
  }

  if (!LabelFound) {
    return FALSE;
  }

  SectorCount16 = (UINT16)(Sector[19] | (Sector[20] << 8));
  SectorCount32 = (UINT32)Sector[32] | ((UINT32)Sector[33] << 8) |
                  ((UINT32)Sector[34] << 16) | ((UINT32)Sector[35] << 24);
  *Size = SectorCount16 != 0
            ? (UINT64)SectorCount16 * TB375FC_BLOCK_SIZE
            : (UINT64)SectorCount32 * TB375FC_BLOCK_SIZE;
  return (*Size >= TB375FC_BLOCK_SIZE) && (*Size <= 0x40000000ULL);
}

/**
  Publish Address as a read-only block device.

  @param[in] Base  Volume start.
  @param[in] Size  Volume length in bytes.

  @retval EFI_SUCCESS  The protocols were installed.
**/
STATIC
EFI_STATUS
Publish (
  IN UINT64  Base,
  IN UINT64  Size
  )
{
  EFI_STATUS                Status;
  EFI_HANDLE                Handle;
  VENDOR_DEVICE_PATH        *Vendor;
  EFI_DEVICE_PATH_PROTOCOL  *End;

  mVolumeBase             = Base;
  mMedia.MediaId          = 1;
  mMedia.RemovableMedia   = FALSE;
  mMedia.MediaPresent     = TRUE;
  mMedia.LogicalPartition = FALSE;
  mMedia.ReadOnly         = TRUE;
  mMedia.WriteCaching     = FALSE;
  mMedia.BlockSize        = TB375FC_BLOCK_SIZE;
  mMedia.IoAlign          = 1;
  mMedia.LastBlock        = Size / TB375FC_BLOCK_SIZE - 1;

  Vendor = (VENDOR_DEVICE_PATH *)mRawDevicePath;
  Vendor->Header.Type      = HARDWARE_DEVICE_PATH;
  Vendor->Header.SubType   = HW_VENDOR_DP;
  Vendor->Header.Length[0] = (UINT8)sizeof (VENDOR_DEVICE_PATH);
  Vendor->Header.Length[1] = 0;
  CopyGuid (&Vendor->Guid, &gEfiCallerIdGuid);

  End = (EFI_DEVICE_PATH_PROTOCOL *)(mRawDevicePath + sizeof (VENDOR_DEVICE_PATH));
  End->Type      = END_DEVICE_PATH_TYPE;
  End->SubType   = END_ENTIRE_DEVICE_PATH_SUBTYPE;
  End->Length[0] = (UINT8)sizeof (EFI_DEVICE_PATH_PROTOCOL);
  End->Length[1] = 0;

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  (EFI_DEVICE_PATH_PROTOCOL *)mRawDevicePath,
                  &gEfiBlockIoProtocolGuid,
                  &mBlockIo,
                  NULL
                  );

  DEBUG ((
    DEBUG_ERROR,
    "TB375FC: payload volume 0x%lx (%lu bytes) -> block device (%r)\n",
    Base,
    Size,
    Status
    ));

  return Status;
}

/**
  Read blocks from the located payload volume.
**/
STATIC
EFI_STATUS
EFIAPI
RamDiskReadBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  OUT VOID                  *Buffer
  )
{
  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (MediaId != mMedia.MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if ((BufferSize % TB375FC_BLOCK_SIZE) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  if ((Lba > mMedia.LastBlock) || ((BufferSize / TB375FC_BLOCK_SIZE) > (mMedia.LastBlock + 1 - Lba))) {
    return EFI_INVALID_PARAMETER;
  }

  CopyMem (Buffer, (VOID *)(UINTN)(mVolumeBase + Lba * TB375FC_BLOCK_SIZE), BufferSize);
  return EFI_SUCCESS;
}

/**
  Write blocks: the payload volume is read-only.
**/
STATIC
EFI_STATUS
EFIAPI
RamDiskWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

/**
  Flush the block device: nothing to do for RAM.
**/
STATIC
EFI_STATUS
EFIAPI
RamDiskFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;
}

/**
  Locate the payload FAT volume and publish it.

  @param[in] ImageHandle  Standard entry parameter.
  @param[in] SystemTable  Standard entry parameter.

  @retval EFI_SUCCESS    A volume was published.
  @retval EFI_NOT_FOUND  No FAT volume labelled TB375FC is in DRAM.
**/
EFI_STATUS
EFIAPI
Tb375fcRamDiskEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS            Status;
  EFI_MEMORY_DESCRIPTOR *Map;
  UINTN                 MapSize;
  UINTN                 MapKey;
  UINTN                 DescriptorSize;
  UINT32                DescriptorVersion;
  UINTN                 Index;
  UINT64                Size;

  /* Fast path: the window the board config and the vendor boot image name. */
  if (IsPayloadFat ((UINTN)TB375FC_RAMDISK_BASE, &Size)) {
    return Publish (TB375FC_RAMDISK_BASE, Size);
  }

  DEBUG ((DEBUG_ERROR, "TB375FC: no FAT volume at 0x%lx, scanning mapped RAM\n", TB375FC_RAMDISK_BASE));

  /*
    Scan only what the page tables actually map. A blind 0x40000000..0x80000000
    sweep takes a translation fault at 0x487C7FFC on this board (measured
    2026-12-07), which ends in an ASSERT dump instead of a menu.
  */
  MapSize = 0;
  Map     = NULL;
  Status  = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescriptorSize, &DescriptorVersion);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    return EFI_NOT_FOUND;
  }

  MapSize += 8 * DescriptorSize;
  Map      = AllocatePool (MapSize);
  if (Map == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescriptorSize, &DescriptorVersion);
  if (EFI_ERROR (Status)) {
    FreePool (Map);
    return Status;
  }

  for (Index = 0; Index < MapSize / DescriptorSize; Index++) {
    EFI_MEMORY_DESCRIPTOR  *Descriptor;
    UINT64                 Start;
    UINT64                 End;
    UINT64                 Address;

    Descriptor = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Index * DescriptorSize);
    if (Descriptor->NumberOfPages == 0) {
      continue;
    }

    switch (Descriptor->Type) {
      case EfiConventionalMemory:
      case EfiLoaderCode:
      case EfiLoaderData:
      case EfiBootServicesCode:
      case EfiBootServicesData:
      case EfiRuntimeServicesCode:
      case EfiRuntimeServicesData:
      case EfiReservedMemoryType:
      case EfiACPIReclaimMemory:
      case EfiACPIMemoryNVS:
        break;
      default:
        /* MMIO and PAL code must not be read as RAM. */
        continue;
    }

    Start = Descriptor->PhysicalStart;
    End   = Start + (Descriptor->NumberOfPages << 12);
    if (Start >= 0x100000000ULL) {
      /* The payload is delivered in the low 4 GiB window. */
      continue;
    }

    if (End > 0x100000000ULL) {
      End = 0x100000000ULL;
    }

    Start = (Start + TB375FC_BLOCK_SIZE - 1) & ~(UINT64)(TB375FC_BLOCK_SIZE - 1);
    for (Address = Start; Address + TB375FC_BLOCK_SIZE <= End; Address += TB375FC_BLOCK_SIZE) {
      if (IsPayloadFat ((UINTN)Address, &Size)) {
        FreePool (Map);
        return Publish (Address, Size);
      }
    }
  }

  FreePool (Map);
  DEBUG ((DEBUG_ERROR, "TB375FC: no payload FAT volume in mapped RAM\n"));
  return EFI_NOT_FOUND;
}
