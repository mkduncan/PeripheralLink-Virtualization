[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$PackageDir,
    [Parameter(Mandatory = $true)]
    [string]$CertPath,
    [Parameter(Mandatory = $true)]
    [string]$ProbeExe,
    [Parameter(Mandatory = $true)]
    [string]$ReportDir
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

New-Item -ItemType Directory -Force -Path $ReportDir | Out-Null

$infPath = Join-Path $PackageDir "pl_vserial.inf"
if (-not (Test-Path $infPath)) { throw "Missing $infPath" }
if (-not (Test-Path $CertPath)) { throw "Missing $CertPath" }
if (-not (Test-Path $ProbeExe)) { throw "Missing $ProbeExe" }

$os = Get-CimInstance Win32_OperatingSystem
$startOpts = (Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Control" -Name SystemStartOptions -ErrorAction SilentlyContinue).SystemStartOptions
$testSigningOn = ($startOpts -match '(?i)\bTESTSIGNING\b')
$cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($CertPath)
$thumb = $cert.Thumbprint

$installedStoreInf = $null
$pnputilExit = -1
$pnputilOut = ""
$probeJsonText = "{}"
$probeObj = $null
$pnpDevicesText = ""
$cleanupOut = ""

try {
    Import-Certificate -FilePath $CertPath -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
    Import-Certificate -FilePath $CertPath -CertStoreLocation "Cert:\LocalMachine\TrustedPublisher" | Out-Null

    $PSNativeCommandUseErrorActionPreference = $false
    $pnputilOut = (& pnputil.exe /add-driver $infPath /install 2>&1 | Out-String)
    $pnputilExit = $LASTEXITCODE
    Write-Host "pnputil exit=$pnputilExit"
    Write-Host $pnputilOut

    if ($pnputilOut -match '(oem\d+\.inf)') {
        $installedStoreInf = $Matches[1]
    }

    $probeOut = (& $ProbeExe $infPath 2>&1 | Out-String)
    $probeExit = $LASTEXITCODE
    Write-Host "umdf_probe.exe exit=$probeExit output=$probeOut"
    if ($probeExit -eq 0 -and $probeOut.Trim().StartsWith("{")) {
        $probeJsonText = $probeOut.Trim()
        $probeObj = $probeJsonText | ConvertFrom-Json
    }

    $pnpDevicesText = (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.FriendlyName -like "*PeripheralLink*" -or $_.InstanceId -like "*PeripheralLink*" } |
        Format-List | Out-String)
}
finally {
    if ($installedStoreInf) {
        $cleanupOut = (& pnputil.exe /delete-driver $installedStoreInf /uninstall /force 2>&1 | Out-String)
        Write-Host "Cleanup pnputil /delete-driver $installedStoreInf exit=$LASTEXITCODE"
        Write-Host $cleanupOut
    }
    Remove-Item "Cert:\LocalMachine\Root\$thumb" -Force -ErrorAction SilentlyContinue
    Remove-Item "Cert:\LocalMachine\TrustedPublisher\$thumb" -Force -ErrorAction SilentlyContinue
    if (Test-Path $PackageDir) { Remove-Item -Recurse -Force $PackageDir -ErrorAction SilentlyContinue }
    $certParent = Split-Path -Parent $CertPath
    if (Test-Path $certParent) { Remove-Item -Recurse -Force $certParent -ErrorAction SilentlyContinue }
}

$installedToStore = [bool]$installedStoreInf
$deviceStarted = $false
if ($probeObj -and $probeObj.created -and ($probeObj.update_driver_ok -or $probeObj.di_install_ok) -and (($probeObj.devnode_status -band 0x0A) -eq 0x0A) -and ($probeObj.problem_number -eq 0)) {
    $deviceStarted = $true
}

$setupApiLog = Join-Path $env:SystemRoot "INF\setupapi.dev.log"
$setupApiTailPath = Join-Path $ReportDir "setupapi-dev-tail.log"
if (Test-Path $setupApiLog) {
    Get-Content -Path $setupApiLog -Tail 150 -ErrorAction SilentlyContinue | Set-Content -Path $setupApiTailPath -Encoding UTF8
}

$report = [PSCustomObject]@{
    os_caption           = $os.Caption
    os_version           = $os.Version
    os_build             = $os.BuildNumber
    system_start_options = "$startOpts"
    testsigning_enabled  = $testSigningOn
    pnputil_exit         = $pnputilExit
    installed_to_store   = $installedToStore
    oem_inf_name         = $installedStoreInf
    device_started       = $deviceStarted
    probe                = $probeObj
    pnputil_output       = $pnputilOut.Trim()
    cleanup_output       = $cleanupOut.Trim()
}

$jsonPath = Join-Path $ReportDir "umdf-probe-report.json"
$txtPath = Join-Path $ReportDir "umdf-probe.txt"
$report | ConvertTo-Json -Depth 6 | Set-Content -Path $jsonPath -Encoding UTF8
$txtBody = @"
OS: $($os.Caption) ($($os.Version) build $($os.BuildNumber))
SystemStartOptions: $startOpts
Test-signing enabled on runner: $testSigningOn
pnputil /add-driver exit: $pnputilExit
Installed to driver store: $installedToStore ($installedStoreInf)
Device started: $deviceStarted

--- pnputil output ---
$($pnputilOut.Trim())

--- umdf_probe.exe JSON ---
$probeJsonText

--- pnputil cleanup ---
$($cleanupOut.Trim())
"@
Set-Content -Path $txtPath -Value $txtBody -Encoding UTF8

$eventsPath = Join-Path $ReportDir "umdf-events.txt"
$evLines = New-Object System.Collections.Generic.List[string]
$evLines.Add("=== In-box WDF Binary Versions (read-only) ===")
foreach ($wdfBin in @(
    (Join-Path $env:SystemRoot "System32\drivers\UMDF\WUDFx02000.dll"),
    (Join-Path $env:SystemRoot "System32\drivers\Wdf01000.sys")
)) {
    if (Test-Path $wdfBin) {
        $vi = (Get-Item $wdfBin).VersionInfo
        $evLines.Add("$wdfBin : FileVersion=$($vi.FileVersion) ProductVersion=$($vi.ProductVersion)")
    } else {
        $evLines.Add("$wdfBin : not found")
    }
}
$evLines.Add("")
$evLines.Add("=== Service WudfSvc (read-only status) ===")
$wudfSvc = Get-Service -Name WudfSvc -ErrorAction SilentlyContinue
if ($wudfSvc) {
    $evLines.Add("Name=$($wudfSvc.Name) Status=$($wudfSvc.Status) StartType=$($wudfSvc.StartType)")
} else {
    $evLines.Add("WudfSvc service not found")
}
foreach ($logName in @("Microsoft-Windows-DriverFrameworks-UserMode/Operational", "System")) {
    $evLines.Add("")
    $evLines.Add("=== Recent Events: $logName ===")
    try {
        $evts = Get-WinEvent -LogName $logName -MaxEvents 30 -ErrorAction Stop
        foreach ($ev in $evts) {
            $msgOneLine = ($ev.Message -replace '\r?\n', ' ')
            $evLines.Add(("{0:o} [{1}] Id={2} {3}: {4}" -f $ev.TimeCreated, $ev.LevelDisplayName, $ev.Id, $ev.ProviderName, $msgOneLine))
        }
    } catch {
        $evLines.Add("Unavailable or empty: $($_.Exception.Message)")
    }
}
Set-Content -Path $eventsPath -Value ($evLines -join "`r`n") -Encoding UTF8

Write-Host "=== UMDF Probe Factual Report ==="
Write-Host $txtBody
