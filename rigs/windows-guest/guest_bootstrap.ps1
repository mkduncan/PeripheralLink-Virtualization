$ErrorActionPreference = "Stop"

function Write-SerialLine([string]$line) {
    try {
        $sp = New-Object System.IO.Ports.SerialPort("COM1", 115200, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
        $sp.Open()
        $sp.WriteLine($line)
        $sp.Close()
        $sp.Dispose()
    } catch {
        # Best-effort serial heartbeat
    }
}

$ioRoot = $null
for ($i = 0; $i -lt 30 -and -not $ioRoot; $i++) {
    Get-Disk -ErrorAction SilentlyContinue | Where-Object { $_.IsOffline } | Set-Disk -IsOffline $false -ErrorAction SilentlyContinue
    $plioVol = Get-Volume -FileSystemLabel "PLIO" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($plioVol -and $plioVol.DriveLetter) {
        $candRoot = "$($plioVol.DriveLetter):"
        if (Test-Path (Join-Path $candRoot "scripts\guest_bootstrap.ps1")) {
            $ioRoot = $candRoot
            break
        }
    }
    foreach ($code in 68..90) {
        $candRoot = "$([char]$code):"
        if (Test-Path (Join-Path $candRoot "scripts\guest_bootstrap.ps1")) {
            $ioRoot = $candRoot
            break
        }
    }
    if (-not $ioRoot) {
        Start-Sleep -Seconds 1
    }
}
if (-not $ioRoot) {
    $diskInfo = (Get-Disk -ErrorAction SilentlyContinue | Out-String) -replace '\r?\n', ' | '
    $volInfo = (Get-Volume -ErrorAction SilentlyContinue | Out-String) -replace '\r?\n', ' | '
    Write-SerialLine "PL_GUEST_NO_PLIO disks=[$diskInfo] vols=[$volInfo]"
    shutdown.exe /s /t 0
    exit 1
}

$resDir = Join-Path $ioRoot "results"
New-Item -ItemType Directory -Force -Path $resDir | Out-Null
$logPath = Join-Path $resDir "guest.log"
$stateFile = "C:\pl_rig_state.txt"
$oemInfsFile = "C:\pl_oem_infs.txt"
$certThumbFile = "C:\pl_cert_thumb.txt"
$wrapperScript = "C:\pl_run_bootstrap.ps1"
$taskName = "PlGuestRig"

function Write-RigLog([string]$msg) {
    $line = ("[{0}] {1}" -f ([DateTime]::UtcNow.ToString("o")), $msg)
    Add-Content -Path $logPath -Value $line -Encoding UTF8
    Write-SerialLine $line
}

function Schedule-NextRun {
    $wrapper = @'
function Write-BootSerial([string]$line) {
    try {
        $sp = New-Object System.IO.Ports.SerialPort("COM1", 115200, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
        $sp.Open()
        $sp.WriteLine($line)
        $sp.Close()
        $sp.Dispose()
    } catch {}
}
Write-BootSerial "PL_GUEST_ONSTART_WRAPPER"
$scriptPath = $null
for ($i = 0; $i -lt 30 -and -not $scriptPath; $i++) {
    Get-Disk -ErrorAction SilentlyContinue | Where-Object { $_.IsOffline } | Set-Disk -IsOffline $false -ErrorAction SilentlyContinue
    $v = Get-Volume -FileSystemLabel "PLIO" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($v -and $v.DriveLetter) {
        $cand = "$($v.DriveLetter):\scripts\guest_bootstrap.ps1"
        if (Test-Path $cand) { $scriptPath = $cand; break }
    }
    foreach ($code in 68..90) {
        $cand = "$([char]$code):\scripts\guest_bootstrap.ps1"
        if (Test-Path $cand) { $scriptPath = $cand; break }
    }
    if (-not $scriptPath) { Start-Sleep -Seconds 1 }
}
if ($scriptPath) {
    & $scriptPath
} else {
    Write-BootSerial "PL_GUEST_ONSTART_NO_PLIO"
    shutdown.exe /s /t 0
}
'@
    Set-Content -Path $wrapperScript -Value $wrapper -Encoding UTF8
    $tr = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File $wrapperScript"
    $schOut = (& schtasks.exe /Create /F /TN $taskName /SC ONSTART /RU "SYSTEM" /RL HIGHEST /TR $tr 2>&1 | Out-String)
    Write-RigLog "schtasks /Create exit=$LASTEXITCODE out=$($schOut.Trim())"
    if ($LASTEXITCODE -ne 0) {
        throw "schtasks /Create failed (exit=$LASTEXITCODE): $schOut"
    }
}

function Remove-NextRun {
    try {
        $delOut = (& schtasks.exe /Delete /F /TN $taskName 2>&1 | Out-String)
        Write-RigLog "schtasks /Delete exit=$LASTEXITCODE out=$($delOut.Trim())"
    } catch {}
    if (Test-Path $wrapperScript) { Remove-Item -Force $wrapperScript -ErrorAction SilentlyContinue }
}

function Collect-GuestDiagnostics([string]$outDir) {
    try {
        $setupLog = Join-Path $env:SystemRoot "INF\setupapi.dev.log"
        if (Test-Path $setupLog) {
            Get-Content -Path $setupLog -Tail 300 -ErrorAction SilentlyContinue | Set-Content -Path (Join-Path $outDir "setupapi.dev.tail.log") -Encoding UTF8
        }
    } catch {}
    try {
        $evs = Get-WinEvent -LogName System -MaxEvents 200 -ErrorAction SilentlyContinue | Where-Object { $_.Level -le 3 } | Select-Object -First 60
        $lines = foreach ($ev in $evs) {
            "[{0:o}] Level={1} Id={2} Provider={3}: {4}" -f $ev.TimeCreated, $ev.LevelDisplayName, $ev.Id, $ev.ProviderName, ($ev.Message -replace '\r?\n', ' ')
        }
        if ($lines) {
            Set-Content -Path (Join-Path $outDir "system-events.txt") -Value $lines -Encoding UTF8
        }
    } catch {}
}

function Flush-PlioVolume {
    try {
        Get-Volume -FileSystemLabel "PLIO" -ErrorAction SilentlyContinue | Write-VolumeCache -ErrorAction SilentlyContinue
    } catch {
    }
    Start-Sleep -Seconds 3
}

$stage = 1
if (Test-Path $stateFile) {
    $rawStage = (Get-Content -Raw $stateFile).Trim()
    if ($rawStage -match '^\d+$') { $stage = [int]$rawStage }
}

$os = Get-CimInstance Win32_OperatingSystem
$startOpts = "$((Get-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control' -Name SystemStartOptions -ErrorAction SilentlyContinue).SystemStartOptions)"
$testSigningOn = ($startOpts -match '(?i)\bTESTSIGNING\b')

try {
    Write-RigLog "Stage $stage starting. OS=$($os.Caption) Build=$($os.BuildNumber) SystemStartOptions=[$startOpts]"

    if ($stage -eq 1) {
        # Enable small memory minidumps + automatic reboot on bugcheck
        $ccKey = "HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl"
        Set-ItemProperty -Path $ccKey -Name CrashDumpEnabled -Value 3 -Type DWord
        Set-ItemProperty -Path $ccKey -Name AutoReboot -Value 1 -Type DWord
        Set-ItemProperty -Path $ccKey -Name Overwrite -Value 1 -Type DWord
        Set-ItemProperty -Path $ccKey -Name MinidumpDir -Value "%SystemRoot%\Minidump" -Type ExpandString

        foreach ($sysName in @("vhf.sys", "udecx.sys", "NetAdapterCx.sys", "Wdf01000.sys")) {
            $p = Join-Path $env:SystemRoot "System32\drivers\$sysName"
            $exists = Test-Path $p
            Write-RigLog "Driver framework check $sysName exists=$exists"
        }

        $bcdOut = (& bcdedit.exe /set testsigning on 2>&1 | Out-String)
        Write-RigLog "bcdedit /set testsigning on exit=$LASTEXITCODE output=$($bcdOut.Trim())"
        if ($LASTEXITCODE -ne 0) {
            throw "bcdedit /set testsigning on failed: $bcdOut"
        }

        Set-Content -Path $stateFile -Value "2" -Encoding ASCII
        Schedule-NextRun
        Flush-PlioVolume
        Write-RigLog "PL_GUEST_STAGE1_REBOOT"
        Restart-Computer -Force
        exit 0
    }
    elseif ($stage -eq 2) {
        Write-RigLog "Stage 2: testSigningOn=$testSigningOn"
        if (-not $testSigningOn) {
            throw "TESTSIGNING did not take effect after Stage 1 reboot (SystemStartOptions=$startOpts)"
        }

        $drvDstRoot = "C:\pl_drivers"
        if (Test-Path $drvDstRoot) { Remove-Item -Recurse -Force $drvDstRoot }
        Copy-Item -Path (Join-Path $ioRoot "drivers") -Destination $drvDstRoot -Recurse -Force

        $signTool = Join-Path $ioRoot "tools\signtool.exe"
        $testExe = Join-Path $ioRoot "tools\guest_driver_test.exe"
        if (-not (Test-Path $signTool)) { throw "Missing $signTool" }
        if (-not (Test-Path $testExe)) { throw "Missing $testExe" }

        $certWork = "C:\pl_cert_tmp"
        New-Item -ItemType Directory -Force -Path $certWork | Out-Null
        $pfxPath = Join-Path $certWork "guest_throwaway.pfx"
        $cerPath = Join-Path $certWork "guest_throwaway.cer"
        $rng = New-Object byte[] 18
        [System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($rng)
        $pfxPass = [System.Convert]::ToBase64String($rng)
        $secPass = ConvertTo-SecureString -String $pfxPass -Force -AsPlainText

        $certThumb = $null
        try {
            $cert = New-SelfSignedCertificate `
                -Type CodeSigningCert `
                -Subject "CN=PeripheralLink Guest Throwaway Test Cert" `
                -KeyExportPolicy Exportable `
                -CertStoreLocation "Cert:\LocalMachine\My" `
                -NotAfter (Get-Date).AddHours(4)
            $certThumb = $cert.Thumbprint
            Export-PfxCertificate -Cert "Cert:\LocalMachine\My\$certThumb" -FilePath $pfxPath -Password $secPass | Out-Null
            Export-Certificate -Cert "Cert:\LocalMachine\My\$certThumb" -FilePath $cerPath | Out-Null
            Remove-Item "Cert:\LocalMachine\My\$certThumb" -Force
            Set-Content -Path $certThumbFile -Value $certThumb -Encoding ASCII

            Import-Certificate -FilePath $cerPath -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
            Import-Certificate -FilePath $cerPath -CertStoreLocation "Cert:\LocalMachine\TrustedPublisher" | Out-Null

            foreach ($drvName in @("pl_vhid", "pl_vnet", "pl_vusb")) {
                $dDir = Join-Path $drvDstRoot $drvName
                $sysPath = Join-Path $dDir "$drvName.sys"
                $catPath = Join-Path $dDir "$drvName.cat"
                foreach ($t in @($sysPath, $catPath)) {
                    $sOut = (& $signTool sign /fd SHA256 /f $pfxPath /p $pfxPass $t 2>&1 | Out-String)
                    Write-RigLog "signtool $t exit=$LASTEXITCODE"
                    if ($LASTEXITCODE -ne 0) { throw "signtool failed on ${t}: $sOut" }
                }
            }
        }
        finally {
            if ($certThumb -and (Test-Path "Cert:\LocalMachine\My\$certThumb")) {
                Remove-Item "Cert:\LocalMachine\My\$certThumb" -Force -ErrorAction SilentlyContinue
            }
            if (Test-Path $certWork) { Remove-Item -Recurse -Force $certWork -ErrorAction SilentlyContinue }
        }

        $oemList = New-Object System.Collections.Generic.List[string]
        foreach ($drvName in @("pl_vhid", "pl_vnet", "pl_vusb")) {
            $infPath = Join-Path $drvDstRoot "$drvName\$drvName.inf"
            $pnpOut = (& pnputil.exe /add-driver $infPath /install 2>&1 | Out-String)
            Write-RigLog "pnputil $drvName exit=$LASTEXITCODE out=$($pnpOut.Trim())"
            if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 3010) {
                throw "pnputil /add-driver failed for ${drvName}: $pnpOut"
            }
            if ($pnpOut -match '(oem\d+\.inf)') {
                $oemList.Add($Matches[1])
            }
        }
        Set-Content -Path $oemInfsFile -Value ($oemList -join "`n") -Encoding ASCII

        $installOut = (& $testExe --install-all $drvDstRoot 2>&1 | Out-String)
        $installExit = $LASTEXITCODE
        Set-Content -Path (Join-Path $resDir "install-all.json") -Value $installOut.Trim() -Encoding UTF8
        Write-RigLog "guest_driver_test --install-all exit=$installExit out=$($installOut.Trim())"
        if ($installExit -ne 0) {
            throw "guest_driver_test --install-all failed (exit=$installExit): $installOut"
        }

        $verOut = (& verifier.exe /standard /driver pl_vhid.sys pl_vnet.sys pl_vusb.sys 2>&1 | Out-String)
        Write-RigLog "verifier /standard exit=$LASTEXITCODE out=$($verOut.Trim())"
        if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 2) {
            throw "verifier.exe /standard failed (exit=$LASTEXITCODE): $verOut"
        }

        Set-Content -Path $stateFile -Value "3" -Encoding ASCII
        Schedule-NextRun
        Flush-PlioVolume
        Write-RigLog "PL_GUEST_STAGE2_REBOOT"
        Restart-Computer -Force
        exit 0
    }
    elseif ($stage -eq 3) {
        Write-RigLog "Stage 3: checking Driver Verifier, IOCTLs, surprise/remove, and crash dumps"
        $testExe = Join-Path $ioRoot "tools\guest_driver_test.exe"

        $vq = (& verifier.exe /query 2>&1 | Out-String)
        $vqs = (& verifier.exe /querysettings 2>&1 | Out-String)
        Set-Content -Path (Join-Path $resDir "verifier-query.txt") -Value ("=== verifier /querysettings ===`r`n$vqs`r`n=== verifier /query ===`r`n$vq") -Encoding UTF8
        $verifierActive = ($vqs -match 'pl_vhid\.sys' -and $vqs -match 'pl_vnet\.sys' -and $vqs -match 'pl_vusb\.sys')

        $verifyOut = (& $testExe --verify-and-remove 2>&1 | Out-String)
        $verifyExit = $LASTEXITCODE
        Set-Content -Path (Join-Path $resDir "verify-and-remove.json") -Value $verifyOut.Trim() -Encoding UTF8
        Write-RigLog "guest_driver_test --verify-and-remove exit=$verifyExit out=$($verifyOut.Trim())"

        if (Test-Path $oemInfsFile) {
            foreach ($oem in (Get-Content $oemInfsFile)) {
                $oemTrim = $oem.Trim()
                if ($oemTrim) {
                    $delOut = (& pnputil.exe /delete-driver $oemTrim /uninstall /force 2>&1 | Out-String)
                    Write-RigLog "pnputil /delete-driver $oemTrim exit=$LASTEXITCODE"
                }
            }
        }

        $verResetOut = (& verifier.exe /reset 2>&1 | Out-String)
        Write-RigLog "verifier /reset exit=$LASTEXITCODE out=$($verResetOut.Trim())"

        if (Test-Path $certThumbFile) {
            $thumb = (Get-Content -Raw $certThumbFile).Trim()
            if ($thumb) {
                Remove-Item "Cert:\LocalMachine\Root\$thumb" -Force -ErrorAction SilentlyContinue
                Remove-Item "Cert:\LocalMachine\TrustedPublisher\$thumb" -Force -ErrorAction SilentlyContinue
            }
        }
        if (Test-Path "C:\pl_drivers") { Remove-Item -Recurse -Force "C:\pl_drivers" -ErrorAction SilentlyContinue }

        $minidumps = @(Get-ChildItem -Path (Join-Path $env:SystemRoot "Minidump") -Filter "*.dmp" -ErrorAction SilentlyContinue)
        $bugcheckEvents = @()
        try {
            $sysEv = Get-WinEvent -LogName System -MaxEvents 100 -ErrorAction SilentlyContinue
            foreach ($ev in $sysEv) {
                if (($ev.Id -eq 1001 -and $ev.Message -match '(?i)bugcheck|reboot from a bugcheck') -or
                    ($ev.Id -eq 41 -and $ev.ProviderName -eq 'Microsoft-Windows-Kernel-Power' -and $ev.Message -match '(?i)BugcheckCode\s*[1-9]')) {
                    $bugcheckEvents += ("{0:o} Id={1} {2}: {3}" -f $ev.TimeCreated, $ev.Id, $ev.ProviderName, ($ev.Message -replace '\r?\n', ' '))
                }
            }
        } catch {}

        if ($minidumps.Count -gt 0) {
            $dumpDst = Join-Path $resDir "dumps"
            New-Item -ItemType Directory -Force -Path $dumpDst | Out-Null
            foreach ($d in $minidumps) {
                Copy-Item -Path $d.FullName -Destination $dumpDst -Force -ErrorAction SilentlyContinue
            }
        }

        $bugcheckDetected = ($minidumps.Count -gt 0) -or ($bugcheckEvents.Count -gt 0)
        $installObj = $null
        $verifyObj = $null
        try { $installObj = (Get-Content -Raw (Join-Path $resDir "install-all.json")) | ConvertFrom-Json } catch {}
        try { $verifyObj = $verifyOut.Trim() | ConvertFrom-Json } catch {}

        $overallPass = (-not $bugcheckDetected) -and $testSigningOn -and $verifierActive -and ($verifyExit -eq 0) -and ($verifyObj -and $verifyObj.ok)

        $summary = [PSCustomObject]@{
            status              = if ($overallPass) { "pass" } else { "fail" }
            os_caption          = $os.Caption
            os_build            = $os.BuildNumber
            system_start_opts   = $startOpts
            testsigning_enabled = $testSigningOn
            verifier_active     = $verifierActive
            bugcheck_detected   = $bugcheckDetected
            minidump_count      = $minidumps.Count
            bugcheck_events     = $bugcheckEvents
            install_result      = $installObj
            verify_result       = $verifyObj
            error               = ""
        }
        $summary | ConvertTo-Json -Depth 8 | Set-Content -Path (Join-Path $resDir "guest-summary.json") -Encoding UTF8
        Collect-GuestDiagnostics $resDir
        Remove-NextRun
        Write-RigLog "PL_GUEST_RIG_COMPLETE status=$($summary.status) bugcheck=$bugcheckDetected verifier=$verifierActive"
        Flush-PlioVolume
        shutdown.exe /s /t 0
        exit 0
    }
    else {
        throw "Unexpected stage $stage"
    }
}
catch {
    $errMsg = $_.Exception.Message
    Write-RigLog "PL_GUEST_RIG_ERROR stage=${stage}: $errMsg"
    Collect-GuestDiagnostics $resDir
    Remove-NextRun
    $minidumps = @(Get-ChildItem -Path (Join-Path $env:SystemRoot "Minidump") -Filter "*.dmp" -ErrorAction SilentlyContinue)
    $summary = [PSCustomObject]@{
        status              = "fail"
        failed_stage        = $stage
        os_caption          = if ($os) { $os.Caption } else { "" }
        os_build            = if ($os) { $os.BuildNumber } else { "" }
        system_start_opts   = $startOpts
        testsigning_enabled = $testSigningOn
        verifier_active     = $false
        bugcheck_detected   = ($minidumps.Count -gt 0)
        minidump_count      = $minidumps.Count
        error               = $errMsg
    }
    $summary | ConvertTo-Json -Depth 6 | Set-Content -Path (Join-Path $resDir "guest-summary.json") -Encoding UTF8
    Flush-PlioVolume
    shutdown.exe /s /t 0
    exit 1
}
