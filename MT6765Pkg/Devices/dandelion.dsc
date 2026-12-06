[Defines]
  PLATFORM_NAME                  = MT6765Pkg
  PLATFORM_GUID                  = 28f1a3bf-193a-47e3-a7b9-5a435eaab2ee
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010019
  OUTPUT_DIRECTORY               = Build/$(PLATFORM_NAME)
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = DEBUG|RELEASE
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = MT6765Pkg/MT6765Pkg.fdf

!include MT6765Pkg/MT6765Pkg.dsc

# Xiaomi Redmi 9A (dandelion), MT6762G / MT6765 family, 2 GB RAM.
#
# Physical DDR on this board starts at 0x40000000 and is 2 GiB long, so the
# last usable byte is 0xBFFFFFFF (top = 0xC0000000).  PcdSystemMemorySize is a
# SIZE, not an end address: 0x80000000 == 2 GiB.  The old 0xC0000000 value
# described a 3 GiB board and made SMBIOS report RAM that does not exist.
#
# The real MMU/HOB map lives in
# MT6765Pkg/Include/Configuration/DeviceMemoryMap.h and must stay inside
# 0x40000000..0xC0000000, keeping ATF/TrustZone, MTK SCP/SSPM and the LK
# framebuffer carve-out reserved.
[PcdsFixedAtBuild.common]
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x40000000
  gArmTokenSpaceGuid.PcdSystemMemorySize|0x80000000

  # Early UEFI workspace (must match DeviceMemoryMap.h)
  gEmbeddedTokenSpaceGuid.PcdPrePiStackBase|0x40C00000
  gEmbeddedTokenSpaceGuid.PcdPrePiStackSize|0x00040000
  gMT6765PkgTokenSpaceGuid.PcdUefiMemPoolBase|0x40D00000
  gMT6765PkgTokenSpaceGuid.PcdUefiMemPoolSize|0x03300000
  gArmTokenSpaceGuid.PcdCpuVectorBaseAddress|0x40C40000

  # 720x1600 visible panel. LK's framebuffer has 736 pixels per scanline
  # (2944 bytes at 32 bpp) at 0x7EC50000; keep visible width separate from pitch.
  # SimpleFbDxe/FrameBufferSerialPortLib additionally read DISP_OVL0 ADDR0 at
  # runtime and prefer that value, so a wrong constant cannot leave the panel
  # showing the stale LK logo.
  gMT6765PkgTokenSpaceGuid.PcdMipiFrameBufferAddress|0x7EC50000
  gMT6765PkgTokenSpaceGuid.PcdMipiFrameBufferWidth|720
  gMT6765PkgTokenSpaceGuid.PcdMipiFrameBufferHeight|1600
  gMT6765PkgTokenSpaceGuid.PcdMipiFrameBufferVisibleWidth|720
  gMT6765PkgTokenSpaceGuid.PcdMipiFrameBufferVisibleHeight|1600
  gMT6765PkgTokenSpaceGuid.PcdMipiFrameBufferPixelBpp|32
  gMT6765PkgTokenSpaceGuid.PcdMipiFrameBufferStride|2944

  # Absolute GIC INTIDs for the ARM generic timer (the DT uses PPI 13/14/11/10).
  gArmTokenSpaceGuid.PcdArmArchTimerSecIntrNum|0x1D
  gArmTokenSpaceGuid.PcdArmArchTimerIntrNum|0x1E
  gArmTokenSpaceGuid.PcdArmArchTimerVirtIntrNum|0x1B
  gArmTokenSpaceGuid.PcdArmArchTimerHypIntrNum|0x1A
