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
// allocate over it.  The LK framebuffer carve-out sits at 0x5e605000, below
// this window.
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

//
// Fallback linear LBA for the cache/userdata partitions taken from the stock
// MT6765_Android_scatter.txt (Redmi 9A, dandelion):
//
//   partition_name: cache
//     linear_start_addr: 0x17d800000  -> LBA 0x17d800000 / 512 = 0x3FB000
//   partition_name: userdata
//     linear_start_addr: 0x198800000  -> LBA 0x198800000 / 512 = 0x3310000
//
// Used when the GPT is not readable: the driver probes these LBAs directly for
// a FAT32 VBR (0x55AA signature) instead of failing Stage 2.
//
#define WINPE_CACHE_LBA_FALLBACK        0x3FB000ULL
#define WINPE_USERDATA_LBA_FALLBACK     0x3310000ULL
#define WINPE_FAT_VBR_SIGNATURE         0xAA55

#endif
