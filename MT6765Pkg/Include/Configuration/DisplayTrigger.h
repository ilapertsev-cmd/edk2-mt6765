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

// DISP_OVL registers
#define MT6765_OVL_EN              (MT6765_DISP_OVL0_BASE + 0x00CU)
#define MT6765_OVL_ROI_SIZE        (MT6765_DISP_OVL0_BASE + 0x020U)
#define MT6765_OVL_DATAPATH_CON    (MT6765_DISP_OVL0_BASE + 0x024U)
#define MT6765_OVL_SRC_CON         (MT6765_DISP_OVL0_BASE + 0x02CU)
#define MT6765_OVL_CON             (MT6765_DISP_OVL0_BASE + 0x030U)
#define MT6765_OVL_ADDR0           (MT6765_DISP_OVL0_BASE + 0x040U)
#define MT6765_OVL_PITCH0          (MT6765_DISP_OVL0_BASE + 0x044U)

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
// Clean the frame buffer out of the CPU cache and re-arm the OVL0 -> RDMA0 ->
// DSI0 pipeline so that the panel latches a new frame.  On dandelion the panel
// runs in DSI command mode: nothing is refreshed until DSI_START is kicked,
// which is why LK's logo stays on screen forever otherwise.
//
STATIC
VOID
Mt6765DisplayKick (
  IN UINT32 FrameBufferBase,
  IN UINT32 Stride,
  IN UINT32 Width,
  IN UINT32 Height
  )
{
  if ((FrameBufferBase == 0) || (Stride == 0) || (Width == 0) || (Height == 0)) {
    return;
  }

  // Layer 0 of OVL0 covers the whole panel and points at our frame buffer.
  MmioWrite32 (MT6765_OVL_ADDR0,
               FrameBufferBase);
  MmioWrite32 (MT6765_OVL_PITCH0,
               (Stride & 0x0FFFFFFFU) | MT6765_OVL_PITCH_CONST_BLEND);
  MmioWrite32 (MT6765_OVL_ROI_SIZE,
               ((Height & 0xFFFFU) << 16) | (Width & 0xFFFFU));
  MmioOr32 (MT6765_OVL_SRC_CON, 0x1U);
  MmioOr32 (MT6765_OVL_EN, 0x1U);

  // RDMA0 fetches the frame from the same address and feeds DSI0.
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

  Mt6765DisplayKick (FrameBufferBase, Stride, Width, Height);
}

#endif // MT6765_DISPLAY_TRIGGER_H
