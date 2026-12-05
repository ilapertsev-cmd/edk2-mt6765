#ifndef MT6765_WINPE_RAMDISK_H
#define MT6765_WINPE_RAMDISK_H

//
// Fixed window that receives the winpe.img cached on the internal eMMC.
//
//   0x6AC50000 .. 0x7EC50000  = 0x14000000 = 320 MiB
//
// The window is described as EfiReservedMemoryType in
// MT6765Pkg/Include/Configuration/DeviceMemoryMap.h ("WinPE RAM Disk"), so the
// DXE memory map hands it to the OS as reserved memory and macOS/Windows never
// allocate over it.  The LK framebuffer carve-out starts right after the window
// at 0x7EC50000.
//
#define WINPE_RAM_DISK_BASE             0x6AC50000ULL
#define WINPE_RAM_DISK_SIZE             0x14000000ULL

//
// Size of the 'cache' partition that holds winpe.img on the eMMC.  The image
// itself is 320 MiB; the partition is larger (432 MiB) because it is the stock
// Android cache partition.
//
#define WINPE_CACHE_PARTITION_SIZE      0x1B000000ULL
#define WINPE_CACHE_BLOCK_SIZE          512

#endif
