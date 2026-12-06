#ifndef MT6765_DISPLAY_TRIGGER_H
#define MT6765_DISPLAY_TRIGGER_H

#include <Library/BaseLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/IoLib.h>

//
// MT6765 (dandelion) display block bases, taken from the stock device tree:
//
//   disp_mutex0@14001000   disp_ovl0@1400b000    disp_ovl0_2l@1400c000
//   disp_rdma0@1400d000    disp_wdma0@1400e000   dsi0@14014000
//
// Note: 0x1400C000 is the second OVL (OVL0_2L), the RDMA used for the
// DSI0 path is DISP_RDMA0 at 0x1400D000.
//
#define MT6765_DISP_OVL0_BASE      (0x1400B000U)
#define MT6765_DISP_OVL0_2L_BASE   (0x1400C000U)
#define MT6765_DISP_RDMA0_BASE     (0x1400D000U)
#define MT6765_DISP_WDMA0_BASE     (0x1400E000U)
#define MT6765_DSI0_BASE           (0x14014000U)
#define MT6765_WDT_BASE            (0x10007000U)

// DISP_OVL registers
#define MT6765_OVL_EN              (MT6765_DISP_OVL0_BASE + 0x00CU)
#define MT6765_OVL_ROI_SIZE        (MT6765_DISP_OVL0_BASE + 0x020U)
#define MT6765_OVL_DATAPATH_CON    (MT6765_DISP_OVL0_BASE + 0x024U)
#define MT6765_OVL_SRC_CON         (MT6765_DISP_OVL0_BASE + 0x02CU)
#define MT6765_OVL_CON             (MT6765_DISP_OVL0_BASE + 0x030U)
#define MT6765_OVL_ADDR0           (MT6765_DISP_OVL0_BASE + 0x040U)
#define MT6765_OVL_PITCH0          (MT6765_DISP_OVL0_BASE + 0x044U)

// WDT registers
#define MT6765_WDT_MODE            (MT6765_WDT_BASE + 0x00U)
#define MT6765_WDT_LENGTH          (MT6765_WDT_BASE + 0x04U)
#define MT6765_WDT_RESTART         (MT6765_WDT_BASE + 0x08U)
#define MT6765_WDT_STATUS          (MT6765_WDT_BASE + 0x0CU)
#define MT6765_WDT_INTERVAL        (MT6765_WDT_BASE + 0x10U)
#define MT6765_WDT_SWSYST          (MT6765_WDT_BASE + 0x14U)
#define MT6765_WDT_NONRST_REG      (MT6765_WDT_BASE + 0x18U)
#define MT6765_WDT_RESTART2        (MT6765_WDT_BASE + 0x1CU)

// DISP_RDMA registers
#define MT6765_RDMA_GLOBAL_CON     (MT6765_DISP_RDMA0_BASE + 0x010U)
#define MT6765_RDMA_SIZE_CON_0     (MT6765_DISP_RDMA0_BASE + 0x014U)
#define MT6765_RDMA_SIZE_CON_1     (MT6765_DISP_RDMA0_BASE + 0x018U)
#define MT6765_RDMA_MEM_START_ADDR (MT6765_DISP_RDMA0_BASE + 0x03CU)
#define MT6765_RDMA_SHADOW_UPDATE  (MT6765_DISP_RDMA0_BASE + 0x074U)

// DSI0 host registers
#define MT6765_DSI_START           (MT6765_DSI0_BASE + 0x000U)
#define MT6765_DSI_CON_CTRL        (MT6765_DSI0_BASE + 0x010U)

// OVL layer-0 pitch: keep LK's scanline pitch, force constant blending so the
// reserved byte of every BGRA pixel is not treated as a real alpha channel.
#define MT6765_OVL_PITCH_CONST_BLEND (1U << 28)
// RDMA global control: engine enable bit.
#define MT6765_RDMA_CON_ENGINE_EN    (1U << 0)

//
// Ask the display controller which frame buffer it is actually scanning out.
// LK programs DISP_OVL0 layer 0 ADDR0 when it paints the boot logo, so reading
// this register tells us the real physical address instead of trusting a
// compile time constant.  Returns 0 when the value does not look like a DRAM
// buffer, in which case the caller falls back to its PCD.
//
STATIC
UINT32
Mt6765ProbeFrameBuffer (
  VOID
  )
{
  UINT32 Addr = MmioRead32 (MT6765_OVL_ADDR0);

  if ((Addr >= 0x4A000000U) && (Addr < 0xC0000000U) && ((Addr & 0x3FU) == 0)) {
    return Addr;
  }

  return 0;
}

//
// Read the pitch that LK programmed into OVL0_PITCH0 (bits [11:0] are the
// bytes-per-scanline; BIT28 is the const-blend bit we set once and leave).
//
STATIC
UINT32 __attribute__((unused))
Mt6765ProbePitch (
  VOID
  )
{
  UINT32 Pitch = MmioRead32 (MT6765_OVL_PITCH0);

  return (Pitch & 0x0FFFU);
}

//
// Clean the frame buffer out of the CPU cache and re-arm the OVL0 -> RDMA0 ->
// DSI0 pipeline so that the panel latches a new frame.  On dandelion the panel
// runs in DSI command mode: nothing is refreshed until DSI_START is kicked,
// which is why LK's logo stays on screen forever otherwise.
//
// NOTE: we do NOT touch OVL0_ADDR0 / OVL0_PITCH0 / OVL0_ROI_SIZE here — LK
// already programmed them with the real framebuffer address and pitch, and
// overwriting them with a (possibly wrong) constant showed garbage for one
// frame and then tripped the MTK watchdog.  Only re-arm RDMA0 and pulse
// DSI_START so the panel latches whatever LK's buffer currently holds.
//
STATIC
VOID
Mt6765DisplayKick (
  IN UINT32 FrameBufferBase
  )
{
  if (FrameBufferBase == 0) {
    return;
  }

  // RDMA0 fetches the frame from the LK framebuffer address.
  MmioWrite32 (MT6765_RDMA_MEM_START_ADDR, FrameBufferBase);
  MmioOr32 (MT6765_RDMA_GLOBAL_CON, MT6765_RDMA_CON_ENGINE_EN);
  // Latch the shadow registers that were just written.
  MmioWrite32 (MT6765_RDMA_SHADOW_UPDATE, 0x1U);

  MemoryFence ();

  // Command mode frame push: each 0 -> 1 transition of DSI_START makes the DSI
  // host transmit the frame currently held by RDMA0.
  MmioWrite32 (MT6765_DSI_START, 0x0U);
  MemoryFence ();
  MmioWrite32 (MT6765_DSI_START, 0x1U);
  MemoryFence ();
}

//
// Full refresh used by GOP Blt paths: push the CPU writes out of the data
// cache first (the display controller is not cache coherent), then kick.
//
STATIC
VOID
Mt6765DisplayFlush (
  IN UINT32 FrameBufferBase,
  IN UINT32 Stride,
  IN UINT32 Width,
  IN UINT32 Height
  )
{
  if ((FrameBufferBase == 0) || (Stride == 0) || (Height == 0)) {
    return;
  }

  WriteBackInvalidateDataCacheRange (
    (VOID *)(UINTN)FrameBufferBase,
    (UINTN)Stride * Height
    );

  Mt6765DisplayKick (FrameBufferBase);
}

//
// MTK hardware watchdog at 0x10007000.  Refresh it so a long stall / flush
// does not cause a reboot back to the LK Redmi logo.
//
STATIC
VOID __attribute__((unused))
Mt6765WatchdogRefresh (
  VOID
  )
{
  MmioWrite32 (MT6765_WDT_RESTART, 0x1971U);
  MmioWrite32 (MT6765_WDT_RESTART2, 0x1971U);
  MemoryFence ();
}

//
// Disable the MTK hardware watchdog so it cannot reboot the phone while UEFI
// is sitting idle.
//
STATIC
VOID __attribute__((unused))
Mt6765WatchdogDisable (
  VOID
  )
{
  MmioWrite32 (MT6765_WDT_MODE, 0x0U);
  MemoryFence ();
}

#endif // MT6765_DISPLAY_TRIGGER_H
