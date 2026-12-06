# Status

The dandelion build uses the 720x1600 LK framebuffer. Its visible width is 720
pixels and its scanline pitch is 736 pixels (2944 bytes). The compile-time base
is `0x7EC50000` (`PcdMipiFrameBufferAddress`), but both SimpleFbDxe and
FrameBufferSerialPortLib first read `DISP_OVL0` layer 0 `ADDR0` and use the
address the display controller is really scanning out, so a wrong constant
cannot leave the panel on a stale frame.

The panel is a DSI **command mode** panel (`nt35695B_fhd_dsi_cmd_auo_rt5081`),
so writing pixels into DRAM is not enough: every refresh also re-arms
`DISP_OVL0` -> `DISP_RDMA0` (0x1400D000, not 0x1400C000 which is `OVL0_2L`) and
pulses `DSI_START` (0x14014000). That logic lives in
`MT6765Pkg/Include/Configuration/DisplayTrigger.h` and is called from every GOP
`Blt` and from the framebuffer console flush. At GOP init the driver paints a
dark blue screen with a white square so the panel state is unambiguous.

BootShim marks its entry with an 8-pixel green stripe at the address recorded in
the stock dtbo (`0x5E605000`); the framebuffer serial library then clears the
screen and flushes text diagnostics in white. SimpleFb and LogoDxe are omitted
because they are unreliable with the MTK framebuffer.

UEFI Fastboot and its WinPE-specific provider have been removed. The platform
now includes a polling, read-only MSDC0 host for eMMC and the standard EDK2
MmcDxe, DiskIoDxe, and PartitionDxe stack. The host rejects MMC block-write,
erase, and EXT_CSD switch commands; it has no write-data path.

WinPeRamDiskDxe finds the GPT partition named `cache`, requires its size to be
432 MiB, and reads the first 320 MiB into the reserved buffer at `0x6AC50000`
in 1 MiB chunks. If PartitionDxe did not publish the partition handle, it
searches the physical disk's primary GPT directly. It validates the FAT32/MBR
layout, registers a RAM disk, and sets `BootNext` to
`\EFI\Boot\bootaa64.efi`. The controller and boot flow still require validation
on the Redmi 9A hardware.

Boot diagnostics report MSDC0 detection, MmcDxe's eMMC initialization status,
the cache partition size and LBA, 64 MiB read progress, FAT32/MBR validation,
and BootNext setup. Register timeouts show `MSDC_INT` and `SDC_STS`.
Initialization or loading errors are shown with their EFI status and pause for
ten seconds before returning control. The ARM generic timer calibration is set
to 13 MHz for this device.

UART works too, but for it, you must first disable FrameBufferSerialLib in MT6765Pkg.dsc

# Building
First, clone EDK2:
```
git clone https://github.com/tianocore/edk2 --recursive -b edk2-stable202302
git clone https://github.com/tianocore/edk2-platforms.git
```
First run `./firstrun.sh` <br>
Then, `./build.sh` <br>
This should make a `boot-uefi.img` to be flashed/booted via Android Fastboot.

# Windows 10 ARM64 WinPE
Install the Windows 10 2004 ADK and its WinPE add-on, then run PowerShell as
Administrator and execute `.\tools\build_winpe.ps1`. The script creates a
320 MiB FAT32 image at `output\winpe.img` with the ARM64 boot files and a
compressed WinPE image.

Write the raw WinPE image to the 432 MiB `cache` partition, then flash the
firmware and reboot from Android Fastboot. This overwrites the existing
contents of `cache`; verify the target device and image before flashing:
```
fastboot flash cache C:\path\to\output\winpe.img
fastboot flash boot C:\path\to\boot-uefi.img
fastboot reboot
```

# Credits
[edk2-exynos7885](https://github.com/sonic011gamer/edk2-exynos7885/) - I based this port on this tree
