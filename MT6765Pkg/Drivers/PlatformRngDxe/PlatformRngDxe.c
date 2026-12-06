/** @file
  Minimal EFI_RNG_PROTOCOL implementation for the Xiaomi Redmi 9A (MT6765).

  Windows Boot Manager opens EFI_RNG_PROTOCOL very early and expects a working
  implementation on ARM64.  The MT6765 has no ARM SMCCC TRNG service and the
  Cortex-A53 cores have no RNDR instruction, so this driver provides the
  protocol from a splitmix64 generator seeded with the architected timer and
  per-call jitter:

    * GetInfo()  advertises only the "raw" algorithm.
    * GetRNG()   fills the caller buffer byte by byte, folding a fresh
                 CNTPCT_EL0 sample into the state every eight bytes.

  The result is adequate for boot-time entropy (KASLR / protocol presence).
  It is deliberately not advertised as an SP800-90 DRBG.

  Copyright (c) 2026, the edk2-mt6765 contributors.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/Rng.h>

STATIC UINT64  mRngState;

/**
  splitmix64: one step of a fast 64-bit mixing function.

  @param[in,out] State  Generator state, advanced by the golden-ratio constant.

  @return The next 64 bits of output.
**/
STATIC
UINT64
PlatformRngNext (
  IN OUT UINT64  *State
  )
{
  UINT64  Z;

  *State += 0x9E3779B97F4A7C15ULL;
  Z       = *State;
  Z       = (Z ^ (Z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  Z       = (Z ^ (Z >> 27)) * 0x94D049BB133111EBULL;
  return Z ^ (Z >> 31);
}

/**
  Return the list of supported algorithms (exactly one: EFI_RNG_ALGORITHM_RAW).

  @param[in]     This                 Protocol instance.
  @param[in,out] RNGAlgorithmListSize Size of RNGAlgorithmList / required size.
  @param[out]    RNGAlgorithmList     Caller buffer for the algorithm list.

  @retval EFI_SUCCESS           The list was returned.
  @retval EFI_INVALID_PARAMETER A pointer is NULL.
  @retval EFI_BUFFER_TOO_SMALL  The buffer is smaller than one algorithm GUID.
**/
STATIC
EFI_STATUS
EFIAPI
PlatformRngGetInfo (
  IN     EFI_RNG_PROTOCOL  *This,
  IN OUT UINTN             *RNGAlgorithmListSize,
  OUT    EFI_RNG_ALGORITHM *RNGAlgorithmList
  )
{
  (VOID)This;

  if ((RNGAlgorithmListSize == NULL) || (RNGAlgorithmList == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (*RNGAlgorithmListSize < sizeof (EFI_RNG_ALGORITHM)) {
    *RNGAlgorithmListSize = sizeof (EFI_RNG_ALGORITHM);
    return EFI_BUFFER_TOO_SMALL;
  }

  *RNGAlgorithmList     = gEfiRngAlgorithmRaw;
  *RNGAlgorithmListSize = sizeof (EFI_RNG_ALGORITHM);
  return EFI_SUCCESS;
}

/**
  Produce RNGValueLength bytes of entropy.

  @param[in]  This             Protocol instance.
  @param[in]  RNGAlgorithm     NULL (default) or EFI_RNG_ALGORITHM_RAW.
  @param[in]  RNGValueLength   Number of bytes to produce.
  @param[out] RNGValue         Caller buffer.

  @retval EFI_SUCCESS           Buffer filled.
  @retval EFI_INVALID_PARAMETER Buffer is NULL or length is zero.
  @retval EFI_UNSUPPORTED       A non-raw algorithm was requested.
**/
STATIC
EFI_STATUS
EFIAPI
PlatformRngGetRng (
  IN  EFI_RNG_PROTOCOL   *This,
  IN  EFI_RNG_ALGORITHM  *RNGAlgorithm  OPTIONAL,
  IN  UINTN              RNGValueLength,
  OUT UINT8              *RNGValue
  )
{
  UINTN  Index;
  UINT64  Word;

  (VOID)This;

  if ((RNGValue == NULL) || (RNGValueLength == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  if ((RNGAlgorithm != NULL) &&
      !CompareGuid (RNGAlgorithm, &gEfiRngAlgorithmRaw))
  {
    return EFI_UNSUPPORTED;
  }

  Word = 0;

  //
  // Fold a fresh architected-counter sample (and the output buffer address)
  // into the state before every eight bytes.  The counter is the only
  // hardware entropy source available on this SoC.
  //
  for (Index = 0; Index < RNGValueLength; Index++) {
    if ((Index & 7) == 0) {
      mRngState ^= GetPerformanceCounter ();
      mRngState ^= (UINT64)(UINTN)RNGValue;
      mRngState += (UINT64)Index << 32;
    }

    if ((Index & 7) == 0) {
      Word = PlatformRngNext (&mRngState);
    }

    RNGValue[Index] = (UINT8)(Word >> ((Index & 7) * 8));
  }

  return EFI_SUCCESS;
}

STATIC EFI_RNG_PROTOCOL  mRngProtocol = {
  PlatformRngGetInfo,
  PlatformRngGetRng
};

/**
  Driver entry point: seed the generator and install EFI_RNG_PROTOCOL.

  @param[in] ImageHandle  Standard UEFI image handle.
  @param[in] SystemTable  Standard UEFI system table.

  @retval EFI_SUCCESS  Protocol installed.
  @return              Status from InstallMultipleProtocolInterfaces().
**/
EFI_STATUS
EFIAPI
PlatformRngDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  (VOID)SystemTable;

  mRngState  = GetPerformanceCounter ();
  mRngState ^= (UINT64)(UINTN)ImageHandle;
  mRngState ^= (UINT64)(UINTN)&mRngState;
  mRngState ^= 0x5D9F3A27C1E48B46ULL;

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gEfiRngProtocolGuid,
                  &mRngProtocol,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "PlatformRngDxe: InstallMultipleProtocolInterfaces: %r\n", Status));
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    "PlatformRngDxe: EFI_RNG_PROTOCOL installed (raw, CNTPCT seeded)\n"
    ));
  return EFI_SUCCESS;
}
