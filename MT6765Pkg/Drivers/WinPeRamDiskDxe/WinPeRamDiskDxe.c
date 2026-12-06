/** @file
  WinPE bootstrap for the Xiaomi Redmi 9A (dandelion, MediaTek MT6765).

  The driver performs three steps and never returns control to the UiApp:

    1. Scan the raw GPT of the physical eMMC BlockIo handle (the handle where
       LogicalPartition == FALSE) for a partition whose UTF-16 name is exactly
       "cache" and whose size is at least 320 MiB, then copy the first 320 MiB
       of that partition into the reserved window at 0x6AC50000 using 1 MiB
       ReadBlocks() transfers.

    2. Try to boot \EFI\Boot\bootaa64.efi through the standard RAM disk path
       (EFI_RAM_DISK_PROTOCOL + FAT driver + LoadImage by device path).

    3. If step 2 fails for any reason, parse the FAT32 file system of the
       image directly in memory, locate \EFI\Boot\bootaa64.efi, copy its
       clusters into a freshly allocated buffer and hand that buffer to
       LoadImage()/StartImage().

  Every failure is reported with the exact EFI_STATUS of the failing stage and
  then the CPU is parked in a stall loop.  Returning to the UiApp is forbidden:
  UiApp clears the screen with ANSI sequences and destroys the diagnostics that
  are needed to debug the next boot stage.

  Copyright (c) 2024, the edk2-mt6765 contributors.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Protocol/GraphicsOutput.h>
#include <Protocol/LoadedImage.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/RamDisk.h>
#include <Protocol/Rng.h>
#include <Protocol/SimpleFileSystem.h>

#include <Uefi/UefiGpt.h>

#include <Configuration/WinPeRamDisk.h>

//
// Partition that holds winpe.img on the internal eMMC.
//
#define WINPE_CACHE_PARTITION_NAME   L"cache"
#define WINPE_GPT_NAME_CHARS         36

//
// The whole image is read with 1 MiB ReadBlocks() transfers (2048 * 512 B).
//
#define WINPE_READ_CHUNK_SIZE        0x00100000U
#define WINPE_READ_CHUNK_BLOCKS      (WINPE_READ_CHUNK_SIZE / WINPE_CACHE_BLOCK_SIZE)
#define WINPE_READ_RETRY_BLOCKS      128
#define WINPE_PROGRESS_INTERVAL      0x04000000ULL
#define WINPE_RAMDISK_BYTES          ((UINT64)WINPE_RAM_DISK_SIZE)
#define WINPE_RAMDISK_SECTORS        (WINPE_RAMDISK_BYTES / WINPE_CACHE_BLOCK_SIZE)

#define WINPE_BOOT_FILE_PATH         L"\\EFI\\Boot\\bootaa64.efi"

//
// Diagnostics.
//
#define WINPE_DIAG_BYTES             16
#define WINPE_DIAG_BUFFER_CHARS      320

//
// The Redmi 9A panel has a notch at the top edge.  Start every WinPE log and
// the CPU exception dump below it so the first lines are never hidden.
//
#define WINPE_CONSOLE_TOP_MARGIN     15
#define WINPE_CONSOLE_LOG_MAX_ROW    40
#define WINPE_CONSOLE_GLYPH_WIDTH    8
#define WINPE_CONSOLE_GLYPH_HEIGHT   19

//
// Graphical progress bar geometry and colours (720x1600 Redmi 9A panel).
//
#define WINPE_FB_DEFAULT_WIDTH       720U
#define WINPE_FB_DEFAULT_HEIGHT      1600U
#define WINPE_PROGRESS_BAR_WIDTH     500U
#define WINPE_PROGRESS_BAR_HEIGHT    30U
#define WINPE_PROGRESS_BORDER_PX     2U
#define WINPE_PROGRESS_STATUS_GAP    12U
#define WINPE_PROGRESS_STATUS_H      64U

//
// FAT32 parser limits.
//
#define WINPE_LFN_MAX_CHARS          260
#define WINPE_LFN_MAX_ENTRIES        20
#define WINPE_FAT_MAX_FILE_SIZE      0x08000000U
#define WINPE_FAT_MIN_CLUSTERS       512

//
// Polling parameters.
//
#define WINPE_HALT_STALL_US          1000000U
#define WINPE_DISK_RETRIES           5U

#define WINPE_FAT_END_OF_CHAIN       0x0FFFFFFFU
#define WINPE_FAT_ENTRY_MASK         0x0FFFFFFFU
#define WINPE_FAT_ATTR_LFN           0x0F
#define WINPE_FAT_ATTR_VOLUME_ID     0x08
#define WINPE_FAT_ATTR_DIRECTORY     0x10

//
// GIC redistributor base used by the ACPI MADT.  WINPE_GICR_BASE must match
// gArmTokenSpaceGuid.PcdGicRedistributorsBase in MT6765Pkg.dsc and the device
// tree of the Redmi 9A (/interrupt-controller@0c000000): 0x0C100000, 2 MiB.
// 0x0C080000 is not a redistributor frame and makes Windows read a bogus
// GICC.GicRBase from the MADT.
//
#define WINPE_GICR_BASE              0x0C100000ULL
#define WINPE_GICR_TYPER_OFFSET      0x0008

STATIC BOOLEAN                          mSerialFallback;
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL     *mGop;
STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *mActiveConOut;

//
// Console/serial text output.  Output is plain 8-bit ASCII / UTF-16 text; no
// ANSI escape sequences are ever emitted from this driver.
//

/**
  Locate the GOP protocol and, when available, the GraphicsConsole SimpleTextOut
  attached to the same handle.
**/
STATIC
VOID
WinPeEnsureDisplayProtocols (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *GopHandles;
  UINTN       HandleCount;
  UINTN       Index;

  if ((mGop != NULL) && (mActiveConOut != NULL)) {
    return;
  }

  GopHandles  = NULL;
  HandleCount = 0;
  Status      = gBS->LocateHandleBuffer (
                       ByProtocol,
                       &gEfiGraphicsOutputProtocolGuid,
                       NULL,
                       &HandleCount,
                       &GopHandles
                       );
  if (!EFI_ERROR (Status) && (GopHandles != NULL)) {
    for (Index = 0; Index < HandleCount; Index++) {
      if (mGop == NULL) {
        gBS->HandleProtocol (
               GopHandles[Index],
               &gEfiGraphicsOutputProtocolGuid,
               (VOID **)&mGop
               );
      }

      if (mActiveConOut == NULL) {
        gBS->HandleProtocol (
               GopHandles[Index],
               &gEfiSimpleTextOutProtocolGuid,
               (VOID **)&mActiveConOut
               );
      }

      if ((mGop != NULL) && (mActiveConOut != NULL)) {
        break;
      }
    }

    FreePool (GopHandles);
  }

  if (mGop == NULL) {
    gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mGop);
  }

  if ((mActiveConOut == NULL) && (gST != NULL) && (gST->ConOut != NULL)) {
    UINTN  Columns;
    UINTN  Rows;

    Columns = 0;
    Rows    = 0;
    if ((gST->ConOut->Mode != NULL) &&
        !EFI_ERROR (gST->ConOut->QueryMode (gST->ConOut, gST->ConOut->Mode->Mode, &Columns, &Rows)) &&
        (Rows > 25))
    {
      mActiveConOut = gST->ConOut;
    }
  }
}

/**
  Fill a screen rectangle with a solid colour using GOP VideoFill.
**/
STATIC
VOID
WinPeGopFillRect (
  IN UINTN  X,
  IN UINTN  Y,
  IN UINTN  Width,
  IN UINTN  Height,
  IN UINT8  Red,
  IN UINT8  Green,
  IN UINT8  Blue
  )
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Pixel;
  UINTN                          ScreenWidth;
  UINTN                          ScreenHeight;

  WinPeEnsureDisplayProtocols ();
  if ((mGop == NULL) || (Width == 0) || (Height == 0)) {
    return;
  }

  ScreenWidth  = WINPE_FB_DEFAULT_WIDTH;
  ScreenHeight = WINPE_FB_DEFAULT_HEIGHT;
  if ((mGop->Mode != NULL) && (mGop->Mode->Info != NULL)) {
    ScreenWidth  = mGop->Mode->Info->HorizontalResolution;
    ScreenHeight = mGop->Mode->Info->VerticalResolution;
  }

  if ((X >= ScreenWidth) || (Y >= ScreenHeight)) {
    return;
  }

  if ((X + Width) > ScreenWidth) {
    Width = ScreenWidth - X;
  }

  if ((Y + Height) > ScreenHeight) {
    Height = ScreenHeight - Y;
  }

  Pixel.Blue     = Blue;
  Pixel.Green    = Green;
  Pixel.Red      = Red;
  Pixel.Reserved = 0;

  mGop->Blt (
          mGop,
          &Pixel,
          EfiBltVideoFill,
          0,
          0,
          X,
          Y,
          Width,
          Height,
          0
          );
}

/**
  Clear the entire display to solid black via GOP Blt and clear ConOut.
**/
STATIC
VOID
WinPeClearDisplayBlack (
  VOID
  )
{
  UINTN  Width;
  UINTN  Height;

  WinPeEnsureDisplayProtocols ();

  Width  = WINPE_FB_DEFAULT_WIDTH;
  Height = WINPE_FB_DEFAULT_HEIGHT;
  if ((mGop != NULL) && (mGop->Mode != NULL) && (mGop->Mode->Info != NULL)) {
    Width  = mGop->Mode->Info->HorizontalResolution;
    Height = mGop->Mode->Info->VerticalResolution;
  }

  WinPeGopFillRect (0, 0, Width, Height, 0, 0, 0);

  if ((gST != NULL) && (gST->ConOut != NULL)) {
    gST->ConOut->ClearScreen (gST->ConOut);
  }

  if ((mActiveConOut != NULL) && ((gST == NULL) || (mActiveConOut != gST->ConOut))) {
    mActiveConOut->ClearScreen (mActiveConOut);
  }
}

/**
  Write a NUL terminated UTF-16 string to the console, falling back to the
  serial port with strictly 8-bit ASCII bytes when ConOut is unusable.

  @param[in] Text  String to write.
**/
STATIC
VOID
WinPeWriteText (
  IN CONST CHAR16  *Text
  )
{
  EFI_STATUS  Status;
  CHAR16      WideChunk[128];
  CHAR8       Ascii[128];
  UINTN       Count;
  CHAR16      PrevChar;

  if (Text == NULL) {
    return;
  }

  if (!mSerialFallback && (mActiveConOut != NULL)) {
    CONST CHAR16  *Cursor;

    //
    // Keep scrolling diagnostic logs above the centered progress bar.
    //
    if ((mActiveConOut->Mode != NULL) &&
        (mActiveConOut->Mode->CursorRow >= (INT32)WINPE_CONSOLE_LOG_MAX_ROW))
    {
      WinPeGopFillRect (
        0,
        WINPE_CONSOLE_TOP_MARGIN * WINPE_CONSOLE_GLYPH_HEIGHT,
        WINPE_FB_DEFAULT_WIDTH,
        (WINPE_CONSOLE_LOG_MAX_ROW - WINPE_CONSOLE_TOP_MARGIN) * WINPE_CONSOLE_GLYPH_HEIGHT,
        0,
        0,
        0
        );
      mActiveConOut->SetCursorPosition (mActiveConOut, 0, WINPE_CONSOLE_TOP_MARGIN);
    }

    Cursor   = Text;
    PrevChar = L'\0';
    Status   = EFI_SUCCESS;

    while (*Cursor != L'\0') {
      Count = 0;
      while ((*Cursor != L'\0') && (Count < (ARRAY_SIZE (WideChunk) - 2))) {
        if ((*Cursor == L'\n') && (PrevChar != L'\r')) {
          WideChunk[Count++] = L'\r';
        }

        WideChunk[Count++] = *Cursor;
        PrevChar           = *Cursor;
        Cursor++;
      }

      WideChunk[Count] = L'\0';
      Status = mActiveConOut->OutputString (mActiveConOut, WideChunk);
      if (EFI_ERROR (Status)) {
        break;
      }
    }

    if (!EFI_ERROR (Status)) {
      return;
    }

    mSerialFallback = TRUE;
    SerialPortInitialize ();
  }

  PrevChar = L'\0';
  while (*Text != L'\0') {
    Count = 0;
    while ((*Text != L'\0') && (Count < (ARRAY_SIZE (Ascii) - 2))) {
      if ((*Text == L'\n') && (PrevChar != L'\r')) {
        Ascii[Count++] = '\r';
      }

      Ascii[Count++] = (*Text <= 0x7F) ? (CHAR8)(*Text) : '?';
      PrevChar       = *Text;
      Text++;
    }

    Ascii[Count] = '\0';
    SerialPortWrite ((UINT8 *)Ascii, Count);
  }
}

/**
  Write a strictly 8-bit ASCII string using WinPeWriteText/SerialPortWrite.
**/
STATIC
VOID
WinPeWriteAscii (
  IN CONST CHAR8  *Text
  )
{
  CHAR16  Wide[WINPE_DIAG_BUFFER_CHARS];
  UINTN   Index;

  if (Text == NULL) {
    return;
  }

  if (mSerialFallback || (mActiveConOut == NULL)) {
    CHAR8  Ascii[128];
    UINTN  Count;
    CHAR8  PrevChar;

    PrevChar = '\0';
    while (*Text != '\0') {
      Count = 0;
      while ((*Text != '\0') && (Count < (ARRAY_SIZE (Ascii) - 2))) {
        if ((*Text == '\n') && (PrevChar != '\r')) {
          Ascii[Count++] = '\r';
        }

        Ascii[Count++] = (((UINT8)*Text) <= 0x7F) ? *Text : '?';
        PrevChar       = *Text;
        Text++;
      }

      Ascii[Count] = '\0';
      SerialPortWrite ((UINT8 *)Ascii, Count);
    }

    return;
  }

  Index = 0;
  while ((Text[Index] != '\0') && (Index < (ARRAY_SIZE (Wide) - 1))) {
    Wide[Index] = (((UINT8)Text[Index]) <= 0x7F) ? (CHAR16)(UINT8)Text[Index] : L'?';
    Index++;
  }

  Wide[Index] = L'\0';
  WinPeWriteText (Wide);
}

/**
  Formatted text output.

  @param[in] Format  PrintLib format string (printf style).
  @param[in] ...     Format arguments.
**/
STATIC
VOID
WinPePrint (
  IN CONST CHAR16  *Format,
  ...
  )
{
  VA_LIST  Marker;
  CHAR16   Buffer[WINPE_DIAG_BUFFER_CHARS];

  VA_START (Marker, Format);
  UnicodeVSPrint (Buffer, sizeof (Buffer), Format, Marker);
  VA_END (Marker);

  WinPeWriteText (Buffer);
}

/**
  Park the CPU forever.  Returning to the UiApp is never acceptable because
  UiApp repaints the screen with ANSI colour sequences.

  @param[in] Reason  Human readable reason for the halt.
**/
STATIC
VOID
WinPeHalt (
  IN CONST CHAR16  *Reason
  )
{
  WinPePrint (L"\n==============================================\n");
  WinPePrint (L"*** WINPE BOOTSTRAP HALTED: %s\n", Reason);
  WinPePrint (L"*** The firmware will NOT return to UiApp.\n");
  WinPePrint (L"*** Power cycle the phone to retry.\n");
  WinPePrint (L"==============================================\n");

  while (TRUE) {
    gBS->Stall (WINPE_HALT_STALL_US);
  }
}

/**
  Keep the first lines clear of the panel cutout.
**/
STATIC
VOID
WinPeWriteTopMargin (
  VOID
  )
{
  UINTN  Index;

  for (Index = 0; Index < WINPE_CONSOLE_TOP_MARGIN; Index++) {
    if (!mSerialFallback && (mActiveConOut != NULL)) {
      if (!EFI_ERROR (mActiveConOut->OutputString (mActiveConOut, L"\r\n"))) {
        continue;
      }

      mSerialFallback = TRUE;
      SerialPortInitialize ();
    }

    SerialPortWrite ((UINT8 *)"\r\n", 2);
  }
}

/**
  Select the console, clear it and switch to plain white-on-black text.
**/
STATIC
VOID
WinPePrepareConsole (
  VOID
  )
{
  EFI_STATUS  Status;

  mSerialFallback = TRUE;
  WinPeClearDisplayBlack ();

  if (mActiveConOut == NULL) {
    SerialPortInitialize ();
    WinPeWriteTopMargin ();
    return;
  }

  Status = mActiveConOut->SetMode (mActiveConOut, 0);
  if (!EFI_ERROR (Status)) {
    Status = mActiveConOut->SetAttribute (
                              mActiveConOut,
                              EFI_TEXT_ATTR (EFI_WHITE, EFI_BACKGROUND_BLACK)
                              );
  }

  if (!EFI_ERROR (Status)) {
    Status = mActiveConOut->ClearScreen (mActiveConOut);
  }

  if (EFI_ERROR (Status)) {
    SerialPortInitialize ();
    WinPeWriteTopMargin ();
    return;
  }

  mSerialFallback = FALSE;
  WinPeWriteTopMargin ();
}

/**
  Draw a Windows-style progress bar centered on screen with an 8-bit ASCII
  status line directly underneath.
**/
STATIC
VOID
WinPeDrawProgressInternal (
  IN UINTN        Percent,
  IN CONST CHAR8  *StepText,
  IN BOOLEAN      IsError
  )
{
  CHAR8       StatusLine[WINPE_DIAG_BUFFER_CHARS];
  CHAR16      WideLine[WINPE_DIAG_BUFFER_CHARS];
  UINTN       ScreenWidth;
  UINTN       ScreenHeight;
  UINTN       BarX;
  UINTN       BarY;
  UINTN       BarW;
  UINTN       BarH;
  UINTN       InnerX;
  UINTN       InnerY;
  UINTN       InnerW;
  UINTN       InnerH;
  UINTN       FillW;
  UINTN       Index;
  UINTN       LineLen;
  UINTN       StatusY;
  UINTN       StatusRow;
  UINTN       StatusCol;
  INT32       SavedCol;
  INT32       SavedRow;
  UINT8       FillRed;
  UINT8       FillGreen;
  UINT8       FillBlue;

  if (Percent > 100) {
    Percent = 100;
  }

  if (StepText == NULL) {
    StepText = "";
  }

  WinPeEnsureDisplayProtocols ();

  ScreenWidth  = WINPE_FB_DEFAULT_WIDTH;
  ScreenHeight = WINPE_FB_DEFAULT_HEIGHT;
  if ((mGop != NULL) && (mGop->Mode != NULL) && (mGop->Mode->Info != NULL)) {
    ScreenWidth  = mGop->Mode->Info->HorizontalResolution;
    ScreenHeight = mGop->Mode->Info->VerticalResolution;
  }

  BarW = WINPE_PROGRESS_BAR_WIDTH;
  if ((ScreenWidth > 40) && (BarW > (ScreenWidth - 40))) {
    BarW = ScreenWidth - 40;
  }

  BarH = WINPE_PROGRESS_BAR_HEIGHT;
  BarX = (ScreenWidth > BarW) ? ((ScreenWidth - BarW) / 2) : 0;
  BarY = (ScreenHeight > BarH) ? ((ScreenHeight - BarH) / 2) : 0;

  //
  // White frame (2 px) + black interior + Windows Blue (0x000078D4) or Error
  // Red (0x00D13438) fill.
  //
  WinPeGopFillRect (BarX, BarY, BarW, WINPE_PROGRESS_BORDER_PX, 0xFF, 0xFF, 0xFF);
  WinPeGopFillRect (BarX, BarY + BarH - WINPE_PROGRESS_BORDER_PX, BarW, WINPE_PROGRESS_BORDER_PX, 0xFF, 0xFF, 0xFF);
  WinPeGopFillRect (BarX, BarY, WINPE_PROGRESS_BORDER_PX, BarH, 0xFF, 0xFF, 0xFF);
  WinPeGopFillRect (BarX + BarW - WINPE_PROGRESS_BORDER_PX, BarY, WINPE_PROGRESS_BORDER_PX, BarH, 0xFF, 0xFF, 0xFF);

  WinPeGopFillRect (
    BarX + WINPE_PROGRESS_BORDER_PX,
    BarY + WINPE_PROGRESS_BORDER_PX,
    BarW - (2 * WINPE_PROGRESS_BORDER_PX),
    BarH - (2 * WINPE_PROGRESS_BORDER_PX),
    0x00,
    0x00,
    0x00
    );

  InnerX = BarX + (2 * WINPE_PROGRESS_BORDER_PX);
  InnerY = BarY + (2 * WINPE_PROGRESS_BORDER_PX);
  InnerW = BarW - (4 * WINPE_PROGRESS_BORDER_PX);
  InnerH = BarH - (4 * WINPE_PROGRESS_BORDER_PX);
  FillW  = (InnerW * Percent) / 100;

  if (IsError) {
    FillRed   = 0xD1;
    FillGreen = 0x34;
    FillBlue  = 0x38;
  } else {
    FillRed   = 0x00;
    FillGreen = 0x78;
    FillBlue  = 0xD4;
  }

  if (FillW > 0) {
    WinPeGopFillRect (InnerX, InnerY, FillW, InnerH, FillRed, FillGreen, FillBlue);
  }

  LineLen = AsciiSPrint (StatusLine, sizeof (StatusLine), "[%3u%%] %a", (UINT32)Percent, StepText);

  StatusY = BarY + BarH + WINPE_PROGRESS_STATUS_GAP;
  WinPeGopFillRect (0, StatusY, ScreenWidth, WINPE_PROGRESS_STATUS_H, 0x00, 0x00, 0x00);

  if (!mSerialFallback && (mActiveConOut != NULL) && (mActiveConOut->Mode != NULL)) {
    UINTN  Cols;
    UINTN  Rows;

    SavedCol  = mActiveConOut->Mode->CursorColumn;
    SavedRow  = mActiveConOut->Mode->CursorRow;
    StatusRow = (StatusY + WINPE_CONSOLE_GLYPH_HEIGHT - 1) / WINPE_CONSOLE_GLYPH_HEIGHT;
    Cols      = ScreenWidth / WINPE_CONSOLE_GLYPH_WIDTH;
    Rows      = ScreenHeight / WINPE_CONSOLE_GLYPH_HEIGHT;

    if (!EFI_ERROR (mActiveConOut->QueryMode (mActiveConOut, mActiveConOut->Mode->Mode, &Cols, &Rows)) &&
        (StatusRow >= Rows))
    {
      StatusRow = (Rows > 2) ? (Rows - 2) : 0;
    }

    StatusCol = (Cols > LineLen) ? ((Cols - LineLen) / 2) : 0;

    for (Index = 0; (Index < LineLen) && (Index < (ARRAY_SIZE (WideLine) - 1)); Index++) {
      WideLine[Index] = (((UINT8)StatusLine[Index]) <= 0x7F) ? (CHAR16)(UINT8)StatusLine[Index] : L'?';
    }

    WideLine[Index] = L'\0';

    mActiveConOut->SetAttribute (
                     mActiveConOut,
                     EFI_TEXT_ATTR (IsError ? EFI_LIGHTRED : EFI_WHITE, EFI_BACKGROUND_BLACK)
                     );
    mActiveConOut->SetCursorPosition (mActiveConOut, StatusCol, StatusRow);
    mActiveConOut->OutputString (mActiveConOut, WideLine);
    mActiveConOut->SetAttribute (
                     mActiveConOut,
                     EFI_TEXT_ATTR (EFI_WHITE, EFI_BACKGROUND_BLACK)
                     );
    mActiveConOut->SetCursorPosition (mActiveConOut, (UINTN)SavedCol, (UINTN)SavedRow);
    return;
  }

  AsciiSPrint (StatusLine, sizeof (StatusLine), "[%3u%%] %a\r\n", (UINT32)Percent, StepText);
  WinPeWriteAscii (StatusLine);
}

/**
  Update the Windows-style progress bar and ASCII step label.
**/
STATIC
VOID
WinPeDrawProgress (
  IN UINTN        Percent,
  IN CONST CHAR8  *StepText
  )
{
  WinPeDrawProgressInternal (Percent, StepText, FALSE);
}

/**
  Print every BlockIo handle that DXE currently knows about.
**/
STATIC
VOID
WinPeReportBlockIo (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  EFI_BLOCK_IO_MEDIA     *Media;
  UINTN                  HandleCount;
  UINTN                  Index;
  UINT64                 SizeMiB;

  Handles = NULL;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiBlockIoProtocolGuid,
                   NULL,
                   &HandleCount,
                   &Handles
                   );
  WinPePrint (L"[1] BlockIo handles found: %u (%r)\n", (UINT32)HandleCount, Status);
  if (EFI_ERROR (Status)) {
    if (Handles != NULL) {
      FreePool (Handles);
    }

    return;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (
                         Handles[Index],
                         &gEfiBlockIoProtocolGuid,
                         (VOID **)&BlockIo
                         )))
    {
      continue;
    }

    Media = BlockIo->Media;
    if ((Media == NULL) || (Media->BlockSize == 0)) {
      WinPePrint (L"[1]  #%u: no usable media descriptor\n", (UINT32)Index);
      continue;
    }

    SizeMiB = DivU64x32 (
                MultU64x32 (Media->LastBlock + 1, Media->BlockSize),
                0x00100000
                );
    WinPePrint (
      L"[1]  #%u %s: %Lu MiB, %u B/sector, last LBA %Lu%s\n",
      (UINT32)Index,
      Media->LogicalPartition ? L"partition" : L"disk",
      SizeMiB,
      (UINT32)Media->BlockSize,
      (UINT64)Media->LastBlock,
      Media->MediaPresent ? L"" : L" (NO MEDIA)"
      );
  }

  FreePool (Handles);
}

/**
  Report whether the Windows Boot Manager entropy source is available.

  Windows bootmgfw/bootaa64.efi queries EFI_RNG_PROTOCOL very early.  The
  platform installs PlatformRngDxe before this driver runs, so the line below
  must print EFI_SUCCESS.
**/
STATIC
VOID
WinPeReportRng (
  VOID
  )
{
  EFI_STATUS        Status;
  EFI_RNG_PROTOCOL  *Rng;

  Rng    = NULL;
  Status = gBS->LocateProtocol (&gEfiRngProtocolGuid, NULL, (VOID **)&Rng);
  WinPePrint (L"[0] EFI_RNG_PROTOCOL: %r, instance %p\n", Status, Rng);
}

/**
  Report the identification register of the GIC redistributor that the ACPI
  MADT advertises.  GICR_TYPER is a read-only register at offset 0x0008 of the
  redistributor frame (bits 63:32 hold the affinity, bit 0 is the LAST flag), so
  a bogus base address shows up immediately as 0x0 or 0xFFFF...  instead of a
  HAL_INITIALIZATION_FAILED bugcheck later in Windows.

  The configured base is read (never the alternative one) because EDK2's
  ArmGicDxe already touches this exact register on every boot.
**/
STATIC
VOID
WinPeReportGicRedistributor (
  VOID
  )
{
  UINT64  Typer;

  Typer = MmioRead64 ((UINTN)(WINPE_GICR_BASE + WINPE_GICR_TYPER_OFFSET));

  WinPePrint (
    L"[0] GICR_TYPER @0x%Lx = 0x%Lx (affinity 0x%x, last flag %u)\n",
    (UINT64)(WINPE_GICR_BASE),
    Typer,
    (UINT32)(Typer >> 32),
    (UINT32)(Typer & 1)
    );

  if ((Typer == 0) || (Typer == 0xFFFFFFFFFFFFFFFFULL)) {
    WinPePrint (L"[0] WARNING: no GIC redistributor answers at 0x%Lx.\n", (UINT64)WINPE_GICR_BASE);
    WinPePrint (L"[0] Windows will get invalid GICC.GicRBase values from the MADT.\n");
  }
}

//
// ---------------------------------------------------------------------------
// GPT handling
// ---------------------------------------------------------------------------
//

/**
  Compare the 36 character UTF-16 partition name of a GPT entry with a NUL
  terminated name.  The comparison is exact: the remaining characters of the
  GPT field must be NUL.
**/
STATIC
BOOLEAN
WinPeGptNameEquals (
  IN CONST EFI_PARTITION_ENTRY  *Entry,
  IN CONST CHAR16               *Name
  )
{
  UINTN  Index;
  UINTN  NameLength;

  NameLength = StrLen (Name);
  if (NameLength >= WINPE_GPT_NAME_CHARS) {
    return FALSE;
  }

  for (Index = 0; Index < NameLength; Index++) {
    if (Entry->PartitionName[Index] != Name[Index]) {
      return FALSE;
    }
  }

  for (Index = NameLength; Index < WINPE_GPT_NAME_CHARS; Index++) {
    if (Entry->PartitionName[Index] != L'\0') {
      return FALSE;
    }
  }

  return TRUE;
}

/**
  Return the number of 512 byte sectors covered by a GPT entry, or 0 when the
  entry is inconsistent.
**/
STATIC
UINT64
WinPeGptEntrySectors (
  IN CONST EFI_PARTITION_ENTRY  *Entry
  )
{
  if ((Entry->EndingLBA < Entry->StartingLBA) || (Entry->StartingLBA == 0)) {
    return 0;
  }

  return (UINT64)(Entry->EndingLBA - Entry->StartingLBA) + 1;
}

/**
  Look for the partition named "cache" (>= 320 MiB) in the GPT of the physical
  eMMC.  Only handles with LogicalPartition == FALSE are considered, and only
  a partition whose UTF-16 name is exactly "cache" can ever be selected.

  @param[out] DiskIoOut     Physical disk that owns the partition.
  @param[out] StartLbaOut   First LBA of the "cache" partition.

  @retval EFI_SUCCESS           Cache partition located.
  @retval EFI_NOT_FOUND         No physical disk carries a "cache" partition.
  @retval EFI_COMPROMISED_DATA  The GPT is inconsistent.
**/
STATIC
EFI_STATUS
WinPeFindCachePartition (
  OUT EFI_BLOCK_IO_PROTOCOL  **DiskIoOut,
  OUT EFI_LBA                *StartLbaOut
  )
{
  EFI_STATUS                  Status;
  EFI_STATUS                  DiskStatus;
  EFI_HANDLE                  *Handles;
  EFI_BLOCK_IO_PROTOCOL       *DiskIo;
  EFI_BLOCK_IO_MEDIA          *Media;
  EFI_PARTITION_TABLE_HEADER  *GptHeader;
  EFI_PARTITION_ENTRY         *Entries;
  UINT8                       *Sector;
  UINTN                       HandleCount;
  UINTN                       Index;
  UINTN                       EntryIndex;
  UINTN                       CacheMatches;
  UINT64                      EntryBytes;
  UINT64                      Sectors;
  EFI_LBA                     StartLba;
  BOOLEAN                     Corrupt;
  BOOLEAN                     SeenCacheTooSmall;

  *DiskIoOut   = NULL;
  *StartLbaOut = 0;

  Handles = NULL;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiBlockIoProtocolGuid,
                   NULL,
                   &HandleCount,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status            = EFI_NOT_FOUND;
  Corrupt           = FALSE;
  SeenCacheTooSmall = FALSE;

  for (Index = 0; Index < HandleCount; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (
                         Handles[Index],
                         &gEfiBlockIoProtocolGuid,
                         (VOID **)&DiskIo
                         )))
    {
      continue;
    }

    //
    // Only a whole disk can hold a GPT, and this platform uses 512 byte
    // sectors for the eMMC.
    //
    if ((DiskIo->Media == NULL) ||
        !DiskIo->Media->MediaPresent ||
        DiskIo->Media->LogicalPartition ||
        (DiskIo->Media->BlockSize != WINPE_CACHE_BLOCK_SIZE) ||
        (DiskIo->Media->LastBlock < 33))
    {
      continue;
    }

    Media  = DiskIo->Media;
    Sector = AllocatePool (Media->BlockSize);
    if (Sector == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
      break;
    }

    //
    // LBA 1: the GPT header.
    //
    DiskStatus = DiskIo->ReadBlocks (
                           DiskIo,
                           Media->MediaId,
                           PRIMARY_PART_HEADER_LBA,
                           Media->BlockSize,
                           Sector
                           );
    if (EFI_ERROR (DiskStatus)) {
      FreePool (Sector);
      WinPePrint (L"[2] disk #%u: reading GPT header failed: %r\n", (UINT32)Index, DiskStatus);
      continue;
    }

    GptHeader = (EFI_PARTITION_TABLE_HEADER *)Sector;
    if (GptHeader->Header.Signature != EFI_PTAB_HEADER_ID) {
      FreePool (Sector);
      continue;
    }

    if ((GptHeader->Header.HeaderSize < sizeof (EFI_PARTITION_TABLE_HEADER)) ||
        (GptHeader->Header.HeaderSize > Media->BlockSize) ||
        (GptHeader->MyLBA != PRIMARY_PART_HEADER_LBA) ||
        (GptHeader->NumberOfPartitionEntries == 0) ||
        (GptHeader->NumberOfPartitionEntries > 128) ||
        (GptHeader->SizeOfPartitionEntry != sizeof (EFI_PARTITION_ENTRY)) ||
        (GptHeader->PartitionEntryLBA < (PRIMARY_PART_HEADER_LBA + 1)))
    {
      FreePool (Sector);
      WinPePrint (L"[2] disk #%u: GPT header is inconsistent\n", (UINT32)Index);
      Corrupt = TRUE;
      continue;
    }

    EntryBytes = (UINT64)GptHeader->NumberOfPartitionEntries *
                 GptHeader->SizeOfPartitionEntry;
    if ((EntryBytes == 0) ||
        ((EntryBytes % Media->BlockSize) != 0) ||
        (EntryBytes > EFI_GPT_PART_ENTRY_MIN_SIZE) ||
        (GptHeader->PartitionEntryLBA >
         (Media->LastBlock - (EntryBytes / Media->BlockSize))))
    {
      FreePool (Sector);
      WinPePrint (L"[2] disk #%u: GPT entry array is out of range\n", (UINT32)Index);
      Corrupt = TRUE;
      continue;
    }

    Entries = AllocatePool ((UINTN)EntryBytes);
    if (Entries == NULL) {
      FreePool (Sector);
      Status = EFI_OUT_OF_RESOURCES;
      break;
    }

    //
    // LBA 2..33: the partition entry array.
    //
    DiskStatus = DiskIo->ReadBlocks (
                           DiskIo,
                           Media->MediaId,
                           GptHeader->PartitionEntryLBA,
                           (UINTN)EntryBytes,
                           Entries
                           );
    FreePool (Sector);
    if (EFI_ERROR (DiskStatus)) {
      FreePool (Entries);
      WinPePrint (L"[2] disk #%u: reading GPT entries failed: %r\n", (UINT32)Index, DiskStatus);
      continue;
    }

    CacheMatches = 0;
    StartLba     = 0;

    for (EntryIndex = 0; EntryIndex < GptHeader->NumberOfPartitionEntries; EntryIndex++) {
      if (IsZeroGuid (&Entries[EntryIndex].PartitionTypeGUID)) {
        continue;
      }

      //
      // Only the exact UTF-16 name "cache" is accepted.  There is deliberately
      // no "same size as cache" fallback: picking a random 320 MiB partition
      // (userdata, super, ...) reads the wrong data and bricks the boot.
      //
      if (!WinPeGptNameEquals (&Entries[EntryIndex], WINPE_CACHE_PARTITION_NAME)) {
        continue;
      }

      Sectors = WinPeGptEntrySectors (&Entries[EntryIndex]);
      if (Sectors == 0) {
        WinPePrint (L"[2] disk #%u: 'cache' entry has invalid bounds\n", (UINT32)Index);
        continue;
      }

      if (Sectors < WINPE_RAMDISK_SECTORS) {
        SeenCacheTooSmall = TRUE;
        WinPePrint (
          L"[2] disk #%u: 'cache' is too small: %Lu MiB (need 320 MiB)\n",
          (UINT32)Index,
          DivU64x32 (MultU64x32 (Sectors, WINPE_CACHE_BLOCK_SIZE), 0x00100000)
          );
        continue;
      }

      if (Entries[EntryIndex].EndingLBA > Media->LastBlock) {
        WinPePrint (L"[2] disk #%u: 'cache' entry exceeds the disk\n", (UINT32)Index);
        Corrupt = TRUE;
        continue;
      }

      CacheMatches++;
      if (CacheMatches > 1) {
        WinPePrint (L"[2] disk #%u: duplicate 'cache' partitions\n", (UINT32)Index);
        Corrupt = TRUE;
        break;
      }

      StartLba = Entries[EntryIndex].StartingLBA;
      WinPePrint (
        L"[2] disk #%u: partition 'cache' found at LBA %Lu (%Lu MiB)\n",
        (UINT32)Index,
        (UINT64)StartLba,
        DivU64x32 (MultU64x32 (Sectors, WINPE_CACHE_BLOCK_SIZE), 0x00100000)
        );
    }

    FreePool (Entries);

    if (Corrupt) {
      break;
    }

    if (CacheMatches == 1) {
      *DiskIoOut   = DiskIo;
      *StartLbaOut = StartLba;
      break;
    }
  }

  FreePool (Handles);

  if (*DiskIoOut != NULL) {
    return EFI_SUCCESS;
  }

  if (Status == EFI_OUT_OF_RESOURCES) {
    return Status;
  }

  if (SeenCacheTooSmall) {
    WinPePrint (L"[2] 'cache' exists but no 'cache' partition reaches 320 MiB\n");
  }

  return Corrupt ? EFI_COMPROMISED_DATA : EFI_NOT_FOUND;
}

/**
  Find the cache partition, retrying while DXE is still bringing the eMMC up.
  If GPT parsing fails after retries, fall back to probing known LBAs from the
  stock scatter file (cache @ 0x3FB000, userdata @ 0x3310000) for a FAT32 VBR.
**/
STATIC
EFI_STATUS
WinPeFindCachePartitionWithRetry (
  OUT EFI_BLOCK_IO_PROTOCOL  **DiskIoOut,
  OUT EFI_LBA                *StartLbaOut
  )
{
  EFI_STATUS             Status;
  UINTN                  Attempt;
  EFI_STATUS             DiskStatus;
  EFI_HANDLE             *BlockHandles;
  UINTN                  BlockCount;
  UINTN                  Index;
  EFI_BLOCK_IO_PROTOCOL  *DiskIo;
  UINT8                  VbrSector[WINPE_CACHE_BLOCK_SIZE];
  UINT16                 Signature;

  Status = EFI_NOT_FOUND;
  for (Attempt = 0; Attempt < WINPE_DISK_RETRIES; Attempt++) {
    Status = WinPeFindCachePartition (DiskIoOut, StartLbaOut);
    if (!EFI_ERROR (Status) || (Status == EFI_COMPROMISED_DATA)) {
      return Status;
    }

    WinPePrint (
      L"[2] attempt %u/%u to find 'cache': %r\n",
      (UINT32)(Attempt + 1),
      (UINT32)WINPE_DISK_RETRIES,
      Status
      );
    EfiBootManagerConnectAll ();
    gBS->Stall (WINPE_HALT_STALL_US);
  }

  //
  // Fallback: probe known LBAs from the stock scatter file for a FAT32 VBR.
  //
  WinPePrint (L"[2] GPT search failed, probing fallback LBAs from scatter...\n");

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiBlockIoProtocolGuid,
                  NULL,
                  &BlockCount,
                  &BlockHandles
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < BlockCount; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (
                    BlockHandles[Index],
                    &gEfiBlockIoProtocolGuid,
                    (VOID **)&DiskIo
                    )))
    {
      continue;
    }

    if ((DiskIo->Media == NULL) ||
        !DiskIo->Media->MediaPresent ||
        DiskIo->Media->LogicalPartition ||
        (DiskIo->Media->BlockSize != WINPE_CACHE_BLOCK_SIZE))
    {
      continue;
    }

    //
    // Try cache fallback LBA 0x3FB000.
    //
    if ((DiskIo->Media->LastBlock >= (WINPE_CACHE_LBA_FALLBACK + WINPE_RAMDISK_SECTORS - 1))) {
      DiskStatus = DiskIo->ReadBlocks (
                            DiskIo,
                            DiskIo->Media->MediaId,
                            WINPE_CACHE_LBA_FALLBACK,
                            WINPE_CACHE_BLOCK_SIZE,
                            VbrSector
                            );
      if (!EFI_ERROR (DiskStatus)) {
        Signature = (UINT16)((UINT16)VbrSector[0x1FE] | ((UINT16)VbrSector[0x1FF] << 8));
        WinPePrint (
          L"[2] fallback cache LBA %Lu: signature 0x%04x %s\n",
          (UINT64)WINPE_CACHE_LBA_FALLBACK,
          (UINT32)Signature,
          (Signature == WINPE_FAT_VBR_SIGNATURE) ? L"(FAT32 VBR OK)" : L"(NO 55AA)"
          );
        if (Signature == WINPE_FAT_VBR_SIGNATURE) {
          *DiskIoOut   = DiskIo;
          *StartLbaOut = WINPE_CACHE_LBA_FALLBACK;
          FreePool (BlockHandles);
          WinPePrint (L"[2] using fallback cache LBA %Lu (FAT32 VBR detected)\n", (UINT64)WINPE_CACHE_LBA_FALLBACK);
          return EFI_SUCCESS;
        }
      }
    }

    //
    // Try userdata fallback LBA 0x3310000.
    //
    if ((DiskIo->Media->LastBlock >= (WINPE_USERDATA_LBA_FALLBACK + WINPE_RAMDISK_SECTORS - 1))) {
      DiskStatus = DiskIo->ReadBlocks (
                            DiskIo,
                            DiskIo->Media->MediaId,
                            WINPE_USERDATA_LBA_FALLBACK,
                            WINPE_CACHE_BLOCK_SIZE,
                            VbrSector
                            );
      if (!EFI_ERROR (DiskStatus)) {
        Signature = (UINT16)((UINT16)VbrSector[0x1FE] | ((UINT16)VbrSector[0x1FF] << 8));
        WinPePrint (
          L"[2] fallback userdata LBA %Lu: signature 0x%04x %s\n",
          (UINT64)WINPE_USERDATA_LBA_FALLBACK,
          (UINT32)Signature,
          (Signature == WINPE_FAT_VBR_SIGNATURE) ? L"(FAT32 VBR OK)" : L"(NO 55AA)"
          );
        if (Signature == WINPE_FAT_VBR_SIGNATURE) {
          *DiskIoOut   = DiskIo;
          *StartLbaOut = WINPE_USERDATA_LBA_FALLBACK;
          FreePool (BlockHandles);
          WinPePrint (L"[2] using fallback userdata LBA %Lu (FAT32 VBR detected)\n", (UINT64)WINPE_USERDATA_LBA_FALLBACK);
          return EFI_SUCCESS;
        }
      }
    }
  }

  FreePool (BlockHandles);
  WinPePrint (L"[2] fallback probing also failed\n");
  return EFI_NOT_FOUND;
}

/**
  Copy 320 MiB of the cache partition into 0x6AC50000 with 1 MiB transfers.

  @param[in] DiskIo        Physical disk that carries "cache".
  @param[in] StartingLba   First LBA of "cache".

  @retval EFI_SUCCESS  Image copied.
**/
STATIC
EFI_STATUS
WinPeReadCacheImage (
  IN EFI_BLOCK_IO_PROTOCOL  *DiskIo,
  IN EFI_LBA                StartingLba
  )
{
  EFI_STATUS  Status;
  EFI_STATUS  FallbackStatus;
  UINTN       Blocks;
  UINTN       Offset;
  UINTN       Index;
  UINTN       ChunkBlocks;
  UINT64      NextProgress;

  if ((DiskIo == NULL) || (DiskIo->Media == NULL) ||
      !DiskIo->Media->MediaPresent ||
      (DiskIo->Media->BlockSize != WINPE_CACHE_BLOCK_SIZE))
  {
    return EFI_NO_MEDIA;
  }

  if ((StartingLba > DiskIo->Media->LastBlock) ||
      ((WINPE_RAMDISK_SECTORS - 1) > (DiskIo->Media->LastBlock - StartingLba)))
  {
    return EFI_BAD_BUFFER_SIZE;
  }

  WinPePrint (
    L"[3] reading 320 MiB from LBA %Lu to 0x%Lx in 1 MiB transfers\n",
    (UINT64)StartingLba,
    (UINT64)WINPE_RAM_DISK_BASE
    );

  NextProgress = WINPE_PROGRESS_INTERVAL;

  for (Offset = 0; Offset < (UINTN)WINPE_RAMDISK_BYTES; Offset += WINPE_READ_CHUNK_SIZE) {
    Blocks = WINPE_READ_CHUNK_BLOCKS;
    Status = DiskIo->ReadBlocks (
                       DiskIo,
                       DiskIo->Media->MediaId,
                       StartingLba + (Offset / WINPE_CACHE_BLOCK_SIZE),
                       Blocks * WINPE_CACHE_BLOCK_SIZE,
                       (VOID *)(UINTN)(WINPE_RAM_DISK_BASE + Offset)
                       );
    if (EFI_ERROR (Status)) {
      WinPePrint (
        L"[3] 1 MiB transfer at offset 0x%x failed: %r, retrying in 64 KiB chunks\n",
        (UINT32)Offset,
        Status
        );

      //
      // Some eMMC hosts reject large single transfers; retry the same window
      // with small chunks before giving up.
      //
      for (Index = 0; Index < WINPE_READ_CHUNK_BLOCKS; Index += WINPE_READ_RETRY_BLOCKS) {
        ChunkBlocks = WINPE_READ_RETRY_BLOCKS;
        FallbackStatus = DiskIo->ReadBlocks (
                                   DiskIo,
                                   DiskIo->Media->MediaId,
                                   StartingLba +
                                   ((Offset + (Index * WINPE_CACHE_BLOCK_SIZE)) / WINPE_CACHE_BLOCK_SIZE),
                                   ChunkBlocks * WINPE_CACHE_BLOCK_SIZE,
                                   (VOID *)(UINTN)(WINPE_RAM_DISK_BASE + Offset +
                                                   (Index * WINPE_CACHE_BLOCK_SIZE))
                                   );
        if (EFI_ERROR (FallbackStatus)) {
          WinPePrint (
            L"[3] 64 KiB transfer at offset 0x%x failed: %r\n",
            (UINT32)(Offset + (Index * WINPE_CACHE_BLOCK_SIZE)),
            FallbackStatus
            );
          return FallbackStatus;
        }
      }
    }

    if ((UINT64)(Offset + WINPE_READ_CHUNK_SIZE) == NextProgress) {
      WinPePrint (
        L"[3] read progress: %u/320 MiB\n",
        (UINT32)(NextProgress / 0x00100000)
        );
      NextProgress += WINPE_PROGRESS_INTERVAL;
    }
  }

  WinPePrint (L"[3] cache read completed\n");
  return EFI_SUCCESS;
}

/**
  Show the first 16 bytes of the image plus the MBR signature bytes so it is
  obvious whether real data or zeroes were read from the eMMC.
**/
STATIC
VOID
WinPeDumpImageHeader (
  VOID
  )
{
  CONST UINT8  *Image;
  CHAR16       Line[WINPE_DIAG_BUFFER_CHARS];
  UINTN        Index;
  UINTN        Length;
  UINT16       Signature;
  UINT8        Type;
  UINT32       StartLba;

  Image = (CONST UINT8 *)(UINTN)WINPE_RAM_DISK_BASE;

  Length = 0;
  Length += UnicodeSPrint (Line, sizeof (Line), L"[3] bytes 0x00..0x%02x:", (UINT32)(WINPE_DIAG_BYTES - 1));
  for (Index = 0; Index < WINPE_DIAG_BYTES; Index++) {
    Length += UnicodeSPrint (
                Line + Length,
                sizeof (Line) - (Length * sizeof (CHAR16)),
                L" %02x",
                (UINT32)Image[Index]
                );
  }

  WinPePrint (L"%s\n", Line);

  Signature = (UINT16)((UINT16)Image[0x1FE] | ((UINT16)Image[0x1FF] << 8));
  WinPePrint (
    L"[3] bytes 0x1FE..0x1FF: %02x %02x -> %s\n",
    (UINT32)Image[0x1FE],
    (UINT32)Image[0x1FF],
    (Signature == 0xAA55) ? L"55 AA OK" : L"MISSING (55 AA expected)"
    );

  //
  // Decode the first MBR partition so the FAT32 fallback has a reference
  // point in the log.
  //
  Type     = Image[446 + 4];
  StartLba = (UINT32)Image[446 + 8] |
             ((UINT32)Image[446 + 9] << 8) |
             ((UINT32)Image[446 + 10] << 16) |
             ((UINT32)Image[446 + 11] << 24);
  WinPePrint (
    L"[3] MBR partition[0]: type=0x%02x startLBA=%u\n",
    (UINT32)Type,
    StartLba
    );
}

//
// ---------------------------------------------------------------------------
// Attempt A: boot through the RAM disk protocol and the FAT driver
// ---------------------------------------------------------------------------
//

/**
  Return TRUE when HandlePath starts with Prefix.

  @param[in] HandlePath  Device path of a handle.
  @param[in] Prefix      Device path prefix (without end node).
  @param[in] PrefixSize  Size of the prefix in bytes.
**/
STATIC
BOOLEAN
WinPeDevicePathStartsWith (
  IN EFI_DEVICE_PATH_PROTOCOL  *HandlePath,
  IN EFI_DEVICE_PATH_PROTOCOL  *Prefix,
  IN UINTN                     PrefixSize
  )
{
  if ((HandlePath == NULL) || (Prefix == NULL) || (PrefixSize == 0)) {
    return FALSE;
  }

  if (GetDevicePathSize (HandlePath) < PrefixSize) {
    return FALSE;
  }

  return (BOOLEAN)(CompareMem (HandlePath, Prefix, PrefixSize) == 0);
}

/**
  Connect every controller that lives below the freshly created RAM disk.
**/
STATIC
VOID
WinPeConnectRamDisk (
  IN EFI_DEVICE_PATH_PROTOCOL  *RamDiskPath
  )
{
  EFI_STATUS              Status;
  EFI_HANDLE              *BlockHandles;
  UINTN                   BlockCount;
  UINTN                   BlockIndex;
  UINTN                   PrefixSize;

  if (RamDiskPath == NULL) {
    return;
  }

  PrefixSize = GetDevicePathSize (RamDiskPath);
  if (PrefixSize > sizeof (EFI_DEVICE_PATH_PROTOCOL)) {
    PrefixSize -= sizeof (EFI_DEVICE_PATH_PROTOCOL);
  } else {
    PrefixSize = 0;
  }

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiBlockIoProtocolGuid,
                  NULL,
                  &BlockCount,
                  &BlockHandles
                  );
  if (EFI_ERROR (Status)) {
    return;
  }

  for (BlockIndex = 0; BlockIndex < BlockCount; BlockIndex++) {
    if (WinPeDevicePathStartsWith (
          DevicePathFromHandle (BlockHandles[BlockIndex]),
          RamDiskPath,
          PrefixSize
          ))
    {
      gBS->ConnectController (BlockHandles[BlockIndex], NULL, NULL, TRUE);
    }
  }

  FreePool (BlockHandles);

  //
  // Give PartitionDxe and FatDxe a chance to bind to the new volume.
  //
  EfiBootManagerConnectAll ();
}

/**
  Locate a FAT volume that contains \EFI\Boot\bootaa64.efi.  Volumes that live
  under the RAM disk device path are preferred.

  @param[in]  RamDiskPath   Device path of the RAM disk, or NULL.
  @param[out] VolumeHandle  Handle that exposes the matching file system.
**/
STATIC
EFI_STATUS
WinPeFindBootVolume (
  IN  EFI_DEVICE_PATH_PROTOCOL  *RamDiskPath,
  OUT EFI_HANDLE                *VolumeHandle
  )
{
  EFI_STATUS                       Status;
  EFI_STATUS                       OpenStatus;
  EFI_HANDLE                       *FileSystemHandles;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *FileSystem;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *BootFile;
  UINTN                            HandleCount;
  UINTN                            Index;
  UINTN                            Pass;
  UINTN                            PrefixSize;

  *VolumeHandle = NULL;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &HandleCount,
                  &FileSystemHandles
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  PrefixSize = 0;
  if (RamDiskPath != NULL) {
    PrefixSize = GetDevicePathSize (RamDiskPath);
    if (PrefixSize > sizeof (EFI_DEVICE_PATH_PROTOCOL)) {
      PrefixSize -= sizeof (EFI_DEVICE_PATH_PROTOCOL);
    } else {
      PrefixSize = 0;
    }
  }

  Status = EFI_NOT_FOUND;

  //
  // Pass 0: only volumes below the RAM disk device path.
  // Pass 1: any volume that carries the file (belt and braces).
  //
  for (Pass = 0; (Pass < 2) && (*VolumeHandle == NULL); Pass++) {
    if ((Pass == 0) && (PrefixSize == 0)) {
      continue;
    }

    for (Index = 0; Index < HandleCount; Index++) {
      if (Pass == 0) {
        if (!WinPeDevicePathStartsWith (
               DevicePathFromHandle (FileSystemHandles[Index]),
               RamDiskPath,
               PrefixSize
               ))
        {
          continue;
        }
      }

      if (EFI_ERROR (gBS->HandleProtocol (
                           FileSystemHandles[Index],
                           &gEfiSimpleFileSystemProtocolGuid,
                           (VOID **)&FileSystem
                           )))
      {
        continue;
      }

      Root = NULL;
      if (EFI_ERROR (FileSystem->OpenVolume (FileSystem, &Root)) || (Root == NULL)) {
        continue;
      }

      BootFile    = NULL;
      OpenStatus  = Root->Open (Root, &BootFile, WINPE_BOOT_FILE_PATH, EFI_FILE_MODE_READ, 0);
      Root->Close (Root);
      if (!EFI_ERROR (OpenStatus) && (BootFile != NULL)) {
        BootFile->Close (BootFile);
        *VolumeHandle = FileSystemHandles[Index];
        Status        = EFI_SUCCESS;
        break;
      }

      Status = OpenStatus;
    }
  }

  FreePool (FileSystemHandles);
  return (*VolumeHandle != NULL) ? EFI_SUCCESS : Status;
}

/**
  Verify LoadedImage->DeviceHandle, show 100% progress for 3s, clear the screen
  and start the loaded boot image.  On error, draw a red progress bar with %r
  for 15s.
**/
STATIC
EFI_STATUS
WinPeLaunchLoadedImage (
  IN EFI_HANDLE   LoadedImage,
  IN EFI_HANDLE   ExpectedDeviceHandle,
  IN CONST CHAR8  *LoadTag,
  IN CONST CHAR8  *StartTag
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImageInfo;
  CHAR8                      StatusMsg[WINPE_DIAG_BUFFER_CHARS];
  CHAR16                     *ExitData;
  UINTN                      ExitDataSize;

  LoadedImageInfo = NULL;
  Status = gBS->HandleProtocol (
                  LoadedImage,
                  &gEfiLoadedImageProtocolGuid,
                  (VOID **)&LoadedImageInfo
                  );
  if (EFI_ERROR (Status) || (LoadedImageInfo == NULL)) {
    WinPePrint (L"[%a] LoadedImageProtocol lookup failed: %r\n", LoadTag, Status);
    return EFI_ERROR (Status) ? Status : EFI_INVALID_PARAMETER;
  }

  if ((LoadedImageInfo->DeviceHandle == NULL) && (ExpectedDeviceHandle != NULL)) {
    LoadedImageInfo->DeviceHandle = ExpectedDeviceHandle;
  }

  WinPePrint (
    L"[%a] LoadedImage->DeviceHandle = %p\n",
    LoadTag,
    LoadedImageInfo->DeviceHandle
    );
  if (LoadedImageInfo->DeviceHandle == NULL) {
    WinPePrint (L"[%a] WARNING: LoadedImage->DeviceHandle is NULL\n", LoadTag);
  }

  WinPeDrawProgress (100, "[6] Starting Windows Boot Manager (StartImage)...");
  gBS->Stall (3000000);

  WinPeClearDisplayBlack ();

  __asm volatile ("mrs x0, sctlr_el1\n bic x0, x0, #2\n msr sctlr_el1, x0\n isb" ::: "x0", "memory");

  ExitData     = NULL;
  ExitDataSize = 0;
  Status       = gBS->StartImage (LoadedImage, &ExitDataSize, &ExitData);
  if (ExitData != NULL) {
    FreePool (ExitData);
  }

  WinPePrepareConsole ();
  AsciiSPrint (
    StatusMsg,
    sizeof (StatusMsg),
    "[%a] StartImage returned: %r",
    StartTag,
    Status
    );
  WinPeWriteAscii (StatusMsg);
  WinPeWriteAscii ("\r\n");

  if (EFI_ERROR (Status)) {
    WinPeDrawProgressInternal (100, StatusMsg, TRUE);
  } else {
    WinPeDrawProgress (100, StatusMsg);
  }

  gBS->Stall (15000000);

  return Status;
}

/**
  Attempt A: register the RAM disk, let the FAT driver mount it and load the
  boot application through its device path.
**/
STATIC
EFI_STATUS
WinPeBootViaFileSystem (
  IN EFI_HANDLE  ParentImageHandle
  )
{
  EFI_STATUS                Status;
  EFI_RAM_DISK_PROTOCOL     *RamDisk;
  EFI_DEVICE_PATH_PROTOCOL  *RamDiskPath;
  EFI_DEVICE_PATH_PROTOCOL  *FilePath;
  EFI_HANDLE                VolumeHandle;
  EFI_HANDLE                LoadedImage;

  RamDisk      = NULL;
  RamDiskPath  = NULL;
  VolumeHandle = NULL;
  LoadedImage  = NULL;

  WinPeDrawProgress (80, "[4] Mounting FAT32 RAM disk & checking DeviceHandle...");

  Status = gBS->LocateProtocol (&gEfiRamDiskProtocolGuid, NULL, (VOID **)&RamDisk);
  WinPePrint (L"[A1] LocateProtocol(EFI_RAM_DISK_PROTOCOL): %r\n", Status);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = RamDisk->Register (
                       (UINT64)WINPE_RAM_DISK_BASE,
                       (UINT64)WINPE_RAM_DISK_SIZE,
                       &gEfiVirtualDiskGuid,
                       NULL,
                       &RamDiskPath
                       );
  WinPePrint (
    L"[A2] RamDisk->Register(0x%Lx, 0x%Lx): %r\n",
    (UINT64)WINPE_RAM_DISK_BASE,
    (UINT64)WINPE_RAM_DISK_SIZE,
    Status
    );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (RamDiskPath == NULL) {
    WinPePrint (L"[A2] RamDisk->Register returned no device path\n");
    return EFI_DEVICE_ERROR;
  }

  WinPeConnectRamDisk (RamDiskPath);
  WinPePrint (L"[A3] RAM disk controllers connected\n");

  Status = WinPeFindBootVolume (RamDiskPath, &VolumeHandle);
  WinPePrint (L"[A3] FAT volume with \\EFI\\Boot\\bootaa64.efi: %r\n", Status);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  FilePath = FileDevicePath (VolumeHandle, WINPE_BOOT_FILE_PATH);
  if (FilePath == NULL) {
    WinPePrint (L"[A3] FileDevicePath() failed\n");
    return EFI_OUT_OF_RESOURCES;
  }

  WinPeDrawProgress (90, "[5] Loading \\EFI\\Boot\\bootaa64.efi (LoadImage)...");

  Status = gBS->LoadImage (
                  FALSE,
                  ParentImageHandle,
                  FilePath,
                  NULL,
                  0,
                  &LoadedImage
                  );
  WinPePrint (L"[A4] LoadImage(\\EFI\\Boot\\bootaa64.efi): %r\n", Status);
  FreePool (FilePath);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return WinPeLaunchLoadedImage (LoadedImage, VolumeHandle, "A4", "A5");
}

//
// ---------------------------------------------------------------------------
// Attempt B: in-memory FAT32 parser
// ---------------------------------------------------------------------------
//

typedef struct {
  CONST UINT8    *Image;
  UINT64         ImageSize;
  UINT32         BytesPerSector;
  UINT32         SectorsPerCluster;
  UINT32         ReservedSectors;
  UINT32         NumberOfFats;
  UINT32         FatSizeBytes;
  UINT32         ClusterSize;
  UINT32         RootCluster;
  UINT32         ClusterCount;
  UINT32         MaxCluster;
  UINT64         FatOffset;
  UINT64         DataOffset;
  UINT32         PartitionStartLba;
  UINT32         PartitionType;
} WINPE_FAT32_VOLUME;

/**
  Read a little endian UINT16.
**/
STATIC
UINT16
WinPeReadLe16 (
  IN CONST UINT8  *Buffer
  )
{
  return (UINT16)((UINT16)Buffer[0] | ((UINT16)Buffer[1] << 8));
}

/**
  Read a little endian UINT32.
**/
STATIC
UINT32
WinPeReadLe32 (
  IN CONST UINT8  *Buffer
  )
{
  return (UINT32)Buffer[0] |
         ((UINT32)Buffer[1] << 8) |
         ((UINT32)Buffer[2] << 16) |
         ((UINT32)Buffer[3] << 24);
}

/**
  Return TRUE when Buffer points at a FAT32 boot sector (VBR).
**/
STATIC
BOOLEAN
WinPeLooksLikeFat32Vbr (
  IN CONST UINT8  *Buffer,
  IN UINT64       Available
  )
{
  UINT32  BytesPerSector;
  UINT32  SectorsPerCluster;
  UINT16  ReservedSectors;
  UINT8   NumberOfFats;
  UINT16  RootEntries;
  UINT16  FatSize16;
  UINT32  FatSize32;
  UINT32  RootCluster;

  if (Available < 512) {
    return FALSE;
  }

  if ((Buffer[510] != 0x55) || (Buffer[511] != 0xAA)) {
    return FALSE;
  }

  if ((Buffer[0] != 0xEB) && (Buffer[0] != 0xE9)) {
    return FALSE;
  }

  BytesPerSector    = WinPeReadLe16 (Buffer + 11);
  SectorsPerCluster = Buffer[13];
  ReservedSectors   = WinPeReadLe16 (Buffer + 14);
  NumberOfFats      = Buffer[16];
  RootEntries       = WinPeReadLe16 (Buffer + 17);
  FatSize16         = WinPeReadLe16 (Buffer + 22);
  FatSize32         = WinPeReadLe32 (Buffer + 36);
  RootCluster       = WinPeReadLe32 (Buffer + 44);

  if ((BytesPerSector != 512) && (BytesPerSector != 1024) &&
      (BytesPerSector != 2048) && (BytesPerSector != 4096))
  {
    return FALSE;
  }

  if ((SectorsPerCluster == 0) || ((SectorsPerCluster & (SectorsPerCluster - 1)) != 0) ||
      (SectorsPerCluster > 128))
  {
    return FALSE;
  }

  //
  // FAT32 specific BPB fields.
  //
  if ((ReservedSectors == 0) || (NumberOfFats == 0) || (NumberOfFats > 4) ||
      (RootEntries != 0) || (FatSize16 != 0) || (FatSize32 == 0) ||
      (RootCluster < 2))
  {
    return FALSE;
  }

  return TRUE;
}

/**
  Walk the MBR (or the protective-MBR GPT) and return the byte offset of the
  partition that carries the FAT32 boot sector.

  @param[out] Volume  Receives the partition start LBA and the MBR type.
**/
STATIC
EFI_STATUS
WinPeLocateImagePartition (
  IN OUT WINPE_FAT32_VOLUME  *Volume
  )
{
  CONST UINT8                 *Image;
  CONST UINT8                 *Partition;
  CONST UINT8                 *GptHeaderBytes;
  CONST EFI_PARTITION_ENTRY   *Entries;
  UINTN                       Index;
  UINTN                       GptIndex;
  UINT32                      Type;
  UINT32                      Start;
  UINT32                      Count;
  UINT32                      CandidateStart;
  UINT32                      CandidateType;
  UINT64                      Signature64;
  BOOLEAN                     HaveCandidate;

  Image          = Volume->Image;
  CandidateStart = 0;
  CandidateType  = 0;
  HaveCandidate  = FALSE;

  if ((Image[510] != 0x55) || (Image[511] != 0xAA)) {
    WinPePrint (L"[B1] image has no MBR signature\n");
    return EFI_NOT_FOUND;
  }

  //
  // First pass: only the FAT32 partition types requested by the platform.
  //
  for (Index = 0; Index < 4; Index++) {
    Partition = Image + 446 + (Index * 16);
    Type      = Partition[4];
    Start     = WinPeReadLe32 (Partition + 8);
    Count     = WinPeReadLe32 (Partition + 12);

    if ((Type == 0) || (Count == 0)) {
      continue;
    }

    if (Type == 0xEE) {
      //
      // Protective MBR: the real layout is a GPT.
      //
      GptHeaderBytes = Image + PRIMARY_PART_HEADER_LBA * WINPE_CACHE_BLOCK_SIZE;
      CopyMem (&Signature64, GptHeaderBytes, sizeof (UINT64));
      if (Signature64 != EFI_PTAB_HEADER_ID) {
        continue;
      }

      if ((((EFI_PARTITION_TABLE_HEADER *)GptHeaderBytes)->PartitionEntryLBA == 0) ||
          (((EFI_PARTITION_TABLE_HEADER *)GptHeaderBytes)->SizeOfPartitionEntry !=
           sizeof (EFI_PARTITION_ENTRY)))
      {
        continue;
      }

      Entries = (CONST EFI_PARTITION_ENTRY *)(
                  Image +
                  (((EFI_PARTITION_TABLE_HEADER *)GptHeaderBytes)->PartitionEntryLBA *
                   WINPE_CACHE_BLOCK_SIZE)
                  );

      if ((((UINT64)((EFI_PARTITION_TABLE_HEADER *)GptHeaderBytes)->PartitionEntryLBA *
            WINPE_CACHE_BLOCK_SIZE) +
           (((UINT64)((EFI_PARTITION_TABLE_HEADER *)GptHeaderBytes)->NumberOfPartitionEntries *
             sizeof (EFI_PARTITION_ENTRY)))) > Volume->ImageSize)
      {
        continue;
      }

      //
      // The scan uses its own index: reusing the MBR loop index would abort
      // the walk over the remaining MBR partitions after the GPT branch.
      //
      for (GptIndex = 0; GptIndex < 8; GptIndex++) {
        if (Entries[GptIndex].StartingLBA == 0) {
          continue;
        }

        Start = (UINT32)Entries[GptIndex].StartingLBA;
        if (((UINT64)Start * WINPE_CACHE_BLOCK_SIZE) >= Volume->ImageSize) {
          continue;
        }

        if (WinPeLooksLikeFat32Vbr (
              Image + ((UINT64)Start * WINPE_CACHE_BLOCK_SIZE),
              Volume->ImageSize - ((UINT64)Start * WINPE_CACHE_BLOCK_SIZE)
              ))
        {
          Volume->PartitionStartLba = Start;
          Volume->PartitionType     = 0xEE;
          WinPePrint (L"[B1] GPT partition at LBA %u holds the FAT32 volume\n", Start);
          return EFI_SUCCESS;
        }
      }

      continue;
    }

    if ((Type != 0x0B) && (Type != 0x0C) && (Type != 0xEF)) {
      continue;
    }

    if (((UINT64)Start * WINPE_CACHE_BLOCK_SIZE) >= Volume->ImageSize) {
      continue;
    }

    if (!WinPeLooksLikeFat32Vbr (
           Image + ((UINT64)Start * WINPE_CACHE_BLOCK_SIZE),
           Volume->ImageSize - ((UINT64)Start * WINPE_CACHE_BLOCK_SIZE)
           ))
    {
      continue;
    }

    Volume->PartitionStartLba = Start;
    Volume->PartitionType     = Type;
    WinPePrint (L"[B1] MBR partition at LBA %u (type 0x%02x) holds the FAT32 volume\n", Start, Type);
    return EFI_SUCCESS;
  }

  //
  // Second pass: accept any partition whose boot sector is a FAT32 VBR.  This
  // keeps working if the image was authored with a non standard MBR type, but
  // the volume still has to be a valid FAT32 file system.
  //
  for (Index = 0; Index < 4; Index++) {
    Partition = Image + 446 + (Index * 16);
    Start     = WinPeReadLe32 (Partition + 8);
    Count     = WinPeReadLe32 (Partition + 12);
    Type      = Partition[4];

    if ((Type == 0) || (Count == 0) || (Type == 0xEE)) {
      continue;
    }

    if (((UINT64)Start * WINPE_CACHE_BLOCK_SIZE) >= Volume->ImageSize) {
      continue;
    }

    if (WinPeLooksLikeFat32Vbr (
          Image + ((UINT64)Start * WINPE_CACHE_BLOCK_SIZE),
          Volume->ImageSize - ((UINT64)Start * WINPE_CACHE_BLOCK_SIZE)
          ))
    {
      HaveCandidate     = TRUE;
      CandidateStart    = Start;
      CandidateType     = Type;
      break;
    }
  }

  if (HaveCandidate) {
    Volume->PartitionStartLba = CandidateStart;
    Volume->PartitionType     = CandidateType;
    WinPePrint (
      L"[B1] MBR partition at LBA %u (type 0x%02x) holds the FAT32 volume\n",
      CandidateStart,
      CandidateType
      );
    return EFI_SUCCESS;
  }

  return EFI_NOT_FOUND;
}

/**
  Initialise the FAT32 view of the in-memory image.

  @param[out] Volume  Parsed volume description.
**/
STATIC
EFI_STATUS
WinPeFat32Init (
  OUT WINPE_FAT32_VOLUME  *Volume
  )
{
  EFI_STATUS   Status;
  CONST UINT8  *Image;
  CONST UINT8  *Vbr;
  UINT64       PartitionOffset;
  UINT64       TotalSectors;
  UINT64       FatSectors;
  UINT64       DataSectors;
  UINT64       FatBytes;

  ZeroMem (Volume, sizeof (*Volume));
  Image             = (CONST UINT8 *)(UINTN)WINPE_RAM_DISK_BASE;
  Volume->Image     = Image;
  Volume->ImageSize = WINPE_RAMDISK_BYTES;

  //
  // The image may start straight with the FAT32 VBR (super floppy layout) or
  // with an MBR/GPT.
  //
  if (WinPeLooksLikeFat32Vbr (Image, Volume->ImageSize)) {
    Volume->PartitionStartLba = 0;
    Volume->PartitionType     = 0;
    WinPePrint (L"[B1] image starts with a FAT32 VBR (no MBR)\n");
  } else {
    Status = WinPeLocateImagePartition (Volume);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  PartitionOffset = (UINT64)Volume->PartitionStartLba * WINPE_CACHE_BLOCK_SIZE;
  if ((PartitionOffset + 512) > Volume->ImageSize) {
    return EFI_VOLUME_CORRUPTED;
  }

  Vbr = Image + PartitionOffset;
  if (!WinPeLooksLikeFat32Vbr (Vbr, Volume->ImageSize - PartitionOffset)) {
    return EFI_UNSUPPORTED;
  }

  Volume->BytesPerSector    = WinPeReadLe16 (Vbr + 11);
  Volume->SectorsPerCluster = Vbr[13];
  Volume->ReservedSectors   = WinPeReadLe16 (Vbr + 14);
  Volume->NumberOfFats      = Vbr[16];
  Volume->RootCluster       = WinPeReadLe32 (Vbr + 44);

  TotalSectors = WinPeReadLe16 (Vbr + 19);
  if (TotalSectors == 0) {
    TotalSectors = WinPeReadLe32 (Vbr + 32);
  }

  FatSectors = WinPeReadLe16 (Vbr + 22);
  if (FatSectors == 0) {
    FatSectors = WinPeReadLe32 (Vbr + 36);
  }

  if ((TotalSectors == 0) || (FatSectors == 0)) {
    return EFI_VOLUME_CORRUPTED;
  }

  DataSectors = TotalSectors -
                (UINT64)Volume->ReservedSectors -
                ((UINT64)Volume->NumberOfFats * FatSectors);
  if ((TotalSectors <= ((UINT64)Volume->ReservedSectors +
                        ((UINT64)Volume->NumberOfFats * FatSectors))) ||
      (DataSectors == 0))
  {
    return EFI_VOLUME_CORRUPTED;
  }

  if ((TotalSectors * Volume->BytesPerSector) > (Volume->ImageSize - PartitionOffset)) {
    return EFI_VOLUME_CORRUPTED;
  }

  Volume->ClusterCount = (UINT32)(DataSectors / Volume->SectorsPerCluster);
  if (Volume->ClusterCount < WINPE_FAT_MIN_CLUSTERS) {
    return EFI_UNSUPPORTED;
  }

  Volume->ClusterSize = Volume->SectorsPerCluster * Volume->BytesPerSector;
  Volume->MaxCluster  = Volume->ClusterCount + 1;

  Volume->FatOffset = PartitionOffset +
                      ((UINT64)Volume->ReservedSectors * Volume->BytesPerSector);

  FatBytes = (UINT64)FatSectors * Volume->BytesPerSector;
  if (FatBytes > 0xFFFFFFFFULL) {
    return EFI_VOLUME_CORRUPTED;
  }

  Volume->FatSizeBytes = (UINT32)FatBytes;

  Volume->DataOffset = Volume->FatOffset +
                       ((UINT64)Volume->NumberOfFats * FatBytes);

  if ((Volume->DataOffset + ((UINT64)Volume->ClusterCount * Volume->ClusterSize)) >
      Volume->ImageSize)
  {
    return EFI_VOLUME_CORRUPTED;
  }

  if (Volume->RootCluster > Volume->MaxCluster) {
    return EFI_VOLUME_CORRUPTED;
  }

  WinPePrint (
    L"[B1] BPB: %u B/sector, %u sect/cluster (%u B), %u reserved, %u FATs x %Lu sect, root cluster %u\n",
    Volume->BytesPerSector,
    Volume->SectorsPerCluster,
    Volume->ClusterSize,
    Volume->ReservedSectors,
    Volume->NumberOfFats,
    FatSectors,
    Volume->RootCluster
    );
  WinPePrint (
    L"[B1] FAT at 0x%Lx, data at 0x%Lx, %u clusters, image %Lu MiB\n",
    Volume->FatOffset,
    Volume->DataOffset,
    Volume->ClusterCount,
    DivU64x32 (Volume->ImageSize, 0x00100000)
    );

  return EFI_SUCCESS;
}

/**
  Translate a cluster number into a pointer inside the image.

  @return Pointer to the first byte of the cluster or NULL when out of range.
**/
STATIC
CONST UINT8 *
WinPeClusterPointer (
  IN CONST WINPE_FAT32_VOLUME  *Volume,
  IN UINT32                    Cluster
  )
{
  UINT64  Offset;

  if ((Cluster < 2) || (Cluster > Volume->MaxCluster)) {
    return NULL;
  }

  Offset = Volume->DataOffset +
           ((UINT64)(Cluster - 2) * Volume->ClusterSize);
  if ((Offset + Volume->ClusterSize) > Volume->ImageSize) {
    return NULL;
  }

  return Volume->Image + Offset;
}

/**
  Return the next cluster of a FAT chain, or WINPE_FAT_END_OF_CHAIN.
**/
STATIC
UINT32
WinPeFatNextCluster (
  IN CONST WINPE_FAT32_VOLUME  *Volume,
  IN UINT32                    Cluster
  )
{
  UINT64  Offset;
  UINT32  Value;

  Offset = Volume->FatOffset + ((UINT64)Cluster * 4);
  if ((Offset + 4) > (Volume->FatOffset + Volume->FatSizeBytes)) {
    return WINPE_FAT_END_OF_CHAIN;
  }

  if ((Offset + 4) > Volume->ImageSize) {
    return WINPE_FAT_END_OF_CHAIN;
  }

  Value  = WinPeReadLe32 (Volume->Image + Offset) & WINPE_FAT_ENTRY_MASK;
  if ((Value < 2) || (Value > Volume->MaxCluster) || (Value == 0x0FFFFFF7)) {
    return WINPE_FAT_END_OF_CHAIN;
  }

  return Value;
}

/**
  FAT 8.3 short name checksum used by LFN entries.
**/
STATIC
UINT8
WinPeShortNameChecksum (
  IN CONST UINT8  *Entry
  )
{
  UINT8  Sum;
  UINTN  Index;

  Sum = 0;
  for (Index = 0; Index < 11; Index++) {
    Sum = (UINT8)(((Sum & 1) != 0 ? 0x80 : 0) + (Sum >> 1) + Entry[Index]);
  }

  return Sum;
}

/**
  Case insensitive comparison of two NUL terminated UTF-16 strings (ASCII
  folding only, which is enough for FAT names).
**/
STATIC
BOOLEAN
WinPeNameEquals (
  IN CONST CHAR16  *Left,
  IN CONST CHAR16  *Right
  )
{
  UINTN   Index;
  CHAR16  A;
  CHAR16  B;

  for (Index = 0; ; Index++) {
    A = Left[Index];
    B = Right[Index];

    if ((A >= L'a') && (A <= L'z')) {
      A = (CHAR16)(A - L'a' + L'A');
    }

    if ((B >= L'a') && (B <= L'z')) {
      B = (CHAR16)(B - L'a' + L'A');
    }

    if (A != B) {
      return FALSE;
    }

    if (A == L'\0') {
      return TRUE;
    }
  }
}

/**
  Store the 13 UTF-16 characters of one LFN entry.

  @param[out] Dest   Destination for the first character of the fragment.
  @param[in]  Entry  32 byte long file name entry.
**/
STATIC
VOID
WinPeStoreLfnFragment (
  OUT CHAR16      *Dest,
  IN CONST UINT8  *Entry
  )
{
  UINTN  Index;

  for (Index = 0; Index < 5; Index++) {
    Dest[Index] = (CHAR16)WinPeReadLe16 (Entry + 1 + (Index * 2));
  }

  for (Index = 0; Index < 6; Index++) {
    Dest[5 + Index] = (CHAR16)WinPeReadLe16 (Entry + 14 + (Index * 2));
  }

  Dest[11] = (CHAR16)WinPeReadLe16 (Entry + 28);
  Dest[12] = (CHAR16)WinPeReadLe16 (Entry + 30);
}

/**
  Build the 8.3 name of a directory entry into ShortName.
**/
STATIC
VOID
WinPeBuildShortName (
  IN  CONST UINT8  *Entry,
  OUT CHAR16       *ShortName
  )
{
  CHAR16  Extension[4];
  UINTN   Index;
  UINTN   Length;
  UINTN   ExtensionLength;

  Length           = 0;
  ExtensionLength  = 0;

  for (Index = 0; Index < 8; Index++) {
    if (Entry[Index] == ' ') {
      break;
    }

    ShortName[Length++] = (CHAR16)Entry[Index];
  }

  for (Index = 0; Index < 3; Index++) {
    if (Entry[8 + Index] == ' ') {
      break;
    }

    Extension[ExtensionLength++] = (CHAR16)Entry[8 + Index];
  }

  Extension[ExtensionLength] = L'\0';

  if (ExtensionLength != 0) {
    ShortName[Length++] = L'.';
    for (Index = 0; Index < ExtensionLength; Index++) {
      ShortName[Length++] = Extension[Index];
    }
  }

  ShortName[Length] = L'\0';
}

/**
  Check whether one directory entry matches the target name, taking LFN
  entries into account.

  @param[in] Entry            32 byte directory entry.
  @param[in] LongName         Assembled LFN name, or NULL when there is none.
  @param[in] LongNameChecksum Checksum that was stored in the LFN entries.
  @param[in] Target           Name to look for.

  @return TRUE when the entry describes Target.
**/
STATIC
BOOLEAN
WinPeEntryMatches (
  IN CONST UINT8   *Entry,
  IN CONST CHAR16  *LongName,
  IN UINT8         LongNameChecksum,
  IN CONST CHAR16  *Target
  )
{
  CHAR16  ShortName[16];

  if ((LongName != NULL) && (WinPeShortNameChecksum (Entry) == LongNameChecksum)) {
    if (WinPeNameEquals (LongName, Target)) {
      return TRUE;
    }
  }

  WinPeBuildShortName (Entry, ShortName);
  return WinPeNameEquals (ShortName, Target);
}

/**
  Search one directory (following its cluster chain) for a name.

  @param[in]  Volume            Parsed FAT32 volume.
  @param[in]  DirectoryCluster  First cluster of the directory.
  @param[in]  Target            Name to find (case insensitive).
  @param[out] EntryCluster      First cluster of the entry.
  @param[out] EntrySize         File size in bytes (0 for directories).
  @param[out] EntryAttributes   Raw attribute byte of the entry.
**/
STATIC
EFI_STATUS
WinPeFatFindInDirectory (
  IN  CONST WINPE_FAT32_VOLUME  *Volume,
  IN  UINT32                    DirectoryCluster,
  IN  CONST CHAR16              *Target,
  OUT UINT32                    *EntryCluster,
  OUT UINT32                    *EntrySize,
  OUT UINT8                     *EntryAttributes
  )
{
  CONST UINT8  *Entries;
  CONST UINT8  *Entry;
  CHAR16       LongName[WINPE_LFN_MAX_CHARS + 1];
  UINT32       Cluster;
  UINT32       Sequence;
  UINT32       Expected;
  UINT32       Steps;
  UINTN        Offset;
  UINTN        Index;
  UINT8        Checksum;
  BOOLEAN      LongNameValid;

  if (EntryCluster != NULL) {
    *EntryCluster = 0;
  }

  if (EntrySize != NULL) {
    *EntrySize = 0;
  }

  if (EntryAttributes != NULL) {
    *EntryAttributes = 0;
  }

  ZeroMem (LongName, sizeof (LongName));

  Cluster       = DirectoryCluster;
  Steps         = 0;
  Expected      = 0;
  Checksum      = 0;
  LongNameValid = FALSE;

  while ((Cluster >= 2) && (Cluster <= Volume->MaxCluster)) {
    Entries = WinPeClusterPointer (Volume, Cluster);
    if (Entries == NULL) {
      return EFI_VOLUME_CORRUPTED;
    }

    for (Offset = 0; (Offset + 32) <= Volume->ClusterSize; Offset += 32) {
      Entry = Entries + Offset;

      if (Entry[0] == 0x00) {
        //
        // End of directory.
        //
        return EFI_NOT_FOUND;
      }

      if (Entry[0] == 0xE5) {
        //
        // Deleted entry: any pending LFN run is useless.
        //
        LongNameValid = FALSE;
        Expected      = 0;
        continue;
      }

      if ((Entry[11] & 0x3F) == WINPE_FAT_ATTR_LFN) {
        if ((Entry[0] & 0x40) != 0) {
          //
          // First physical LFN entry of a new name.
          //
          ZeroMem (LongName, sizeof (LongName));
          Expected = (UINT32)(Entry[0] & 0x1F);
          Checksum = Entry[13];
          LongNameValid = FALSE;
        }

        Sequence = (UINT32)(Entry[0] & 0x1F);
        if ((Sequence == 0) || (Sequence > WINPE_LFN_MAX_ENTRIES) ||
            (Expected == 0) || (Entry[13] != Checksum) ||
            (((Sequence - 1) * 13) + 13 > WINPE_LFN_MAX_CHARS))
        {
          LongNameValid = FALSE;
          Expected      = 0;
          continue;
        }

        WinPeStoreLfnFragment (&LongName[(Sequence - 1) * 13], Entry);
        Expected--;

        if (Expected == 0) {
          LongNameValid = TRUE;
          LongName[WINPE_LFN_MAX_CHARS] = L'\0';
          for (Index = 0; Index < WINPE_LFN_MAX_CHARS; Index++) {
            if ((LongName[Index] == L'\0') || (LongName[Index] == (CHAR16)0xFFFF)) {
              LongName[Index] = L'\0';
              break;
            }
          }
        }

        continue;
      }

      if ((Entry[11] & WINPE_FAT_ATTR_VOLUME_ID) != 0) {
        LongNameValid = FALSE;
        Expected      = 0;
        continue;
      }

      if (Entry[0] == '.') {
        LongNameValid = FALSE;
        Expected      = 0;
        continue;
      }

      if (WinPeEntryMatches (Entry, LongNameValid ? LongName : NULL, Checksum, Target)) {
        if (EntryCluster != NULL) {
          *EntryCluster = ((UINT32)WinPeReadLe16 (Entry + 20) << 16) |
                          (UINT32)WinPeReadLe16 (Entry + 26);
        }

        if (EntrySize != NULL) {
          *EntrySize = WinPeReadLe32 (Entry + 28);
        }

        if (EntryAttributes != NULL) {
          *EntryAttributes = Entry[11];
        }

        return EFI_SUCCESS;
      }

      LongNameValid = FALSE;
      Expected      = 0;
    }

    Cluster = WinPeFatNextCluster (Volume, Cluster);
    if (++Steps > Volume->ClusterCount) {
      return EFI_VOLUME_CORRUPTED;
    }
  }

  return EFI_NOT_FOUND;
}

/**
  Copy the cluster chain of a file into a freshly allocated page buffer.

  @param[in]  Volume        Parsed FAT32 volume.
  @param[in]  FirstCluster  First cluster of the file.
  @param[in]  FileSize      Number of bytes to copy.
  @param[out] Buffer        Allocated buffer with the file contents.

  @retval EFI_SUCCESS  File copied completely.
**/
STATIC
EFI_STATUS
WinPeFatReadFile (
  IN  CONST WINPE_FAT32_VOLUME  *Volume,
  IN  UINT32                    FirstCluster,
  IN  UINT32                    FileSize,
  OUT VOID                      **Buffer
  )
{
  CONST UINT8           *ClusterData;
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  PageAddress;
  UINT8                 *Destination;
  UINTN                 Pages;
  UINT32                Cluster;
  UINT32                Steps;
  UINT32                Chunk;
  UINT32                Copied;

  *Buffer = NULL;

  if ((FileSize == 0) || (FileSize > WINPE_FAT_MAX_FILE_SIZE)) {
    return EFI_LOAD_ERROR;
  }

  //
  // The PE image must live in page aligned boot services memory: LoadImage()
  // requires an image buffer that starts on a page boundary.
  //
  Pages = EFI_SIZE_TO_PAGES ((UINTN)FileSize);
  Status = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, Pages, &PageAddress);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Destination = (UINT8 *)(UINTN)PageAddress;
  ZeroMem (Destination, Pages * EFI_PAGE_SIZE);

  Status  = EFI_SUCCESS;
  Cluster = FirstCluster;
  Copied  = 0;
  Steps   = 0;

  while ((Cluster >= 2) && (Cluster <= Volume->MaxCluster) && (Copied < FileSize)) {
    ClusterData = WinPeClusterPointer (Volume, Cluster);
    if (ClusterData == NULL) {
      Status = EFI_VOLUME_CORRUPTED;
      break;
    }

    Chunk = Volume->ClusterSize;
    if (Chunk > (FileSize - Copied)) {
      Chunk = FileSize - Copied;
    }

    CopyMem (Destination + Copied, ClusterData, Chunk);
    Copied += Chunk;

    if (Copied >= FileSize) {
      break;
    }

    Cluster = WinPeFatNextCluster (Volume, Cluster);
    if (++Steps > Volume->ClusterCount) {
      Status = EFI_VOLUME_CORRUPTED;
      break;
    }
  }

  if (Copied != FileSize) {
    Status = EFI_VOLUME_CORRUPTED;
  }

  if (EFI_ERROR (Status)) {
    gBS->FreePages (PageAddress, Pages);
    return Status;
  }

  *Buffer = Destination;
  return EFI_SUCCESS;
}

/**
  Attempt B: parse the FAT32 volume inside the image and boot the file that
  the parser finds.
**/
STATIC
EFI_STATUS
WinPeBootViaFat32Parser (
  IN EFI_HANDLE  ParentImageHandle
  )
{
  EFI_STATUS             Status;
  WINPE_FAT32_VOLUME     Volume;
  UINT32                 EfiCluster;
  UINT32                 BootCluster;
  UINT32                 FileCluster;
  UINT32                 FileSize;
  UINT8                  Attributes;
  UINT8                  *PeBuffer;
  UINTN                  PePages;
  EFI_HANDLE             LoadedImage;
  EFI_HANDLE             VolumeHandle;

  EfiCluster   = 0;
  BootCluster  = 0;
  FileCluster  = 0;
  FileSize     = 0;
  PeBuffer     = NULL;
  PePages      = 0;
  LoadedImage  = NULL;
  VolumeHandle = NULL;

  WinPeDrawProgress (80, "[4] Mounting FAT32 RAM disk & checking DeviceHandle...");

  Status = WinPeFat32Init (&Volume);
  WinPePrint (L"[B1] in-memory FAT32 parser: %r\n", Status);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = WinPeFatFindInDirectory (
             &Volume,
             Volume.RootCluster,
             L"EFI",
             &EfiCluster,
             NULL,
             &Attributes
             );
  WinPePrint (L"[B2] \\EFI -> cluster %u: %r\n", EfiCluster, Status);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((Attributes & WINPE_FAT_ATTR_DIRECTORY) == 0) {
    WinPePrint (L"[B2] \\EFI is not a directory\n");
    return EFI_VOLUME_CORRUPTED;
  }

  Status = WinPeFatFindInDirectory (
             &Volume,
             EfiCluster,
             L"BOOT",
             &BootCluster,
             NULL,
             &Attributes
             );
  WinPePrint (L"[B3] \\EFI\\BOOT -> cluster %u: %r\n", BootCluster, Status);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((Attributes & WINPE_FAT_ATTR_DIRECTORY) == 0) {
    WinPePrint (L"[B3] \\EFI\\BOOT is not a directory\n");
    return EFI_VOLUME_CORRUPTED;
  }

  Status = WinPeFatFindInDirectory (
             &Volume,
             BootCluster,
             L"BOOTAA64.EFI",
             &FileCluster,
             &FileSize,
             &Attributes
             );
  WinPePrint (
    L"[B4] \\EFI\\Boot\\bootaa64.efi -> cluster %u, %u bytes: %r\n",
    FileCluster,
    FileSize,
    Status
    );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (FileCluster < 2) {
    WinPePrint (L"[B4] bootaa64.efi has no data cluster\n");
    return EFI_VOLUME_CORRUPTED;
  }

  Status = WinPeFatReadFile (&Volume, FileCluster, FileSize, (VOID **)&PeBuffer);
  WinPePrint (L"[B5] file clusters copied (%u bytes): %r\n", FileSize, Status);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  PePages = EFI_SIZE_TO_PAGES ((UINTN)FileSize);

  WinPePrint (
    L"[B5] first bytes: %02x %02x (MZ expected)\n",
    (UINT32)PeBuffer[0],
    (UINT32)PeBuffer[1]
    );
  if ((PeBuffer[0] != 'M') || (PeBuffer[1] != 'Z')) {
    WinPePrint (L"[B5] bootaa64.efi is not a PE image\n");
    gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)PeBuffer, PePages);
    return EFI_LOAD_ERROR;
  }

  WinPeDrawProgress (90, "[5] Loading \\EFI\\Boot\\bootaa64.efi (LoadImage)...");

  Status = gBS->LoadImage (
                  FALSE,
                  ParentImageHandle,
                  NULL,
                  (VOID *)(UINTN)PeBuffer,
                  (UINTN)FileSize,
                  &LoadedImage
                  );
  WinPePrint (L"[B6] LoadImage(buffer): %r\n", Status);
  if (EFI_ERROR (Status)) {
    gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)PeBuffer, PePages);
    return Status;
  }

  VolumeHandle = NULL;
  (VOID)WinPeFindBootVolume (NULL, &VolumeHandle);
  return WinPeLaunchLoadedImage (LoadedImage, VolumeHandle, "B6", "B7");
}

/**
  Entry point: read the WinPE image from the eMMC and boot it.  The driver
  never returns to DXE while the boot is failing.

  @param[in] ImageHandle  Image handle of this driver.
  @param[in] SystemTable  Pointer to the EFI System Table.

  @retval EFI_SUCCESS  Only reported by the compiler; the driver parks the CPU
                       instead of returning.
**/
EFI_STATUS
EFIAPI
WinPeRamDiskEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS             Status;
  EFI_STATUS             AttemptA;
  EFI_STATUS             AttemptB;
  EFI_BLOCK_IO_PROTOCOL  *DiskIo;
  EFI_LBA                CacheStartLba;

  (VOID)SystemTable;

  //
  // Keep the MediaTek hardware watchdog disabled (already done on 78705ed,
  // repeated here so the driver is self contained).
  //
  MmioWrite32 (0x10007000, 0x22000000);

  DiskIo        = NULL;
  CacheStartLba = 0;

  EfiBootManagerConnectAll ();
  WinPePrepareConsole ();
  WinPeDrawProgress (15, "[1] Watchdog disabled & GOP ready");

  WinPePrint (L"==============================================\n");
  WinPePrint (L" WinPE bootstrap - Redmi 9A (dandelion) MT6765\n");
  WinPePrint (L" build %a %a\n", __DATE__, __TIME__);
  WinPePrint (
    L" image window: 0x%Lx..0x%Lx (320 MiB, reserved)\n",
    (UINT64)WINPE_RAM_DISK_BASE,
    (UINT64)(WINPE_RAM_DISK_BASE + WINPE_RAM_DISK_SIZE)
    );
  WinPePrint (L"==============================================\n");

  WinPeReportGicRedistributor ();
  WinPeReportRng ();
  WinPeReportBlockIo ();

  //
  // Force-connect all BlockIo handles so MmcDxe installs BlockIo on the eMMC
  // and PartitionDxe/FatDxe create child handles with the partition GPTs.
  //
  {
    EFI_STATUS             Status;
    EFI_HANDLE             *BlockHandles;
    UINTN                  BlockCount;
    UINTN                  Index;

    Status = gBS->LocateHandleBuffer (
                    ByProtocol,
                    &gEfiBlockIoProtocolGuid,
                    NULL,
                    &BlockCount,
                    &BlockHandles
                    );
    if (!EFI_ERROR (Status)) {
      WinPePrint (L"[1] ConnectController on %u BlockIo handle(s)...\n", (UINT32)BlockCount);
      for (Index = 0; Index < BlockCount; Index++) {
        gBS->ConnectController (BlockHandles[Index], NULL, NULL, TRUE);
      }
      FreePool (BlockHandles);
    }
    EfiBootManagerConnectAll ();
  }

  WinPeDrawProgress (35, "[2] Locating eMMC cache partition...");
  Status = WinPeFindCachePartitionWithRetry (&DiskIo, &CacheStartLba);
  WinPePrint (
    L"[2] GPT partition 'cache' (>= 320 MiB): %r, start LBA %Lu\n",
    Status,
    (UINT64)CacheStartLba
    );
  if (EFI_ERROR (Status)) {
    WinPeDrawProgressInternal (35, "[2] ERROR: 'cache' partition not found", TRUE);

    //
    // Force visible ASCII status directly on GOP framebuffer below the red bar.
    // Uses 720x1600 panel, stride 736 (PcdMipiFrameBufferStride from 13bfbb1).
    //
    {
      CHAR8  AsciiStatus[256];
      EFI_STATUS  LocStatus;
      EFI_HANDLE  *Handles;
      UINTN       HandleCount;

      LocStatus = gBS->LocateHandleBuffer (
                          ByProtocol,
                          &gEfiBlockIoProtocolGuid,
                          NULL,
                          &HandleCount,
                          &Handles
                          );
      if (EFI_ERROR (LocStatus)) {
        HandleCount = 0;
      } else {
        FreePool (Handles);
      }

      AsciiSPrint (AsciiStatus, sizeof (AsciiStatus),
        "============================================================\n"
        " FATAL: Stage 2 failed to find 'cache' partition\n"
        " WinPeFindCachePartitionWithRetry returned %r (0x%08x)\n"
        " CacheStartLba = %Lu\n"
        " Found BlockIo devices: %u\n"
        " eMMC GPT fallback: LBA %Lu (cache) / %Lx (userdata)\n"
        " Check eMMC partition table for partition named 'cache'\n"
        " (>= 320 MiB, ext4 default) or use scatter file LBA 0x3FB000.\n"
        "============================================================",
        Status, (UINT32)Status, (UINT64)CacheStartLba,
        (UINT32)HandleCount,
        WINPE_CACHE_LBA_FALLBACK, WINPE_USERDATA_LBA_FALLBACK
        );
      AsciiPrint ("%a", AsciiStatus);
      SerialPortWrite ((UINT8 *)AsciiStatus, AsciiStrLen (AsciiStatus));
    }

    WinPeHalt (L"partition 'cache' was not found on the eMMC");
    return Status;
  }

  WinPeDrawProgress (65, "[3] Reading 320 MiB WinPE image to RAM...");
  Status = WinPeReadCacheImage (DiskIo, CacheStartLba);
  WinPePrint (L"[3] read winpe.img from 'cache': %r\n", Status);
  if (EFI_ERROR (Status)) {
    WinPeDrawProgressInternal (65, "[3] ERROR: reading 320 MiB WinPE image failed", TRUE);
    WinPeHalt (L"reading 320 MiB from the 'cache' partition failed");
    return Status;
  }

  WinPeDumpImageHeader ();

  //
  // Attempt A: RAM disk + FAT driver + LoadImage by device path.
  //
  AttemptA = WinPeBootViaFileSystem (ImageHandle);
  WinPePrint (L"[A] attempt A (RAM disk + FAT driver): %r\n", AttemptA);
  if (!EFI_ERROR (AttemptA)) {
    WinPeHalt (L"bootaa64.efi returned through the RAM disk path");
    return EFI_SUCCESS;
  }

  //
  // Attempt B: direct FAT32 parser on the in-memory image.
  //
  WinPePrint (L"[A] falling back to the direct FAT32 boot loader\n");
  AttemptB = WinPeBootViaFat32Parser (ImageHandle);
  WinPePrint (L"[B] attempt B (direct FAT32 parser): %r\n", AttemptB);
  if (!EFI_ERROR (AttemptB)) {
    WinPeHalt (L"bootaa64.efi returned through the direct FAT32 loader");
    return EFI_SUCCESS;
  }

  WinPePrint (L"\n--- stage results ---\n");
  WinPePrint (L" cache partition + 320 MiB read : %r\n", EFI_SUCCESS);
  WinPePrint (L" attempt A (RAM disk, FAT)       : %r\n", AttemptA);
  WinPePrint (L" attempt B (direct FAT32)        : %r\n", AttemptB);

  WinPeHalt (L"both boot paths failed");

  return EFI_DEVICE_ERROR;
}
