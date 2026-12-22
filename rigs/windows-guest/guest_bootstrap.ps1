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
$script:driverName = "pl_vhid"
$script:sysFile = "pl_vhid.sys"
$script:isUmdf = $false
$script:cdbUsed = $false
$script:cdbStaged = $false
$script:cdbVersion = ""
$script:runMeta = [PSCustomObject]@{ run_id = "unset"; lab_commit = "unset"; sdk_commit = "unset"; rig = "guest"; force_bugcheck = $false }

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

function Invoke-HarnessBounded([string]$Exe, [string[]]$ArgList, [int]$TimeoutSec = 120) {
    $tracePath = Join-Path $resDir "harness-trace.txt"
    $stdOutFile = Join-Path $resDir "harness-stdout.tmp"
    $stdErrFile = Join-Path $resDir "harness-stderr.tmp"
    foreach ($tf in @($stdOutFile, $stdErrFile)) {
        if (Test-Path $tf) { Remove-Item -Force $tf -ErrorAction SilentlyContinue }
    }
    $fullArgs = @($ArgList) + @("--trace-file", $tracePath)
    $argStr = ($fullArgs | ForEach-Object { '"' + ($_ -replace '"', '\"') + '"' }) -join ' '
    $seenCount = if (Test-Path $tracePath) { @(Get-Content -Path $tracePath -ErrorAction SilentlyContinue).Count } else { 0 }
    $p = Start-Process -FilePath $Exe -ArgumentList $argStr -NoNewWindow -PassThru -RedirectStandardOutput $stdOutFile -RedirectStandardError $stdErrFile
    [void]$p.Handle
    $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSec)
    while (-not $p.WaitForExit(1000)) {
        if (Test-Path $tracePath) {
            $lines = @(Get-Content -Path $tracePath -ErrorAction SilentlyContinue)
            while ($seenCount -lt $lines.Count) {
                Write-RigLog ("HARNESS_TRACE " + $lines[$seenCount])
                $seenCount++
            }
        }
        if ([DateTime]::UtcNow -ge $deadline) {
            if (Test-Path $tracePath) {
                $lines = @(Get-Content -Path $tracePath -ErrorAction SilentlyContinue)
                while ($seenCount -lt $lines.Count) {
                    Write-RigLog ("HARNESS_TRACE " + $lines[$seenCount])
                    $seenCount++
                }
            }
            Write-RigLog "HARNESS_TIMEOUT after ${TimeoutSec}s; attempting Stop-Process..."
            try { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } catch {}
            throw "hosted_driver_load timed out after ${TimeoutSec}s"
        }
    }
    $p.WaitForExit()
    if (Test-Path $tracePath) {
        $lines = @(Get-Content -Path $tracePath -ErrorAction SilentlyContinue)
        while ($seenCount -lt $lines.Count) {
            Write-RigLog ("HARNESS_TRACE " + $lines[$seenCount])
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

    New-Item -Path $regBase -Force -ErrorAction SilentlyContinue | Out-Null
    New-Item -Path $regCerts -Force -ErrorAction SilentlyContinue | Out-Null

    $cuRes = Invoke-Native "certutil.exe" @("-addstore", "-f", $StoreName, $CerPath)
    $cuMsg = "certutil -addstore -f ${StoreName}: exit=$($cuRes.ExitCode) out=$($cuRes.Output.Trim() -replace '\r?\n', ' ')"
    Write-RigLog $cuMsg
    $attempts.Add($cuMsg)

    $verified = (Test-Path "Cert:\LocalMachine\$StoreName\$ExpectedThumb") -or
        ((Invoke-Native "certutil.exe" @("-verifystore", $StoreName, $ExpectedThumb)).ExitCode -eq 0)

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
        # Note: certutil -user -addstore -f Root pops a modal Security Warning GUI dialog in an
        # interactive desktop session (hanging headless CI run 50377919403). Use Import-Certificate
        # for CurrentUser\Root (which succeeds silently) and keep certutil only for LocalMachine stores.
        Import-Certificate -FilePath $CerPath -CertStoreLocation "Cert:\CurrentUser\Root" | Out-Null
        Write-RigLog "Import-Certificate CurrentUser\Root: succeeded"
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

function Get-GuestBugcheckInfo {
    $minidumps = @(Get-ChildItem -Path (Join-Path $env:SystemRoot "Minidump") -Filter "*.dmp" -ErrorAction SilentlyContinue)
    $bugcheckEvents = @()
    try {
        $sysEv = Get-WinEvent -LogName System -MaxEvents 150 -ErrorAction SilentlyContinue
        foreach ($ev in $sysEv) {
            if ($ev.Id -eq 1001 -and $ev.Message -match '(?i)bugcheck|reboot from a bugcheck') {
                $bugcheckEvents += ("{0:o} Id={1} {2}: {3}" -f $ev.TimeCreated, $ev.Id, $ev.ProviderName, ($ev.Message -replace '\r?\n', ' '))
            } elseif ($ev.Id -eq 41 -and $ev.ProviderName -eq 'Microsoft-Windows-Kernel-Power') {
                $bcDetail = ""
                if ($ev.Properties -and $ev.Properties.Count -ge 5) {
                    $codeVal = [uint64]$ev.Properties[0].Value
                    if ($codeVal -ne 0) {
                        $p1 = [uint64]$ev.Properties[1].Value
                        $p2 = [uint64]$ev.Properties[2].Value
                        $p3 = [uint64]$ev.Properties[3].Value
                        $p4 = [uint64]$ev.Properties[4].Value
                        $bcDetail = ("BugcheckCode=0x{0:X} P1=0x{1:X} P2=0x{2:X} P3=0x{3:X} P4=0x{4:X}" -f $codeVal, $p1, $p2, $p3, $p4)
                    }
                } elseif ($ev.Message -match '(?i)BugcheckCode\s*[1-9]') {
                    $bcDetail = ($ev.Message -replace '\r?\n', ' ')
                }
                if ($bcDetail) {
                    $bugcheckEvents += ("{0:o} Id={1} {2}: {3} | {4}" -f $ev.TimeCreated, $ev.Id, $ev.ProviderName, $bcDetail, ($ev.Message -replace '\r?\n', ' '))
                }
            }
        }
    } catch {}
    return [PSCustomObject]@{
        minidumps         = $minidumps
        bugcheck_events   = $bugcheckEvents
        bugcheck_detected = ($minidumps.Count -gt 0) -or ($bugcheckEvents.Count -gt 0)
    }
}


function Invoke-DumpTextAnalysis([object[]]$Dumps, [object[]]$BugcheckEvents, [string]$OutDir, [string]$Tag) {
    # Project policy: never copy or upload *.dmp files; analyze inside the guest and emit text only.
    $reportLines = New-Object System.Collections.Generic.List[string]
    $reportLines.Add("=== PeripheralLink In-Guest Crash Dump Text Analysis ($Tag) ===")
    $reportLines.Add("UTC: " + [DateTime]::UtcNow.ToString("o"))
    $reportLines.Add("Driver: $($script:driverName) (isUmdf=$($script:isUmdf))")
    $reportLines.Add("DumpCount: $($Dumps.Count)")
    $reportLines.Add("")
    if ($BugcheckEvents -and $BugcheckEvents.Count -gt 0) {
        $reportLines.Add("=== Windows System BugCheck / Kernel-Power Events ===")
        foreach ($ev in $BugcheckEvents) { $reportLines.Add($ev) }
        $reportLines.Add("")
    }

    $cdbExe = $null
    foreach ($cand in @(
        "C:\pl_tools\dbg\cdb.exe",
        "C:\pl_tools\cdb.exe",
        (Join-Path $env:SystemRoot "System32\cdb.exe"),
        "${env:ProgramFiles(x86)}\Windows Kits\10\Debuggers\x64\cdb.exe",
        "${env:ProgramFiles}\Windows Kits\10\Debuggers\x64\cdb.exe"
    )) {
        if (Test-Path $cand) { $cdbExe = $cand; break }
    }
    if (-not $cdbExe) {
        $cmd = Get-Command cdb.exe -ErrorAction SilentlyContinue
        if ($cmd) { $cdbExe = $cmd.Source }
    }
    if (-not $cdbExe) {
        $reportLines.Add("Debugger note: cdb.exe is not installed in the air-gapped guest image (Microsoft debugger binaries are not uploaded into CI artifacts). Header metadata and Windows event log records are emitted below instead.")
        $reportLines.Add("")
    }

    foreach ($d in $Dumps) {
        if (-not (Test-Path $d.FullName)) { continue }
        $sha = ""
        try { $sha = (Get-FileHash -Path $d.FullName -Algorithm SHA256).Hash } catch {}
        $reportLines.Add("--- Dump: $($d.Name) | Bytes: $($d.Length) | LastWriteUtc: $($d.LastWriteTimeUtc.ToString('o')) | SHA256: $sha ---")
        Write-RigLog "PL_DUMP_ANALYZE name=$($d.Name) bytes=$($d.Length) sha256=$sha (text-only; dump will not be copied)"

        # Read first 128 bytes for basic PAGEDU64 / PAGEDUMP / MDMP signature & bugcheck header words
        try {
            $fs = [System.IO.File]::OpenRead($d.FullName)
            try {
                $hdr = New-Object byte[] 128
                $got = $fs.Read($hdr, 0, $hdr.Length)
                $magic = [System.Text.Encoding]::ASCII.GetString($hdr, 0, [Math]::Min(8, $got)) -replace '[^\x20-\x7E]', '.'
                $reportLines.Add("HeaderMagic(8B): '$magic' (read $got bytes)")
                if ($got -ge 96 -and ($magic -eq "PAGEDU64")) {
                    $major = [BitConverter]::ToUInt32($hdr, 8)
                    $minor = [BitConverter]::ToUInt32($hdr, 12)
                    $bcCode = [BitConverter]::ToUInt32($hdr, 56)
                    $p1 = [BitConverter]::ToUInt64($hdr, 64)
                    $p2 = [BitConverter]::ToUInt64($hdr, 72)
                    $p3 = [BitConverter]::ToUInt64($hdr, 80)
                    $p4 = [BitConverter]::ToUInt64($hdr, 88)
                    $reportLines.Add(("PAGEDU64 Major={0} Minor={1} BugCheck=0x{2:X8} P1=0x{3:X16} P2=0x{4:X16} P3=0x{5:X16} P4=0x{6:X16}" -f $major, $minor, $bcCode, $p1, $p2, $p3, $p4))
                }
            } finally {
                $fs.Close()
            }
        } catch {
            $reportLines.Add("HeaderReadError: $($_.Exception.Message)")
        }

        if ($cdbExe) {
            try {
                Write-RigLog "PL_CDB_INVOKED path=$cdbExe dump=$($d.FullName)"
                $cdbRes = Invoke-Native $cdbExe @("-z", $d.FullName, "-c", ".lastevent;k;!analyze -v;q")
                $script:cdbUsed = $true
                $reportLines.Add("cdb.exe path=$cdbExe exit=$($cdbRes.ExitCode):")
                $reportLines.Add($cdbRes.Output)
                Write-RigLog "PL_CDB_DONE exit=$($cdbRes.ExitCode) out_chars=$($cdbRes.Output.Length)"
            } catch {
                $reportLines.Add("cdb.exe invocation error: $($_.Exception.Message)")
                Write-RigLog "PL_CDB_ERROR $($_.Exception.Message)"
            }
        }

        # Delete the raw dump from the guest after text extraction so it cannot linger.
        Remove-Item -Path $d.FullName -Force -ErrorAction SilentlyContinue
        $reportLines.Add("Raw dump removed from guest after text extraction: $(-not (Test-Path $d.FullName))")
        $reportLines.Add("")
    }

    if ($OutDir) {
        $outFile = Join-Path $OutDir ("crash-dump-analysis-{0}.txt" -f $Tag)
        Set-Content -Path $outFile -Value ($reportLines -join "`r`n") -Encoding UTF8
    }
}

function Flush-PlioVolume {
    try {
        Get-Volume -FileSystemLabel "PLIO" -ErrorAction SilentlyContinue | Write-VolumeCache -ErrorAction SilentlyContinue
    } catch {
    }
    Start-Sleep -Seconds 3
}

function Parse-VerifierQuery([string]$text, [string]$sysName) {
    $flagsHex = "0x00000000"
    if ($text -match 'Verifier Flags:\s*(0x[0-9a-fA-F]+)') {
        $flagsHex = $Matches[1]
    }
    $driverListed = $false
    $loadCount = 0
    $unloadCount = 0
    $escSys = [regex]::Escape($sysName)
    if ($text -match "MODULE:\s*${escSys}\s*\(load:\s*(\d+)\s*/\s*unload:\s*(\d+)\)") {
        $driverListed = $true
        $loadCount = [int]$Matches[1]
        $unloadCount = [int]$Matches[2]
    } elseif ($text -match "MODULE:\s*${escSys}") {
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
    $targetDrvFile = Join-Path $ioRoot "scripts\target_driver.txt"
    if (Test-Path $targetDrvFile) {
        $candDrv = (Get-Content -Raw $targetDrvFile).Trim()
        if ($candDrv -in @("pl_vhid", "pl_vnet", "pl_vusb", "pl_vserial")) {
            $script:driverName = $candDrv
        } elseif ($candDrv) {
            throw "Unsupported target_driver.txt value: $candDrv"
        }
    }
    $script:isUmdf = ($script:driverName -eq "pl_vserial")
    $script:sysFile = if ($script:isUmdf) { "$($script:driverName).dll" } else { "$($script:driverName).sys" }
    $metaFile = Join-Path $ioRoot "scripts\run_meta.json"
    if (Test-Path $metaFile) {
        try {
            $script:runMeta = (Get-Content -Raw $metaFile) | ConvertFrom-Json
            Write-RigLog "Loaded run_meta.json: run_id=$($script:runMeta.run_id) sdk=$($script:runMeta.sdk_commit) force_bugcheck=$($script:runMeta.force_bugcheck)"
        } catch {
            Write-RigLog "WARN: failed to parse run_meta.json: $($_.Exception.Message)"
        }
    }
    if (Test-Path "C:\pl_tools\dbg\cdb.exe") {
        $script:cdbStaged = $true
        $script:cdbVersion = "$((Get-Item 'C:\pl_tools\dbg\cdb.exe').VersionInfo.FileVersion)"
    }
    End-Step "locate_plio ioRoot=$ioRoot driver=$($script:driverName)"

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
        if ($script:runMeta.force_bugcheck -eq $true) {
            Set-ItemProperty -Path $ccKey -Name NMICrashDump -Value 1 -Type DWord
            foreach ($kbdKey in @(
                "HKLM:\SYSTEM\CurrentControlSet\Services\i8042prt\Parameters",
                "HKLM:\SYSTEM\CurrentControlSet\Services\kbdhid\Parameters"
            )) {
                New-Item -Path $kbdKey -Force | Out-Null
                Set-ItemProperty -Path $kbdKey -Name CrashOnCtrlScroll -Value 1 -Type DWord
            }
            Write-RigLog "Enabled NMICrashDump=1 and CrashOnCtrlScroll=1 for forced-bugcheck self-test"
        }
        End-Step "stage1_crashcontrol"

        Begin-Step "stage1_check_inbox_drivers"
        $requiredMap = @{
            "pl_vhid"    = @("vhf.sys", "Wdf01000.sys")
            "pl_vnet"    = @("NetAdapterCx.sys", "Wdf01000.sys")
            "pl_vusb"    = @("udecx.sys", "Wdf01000.sys")
            "pl_vserial" = @()
        }
        $reqSet = $requiredMap[$script:driverName]
        $missingRequired = New-Object System.Collections.Generic.List[string]
        foreach ($sysName in @("vhf.sys", "udecx.sys", "NetAdapterCx.sys", "Wdf01000.sys")) {
            $p = Join-Path $env:SystemRoot "System32\drivers\$sysName"
            $exists = Test-Path $p
            $ver = ""
            if ($exists) {
                try { $ver = (Get-Item $p).VersionInfo.ProductVersion } catch {}
            }
            Write-RigLog "Driver framework check $sysName exists=$exists ver=[$ver]"
            if (-not $exists -and ($sysName -in $reqSet)) {
                $missingRequired.Add($p)
            }
        }
        if ($script:isUmdf) {
            $wudfxA = Join-Path $env:SystemRoot "System32\WUDFx02000.dll"
            $wudfxB = Join-Path $env:SystemRoot "System32\drivers\UMDF\WUDFx02000.dll"
            $hasWudfx = (Test-Path $wudfxA) -or (Test-Path $wudfxB)
            Write-RigLog "Driver framework check WUDFx02000.dll exists=$hasWudfx ($wudfxA / $wudfxB)"
            if (-not $hasWudfx) { $missingRequired.Add($wudfxA) }
        }
        if ($missingRequired.Count -gt 0) {
            throw "Required in-box driver missing for $($script:driverName): $($missingRequired -join ', ')"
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
        foreach ($optName in @("pl-cli.exe", "test_windows_winusb_v4.exe", "test_pl_vserial_modem_sdk.exe", "test_winusb_live_planted_v4.exe", "test_pl_vnet_udp_sdk.exe")) {
            $optSrc = Join-Path $ioRoot "tools\$optName"
            if (Test-Path $optSrc) {
                Copy-Item -Path $optSrc -Destination (Join-Path $toolDstRoot $optName) -Force
                Write-RigLog "Staged optional guest tool: $optName"
            }
        }
        $dbgSrc = Join-Path $ioRoot "tools\dbg"
        if (Test-Path (Join-Path $dbgSrc "cdb.exe")) {
            $dbgDst = Join-Path $toolDstRoot "dbg"
            Copy-Item -Path $dbgSrc -Destination $dbgDst -Recurse -Force
            foreach ($dbgBin in @("cdb.exe", "dbgeng.dll")) {
                $bp = Join-Path $dbgDst $dbgBin
                if (Test-Path $bp) {
                    $sig = Get-AuthenticodeSignature -FilePath $bp
                    $subj = if ($sig.SignerCertificate) { $sig.SignerCertificate.Subject } else { "" }
                    Write-RigLog "Debugger Authenticode check $dbgBin Status=$($sig.Status) Msg=[$($sig.StatusMessage)] Subject=[$subj]"
                    if ($subj -notlike "*Microsoft*" -or ($sig.Status -ne [System.Management.Automation.SignatureStatus]::Valid -and $sig.Status -ne [System.Management.Automation.SignatureStatus]::UnknownError)) {
                        throw "Debugger binary $dbgBin failed Microsoft signature check: Status=$($sig.Status) Subject=[$subj]"
                    }
                    # Note: in an air-gapped guest without CRL network access, Windows SDK timestamped certs
                    # are verified by osslsigncode against pinned Microsoft Root CAs on the host before staging;
                    # here we also confirm Microsoft signer subject and Valid status (or Valid/NoRevocation in air-gap).
                }
            }
            $cdbVer = (Get-Item (Join-Path $dbgDst "cdb.exe")).VersionInfo.FileVersion
            $script:cdbStaged = $true
            $script:cdbVersion = "$cdbVer"
            Write-RigLog "PL_CDB_STAGED_VERIFIED path=$dbgDst\cdb.exe version=$cdbVer"
        }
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

            $dDir = Join-Path $drvDstRoot $script:driverName
            $sysPath = Join-Path $dDir $script:sysFile
            $catPath = Join-Path $dDir "$($script:driverName).cat"
            $signTargets = @($sysPath, $catPath)
            $otherCat = Join-Path $drvDstRoot "pl_other_winusb\pl_other_winusb.cat"
            if (Test-Path $otherCat) { $signTargets += $otherCat }
            foreach ($t in $signTargets) {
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
        $dDir = Join-Path $drvDstRoot $script:driverName
        $infCheck = Join-Path $dDir "$($script:driverName).inf"
        $sysPath = Join-Path $dDir $script:sysFile
        $catPath = Join-Path $dDir "$($script:driverName).cat"
        foreach ($reqFile in @($testExe, $infCheck, $sysPath, $catPath)) {
            if (-not (Test-Path $reqFile)) {
                throw "Missing staged file in Stage 2: $reqFile"
            }
        }
        $verifyTargets = @($sysPath, $catPath)
        $otherCatVerify = Join-Path $drvDstRoot "pl_other_winusb\pl_other_winusb.cat"
        if (Test-Path $otherCatVerify) { $verifyTargets += $otherCatVerify }
        foreach ($t in $verifyTargets) {
            $checkSig = Get-AuthenticodeSignature -FilePath $t
            $sigThumb = if ($checkSig.SignerCertificate) { $checkSig.SignerCertificate.Thumbprint } else { "" }
            Write-RigLog "Stage 2 signature check $t Status=$($checkSig.Status) Thumbprint=$sigThumb Message=$($checkSig.StatusMessage)"
            if ($checkSig.Status -ne [System.Management.Automation.SignatureStatus]::Valid) {
                throw "Stage 2 signature validation failed on ${t}: Status=$($checkSig.Status) Msg=$($checkSig.StatusMessage)"
            }
        }
        End-Step "stage2_verify_staged_binaries"

        Begin-Step "stage2_framework_verifier_reg"
        $wdfRegPath = if ($script:isUmdf) {
            "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\WUDF\Services\$($script:driverName)\Parameters\Wdf"
        } else {
            "HKLM:\SYSTEM\CurrentControlSet\Services\$($script:driverName)\Parameters\Wdf"
        }
        New-Item -Path $wdfRegPath -Force | Out-Null
        Set-ItemProperty -Path $wdfRegPath -Name "VerifierOn" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "VerboseOn" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "VerifyDownLevel" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "DbgBreakOnError" -Value 0 -Type DWord -Force
        if (-not $script:isUmdf) {
            Set-ItemProperty -Path $wdfRegPath -Name "EnhancedVerifierOptions" -Value 1 -Type DWord -Force
        }
        Write-RigLog "Configured WDF Framework Verifier at $wdfRegPath (isUmdf=$($script:isUmdf))"
        End-Step "stage2_framework_verifier_reg"

        Begin-Step "stage2_pnputil_add_driver"
        $infPath = Join-Path $drvDstRoot "$($script:driverName)\$($script:driverName).inf"
        $pnpRes = Invoke-Native "pnputil.exe" @("/add-driver", $infPath, "/install")
        $pnpOut = $pnpRes.Output
        $pnpExit = $pnpRes.ExitCode
        Write-RigLog "pnputil $($script:driverName) exit=$pnpExit out=$($pnpOut.Trim())"
        if ($pnpExit -ne 0 -and $pnpExit -ne 3010) {
            throw "pnputil /add-driver failed for $($script:driverName) (exit=$pnpExit): $pnpOut"
        }
        if ($pnpOut -match '(oem\d+\.inf)') {
            Set-Content -Path $oemInfsFile -Value $Matches[1] -Encoding ASCII
        }
        End-Step "stage2_pnputil_add_driver"

        Begin-Step "stage2_install_and_test_driver"
        $installRes = Invoke-HarnessBounded $testExe @("--install-and-test", "--driver", $script:driverName, "--inf", $infPath) 120
        $installOut = $installRes.Output
        $installExit = $installRes.ExitCode
        Set-Content -Path (Join-Path $resDir "install-$($script:driverName).json") -Value $installOut.Trim() -Encoding UTF8
        Write-RigLog "hosted_driver_load --install-and-test exit=$installExit out=$($installOut.Trim())"
        if ($installExit -ne 0) {
            throw "hosted_driver_load --install-and-test failed (exit=$installExit): $installOut"
        }
        $instObj = $installOut.Trim() | ConvertFrom-Json
        if (-not ($instObj.started -and $instObj.hello_ok -and $instObj.extra_ok -and ($instObj.problem_number -eq 0))) {
            throw "Stage 2 $($script:driverName) install/test JSON gate failed: $installOut"
        }
        End-Step "stage2_install_and_test_driver"

        Begin-Step "stage2_enable_persistent_verifier"
        if ($script:isUmdf) {
            # Re-apply UMDF WDF Framework Verifier keys after pnputil/install (UMDF service creation can clear them)
            # so Stage 3 boots WUDFHost with VerifierOn=1 active from driver start. Kernel Driver Verifier does not apply to UMDF DLLs.
            New-Item -Path $wdfRegPath -Force | Out-Null
            Set-ItemProperty -Path $wdfRegPath -Name "VerifierOn" -Value 1 -Type DWord -Force
            Set-ItemProperty -Path $wdfRegPath -Name "VerboseOn" -Value 1 -Type DWord -Force
            Set-ItemProperty -Path $wdfRegPath -Name "VerifyDownLevel" -Value 1 -Type DWord -Force
            Set-ItemProperty -Path $wdfRegPath -Name "DbgBreakOnError" -Value 0 -Type DWord -Force
            Write-RigLog "UMDF driver: skipped kernel verifier.exe; re-applied WUDF Framework Verifier at $wdfRegPath prior to Stage 3 reboot"
            Set-Content -Path (Join-Path $resDir "verifier-settings-stage2.txt") -Value "UMDF user-mode driver ($($script:sysFile)): kernel Driver Verifier not applicable; UMDF Framework Verifier configured at $wdfRegPath" -Encoding UTF8
        } else {
            $verRes = Invoke-Native "verifier.exe" @("/standard", "/driver", $script:sysFile)
            $verOut = $verRes.Output
            $verExit = $verRes.ExitCode
            Write-RigLog "verifier /standard /driver $($script:sysFile) exit=$verExit out=$($verOut.Trim())"
            if ($verExit -ne 0 -and $verExit -ne 2) {
                throw "verifier.exe /standard failed (exit=$verExit): $verOut"
            }
            $vqsPreRes = Invoke-Native "verifier.exe" @("/querysettings")
            $vqsPre = $vqsPreRes.Output
            Set-Content -Path (Join-Path $resDir "verifier-settings-stage2.txt") -Value $vqsPre -Encoding UTF8
            if ($vqsPre -notmatch [regex]::Escape($script:sysFile)) {
                throw "verifier /querysettings does not list $($script:sysFile) after Stage 2 configuration"
            }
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

        Begin-Step "stage3_check_prior_bugcheck"
        $armedFlag = "C:\pl_force_bugcheck_armed.flag"
        if (Test-Path $armedFlag) {
            Write-RigLog "Detected prior forced-bugcheck armed flag; waiting up to 60s for savedump.exe / minidump..."
            for ($dw = 0; $dw -lt 60; $dw += 2) {
                $dmpsNow = @(Get-ChildItem -Path (Join-Path $env:SystemRoot "Minidump") -Filter "*.dmp" -ErrorAction SilentlyContinue)
                $sdRunning = @(Get-Process -Name "savedump" -ErrorAction SilentlyContinue)
                if ($dmpsNow.Count -gt 0 -and $sdRunning.Count -eq 0) {
                    Write-RigLog "Minidump ready after ${dw}s: count=$($dmpsNow.Count)"
                    break
                }
                Start-Sleep -Seconds 2
            }
        }
        $priorBc = Get-GuestBugcheckInfo
        if ($priorBc.bugcheck_detected) {
            foreach ($be in $priorBc.bugcheck_events) {
                Write-RigLog "PL_PRIOR_BUGCHECK $be"
            }
            if ($priorBc.minidumps.Count -gt 0 -or $priorBc.bugcheck_events.Count -gt 0) {
                Invoke-DumpTextAnalysis -Dumps $priorBc.minidumps -BugcheckEvents $priorBc.bugcheck_events -OutDir $resDir -Tag "stage3-prior"
            }
            Collect-GuestDiagnostics $resDir
            $priorSummary = [PSCustomObject]@{
                status                 = "fail"
                driver                 = $script:driverName
                failed_stage           = 3
                os_caption             = $os.Caption
                os_build               = $os.BuildNumber
                system_start_opts      = $startOpts
                testsigning_enabled    = $testSigningOn
                verifier_driver_loaded = $false
                verifier_flags_nonzero = $false
                bugcheck_detected      = $true
                minidump_count         = $priorBc.minidumps.Count
                cdb_used               = $script:cdbUsed
                force_bugcheck         = [bool]$script:runMeta.force_bugcheck
                bugcheck_events        = $priorBc.bugcheck_events
                error                  = "Guest bugchecked in Stage 3 before completion"
            }
            $priorSummary | ConvertTo-Json -Depth 6 | Set-Content -Path (Join-Path $resDir "guest-summary.json") -Encoding UTF8
            Remove-NextRun
            End-Step "stage3_check_prior_bugcheck bugcheck=True"
            Write-RigLog "PL_GUEST_RIG_COMPLETE status=fail bugcheck=True"
            Flush-PlioVolume
            shutdown.exe /s /t 0
            Start-Sleep -Seconds 60
            exit 1
        }
        End-Step "stage3_check_prior_bugcheck bugcheck=False"

        if ($script:runMeta.force_bugcheck -eq $true) {
            Begin-Step "stage3_force_bugcheck"
            if (-not (Test-Path "C:\pl_tools\dbg\cdb.exe")) {
                throw "force_bugcheck requested but C:\pl_tools\dbg\cdb.exe is missing"
            }
            if (Test-Path "C:\pl_force_bugcheck_armed.flag") {
                throw "Forced bugcheck was already armed on prior boot, but no bugcheck/minidump was detected after reboot"
            }
            Set-Content -Path "C:\pl_force_bugcheck_armed.flag" -Value "armed" -Encoding ASCII
            Write-VolumeCache -DriveLetter C -ErrorAction SilentlyContinue
            Write-RigLog "PL_FORCE_BUGCHECK_ARMED driver=$($script:driverName) cdb=C:\pl_tools\dbg\cdb.exe"
            Flush-PlioVolume
            for ($fb = 0; $fb -lt 90; $fb++) {
                Start-Sleep -Seconds 1
                if ($fb % 15 -eq 14) { Write-RigLog "PL_FORCE_BUGCHECK_WAITING sec=$($fb + 1)" }
            }
            throw "Forced bugcheck was not triggered within 90s after PL_FORCE_BUGCHECK_ARMED"
        }

        Begin-Step "stage3_wait_driver_running"
        $scState = ""
        $umdfInstId = ""
        $umdfRestartedForVerifier = $false
        if ($script:isUmdf) {
            for ($w = 0; $w -lt 60; $w++) {
                $dev = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
                    Where-Object { $_.InstanceId -like "*PERIPHERALLINK_VSERIAL*" } |
                    Select-Object -First 1
                if ($dev) {
                    $umdfInstId = $dev.InstanceId
                    $scState = "UMDF PnP InstanceId=$($dev.InstanceId) Status=$($dev.Status) Problem=$($dev.Problem)"
                    if ($dev.Status -eq "OK") { break }
                }
                Start-Sleep -Seconds 1
            }
            Write-RigLog "UMDF PnP wait $($script:driverName): $scState"
        } else {
            for ($w = 0; $w -lt 60; $w++) {
                $scOut = (Invoke-Native "sc.exe" @("query", $script:driverName)).Output
                $scState = ($scOut -replace '\r?\n', ' ')
                if ($scOut -match 'RUNNING') { break }
                Start-Sleep -Seconds 1
            }
            Write-RigLog "sc query $($script:driverName): $scState"
        }
        $wdfRegPath = if ($script:isUmdf) {
            "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\WUDF\Services\$($script:driverName)\Parameters\Wdf"
        } else {
            "HKLM:\SYSTEM\CurrentControlSet\Services\$($script:driverName)\Parameters\Wdf"
        }
        $wdfPropNames = @("VerifierOn", "VerboseOn", "VerifyDownLevel", "DbgBreakOnError", "EnhancedVerifierOptions")
        $wdfReadbackMap = [ordered]@{}
        $rbWdf = Get-ItemProperty -Path $wdfRegPath -ErrorAction SilentlyContinue
        foreach ($pn in $wdfPropNames) {
            if ($rbWdf -and ($rbWdf.PSObject.Properties.Name -contains $pn)) {
                $wdfReadbackMap[$pn] = $rbWdf.$pn
            }
        }
        $wdfReadbackOk = ($null -ne $rbWdf -and ($wdfReadbackMap.Count -gt 0) -and ($wdfReadbackMap["VerifierOn"] -eq 1))
        Write-RigLog ("WDF Verifier registry readback ({0}): {1} ok={2}" -f $wdfRegPath, ($wdfReadbackMap | ConvertTo-Json -Compress), $wdfReadbackOk)
        if ($script:isUmdf -and -not $wdfReadbackOk) {
            Write-RigLog "UMDF WDF Verifier readback was empty or != 1 before test; re-applying and restarting devnode $umdfInstId..."
            New-Item -Path $wdfRegPath -Force | Out-Null
            Set-ItemProperty -Path $wdfRegPath -Name "VerifierOn" -Value 1 -Type DWord -Force
            Set-ItemProperty -Path $wdfRegPath -Name "VerboseOn" -Value 1 -Type DWord -Force
            Set-ItemProperty -Path $wdfRegPath -Name "VerifyDownLevel" -Value 1 -Type DWord -Force
            Set-ItemProperty -Path $wdfRegPath -Name "DbgBreakOnError" -Value 0 -Type DWord -Force
            if ($umdfInstId) {
                $rstRes = Invoke-Native "pnputil.exe" @("/restart-device", $umdfInstId)
                Write-RigLog "pnputil /restart-device $umdfInstId exit=$($rstRes.ExitCode) out=$($rstRes.Output.Trim())"
                if ($rstRes.ExitCode -ne 0) {
                    Disable-PnpDevice -InstanceId $umdfInstId -Confirm:$false -ErrorAction SilentlyContinue | Out-Null
                    Start-Sleep -Seconds 1
                    Enable-PnpDevice -InstanceId $umdfInstId -Confirm:$false -ErrorAction SilentlyContinue | Out-Null
                }
                Start-Sleep -Seconds 3
            }
            $wdfReadbackMap = [ordered]@{}
            $rbWdf = Get-ItemProperty -Path $wdfRegPath -ErrorAction SilentlyContinue
            foreach ($pn in $wdfPropNames) {
                if ($rbWdf -and ($rbWdf.PSObject.Properties.Name -contains $pn)) {
                    $wdfReadbackMap[$pn] = $rbWdf.$pn
                }
            }
            $wdfReadbackOk = ($null -ne $rbWdf -and ($wdfReadbackMap.Count -gt 0) -and ($wdfReadbackMap["VerifierOn"] -eq 1))
            $umdfRestartedForVerifier = $true
            Write-RigLog ("WDF Verifier registry readback after UMDF restart ({0}): {1} ok={2}" -f $wdfRegPath, ($wdfReadbackMap | ConvertTo-Json -Compress), $wdfReadbackOk)
        }
        if ($script:isUmdf -and -not $wdfReadbackOk) {
            throw "UMDF WDF Framework Verifier readback failed before test (got $($wdfReadbackMap | ConvertTo-Json -Compress) at $wdfRegPath)"
        }
        End-Step "stage3_wait_driver_running"

        Begin-Step "stage3_verifier_query_pre"
        if ($script:isUmdf) {
            Set-Content -Path (Join-Path $resDir "verifier-query-pre.txt") -Value ("=== UMDF Framework Verifier pre-test readback ===`r`nPath: $wdfRegPath`r`n" + ($wdfReadbackMap | ConvertTo-Json)) -Encoding UTF8
        } else {
            $vqPre = (Invoke-Native "verifier.exe" @("/query")).Output
            $vqs = (Invoke-Native "verifier.exe" @("/querysettings")).Output
            Set-Content -Path (Join-Path $resDir "verifier-query-pre.txt") -Value ("=== verifier /querysettings ===`r`n$vqs`r`n=== verifier /query ===`r`n$vqPre") -Encoding UTF8
        }
        End-Step "stage3_verifier_query_pre"

        Begin-Step "stage3_test_under_verifier"
        $testArgs = @("--test-only", "--driver", $script:driverName)
        $winUsbJsonPath = Join-Path $resDir "winusb-v4-guest.json"
        $winUsbTestExe = "C:\pl_tools\test_windows_winusb_v4.exe"
        $winUsbV4Ok = $false
        $winUsbV4Detail = "not_applicable"
        $otherNativeLiveChecked = 0
        $liveOtherPlantedV4Rejected = $false
        if ($script:driverName -eq "pl_vusb") {
            $otherInf = "C:\pl_drivers\pl_other_winusb\pl_other_winusb.inf"
            $livePlantedExe = "C:\pl_tools\test_winusb_live_planted_v4.exe"
            if (-not (Test-Path $otherInf)) {
                throw "Missing non-pl_vusb WinUSB fixture INF at $otherInf"
            }
            $otherPnp = Invoke-Native "pnputil.exe" @("/add-driver", $otherInf)
            Write-RigLog "pnputil add pl_other_winusb exit=$($otherPnp.ExitCode) out=$($otherPnp.Output.Trim() -replace '\r?\n', ' | ')"
            if ($otherPnp.ExitCode -ne 0 -and $otherPnp.ExitCode -ne 3010) {
                throw "pnputil /add-driver failed for pl_other_winusb.inf (exit=$($otherPnp.ExitCode))"
            }
            if ($otherPnp.Output -match '(oem\d+\.inf)') {
                Add-Content -Path $oemInfsFile -Value $Matches[1] -Encoding ASCII
            }
            $bindRes = Invoke-Native $testExe @("--bind-winusb-compat", "USB\Class_03&SubClass_00&Prot_00", "--inf", $otherInf)
            Write-RigLog "BIND_OTHER_WINUSB exit=$($bindRes.ExitCode) out=$($bindRes.Output.Trim() -replace '\r?\n', ' | ')"
            if ($bindRes.ExitCode -ne 0) {
                throw "Failed to bind in-box winusb.sys to live non-pl_vusb USB tablet (exit=$($bindRes.ExitCode)): $($bindRes.Output.Trim())"
            }
            if (-not (Test-Path $livePlantedExe)) {
                throw "Missing $livePlantedExe for live non-pl_vusb planted-V4 check"
            }
            $cleanLiveRes = Invoke-Native $livePlantedExe @()
            Write-RigLog "LIVE_NON_VUSB_CLEAN exit=$($cleanLiveRes.ExitCode) out=$($cleanLiveRes.Output.Trim() -replace '\r?\n', ' | ')"
            if ($cleanLiveRes.ExitCode -ne 0 -or $cleanLiveRes.Output -notmatch 'LIVE_NON_VUSB_CLEAN_OK') {
                throw "Live non-pl_vusb clean label check failed (exit=$($cleanLiveRes.ExitCode)): $($cleanLiveRes.Output.Trim())"
            }
            $plantedLiveRes = Invoke-Native $livePlantedExe @("--plant-v4")
            Write-RigLog "LIVE_NON_VUSB_PLANTED_V4 exit=$($plantedLiveRes.ExitCode) out=$($plantedLiveRes.Output.Trim() -replace '\r?\n', ' | ')"
            if ($plantedLiveRes.ExitCode -eq 1 -and $plantedLiveRes.Output -match 'LIVE_NON_VUSB_PLANTED_V4_REJECTED') {
                $liveOtherPlantedV4Rejected = $true
            } else {
                throw "Live non-pl_vusb planted-V4 check did not fail with rc=1 and marker (exit=$($plantedLiveRes.ExitCode)): $($plantedLiveRes.Output.Trim())"
            }
        }
        if ($script:driverName -eq "pl_vusb" -and (Test-Path $winUsbTestExe)) {
            $testArgs += @(
                "--winusb-test", $winUsbTestExe,
                "--winusb-json", $winUsbJsonPath,
                "--winusb-run-id", "$($script:runMeta.run_id)",
                "--winusb-lab-commit", "$($script:runMeta.lab_commit)",
                "--winusb-sdk-commit", "$($script:runMeta.sdk_commit)",
                "--winusb-rig", "guest"
            )
            Write-RigLog "Enabling SDK WinUSB V4 test: $winUsbTestExe -> $winUsbJsonPath (run=$($script:runMeta.run_id) sdk=$($script:runMeta.sdk_commit))"
        } elseif ($script:driverName -eq "pl_vusb") {
            $winUsbV4Detail = "missing_test_exe"
            Write-RigLog "WARN: test_windows_winusb_v4.exe not staged at $winUsbTestExe"
        }
        $testRes = Invoke-HarnessBounded $testExe $testArgs 240
        $testOut = $testRes.Output
        $testExit = $testRes.ExitCode
        Set-Content -Path (Join-Path $resDir "test-under-dv.json") -Value $testOut.Trim() -Encoding UTF8
        Write-RigLog "hosted_driver_load --test-only exit=$testExit out=$($testOut.Trim())"
        $plVnetSdkUdpOk = $false
        $plVnetSdkUdpDetail = "not_applicable"
        if ($script:driverName -eq "pl_vnet") {
            $vnetAd = $null
            for ($vw = 0; $vw -lt 30 -and -not $vnetAd; $vw++) {
                $vnetAd = Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object { $_.MacAddress -eq "02-50-4C-00-00-01" } | Select-Object -First 1
                if (-not $vnetAd) { Start-Sleep -Milliseconds 500 }
            }
            if (-not $vnetAd) {
                throw "pl_vnet adapter (02-50-4C-00-00-01) not found after --test-only"
            }
            $vb = @(Get-NetAdapterBinding -Name $vnetAd.Name -ErrorAction SilentlyContinue | Where-Object { $_.Enabled })
            $bh = @($vb | Where-Object { $_.ComponentID -match '^(ms_bridge|ms_macbridge|vms_pp|ms_implat)$' })
            $ba = @(Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object { $_.InterfaceDescription -like '*MAC Bridge*' -or $_.InterfaceDescription -like '*Network Bridge*' })
            $fe = @(Get-NetIPInterface -InterfaceIndex $vnetAd.ifIndex -ErrorAction SilentlyContinue | Where-Object { $_.Forwarding -eq 'Enabled' })
            $dr = @(Get-NetRoute -InterfaceIndex $vnetAd.ifIndex -ErrorAction SilentlyContinue | Where-Object { $_.DestinationPrefix -eq "0.0.0.0/0" -or $_.DestinationPrefix -eq "::/0" })
            Write-RigLog ("pl_vnet isolation: name=$($vnetAd.Name) ifIndex=$($vnetAd.ifIndex) bindings=[$((@($vb.ComponentID)) -join ',')] bridgeHits=$($bh.Count) bridgeAdapters=$($ba.Count) fwdEnabled=$($fe.Count) defaultRoutes=$($dr.Count)")
            if ($bh.Count -gt 0 -or $ba.Count -gt 0 -or $fe.Count -gt 0 -or $dr.Count -gt 0) {
                throw "pl_vnet isolation FAILED in guest: bridgeHits=$($bh.Count) bridgeAdapters=$($ba.Count) fwdEnabled=$($fe.Count) defaultRoutes=$($dr.Count)"
            }

            $vnetUdpExe = "C:\pl_tools\test_pl_vnet_udp_sdk.exe"
            if (-not (Test-Path $vnetUdpExe)) { throw "missing $vnetUdpExe" }

            Begin-Step "stage3_vnet_sdk_udp_v3"
            $vnetOutFile = Join-Path $resDir "vnet-bridge-stdout.txt"
            $vnetErrFile = Join-Path $resDir "vnet-bridge-stderr.txt"
            $vnetStopFile = Join-Path $env:TEMP "pl_vnet_bridge_stop.flag"
            foreach ($vf in @($vnetOutFile, $vnetErrFile, $vnetStopFile)) {
                if (Test-Path $vf) { Remove-Item -Force $vf -ErrorAction SilentlyContinue }
            }
            $vnetBridgeProc = $null
            try {
                $statsBefore = Get-NetAdapterStatistics -Name $vnetAd.Name
                $vnetBridgeProc = Start-Process -FilePath $testExe -ArgumentList "--vnet-bridge --driver pl_vnet --duration-ms 30000 --stop-file `"$vnetStopFile`"" -NoNewWindow -PassThru -RedirectStandardOutput $vnetOutFile -RedirectStandardError $vnetErrFile
                [void]$vnetBridgeProc.Handle
                $bridgeIfIdx = ""
                for ($vi = 0; $vi -lt 150; $vi++) {
                    if (Test-Path $vnetOutFile) {
                        $vtxt = Get-Content -Raw $vnetOutFile -ErrorAction SilentlyContinue
                        if ($vtxt -match 'VNET_BRIDGE_READY IFINDEX=(\d+)') {
                            $bridgeIfIdx = $Matches[1]
                            break
                        }
                    }
                    if ($vnetBridgeProc.HasExited) { break }
                    Start-Sleep -Milliseconds 100
                }
                if (-not $bridgeIfIdx) {
                    $ve = if (Test-Path $vnetErrFile) { Get-Content -Raw $vnetErrFile -ErrorAction SilentlyContinue } else { "" }
                    throw "vnet-bridge did not become ready (stderr=$ve)"
                }
                Write-RigLog "vnet-bridge ready on ifIndex=$bridgeIfIdx"

                $udpRes = Invoke-Native $vnetUdpExe @("--ifindex", $bridgeIfIdx, "--guest-ip", "192.0.2.2", "--peer-ip", "192.0.2.1", "--peer-port", "19101")
                Write-RigLog "VNET_SDK_UDP_RC=$($udpRes.ExitCode) out=$($udpRes.Output.Trim() -replace '\r?\n', ' | ')"
                if ($udpRes.ExitCode -ne 0 -or $udpRes.Output -notmatch 'SDK_PL_VNET_UDP_V3_OK') {
                    throw "test_pl_vnet_udp_sdk failed (rc=$($udpRes.ExitCode)): $($udpRes.Output.Trim())"
                }

                Start-Sleep -Milliseconds 150
                $statsAfter = Get-NetAdapterStatistics -Name $vnetAd.Name
                $txPktDelta = [int64]$statsAfter.SentUnicastPackets - [int64]$statsBefore.SentUnicastPackets
                $rxPktDelta = [int64]$statsAfter.ReceivedUnicastPackets - [int64]$statsBefore.ReceivedUnicastPackets
                $txByteDelta = [int64]$statsAfter.SentBytes - [int64]$statsBefore.SentBytes
                $rxByteDelta = [int64]$statsAfter.ReceivedBytes - [int64]$statsBefore.ReceivedBytes
                if ($txPktDelta -le 0 -or $rxPktDelta -le 0 -or $txByteDelta -le 0 -or $rxByteDelta -le 0) {
                    throw "Expected positive Get-NetAdapterStatistics deltas on pl_vnet: txPkt=$txPktDelta rxPkt=$rxPktDelta txByte=$txByteDelta rxByte=$rxByteDelta"
                }
                Write-RigLog "VNET_ADAPTER_STATS_OK sent_pkts_delta=$txPktDelta recv_pkts_delta=$rxPktDelta sent_bytes_delta=$txByteDelta recv_bytes_delta=$rxByteDelta"

                Set-Content -Path $vnetStopFile -Value "stop" -Encoding ASCII
                if (-not $vnetBridgeProc.WaitForExit(5000)) {
                    try { Stop-Process -Id $vnetBridgeProc.Id -Force -ErrorAction SilentlyContinue } catch {}
                    try { $vnetBridgeProc.WaitForExit(3000) | Out-Null } catch {}
                }
                if (Test-Path $vnetOutFile) {
                    Write-RigLog ("VNET_BRIDGE_STDOUT: " + ((Get-Content -Raw $vnetOutFile) -replace '\r?\n', ' | '))
                }

                $vb2 = @(Get-NetAdapterBinding -Name $vnetAd.Name -ErrorAction SilentlyContinue | Where-Object { $_.Enabled })
                $bh2 = @($vb2 | Where-Object { $_.ComponentID -match '^(ms_bridge|ms_macbridge|vms_pp|ms_implat)$' })
                $ba2 = @(Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object { $_.InterfaceDescription -like '*MAC Bridge*' -or $_.InterfaceDescription -like '*Network Bridge*' })
                $fe2 = @(Get-NetIPInterface -InterfaceIndex $vnetAd.ifIndex -ErrorAction SilentlyContinue | Where-Object { $_.Forwarding -eq 'Enabled' })
                $dr2 = @(Get-NetRoute -InterfaceIndex $vnetAd.ifIndex -ErrorAction SilentlyContinue | Where-Object { $_.DestinationPrefix -eq "0.0.0.0/0" -or $_.DestinationPrefix -eq "::/0" })
                if ($bh2.Count -gt 0 -or $ba2.Count -gt 0 -or $fe2.Count -gt 0 -or $dr2.Count -gt 0) {
                    throw "pl_vnet post-UDP isolation FAILED: bridgeHits=$($bh2.Count) bridgeAdapters=$($ba2.Count) fwdEnabled=$($fe2.Count) defaultRoutes=$($dr2.Count)"
                }

                $plVnetSdkUdpOk = $true
                $plVnetSdkUdpDetail = "ok_sdk_udp_4pkts_1816B_tx_pkts_delta=${txPktDelta}_rx_pkts_delta=${rxPktDelta}"
                Set-Content -Path (Join-Path $resDir "vnet-sdk-udp.log") -Value ("IFINDEX=$bridgeIfIdx`r`n$($udpRes.Output.Trim())`r`nSTATS=sent_pkts:$txPktDelta recv_pkts:$rxPktDelta sent_bytes:$txByteDelta recv_bytes:$rxByteDelta`r`n") -Encoding UTF8
            } catch {
                $plVnetSdkUdpOk = $false
                $plVnetSdkUdpDetail = $_.Exception.Message
                Write-RigLog "VNET_SDK_UDP_ERROR: $plVnetSdkUdpDetail"
            } finally {
                if ($vnetBridgeProc -and -not $vnetBridgeProc.HasExited) {
                    try { Set-Content -Path $vnetStopFile -Value "stop" -Encoding ASCII -ErrorAction SilentlyContinue } catch {}
                    if (-not $vnetBridgeProc.WaitForExit(3000)) {
                        try { Stop-Process -Id $vnetBridgeProc.Id -Force -ErrorAction SilentlyContinue } catch {}
                        try { $vnetBridgeProc.WaitForExit(2000) | Out-Null } catch {}
                    }
                }
                if (Test-Path $vnetStopFile) { Remove-Item -Force $vnetStopFile -ErrorAction SilentlyContinue }
            }
            End-Step "stage3_vnet_sdk_udp_v3 ok=$plVnetSdkUdpOk"
        }
        if ($script:driverName -eq "pl_vusb" -and (Test-Path $winUsbTestExe)) {
            $winUsbLogPath = "$winUsbJsonPath.log"
            if (Test-Path $winUsbLogPath) {
                Write-RigLog ("WINUSB_LOG: " + ((Get-Content -Raw $winUsbLogPath) -replace '\r?\n', ' | '))
            }
            if (Test-Path $winUsbJsonPath) {
                try {
                    $wj = (Get-Content -Raw $winUsbJsonPath) | ConvertFrom-Json
                    $otherNativeLiveChecked = [int]$wj.other_native_live_checked
                    $winUsbV4Ok = ($wj.status -eq "pass" -and [int]$wj.failures -eq 0 -and $wj.label_assert_ok -eq $true -and $wj.pl_vusb_fidelity -eq "V4" -and $otherNativeLiveChecked -ge 1 -and $liveOtherPlantedV4Rejected)
                    $winUsbV4Detail = (Get-Content -Raw $winUsbJsonPath).Trim()
                } catch {
                    $winUsbV4Ok = $false
                    $winUsbV4Detail = "json_parse_error: $($_.Exception.Message)"
                }
            } else {
                $winUsbV4Ok = $false
                $winUsbV4Detail = "missing_winusb_json"
            }
            Write-RigLog "SDK WinUSB V4 guest result: ok=$winUsbV4Ok"
        }
        $plCliSerialOk = $false
        $plCliSerialDetail = "not_applicable"
        if ($script:driverName -eq "pl_vserial") {
            $plCliExe = "C:\pl_tools\pl-cli.exe"
            if (-not (Test-Path $plCliExe)) {
                $plCliSerialOk = $false
                $plCliSerialDetail = "missing_pl_cli_exe"
                Write-RigLog "ERROR: missing $plCliExe for pl_vserial KVM parity check"
            } else {
                Begin-Step "stage3_vserial_pl_cli_parity"
                $bridgeOutFile = Join-Path $resDir "vserial-bridge-stdout.txt"
                $bridgeErrFile = Join-Path $resDir "vserial-bridge-stderr.txt"
                foreach ($bf in @($bridgeOutFile, $bridgeErrFile)) {
                    if (Test-Path $bf) { Remove-Item -Force $bf -ErrorAction SilentlyContinue }
                }
                $bridgeProc = $null
                try {
                    $bridgeProc = Start-Process -FilePath $testExe -ArgumentList "--vserial-bridge --driver pl_vserial --duration-ms 30000" -NoNewWindow -PassThru -RedirectStandardOutput $bridgeOutFile -RedirectStandardError $bridgeErrFile
                    [void]$bridgeProc.Handle
                    $comPort = ""
                    for ($bi = 0; $bi -lt 60; $bi++) {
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
                    Write-RigLog "vserial-bridge ready on $comPort"

                    $sp = New-Object System.IO.Ports.SerialPort($comPort, 115200, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
                    $sp.ReadTimeout = 3000
                    $sp.WriteTimeout = 3000
                    $sp.NewLine = "`r`n"
                    $sp.Open()
                    $spReply = ""
                    try {
                        $sp.WriteLine("@SET media.darkness=29")
                        $spReply = $sp.ReadLine()
                        Write-RigLog "VSERIAL_DOTNET_ORACLE_OK: $spReply"
                        if ($spReply -notmatch "OK media\.darkness=29") {
                            throw "Unexpected SerialPort oracle reply: $spReply"
                        }
                    } finally {
                        $sp.Close()
                        $sp.Dispose()
                    }
                    Start-Sleep -Milliseconds 150

                    $listRes = Invoke-Native $plCliExe @("--json", "discover")
                    Write-RigLog "PL_CLI_DISCOVER_RC=$($listRes.ExitCode)"
                    if ($listRes.ExitCode -ne 0 -or $listRes.Output -notmatch [regex]::Escape($comPort)) {
                        throw "pl-cli discover failed or missing $comPort (rc=$($listRes.ExitCode)) out=$($listRes.Output.Trim())"
                    }
                    Write-RigLog "PL_CLI_DISCOVER_OK: found $comPort"
                    $sendRes = Invoke-Native $plCliExe @("--json", "send", "serial:${comPort}@115200,8N1,none", "@GET media.darkness")
                    Write-RigLog "PL_CLI_VSERIAL_OUT: $($sendRes.Output.Trim())"
                    if ($sendRes.ExitCode -ne 0 -or $sendRes.Output -notmatch "media\.darkness=29") {
                        throw "pl-cli send failed or missing media.darkness=29 (rc=$($sendRes.ExitCode))"
                    }
                    # Null-modem pair modem-line test (under UMDF VerifierOn=1 already read back)
                    $modemExe = "C:\pl_tools\test_pl_vserial_modem_sdk.exe"
                    if (-not (Test-Path $modemExe)) { throw "missing $modemExe" }
                    # Stop single-port bridge before testing unpaired single COM port
                    if ($bridgeProc -and -not $bridgeProc.HasExited) {
                        try { Stop-Process -Id $bridgeProc.Id -Force -ErrorAction SilentlyContinue } catch {}
                        try { $bridgeProc.WaitForExit(3000) | Out-Null } catch {}
                    }
                    $bridgeProc = $null
                    Start-Sleep -Milliseconds 150
                    $singleRes = Invoke-Native $modemExe @("--single", $comPort)
                    Write-RigLog "VSERIAL_SINGLE_PORT_RC=$($singleRes.ExitCode) out=$($singleRes.Output.Trim())"
                    if ($singleRes.ExitCode -eq 0) {
                        throw "Expected modem-line test to FAIL on single unpaired COM port $comPort"
                    }
                    Write-RigLog "VSERIAL_SINGLE_PORT_FAIL_OK"

                    # Install second ROOT\PERIPHERALLINK_VSERIAL devnode (already in Driver Store from Stage 1)
                    $infFile = "C:\pl_drivers\pl_vserial\pl_vserial.inf"
                    $extRes = Invoke-Native $testExe @("--install-extra", "--driver", "pl_vserial", "--inf", $infFile)
                    Write-RigLog "VSERIAL_INSTALL_EXTRA_RC=$($extRes.ExitCode) out=$($extRes.Output.Trim())"
                    if ($extRes.ExitCode -ne 0) { throw "Failed to install second pl_vserial devnode" }
                    Start-Sleep -Milliseconds 400

                    $nmOut = Join-Path $resDir "vserial-nullmodem-stdout.txt"
                    $nmErr = Join-Path $resDir "vserial-nullmodem-stderr.txt"
                    $riFlag = Join-Path $env:TEMP "pl_ri_trigger.flag"
                    foreach ($f in @($nmOut, $nmErr, $riFlag)) { if (Test-Path $f) { Remove-Item -Force $f -ErrorAction SilentlyContinue } }
                    $bridgeProc = Start-Process -FilePath $testExe -ArgumentList "--vserial-nullmodem --driver pl_vserial --duration-ms 30000 --ri-trigger-file `"$riFlag`"" -NoNewWindow -PassThru -RedirectStandardOutput $nmOut -RedirectStandardError $nmErr
                    [void]$bridgeProc.Handle
                    $com0 = ""; $com1 = ""
                    for ($ni = 0; $ni -lt 80; $ni++) {
                        if (Test-Path $nmOut) {
                            $ntxt = Get-Content -Raw $nmOut -ErrorAction SilentlyContinue
                            if ($ntxt -match 'VSERIAL_NULLMODEM_READY COM0=(COM\d+) COM1=(COM\d+)') {
                                $com0 = $Matches[1]; $com1 = $Matches[2]; break
                            }
                        }
                        if ($bridgeProc.HasExited) { break }
                        Start-Sleep -Milliseconds 100
                    }
                    if (-not $com0 -or -not $com1) {
                        $ne = if (Test-Path $nmErr) { Get-Content -Raw $nmErr -ErrorAction SilentlyContinue } else { "" }
                        throw "vserial-nullmodem did not become ready (stderr=$ne)"
                    }
                    Write-RigLog "vserial-nullmodem ready: $com0 <-> $com1"
                    $pairRes = Invoke-Native $modemExe @($com0, $com1, "--ri-trigger", $riFlag)
                    Write-RigLog "VSERIAL_PAIR_MODEM_RC=$($pairRes.ExitCode) out=$($pairRes.Output.Trim())"
                    if ($pairRes.ExitCode -ne 0 -or $pairRes.Output -notmatch 'SDK_PL_VSERIAL_NULLMODEM_V3_OK') {
                        throw "Null-modem SDK test failed (rc=$($pairRes.ExitCode)): $($pairRes.Output.Trim())"
                    }
                    $plCliSerialOk = $true
                    $plCliSerialDetail = "ok_${comPort}_dotnet_oracle_and_pl_cli_discover_send_and_nullmodem_${com0}_${com1}_single_fail" 
                    Set-Content -Path (Join-Path $resDir "vserial-pl-cli.log") -Value ("COM=$comPort`r`nORACLE=$spReply`r`nSEND=$($sendRes.Output.Trim())`r`n") -Encoding UTF8
                } catch {
                    $plCliSerialOk = $false
                    $plCliSerialDetail = $_.Exception.Message
                    Write-RigLog "VSERIAL_PL_CLI_ERROR: $plCliSerialDetail"
                } finally {
                    if ($bridgeProc -and -not $bridgeProc.HasExited) {
                        try { Stop-Process -Id $bridgeProc.Id -Force -ErrorAction SilentlyContinue } catch {}
                        try { $bridgeProc.WaitForExit(3000) | Out-Null } catch {}
                    }
                }
                End-Step "stage3_vserial_pl_cli_parity ok=$plCliSerialOk"
            }

            Begin-Step "stage3_vserial_order_trace"
            $etlPath = Join-Path $resDir "pl_vserial_order.etl"
            $csvPath = Join-Path $resDir "vserial-etw.csv"
            $excerptPath = Join-Path $resDir "vserial-etw-excerpt.txt"
            $traceOut = Join-Path $resDir "vserial-order-trace.txt"
            $provOut = Join-Path $resDir "etw-providers.txt"
            try {
                $provRes = Invoke-Native "cmd.exe" @("/c", "logman query providers | findstr /I `"DriverFrameworks WUDF`"")
                Set-Content -Path $provOut -Value $provRes.Output -Encoding UTF8
                Write-RigLog ("ETW_PROVIDERS: " + (($provRes.Output.Trim()) -replace '\r?\n', ' | '))

                if (Test-Path $etlPath) { Remove-Item -Force $etlPath -ErrorAction SilentlyContinue }
                if (Test-Path $csvPath) { Remove-Item -Force $csvPath -ErrorAction SilentlyContinue }
                $etwCreate = Invoke-Native "logman.exe" @(
                    "create", "trace", "pl_vserial_order", "-ets",
                    "-o", $etlPath, "-ct", "perf",
                    "-p", "{7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E12}", "0xffffffffffffffff", "5"
                )
                Write-RigLog "ETW_CREATE rc=$($etwCreate.ExitCode) out=$($etwCreate.Output.Trim() -replace '\r?\n', ' ')"

                $extraProviders = @(
                    @{ name = "caller_etw"; guid = "{7A4E2F10-9C3B-4D8E-A512-6F8B1C4D9E13}" },
                    @{ name = "umdf_perf";  guid = "{9FA5DD5D-999E-466A-8CA9-7B3A66F8882F}" },
                    @{ name = "umdf_op";    guid = "{2E35AAEB-857F-4BEB-A418-2E6C0E54D988}" },
                    @{ name = "kmdf_perf";  guid = "{486A5C7C-11CC-46C5-9DE7-43DFE0BB57C1}" }
                )
                foreach ($ep in $extraProviders) {
                    $etwUpd = Invoke-Native "logman.exe" @(
                        "update", "trace", "pl_vserial_order", "-ets",
                        "-p", $ep.guid, "0xffffffffffffffff", "5"
                    )
                    Write-RigLog "ETW_UPDATE_$($ep.name) guid=$($ep.guid) rc=$($etwUpd.ExitCode) out=$($etwUpd.Output.Trim() -replace '\r?\n', ' ')"
                }

                $traceRes = Invoke-HarnessBounded $testExe @(
                    "--vserial-waitmask-trace", "300",
                    "--driver", "pl_vserial",
                    "--trace-out", $traceOut
                ) 180
                Write-RigLog "VSERIAL_ORDER_TRACE_EXIT=$($traceRes.ExitCode)"
                if ($traceRes.Output) {
                    $lastLine = ($traceRes.Output -split '\r?\n' | Where-Object { $_ -match 'VSERIAL_ORDER_TRACE_SUMMARY' } | Select-Object -Last 1)
                    if ($lastLine) { Write-RigLog $lastLine }
                }

                $etwStop = Invoke-Native "logman.exe" @("stop", "pl_vserial_order", "-ets")
                Write-RigLog "ETW_STOP rc=$($etwStop.ExitCode)"

                $winFile = "$traceOut.windows.txt"
                if (Test-Path $etlPath) {
                    $trpRes = Invoke-Native "tracerpt.exe" @($etlPath, "-o", $csvPath, "-of", "CSV", "-y")
                    Write-RigLog "TRACERPT rc=$($trpRes.ExitCode)"
                    if (Test-Path $csvPath) {
                        $allLines = @(Get-Content -Path $csvPath -ErrorAction SilentlyContinue)
                        $outLines = New-Object System.Collections.Generic.List[string]
                        $outLines.Add("=== ETW CSV SUMMARY ===")
                        $outLines.Add("total_csv_lines=$($allLines.Count)")
                        if ($allLines.Count -gt 0) {
                            $outLines.Add("header=$($allLines[0])")
                        }
                        $evCounts = @{}
                        for ($li = 1; $li -lt $allLines.Count; $li++) {
                            $row = $allLines[$li]
                            if (-not $row) { continue }
                            $c0 = ($row -split ',', 2)[0].Trim()
                            if ($evCounts.ContainsKey($c0)) { $evCounts[$c0]++ } else { $evCounts[$c0] = 1 }
                        }
                        $outLines.Add("=== EVENT COUNTS (col 0) ===")
                        foreach ($kv in ($evCounts.GetEnumerator() | Sort-Object -Property Value -Descending)) {
                            $outLines.Add("  $($kv.Key)=$($kv.Value)")
                        }
                        if (Test-Path $winFile) {
                            $winRows = @(Get-Content -Path $winFile -ErrorAction SilentlyContinue)
                            foreach ($wr in $winRows) {
                                $parts = ($wr.Trim()) -split '\s+'
                                if ($parts.Count -lt 6) { continue }
                                $tr = [int]$parts[0]
                                $st = $parts[1]
                                $tagVal = 0x504C0000 + $tr
                                $tagHex = ("0x{0:x8}" -f $tagVal)
                                $tagDec = [string]$tagVal
                                $first = -1
                                $last = -1
                                for ($li = 1; $li -lt $allLines.Count; $li++) {
                                    $ln = $allLines[$li]
                                    if ($ln -match $tagHex -or $ln -match $tagDec) {
                                        if ($first -lt 0) { $first = $li }
                                        $last = $li
                                    }
                                }
                                $outLines.Add("=== ETW WINDOW TRIAL $tr ($st) tag=$tagHex/$tagDec first=$first last=$last ===")
                                if ($first -ge 1) {
                                    $lo = [Math]::Max(1, $first - 8)
                                    $hi = [Math]::Min($allLines.Count - 1, $last + 8)
                                    for ($li = $lo; $li -le $hi; $li++) {
                                        $outLines.Add($allLines[$li])
                                    }
                                } else {
                                    $outLines.Add("(no matching tag rows found in CSV)")
                                }
                            }
                        }
                        $outLines.Add("=== ETW FALLBACK HITS (FxRequest|9FA5DD5D|7A4E2F10|UserMode, up to 150) ===")
                        $hits = @($allLines | Where-Object { $_ -match 'FxRequest|9FA5DD5D|7A4E2F10|UserMode' } | Select-Object -First 150)
                        foreach ($h in $hits) { $outLines.Add($h) }
                        Set-Content -Path $excerptPath -Value $outLines -Encoding UTF8
                    }
                }
            } catch {
                Write-RigLog "VSERIAL_ORDER_TRACE_ERROR: $($_.Exception.Message)"
            } finally {
                if (Test-Path $etlPath) { Remove-Item -Force $etlPath -ErrorAction SilentlyContinue }
                if (Test-Path $csvPath) { Remove-Item -Force $csvPath -ErrorAction SilentlyContinue }
            }
            End-Step "stage3_vserial_order_trace"
        }
        End-Step "stage3_test_under_verifier"

        Begin-Step "stage3_verifier_query_post"
        if ($script:isUmdf) {
            $postParsed = [PSCustomObject]@{
                flags_hex       = "N/A-UMDF"
                flags_nonzero   = $false
                driver_listed   = $false
                load_count      = 0
                unload_count    = 0
                summary_nonzero = $false
                counters        = [ordered]@{}
            }
            $umEv = ""
            try {
                $evts = Get-WinEvent -LogName "Microsoft-Windows-DriverFrameworks-UserMode/Operational" -MaxEvents 40 -ErrorAction SilentlyContinue
                $umEv = ($evts | ForEach-Object { "{0:o} [{1}] Id={2}: {3}" -f $_.TimeCreated, $_.LevelDisplayName, $_.Id, ($_.Message -replace '\r?\n', ' ') }) -join "`r`n"
            } catch {}
            Set-Content -Path (Join-Path $resDir "verifier-query-post.txt") -Value ("=== UMDF Framework Verifier (post-test) ===`r`n$umEv") -Encoding UTF8
        } else {
            $vqPost = (Invoke-Native "verifier.exe" @("/query")).Output
            Set-Content -Path (Join-Path $resDir "verifier-query-post.txt") -Value ("=== verifier /query (post-test, loaded) ===`r`n$vqPost") -Encoding UTF8
            $postParsed = Parse-VerifierQuery $vqPost $script:sysFile
            Write-RigLog ("Parsed verifier post: flags=$($postParsed.flags_hex) listed=$($postParsed.driver_listed) load=$($postParsed.load_count) unload=$($postParsed.unload_count) summary_nonzero=$($postParsed.summary_nonzero)")
        }
        End-Step "stage3_verifier_query_post"

        Begin-Step "stage3_remove_under_verifier"
        $remRes = Invoke-HarnessBounded $testExe @("--remove", "--driver", $script:driverName) 120
        $remOut = $remRes.Output
        $remExit = $remRes.ExitCode
        Set-Content -Path (Join-Path $resDir "remove-under-dv.json") -Value $remOut.Trim() -Encoding UTF8
        Write-RigLog "hosted_driver_load --remove exit=$remExit out=$($remOut.Trim())"
        End-Step "stage3_remove_under_verifier"

        Begin-Step "stage3_verifier_query_unloaded"
        $vqUnloaded = ""
        $unloadedParsed = $null
        $scPostRemove = ""
        $serviceStoppedAfterRem = $false
        if ($script:isUmdf) {
            for ($u = 0; $u -lt 15; $u++) {
                $remDev = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
                    Where-Object { $_.InstanceId -like "*PERIPHERALLINK_VSERIAL*" } |
                    Select-Object -First 1
                if (-not $remDev) {
                    $serviceStoppedAfterRem = $true
                    $scPostRemove = "UMDF_DEVNODE_ABSENT"
                    break
                }
                $scPostRemove = "UMDF_DEVNODE_PRESENT $($remDev.InstanceId)"
                Start-Sleep -Seconds 1
            }
            $unloadedParsed = [PSCustomObject]@{ driver_listed = $false; load_count = 0; unload_count = 0 }
        } else {
            for ($u = 0; $u -lt 15; $u++) {
                $scRes = Invoke-Native "sc.exe" @("query", $script:driverName)
                $scPostRemove = ($scRes.Output -replace '\r?\n', ' ').Trim()
                $serviceStoppedAfterRem = ($scPostRemove -match 'STATE\s*:\s*1\s+STOPPED') -or ($scRes.ExitCode -eq 1060)
                $vqUnloaded = (Invoke-Native "verifier.exe" @("/query")).Output
                $unloadedParsed = Parse-VerifierQuery $vqUnloaded $script:sysFile
                if ($serviceStoppedAfterRem -and (($unloadedParsed.unload_count -ge 1) -or (-not $postParsed.summary_nonzero))) {
                    break
                }
                Start-Sleep -Seconds 1
            }
        }
        Set-Content -Path (Join-Path $resDir "verifier-query-unloaded.txt") -Value ("=== sc query (post-remove) ===`r`n$scPostRemove`r`n=== verifier /query (post-remove) ===`r`n$vqUnloaded") -Encoding UTF8
        Write-RigLog ("Parsed post-remove: service_stopped=$serviceStoppedAfterRem sc=[$scPostRemove] listed=$($unloadedParsed.driver_listed) load=$($unloadedParsed.load_count) unload=$($unloadedParsed.unload_count)")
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
        $certRemovedRoot = $false
        $certRemovedTrustedPublisher = $false
        if (Test-Path $certThumbFile) {
            $thumb = (Get-Content -Raw $certThumbFile).Trim()
            if ($thumb) {
                $null = Invoke-Native "certutil.exe" @("-delstore", "Root", $thumb)
                $null = Invoke-Native "certutil.exe" @("-delstore", "TrustedPublisher", $thumb)
                $null = Invoke-Native "certutil.exe" @("-enterprise", "-delstore", "Root", $thumb)
                $null = Invoke-Native "certutil.exe" @("-enterprise", "-delstore", "TrustedPublisher", $thumb)
                Remove-Item "Cert:\LocalMachine\Root\$thumb" -Force -ErrorAction SilentlyContinue
                Remove-Item "Cert:\LocalMachine\TrustedPublisher\$thumb" -Force -ErrorAction SilentlyContinue
                $rootRem = Test-Path "Cert:\LocalMachine\Root\$thumb"
                $tpRem = Test-Path "Cert:\LocalMachine\TrustedPublisher\$thumb"
                $certRemovedRoot = (-not $rootRem)
                $certRemovedTrustedPublisher = (-not $tpRem)
                Write-RigLog "Throwaway cert $thumb removed: LocalMachine\Root remaining=$rootRem, LocalMachine\TrustedPublisher remaining=$tpRem"
            }
        }
        if (Test-Path "C:\pl_drivers") { Remove-Item -Recurse -Force "C:\pl_drivers" -ErrorAction SilentlyContinue }
        if (Test-Path "C:\pl_tools") { Remove-Item -Recurse -Force "C:\pl_tools" -ErrorAction SilentlyContinue }
        End-Step "stage3_cleanup_package_verifier_cert"

        Begin-Step "stage3_check_bugchecks_and_summarize"
        $bcInfo = Get-GuestBugcheckInfo
        $minidumps = $bcInfo.minidumps
        $bugcheckEvents = $bcInfo.bugcheck_events

        if ($minidumps.Count -gt 0 -or $bugcheckEvents.Count -gt 0) {
            Invoke-DumpTextAnalysis -Dumps $minidumps -BugcheckEvents $bugcheckEvents -OutDir $resDir -Tag "stage3-post"
        }

        $bugcheckDetected = $bcInfo.bugcheck_detected
        $installObj = $null
        $testObj = $null
        $remObj = $null
        try { $installObj = (Get-Content -Raw (Join-Path $resDir "install-$($script:driverName).json")) | ConvertFrom-Json } catch {}
        try { $testObj = $testOut.Trim() | ConvertFrom-Json } catch {}
        try { $remObj = $remOut.Trim() | ConvertFrom-Json } catch {}

        $testUnderDvOk = ($testExit -eq 0) -and $testObj -and ($testObj.ok -eq $true)
        $removeUnderDvOk = ($remExit -eq 0) -and $remObj -and ($remObj.ok -eq $true)
        $verifierDriverLoaded = if ($script:isUmdf) { $false } else { $postParsed.driver_listed -and ($postParsed.load_count -ge 1) }
        $verifierCleanUnload = if ($script:isUmdf) { $serviceStoppedAfterRem } else { $serviceStoppedAfterRem -and ((-not $postParsed.summary_nonzero) -or ($unloadedParsed.unload_count -ge 1)) }
        $vusbCompFailClean = $true
        if ($script:driverName -eq "pl_vusb") {
            $traceHits = @(Get-ChildItem -Path $resDir -Filter "*trace*.txt" -ErrorAction SilentlyContinue | Where-Object { (Get-Content -Raw $_.FullName -ErrorAction SilentlyContinue) -match 'vusb:comp_fail' })
            $instCompOk = ($installObj -and $installObj.extra_detail -match 'comp_fail=0')
            $testCompOk = ($testObj -and $testObj.extra_detail -match 'comp_fail=0')
            $vusbCompFailClean = ($traceHits.Count -eq 0) -and $instCompOk -and $testCompOk
            Write-RigLog "VUSB_COMP_FAIL_GATE clean=$vusbCompFailClean trace_hits=$($traceHits.Count) inst_ok=$instCompOk test_ok=$testCompOk"
        }
        $winUsbGate = if ($script:driverName -eq "pl_vusb" -and $winUsbV4Detail -ne "not_applicable") { $winUsbV4Ok -and $vusbCompFailClean } else { $vusbCompFailClean }
        $vnetUdpGate = if ($script:driverName -eq "pl_vnet") { $plVnetSdkUdpOk } else { $true }
        $vserialGate = if ($script:isUmdf) { $plCliSerialOk } else { $true }

        if ($script:isUmdf) {
            $overallPass = (-not $bugcheckDetected) -and $testSigningOn -and $wdfReadbackOk -and $certRemovedRoot -and $certRemovedTrustedPublisher -and $verifierCleanUnload -and $testUnderDvOk -and $removeUnderDvOk -and $vserialGate
        } else {
            $overallPass = (-not $bugcheckDetected) -and $testSigningOn -and $wdfReadbackOk -and $certRemovedRoot -and $certRemovedTrustedPublisher -and $verifierDriverLoaded -and $postParsed.flags_nonzero -and $verifierCleanUnload -and $testUnderDvOk -and $removeUnderDvOk -and $winUsbGate -and $vnetUdpGate
        }

        $summary = [PSCustomObject]@{
            status                          = if ($overallPass) { "pass" } else { "fail" }
            driver                          = $script:driverName
            is_umdf                         = $script:isUmdf
            umdf_restarted_for_verifier     = $umdfRestartedForVerifier
            pl_cli_serial_ok                = $plCliSerialOk
            pl_cli_serial_detail            = $plCliSerialDetail
            pl_vnet_sdk_udp_ok              = $plVnetSdkUdpOk
            pl_vnet_sdk_udp_detail          = $plVnetSdkUdpDetail
            winusb_v4_ok                    = $winUsbV4Ok
            winusb_v4_detail                = $winUsbV4Detail
            other_native_live_checked       = $otherNativeLiveChecked
            live_other_planted_v4_rejected  = $liveOtherPlantedV4Rejected
            os_caption                      = $os.Caption
            os_build                        = $os.BuildNumber
            system_start_opts               = $startOpts
            testsigning_enabled             = $testSigningOn
            wdf_verifier_readback_ok        = $wdfReadbackOk
            wdf_verifier_readback           = $wdfReadbackMap
            cert_removed_root               = $certRemovedRoot
            cert_removed_trusted_publisher  = $certRemovedTrustedPublisher
            verifier_flags_hex              = $postParsed.flags_hex
            verifier_flags_nonzero          = $postParsed.flags_nonzero
            verifier_driver_listed          = $postParsed.driver_listed
            verifier_driver_loaded          = $verifierDriverLoaded
            load_count                      = $postParsed.load_count
            unload_count_post               = $postParsed.unload_count
            unload_count_after_rem          = $unloadedParsed.unload_count
            service_stopped_after_rem       = $serviceStoppedAfterRem
            sc_post_remove                  = $scPostRemove
            summary_nonzero                 = $postParsed.summary_nonzero
            verifier_counters               = $postParsed.counters
            test_under_dv_ok                = $testUnderDvOk
            remove_under_dv_ok              = $removeUnderDvOk
            bugcheck_detected               = $bugcheckDetected
            minidump_count                  = $minidumps.Count
            cdb_staged                      = $script:cdbStaged
            cdb_version                     = $script:cdbVersion
            cdb_used                        = $script:cdbUsed
            bugcheck_events                 = $bugcheckEvents
            install_result                  = $installObj
            test_result                     = $testObj
            remove_result                   = $remObj
            error                           = ""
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
    $catchBc = Get-GuestBugcheckInfo
    $minidumps = $catchBc.minidumps
    if ($resDir) {
        if ($minidumps.Count -gt 0 -or $catchBc.bugcheck_events.Count -gt 0) {
            try { Invoke-DumpTextAnalysis -Dumps $minidumps -BugcheckEvents $catchBc.bugcheck_events -OutDir $resDir -Tag "catch-stage$stage" } catch {}
        }
        $summary = [PSCustomObject]@{
            status                 = "fail"
            driver                 = $script:driverName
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
