/** @file
  TB375FC: publish the boot-image ramdisk window as a read-only block device.

  Why this driver exists
  ----------------------
  UniXNURamDiskDxe learns the ramdisk range from the device tree that the vendor
  bootloader hands over in x0, through a GUID HOB that Mu-Silicium SEC is
  supposed to build. On MT6897 that HOB never exists (Sec/AArch64/
  ModuleEntryPoint.S overwrites x0 before the C entry), so the upstream driver
  gives up with "UNIXNURAMDISK: no entry argument HOB" and UniXNU falls back to
  its built-in menu, which has no payload entry.

  The range itself is not a secret on this board: Resources/Configs/tb375fc.toml
  and the stock vendor_boot.img both put the boot-image ramdisk at
  ramdisk_addr 0x66F00000, and scripts/unixnu/bootimg.py writes exactly
  PAYLOAD_BYTES of payload there (board.toml [payload] size_mib = 62).

  This driver therefore publishes that fixed window as a Block I/O device:
  DiskIoDxe -> PartitionDxe -> Fat -> SimpleFileSystem then expose the payload
  volume to UniXNU. If LK loaded the Android vendor ramdisk instead of ours, the
  FAT driver simply finds no filesystem, which is the experiment's answer.

  Keep TB375FC_PAYLOAD_BYTES in step with board.toml [payload] size_mib.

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

STATIC EFI_BLOCK_IO_MEDIA  mMedia;
STATIC UINT8               mRawDevicePath[sizeof (VENDOR_DEVICE_PATH) + sizeof (EFI_DEVICE_PATH_PROTOCOL)];

/**
  Read blocks from the payload window.

  @retval EFI_SUCCESS           The data was read.
  @retval EFI_INVALID_PARAMETER Buffer is NULL or the request is out of range.
  @retval EFI_DEVICE_ERROR      The medium is not present.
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

  CopyMem (Buffer, (VOID *)(UINTN)(TB375FC_RAMDISK_BASE + Lba * TB375FC_BLOCK_SIZE), BufferSize);
  return EFI_SUCCESS;
}

/**
  Write blocks: the payload window is read-only.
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

STATIC EFI_BLOCK_IO_PROTOCOL  mBlockIo = {
  EFI_BLOCK_IO_PROTOCOL_REVISION,
  &mMedia,
  (EFI_BLOCK_RESET)     RamDiskFlushBlocks,
  RamDiskReadBlocks,
  RamDiskWriteBlocks,
  RamDiskFlushBlocks
};

/**
  Install the block device for the payload window.

  @param[in] ImageHandle  Standard entry parameter.
  @param[in] SystemTable  Standard entry parameter.

  @retval EFI_SUCCESS  The block device was published (or already installed).
**/
EFI_STATUS
EFIAPI
Tb375fcRamDiskEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS           Status;
  EFI_HANDLE           Handle;
  VENDOR_DEVICE_PATH   *Vendor;
  EFI_DEVICE_PATH_PROTOCOL  *End;

  mMedia.MediaId          = 1;
  mMedia.RemovableMedia   = FALSE;
  mMedia.MediaPresent     = TRUE;
  mMedia.LogicalPartition = FALSE;
  mMedia.ReadOnly         = TRUE;
  mMedia.WriteCaching     = FALSE;
  mMedia.BlockSize        = TB375FC_BLOCK_SIZE;
  mMedia.IoAlign          = 1;
  mMedia.LastBlock        = TB375FC_PAYLOAD_BYTES / TB375FC_BLOCK_SIZE - 1;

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
    "TB375FC: payload window 0x%lx..0x%lx published as block device (%r)\n",
    TB375FC_RAMDISK_BASE,
    TB375FC_RAMDISK_BASE + TB375FC_PAYLOAD_BYTES,
    Status
    ));

  return Status;
}
