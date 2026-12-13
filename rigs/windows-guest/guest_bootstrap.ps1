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

Write-SerialLine "PL_STEP_ENTER_BOOTSTRAP"

$script:logPath = $null
$resDir = $null
$os = $null
$startOpts = ""
$testSigningOn = $false
$stage = 1
$stateFile = "C:\pl_rig_state.txt"
$oemInfsFile = "C:\pl_oem_infs.txt"
$certThumbFile = "C:\pl_cert_thumb.txt"
$wrapperScript = "C:\pl_run_bootstrap.ps1"
$taskName = "PlGuestRig"

function Write-RigLog([string]$msg) {
    $line = ("[{0}] {1}" -f ([DateTime]::UtcNow.ToString("o")), $msg)
    Write-SerialLine $line
    if ($script:logPath) {
        try {
            Add-Content -Path $script:logPath -Value $line -Encoding UTF8 -ErrorAction Stop
        } catch {
            Write-SerialLine ("PL_LOG_APPEND_WARN " + ($_.Exception.Message -replace '\r?\n', ' '))
        }
    }
}

function Begin-Step([string]$name) {
    Write-RigLog "PL_STEP_BEGIN $name"
}

function End-Step([string]$name) {
    Write-RigLog "PL_STEP_END $name"
}

function Clear-DiskBlocks {
    Get-Disk -ErrorAction SilentlyContinue | ForEach-Object {
        if ($_.IsOffline) {
            Set-Disk -Number $_.Number -IsOffline $false -ErrorAction SilentlyContinue
        }
        if ($_.IsReadOnly) {
            Set-Disk -Number $_.Number -IsReadOnly $false -ErrorAction SilentlyContinue
        }
    }
}

function Invoke-Native([string]$Exe, [string[]]$ArgList) {
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $global:LASTEXITCODE = 0
        $out = (& $Exe @ArgList 2>&1 | Out-String)
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    return [PSCustomObject]@{ ExitCode = $rc; Output = $out }
}

function Schedule-NextRun {
    $wrapper = @'
$ErrorActionPreference = 'Continue'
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
try {
    $scriptPath = $null
    for ($i = 0; $i -lt 30 -and -not $scriptPath; $i++) {
        Get-Disk -ErrorAction SilentlyContinue | ForEach-Object {
            if ($_.IsOffline) { Set-Disk -Number $_.Number -IsOffline $false -ErrorAction SilentlyContinue }
            if ($_.IsReadOnly) { Set-Disk -Number $_.Number -IsReadOnly $false -ErrorAction SilentlyContinue }
        }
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
        Write-BootSerial "PL_GUEST_ONSTART_LAUNCH $scriptPath"
        $global:LASTEXITCODE = 0
        & $scriptPath
        Write-BootSerial "PL_GUEST_ONSTART_RETURNED rc=$LASTEXITCODE"
        Start-Sleep -Seconds 5
    } else {
        Write-BootSerial "PL_GUEST_ONSTART_NO_PLIO"
    }
} catch {
    Write-BootSerial ("PL_GUEST_ONSTART_FATAL " + ($_.Exception.Message -replace '\r?\n', ' '))
}
shutdown.exe /s /t 0
Start-Sleep -Seconds 30
'@
    Set-Content -Path $wrapperScript -Value $wrapper -Encoding UTF8
    $tr = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File $wrapperScript"
    $schRes = Invoke-Native "schtasks.exe" @("/Create", "/F", "/TN", $taskName, "/SC", "ONSTART", "/RU", "SYSTEM", "/RL", "HIGHEST", "/TR", $tr)
    Write-RigLog "schtasks /Create exit=$($schRes.ExitCode) out=$($schRes.Output.Trim())"
    if ($schRes.ExitCode -ne 0) {
        throw "schtasks /Create failed (exit=$($schRes.ExitCode)): $($schRes.Output)"
    }
}

function Remove-NextRun {
    try {
        $qRes = Invoke-Native "schtasks.exe" @("/Query", "/TN", $taskName)
        if ($qRes.ExitCode -eq 0) {
            $delRes = Invoke-Native "schtasks.exe" @("/Delete", "/F", "/TN", $taskName)
            Write-RigLog "schtasks /Delete exit=$($delRes.ExitCode) out=$($delRes.Output.Trim())"
        }
    } catch {}
    if (Test-Path $wrapperScript) { Remove-Item -Force $wrapperScript -ErrorAction SilentlyContinue }
}

function Add-MachineCertToStore([string]$StoreName, [string]$CerPath, [string]$ExpectedThumb) {
    $regBase = "HKLM:\SOFTWARE\Microsoft\SystemCertificates\$StoreName"
    $regCerts = Join-Path $regBase "Certificates"
    $existsBefore = Test-Path $regBase
    $ownerInfo = ""
    if ($existsBefore) {
        try { $ownerInfo = (Get-Acl $regBase).Owner } catch {}
    }
    Write-RigLog "Add-MachineCertToStore store=$StoreName existsBefore=$existsBefore owner=[$ownerInfo]"

    $attempts = New-Object System.Collections.Generic.List[string]
    $verified = $false

    try {
        Import-Certificate -FilePath $CerPath -CertStoreLocation "Cert:\LocalMachine\$StoreName" | Out-Null
        $impMsg = "Import-Certificate LocalMachine\${StoreName}: succeeded"
        Write-RigLog $impMsg
        $attempts.Add($impMsg)
    } catch {
        $impMsg = "Import-Certificate LocalMachine\${StoreName} failed: $($_.Exception.Message)"
        Write-RigLog $impMsg
        $attempts.Add($impMsg)
    }

    $verified = (Test-Path "Cert:\LocalMachine\$StoreName\$ExpectedThumb") -or
        ((Invoke-Native "certutil.exe" @("-verifystore", $StoreName, $ExpectedThumb)).ExitCode -eq 0)

    if (-not $verified) {
        New-Item -Path $regBase -Force -ErrorAction SilentlyContinue | Out-Null
        New-Item -Path $regCerts -Force -ErrorAction SilentlyContinue | Out-Null

        $cuRes = Invoke-Native "certutil.exe" @("-addstore", "-f", $StoreName, $CerPath)
        $cuMsg = "certutil -addstore -f ${StoreName}: exit=$($cuRes.ExitCode) out=$($cuRes.Output.Trim() -replace '\r?\n', ' ')"
        Write-RigLog $cuMsg
        $attempts.Add($cuMsg)

        $verified = (Test-Path "Cert:\LocalMachine\$StoreName\$ExpectedThumb") -or
            ((Invoke-Native "certutil.exe" @("-verifystore", $StoreName, $ExpectedThumb)).ExitCode -eq 0)
    }

    if (-not $verified) {
        try {
            $x509 = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($CerPath)
            $store = New-Object System.Security.Cryptography.X509Certificates.X509Store($StoreName, [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine)
            $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
            try {
                $store.Add($x509)
            } finally {
                $store.Close()
            }
            $xMsg = "X509Store.Add(${StoreName}) completed"
            Write-RigLog $xMsg
            $attempts.Add($xMsg)
        } catch {
            $xMsg = "X509Store.Add(${StoreName}) failed: $($_.Exception.Message)"
            Write-RigLog $xMsg
            $attempts.Add($xMsg)
        }
        $verified = (Test-Path "Cert:\LocalMachine\$StoreName\$ExpectedThumb") -or
            ((Invoke-Native "certutil.exe" @("-verifystore", $StoreName, $ExpectedThumb)).ExitCode -eq 0)
    }

    if (-not $verified -or $StoreName -eq "Root") {
        $entRes = Invoke-Native "certutil.exe" @("-enterprise", "-addstore", "-f", $StoreName, $CerPath)
        $entMsg = "certutil -enterprise -addstore -f ${StoreName}: exit=$($entRes.ExitCode) out=$($entRes.Output.Trim() -replace '\r?\n', ' ')"
        Write-RigLog $entMsg
        $attempts.Add($entMsg)
        $verified = $verified -or
            (Test-Path "Cert:\LocalMachine\$StoreName\$ExpectedThumb") -or
            ((Invoke-Native "certutil.exe" @("-verifystore", $StoreName, $ExpectedThumb)).ExitCode -eq 0) -or
            ((Invoke-Native "certutil.exe" @("-enterprise", "-verifystore", $StoreName, $ExpectedThumb)).ExitCode -eq 0)
    }

    if ($StoreName -eq "Root") {
        try {
            Import-Certificate -FilePath $CerPath -CertStoreLocation "Cert:\CurrentUser\Root" | Out-Null
            Write-RigLog "Import-Certificate CurrentUser\Root: succeeded"
        } catch {
            $uRes = Invoke-Native "certutil.exe" @("-user", "-addstore", "-f", "Root", $CerPath)
            Write-RigLog "certutil -user -addstore -f Root: exit=$($uRes.ExitCode) out=$($uRes.Output.Trim() -replace '\r?\n', ' ')"
        }
    }

    Write-RigLog "Add-MachineCertToStore store=$StoreName verified=$verified"
    if (-not $verified) {
        throw "Failed to add certificate $ExpectedThumb to LocalMachine\$StoreName ($($attempts -join ' | '))"
    }
}

function Collect-GuestDiagnostics([string]$outDir) {
    if (-not $outDir) { return }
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

function Parse-VerifierQuery([string]$text) {
    $flagsHex = "0x00000000"
    if ($text -match 'Verifier Flags:\s*(0x[0-9a-fA-F]+)') {
        $flagsHex = $Matches[1]
    }
    $driverListed = $false
    $loadCount = 0
    $unloadCount = 0
    if ($text -match 'MODULE:\s*pl_vhid\.sys\s*\(load:\s*(\d+)\s*/\s*unload:\s*(\d+)\)') {
        $driverListed = $true
        $loadCount = [int]$Matches[1]
        $unloadCount = [int]$Matches[2]
    } elseif ($text -match 'MODULE:\s*pl_vhid\.sys') {
        $driverListed = $true
    }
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
        flags_hex          = $flagsHex
        flags_nonzero      = ($flagsHex -ne "0x00000000")
        driver_listed      = $driverListed
        load_count         = $loadCount
        unload_count       = $unloadCount
        summary_nonzero    = $summaryNonzero
        counters           = $counters
    }
}

try {
    Write-SerialLine "PL_STEP_BEGIN locate_plio"
    $ioRoot = $null
    for ($i = 0; $i -lt 30 -and -not $ioRoot; $i++) {
        Clear-DiskBlocks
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
    $script:logPath = Join-Path $resDir "guest.log"
    End-Step "locate_plio ioRoot=$ioRoot"

    Begin-Step "read_stage_and_os"
    if (Test-Path $stateFile) {
        $rawStage = (Get-Content -Raw $stateFile).Trim()
        if ($rawStage -match '^\d+$') { $stage = [int]$rawStage }
    }
    $os = Get-CimInstance Win32_OperatingSystem
    $startOpts = "$((Get-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control' -Name SystemStartOptions -ErrorAction SilentlyContinue).SystemStartOptions)"
    $testSigningOn = ($startOpts -match '(?i)\bTESTSIGNING\b')
    End-Step "read_stage_and_os stage=$stage OS=$($os.Caption) Build=$($os.BuildNumber) testSigningOn=$testSigningOn startOpts=[$startOpts]"

    if ($stage -eq 1) {
        Begin-Step "stage1_crashcontrol"
        $ccKey = "HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl"
        Set-ItemProperty -Path $ccKey -Name CrashDumpEnabled -Value 3 -Type DWord
        Set-ItemProperty -Path $ccKey -Name AutoReboot -Value 1 -Type DWord
        Set-ItemProperty -Path $ccKey -Name Overwrite -Value 1 -Type DWord
        Set-ItemProperty -Path $ccKey -Name MinidumpDir -Value "%SystemRoot%\Minidump" -Type ExpandString
        End-Step "stage1_crashcontrol"

        Begin-Step "stage1_check_inbox_drivers"
        $missingRequired = New-Object System.Collections.Generic.List[string]
        foreach ($sysName in @("vhf.sys", "udecx.sys", "NetAdapterCx.sys", "Wdf01000.sys")) {
            $p = Join-Path $env:SystemRoot "System32\drivers\$sysName"
            $exists = Test-Path $p
            $ver = ""
            if ($exists) {
                try { $ver = (Get-Item $p).VersionInfo.ProductVersion } catch {}
            }
            Write-RigLog "Driver framework check $sysName exists=$exists ver=[$ver]"
            if (-not $exists -and ($sysName -in @("vhf.sys", "Wdf01000.sys"))) {
                $missingRequired.Add($p)
            }
        }
        if ($missingRequired.Count -gt 0) {
            throw "Required in-box driver missing: $($missingRequired -join ', ')"
        }
        End-Step "stage1_check_inbox_drivers"

        Begin-Step "stage1_stage_binaries"
        $drvDstRoot = "C:\pl_drivers"
        $toolDstRoot = "C:\pl_tools"
        if (Test-Path $drvDstRoot) { Remove-Item -Recurse -Force $drvDstRoot }
        if (Test-Path $toolDstRoot) { Remove-Item -Recurse -Force $toolDstRoot }
        Copy-Item -Path (Join-Path $ioRoot "drivers") -Destination $drvDstRoot -Recurse -Force
        New-Item -ItemType Directory -Force -Path $toolDstRoot | Out-Null
        $srcTool = Join-Path $ioRoot "tools\hosted_driver_load.exe"
        if (-not (Test-Path $srcTool)) { throw "Missing $srcTool" }
        $testExe = Join-Path $toolDstRoot "hosted_driver_load.exe"
        Copy-Item -Path $srcTool -Destination $testExe -Force
        End-Step "stage1_stage_binaries"

        Begin-Step "stage1_inbox_throwaway_sign"
        $certWork = "C:\pl_cert_tmp"
        New-Item -ItemType Directory -Force -Path $certWork | Out-Null
        $cerPath = Join-Path $certWork "guest_throwaway.cer"
        $certThumb = $null
        try {
            $cryptSvc = Get-Service -Name "CryptSvc" -ErrorAction SilentlyContinue
            Write-RigLog ("CryptSvc status=" + $(if ($cryptSvc) { $cryptSvc.Status } else { "missing" }))
            if ($cryptSvc -and $cryptSvc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Running) {
                Start-Service -Name "CryptSvc" -ErrorAction SilentlyContinue
                Write-RigLog ("CryptSvc status after Start-Service=" + (Get-Service -Name "CryptSvc" -ErrorAction SilentlyContinue).Status)
            }

            $cert = New-SelfSignedCertificate `
                -Type CodeSigningCert `
                -Subject "CN=PeripheralLink Guest Throwaway Test Cert" `
                -KeyExportPolicy Exportable `
                -CertStoreLocation "Cert:\CurrentUser\My" `
                -NotAfter (Get-Date).AddHours(4)
            $certThumb = $cert.Thumbprint
            Export-Certificate -Cert $cert -FilePath $cerPath | Out-Null
            Set-Content -Path $certThumbFile -Value $certThumb -Encoding ASCII

            Add-MachineCertToStore -StoreName "Root" -CerPath $cerPath -ExpectedThumb $certThumb
            Add-MachineCertToStore -StoreName "TrustedPublisher" -CerPath $cerPath -ExpectedThumb $certThumb

            $cvRes = Invoke-Native "certutil.exe" @("-verify", $cerPath)
            Set-Content -Path (Join-Path $resDir "cert-verify.txt") -Value $cvRes.Output -Encoding UTF8
            Write-RigLog ("certutil -verify exit=$($cvRes.ExitCode) summary=" + (($cvRes.Output -replace '\r?\n', ' | ').Trim()))

            $dDir = Join-Path $drvDstRoot "pl_vhid"
            $sysPath = Join-Path $dDir "pl_vhid.sys"
            $catPath = Join-Path $dDir "pl_vhid.cat"
            foreach ($t in @($sysPath, $catPath)) {
                $sigRes = Set-AuthenticodeSignature -FilePath $t -Certificate $cert -HashAlgorithm SHA256
                Write-RigLog "Set-AuthenticodeSignature $t Status=$($sigRes.Status) Message=$($sigRes.StatusMessage)"
                if ($sigRes.Status -ne [System.Management.Automation.SignatureStatus]::Valid) {
                    throw "Set-AuthenticodeSignature did not yield Valid on ${t}: Status=$($sigRes.Status) Msg=$($sigRes.StatusMessage)"
                }
                $checkSig = Get-AuthenticodeSignature -FilePath $t
                if ($checkSig.Status -ne [System.Management.Automation.SignatureStatus]::Valid -or
                    -not $checkSig.SignerCertificate -or
                    $checkSig.SignerCertificate.Thumbprint -ne $certThumb) {
                    throw "Get-AuthenticodeSignature validation failed on ${t}: Status=$($checkSig.Status)"
                }
            }
        }
        finally {
            if ($certThumb -and (Test-Path "Cert:\CurrentUser\My\$certThumb")) {
                Remove-Item "Cert:\CurrentUser\My\$certThumb" -Force -ErrorAction SilentlyContinue
            }
            if ($certThumb) {
                $null = Invoke-Native "certutil.exe" @("-user", "-delstore", "Root", $certThumb)
                if (Test-Path "Cert:\CurrentUser\Root\$certThumb") {
                    Remove-Item "Cert:\CurrentUser\Root\$certThumb" -Force -ErrorAction SilentlyContinue
                }
            }
            if (Test-Path $certWork) { Remove-Item -Recurse -Force $certWork -ErrorAction SilentlyContinue }
        }
        End-Step "stage1_inbox_throwaway_sign"

        Begin-Step "stage1_bcdedit_testsigning"
        $bcdRes = Invoke-Native "bcdedit.exe" @("/set", "testsigning", "on")
        Write-RigLog "bcdedit /set testsigning on exit=$($bcdRes.ExitCode) output=$($bcdRes.Output.Trim())"
        if ($bcdRes.ExitCode -ne 0) {
            throw "bcdedit /set testsigning on failed: $($bcdRes.Output)"
        }
        End-Step "stage1_bcdedit_testsigning"

        Begin-Step "stage1_schedule_next_and_reboot"
        Set-Content -Path $stateFile -Value "2" -Encoding ASCII
        Schedule-NextRun
        Flush-PlioVolume
        End-Step "stage1_schedule_next_and_reboot"
        Write-RigLog "PL_GUEST_STAGE1_REBOOT"
        Restart-Computer -Force
        Start-Sleep -Seconds 60
        exit 0
    }
    elseif ($stage -eq 2) {
        Begin-Step "stage2_verify_testsigning"
        if (-not $testSigningOn) {
            throw "TESTSIGNING did not take effect after Stage 1 reboot (SystemStartOptions=$startOpts)"
        }
        End-Step "stage2_verify_testsigning"

        Begin-Step "stage2_verify_staged_binaries"
        $drvDstRoot = "C:\pl_drivers"
        $testExe = "C:\pl_tools\hosted_driver_load.exe"
        $dDir = Join-Path $drvDstRoot "pl_vhid"
        $infCheck = Join-Path $dDir "pl_vhid.inf"
        $sysPath = Join-Path $dDir "pl_vhid.sys"
        $catPath = Join-Path $dDir "pl_vhid.cat"
        foreach ($reqFile in @($testExe, $infCheck, $sysPath, $catPath)) {
            if (-not (Test-Path $reqFile)) {
                throw "Missing staged file in Stage 2: $reqFile"
            }
        }
        foreach ($t in @($sysPath, $catPath)) {
            $checkSig = Get-AuthenticodeSignature -FilePath $t
            $sigThumb = if ($checkSig.SignerCertificate) { $checkSig.SignerCertificate.Thumbprint } else { "" }
            Write-RigLog "Stage 2 signature check $t Status=$($checkSig.Status) Thumbprint=$sigThumb Message=$($checkSig.StatusMessage)"
            if ($checkSig.Status -ne [System.Management.Automation.SignatureStatus]::Valid) {
                throw "Stage 2 signature validation failed on ${t}: Status=$($checkSig.Status) Msg=$($checkSig.StatusMessage)"
            }
        }
        End-Step "stage2_verify_staged_binaries"

        Begin-Step "stage2_framework_verifier_reg"
        $wdfRegPath = "HKLM:\SYSTEM\CurrentControlSet\Services\pl_vhid\Parameters\Wdf"
        New-Item -Path $wdfRegPath -Force | Out-Null
        Set-ItemProperty -Path $wdfRegPath -Name "VerifierOn" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "VerboseOn" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "VerifyDownLevel" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "DbgBreakOnError" -Value 0 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "EnhancedVerifierOptions" -Value 1 -Type DWord -Force
        End-Step "stage2_framework_verifier_reg"

        Begin-Step "stage2_pnputil_add_driver"
        $infPath = Join-Path $drvDstRoot "pl_vhid\pl_vhid.inf"
        $pnpRes = Invoke-Native "pnputil.exe" @("/add-driver", $infPath, "/install")
        $pnpOut = $pnpRes.Output
        $pnpExit = $pnpRes.ExitCode
        Write-RigLog "pnputil pl_vhid exit=$pnpExit out=$($pnpOut.Trim())"
        if ($pnpExit -ne 0 -and $pnpExit -ne 3010) {
            throw "pnputil /add-driver failed for pl_vhid (exit=$pnpExit): $pnpOut"
        }
        if ($pnpOut -match '(oem\d+\.inf)') {
            Set-Content -Path $oemInfsFile -Value $Matches[1] -Encoding ASCII
        }
        End-Step "stage2_pnputil_add_driver"

        Begin-Step "stage2_install_and_test_pl_vhid"
        $installRes = Invoke-Native $testExe @("--install-and-test", "--driver", "pl_vhid", "--inf", $infPath)
        $installOut = $installRes.Output
        $installExit = $installRes.ExitCode
        Set-Content -Path (Join-Path $resDir "install-pl_vhid.json") -Value $installOut.Trim() -Encoding UTF8
        Write-RigLog "hosted_driver_load --install-and-test exit=$installExit out=$($installOut.Trim())"
        if ($installExit -ne 0) {
            throw "hosted_driver_load --install-and-test failed (exit=$installExit): $installOut"
        }
        $instObj = $installOut.Trim() | ConvertFrom-Json
        if (-not ($instObj.started -and $instObj.hello_ok -and $instObj.extra_ok -and ($instObj.problem_number -eq 0))) {
            throw "Stage 2 pl_vhid install/test JSON gate failed: $installOut"
        }
        End-Step "stage2_install_and_test_pl_vhid"

        Begin-Step "stage2_enable_persistent_verifier"
        $verRes = Invoke-Native "verifier.exe" @("/standard", "/driver", "pl_vhid.sys")
        $verOut = $verRes.Output
        $verExit = $verRes.ExitCode
        Write-RigLog "verifier /standard /driver pl_vhid.sys exit=$verExit out=$($verOut.Trim())"
        if ($verExit -ne 0 -and $verExit -ne 2) {
            throw "verifier.exe /standard failed (exit=$verExit): $verOut"
        }
        $vqsPreRes = Invoke-Native "verifier.exe" @("/querysettings")
        $vqsPre = $vqsPreRes.Output
        Set-Content -Path (Join-Path $resDir "verifier-settings-stage2.txt") -Value $vqsPre -Encoding UTF8
        if ($vqsPre -notmatch 'pl_vhid\.sys') {
            throw "verifier /querysettings does not list pl_vhid.sys after Stage 2 configuration"
        }
        End-Step "stage2_enable_persistent_verifier"

        Begin-Step "stage2_schedule_stage3_and_reboot"
        Set-Content -Path $stateFile -Value "3" -Encoding ASCII
        Schedule-NextRun
        Flush-PlioVolume
        End-Step "stage2_schedule_stage3_and_reboot"
        Write-RigLog "PL_GUEST_STAGE2_REBOOT"
        Restart-Computer -Force
        Start-Sleep -Seconds 60
        exit 0
    }
    elseif ($stage -eq 3) {
        $testExe = "C:\pl_tools\hosted_driver_load.exe"
        if (-not (Test-Path $testExe)) { $testExe = Join-Path $ioRoot "tools\hosted_driver_load.exe" }

        Begin-Step "stage3_wait_driver_running"
        $scState = ""
        for ($w = 0; $w -lt 60; $w++) {
            $scOut = (Invoke-Native "sc.exe" @("query", "pl_vhid")).Output
            $scState = ($scOut -replace '\r?\n', ' ')
            if ($scOut -match 'RUNNING') { break }
            Start-Sleep -Seconds 1
        }
        Write-RigLog "sc query pl_vhid: $scState"
        End-Step "stage3_wait_driver_running"

        Begin-Step "stage3_verifier_query_pre"
        $vqPre = (Invoke-Native "verifier.exe" @("/query")).Output
        $vqs = (Invoke-Native "verifier.exe" @("/querysettings")).Output
        Set-Content -Path (Join-Path $resDir "verifier-query-pre.txt") -Value ("=== verifier /querysettings ===`r`n$vqs`r`n=== verifier /query ===`r`n$vqPre") -Encoding UTF8
        End-Step "stage3_verifier_query_pre"

        Begin-Step "stage3_test_under_verifier"
        $testRes = Invoke-Native $testExe @("--test-only", "--driver", "pl_vhid")
        $testOut = $testRes.Output
        $testExit = $testRes.ExitCode
        Set-Content -Path (Join-Path $resDir "test-under-dv.json") -Value $testOut.Trim() -Encoding UTF8
        Write-RigLog "hosted_driver_load --test-only exit=$testExit out=$($testOut.Trim())"
        End-Step "stage3_test_under_verifier"

        Begin-Step "stage3_verifier_query_post"
        $vqPost = (Invoke-Native "verifier.exe" @("/query")).Output
        Set-Content -Path (Join-Path $resDir "verifier-query-post.txt") -Value ("=== verifier /query (post-test, loaded) ===`r`n$vqPost") -Encoding UTF8
        $postParsed = Parse-VerifierQuery $vqPost
        Write-RigLog ("Parsed verifier post: flags=$($postParsed.flags_hex) listed=$($postParsed.driver_listed) load=$($postParsed.load_count) unload=$($postParsed.unload_count) summary_nonzero=$($postParsed.summary_nonzero)")
        End-Step "stage3_verifier_query_post"

        Begin-Step "stage3_remove_under_verifier"
        $remRes = Invoke-Native $testExe @("--remove", "--driver", "pl_vhid")
        $remOut = $remRes.Output
        $remExit = $remRes.ExitCode
        Set-Content -Path (Join-Path $resDir "remove-under-dv.json") -Value $remOut.Trim() -Encoding UTF8
        Write-RigLog "hosted_driver_load --remove exit=$remExit out=$($remOut.Trim())"
        End-Step "stage3_remove_under_verifier"

        Begin-Step "stage3_verifier_query_unloaded"
        Start-Sleep -Seconds 3
        $vqUnloaded = (Invoke-Native "verifier.exe" @("/query")).Output
        Set-Content -Path (Join-Path $resDir "verifier-query-unloaded.txt") -Value ("=== verifier /query (post-remove) ===`r`n$vqUnloaded") -Encoding UTF8
        $unloadedParsed = Parse-VerifierQuery $vqUnloaded
        Write-RigLog ("Parsed verifier unloaded: listed=$($unloadedParsed.driver_listed) load=$($unloadedParsed.load_count) unload=$($unloadedParsed.unload_count)")
        End-Step "stage3_verifier_query_unloaded"

        Begin-Step "stage3_cleanup_package_verifier_cert"
        if (Test-Path $oemInfsFile) {
            foreach ($oem in (Get-Content $oemInfsFile)) {
                $oemTrim = $oem.Trim()
                if ($oemTrim) {
                    $delRes = Invoke-Native "pnputil.exe" @("/delete-driver", $oemTrim, "/uninstall", "/force")
                    Write-RigLog "pnputil /delete-driver $oemTrim exit=$($delRes.ExitCode)"
                }
            }
        }
        $verResetRes = Invoke-Native "verifier.exe" @("/reset")
        Write-RigLog "verifier /reset exit=$($verResetRes.ExitCode) out=$($verResetRes.Output.Trim())"
        if (Test-Path $certThumbFile) {
            $thumb = (Get-Content -Raw $certThumbFile).Trim()
            if ($thumb) {
                $null = Invoke-Native "certutil.exe" @("-delstore", "Root", $thumb)
                $null = Invoke-Native "certutil.exe" @("-delstore", "TrustedPublisher", $thumb)
                $null = Invoke-Native "certutil.exe" @("-enterprise", "-delstore", "Root", $thumb)
                $null = Invoke-Native "certutil.exe" @("-enterprise", "-delstore", "TrustedPublisher", $thumb)
                Remove-Item "Cert:\LocalMachine\Root\$thumb" -Force -ErrorAction SilentlyContinue
                Remove-Item "Cert:\LocalMachine\TrustedPublisher\$thumb" -Force -ErrorAction SilentlyContinue
            }
        }
        if (Test-Path "C:\pl_drivers") { Remove-Item -Recurse -Force "C:\pl_drivers" -ErrorAction SilentlyContinue }
        if (Test-Path "C:\pl_tools") { Remove-Item -Recurse -Force "C:\pl_tools" -ErrorAction SilentlyContinue }
        End-Step "stage3_cleanup_package_verifier_cert"

        Begin-Step "stage3_check_bugchecks_and_summarize"
        $minidumps = @(Get-ChildItem -Path (Join-Path $env:SystemRoot "Minidump") -Filter "*.dmp" -ErrorAction SilentlyContinue)
        $bugcheckEvents = @()
        try {
            $sysEv = Get-WinEvent -LogName System -MaxEvents 120 -ErrorAction SilentlyContinue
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
        $testObj = $null
        $remObj = $null
        try { $installObj = (Get-Content -Raw (Join-Path $resDir "install-pl_vhid.json")) | ConvertFrom-Json } catch {}
        try { $testObj = $testOut.Trim() | ConvertFrom-Json } catch {}
        try { $remObj = $remOut.Trim() | ConvertFrom-Json } catch {}

        $testUnderDvOk = ($testExit -eq 0) -and $testObj -and ($testObj.ok -eq $true)
        $removeUnderDvOk = ($remExit -eq 0) -and $remObj -and ($remObj.ok -eq $true)
        $verifierDriverLoaded = $postParsed.driver_listed -and ($postParsed.load_count -ge 1)

        $overallPass = (-not $bugcheckDetected) -and $testSigningOn -and $verifierDriverLoaded -and $postParsed.flags_nonzero -and $postParsed.summary_nonzero -and $testUnderDvOk -and $removeUnderDvOk

        $summary = [PSCustomObject]@{
            status                  = if ($overallPass) { "pass" } else { "fail" }
            driver                  = "pl_vhid"
            os_caption              = $os.Caption
            os_build                = $os.BuildNumber
            system_start_opts       = $startOpts
            testsigning_enabled     = $testSigningOn
            verifier_flags_hex      = $postParsed.flags_hex
            verifier_flags_nonzero  = $postParsed.flags_nonzero
            verifier_driver_listed  = $postParsed.driver_listed
            verifier_driver_loaded  = $verifierDriverLoaded
            load_count              = $postParsed.load_count
            unload_count_post       = $postParsed.unload_count
            unload_count_after_rem  = $unloadedParsed.unload_count
            summary_nonzero         = $postParsed.summary_nonzero
            verifier_counters       = $postParsed.counters
            test_under_dv_ok        = $testUnderDvOk
            remove_under_dv_ok      = $removeUnderDvOk
            bugcheck_detected       = $bugcheckDetected
            minidump_count          = $minidumps.Count
            bugcheck_events         = $bugcheckEvents
            install_result          = $installObj
            test_result             = $testObj
            remove_result           = $remObj
            error                   = ""
        }
        $summary | ConvertTo-Json -Depth 8 | Set-Content -Path (Join-Path $resDir "guest-summary.json") -Encoding UTF8
        Collect-GuestDiagnostics $resDir
        Remove-NextRun
        End-Step "stage3_check_bugchecks_and_summarize status=$($summary.status)"
        Write-RigLog "PL_GUEST_RIG_COMPLETE status=$($summary.status) bugcheck=$bugcheckDetected verifier_loaded=$verifierDriverLoaded flags=$($postParsed.flags_hex)"
        Flush-PlioVolume
        shutdown.exe /s /t 0
        Start-Sleep -Seconds 60
        exit 0
    }
    else {
        throw "Unexpected stage $stage"
    }
}
catch {
    $errMsg = $_.Exception.Message
    $errLine = $_.InvocationInfo.ScriptLineNumber
    $errStmt = ($_.InvocationInfo.Line -replace '\r?\n', ' ').Trim()
    $errStack = ($_.ScriptStackTrace -replace '\r?\n', ' | ')
    Write-RigLog "PL_GUEST_RIG_ERROR stage=${stage} line=${errLine}: $errMsg | stmt=[$errStmt] | stack=[$errStack]"
    Collect-GuestDiagnostics $resDir
    Remove-NextRun
    $minidumps = @(Get-ChildItem -Path (Join-Path $env:SystemRoot "Minidump") -Filter "*.dmp" -ErrorAction SilentlyContinue)
    if ($resDir) {
        $summary = [PSCustomObject]@{
            status                 = "fail"
            driver                 = "pl_vhid"
            failed_stage           = $stage
            os_caption             = if ($os) { $os.Caption } else { "" }
            os_build               = if ($os) { $os.BuildNumber } else { "" }
            system_start_opts      = $startOpts
            testsigning_enabled    = $testSigningOn
            verifier_driver_loaded = $false
            verifier_flags_nonzero = $false
            bugcheck_detected      = ($minidumps.Count -gt 0)
            minidump_count         = $minidumps.Count
            error                  = $errMsg
            error_line             = $errLine
            error_statement        = $errStmt
            error_stack            = $errStack
        }
        $summary | ConvertTo-Json -Depth 6 | Set-Content -Path (Join-Path $resDir "guest-summary.json") -Encoding UTF8
        Flush-PlioVolume
    }
    shutdown.exe /s /t 0
    Start-Sleep -Seconds 60
    exit 1
}
