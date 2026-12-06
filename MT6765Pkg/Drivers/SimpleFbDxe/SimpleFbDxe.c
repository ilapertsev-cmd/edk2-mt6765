#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include "Library/FrameBufferBltLib.h"
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/SerialPortLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <PiDxe.h>
#include <Protocol/GraphicsOutput.h>
#include <Uefi.h>

#include <Configuration/DisplayTrigger.h>

/// Defines
#define VNBYTES(bpix) (1 << (bpix)) / 8
#define VNBITS(bpix) (1 << (bpix))

#define FB_BITS_PER_PIXEL (32)
#define FB_BYTES_PER_PIXEL (FB_BITS_PER_PIXEL / 8)
#define FB_PIXELS_PER_SCANLINE  (736U)

enum video_log2_bpp {
  VIDEO_BPP1 = 0,
  VIDEO_BPP2,
  VIDEO_BPP4,
  VIDEO_BPP8,
  VIDEO_BPP16,
  VIDEO_BPP32,
};

typedef struct {
  VENDOR_DEVICE_PATH DisplayDevicePath;
  EFI_DEVICE_PATH    EndDevicePath;
} DISPLAY_DEVICE_PATH;

DISPLAY_DEVICE_PATH mDisplayDevicePath = {
    {{HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
          (UINT8)(sizeof(VENDOR_DEVICE_PATH)),
          (UINT8)((sizeof(VENDOR_DEVICE_PATH)) >> 8),
      }},
     EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID},
    {END_DEVICE_PATH_TYPE,
     END_ENTIRE_DEVICE_PATH_SUBTYPE,
     {sizeof(EFI_DEVICE_PATH_PROTOCOL), 0}}};

/// Declares

STATIC FRAME_BUFFER_CONFIGURE *mFrameBufferBltLibConfigure;
STATIC UINTN                   mFrameBufferBltLibConfigureSize;
STATIC UINT32                  mFrameBufferPixelsPerScanLine;

STATIC
EFI_STATUS
EFIAPI
DisplayQueryMode(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber,
    OUT UINTN *SizeOfInfo, OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **Info);

STATIC
EFI_STATUS
EFIAPI
DisplaySetMode(IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber);

STATIC
EFI_STATUS
EFIAPI
DisplayBlt(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This,
    IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL *            BltBuffer,
    OPTIONAL IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION BltOperation,
    IN UINTN SourceX, IN UINTN SourceY, IN UINTN DestinationX,
    IN UINTN DestinationY, IN UINTN Width, IN UINTN Height,
    IN UINTN Delta OPTIONAL);

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL mDisplay = {
    DisplayQueryMode, DisplaySetMode, DisplayBlt, NULL};

STATIC
VOID
DisplayDisablePixelAlpha (
    VOID
    )
{
  MmioOr32 (MT6765_OVL_PITCH0, MT6765_OVL_PITCH_CONST_BLEND);
  DEBUG ((EFI_D_INFO,
          "SimpleFbDxe: OVL0 constant blend enabled at 0x%08x\n",
          MT6765_OVL_PITCH0));
}

STATIC
EFI_STATUS
EFIAPI
DisplayQueryMode(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber,
    OUT UINTN *SizeOfInfo, OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **Info)
{
  EFI_STATUS Status;

  if (This == NULL || This->Mode == NULL || SizeOfInfo == NULL || Info == NULL ||
      ModeNumber >= This->Mode->MaxMode) {
    return EFI_INVALID_PARAMETER;
  }

  Status = gBS->AllocatePool(
      EfiBootServicesData, sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION),
      (VOID **)Info);

  if (EFI_ERROR(Status)) {
    return Status;
  }

  *SizeOfInfo                   = sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  (*Info)->Version              = This->Mode->Info->Version;
  (*Info)->HorizontalResolution = This->Mode->Info->HorizontalResolution;
  (*Info)->VerticalResolution   = This->Mode->Info->VerticalResolution;
  (*Info)->PixelFormat          = This->Mode->Info->PixelFormat;
  CopyMem (&(*Info)->PixelInformation,
           &This->Mode->Info->PixelInformation,
           sizeof (EFI_PIXEL_BITMASK));
  (*Info)->PixelsPerScanLine    = This->Mode->Info->PixelsPerScanLine;

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
DisplaySetMode(IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber)
{
  if (This == NULL || This->Mode == NULL || ModeNumber >= This->Mode->MaxMode) {
    return EFI_INVALID_PARAMETER;
  }

  This->Mode->Mode = ModeNumber;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
DisplayBlt(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This,
    IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL *            BltBuffer,
    OPTIONAL IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION BltOperation,
    IN UINTN SourceX, IN UINTN SourceY, IN UINTN DestinationX,
    IN UINTN DestinationY, IN UINTN Width, IN UINTN Height,
    IN UINTN Delta OPTIONAL)
{
  RETURN_STATUS Status;
  EFI_TPL       Tpl;

  // Do not modify BltBuffer, the Reserved byte is not an alpha channel in GOP pixel format and changing it here corrupts callers buffers
  if (mFrameBufferBltLibConfigure == NULL) {
    return EFI_NOT_READY;
  }

  //
  // We have to raise to TPL_NOTIFY, so we make an atomic write to the frame
  // buffer. We would not want a timer based event (Cursor, ...) to come in
  // while we are doing this operation.
  //
  Tpl    = gBS->RaiseTPL(TPL_NOTIFY);
  Status = FrameBufferBlt(
      mFrameBufferBltLibConfigure, BltBuffer, BltOperation, SourceX, SourceY,
      DestinationX, DestinationY, Width, Height, Delta);

  /* The framebuffer is mapped write-back, so clean the cache lines before
   * the display controller (which is not cache-coherent) scans them out.
   * The panel itself is in DSI command mode, so we also have to kick the
   * OVL0 -> RDMA0 -> DSI0 pipeline or the old LK logo stays on screen. */
  if (!RETURN_ERROR(Status)) {
    Mt6765DisplayFlush (
        (UINT32)(UINTN)mDisplay.Mode->FrameBufferBase,
        (UINT32)(mFrameBufferPixelsPerScanLine * FB_BYTES_PER_PIXEL),
        mDisplay.Mode->Info->HorizontalResolution,
        mDisplay.Mode->Info->VerticalResolution);
  }

  gBS->RestoreTPL(Tpl);

  return RETURN_ERROR(Status) ? EFI_INVALID_PARAMETER : EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
SimpleFbDxeInitialize(
    IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_STATUS Status             = EFI_SUCCESS;
  EFI_HANDLE hUEFIDisplayHandle = NULL;

  DEBUG((EFI_D_INFO, "SimpleFbDxe: Initializing FrameBuffer...\n"));

  UINT32 MipiFrameBufferAddr   = FixedPcdGet32(PcdMipiFrameBufferAddress);
  UINT32 MipiFrameBufferWidth  = FixedPcdGet32(PcdMipiFrameBufferWidth);
  UINT32 MipiFrameBufferHeight = FixedPcdGet32(PcdMipiFrameBufferHeight);
  UINT32 LineLength            = FixedPcdGet32(PcdMipiFrameBufferStride);
  UINT32 HwFrameBufferAddr;

  if (MipiFrameBufferAddr == 0 || MipiFrameBufferWidth == 0 || MipiFrameBufferHeight == 0) {
    DEBUG((EFI_D_ERROR, "SimpleFbDxe: Invalid FrameBuffer parameters\n"));
    return EFI_DEVICE_ERROR;
  }

  //
  // LK already programmed DISP_OVL0 layer 0 with the buffer it painted the
  // boot logo into.  Prefer that address: if it disagrees with the compiled in
  // PCD, writing to the PCD would go to memory the display controller never
  // scans out (which looks exactly like a frozen LK logo).
  //
  HwFrameBufferAddr = Mt6765ProbeFrameBuffer ();
  if (HwFrameBufferAddr != 0 && HwFrameBufferAddr != MipiFrameBufferAddr) {
    DEBUG((EFI_D_WARN,
           "SimpleFbDxe: OVL0 scans 0x%08X, PCD says 0x%08X; using hardware value\n",
           HwFrameBufferAddr,
           MipiFrameBufferAddr));
    MipiFrameBufferAddr = HwFrameBufferAddr;
  } else {
    DEBUG((EFI_D_INFO,
           "SimpleFbDxe: OVL0 frame buffer 0x%08X (PCD 0x%08X)\n",
           HwFrameBufferAddr,
           MipiFrameBufferAddr));
  }

  if (MipiFrameBufferWidth != 720 ||
      MipiFrameBufferHeight != 1600 ||
      LineLength != (FB_PIXELS_PER_SCANLINE * FB_BYTES_PER_PIXEL)) {
    DEBUG((EFI_D_WARN,
           "SimpleFbDxe: unexpected dandelion mode: base=0x%08X %ux%u stride=%u\n",
           MipiFrameBufferAddr,
           MipiFrameBufferWidth,
           MipiFrameBufferHeight,
           LineLength));
  }

  // Probe the real framebuffer address and pitch that LK programmed into
  // DISP_OVL0.  The PCD is only a fallback — writing pixels to the wrong
  // physical address shows garbage for one frame and then trips the watchdog.
  //
  UINT32 ProbeAddr   = Mt6765ProbeFrameBuffer ();
  UINT32 ProbePitch  = Mt6765ProbePitch ();

  if (ProbeAddr != 0 && ProbeAddr != MipiFrameBufferAddr) {
    DEBUG ((EFI_D_WARN,
            "SimpleFbDxe: OVL0_ADDR0=0x%08X PCD=0x%08X; using hardware address\n",
            ProbeAddr, MipiFrameBufferAddr));
    MipiFrameBufferAddr = ProbeAddr;
  } else {
    DEBUG ((EFI_D_INFO,
            "SimpleFbDxe: OVL0_ADDR0=0x%08X PCD=0x%08X\n",
            ProbeAddr, MipiFrameBufferAddr));
  }

  if (ProbePitch != 0) {
    LineLength = ProbePitch;
    DEBUG ((EFI_D_INFO,
            "SimpleFbDxe: OVL0_PITCH0=0x%08X -> LineLength=%u\n",
            ProbePitch, LineLength));
  }

  if (MipiFrameBufferWidth != 720 ||
      MipiFrameBufferHeight != 1600 ||
      LineLength != (FB_PIXELS_PER_SCANLINE * FB_BYTES_PER_PIXEL)) {
    DEBUG ((EFI_D_WARN,
            "SimpleFbDxe: unexpected dandelion mode: base=0x%08X %ux%u stride=%u\n",
            MipiFrameBufferAddr,
            MipiFrameBufferWidth,
            MipiFrameBufferHeight,
            LineLength));
  }

  if (mDisplay.Mode == NULL) {
    Status = gBS->AllocatePool(
        EfiBootServicesData, sizeof(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE),
        (VOID **)&mDisplay.Mode);
    ASSERT_EFI_ERROR(Status);
    if (EFI_ERROR(Status)) return Status;
    ZeroMem(mDisplay.Mode, sizeof(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE));
  }

  if (mDisplay.Mode->Info == NULL) {
    Status = gBS->AllocatePool(
        EfiBootServicesData, sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION),
        (VOID **)&mDisplay.Mode->Info);
    ASSERT_EFI_ERROR(Status);
    if (EFI_ERROR(Status)) return Status;
    ZeroMem(mDisplay.Mode->Info, sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION));
  }

  mDisplay.Mode->MaxMode       = 1;
  mDisplay.Mode->Mode          = 0;
  mDisplay.Mode->Info->Version = 0;

  mDisplay.Mode->Info->HorizontalResolution = MipiFrameBufferWidth;
  mDisplay.Mode->Info->VerticalResolution   = MipiFrameBufferHeight;

  UINT64 MinimumLineLength = (UINT64)MipiFrameBufferWidth * FB_BYTES_PER_PIXEL;

  if ((LineLength == 0) ||
      ((LineLength % FB_BYTES_PER_PIXEL) != 0) ||
      ((UINT64)LineLength < MinimumLineLength)) {
    DEBUG((EFI_D_ERROR,
           "SimpleFbDxe: Invalid stride %u for width %u\n",
           LineLength,
           MipiFrameBufferWidth));
    return EFI_DEVICE_ERROR;
  }

  UINTN FrameBufferSize = (UINTN)LineLength * MipiFrameBufferHeight;

  mFrameBufferPixelsPerScanLine = LineLength / FB_BYTES_PER_PIXEL;
  mDisplay.Mode->Info->PixelsPerScanLine = mFrameBufferPixelsPerScanLine;

  // platform fb is laid out as BGRA8888 in a memory
  mDisplay.Mode->Info->PixelFormat = PixelBlueGreenRedReserved8BitPerColor;

  mDisplay.Mode->SizeOfInfo      = sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  mDisplay.Mode->FrameBufferBase = (EFI_PHYSICAL_ADDRESS)MipiFrameBufferAddr;
  mDisplay.Mode->FrameBufferSize = FrameBufferSize;

  DisplayDisablePixelAlpha ();

  //
  // Paint an unmistakable test pattern: dark blue background with a white
  // square in the middle.  If this shows up the GOP path, the frame buffer
  // address and the DSI frame trigger all work; if the Redmi logo stays, the
  // panel is still being fed from somewhere else.
  //
  {
    UINT32 *Row;
    UINT32  X;
    UINT32  Y;
    UINT32  PitchPixels = LineLength / FB_BYTES_PER_PIXEL;

    for (Y = 0; Y < MipiFrameBufferHeight; Y++) {
      Row = (UINT32 *)(UINTN)(mDisplay.Mode->FrameBufferBase + (UINT64)Y * LineLength);
      for (X = 0; X < PitchPixels; X++) {
        Row[X] = 0x00002266U; // BGRA dark blue
      }
    }

    for (Y = 750; Y < 850; Y++) {
      Row = (UINT32 *)(UINTN)(mDisplay.Mode->FrameBufferBase + (UINT64)Y * LineLength);
      for (X = 310; X < 410; X++) {
        Row[X] = 0x00FFFFFFU; // BGRA white
      }
    }
  }

  WriteBackInvalidateDataCacheRange (
    (VOID *)(UINTN)mDisplay.Mode->FrameBufferBase,
    mDisplay.Mode->FrameBufferSize
    );

  // Command mode panel: without this kick nothing is ever transmitted.
  Mt6765DisplayKick (
    (UINT32)MipiFrameBufferAddr,
    LineLength,
    MipiFrameBufferWidth,
    MipiFrameBufferHeight);

  // config blt
  Status = FrameBufferBltConfigure(
      (VOID *)(UINTN)mDisplay.Mode->FrameBufferBase, mDisplay.Mode->Info,
      mFrameBufferBltLibConfigure, &mFrameBufferBltLibConfigureSize);
  if (Status == RETURN_BUFFER_TOO_SMALL) {
    mFrameBufferBltLibConfigure = AllocatePool(mFrameBufferBltLibConfigureSize);
    if (mFrameBufferBltLibConfigure == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }

    Status = FrameBufferBltConfigure(
        (VOID *)(UINTN)mDisplay.Mode->FrameBufferBase, mDisplay.Mode->Info,
        mFrameBufferBltLibConfigure, &mFrameBufferBltLibConfigureSize);
  }
  if (RETURN_ERROR(Status)) {
    DEBUG((EFI_D_ERROR, "SimpleFbDxe: FrameBufferBltConfigure failed: %r\n", Status));
    return EFI_DEVICE_ERROR;
  }

  /* Register handle */
  Status = gBS->InstallMultipleProtocolInterfaces(
      &hUEFIDisplayHandle, &gEfiDevicePathProtocolGuid, &mDisplayDevicePath,
      &gEfiGraphicsOutputProtocolGuid, &mDisplay, NULL);

  ASSERT_EFI_ERROR(Status);

  return Status;
}
