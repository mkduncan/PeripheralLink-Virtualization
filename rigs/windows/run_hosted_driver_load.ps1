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
    [string]$PlCliExe = "",
    [string]$WinUsbTestExe = "",
    [string]$RunId = "unset",
    [string]$LabCommit = "unset",
    [string]$SdkCommit = "unset",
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
$verifierQueryLoadedOut = ""
$verifierQuerySettingsOut = ""
$verifierListedLoaded = $false
$verifierMode = "none"
$verifierActiveCommand = ""
$verifierFlagsHex = "0x00000000"
$verifierHasActiveChecks = $false
$verifierNonzeroStats = $false
$verifierCounters = [ordered]@{}
$verifierHelpOut = ""
$verifierVolatileText = New-Object System.Collections.Generic.List[string]
$wdfReadbackMap = [ordered]@{}
$wdfReadbackOk = $false
$certRemovedRoot = $false
$certRemovedTrustedPublisher = $false
$umdfRestartedForVerifier = $false
$plCliSerialOk = $false
$plCliSerialDetail = "not_run"
$winUsbV4Ok = $false
$winUsbV4Detail = "not_run"

function Invoke-HarnessStep([string[]]$ArgList, [int]$TimeoutSec = 120) {
    $tracePath = Join-Path $ReportDir "harness-trace.txt"
    $stdOutFile = Join-Path $ReportDir "harness-stdout.tmp"
    $stdErrFile = Join-Path $ReportDir "harness-stderr.tmp"
    foreach ($tf in @($stdOutFile, $stdErrFile)) {
        if (Test-Path $tf) { Remove-Item -Force $tf -ErrorAction SilentlyContinue }
    }
    $fullArgs = @($ArgList) + @("--trace-file", $tracePath)
    $argStr = ($fullArgs | ForEach-Object { '"' + ($_ -replace '"', '\"') + '"' }) -join ' '
    $seenCount = if (Test-Path $tracePath) { @(Get-Content -Path $tracePath -ErrorAction SilentlyContinue).Count } else { 0 }
    $p = Start-Process -FilePath $HarnessExe -ArgumentList $argStr -NoNewWindow -PassThru -RedirectStandardOutput $stdOutFile -RedirectStandardError $stdErrFile
    [void]$p.Handle
    $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSec)
    while (-not $p.WaitForExit(1000)) {
        if (Test-Path $tracePath) {
            $lines = @(Get-Content -Path $tracePath -ErrorAction SilentlyContinue)
            while ($seenCount -lt $lines.Count) {
                Write-Host ("  [trace] " + $lines[$seenCount])
                $seenCount++
            }
        }
        if ([DateTime]::UtcNow -ge $deadline) {
            if (Test-Path $tracePath) {
                $lines = @(Get-Content -Path $tracePath -ErrorAction SilentlyContinue)
                while ($seenCount -lt $lines.Count) {
                    Write-Host ("  [trace] " + $lines[$seenCount])
                    $seenCount++
                }
            }
            Write-Host "ERROR: hosted_driver_load timed out after ${TimeoutSec}s; attempting Stop-Process..."
            try { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } catch {}
            throw "hosted_driver_load timed out after ${TimeoutSec}s (args=$($ArgList -join ' '))"
        }
    }
    $p.WaitForExit()
    if (Test-Path $tracePath) {
        $lines = @(Get-Content -Path $tracePath -ErrorAction SilentlyContinue)
        while ($seenCount -lt $lines.Count) {
            Write-Host ("  [trace] " + $lines[$seenCount])
            $seenCount++
        }
    }
    $outTxt = ""
    if (Test-Path $stdOutFile) { $outTxt += (Get-Content -Raw $stdOutFile -ErrorAction SilentlyContinue) }
    if (Test-Path $stdErrFile) {
        $errTxt = Get-Content -Raw $stdErrFile -ErrorAction SilentlyContinue
        if ($errTxt) { $outTxt += "`n" + $errTxt }
    }
    Remove-Item -Force -ErrorAction SilentlyContinue $stdOutFile, $stdErrFile
    return [PSCustomObject]@{ ExitCode = [int]$p.ExitCode; Output = $outTxt }
}

function Begin-Step([string]$name) {
    Write-Host ("[{0}] PL_STEP_BEGIN {1}" -f ([DateTime]::UtcNow.ToString("o")), $name)
}

function End-Step([string]$name) {
    Write-Host ("[{0}] PL_STEP_END {1}" -f ([DateTime]::UtcNow.ToString("o")), $name)
}

function Parse-VerifierCounters([string]$text) {
    $counters = [ordered]@{}
    $labels = @(
        "Raise IRQLs",
        "Acquire Spin Locks",
        "Synchronize Executions",
        "Trims",
        "Pool Allocations Attempted",
        "Pool Allocations Succeeded",
        "Pool Allocations Succeeded SpecialPool",
        "Pool Allocations With No Tag",
        "Pool Allocations Not Tracked",
        "Pool Allocations Failed",
        "Pool Allocations Failed Deliberately",
        "Peak Pool Allocations",
        "Peak Pool Bytes"
    )
    $summaryNonzero = $false
    foreach ($lbl in $labels) {
        $escaped = [regex]::Escape($lbl)
        if ($text -match "(?m)^\s*$escaped\s*:\s*\(\s*(\d+)\s*/\s*(\d+)\s*\)") {
            $v1 = [int64]$Matches[1]
            $v2 = [int64]$Matches[2]
            $counters[$lbl] = @($v1, $v2)
            if ($v1 -gt 0 -or $v2 -gt 0) { $summaryNonzero = $true }
        } elseif ($text -match "(?m)^\s*$escaped\s*:\s*(\d+)") {
            $v = [int64]$Matches[1]
            $counters[$lbl] = $v
            if ($v -gt 0) { $summaryNonzero = $true }
        }
    }
    return [PSCustomObject]@{
        summary_nonzero = $summaryNonzero
        counters        = $counters
    }
}

$PSNativeCommandUseErrorActionPreference = $false

try {
    # 1. Pre-load Framework Verifier (KMDF or UMDF) via driver registry Parameters\Wdf key
    Begin-Step "configure_wdf_verifier_registry"
    New-Item -Path $wdfRegPath -Force | Out-Null
    Set-ItemProperty -Path $wdfRegPath -Name "VerifierOn" -Value 1 -Type DWord -Force
    Set-ItemProperty -Path $wdfRegPath -Name "VerboseOn" -Value 1 -Type DWord -Force
    Set-ItemProperty -Path $wdfRegPath -Name "VerifyDownLevel" -Value 1 -Type DWord -Force
    Set-ItemProperty -Path $wdfRegPath -Name "DbgBreakOnError" -Value 0 -Type DWord -Force
    if ($Kind -eq "kmdf") {
        Set-ItemProperty -Path $wdfRegPath -Name "EnhancedVerifierOptions" -Value 1 -Type DWord -Force
    }
    Write-Host "Configured WDF Framework Verifier at $wdfRegPath"
    End-Step "configure_wdf_verifier_registry"

    # 2. Pre-load Driver Verifier attempt BEFORE driver first loads (do not mask zero counters with post-load /dif /now)
    if ($Kind -eq "kmdf") {
        Begin-Step "preload_driver_verifier_volatile"
        $verifierHelpOut = (& verifier.exe /? 2>&1 | Out-String)
        Set-Content -Path (Join-Path $ReportDir "verifier-help.txt") -Value $verifierHelpOut -Encoding UTF8

        $vaPre = (& verifier.exe /volatile /adddriver $sysFileName 2>&1 | Out-String)
        $verifierVolatilePreAddExit = $LASTEXITCODE
        $verifierVolatileText.Add("=== pre-load verifier /volatile /adddriver $sysFileName (exit=$verifierVolatilePreAddExit) ===")
        $verifierVolatileText.Add($vaPre.Trim())

        $volSucceededFlag = ""
        foreach ($vf in @("0x00000400", "0x00000200", "0x00000004")) {
            $vfOut = (& verifier.exe /volatile /flags $vf 2>&1 | Out-String)
            $verifierVolatilePreFlagsExit = $LASTEXITCODE
            $verifierVolatileText.Add("=== pre-load verifier /volatile /flags $vf (exit=$verifierVolatilePreFlagsExit) ===")
            $verifierVolatileText.Add($vfOut.Trim())
            if ($verifierVolatilePreFlagsExit -eq 0) {
                $volSucceededFlag = $vf
                break
            }
        }
        $vqsPre = (& verifier.exe /querysettings 2>&1 | Out-String)
        $verifierVolatileText.Add("=== pre-load verifier /querysettings (exit=$LASTEXITCODE) ===")
        $verifierVolatileText.Add($vqsPre.Trim())

        if ($verifierVolatilePreAddExit -eq 0) {
            $verifierMode = "volatile_preload"
            $verifierActiveCommand = if ($volSucceededFlag) {
                "verifier /volatile /adddriver $sysFileName && verifier /volatile /flags $volSucceededFlag"
            } else {
                "verifier /volatile /adddriver $sysFileName"
            }
        }
        Write-Host ($verifierVolatileText -join "`n")
        End-Step "preload_driver_verifier_volatile"
    }

    # 3. Trust ephemeral job-local throwaway cert
    Begin-Step "trust_ephemeral_cert"
    Import-Certificate -FilePath $CertPath -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
    Import-Certificate -FilePath $CertPath -CertStoreLocation "Cert:\LocalMachine\TrustedPublisher" | Out-Null
    End-Step "trust_ephemeral_cert"

    # 4. Install driver package into store
    Begin-Step "pnputil_add_driver"
    $pnputilOut = (& pnputil.exe /add-driver $infPath /install 2>&1 | Out-String)
    $pnputilExit = $LASTEXITCODE
    Write-Host "pnputil /add-driver exit=$pnputilExit"
    Write-Host $pnputilOut
    if ($pnputilOut -match '(oem\d+\.inf)') {
        $installedStoreInf = $Matches[1]
    }
    End-Step "pnputil_add_driver"

    # 5. Create root devnode and bind driver. For UMDF, defer tests (--install-only) until
    #    WDF Framework Verifier VerifierOn=1 is verified after any service-creation reset & restart.
    $installMode = if ($Kind -eq "umdf") { "--install-only" } else { "--install-and-test" }
    Begin-Step "install_and_test_driver"
    $installRes = Invoke-HarnessStep @($installMode, "--driver", $DriverName, "--inf", $infPath) 120
    $installOut = $installRes.Output
    $installExit = $installRes.ExitCode
    Write-Host "hosted_driver_load ($installMode) exit=$installExit output=$installOut"
    $trimmedInstall = $installOut.Trim()
    if ($trimmedInstall.StartsWith("{")) {
        $installJson = $trimmedInstall
        $installObj = $installJson | ConvertFrom-Json
    }
    End-Step "install_and_test_driver"

    # 5b. Read back WDF Framework Verifier registry values after driver starts
    Begin-Step "readback_wdf_verifier_registry"
    $rb = Get-ItemProperty -Path $wdfRegPath -ErrorAction SilentlyContinue
    $wdfPropNames = @("VerifierOn", "VerboseOn", "VerifyDownLevel", "DbgBreakOnError", "EnhancedVerifierOptions")
    foreach ($pn in $wdfPropNames) {
        if ($rb -and ($rb.PSObject.Properties.Name -contains $pn)) {
            $wdfReadbackMap[$pn] = $rb.$pn
        }
    }
    if ($Kind -eq "umdf") {
        $umSvcReg = "HKLM:\SYSTEM\CurrentControlSet\Services\$DriverName\Parameters\Wdf"
        if (Test-Path $umSvcReg) {
            $rbSvc = Get-ItemProperty -Path $umSvcReg -ErrorAction SilentlyContinue
            if ($rbSvc) {
                $svcVals = @{}
                foreach ($pn in $wdfPropNames) {
                    if ($rbSvc.PSObject.Properties.Name -contains $pn) { $svcVals[$pn] = $rbSvc.$pn }
                }
                if ($svcVals.Count -gt 0) { $wdfReadbackMap["ServiceKey"] = $svcVals }
            }
        }
    }
    $wdfReadbackOk = ($null -ne $rb -and ($wdfReadbackMap["VerifierOn"] -eq 1))
    Write-Host ("WDF Verifier registry readback ({0}): {1} ok={2}" -f $wdfRegPath, ($wdfReadbackMap | ConvertTo-Json -Compress), $wdfReadbackOk)
    End-Step "readback_wdf_verifier_registry"

    if ($Kind -eq "umdf" -and $installObj -and $installObj.started -and -not $wdfReadbackOk) {
        Begin-Step "umdf_reapply_verifier_and_restart"
        Write-Host "UMDF service creation cleared $wdfRegPath; re-applying WDF Framework Verifier and restarting devnode..."
        New-Item -Path $wdfRegPath -Force | Out-Null
        Set-ItemProperty -Path $wdfRegPath -Name "VerifierOn" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "VerboseOn" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "VerifyDownLevel" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "DbgBreakOnError" -Value 0 -Type DWord -Force
        $instId = $installObj.instance_id
        $rstOut = (& pnputil.exe /restart-device "$instId" 2>&1 | Out-String)
        $rstExit = $LASTEXITCODE
        Write-Host "pnputil /restart-device $instId exit=$rstExit out=$($rstOut.Trim())"
        if ($rstExit -ne 0) {
            Disable-PnpDevice -InstanceId $instId -Confirm:$false -ErrorAction SilentlyContinue | Out-Null
            Start-Sleep -Seconds 1
            Enable-PnpDevice -InstanceId $instId -Confirm:$false -ErrorAction SilentlyContinue | Out-Null
        }
        Start-Sleep -Seconds 2
        $wdfReadbackMap = [ordered]@{}
        $rb = Get-ItemProperty -Path $wdfRegPath -ErrorAction SilentlyContinue
        foreach ($pn in $wdfPropNames) {
            if ($rb -and ($rb.PSObject.Properties.Name -contains $pn)) {
                $wdfReadbackMap[$pn] = $rb.$pn
            }
        }
        $wdfReadbackOk = ($null -ne $rb -and ($wdfReadbackMap["VerifierOn"] -eq 1))
        Write-Host ("WDF Verifier registry readback after UMDF restart ({0}): {1} ok={2}" -f $wdfRegPath, ($wdfReadbackMap | ConvertTo-Json -Compress), $wdfReadbackOk)
        $umdfRestartedForVerifier = $true
        End-Step "umdf_reapply_verifier_and_restart"
    }

    if ($Kind -eq "umdf" -and $installObj -and $installObj.started) {
        if (-not $wdfReadbackOk) {
            throw "UMDF WDF Framework Verifier readback did not confirm VerifierOn=1 before running COM port suite ($wdfRegPath)"
        }
        Begin-Step "umdf_test_under_verified_wdf"
        $retestRes = Invoke-HarnessStep @("--test-only", "--driver", $DriverName) 120
        $retestOut = $retestRes.Output
        $retestExit = $retestRes.ExitCode
        Write-Host "hosted_driver_load (--test-only under UMDF verifier) exit=$retestExit output=$retestOut"
        $retestTrim = $retestOut.Trim()
        if ($retestTrim.StartsWith("{")) {
            $retestJson = $retestTrim
            $retestObj = $retestJson | ConvertFrom-Json
        }
        End-Step "umdf_test_under_verified_wdf"
    }

    # 6. While loaded: inspect service state, PnP devices, retest, and query Driver Verifier
    Begin-Step "inspect_pnp_and_service"
    if ($Kind -eq "kmdf") {
        $scQueryOut = (& sc.exe query $DriverName 2>&1 | Out-String)
    }
    $pnpDevicesText = (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.FriendlyName -like "*PeripheralLink*" -or $_.InstanceId -like "*PeripheralLink*" -or $_.InstanceId -like "*VID_1209*" } |
        Format-List | Out-String)
    if ($DriverName -eq "pl_vnet") {
        $vnetAdapter = Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object { $_.MacAddress -eq "02-50-4C-00-00-01" } | Select-Object -First 1
        if ($vnetAdapter) {
            $vnetBindings = @(Get-NetAdapterBinding -Name $vnetAdapter.Name -ErrorAction SilentlyContinue | Where-Object { $_.Enabled })
            # Match active bridge/vSwitch/MUX protocol bindings; exclude Windows Server's passive default NDIS filter ms_l2bridge
            $bridgeHits = @($vnetBindings | Where-Object { $_.ComponentID -match '^(ms_bridge|ms_macbridge|vms_pp|ms_implat)$' })
            $bridgeAdapters = @(Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object { $_.InterfaceDescription -like '*MAC Bridge*' -or $_.InterfaceDescription -like '*Network Bridge*' })
            $fwdEnabled = @(Get-NetIPInterface -InterfaceIndex $vnetAdapter.ifIndex -ErrorAction SilentlyContinue | Where-Object { $_.Forwarding -eq 'Enabled' })
            $defRoutes = @(Get-NetRoute -InterfaceIndex $vnetAdapter.ifIndex -ErrorAction SilentlyContinue | Where-Object { $_.DestinationPrefix -eq "0.0.0.0/0" -or $_.DestinationPrefix -eq "::/0" })
            Write-Host ("pl_vnet adapter=$($vnetAdapter.Name) ifIndex=$($vnetAdapter.ifIndex) enabledBindings=[$((@($vnetBindings.ComponentID)) -join ',')] bridgeHits=$($bridgeHits.Count) bridgeAdapters=$($bridgeAdapters.Count) fwdEnabled=$($fwdEnabled.Count) defaultRoutes=$($defRoutes.Count)")
            $pnpDevicesText += "`r`n=== pl_vnet isolation check ===`r`nName=$($vnetAdapter.Name) ifIndex=$($vnetAdapter.ifIndex) bridgeHits=$($bridgeHits.Count) bridgeAdapters=$($bridgeAdapters.Count) fwdEnabled=$($fwdEnabled.Count) defaultRoutes=$($defRoutes.Count)`r`nBindings: $((@($vnetBindings.ComponentID)) -join ', ')`r`n"
            if ($bridgeHits.Count -gt 0 -or $bridgeAdapters.Count -gt 0 -or $fwdEnabled.Count -gt 0 -or $defRoutes.Count -gt 0) {
                throw "pl_vnet isolation check FAILED: bridgeHits=$($bridgeHits.Count) bridgeAdapters=$($bridgeAdapters.Count) fwdEnabled=$($fwdEnabled.Count) defaultRoutes=$($defRoutes.Count)"
            }
        }
    }
    End-Step "inspect_pnp_and_service"

    if ($DriverName -eq "pl_vserial" -and $PlCliExe -and (Test-Path $PlCliExe)) {
        Begin-Step "vserial_pl_cli_pty_parity"
        $bridgeOutFile = Join-Path $ReportDir "vserial-bridge-stdout.txt"
        $bridgeErrFile = Join-Path $ReportDir "vserial-bridge-stderr.txt"
        foreach ($bf in @($bridgeOutFile, $bridgeErrFile)) {
            if (Test-Path $bf) { Remove-Item -Force $bf -ErrorAction SilentlyContinue }
        }
        $bridgeProc = $null
        try {
            $bridgeProc = Start-Process -FilePath $HarnessExe -ArgumentList "--vserial-bridge --driver pl_vserial --duration-ms 25000" -NoNewWindow -PassThru -RedirectStandardOutput $bridgeOutFile -RedirectStandardError $bridgeErrFile
            [void]$bridgeProc.Handle
            $comPort = ""
            for ($bi = 0; $bi -lt 50; $bi++) {
                if (Test-Path $bridgeOutFile) {
                    $btxt = Get-Content -Raw $bridgeOutFile -ErrorAction SilentlyContinue
                    if ($btxt -match 'VSERIAL_BRIDGE_READY COM=(COM\d+)') {
                        $comPort = $Matches[1]
                        break
                    }
                }
                if ($bridgeProc.HasExited) { break }
                Start-Sleep -Milliseconds 100
            }
            if (-not $comPort) {
                $be = if (Test-Path $bridgeErrFile) { Get-Content -Raw $bridgeErrFile -ErrorAction SilentlyContinue } else { "" }
                throw "vserial-bridge did not become ready (stderr=$be)"
            }
            Write-Host "vserial-bridge ready on $comPort"

            # Independent third-party oracle (System.IO.Ports.SerialPort): @SET media.darkness=29 -> OK media.darkness=29
            $sp = New-Object System.IO.Ports.SerialPort($comPort, 115200, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
            $sp.ReadTimeout = 2500
            $sp.WriteTimeout = 2500
            $sp.NewLine = "`r`n"
            $sp.Open()
            try {
                $sp.WriteLine("@SET media.darkness=29")
                $spReply = $sp.ReadLine()
                Write-Host "VSERIAL_DOTNET_ORACLE_OK: $spReply"
                if ($spReply -notmatch "OK media\.darkness=29") {
                    throw "Unexpected SerialPort oracle reply: $spReply"
                }
            } finally {
                $sp.Close()
                $sp.Dispose()
            }
            Start-Sleep -Milliseconds 150

            # SDK pl-cli discovery + send over serial:COMx@115200,8N1,none (matching Linux PTY parity test)
            $listOut = (& $PlCliExe --json discover 2>&1 | Out-String)
            Write-Host "PL_CLI_DISCOVER_RC=$LASTEXITCODE"
            if ($LASTEXITCODE -ne 0 -or $listOut -notmatch [regex]::Escape($comPort)) {
                Write-Host "PL_CLI_DISCOVER_OUT: $($listOut.Trim())"
                throw "pl-cli discover failed or missing $comPort (rc=$LASTEXITCODE)"
            }
            Write-Host "PL_CLI_DISCOVER_OK: found $comPort"
            $sendOut = (& $PlCliExe --json send "serial:${comPort}@115200,8N1,none" "@GET media.darkness" 2>&1 | Out-String)
            Write-Host "PL_CLI_VSERIAL_OUT: $($sendOut.Trim())"
            if ($LASTEXITCODE -ne 0 -or $sendOut -notmatch "media\.darkness=29") {
                throw "pl-cli send failed or missing media.darkness=29 (rc=$LASTEXITCODE)"
            }
            $plCliSerialOk = $true
            $plCliSerialDetail = "ok_${comPort}_dotnet_oracle_and_pl_cli_list_send"
            Set-Content -Path (Join-Path $ReportDir "vserial-pl-cli.log") -Value ("COM=$comPort`r`nORACLE=$spReply`r`nSEND=$($sendOut.Trim())`r`n") -Encoding UTF8
        } catch {
            $plCliSerialOk = $false
            $plCliSerialDetail = $_.Exception.Message
            Write-Host "VSERIAL_PL_CLI_ERROR: $plCliSerialDetail"
        } finally {
            if ($bridgeProc -and -not $bridgeProc.HasExited) {
                try { Stop-Process -Id $bridgeProc.Id -Force -ErrorAction SilentlyContinue } catch {}
                try { $bridgeProc.WaitForExit(3000) | Out-Null } catch {}
            }
        }
        End-Step "vserial_pl_cli_pty_parity"
    }

    if ($Kind -eq "kmdf") {
        Begin-Step "retest_and_query_verifier"
        $retestArgs = @("--test-only", "--driver", $DriverName)
        $winUsbJsonPath = Join-Path $ReportDir "winusb-v4-hosted.json"
        if ($DriverName -eq "pl_vusb" -and $WinUsbTestExe -and (Test-Path $WinUsbTestExe)) {
            $retestArgs += @(
                "--winusb-test", $WinUsbTestExe,
                "--winusb-json", $winUsbJsonPath,
                "--winusb-run-id", $RunId,
                "--winusb-lab-commit", $LabCommit,
                "--winusb-sdk-commit", $SdkCommit,
                "--winusb-rig", "hosted"
            )
            Write-Host "Enabling SDK WinUSB V4 test on --test-only: $WinUsbTestExe -> $winUsbJsonPath (run=$RunId sdk=$SdkCommit)"
        }
        $retestRes = Invoke-HarnessStep $retestArgs 240
        if ($DriverName -eq "pl_vusb" -and $WinUsbTestExe) {
            $winUsbLogPath = "$winUsbJsonPath.log"
            if (Test-Path $winUsbLogPath) {
                Write-Host "=== test_windows_winusb_v4.exe log ==="
                Get-Content -Raw $winUsbLogPath | Write-Host
            }
            if (Test-Path $winUsbJsonPath) {
                $rawWj = (Get-Content -Raw $winUsbJsonPath).Trim()
                Write-Host "=== winusb-v4-hosted.json ==="
                Write-Host $rawWj
                $wj = $rawWj | ConvertFrom-Json
                $winUsbV4Ok = ($wj.status -eq "pass" -and [int]$wj.failures -eq 0 -and $wj.label_assert_ok -eq $true -and $wj.pl_vusb_fidelity -eq "V4")
                $winUsbV4Detail = $rawWj
            } else {
                $winUsbV4Ok = $false
                $winUsbV4Detail = "missing_winusb_json"
            }
            Write-Host "SDK WinUSB V4 hosted result: ok=$winUsbV4Ok"
        }
        $retestOut = $retestRes.Output
        $retestExit = $retestRes.ExitCode
        Write-Host "hosted_driver_load (--test-only) exit=$retestExit output=$retestOut"
        $retestTrim = $retestOut.Trim()
        if ($retestTrim.StartsWith("{")) {
            $retestJson = $retestTrim
            $retestObj = $retestJson | ConvertFrom-Json
        }

        $verifierQueryLoadedOut = (& verifier.exe /query 2>&1 | Out-String)
        $verifierQuerySettingsOut = (& verifier.exe /querysettings 2>&1 | Out-String)
        $verifierListedLoaded = ($verifierQueryLoadedOut -match [regex]::Escape($sysFileName))

        if ($verifierQueryLoadedOut -match 'Verifier Flags:\s*(0x[0-9a-fA-F]+)') {
            $verifierFlagsHex = $Matches[1]
        }
        $verifierHasActiveChecks = ($verifierFlagsHex -ne "0x00000000") -or
            ($verifierQuerySettingsOut -match 'Active Rule Classes:\s+(?!None\b)\S') -or
            ($verifierQueryLoadedOut -match 'Active Rule Classes:\s+(?!None\b)\S')

        $parsedCounters = Parse-VerifierCounters $verifierQueryLoadedOut
        $verifierCounters = $parsedCounters.counters
        $verifierNonzeroStats = $parsedCounters.summary_nonzero

        Write-Host "=== verifier /query (while $DriverName loaded) ==="
        Write-Host $verifierQueryLoadedOut
        Write-Host "=== verifier /querysettings (while $DriverName loaded) ==="
        Write-Host $verifierQuerySettingsOut
        Write-Host ("Parsed Driver Verifier summary: listed={0} flags={1} active_checks={2} nonzero_stats={3} counters={4}" -f $verifierListedLoaded, $verifierFlagsHex, $verifierHasActiveChecks, $verifierNonzeroStats, ($verifierCounters | ConvertTo-Json -Compress))
        End-Step "retest_and_query_verifier"
    }
}
finally {
    Begin-Step "remove_devnode"
    try {
        $rmRes = Invoke-HarnessStep @("--remove", "--driver", $DriverName) 120
        Write-Host "hosted_driver_load --remove: $($rmRes.Output.Trim())"
    } catch {
        Write-Host "hosted_driver_load --remove ERROR: $($_.Exception.Message)"
    }
    End-Step "remove_devnode"

    if ($Kind -eq "kmdf") {
        Begin-Step "post_unload_verifier_query"
        try {
            $vqUnload = (& verifier.exe /query 2>&1 | Out-String)
            $verifierVolatileText.Add("=== post-unload verifier /query (exit=$LASTEXITCODE) ===")
            $verifierVolatileText.Add($vqUnload.Trim())
        } catch {}
        End-Step "post_unload_verifier_query"
    }

    if ($installedStoreInf) {
        Begin-Step "pnputil_delete_driver"
        $cleanupOut = (& pnputil.exe /delete-driver $installedStoreInf /uninstall /force 2>&1 | Out-String)
        Write-Host "pnputil /delete-driver $installedStoreInf exit=$LASTEXITCODE"
        Write-Host $cleanupOut
        End-Step "pnputil_delete_driver"
    }

    if ($Kind -eq "kmdf") {
        Begin-Step "cleanup_driver_verifier"
        Start-Sleep -Seconds 1
        try {
            $vrOut = (& verifier.exe /volatile /removedriver $sysFileName 2>&1 | Out-String)
            $verifierVolatileText.Add("=== cleanup verifier /volatile /removedriver $sysFileName (exit=$LASTEXITCODE) ===")
            $verifierVolatileText.Add($vrOut.Trim())
            $vReset = (& verifier.exe /reset 2>&1 | Out-String)
            $verifierVolatileText.Add("=== cleanup verifier /reset (exit=$LASTEXITCODE) ===")
            $verifierVolatileText.Add($vReset.Trim())
        } catch {}
        End-Step "cleanup_driver_verifier"
    }

    Begin-Step "remove_ephemeral_certs"
    Remove-Item "Cert:\LocalMachine\Root\$thumb" -Force -ErrorAction SilentlyContinue
    Remove-Item "Cert:\LocalMachine\TrustedPublisher\$thumb" -Force -ErrorAction SilentlyContinue
    $rootRem = Test-Path "Cert:\LocalMachine\Root\$thumb"
    $tpRem = Test-Path "Cert:\LocalMachine\TrustedPublisher\$thumb"
    $certRemovedRoot = (-not $rootRem)
    $certRemovedTrustedPublisher = (-not $tpRem)
    Write-Host "Certificate $thumb removed: LocalMachine\Root remaining=$rootRem, LocalMachine\TrustedPublisher remaining=$tpRem"
    End-Step "remove_ephemeral_certs"

    Begin-Step "cleanup_temp_files"
    if (Test-Path $wdfRegPath) {
        Remove-Item -Recurse -Force $wdfRegPath -ErrorAction SilentlyContinue
    }
    if (Test-Path $PackageDir) { Remove-Item -Recurse -Force $PackageDir -ErrorAction SilentlyContinue }
    $certParent = Split-Path -Parent $CertPath
    if (Test-Path $certParent) { Remove-Item -Recurse -Force $certParent -ErrorAction SilentlyContinue }
    End-Step "cleanup_temp_files"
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
if ($Kind -eq "umdf") {
    $helloOk = [bool]($retestObj -and $retestObj.hello_ok)
    $helloErr = if ($retestObj) { $retestObj.hello_err } else { -1 }
    $extraOk = [bool]($retestObj -and $retestObj.extra_ok)
} else {
    $helloOk = [bool](($installObj -and $installObj.hello_ok) -and (-not $retestObj -or $retestObj.hello_ok))
    $helloErr = if ($installObj) { $installObj.hello_err } else { -1 }
    $extraOk = [bool](($installObj -and $installObj.extra_ok) -and (-not $retestObj -or $retestObj.extra_ok))
}
$ctlPath = if ($installObj) { $installObj.ctl_path } else { "" }
$classIfacePath = if ($installObj) { $installObj.class_iface_path } else { "" }

$report = [PSCustomObject]@{
    driver                          = $DriverName
    kind                            = $Kind
    os_caption                      = $os.Caption
    os_version                      = $os.Version
    os_build                        = $os.BuildNumber
    system_start_options            = "$startOpts"
    testsigning_enabled             = $testSigningOn
    wdf_verifier_registry_set       = $true
    umdf_restarted_for_verifier     = $umdfRestartedForVerifier
    wdf_verifier_readback_ok        = $wdfReadbackOk
    wdf_verifier_readback           = $wdfReadbackMap
    cert_removed_root               = $certRemovedRoot
    cert_removed_trusted_publisher  = $certRemovedTrustedPublisher
    verifier_mode                   = $verifierMode
    verifier_active_command         = $verifierActiveCommand
    verifier_flags_hex              = $verifierFlagsHex
    verifier_has_active_checks      = $verifierHasActiveChecks
    verifier_query_nonzero_stats    = $verifierNonzeroStats
    verifier_counters               = $verifierCounters
    verifier_volatile_pre_flags     = $verifierVolatilePreFlagsExit
    verifier_volatile_pre_add       = $verifierVolatilePreAddExit
    verifier_listed_while_loaded    = $verifierListedLoaded
    pnputil_exit                    = $pnputilExit
    installed_to_store              = $installedToStore
    oem_inf_name                    = $installedStoreInf
    device_started                  = $deviceStarted
    ctl_path                        = $ctlPath
    class_iface_path                = $classIfacePath
    hello_ok                        = $helloOk
    hello_err                       = $helloErr
    extra_ok                        = $extraOk
    pl_cli_serial_ok                = $plCliSerialOk
    pl_cli_serial_detail            = $plCliSerialDetail
    winusb_v4_ok                    = $winUsbV4Ok
    winusb_v4_detail                = $winUsbV4Detail
    install_and_test                = $installObj
    retest                          = $retestObj
}

$jsonPath = Join-Path $ReportDir "hosted-load-$DriverName.json"
$txtPath = Join-Path $ReportDir "hosted-load-$DriverName.txt"
$report | ConvertTo-Json -Depth 6 | Set-Content -Path $jsonPath -Encoding UTF8

$summaryTxt = @"
Driver: $DriverName ($Kind)
OS: $($os.Caption) ($($os.Version) build $($os.BuildNumber))
SystemStartOptions: $startOpts
Test-signing active: $testSigningOn
WDF Framework Verifier enabled via registry before load: True (readback_ok=$wdfReadbackOk)
Throwaway cert removed: Root=$certRemovedRoot, TrustedPublisher=$certRemovedTrustedPublisher
pnputil /add-driver exit: $pnputilExit (store INF: $installedStoreInf)
Device started: $deviceStarted (class_iface: $classIfacePath)
Control HELLO ok: $helloOk (err=$helloErr), Extra check ok: $extraOk
Driver Verifier mode=$verifierMode cmd="$verifierActiveCommand" flags=$verifierFlagsHex active_checks=$verifierHasActiveChecks nonzero_stats=$verifierNonzeroStats listed_in_query=$verifierListedLoaded pre_add=$verifierVolatilePreAddExit pre_flags=$verifierVolatilePreFlagsExit

--- hosted_driver_load JSON ---
$installJson
"@
Set-Content -Path $txtPath -Value $summaryTxt -Encoding UTF8

Write-Host "=== Hosted Driver Load Summary ($DriverName) ==="
Write-Host $summaryTxt

if (-not $deviceStarted) {
    throw "Hosted load FAILED: $DriverName device did not start (pnputil_exit=$pnputilExit, json=$installJson)"
}
if (-not $wdfReadbackOk) {
    throw "Hosted load FAILED: WDF Framework Verifier registry readback did not confirm VerifierOn=1 at $wdfRegPath"
}
if (-not ($certRemovedRoot -and $certRemovedTrustedPublisher)) {
    throw "Hosted load FAILED: throwaway certificate $thumb was not removed from both LocalMachine\Root ($certRemovedRoot) and TrustedPublisher ($certRemovedTrustedPublisher)"
}
if ($umdfRestartedForVerifier -and (-not $retestObj -or -not $retestObj.started)) {
    throw "Hosted load FAILED: $DriverName did not restart cleanly after UMDF Framework Verifier re-apply (json=$retestJson)"
}
if ($RequireHelloOk -and -not $helloOk) {
    throw "Hosted load FAILED: $DriverName IOCTL HELLO failed (hello_err=$helloErr)"
}
if ($RequireHelloOk -and -not $extraOk) {
    throw "Hosted load FAILED: $DriverName extra functional check failed (json=$installJson)"
}
if ($DriverName -eq "pl_vserial" -and $PlCliExe -and -not $plCliSerialOk) {
    throw "Hosted load FAILED: pl_vserial pl-cli PTY-parity check failed ($plCliSerialDetail)"
}
if ($DriverName -eq "pl_vusb" -and $WinUsbTestExe -and -not $winUsbV4Ok) {
    throw "Hosted load FAILED: pl_vusb SDK WinUSB V4 test failed ($winUsbV4Detail)"
}
if ($RequireHelloOk -and $retestObj) {
    if (-not $retestObj.hello_ok) {
        throw "Hosted load FAILED: $DriverName --test-only HELLO failed under active verifier (json=$retestJson)"
    }
    if (-not $retestObj.extra_ok) {
        throw "Hosted load FAILED: $DriverName --test-only extra check failed under active verifier (json=$retestJson)"
    }
}
if ($RequireVerifierCounters -and -not $verifierListedLoaded) {
    throw "Hosted load FAILED: Driver Verifier /query did not list $sysFileName while loaded"
}
if ($RequireVerifierCounters -and -not $verifierHasActiveChecks) {
    throw "Hosted load FAILED: Driver Verifier reported Verifier Flags $verifierFlagsHex and no active rule classes for $sysFileName"
}
if ($RequireVerifierCounters -and -not $verifierNonzeroStats) {
    throw "Hosted load FAILED: Driver Verifier reported all verification counters as zero for $sysFileName (nonzero_stats=$verifierNonzeroStats)"
}
