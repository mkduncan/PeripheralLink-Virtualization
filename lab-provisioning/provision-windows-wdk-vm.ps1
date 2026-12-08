<#
.SYNOPSIS
    Prepares / provisions a disposable Windows 10/11 WDK + Test-Signing QEMU VM.
.DESCRIPTION
    SAFE BY DEFAULT: Runs in -DryRun mode unless -DryRun:$false -ConfirmExecution is specified.
    Enforces strict network isolation (-netdev user,id=net0,restrict=on), localhost-only QMP,
    and thin qcow2 snapshots so the host machine is NEVER modified for WDK/Driver Verifier runs.
#>
[CmdletBinding()]
param(
    [switch]$DryRun = $true,
    [switch]$ConfirmExecution = $false,
    [string]$LabRoot = (Join-Path $env:LOCALAPPDATA "PeripheralLink-Lab"),
    [string]$WindowsIsoPath = "",
    [string]$VirtioDriversIsoPath = "",
    [int]$MemoryMb = 4096,
    [int]$Cpus = 2,
    [int]$DiskSizeGb = 60,
    [int]$QmpPort = 4445
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$vmDir    = Join-Path $LabRoot "images\win-wdk-vm"
$diskPath = Join-Path $vmDir "win-wdk-testsigning.qcow2"
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$guestScript = Join-Path $PSScriptRoot "guest-wdk-build-and-verify.ps1"

$accel = "tcg" # Switch to "-accel whpx,kernel-irqchip=off" once HypervisorPlatform is enabled
$qemuArgs = @(
    "-name", "pl-win-wdk-disposable",
    "-machine", "q35,accel=$accel",
    "-cpu", "qemu64",
    "-smp", "$Cpus",
    "-m", "$MemoryMb",
    "-drive", "file=`"$diskPath`",if=virtio,format=qcow2",
    "-netdev", "user,id=net0,restrict=on",
    "-device", "e1000e,netdev=net0,mac=02:50:4C:10:00:01",
    "-device", "qemu-xhci,id=xhci0",
    "-qmp", "tcp:127.0.0.1:$QmpPort,server=on,wait=off",
    "-display", "sdl"
)
if ($WindowsIsoPath) { $qemuArgs += @("-cdrom", "`"$WindowsIsoPath`"") }
if ($VirtioDriversIsoPath) { $qemuArgs += @("-drive", "file=`"$VirtioDriversIsoPath`",media=cdrom") }

Write-Host "=== PeripheralLink Disposable Windows WDK + Test-Signing VM Provisioner ===" -ForegroundColor Cyan
Write-Host ("Mode:         " + ($(if ($DryRun -or -not $ConfirmExecution) { "DRY-RUN (Read-Only)" } else { "EXECUTE" })))
Write-Host ("VM Disk:      " + $diskPath + " (" + $DiskSizeGb + " GB thin qcow2)")
Write-Host ("QMP Control:  127.0.0.1:" + $QmpPort + " (loopback only)")
Write-Host ("Network:      ISOLATED (-netdev user,restrict=on, LAA MAC 02:50:4C:10:00:01)")
Write-Host ("Guest Runner: " + $guestScript)
Write-Host ("Workspace:    " + $repoRoot)
Write-Host ""
Write-Host "Planned Creation & Snapshot Sequence:" -ForegroundColor Yellow
Write-Host ("  1. qemu-img create -f qcow2 `"$diskPath`" ${DiskSizeGb}G")
Write-Host ("  2. qemu-system-x86_64 " + ($qemuArgs -join " "))
Write-Host ("  3. Inside guest ONLY: Install VS Build Tools + Windows 11 WDK (matching SDK version)")
Write-Host ("  4. Create clean snapshot: qemu-img snapshot -c base-clean `"$diskPath`"")
Write-Host ("  5. Inside guest ONLY: Run guest-wdk-build-and-verify.ps1 -ForceInsideVm")
Write-Host ("  6. Roll back cleanly after verification: qemu-img snapshot -a base-clean `"$diskPath`"")

if ($DryRun -or -not $ConfirmExecution) {
    Write-Host ""
    Write-Host "DRY_RUN_COMPLETE: Zero VM disks created and zero QEMU processes started." -ForegroundColor Green
    exit 0
}

if (-not (Get-Command qemu-img -ErrorAction SilentlyContinue)) {
    throw "qemu-img not found in PATH. Run install-prerequisites.ps1 -DryRun:`$false -ConfirmExecution first."
}
if (-not $WindowsIsoPath -or -not (Test-Path $WindowsIsoPath)) {
    throw "Specify a valid -WindowsIsoPath pointing to your licensed Windows 10/11 evaluation or installation ISO."
}

New-Item -ItemType Directory -Force -Path $vmDir | Out-Null
if (-not (Test-Path $diskPath)) {
    & qemu-img create -f qcow2 $diskPath "${DiskSizeGb}G"
    if ($LASTEXITCODE -ne 0) { throw "qemu-img create failed" }
}
Write-Host "Provisioned thin disk at $diskPath. Launch QEMU with the command above to complete OS/WDK setup." -ForegroundColor Green
