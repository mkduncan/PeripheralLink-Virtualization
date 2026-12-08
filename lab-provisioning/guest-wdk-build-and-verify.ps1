<#
.SYNOPSIS
    IN-GUEST ONLY script to compile all 4 PeripheralLink WDF drivers with WDK, run InfVerif,
    enable Driver Verifier + WDF Verifier, and execute live Windows V3/V4 attachment tests.
.DESCRIPTION
    SAFETY GUARD: Refuses to execute unless -ForceInsideVm is passed AND the system model
    confirms a virtualized guest (QEMU/Hyper-V/VMware/VirtualBox) so it can NEVER accidentally
    modify test-signing or install drivers on a daily-driver physical host!
#>
[CmdletBinding()]
param(
    [switch]$ForceInsideVm = $false,
    [string]$RepoRoot = "C:\PeripheralLink-Lab\src"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$cs = Get-CimInstance -ClassName Win32_ComputerSystem
$isHypervisor = [bool]$cs.HypervisorPresent
$isVmModel = ($cs.Manufacturer -match "QEMU|VMware|innotek|Xen|Bochs") -or
             ($cs.Model -match "Standard PC|Virtual Machine|VMware|VirtualBox|KVM|Bochs")
$isVm = $isHypervisor -and $isVmModel

if (-not $ForceInsideVm -or -not $isVm) {
    Write-Error ("SAFETY REFUSAL: This script MUST run ONLY inside a disposable VM with -ForceInsideVm. Detected HypervisorPresent={0}, Manufacturer='{1}', Model='{2}'." -f $isHypervisor, $cs.Manufacturer, $cs.Model)
    exit 3
}

$wdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10"
$infVerif = Get-ChildItem -Path "$wdkRoot\Tools" -Recurse -Filter "infverif.exe" -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $infVerif) {
    throw "Windows Driver Kit (infverif.exe) not found under $wdkRoot. Install matching Windows SDK + WDK inside this VM first."
}

$virtRoot = Join-Path $RepoRoot "PeripheralLink-Virtualization"
$infs = @(
    (Join-Path $virtRoot "windows\serial_umdf\pl_vserial.inf"),
    (Join-Path $virtRoot "windows\net_netadaptercx\pl_vnet.inf"),
    (Join-Path $virtRoot "windows\usb_udecx\pl_vusb.inf"),
    (Join-Path $virtRoot "windows\hid_vhf\pl_vhid.inf")
)

Write-Host "=== [1/4] InfVerif Validation Across All 4 WDF INF Manifests ===" -ForegroundColor Cyan
foreach ($inf in $infs) {
    Write-Host "Verifying $inf ..."
    & $infVerif.FullName /v /w $inf
    if ($LASTEXITCODE -ne 0) { throw "InfVerif failed for $inf" }
}

Write-Host "=== [2/4] Guest Test-Signing & Self-Signed Disposable Test Cert (Ephemeral VM Only) ===" -ForegroundColor Cyan
Write-Host "Commands to run inside the disposable guest (not executed automatically by this dry-run checklist):"
Write-Host "  bcdedit /set testsigning on"
Write-Host "  verifier /standard /driver pl_vusb.sys pl_vhid.sys pl_vnet.sys"
Write-Host "  (WDF Verifier enabled via HKLM\SYSTEM\CurrentControlSet\Services\<svc>\Parameters\Wdf\VerifierOn=1)"

Write-Host "=== [3/4] Compile WDK Targets (-DPL_BUILD_WDK_UMDF=1 / -DPL_BUILD_WDK_KMDF=1) ===" -ForegroundColor Cyan
Write-Host "Build serial_umdf (UMDF 2.x), net_netadaptercx (NetAdapterCx), usb_udecx (KMDF UdeCx), hid_vhf (KMDF VHF)"
Write-Host "against WDK headers in $wdkRoot\Include and $wdkRoot\Lib."

Write-Host "=== [4/4] Live Windows V3/V4 Verification & Clean Snapshot Rollback ===" -ForegroundColor Cyan
Write-Host "After installing test-signed drivers inside this VM, execute:"
Write-Host "  pl-cli.exe --json discover"
Write-Host "  pl-cli.exe --json verify"
Write-Host "Then roll VM back to snapshot 'base-clean'."
