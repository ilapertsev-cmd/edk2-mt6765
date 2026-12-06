#ifndef _DEVICE_MEMORY_MAP_H_
#define _DEVICE_MEMORY_MAP_H_

#include <Library/ArmLib.h>

#define MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT 128

/* Below flag is used for system memory */
#define SYSTEM_MEMORY_RESOURCE_ATTR_CAPABILITIES                               \
  EFI_RESOURCE_ATTRIBUTE_PRESENT | EFI_RESOURCE_ATTRIBUTE_INITIALIZED |        \
      EFI_RESOURCE_ATTRIBUTE_TESTED | EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE |     \
      EFI_RESOURCE_ATTRIBUTE_WRITE_COMBINEABLE |                               \
      EFI_RESOURCE_ATTRIBUTE_WRITE_THROUGH_CACHEABLE |                         \
      EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE |                            \
      EFI_RESOURCE_ATTRIBUTE_EXECUTION_PROTECTABLE

typedef enum { NoHob, AddMem, AddDev, HobOnlyNoCacheSetting, MaxMem } DeviceMemoryAddHob;

#define MEMORY_REGION_NAME_MAX_LENGTH 32

typedef struct {
  CHAR8                        Name[MEMORY_REGION_NAME_MAX_LENGTH];
  EFI_PHYSICAL_ADDRESS         Address;
  UINT64                       Length;
  DeviceMemoryAddHob           HobOption;
  EFI_RESOURCE_TYPE            ResourceType;
  EFI_RESOURCE_ATTRIBUTE_TYPE  ResourceAttribute;
  EFI_MEMORY_TYPE              MemoryType;
  ARM_MEMORY_REGION_ATTRIBUTES ArmAttributes;
} ARM_MEMORY_REGION_DESCRIPTOR_EX, *PARM_MEMORY_REGION_DESCRIPTOR_EX;

#define MEM_RES EFI_RESOURCE_MEMORY_RESERVED
#define MMAP_IO EFI_RESOURCE_MEMORY_MAPPED_IO
#define SYS_MEM EFI_RESOURCE_SYSTEM_MEMORY

#define SYS_MEM_CAP SYSTEM_MEMORY_RESOURCE_ATTR_CAPABILITIES
#define INITIALIZED EFI_RESOURCE_ATTRIBUTE_INITIALIZED
#define WRITE_COMBINEABLE EFI_RESOURCE_ATTRIBUTE_WRITE_COMBINEABLE
#define UNCACHEABLE EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE

#define Reserv EfiReservedMemoryType
#define Conv EfiConventionalMemory
#define BsData EfiBootServicesData
#define BsCode EfiBootServicesCode
#define RtData EfiRuntimeServicesData
#define RtCode EfiRuntimeServicesCode
#define MmIO EfiMemoryMappedIO

#define NS_DEVICE ARM_MEMORY_REGION_ATTRIBUTE_NONSECURE_DEVICE
#define DEVICE ARM_MEMORY_REGION_ATTRIBUTE_NONSECURE_DEVICE
#define WRITE_THROUGH ARM_MEMORY_REGION_ATTRIBUTE_WRITE_THROUGH
#define WRITE_THROUGH_XN ARM_MEMORY_REGION_ATTRIBUTE_WRITE_THROUGH
#define WRITE_BACK ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
#define WRITE_BACK_XN ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
#define UNCACHED_UNBUFFERED ARM_MEMORY_REGION_ATTRIBUTE_UNCACHED_UNBUFFERED
#define UNCACHED_UNBUFFERED_XN ARM_MEMORY_REGION_ATTRIBUTE_UNCACHED_UNBUFFERED

static ARM_MEMORY_REGION_DESCRIPTOR_EX gDeviceMemoryDescriptorEx[] = {
/*      MemLabel,              MemBase,       MemSize,      BuildHob, ResourceType, ResourceAttribute, MemoryType, CacheAttribute */

    /* Everything below 0x40000000 is MMIO (GIC, UART, MSDC, GPIO, PMIC, DSI...),
     * there is no RAM there. */
    { "MMIO Peripherals",      0x00000000, 0x40000000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE        },

    /* Xiaomi Redmi 9A (dandelion) 2 GB DDR: 0x40000000..0xC0000000.
     * Nothing below may describe memory above 0xC0000000. */
    { "HLOS Low",              0x40000000, 0x00C00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN   }, /*   12 MB */

    { "UEFI Stack",            0x40C00000, 0x00040000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN   }, /*  256 KB */
    { "CPU Vectors",           0x40C40000, 0x00010000, AddMem, SYS_MEM, SYS_MEM_CAP, BsCode, WRITE_BACK      }, /*   64 KB */

    { "HLOS Mid",              0x40C50000, 0x06B30000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN   }, /*  107 MB */

    /* MTK SCP/SSPM/MCUPM/DSP carve-outs and ATF/TrustZone (EL3) */
    { "MTK Reserved",          0x47780000, 0x00600000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN   }, /*    6 MB */
    { "ATF Reserved",          0x47D80000, 0x00050000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN   }, /*  320 KB */

    { "HLOS Main",             0x47DD0000, 0x08230000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN   }, /*  130 MB */

    /* BootShim copies the 2 MB FD to 0x50000000; keep the tested 16 MB window */
    { "UEFI FD",               0x50000000, 0x01000000, AddMem, SYS_MEM, SYS_MEM_CAP, BsCode, WRITE_BACK      }, /*   16 MB */

    { "HLOS High",             0x51000000, 0x0D605000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN   }, /*  214 MB */

    /* Preserve the fixed WinPE RAM-disk window for a preloaded image. */
    { "WinPE RAM Disk",        0x6AC50000, 0x14000000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN }, /*  320 MB */

    /*
     * Display carve-outs.  The LK framebuffer has been reported both at
     * 0x7EC50000 (PcdMipiFrameBufferAddress) and at 0x5E605000 (the value the
     * stock dtbo records in atag,videolfb-fb_base_l).  Both are mapped as
     * device memory so that whichever address the controller really scans out
     * is writable, and neither can be handed to the UEFI allocator.
     */
    { "Display Reserved",      0x5E605000, 0x013B0000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_COMBINEABLE   },
    { "Display Reserved High", 0x7EC50000, 0x013B0000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_COMBINEABLE   },

    /* Remainder of HLOS High above the display carve-out. */
    { "HLOS High Tail",        0x5F9B5000, 0x0B29B000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN   }, /*  178 MB */

    /* Upper 1 GB of the 2 GB DDR */
    { "HLOS Extended",         0x80000000, 0x40000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN   }, /*    1 GB */

    /* Terminator for MMU */
    { "Terminator", 0, 0, 0, 0, 0, 0, 0}};

#endif
