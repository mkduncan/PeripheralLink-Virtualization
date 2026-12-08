<#
.SYNOPSIS
    Preflights host virtualization readiness and prepares QEMU installation.
.DESCRIPTION
    SAFE BY DEFAULT: Runs strictly in read-only -DryRun mode unless BOTH -DryRun:$false
    and -ConfirmExecution are explicitly passed by the owner. Never modifies host drivers,
    test-signing, firewall rules, or network adapters.
#>
[CmdletBinding()]
param(
    [switch]$DryRun = $true,
    [switch]$ConfirmExecution = $false,
    [string]$LabRoot = (Join-Path $env:LOCALAPPDATA "PeripheralLink-Lab")
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

Write-Host "=== PeripheralLink Lab Prerequisites Preflight ===" -ForegroundColor Cyan
Write-Host ("Mode: " + ($(if ($DryRun -or -not $ConfirmExecution) { "DRY-RUN (Read-Only; zero changes)" } else { "EXECUTE" })))
Write-Host ("Planned Lab Storage Root: " + $LabRoot)

# 1. Host CPU & Virtualization capability check (read-only WMI/CIM)
$cpu = Get-CimInstance -ClassName Win32_Processor | Select-Object -First 1
$os  = Get-CimInstance -ClassName Win32_OperatingSystem
$driveLetter = (Split-Path -Qualifier $LabRoot).TrimEnd(':')
$vol = Get-CimInstance -ClassName Win32_LogicalDisk -Filter "DeviceID='${driveLetter}:'"
$freeGb = if ($vol) { [math]::Round($vol.FreeSpace / 1GB, 1) } else { 0 }
$ramGb  = [math]::Round($os.TotalVisibleMemorySize / 1MB, 1)

Write-Host ("Host OS:   {0} ({1})" -f $os.Caption, $os.OSArchitecture)
Write-Host ("Host CPU:  {0} | VirtualizationFirmwareEnabled={1}" -f $cpu.Name, $cpu.VirtualizationFirmwareEnabled)
Write-Host ("Host RAM:  {0} GiB | Free Disk ({1}:): {2} GiB" -f $ramGb, $driveLetter, $freeGb)

# 2. Check existing tools
$qemuX64 = Get-Command qemu-system-x86_64 -ErrorAction SilentlyContinue
$qemuImg = Get-Command qemu-img -ErrorAction SilentlyContinue
$winget  = Get-Command winget -ErrorAction SilentlyContinue
$wsl     = Get-Command wsl.exe -ErrorAction SilentlyContinue

Write-Host ("qemu-system-x86_64: " + ($(if ($qemuX64) { $qemuX64.Source } else { "NOT INSTALLED (planned)" })))
Write-Host ("qemu-img:           " + ($(if ($qemuImg) { $qemuImg.Source } else { "NOT INSTALLED (planned)" })))
Write-Host ("winget:             " + ($(if ($winget)  { $winget.Source } else { "NOT FOUND" })))
Write-Host ("wsl.exe:            " + ($(if ($wsl)     { $wsl.Source } else { "NOT FOUND" })))

# 3. Planned installation commands
$plannedCommands = @(
    "winget install --id SoftwareFreedomConservancy.QEMU --exact --source winget --accept-package-agreements --accept-source-agreements",
    "# Optional: Enable Windows Hypervisor Platform (WHPX) for hardware-accelerated QEMU on Windows:",
    "# Enable-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform -NoRestart",
    "# Create isolated lab directory tree (outside git repos):",
    "New-Item -ItemType Directory -Force -Path `"$LabRoot\images`", `"$LabRoot\iso`", `"$LabRoot\qmp`", `"$LabRoot\logs`""
)

Write-Host ""
Write-Host "Planned Commands:" -ForegroundColor Yellow
foreach ($c in $plannedCommands) {
    Write-Host ("  " + $c)
}

if ($DryRun -or -not $ConfirmExecution) {
    Write-Host ""
    Write-Host "DRY_RUN_COMPLETE: No software was installed and no host state was modified." -ForegroundColor Green
    Write-Host "To execute later, run: .\install-prerequisites.ps1 -DryRun:`$false -ConfirmExecution"
    exit 0
}

if (-not $winget) {
    throw "winget is required for automated QEMU installation; install QEMU manually from https://www.qemu.org/download/#windows"
}

New-Item -ItemType Directory -Force -Path `
    (Join-Path $LabRoot "images"), `
    (Join-Path $LabRoot "iso"), `
    (Join-Path $LabRoot "qmp"), `
    (Join-Path $LabRoot "logs") | Out-Null

if (-not $qemuX64) {
    Write-Host "Installing QEMU via winget..."
    & winget install --id SoftwareFreedomConservancy.QEMU --exact --source winget --accept-package-agreements --accept-source-agreements
    if ($LASTEXITCODE -ne 0) { throw "winget QEMU install failed with exit code $LASTEXITCODE" }
}

Write-Host "PREREQUISITES_READY: QEMU and lab directories provisioned at $LabRoot" -ForegroundColor Green
