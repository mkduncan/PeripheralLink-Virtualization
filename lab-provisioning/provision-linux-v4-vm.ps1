<#
.SYNOPSIS
    Prepares / provisions an isolated Linux V4 kernel-module QEMU VM.
.DESCRIPTION
    SAFE BY DEFAULT: Runs in -DryRun mode unless -DryRun:$false -ConfirmExecution is passed.
    Configures QEMU with emulated 16550A UART, IEEE 1284 parallel port, qemu-xhci USB controller,
    strictly isolated networking (-netdev user,id=net0,restrict=on), and localhost QMP control
    socket so PeripheralLink-Virtualization's QMP orchestrator and Linux V4 kernel modules
    (dummy_hcd, usbip, hci_vhci, mac80211_hwsim, ppdev) run end-to-end inside a disposable guest.
#>
[CmdletBinding()]
param(
    [switch]$DryRun = $true,
    [switch]$ConfirmExecution = $false,
    [string]$LabRoot = (Join-Path $env:LOCALAPPDATA "PeripheralLink-Lab"),
    [string]$LinuxCloudImagePath = "",
    [int]$MemoryMb = 2048,
    [int]$Cpus = 2,
    [int]$DiskSizeGb = 12,
    [int]$QmpPort = 4444,
    [int]$SerialPort = 4550
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$vmDir    = Join-Path $LabRoot "images\linux-v4-vm"
$diskPath = Join-Path $vmDir "linux-v4-kernel.qcow2"
$guestSh  = Join-Path $PSScriptRoot "linux-v4-guest-verify.sh"

$qemuArgs = @(
    "-name", "pl-linux-v4-kernel-lab",
    "-machine", "q35,accel=tcg",
    "-cpu", "qemu64",
    "-smp", "$Cpus",
    "-m", "$MemoryMb",
    "-drive", "file=`"$diskPath`",if=virtio,format=qcow2",
    "-netdev", "user,id=net0,restrict=on",
    "-device", "virtio-net-pci,netdev=net0,mac=02:50:4C:20:00:01",
    "-device", "qemu-xhci,id=xhci0",
    "-chardev", "socket,id=plser0,host=127.0.0.1,port=$SerialPort,server=on,wait=off",
    "-device", "isa-serial,chardev=plser0",
    "-chardev", "file,id=plpar0,path=`"$vmDir\lpt0.out`"",
    "-device", "isa-parallel,chardev=plpar0",
    "-qmp", "tcp:127.0.0.1:$QmpPort,server=on,wait=off",
    "-nographic"
)

Write-Host "=== PeripheralLink Linux V4 Kernel-Module QEMU VM Provisioner ===" -ForegroundColor Cyan
Write-Host ("Mode:        " + ($(if ($DryRun -or -not $ConfirmExecution) { "DRY-RUN (Read-Only)" } else { "EXECUTE" })))
Write-Host ("VM Disk:     " + $diskPath + " (" + $DiskSizeGb + " GB qcow2)")
Write-Host ("QMP Control: 127.0.0.1:" + $QmpPort + " (matches pl_qemu_orchestrator)")
Write-Host ("Emulated HW: 16550A UART (TCP 127.0.0.1:$SerialPort), IEEE 1284 ISA Parallel, qemu-xhci, Isolated virtio-net")
Write-Host ("In-Guest V4: " + $guestSh)
Write-Host ""
Write-Host "Planned Commands:" -ForegroundColor Yellow
Write-Host ("  1. Build guest rootfs/kernel (optional): sh ..\qemu\scripts\build_guest_image.sh build")
Write-Host ("  2. qemu-img create -f qcow2 `"$diskPath`" ${DiskSizeGb}G")
Write-Host ("  3. qemu-system-x86_64 " + ($qemuArgs -join " "))
Write-Host ("  4. Inside guest: sudo sh linux-v4-guest-verify.sh")

if ($DryRun -or -not $ConfirmExecution) {
    Write-Host ""
    Write-Host "DRY_RUN_COMPLETE: Zero VM disks created and zero QEMU processes started." -ForegroundColor Green
    exit 0
}

if (-not (Get-Command qemu-img -ErrorAction SilentlyContinue)) {
    throw "qemu-img not found in PATH. Run install-prerequisites.ps1 -DryRun:`$false -ConfirmExecution first."
}
New-Item -ItemType Directory -Force -Path $vmDir | Out-Null
if ($LinuxCloudImagePath -and (Test-Path $LinuxCloudImagePath)) {
    & qemu-img create -f qcow2 -b $LinuxCloudImagePath -F qcow2 $diskPath "${DiskSizeGb}G"
} elseif (-not (Test-Path $diskPath)) {
    & qemu-img create -f qcow2 $diskPath "${DiskSizeGb}G"
}
if ($LASTEXITCODE -ne 0) { throw "qemu-img create failed" }
Write-Host "Provisioned Linux V4 qcow2 disk at $diskPath." -ForegroundColor Green
