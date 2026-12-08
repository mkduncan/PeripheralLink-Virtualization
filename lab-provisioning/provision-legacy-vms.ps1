<#
.SYNOPSIS
    Prepares / provisions the Legacy OS & Multi-Architecture Compatibility VM Farm.
.DESCRIPTION
    SAFE BY DEFAULT: Runs in -DryRun mode unless -DryRun:$false -ConfirmExecution is passed.
    Defines strictly isolated (-netdev user,restrict=on) QEMU VM profiles for verifying legacy
    Windows (Windows 7 SP1 x64/x86, Vista SP2 x86, XP SP3 x86) and legacy Linux/POSIX
    architectures (x86_64 glibc 2.17/2.28, 32-bit i686, 32-bit armv7l/armhf, aarch64, Alpine musl).
#>
[CmdletBinding()]
param(
    [switch]$DryRun = $true,
    [switch]$ConfirmExecution = $false,
    [string]$LabRoot = (Join-Path $env:LOCALAPPDATA "PeripheralLink-Lab"),
    [string]$TargetProfile = "all"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$profiles = @(
    @{
        Name       = "win7-sp1-x64"
        Category   = "Legacy Windows x64"
        Preset     = "win7-x64-legacy"
        QemuBin    = "qemu-system-x86_64"
        DiskGb     = 30
        RamMb      = 2048
        QmpPort    = 4451
        Mac        = "02:50:4C:30:00:01"
        Args       = "-machine pc,accel=tcg -cpu qemu64 -smp 2 -m 2048 -netdev user,id=net0,restrict=on -device e1000,netdev=net0,mac=02:50:4C:30:00:01"
        Notes      = "Validates Subsystem 6.01, static /MT CRT, dynamic wlanapi.dll/CancelIoEx, Java 8 x64 JNI."
    },
    @{
        Name       = "win7-sp1-x86"
        Category   = "Legacy Windows 32-bit x86"
        Preset     = "win7-x86-legacy"
        QemuBin    = "qemu-system-i386"
        DiskGb     = 25
        RamMb      = 1536
        QmpPort    = 4452
        Mac        = "02:50:4C:30:00:02"
        Args       = "-machine pc,accel=tcg -cpu pentium3 -smp 2 -m 1536 -netdev user,id=net0,restrict=on -device e1000,netdev=net0,mac=02:50:4C:30:00:02"
        Notes      = "Validates 32-bit x86 SSE2 binary, 32-bit Java 8 JRE + peripherallink_jni.dll, 32-bit RFC 2217 plugin."
    },
    @{
        Name       = "winxp-sp3-x86"
        Category   = "Legacy Windows XP SP3 (Pre-Vista)"
        Preset     = "winxp-x86-legacy"
        QemuBin    = "qemu-system-i386"
        DiskGb     = 12
        RamMb      = 1024
        QmpPort    = 4453
        Mac        = "02:50:4C:30:00:03"
        Args       = "-machine pc,accel=tcg -cpu pentium3 -smp 1 -m 1024 -netdev user,id=net0,restrict=on -device rtl8139,netdev=net0,mac=02:50:4C:30:00:03"
        Notes      = "Requires v141_xp or MinGW-w64 msvcrt build; validates CancelIo fallback, GetIpNetTable fallback, select()."
    },
    @{
        Name       = "linux-legacy-x64-glibc217"
        Category   = "Legacy Linux x86_64 (glibc 2.17 / CentOS 7 / Ubuntu 18.04)"
        Preset     = "linux-x64-legacy"
        QemuBin    = "qemu-system-x86_64"
        DiskGb     = 12
        RamMb      = 2048
        QmpPort    = 4454
        Mac        = "02:50:4C:30:00:04"
        Args       = "-machine q35,accel=tcg -cpu qemu64 -smp 2 -m 2048 -netdev user,id=net0,restrict=on -device virtio-net-pci,netdev=net0,mac=02:50:4C:30:00:04 -nographic"
        Notes      = "Validates static libgcc/libstdc++, freestanding C99/C11 Contract, POSIX PTY & TCP."
    },
    @{
        Name       = "linux-legacy-i686"
        Category   = "Legacy Linux 32-bit i686 (Debian 10 / 32-bit industrial x86)"
        Preset     = "linux-i686-legacy"
        QemuBin    = "qemu-system-i386"
        DiskGb     = 10
        RamMb      = 1024
        QmpPort    = 4455
        Mac        = "02:50:4C:30:00:05"
        Args       = "-machine pc,accel=tcg -cpu pentium3 -smp 2 -m 1024 -netdev user,id=net0,restrict=on -device e1000,netdev=net0,mac=02:50:4C:30:00:05 -nographic"
        Notes      = "Validates 32-bit time_t/size_t/pointer safety, 32-bit dlopen RFC 2217 .so."
    },
    @{
        Name       = "linux-legacy-armhf"
        Category   = "Legacy Linux 32-bit ARMv7 hard-float (armhf embedded)"
        Preset     = "linux-armhf-legacy"
        QemuBin    = "qemu-system-arm"
        DiskGb     = 8
        RamMb      = 1024
        QmpPort    = 4456
        Mac        = "02:50:4C:30:00:06"
        Args       = "-machine virt -cpu cortex-a15 -smp 2 -m 1024 -netdev user,id=net0,restrict=on -device virtio-net-device,netdev=net0,mac=02:50:4C:30:00:06 -nographic"
        Notes      = "Validates 32-bit ARM alignment, explicit LE wire codecs, POSIX serial/TCP."
    },
    @{
        Name       = "linux-aarch64"
        Category   = "Linux ARM64 (aarch64)"
        Preset     = "linux-aarch64"
        QemuBin    = "qemu-system-aarch64"
        DiskGb     = 12
        RamMb      = 2048
        QmpPort    = 4457
        Mac        = "02:50:4C:30:00:07"
        Args       = "-machine virt -cpu cortex-a72 -smp 2 -m 2048 -netdev user,id=net0,restrict=on -device virtio-net-pci,netdev=net0,mac=02:50:4C:30:00:07 -nographic"
        Notes      = "Validates 64-bit ARM64 native Linux SDK, freestanding Contract, dynamic .so plugin."
    },
    @{
        Name       = "linux-alpine-musl-x64"
        Category   = "Minimal Linux musl libc (Alpine)"
        Preset     = "release"
        QemuBin    = "qemu-system-x86_64"
        DiskGb     = 8
        RamMb      = 1024
        QmpPort    = 4458
        Mac        = "02:50:4C:30:00:08"
        Args       = "-machine q35,accel=tcg -cpu qemu64 -smp 2 -m 1024 -netdev user,id=net0,restrict=on -device virtio-net-pci,netdev=net0,mac=02:50:4C:30:00:08 -nographic"
        Notes      = "Validates zero glibc-only assumptions (pure POSIX + musl compatibility)."
    }
)

Write-Host "=== PeripheralLink Legacy OS & Architecture VM Farm Provisioner ===" -ForegroundColor Cyan
Write-Host ("Mode:   " + ($(if ($DryRun -or -not $ConfirmExecution) { "DRY-RUN (Read-Only)" } else { "EXECUTE" })))
Write-Host ("Filter: " + $TargetProfile)
Write-Host ""

$selected = if ($TargetProfile -eq "all") { $profiles } else { $profiles | Where-Object { $_.Name -eq $TargetProfile } }
if (-not $selected) { throw "Unknown -TargetProfile '$TargetProfile'" }

foreach ($p in $selected) {
    $imgDir = Join-Path $LabRoot ("images\" + $p.Name)
    $disk   = Join-Path $imgDir ($p.Name + ".qcow2")
    Write-Host ("[{0}] {1}" -f $p.Name, $p.Category) -ForegroundColor Yellow
    Write-Host ("  CMake Preset: {0}" -f $p.Preset)
    Write-Host ("  Disk Command: qemu-img create -f qcow2 `"{0}`" {1}G" -f $disk, $p.DiskGb)
    Write-Host ("  Launch Cmd:   {0} {1} -drive file=`"{2}`",format=qcow2 -qmp tcp:127.0.0.1:{3},server=on,wait=off" -f $p.QemuBin, $p.Args, $disk, $p.QmpPort)
    Write-Host ("  Notes:        {0}" -f $p.Notes)
    if (-not $DryRun -and $ConfirmExecution) {
        if (-not (Get-Command qemu-img -ErrorAction SilentlyContinue)) {
            throw "qemu-img not found in PATH. Run install-prerequisites.ps1 first."
        }
        New-Item -ItemType Directory -Force -Path $imgDir | Out-Null
        if (-not (Test-Path $disk)) {
            & qemu-img create -f qcow2 $disk ("{0}G" -f $p.DiskGb)
            if ($LASTEXITCODE -ne 0) { throw "qemu-img create failed for $($p.Name)" }
        }
    }
}

if ($DryRun -or -not $ConfirmExecution) {
    Write-Host ""
    Write-Host ("DRY_RUN_COMPLETE: Previewed {0} isolated legacy VM profiles; zero disks or VMs created." -f @($selected).Count) -ForegroundColor Green
}
