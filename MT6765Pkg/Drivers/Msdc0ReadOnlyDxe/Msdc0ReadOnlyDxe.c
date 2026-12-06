/** @file
  Polling, read-only host driver for the Redmi 9A MSDC0 controller.
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/SerialPortLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/DevicePath.h>
#include <Protocol/BlockIo.h>
#include <Protocol/MmcHost.h>

#define MSDC0_BASE                 0x11230000U

#define MSDC_CFG                   0x000
#define MSDC_INT                   0x00C
#define MSDC_FIFOCS                0x014
#define MSDC_PS                    0x008
#define SDC_CFG                    0x030
#define SDC_CMD                    0x034
#define SDC_ARG                    0x038
#define SDC_STS                    0x03C
#define SDC_RESP0                  0x040
#define SDC_RESP1                  0x044
#define SDC_RESP2                  0x048
#define SDC_RESP3                  0x04C
#define SDC_BLK_NUM                0x050
#define MSDC_RXDATA                0x01C

#define MSDC_CFG_MODE              BIT0
#define MSDC_CFG_CKPDN             BIT1
#define MSDC_CFG_PIO               BIT3
#define MSDC_CFG_CKSTB             BIT7
#define MSDC_CFG_CKDIV_SHIFT       8
#define MSDC_CFG_CKDIV_MASK        0x000FFF00U
#define MSDC_CFG_CKMOD_MASK        0x00300000U
#define MSDC_CFG_HS400_CK_MODE     BIT22
#define MSDC_CFG_SCLK_STOP_DDR     BIT25

#define MSDC_INT_CMDRDY            BIT8
#define MSDC_INT_CMDTMO            BIT9
#define MSDC_INT_RSPCRCERR         BIT10
#define MSDC_INT_XFER_COMPL        BIT12
#define MSDC_INT_DATTMO            BIT14
#define MSDC_INT_DATCRCERR         BIT15
#define MSDC_INT_CMD_MASK          (MSDC_INT_CMDRDY | MSDC_INT_CMDTMO | MSDC_INT_RSPCRCERR)
#define MSDC_INT_DATA_MASK         (MSDC_INT_XFER_COMPL | MSDC_INT_DATTMO | MSDC_INT_DATCRCERR)

#define MSDC_FIFOCS_RXCNT_MASK     0x000000FFU
#define MSDC_FIFOCS_CLR            BIT31

#define SDC_CFG_BUSWIDTH_MASK      0x00030000U
#define SDC_CFG_SDIO               BIT19
#define SDC_CFG_SDIOIDE            BIT20
#define SDC_CFG_DTOC_MASK          0xFF000000U

#define SDC_CMD_OPCODE_MASK        0x0000003FU
#define SDC_CMD_RSPTYPE_SHIFT      7
#define SDC_CMD_DATA_SINGLE        BIT11
#define SDC_CMD_DATA_MULTI         BIT12
#define SDC_CMD_STOP               BIT14
#define SDC_CMD_BLOCKLEN_SHIFT     16
#define SDC_CMD_BLOCKLEN_MASK      0x0FFF0000U
#define SDC_CMD_START              BIT31

#define SDC_STS_SDCBUSY            BIT0
#define SDC_STS_CMDBUSY            BIT1
#define MSDC_PS_DAT0               BIT16

#define MSDC_BLOCK_SIZE            512U
#define MSDC_SOURCE_CLOCK_HZ       400000000U
#define MSDC_INIT_CLOCK_HZ         400000U
#define MSDC_TRANSFER_CLOCK_HZ     25000000U
#define MSDC_COMMAND_TIMEOUT_US    200000U
#define MSDC_BUSY_TIMEOUT_US       3000000U
#define MSDC_DATA_TIMEOUT_US       5000000U
#define MSDC_ERROR_STALL_US        10000000U

STATIC EFI_MMC_HOST_PROTOCOL  mMmcHost;
STATIC EFI_HANDLE             mMmcHostHandle;
STATIC UINT32                 mResponse[4];
STATIC BOOLEAN                mResponseValid;
STATIC BOOLEAN                mPendingRead;
STATIC UINT32                 mPendingOpcode;
STATIC UINT32                 mPendingArgument;

STATIC
UINT32
MsdcRead (
  IN UINTN  Offset
  );

STATIC
VOID
MsdcReportFailure (
  IN CONST CHAR8  *Stage,
  IN UINTN        Offset,
  IN UINT32       Value
  )
{
  DEBUG ((
    DEBUG_ERROR,
    "MSDC0: %a failed reg[0x%03x]=0x%08x MSDC_INT=0x%08x SDC_STS=0x%08x\n",
    Stage,
    (UINT32)Offset,
    Value,
    MsdcRead (MSDC_INT),
    MsdcRead (SDC_STS)
    ));
}

STATIC
VOID
MsdcWriteDiagnostic (
  IN CONST CHAR8  *Message
  )
{
  SerialPortInitialize ();
  SerialPortWrite ((UINT8 *)(UINTN)Message, AsciiStrLen (Message));
}

STATIC
UINT32
MsdcRead (
  IN UINTN  Offset
  )
{
  return MmioRead32 (MSDC0_BASE + Offset);
}

STATIC
VOID
MsdcWrite (
  IN UINTN   Offset,
  IN UINT32  Value
  )
{
  MmioWrite32 (MSDC0_BASE + Offset, Value);
}

STATIC
EFI_STATUS
MsdcWaitMask (
  IN UINTN    Offset,
  IN UINT32   Mask,
  IN BOOLEAN  Set,
  IN UINT32   TimeoutUs
  )
{
  UINT32  Value = 0;

  while (TimeoutUs-- != 0) {
    Value = MsdcRead (Offset);
    if (Set ? ((Value & Mask) == Mask) : ((Value & Mask) == 0)) {
      return EFI_SUCCESS;
    }

    MicroSecondDelay (1);
  }

  MsdcReportFailure ("register wait", Offset, Value);
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
MsdcSetClock (
  IN UINT32  FrequencyHz
  )
{
  EFI_STATUS  Status;
  UINT32      Divider;
  UINT32      SafeDivider;
  UINT32      Config;
  UINT64      Denominator;

  if ((FrequencyHz == 0) || (FrequencyHz > (MSDC_SOURCE_CLOCK_HZ / 2))) {
    return EFI_INVALID_PARAMETER;
  }

  Denominator = (UINT64)FrequencyHz * 4;
  Divider     = (UINT32)(((UINT64)MSDC_SOURCE_CLOCK_HZ + Denominator - 1) / Denominator);
  if ((Divider == 0) || (Divider > 0xFFF)) {
    return EFI_UNSUPPORTED;
  }

  Config  = MsdcRead (MSDC_CFG);
  Config &= ~(MSDC_CFG_CKDIV_MASK | MSDC_CFG_CKMOD_MASK |
              MSDC_CFG_HS400_CK_MODE | MSDC_CFG_SCLK_STOP_DDR |
              MSDC_CFG_CKPDN);
  Config |= MSDC_CFG_MODE;

  SafeDivider = Divider + 1;
  if (SafeDivider > 0xFFF) {
    SafeDivider = Divider;
  }

  MsdcWrite (
    MSDC_CFG,
    (Config & ~MSDC_CFG_CKDIV_MASK) |
    ((SafeDivider << MSDC_CFG_CKDIV_SHIFT) & MSDC_CFG_CKDIV_MASK)
    );
  Status = MsdcWaitMask (MSDC_CFG, MSDC_CFG_CKSTB, TRUE, 100000);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MsdcWrite (
    MSDC_CFG,
    (Config & ~MSDC_CFG_CKDIV_MASK) |
    ((Divider << MSDC_CFG_CKDIV_SHIFT) & MSDC_CFG_CKDIV_MASK)
    );
  return MsdcWaitMask (MSDC_CFG, MSDC_CFG_CKSTB, TRUE, 100000);
}

STATIC
VOID
MsdcSetLegacyBusMode (
  VOID
  )
{
  UINT32  Config;

  Config  = MsdcRead (SDC_CFG);
  Config &= ~(SDC_CFG_BUSWIDTH_MASK | SDC_CFG_SDIO | SDC_CFG_SDIOIDE);
  Config &= ~SDC_CFG_DTOC_MASK;
  Config |= 0xFF000000U;
  MsdcWrite (SDC_CFG, Config);
}

STATIC
UINT32
MsdcResponseType (
  IN UINT32  Opcode
  )
{
  switch (Opcode) {
    case 0:
    case 4:
    case 15:
      return 0;
    case 2:
    case 9:
    case 10:
      return 2;
    case 1:
    case 5:
    case 41:
    case 58:
      return 3;
    case 7:
    case 12:
      return 7;
    default:
      return 1;
  }
}

STATIC
EFI_STATUS
MsdcIssueCommand (
  IN UINT32   Opcode,
  IN UINT32   Argument,
  IN UINT32   BlockCount
  )
{
  EFI_STATUS  Status;
  UINT32      ResponseType;
  UINT32      BusyMask;
  UINT32      Command;
  UINT32      Interrupt;
  UINT32      Timeout;

  ResponseType = MsdcResponseType (Opcode);
  BusyMask     = SDC_STS_CMDBUSY;
  if ((BlockCount != 0) || ((ResponseType == 7) && (Opcode != 12))) {
    BusyMask |= SDC_STS_SDCBUSY;
  }

  Status = MsdcWaitMask (SDC_STS, BusyMask, FALSE, MSDC_BUSY_TIMEOUT_US);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MsdcWrite (MSDC_INT, MSDC_INT_CMD_MASK | MSDC_INT_DATA_MASK);
  if (BlockCount != 0) {
    MsdcWrite (SDC_BLK_NUM, BlockCount);
  }

  Command = (Opcode & SDC_CMD_OPCODE_MASK) | (ResponseType << SDC_CMD_RSPTYPE_SHIFT);
  if (Opcode == 12) {
    Command |= SDC_CMD_STOP;
  }

  if (BlockCount != 0) {
    Command |= (BlockCount == 1) ? SDC_CMD_DATA_SINGLE : SDC_CMD_DATA_MULTI;
    Command |= (MSDC_BLOCK_SIZE << SDC_CMD_BLOCKLEN_SHIFT) & SDC_CMD_BLOCKLEN_MASK;
  }

  MsdcWrite (SDC_ARG, Argument);
  MsdcWrite (SDC_CMD, Command | SDC_CMD_START);

  for (Timeout = 0; Timeout < MSDC_COMMAND_TIMEOUT_US; Timeout++) {
    Interrupt = MsdcRead (MSDC_INT);
    if ((Interrupt & MSDC_INT_CMDTMO) != 0) {
      MsdcWrite (MSDC_INT, MSDC_INT_CMDTMO);
      MsdcReportFailure ("command", MSDC_INT, Interrupt);
      return EFI_TIMEOUT;
    }

    if ((Interrupt & MSDC_INT_RSPCRCERR) != 0) {
      MsdcWrite (MSDC_INT, MSDC_INT_RSPCRCERR);
      return EFI_CRC_ERROR;
    }

    if ((Interrupt & MSDC_INT_CMDRDY) != 0) {
      if (ResponseType == 2) {
        mResponse[0] = MsdcRead (SDC_RESP3);
        mResponse[1] = MsdcRead (SDC_RESP2);
        mResponse[2] = MsdcRead (SDC_RESP1);
        mResponse[3] = MsdcRead (SDC_RESP0);
      } else {
        mResponse[0] = MsdcRead (SDC_RESP0);
        mResponse[1] = 0;
        mResponse[2] = 0;
        mResponse[3] = 0;
      }

      mResponseValid = TRUE;
      MsdcWrite (MSDC_INT, MSDC_INT_CMDRDY);
      Status = EFI_SUCCESS;
      break;
    }

    MicroSecondDelay (1);
  }

  if (Timeout == MSDC_COMMAND_TIMEOUT_US) {
    MsdcReportFailure ("command response", MSDC_INT, Interrupt);
    return EFI_TIMEOUT;
  }

  if (ResponseType == 7) {
    Status = MsdcWaitMask (
               SDC_STS,
               SDC_STS_CMDBUSY | SDC_STS_SDCBUSY,
               FALSE,
               MSDC_BUSY_TIMEOUT_US
               );
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Status = MsdcWaitMask (MSDC_PS, MSDC_PS_DAT0, TRUE, MSDC_BUSY_TIMEOUT_US);
  }

  return Status;
}

STATIC
EFI_STATUS
MsdcReadData (
  IN UINT32  Opcode,
  IN UINT32  Argument,
  IN UINTN   Length,
  OUT VOID   *Buffer
  )
{
  EFI_STATUS  Status;
  UINTN       Remaining;
  UINTN       Timeout;
  UINT32      Config;
  UINT32      Interrupt;
  UINT32      RxCount;
  UINT8       *Output;
  UINTN       BlockCount;

  if ((Buffer == NULL) || (Length == 0) ||
      ((Length % MSDC_BLOCK_SIZE) != 0) ||
      (((UINTN)Buffer & (sizeof (UINT32) - 1)) != 0)) {
    return EFI_INVALID_PARAMETER;
  }

  BlockCount = Length / MSDC_BLOCK_SIZE;
  if ((BlockCount == 0) || (BlockCount > 0xFFFF)) {
    return EFI_BAD_BUFFER_SIZE;
  }

  if (((Opcode == 17) && (BlockCount != 1)) ||
      ((Opcode == 18) && (BlockCount < 2)) ||
      ((Opcode == 8) && ((Argument != 0) || (Length != MSDC_BLOCK_SIZE)))) {
    return EFI_INVALID_PARAMETER;
  }

  MsdcWrite (MSDC_FIFOCS, MSDC_FIFOCS_CLR);
  Status = MsdcWaitMask (MSDC_FIFOCS, MSDC_FIFOCS_CLR, FALSE, 10000);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Config = MsdcRead (MSDC_CFG);
  MsdcWrite (MSDC_CFG, Config | MSDC_CFG_PIO);
  Status = MsdcIssueCommand (Opcode, Argument, (UINT32)BlockCount);
  if (EFI_ERROR (Status)) {
    MsdcWrite (MSDC_CFG, Config);
    return Status;
  }

  Remaining = Length;
  Output    = (UINT8 *)Buffer;
  for (Timeout = 0; Timeout < MSDC_DATA_TIMEOUT_US; Timeout++) {
    Interrupt = MsdcRead (MSDC_INT);
    if ((Interrupt & MSDC_INT_DATTMO) != 0) {
      Status = EFI_TIMEOUT;
      break;
    }

    if ((Interrupt & MSDC_INT_DATCRCERR) != 0) {
      Status = EFI_CRC_ERROR;
      break;
    }

    RxCount = MsdcRead (MSDC_FIFOCS) & MSDC_FIFOCS_RXCNT_MASK;
    while ((Remaining >= sizeof (UINT32)) && (RxCount >= sizeof (UINT32))) {
      *(UINT32 *)Output = MsdcRead (MSDC_RXDATA);
      Output           += sizeof (UINT32);
      Remaining        -= sizeof (UINT32);
      RxCount          -= sizeof (UINT32);
    }

    if ((Remaining == 0) && ((Interrupt & MSDC_INT_XFER_COMPL) != 0)) {
      MsdcWrite (MSDC_INT, MSDC_INT_XFER_COMPL);
      Status = EFI_SUCCESS;
      break;
    }

    MicroSecondDelay (1);
  }

  if (Timeout == MSDC_DATA_TIMEOUT_US) {
    Status = EFI_TIMEOUT;
  }

  if (!EFI_ERROR (Status) && (Remaining != 0)) {
    Status = EFI_DEVICE_ERROR;
  }

  MsdcWrite (MSDC_INT, MSDC_INT_DATA_MASK);
  MsdcWrite (MSDC_CFG, Config);
  if (EFI_ERROR (Status)) {
    MsdcReportFailure ("data transfer", MSDC_INT, Interrupt);
    DEBUG ((DEBUG_ERROR, "MSDC0: CMD%u read failed: %r, remaining=%Lu\n",
      Opcode, Status, (UINT64)Remaining));
  }

  return Status;
}

STATIC
BOOLEAN
EFIAPI
MsdcIsCardPresent (
  IN EFI_MMC_HOST_PROTOCOL  *This
  )
{
  return (BOOLEAN)(This == &mMmcHost);
}

STATIC
BOOLEAN
EFIAPI
MsdcIsReadOnly (
  IN EFI_MMC_HOST_PROTOCOL  *This
  )
{
  return (BOOLEAN)(This == &mMmcHost);
}

STATIC
EFI_STATUS
EFIAPI
MsdcBuildDevicePath (
  IN  EFI_MMC_HOST_PROTOCOL     *This,
  OUT EFI_DEVICE_PATH_PROTOCOL  **DevicePath
  )
{
  EMMC_DEVICE_PATH  *EmmcPath;

  if ((This != &mMmcHost) || (DevicePath == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  EmmcPath = AllocateZeroPool (sizeof (*EmmcPath));
  if (EmmcPath == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  EmmcPath->Header.Type    = MESSAGING_DEVICE_PATH;
  EmmcPath->Header.SubType = MSG_EMMC_DP;
  SetDevicePathNodeLength (&EmmcPath->Header, sizeof (*EmmcPath));
  EmmcPath->SlotNumber = 0;
  *DevicePath = (EFI_DEVICE_PATH_PROTOCOL *)EmmcPath;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
MsdcNotifyState (
  IN EFI_MMC_HOST_PROTOCOL  *This,
  IN MMC_STATE              State
  )
{
  if (This != &mMmcHost) {
    return EFI_INVALID_PARAMETER;
  }

  switch (State) {
    case MmcHwInitializationState:
      MsdcWriteDiagnostic ("MmcDxe: host initialization started\n");
      break;
    case MmcIdleState:
      MsdcWriteDiagnostic ("MmcDxe: eMMC entered idle state\n");
      break;
    case MmcReadyState:
      MsdcWriteDiagnostic ("MmcDxe: eMMC entered ready state\n");
      break;
    case MmcIdentificationState:
      MsdcWriteDiagnostic ("MmcDxe: eMMC identification complete\n");
      break;
    case MmcStandByState:
      MsdcWriteDiagnostic ("MmcDxe: eMMC entered standby state\n");
      break;
    case MmcTransferState:
      break;
    default:
      break;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
MsdcSendCommand (
  IN EFI_MMC_HOST_PROTOCOL  *This,
  IN MMC_CMD                Cmd,
  IN UINT32                 Argument
  )
{
  EFI_STATUS  Status;
  UINT32      Opcode;

  if (This != &mMmcHost) {
    return EFI_INVALID_PARAMETER;
  }

  Opcode = MMC_GET_INDX (Cmd);
  switch (Opcode) {
    case 6:
    case 23:
    case 24:
    case 25:
    case 27:
    case 28:
    case 29:
    case 35:
    case 36:
    case 38:
    case 42:
      mPendingRead = FALSE;
      return EFI_WRITE_PROTECTED;
    default:
      break;
  }

  if ((Opcode == 17) || (Opcode == 18) || ((Opcode == 8) && (Argument == 0))) {
    mPendingRead  = TRUE;
    mPendingOpcode = Opcode;
    mPendingArgument = Argument;
    mResponseValid = FALSE;
    return EFI_SUCCESS;
  }

  mPendingRead = FALSE;
  switch (Opcode) {
    case 0:
    case 1:
    case 2:
    case 3:
    case 5:
    case 7:
    case 9:
    case 12:
    // CMD13 SEND_STATUS is read-only and required by MmcDxe after EXT_CSD.
    case 13:
    case 16:
    case 41:
    case 55:
      break;
    case 8:
      break;
    default:
      return EFI_UNSUPPORTED;
  }

  mResponseValid = FALSE;
  Status = MsdcIssueCommand (Opcode, Argument, 0);
  if (!EFI_ERROR (Status) && (Opcode == 0)) {
    MsdcSetLegacyBusMode ();
    Status = MsdcSetClock (MSDC_INIT_CLOCK_HZ);
  } else if (!EFI_ERROR (Status) && (Opcode == 16)) {
    Status = MsdcSetClock (MSDC_TRANSFER_CLOCK_HZ);
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MSDC0: CMD%u failed: %r\n", Opcode, Status));
  }

  return Status;
}

STATIC
EFI_STATUS
EFIAPI
MsdcReceiveResponse (
  IN  EFI_MMC_HOST_PROTOCOL  *This,
  IN  MMC_RESPONSE_TYPE      Type,
  OUT UINT32                 *Buffer
  )
{
  if ((This != &mMmcHost) || (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (!mResponseValid) {
    return EFI_NOT_READY;
  }

  if (Type == MMC_RESPONSE_TYPE_R2) {
    CopyMem (Buffer, mResponse, sizeof (mResponse));
  } else {
    Buffer[0] = mResponse[0];
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
MsdcReadBlockData (
  IN  EFI_MMC_HOST_PROTOCOL  *This,
  IN  EFI_LBA                Lba,
  IN  UINTN                  Length,
  OUT UINT32                 *Buffer
  )
{
  EFI_STATUS  Status;

  (VOID)Lba;

  if ((This != &mMmcHost) || !mPendingRead) {
    return EFI_INVALID_PARAMETER;
  }

  Status = MsdcReadData (
             mPendingOpcode,
             mPendingArgument,
             Length,
             Buffer
             );
  mPendingRead = FALSE;
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
MsdcWriteBlockData (
  IN EFI_MMC_HOST_PROTOCOL  *This,
  IN EFI_LBA                Lba,
  IN UINTN                  Length,
  IN UINT32                 *Buffer
  )
{
  (VOID)This;
  (VOID)Lba;
  (VOID)Length;
  (VOID)Buffer;

  return EFI_WRITE_PROTECTED;
}

STATIC
BOOLEAN
EFIAPI
MsdcIsMultiBlock (
  IN EFI_MMC_HOST_PROTOCOL  *This
  )
{
  return (BOOLEAN)(This == &mMmcHost);
}

EFI_STATUS
EFIAPI
Msdc0ReadOnlyEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINT32      Config;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  MsdcWriteDiagnostic ("MSDC0: probing controller at 0x11230000\n");
  Config = MsdcRead (MSDC_CFG);
  if ((Config == 0xFFFFFFFFU) || ((Config & MSDC_CFG_MODE) == 0)) {
    MsdcWriteDiagnostic ("MSDC0: controller probe failed\n");
    DEBUG ((DEBUG_ERROR, "MSDC0: controller is not initialized by LK\n"));
    gBS->Stall (MSDC_ERROR_STALL_US);
    return EFI_NOT_READY;
  }

  MsdcWriteDiagnostic ("MSDC0: controller is responding; installing read-only host\n");
  ZeroMem (&mMmcHost, sizeof (mMmcHost));
  mMmcHost.Revision         = MMC_HOST_PROTOCOL_REVISION;
  mMmcHost.IsCardPresent    = MsdcIsCardPresent;
  mMmcHost.IsReadOnly       = MsdcIsReadOnly;
  mMmcHost.BuildDevicePath  = MsdcBuildDevicePath;
  mMmcHost.NotifyState      = MsdcNotifyState;
  mMmcHost.SendCommand      = MsdcSendCommand;
  mMmcHost.ReceiveResponse  = MsdcReceiveResponse;
  mMmcHost.ReadBlockData    = MsdcReadBlockData;
  mMmcHost.WriteBlockData   = MsdcWriteBlockData;
  // Keep MmcDxe from issuing CMD6 to change the eMMC EXT_CSD.
  mMmcHost.SetIos           = NULL;
  mMmcHost.IsMultiBlock     = MsdcIsMultiBlock;

  Status = gBS->InstallProtocolInterface (
                  &mMmcHostHandle,
                  &gEmbeddedMmcHostProtocolGuid,
                  EFI_BLOCK_IO_PROTOCOL,
                  &mMmcHost
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "MSDC0: MMC host protocol install failed: %r\n", Status));
    gBS->Stall (MSDC_ERROR_STALL_US);
    return Status;
  }

  MsdcWriteDiagnostic ("MSDC0: read-only host protocol installed\n");
  return EFI_SUCCESS;
}
