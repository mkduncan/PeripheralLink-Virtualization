[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet("pl_vserial", "pl_vhid", "pl_vnet", "pl_vusb")]
    [string]$DriverName,
    [Parameter(Mandatory = $true)]
    [ValidateSet("umdf", "kmdf")]
    [string]$Kind,
    [Parameter(Mandatory = $true)]
    [string]$PackageDir,
    [Parameter(Mandatory = $true)]
    [string]$CertPath,
    [Parameter(Mandatory = $true)]
    [string]$HarnessExe,
    [Parameter(Mandatory = $true)]
    [string]$ReportDir,
    [switch]$RequireHelloOk = $false,
    [switch]$RequireVerifierCounters = $false
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

New-Item -ItemType Directory -Force -Path $ReportDir | Out-Null

$infPath = Join-Path $PackageDir "$DriverName.inf"
$sysFileName = "$DriverName.sys"
if (-not (Test-Path $infPath)) { throw "Missing $infPath" }
if (-not (Test-Path $CertPath)) { throw "Missing $CertPath" }
if (-not (Test-Path $HarnessExe)) { throw "Missing $HarnessExe" }

$os = Get-CimInstance Win32_OperatingSystem
$startOpts = (Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Control" -Name SystemStartOptions -ErrorAction SilentlyContinue).SystemStartOptions
$testSigningOn = ($startOpts -match '(?i)\bTESTSIGNING\b')
$cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($CertPath)
$thumb = $cert.Thumbprint

$wdfRegPath = if ($Kind -eq "kmdf") {
    "HKLM:\SYSTEM\CurrentControlSet\Services\$DriverName\Parameters\Wdf"
} else {
    "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\WUDF\Services\$DriverName\Parameters\Wdf"
}

$installedStoreInf = $null
$pnputilExit = -1
$pnputilOut = ""
$installJson = "{}"
$installObj = $null
$retestJson = ""
$retestObj = $null
$cleanupOut = ""
$scQueryOut = ""
$pnpDevicesText = ""

$verifierVolatilePreFlagsExit = -1
$verifierVolatilePreAddExit = -1
$verifierVolatilePostAddExit = -1
$verifierQueryLoadedOut = ""
$verifierQuerySettingsOut = ""
$verifierListedLoaded = $false
$verifierMode = "none"
$verifierActiveCommand = ""
$verifierFlagsHex = "0x00000000"
$verifierHasActiveChecks = $false
$verifierUsedDifNow = $false
$verifierNonzeroStats = $false
$verifierHelpOut = ""
$verifierVolatileText = New-Object System.Collections.Generic.List[string]

$PSNativeCommandUseErrorActionPreference = $false

try {
    # 1. Pre-load Framework Verifier (KMDF or UMDF) via driver registry Parameters\Wdf key
    New-Item -Path $wdfRegPath -Force | Out-Null
    Set-ItemProperty -Path $wdfRegPath -Name "VerifierOn" -Value 1 -Type DWord -Force
    Set-ItemProperty -Path $wdfRegPath -Name "VerboseOn" -Value 1 -Type DWord -Force
    Set-ItemProperty -Path $wdfRegPath -Name "VerifyDownLevel" -Value 1 -Type DWord -Force
    Set-ItemProperty -Path $wdfRegPath -Name "DbgBreakOnError" -Value 0 -Type DWord -Force
    if ($Kind -eq "kmdf") {
        Set-ItemProperty -Path $wdfRegPath -Name "EnhancedVerifierOptions" -Value 1 -Type DWord -Force
    }
    Write-Host "Configured WDF Framework Verifier at $wdfRegPath"

    # 2. Pre-load Driver Verifier live settings (no reboot) for KMDF drivers
    if ($Kind -eq "kmdf") {
        $verifierHelpOut = (& verifier.exe /? 2>&1 | Out-String)
        Set-Content -Path (Join-Path $ReportDir "verifier-help.txt") -Value $verifierHelpOut -Encoding UTF8

        $difArgSets = @(
            @("/dif", "1", "2", "4", "5", "6", "8", "9", "12", "18", "20", "/driver", $sysFileName, "/now"),
            @("/dif", "1", "2", "4", "5", "6", "8", "9", "12", "18", "20", "/now", "/driver", $sysFileName),
            @("/dif", "1", "2", "4", "5", "6", "8", "9", "12", "/driver", $sysFileName, "/now"),
            @("/dif", "1", "2", "4", "5", "6", "8", "9", "12", "/now", "/driver", $sysFileName),
            @("/dif", "1", "4", "5", "6", "/driver", $sysFileName, "/now"),
            @("/dif", "1", "4", "5", "6", "/now", "/driver", $sysFileName),
            @("/dif", "1", "/driver", $sysFileName, "/now"),
            @("/dif", "1", "/now", "/driver", $sysFileName)
        )
        foreach ($difArgs in $difArgSets) {
            $cmdLabel = "verifier $($difArgs -join ' ')"
            $vdOut = (& verifier.exe @difArgs 2>&1 | Out-String)
            $vdExit = $LASTEXITCODE
            $verifierVolatileText.Add("=== $cmdLabel (exit=$vdExit) ===")
            $verifierVolatileText.Add($vdOut.Trim())
            if ($vdExit -eq 0) {
                $verifierMode = "dif_now"
                $verifierUsedDifNow = $true
                $verifierActiveCommand = $cmdLabel
                $verifierVolatilePreFlagsExit = 0
                $verifierVolatilePreAddExit = 0
                break
            }
        }

        if (-not $verifierUsedDifNow) {
            $difSetOut = (& verifier.exe /dif 1 2 4 5 6 8 9 12 /driver $sysFileName 2>&1 | Out-String)
            $difSetExit = $LASTEXITCODE
            $verifierVolatileText.Add("=== two-step verifier /dif 1 2 4 5 6 8 9 12 /driver $sysFileName (exit=$difSetExit) ===")
            $verifierVolatileText.Add($difSetOut.Trim())
            if ($difSetExit -eq 0) {
                $difNowOut = (& verifier.exe /dif /now 2>&1 | Out-String)
                $difNowExit = $LASTEXITCODE
                $verifierVolatileText.Add("=== two-step verifier /dif /now (exit=$difNowExit) ===")
                $verifierVolatileText.Add($difNowOut.Trim())
                if ($difNowExit -eq 0) {
                    $verifierMode = "dif_now"
                    $verifierUsedDifNow = $true
                    $verifierActiveCommand = "verifier /dif 1 2 4 5 6 8 9 12 /driver $sysFileName && verifier /dif /now"
                    $verifierVolatilePreFlagsExit = 0
                    $verifierVolatilePreAddExit = 0
                } else {
                    $difNowClassesOut = (& verifier.exe /dif 1 2 4 5 6 8 9 12 /now 2>&1 | Out-String)
                    $difNowClassesExit = $LASTEXITCODE
                    $verifierVolatileText.Add("=== two-step verifier /dif 1 2 4 5 6 8 9 12 /now (exit=$difNowClassesExit) ===")
                    $verifierVolatileText.Add($difNowClassesOut.Trim())
                    if ($difNowClassesExit -eq 0) {
                        $verifierMode = "dif_now"
                        $verifierUsedDifNow = $true
                        $verifierActiveCommand = "verifier /dif 1 2 4 5 6 8 9 12 /driver $sysFileName && verifier /dif 1 2 4 5 6 8 9 12 /now"
                        $verifierVolatilePreFlagsExit = 0
                        $verifierVolatilePreAddExit = 0
                    } else {
                        $vClr = (& verifier.exe /reset 2>&1 | Out-String)
                        $verifierVolatileText.Add("=== two-step fallback verifier /reset (exit=$LASTEXITCODE) ===")
                        $verifierVolatileText.Add($vClr.Trim())
                    }
                }
            }
        }

        if (-not $verifierUsedDifNow) {
            $vaOut = (& verifier.exe /volatile /adddriver $sysFileName 2>&1 | Out-String)
            $verifierVolatilePreAddExit = $LASTEXITCODE
            $verifierVolatileText.Add("=== pre-load verifier /volatile /adddriver $sysFileName (exit=$verifierVolatilePreAddExit) ===")
            $verifierVolatileText.Add($vaOut.Trim())

            $volFlagsList = @("0x00000600", "0x00000400", "0x00000200")
            $volSucceededFlag = ""
            foreach ($vf in $volFlagsList) {
                $vfOut = (& verifier.exe /volatile /flags $vf 2>&1 | Out-String)
                $verifierVolatilePreFlagsExit = $LASTEXITCODE
                $verifierVolatileText.Add("=== verifier /volatile /flags $vf (exit=$verifierVolatilePreFlagsExit) ===")
                $verifierVolatileText.Add($vfOut.Trim())
                if ($verifierVolatilePreFlagsExit -eq 0) {
                    $volSucceededFlag = $vf
                    break
                }
            }

            if ($volSucceededFlag -or $verifierVolatilePreAddExit -eq 0) {
                $verifierMode = "volatile"
                $verifierActiveCommand = if ($volSucceededFlag) {
                    "verifier /volatile /adddriver $sysFileName && verifier /volatile /flags $volSucceededFlag"
                } else {
                    "verifier /volatile /adddriver $sysFileName"
                }
            }
        }

        $preQueryOut = (& verifier.exe /query 2>&1 | Out-String)
        $verifierVolatileText.Add("=== pre-load verifier /query (exit=$LASTEXITCODE) ===")
        $verifierVolatileText.Add($preQueryOut.Trim())

        Write-Host ($verifierVolatileText -join "`n")
    }

    # 3. Trust ephemeral job-local throwaway cert
    Import-Certificate -FilePath $CertPath -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
    Import-Certificate -FilePath $CertPath -CertStoreLocation "Cert:\LocalMachine\TrustedPublisher" | Out-Null

    # 4. Install driver package into store
    $pnputilOut = (& pnputil.exe /add-driver $infPath /install 2>&1 | Out-String)
    $pnputilExit = $LASTEXITCODE
    Write-Host "pnputil /add-driver exit=$pnputilExit"
    Write-Host $pnputilOut
    if ($pnputilOut -match '(oem\d+\.inf)') {
        $installedStoreInf = $Matches[1]
    }

    # 5. Create root devnode, bind driver, verify started, exercise IOCTLs
    $installOut = (& $HarnessExe --install-and-test --driver $DriverName --inf $infPath 2>&1 | Out-String)
    $installExit = $LASTEXITCODE
    Write-Host "hosted_driver_load (--install-and-test) exit=$installExit output=$installOut"
    $trimmedInstall = $installOut.Trim()
    if ($trimmedInstall.StartsWith("{")) {
        $installJson = $trimmedInstall
        $installObj = $installJson | ConvertFrom-Json
    }

    # 6. While loaded: inspect service state, PnP devices, and Driver Verifier counters
    if ($Kind -eq "kmdf") {
        $scQueryOut = (& sc.exe query $DriverName 2>&1 | Out-String)
    }
    $pnpDevicesText = (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.FriendlyName -like "*PeripheralLink*" -or $_.InstanceId -like "*PeripheralLink*" -or $_.InstanceId -like "*VID_1209*" } |
        Format-List | Out-String)

    if ($Kind -eq "kmdf") {
        $verifierQueryLoadedOut = (& verifier.exe /query 2>&1 | Out-String)
        $verifierQuerySettingsOut = (& verifier.exe /querysettings 2>&1 | Out-String)
        $verifierListedLoaded = ($verifierQueryLoadedOut -match [regex]::Escape($sysFileName))

        if (-not $verifierListedLoaded -and -not $verifierUsedDifNow) {
            # Some Windows builds only attach /volatile /adddriver after the driver image is loaded in memory
            $vaPost = (& verifier.exe /volatile /adddriver $sysFileName 2>&1 | Out-String)
            $verifierVolatilePostAddExit = $LASTEXITCODE
            $verifierVolatileText.Add("=== post-load verifier /volatile /adddriver $sysFileName (exit=$verifierVolatilePostAddExit) ===")
            $verifierVolatileText.Add($vaPost.Trim())

            $retestOut = (& $HarnessExe --test-only --driver $DriverName 2>&1 | Out-String)
            $retestTrim = $retestOut.Trim()
            if ($retestTrim.StartsWith("{")) {
                $retestJson = $retestTrim
                $retestObj = $retestJson | ConvertFrom-Json
            }
            $verifierQueryLoadedOut = (& verifier.exe /query 2>&1 | Out-String)
            $verifierQuerySettingsOut = (& verifier.exe /querysettings 2>&1 | Out-String)
            $verifierListedLoaded = ($verifierQueryLoadedOut -match [regex]::Escape($sysFileName))
        }

        if ($verifierQueryLoadedOut -match 'Verifier Flags:\s*(0x[0-9a-fA-F]+)') {
            $verifierFlagsHex = $Matches[1]
        }
        $verifierHasActiveChecks = ($verifierFlagsHex -ne "0x00000000") -or
            ($verifierQuerySettingsOut -match 'Active Rule Classes:\s+(?!None\b)\S') -or
            ($verifierQueryLoadedOut -match 'Active Rule Classes:\s+(?!None\b)\S')
        $verifierNonzeroStats = [bool](
            ($verifierQueryLoadedOut -match 'load:\s*[1-9]\d*') -or
            ($verifierQueryLoadedOut -match '(Raise IRQLs|Acquire Spin Locks|Pool Allocations Attempted):\s*[1-9]\d*')
        )

        Write-Host "=== verifier /query (while $DriverName loaded) ==="
        Write-Host $verifierQueryLoadedOut
        Write-Host "=== verifier /querysettings (while $DriverName loaded) ==="
        Write-Host $verifierQuerySettingsOut
    }
}
finally {
    try {
        $rmOut = (& $HarnessExe --remove --driver $DriverName 2>&1 | Out-String)
        Write-Host "hosted_driver_load --remove: $($rmOut.Trim())"
    } catch {}

    if ($installedStoreInf) {
        $cleanupOut = (& pnputil.exe /delete-driver $installedStoreInf /uninstall /force 2>&1 | Out-String)
        Write-Host "pnputil /delete-driver $installedStoreInf exit=$LASTEXITCODE"
        Write-Host $cleanupOut
    }

    if ($Kind -eq "kmdf") {
        Start-Sleep -Seconds 1
        try {
            if ($verifierUsedDifNow) {
                $vsOut = (& verifier.exe /stop 2>&1 | Out-String)
                $verifierVolatileText.Add("=== cleanup verifier /stop (exit=$LASTEXITCODE) ===")
                $verifierVolatileText.Add($vsOut.Trim())
            }
            $vrOut = (& verifier.exe /volatile /removedriver $sysFileName 2>&1 | Out-String)
            $verifierVolatileText.Add("=== cleanup verifier /volatile /removedriver $sysFileName (exit=$LASTEXITCODE) ===")
            $verifierVolatileText.Add($vrOut.Trim())
            $vReset = (& verifier.exe /reset 2>&1 | Out-String)
            $verifierVolatileText.Add("=== cleanup verifier /reset (exit=$LASTEXITCODE) ===")
            $verifierVolatileText.Add($vReset.Trim())
        } catch {}
    }

    Remove-Item "Cert:\LocalMachine\Root\$thumb" -Force -ErrorAction SilentlyContinue
    Remove-Item "Cert:\LocalMachine\TrustedPublisher\$thumb" -Force -ErrorAction SilentlyContinue
    if (Test-Path $wdfRegPath) {
        Remove-Item -Recurse -Force $wdfRegPath -ErrorAction SilentlyContinue
    }
    if (Test-Path $PackageDir) { Remove-Item -Recurse -Force $PackageDir -ErrorAction SilentlyContinue }
    $certParent = Split-Path -Parent $CertPath
    if (Test-Path $certParent) { Remove-Item -Recurse -Force $certParent -ErrorAction SilentlyContinue }
}

if ($Kind -eq "kmdf") {
    Set-Content -Path (Join-Path $ReportDir "verifier-volatile-setup.txt") -Value ($verifierVolatileText -join "`r`n") -Encoding UTF8
    Set-Content -Path (Join-Path $ReportDir "verifier-query-loaded.txt") -Value ("=== verifier /query ===`r`n$verifierQueryLoadedOut`r`n=== verifier /querysettings ===`r`n$verifierQuerySettingsOut") -Encoding UTF8
}

$setupApiLog = Join-Path $env:SystemRoot "INF\setupapi.dev.log"
if (Test-Path $setupApiLog) {
    Get-Content -Path $setupApiLog -Tail 200 -ErrorAction SilentlyContinue |
        Set-Content -Path (Join-Path $ReportDir "setupapi-dev-tail.log") -Encoding UTF8
}

$evLines = New-Object System.Collections.Generic.List[string]
$evLines.Add("=== In-box WDF Versions ===")
foreach ($wdfBin in @(
    (Join-Path $env:SystemRoot "System32\WUDFx02000.dll"),
    (Join-Path $env:SystemRoot "System32\drivers\UMDF\WUDFx02000.dll"),
    (Join-Path $env:SystemRoot "System32\drivers\Wdf01000.sys"),
    (Join-Path $env:SystemRoot "System32\drivers\vhf.sys")
)) {
    if (Test-Path $wdfBin) {
        $vi = (Get-Item $wdfBin).VersionInfo
        $evLines.Add("$wdfBin : FileVersion=$($vi.FileVersion) ProductVersion=$($vi.ProductVersion)")
    } else {
        $evLines.Add("$wdfBin : not found")
    }
}
if ($scQueryOut) {
    $evLines.Add("")
    $evLines.Add("=== sc.exe query $DriverName (while loaded) ===")
    $evLines.Add($scQueryOut.Trim())
}
if ($pnpDevicesText) {
    $evLines.Add("")
    $evLines.Add("=== Get-PnpDevice PeripheralLink (while loaded) ===")
    $evLines.Add($pnpDevicesText.Trim())
}
$logSources = if ($Kind -eq "umdf") {
    @("Microsoft-Windows-DriverFrameworks-UserMode/Operational", "System")
} else {
    @("System")
}
foreach ($logName in $logSources) {
    $evLines.Add("")
    $evLines.Add("=== Recent Events: $logName ===")
    try {
        $evts = Get-WinEvent -LogName $logName -MaxEvents 40 -ErrorAction Stop
        foreach ($ev in $evts) {
            $msgOneLine = ($ev.Message -replace '\r?\n', ' ')
            $evLines.Add(("{0:o} [{1}] Id={2} {3}: {4}" -f $ev.TimeCreated, $ev.LevelDisplayName, $ev.Id, $ev.ProviderName, $msgOneLine))
        }
    } catch {
        $evLines.Add("Unavailable: $($_.Exception.Message)")
    }
}
Set-Content -Path (Join-Path $ReportDir "driver-events.txt") -Value ($evLines -join "`r`n") -Encoding UTF8

$installedToStore = [bool]$installedStoreInf
$deviceStarted = [bool]($installObj -and $installObj.started)
$helloOk = [bool](($installObj -and $installObj.hello_ok) -or ($retestObj -and $retestObj.hello_ok))
$helloErr = if ($installObj) { $installObj.hello_err } else { -1 }
$extraOk = [bool](($installObj -and $installObj.extra_ok) -or ($retestObj -and $retestObj.extra_ok))
$ctlPath = if ($installObj) { $installObj.ctl_path } else { "" }
$classIfacePath = if ($installObj) { $installObj.class_iface_path } else { "" }

$report = [PSCustomObject]@{
    driver                        = $DriverName
    kind                          = $Kind
    os_caption                    = $os.Caption
    os_version                    = $os.Version
    os_build                      = $os.BuildNumber
    system_start_options          = "$startOpts"
    testsigning_enabled           = $testSigningOn
    wdf_verifier_registry_set     = $true
    verifier_mode                 = $verifierMode
    verifier_active_command       = $verifierActiveCommand
    verifier_flags_hex            = $verifierFlagsHex
    verifier_has_active_checks    = $verifierHasActiveChecks
    verifier_query_nonzero_stats  = $verifierNonzeroStats
    verifier_volatile_pre_flags   = $verifierVolatilePreFlagsExit
    verifier_volatile_pre_add     = $verifierVolatilePreAddExit
    verifier_volatile_post_add    = $verifierVolatilePostAddExit
    verifier_listed_while_loaded  = $verifierListedLoaded
    pnputil_exit                  = $pnputilExit
    installed_to_store            = $installedToStore
    oem_inf_name                  = $installedStoreInf
    device_started                = $deviceStarted
    ctl_path                      = $ctlPath
    class_iface_path              = $classIfacePath
    hello_ok                      = $helloOk
    hello_err                     = $helloErr
    extra_ok                      = $extraOk
    install_and_test              = $installObj
    retest                        = $retestObj
}

$jsonPath = Join-Path $ReportDir "hosted-load-$DriverName.json"
$txtPath = Join-Path $ReportDir "hosted-load-$DriverName.txt"
$report | ConvertTo-Json -Depth 6 | Set-Content -Path $jsonPath -Encoding UTF8

$summaryTxt = @"
Driver: $DriverName ($Kind)
OS: $($os.Caption) ($($os.Version) build $($os.BuildNumber))
SystemStartOptions: $startOpts
Test-signing active: $testSigningOn
WDF Framework Verifier enabled via registry before load: True
pnputil /add-driver exit: $pnputilExit (store INF: $installedStoreInf)
Device started: $deviceStarted (class_iface: $classIfacePath)
Control HELLO ok: $helloOk (err=$helloErr), Extra check ok: $extraOk
Driver Verifier mode=$verifierMode cmd="$verifierActiveCommand" flags=$verifierFlagsHex active_checks=$verifierHasActiveChecks nonzero_stats=$verifierNonzeroStats listed_in_query=$verifierListedLoaded pre_add=$verifierVolatilePreAddExit post_add=$verifierVolatilePostAddExit

--- hosted_driver_load JSON ---
$installJson
"@
Set-Content -Path $txtPath -Value $summaryTxt -Encoding UTF8

Write-Host "=== Hosted Driver Load Summary ($DriverName) ==="
Write-Host $summaryTxt

if (-not $deviceStarted) {
    throw "Hosted load FAILED: $DriverName device did not start (pnputil_exit=$pnputilExit, json=$installJson)"
}
if ($RequireHelloOk -and -not $helloOk) {
    throw "Hosted load FAILED: $DriverName IOCTL HELLO failed (hello_err=$helloErr)"
}
if ($RequireHelloOk -and -not $extraOk) {
    throw "Hosted load FAILED: $DriverName extra functional check failed (json=$installJson)"
}
if ($RequireVerifierCounters -and -not $verifierListedLoaded) {
    throw "Hosted load FAILED: Driver Verifier /query did not list $sysFileName while loaded"
}
if ($RequireVerifierCounters -and -not $verifierHasActiveChecks) {
    throw "Hosted load FAILED: Driver Verifier reported Verifier Flags $verifierFlagsHex and no active rule classes for $sysFileName"
}
