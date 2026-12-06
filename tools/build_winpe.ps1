[CmdletBinding()]
param(
    [string]$OutputImage = "$PSScriptRoot\..\output\winpe.img",
    [string]$WorkRoot = "C:\winpe_work"
)

$ErrorActionPreference = "Stop"
$arm64PeRoots = @(
    "C:\WinPEADK2004\Assessment and Deployment Kit\Windows Preinstallation Environment\arm64",
    "${env:ProgramFiles(x86)}\Windows Kits\10\Assessment and Deployment Kit\Windows Preinstallation Environment\arm64",
    "$env:ProgramFiles\Windows Kits\10\Assessment and Deployment Kit\Windows Preinstallation Environment\arm64"
)

$arm64Root = $arm64PeRoots | Where-Object {
    (Test-Path (Join-Path $_ "en-us\winpe.wim")) -and
    (Test-Path (Join-Path $_ "Media\EFI\Boot\bootaa64.efi")) -and
    (Test-Path (Join-Path $_ "Media\EFI\Microsoft\Boot\BCD")) -and
    (Test-Path (Join-Path $_ "Media\Boot\boot.sdi"))
} | Select-Object -First 1

if (-not $arm64Root) {
    throw "Windows 10 2004 ARM64 WinPE source files were not found in the installed ADK."
}

$sourceWim = Join-Path $WorkRoot "sources\boot.wim"
$minWim = Join-Path $WorkRoot "sources\boot_min.wim"
$mountDir = Join-Path $WorkRoot "mount"
$vhd = Join-Path $WorkRoot "winpe320.vhd"
$diskpartScript = Join-Path $WorkRoot "winpe-diskpart.txt"
$detachScript = Join-Path $WorkRoot "winpe-detach.txt"
$imageSize = 320MB
$driveLetter = $null

function Invoke-Dism {
    param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Arguments)

    & dism.exe /English @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "DISM failed with exit code $LASTEXITCODE."
    }
}

function Invoke-BcdEdit {
    param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Arguments)

    & bcdedit.exe @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "BCDEdit failed with exit code $LASTEXITCODE."
    }
}

New-Item -ItemType Directory -Force (Join-Path $WorkRoot "sources"),$mountDir | Out-Null
Copy-Item (Join-Path $arm64Root "en-us\winpe.wim") $sourceWim -Force

Invoke-Dism /Mount-Image "/ImageFile:$sourceWim" /Index:1 "/MountDir:$mountDir"
try {
    $startNet = Join-Path $mountDir "Windows\System32\startnet.cmd"
    Set-Content -Path $startNet -Encoding ASCII -Value @(
        "@echo off"
        "wpeinit"
        "start cmd.exe"
        "start taskmgr.exe"
    )
    $startNetContent = Get-Content -Path $startNet -Raw
    foreach ($requiredLine in @("wpeinit", "start cmd.exe", "start taskmgr.exe")) {
        if ($startNetContent -notmatch [regex]::Escape($requiredLine)) {
            throw "startnet.cmd is missing required command: $requiredLine"
        }
    }

    if (-not (Test-Path (Join-Path $mountDir "Windows\System32\taskmgr.exe"))) {
        throw "The selected Windows 10 ARM64 WinPE image does not contain taskmgr.exe."
    }
}
finally {
    Invoke-Dism /Unmount-Image "/MountDir:$mountDir" /Commit
}

Remove-Item $minWim -Force -ErrorAction SilentlyContinue
Invoke-Dism /Export-Image "/SourceImageFile:$sourceWim" /SourceIndex:1 "/DestinationImageFile:$minWim" /Compress:max
$wimSize = (Get-Item $minWim).Length
if ($wimSize -gt 280MB) {
    throw "Compressed boot.wim is $wimSize bytes; expected no more than 280 MiB."
}

$usedLetters = @([System.IO.DriveInfo]::GetDrives() | ForEach-Object { $_.Name.Substring(0, 1).ToUpperInvariant() })
$driveLetter = @(90..68 | ForEach-Object { [string][char]$_ } | Where-Object { $_ -notin $usedLetters })[0]
if (-not $driveLetter) {
    throw "No unused drive letter is available for the temporary FAT32 image."
}

Remove-Item $vhd -Force -ErrorAction SilentlyContinue
@"
create vdisk file="$vhd" maximum=320 type=fixed
select vdisk file="$vhd"
attach vdisk
create partition primary
format fs=fat32 quick label=WINPE
assign letter=$driveLetter
"@ | Set-Content -Encoding ASCII $diskpartScript

$diskpartOutput = & diskpart.exe /s $diskpartScript
$diskpartOutput | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0 -or ($diskpartOutput -join "`n") -match "Virtual Disk Service error|DiskPart has encountered an error") {
    throw "Failed to create and format the temporary FAT32 VHD."
}

try {
    $driveRoot = "${driveLetter}:\"
    $efiBootDir = Join-Path $driveRoot "EFI\Boot"
    $efiMicrosoftBootDir = Join-Path $driveRoot "EFI\Microsoft\Boot"
    $bootDir = Join-Path $driveRoot "boot"
    $sourcesDir = Join-Path $driveRoot "sources"
    New-Item -ItemType Directory -Force $efiBootDir,$efiMicrosoftBootDir,$bootDir,$sourcesDir | Out-Null

    Copy-Item (Join-Path $arm64Root "Media\EFI\Boot\bootaa64.efi") (Join-Path $efiBootDir "bootaa64.efi") -Force
    Copy-Item (Join-Path $arm64Root "Media\Boot\boot.sdi") (Join-Path $bootDir "boot.sdi") -Force
    Copy-Item $minWim (Join-Path $sourcesDir "boot.wim") -Force

    # Copy boot graphics assets (Fonts and Resources) from ADK to the WinPE image
    # These are required for Windows graphical boot (logo + spinner) to work
    $fontsSrc = Join-Path $arm64Root "Media\EFI\Microsoft\Boot\Fonts"
    $resourcesSrc = Join-Path $arm64Root "Media\EFI\Microsoft\Boot\Resources"
    $fontsDst = Join-Path $efiMicrosoftBootDir "Fonts"
    $resourcesDst = Join-Path $efiMicrosoftBootDir "Resources"

    if (Test-Path $fontsSrc) {
        Write-Host "Copying boot fonts from $fontsSrc to $fontsDst"
        New-Item -ItemType Directory -Force $fontsDst | Out-Null
        Copy-Item (Join-Path $fontsSrc "*") $fontsDst -Recurse -Force
    } else {
        Write-Warning "Boot fonts directory not found at $fontsSrc"
    }

    if (Test-Path $resourcesSrc) {
        Write-Host "Copying boot resources from $resourcesSrc to $resourcesDst"
        New-Item -ItemType Directory -Force $resourcesDst | Out-Null
        Copy-Item (Join-Path $resourcesSrc "*") $resourcesDst -Recurse -Force
    } else {
        Write-Warning "Boot resources directory not found at $resourcesSrc"
    }

    $bcd = Join-Path $efiMicrosoftBootDir "BCD"
    Remove-Item $bcd -Force -ErrorAction SilentlyContinue
    Invoke-BcdEdit /createstore $bcd
    Invoke-BcdEdit /store $bcd /create "{bootmgr}" /d "Windows Boot Manager"

    $ramdiskOptions = "{ramdiskoptions}"
    Invoke-BcdEdit /store $bcd /create $ramdiskOptions /d "Ramdisk options"
    Invoke-BcdEdit /store $bcd /set $ramdiskOptions ramdisksdidevice boot
    Invoke-BcdEdit /store $bcd /set $ramdiskOptions ramdisksdipath "\boot\boot.sdi"

    $loaderId = "{$([Guid]::NewGuid().ToString())}"
    Invoke-BcdEdit /store $bcd /create $loaderId /d "Windows 10 PE ARM64" /application osloader
    Invoke-BcdEdit /store $bcd /set $loaderId device "ramdisk=[boot]\sources\boot.wim,$ramdiskOptions"
    Invoke-BcdEdit /store $bcd /set $loaderId osdevice "ramdisk=[boot]\sources\boot.wim,$ramdiskOptions"
    Invoke-BcdEdit /store $bcd /set $loaderId path "\Windows\System32\Boot\winload.efi"
    Invoke-BcdEdit /store $bcd /set $loaderId systemroot "\Windows"
    Invoke-BcdEdit /store $bcd /set $loaderId winpe yes
    Invoke-BcdEdit /store $bcd /set $loaderId nointegritychecks yes
    Invoke-BcdEdit /store $bcd /set $loaderId testsigning yes
    Invoke-BcdEdit /store $bcd /set $loaderId nx OptIn
    # Fixes for 720px screen to enable GUI boot and progress display
    Invoke-BcdEdit /store $bcd /set $loaderId sos on
    Invoke-BcdEdit /store $bcd /set $loaderId bootlog yes
    Invoke-BcdEdit /store $bcd /set $loaderId graphicsmodedisabled no
    Invoke-BcdEdit /store $bcd /set $loaderId highestmode yes
    Invoke-BcdEdit /store $bcd /set "{bootmgr}" default $loaderId
    Invoke-BcdEdit /store $bcd /set "{bootmgr}" displayorder $loaderId
    Invoke-BcdEdit /store $bcd /set "{bootmgr}" timeout 2

    $bcdText = & bcdedit.exe /store $bcd /enum all /v
    if ($LASTEXITCODE -ne 0) { throw "Could not verify the generated BCD store." }
    $bcdOutput = $bcdText -join "`n"
    foreach ($requiredText in @(
        "ramdisk=[boot]\sources\boot.wim",
        "nointegritychecks",
        "testsigning"
    )) {
        if ($bcdOutput -notmatch [regex]::Escape($requiredText)) {
            throw "Generated BCD store does not contain required setting: $requiredText"
        }
    }
}
finally {
    @"
select vdisk file="$vhd"
detach vdisk
"@ | Set-Content -Encoding ASCII $detachScript
    & diskpart.exe /s $detachScript | Out-Host
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to detach the temporary FAT32 VHD."
    }
}

New-Item -ItemType Directory -Force (Split-Path $OutputImage) | Out-Null
$inputStream = [System.IO.File]::OpenRead($vhd)
$outputStream = [System.IO.File]::Create($OutputImage)
try {
    $buffer = New-Object byte[] (4MB)
    $remaining = [long]$imageSize
    while ($remaining -gt 0) {
        $toRead = [int][Math]::Min($buffer.Length, $remaining)
        $read = $inputStream.Read($buffer, 0, $toRead)
        if ($read -le 0) { throw "Unexpected end of VHD while creating raw image." }
        $outputStream.Write($buffer, 0, $read)
        $remaining -= $read
    }
}
finally {
    $inputStream.Dispose()
    $outputStream.Dispose()
}

$result = Get-Item $OutputImage
if ($result.Length -ne $imageSize) {
    throw "Raw image has unexpected size $($result.Length); expected $imageSize bytes."
}

Write-Host "WINPE_IMAGE=$($result.FullName)"
Write-Host "WINPE_IMAGE_SIZE=$($result.Length)"
Write-Host "WINPE_WIM_SIZE=$wimSize"
