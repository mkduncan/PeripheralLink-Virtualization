$ErrorActionPreference = "Stop"

# Guest bootstrap for Dual Windows Server 2025 Eval UDP exchange (Lab Work Item 9 Part 2)
# Roles on PLIO ::/scripts/role.txt:
#   BASE - runs once on base.qcow2: stages pl_vnet + hosted_driver_load.exe + unpacked SDK pl-cli.exe,
#          creates ephemeral throwaway code-signing cert, installs into LocalMachine\Root + TrustedPublisher,
#          signs pl_vnet.{sys,cat} and deletes private key, enables testsigning + WDF Verifier +
#          persistent Driver Verifier for pl_vnet.sys, schedules ONSTART task PlTwoGuestRig, shuts down.
#   A    - Sender guest (192.0.2.2, MAC 02-50-4C-00-00-01): runs clean + 5%-loss 1,000-datagram sends via pl-cli.exe.
#   B    - Receiver guest (192.0.2.3, MAC 02-50-4C-00-00-02): overrides NetworkAddress, opens inbound UDP rules, runs pl-cli.exe receive.

$taskName = "PlTwoGuestRig"
$wrapperScript = "C:\pl_run_two_guest.ps1"
$certThumbFile = "C:\pl_two_guest_cert_thumb.txt"

function Write-SerialLine([string]$line) {
    try {
        $sp = New-Object System.IO.Ports.SerialPort("COM1", 115200, [System.IO.Ports.Parity]::None, 8, [System.IO.Ports.StopBits]::One)
        $sp.Open()
        $sp.WriteLine($line)
        $sp.Close()
        $sp.Dispose()
    } catch {}
}

function Clear-DiskBlocks {
    Get-Disk -ErrorAction SilentlyContinue | ForEach-Object {
        if ($_.IsOffline) { Set-Disk -Number $_.Number -IsOffline $false -ErrorAction SilentlyContinue }
        if ($_.IsReadOnly) { Set-Disk -Number $_.Number -IsReadOnly $false -ErrorAction SilentlyContinue }
    }
}

$plioVol = $null
$plioRoot = $null
for ($i = 0; $i -lt 30 -and -not $plioRoot; $i++) {
    Clear-DiskBlocks
    $plioVol = Get-Volume -FileSystemLabel "PLIO" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($plioVol -and $plioVol.DriveLetter) {
        $cand = "$($plioVol.DriveLetter):"
        if (Test-Path (Join-Path $cand "scripts\role.txt")) { $plioRoot = $cand; break }
    }
    foreach ($code in 68..90) {
        $cand = "$([char]$code):"
        if (Test-Path (Join-Path $cand "scripts\role.txt")) { $plioRoot = $cand; break }
    }
    if (-not $plioRoot) { Start-Sleep -Seconds 1 }
}
if (-not $plioRoot) {
    Write-SerialLine "PL_TWO_GUEST_NO_PLIO"
    & shutdown.exe /s /t 0
    exit 1
}

$resDir = Join-Path $plioRoot "results"
New-Item -ItemType Directory -Force -Path $resDir | Out-Null
$role = (Get-Content -Raw (Join-Path $plioRoot "scripts\role.txt")).Trim().ToUpperInvariant()
$meta = (Get-Content -Raw (Join-Path $plioRoot "scripts\run_meta.json")) | ConvertFrom-Json
$logPath = Join-Path $resDir "guest.log"

function Write-RigLog([string]$msg) {
    $line = ("[{0}] [{1}] {2}" -f ([DateTime]::UtcNow.ToString("o")), $role, $msg)
    Write-SerialLine $line
    Add-Content -Path $logPath -Value $line -Encoding UTF8 -ErrorAction SilentlyContinue
}

function Flush-PlioVolume {
    try {
        Get-Volume -FileSystemLabel "PLIO" -ErrorAction SilentlyContinue | Write-VolumeCache -ErrorAction SilentlyContinue
    } catch {}
    Start-Sleep -Seconds 3
}

function Invoke-Native([string]$Exe, [string[]]$ArgList) {
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $global:LASTEXITCODE = 0
        $out = (& $Exe @ArgList 2>&1 | Out-String)
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prev
    }
    return [PSCustomObject]@{ ExitCode = [int]$rc; Output = $out }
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
Write-BootSerial "PL_TWO_GUEST_ONSTART_WRAPPER"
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
        Write-BootSerial "PL_TWO_GUEST_ONSTART_LAUNCH $scriptPath"
        $global:LASTEXITCODE = 0
        & $scriptPath
        Write-BootSerial "PL_TWO_GUEST_ONSTART_RETURNED rc=$LASTEXITCODE"
        Start-Sleep -Seconds 5
    } else {
        Write-BootSerial "PL_TWO_GUEST_ONSTART_NO_PLIO"
    }
} catch {
    Write-BootSerial ("PL_TWO_GUEST_ONSTART_FATAL " + ($_.Exception.Message -replace '\r?\n', ' '))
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

function Add-MachineCertToStore([string]$StoreName, [string]$CerPath, [string]$ExpectedThumb) {
    $regBase = "HKLM:\SOFTWARE\Microsoft\SystemCertificates\$StoreName"
    $regCerts = Join-Path $regBase "Certificates"
    New-Item -Path $regBase -Force -ErrorAction SilentlyContinue | Out-Null
    New-Item -Path $regCerts -Force -ErrorAction SilentlyContinue | Out-Null

    $cuRes = Invoke-Native "certutil.exe" @("-addstore", "-f", $StoreName, $CerPath)
    Write-RigLog "certutil -addstore -f ${StoreName}: exit=$($cuRes.ExitCode)"

    $verified = (Test-Path "Cert:\LocalMachine\$StoreName\$ExpectedThumb") -or
        ((Invoke-Native "certutil.exe" @("-verifystore", $StoreName, $ExpectedThumb)).ExitCode -eq 0)

    if (-not $verified) {
        try {
            $x509 = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($CerPath)
            $store = New-Object System.Security.Cryptography.X509Certificates.X509Store($StoreName, [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine)
            $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
            try { $store.Add($x509) } finally { $store.Close() }
        } catch {
            Write-RigLog "X509Store.Add(${StoreName}) failed: $($_.Exception.Message)"
        }
        $verified = (Test-Path "Cert:\LocalMachine\$StoreName\$ExpectedThumb") -or
            ((Invoke-Native "certutil.exe" @("-verifystore", $StoreName, $ExpectedThumb)).ExitCode -eq 0)
    }

    if (-not $verified -or $StoreName -eq "Root") {
        $null = Invoke-Native "certutil.exe" @("-enterprise", "-addstore", "-f", $StoreName, $CerPath)
        $verified = $verified -or
            (Test-Path "Cert:\LocalMachine\$StoreName\$ExpectedThumb") -or
            ((Invoke-Native "certutil.exe" @("-verifystore", $StoreName, $ExpectedThumb)).ExitCode -eq 0) -or
            ((Invoke-Native "certutil.exe" @("-enterprise", "-verifystore", $StoreName, $ExpectedThumb)).ExitCode -eq 0)
    }

    if ($StoreName -eq "Root") {
        Import-Certificate -FilePath $CerPath -CertStoreLocation "Cert:\CurrentUser\Root" | Out-Null
    }

    if (-not $verified) {
        throw "Failed to add certificate $ExpectedThumb to LocalMachine\$StoreName"
    }
}

function Parse-VerifierQuery([string]$text, [string]$sysName) {
    $flagsHex = "0x00000000"
    if ($text -match 'Verifier Flags:\s*(0x[0-9a-fA-F]+)') { $flagsHex = $Matches[1] }
    $driverListed = $false
    $loadCount = 0
    $unloadCount = 0
    $escSys = [regex]::Escape($sysName)
    if ($text -match "MODULE:\s*${escSys}\s*\(load:\s*(\d+)\s*/\s*unload:\s*(\d+)\)") {
        $driverListed = $true; $loadCount = [int]$Matches[1]; $unloadCount = [int]$Matches[2]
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
            $v1 = [int64]$Matches[1]; $v2 = [int64]$Matches[2]
            $counters[$lbl] = @($v1, $v2)
            if ($v1 -gt 0 -or $v2 -gt 0) { $summaryNonzero = $true }
        } elseif ($text -match "(?m)^\s*$escaped\s*:\s*(\d+)") {
            $v = [int64]$Matches[1]
            $counters[$lbl] = $v
            if ($v -gt 0) { $summaryNonzero = $true }
        }
    }
    return [PSCustomObject]@{
        flags_hex       = $flagsHex
        flags_nonzero   = ($flagsHex -ne "0x00000000")
        driver_listed   = $driverListed
        load_count      = $loadCount
        unload_count    = $unloadCount
        summary_nonzero = $summaryNonzero
        counters        = $counters
    }
}

function New-BatchHex1000([string]$Path) {
    $lines = New-Object System.Collections.Generic.List[string]
    for ($seq = 0; $seq -lt 1000; $seq++) {
        if ($seq -eq 0) {
            $lines.Add("00")
        } elseif ($seq -eq 1) {
            $lines.Add("0101")
        } elseif ($seq -eq 2) {
            $lines.Add("020202")
        } else {
            $targetLen = if ($seq -eq 999) { 1472 } else { 4 + [int][math]::Floor((($seq - 3) * (1472 - 4)) / 996) }
            $buf = New-Object byte[] $targetLen
            $buf[0] = 0x50
            $buf[1] = 0x4C
            $buf[2] = [byte](($seq -shr 8) -band 0xFF)
            $buf[3] = [byte]($seq -band 0xFF)
            for ($i = 0; $i -lt ($targetLen - 4); $i++) {
                $buf[4 + $i] = [byte](($seq * 31 + $i * 17 + 7) -band 0xFF)
            }
            $lines.Add(([BitConverter]::ToString($buf) -replace '-', '').ToLowerInvariant())
        }
    }
    [System.IO.File]::WriteAllLines($Path, $lines, [System.Text.Encoding]::ASCII)
}

function Decode-SeqFromHex([string]$Hex) {
    $len = [int]($Hex.Length / 2)
    if ($len -eq 1 -and $Hex.ToLowerInvariant() -eq "00") { return 0 }
    if ($len -eq 2 -and $Hex.ToLowerInvariant() -eq "0101") { return 1 }
    if ($len -eq 3 -and $Hex.ToLowerInvariant() -eq "020202") { return 2 }
    if ($len -ge 4 -and $Hex.Substring(0, 4).ToLowerInvariant() -eq "504c") {
        $seq = [Convert]::ToInt32($Hex.Substring(4, 4), 16)
        if ($seq -ge 3 -and $seq -lt 1000) { return $seq }
    }
    return -1
}

function ConvertFrom-HexToBytes([string]$Hex) {
    $n = [int]($Hex.Length / 2)
    $out = New-Object byte[] $n
    for ($i = 0; $i -lt $n; $i++) {
        $out[$i] = [Convert]::ToByte($Hex.Substring($i * 2, 2), 16)
    }
    return $out
}

function Compute-SortedFramedSha256($BySeqMap) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $keys = @($BySeqMap.Keys | Sort-Object)
        $lenBuf = New-Object byte[] 4
        foreach ($k in $keys) {
            $b = [byte[]]$BySeqMap[$k]
            $blen = $b.Length
            $lenBuf[0] = [byte](($blen -shr 24) -band 0xFF)
            $lenBuf[1] = [byte](($blen -shr 16) -band 0xFF)
            $lenBuf[2] = [byte](($blen -shr 8) -band 0xFF)
            $lenBuf[3] = [byte]($blen -band 0xFF)
            [void]$sha.TransformBlock($lenBuf, 0, 4, $lenBuf, 0)
            if ($blen -gt 0) {
                [void]$sha.TransformBlock($b, 0, $blen, $b, 0)
            }
        }
        [void]$sha.TransformFinalBlock((New-Object byte[] 0), 0, 0)
        return ([BitConverter]::ToString($sha.Hash) -replace '-', '').ToLowerInvariant()
    } finally {
        $sha.Dispose()
    }
}

function Find-InversionPairs([int[]]$Seqs) {
    $keys = New-Object System.Collections.Generic.List[int64]
    $n = $Seqs.Length
    for ($i = 0; $i -lt $n; $i++) {
        $si = $Seqs[$i]
        for ($j = $i + 1; $j -lt $n; $j++) {
            $sj = $Seqs[$j]
            if ($si -gt $sj) {
                $keys.Add(([int64]$sj * 1000000L) + [int64]$si)
            }
        }
    }
    $keys.Sort()
    $out = New-Object 'System.Collections.Generic.List[int[]]'
    for ($k = 0; $k -lt $keys.Count; $k++) {
        $v = $keys[$k]
        $a = [int][math]::Floor($v / 1000000L)
        $b = [int]($v % 1000000L)
        $out.Add([int[]]@($a, $b))
    }
    return ,$out
}

function Set-GuestBMacOverride {
    $targetMac = "02-50-4C-00-00-02"
    $targetReg = "02504C000002"
    $adapter = Get-NetAdapter -IncludeHidden -ErrorAction SilentlyContinue |
        Where-Object { $_.MacAddress -eq "02-50-4C-00-00-01" -or $_.InterfaceDescription -like "*PeripheralLink*" } |
        Select-Object -First 1
    if (-not $adapter) {
        throw "Could not locate pl_vnet NetAdapter for Guest B MAC override"
    }
    $classKey = "HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e972-e325-11ce-bfc1-08002be10318}"
    $matchedSub = $null
    foreach ($sub in (Get-ChildItem -Path $classKey -ErrorAction SilentlyContinue)) {
        if ($sub.PSChildName -notmatch '^\d{4}$') { continue }
        $props = Get-ItemProperty -Path $sub.PSPath -ErrorAction SilentlyContinue
        if ($props -and $props.NetCfgInstanceId -and ($props.NetCfgInstanceId -ieq $adapter.InterfaceGuid)) {
            $matchedSub = $sub.PSPath
            break
        }
    }
    if (-not $matchedSub) {
        throw "Could not locate NDIS class registry subkey for NetCfgInstanceId=$($adapter.InterfaceGuid)"
    }
    Set-ItemProperty -Path $matchedSub -Name "NetworkAddress" -Value $targetReg -Type String -Force
    Write-RigLog "Wrote NetworkAddress=$targetReg to $matchedSub; restarting adapter $($adapter.Name)"
    Restart-NetAdapter -Name $adapter.Name -Confirm:$false
    $updated = $false
    for ($w = 0; $w -lt 40; $w++) {
        $cur = Get-NetAdapter -Name $adapter.Name -ErrorAction SilentlyContinue
        if ($cur -and $cur.MacAddress -eq $targetMac) {
            Write-RigLog "Guest B MAC override verified: $($cur.MacAddress)"
            $updated = $true
            break
        }
        Start-Sleep -Milliseconds 500
    }
    if (-not $updated) {
        $cur = Get-NetAdapter -Name $adapter.Name -ErrorAction SilentlyContinue
        throw "Guest B MAC override did not take effect (got '$($cur.MacAddress)', expected '$targetMac')"
    }
}

function Invoke-BridgePass(
    [string]$Tag,
    [int]$WirePort,
    [string]$LocalIp,
    [string]$PeerIp,
    [string]$MacDash,
    [int]$PaceUs = 2500,
    [bool]$IsMeasureTrial = $false,
    [int]$PriorFailCount = 0,
    [int]$StopOnFailures = 0,
    [bool]$DeleteJsonlOnPass = $false,
    [bool]$KeepIp = $false
) {
    $testExe = "C:\pl_tools\hosted_driver_load.exe"
    $plCli = "C:\pl_sdk\bin\pl-cli.exe"
    $stopFile = Join-Path $env:TEMP "pl_vnet_wire_stop_$Tag.flag"
    $bOut = Join-Path $resDir "wire-$Tag-stdout.txt"
    $bErr = Join-Path $resDir "wire-$Tag-stderr.txt"
    Remove-Item -Force -ErrorAction SilentlyContinue $stopFile, $bOut, $bErr

    $bridgeArgs = "--vnet-wire-bridge --driver pl_vnet --guest-ip $LocalIp --mac $MacDash --wire-host 10.0.2.100 --wire-port $WirePort --duration-ms 240000 --stop-file `"$stopFile`""
    if ($KeepIp) {
        $bridgeArgs += " --keep-ip"
    }
    $bp = Start-Process -FilePath $testExe `
        -ArgumentList $bridgeArgs `
        -NoNewWindow -PassThru -RedirectStandardOutput $bOut -RedirectStandardError $bErr
    [void]$bp.Handle
    try {
        $ifIdx = ""
        for ($i = 0; $i -lt 200; $i++) {
            if (Test-Path $bOut) {
                $txt = Get-Content -Raw $bOut -ErrorAction SilentlyContinue
                if ($txt -match 'VNET_WIRE_BRIDGE_READY IFINDEX=(\d+)') { $ifIdx = $Matches[1]; break }
            }
            if ($bp.HasExited) { break }
            Start-Sleep -Milliseconds 100
        }
        if (-not $ifIdx) {
            $err = if (Test-Path $bErr) { Get-Content -Raw $bErr -ErrorAction SilentlyContinue } else { "" }
            throw "wire-bridge ($Tag) not ready: $err"
        }
        Write-RigLog "wire-bridge ($Tag) READY ifIndex=$ifIdx port=$WirePort pace_us=$PaceUs"

        # Ensure zero stale or static ARP entry before traffic
        Remove-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -Confirm:$false -ErrorAction SilentlyContinue
        $preNb = Get-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -ErrorAction SilentlyContinue
        if ($preNb -and $preNb.State -eq "Permanent") {
            throw "Unexpected Permanent ARP entry before traffic for $PeerIp"
        }

        if ($role -eq "B") {
            # Disposable guest VM ONLY: allow inbound UDP 19101 (data) and 19103 (control)
            foreach ($p in @(19101, 19103)) {
                $ruleName = "PLVNetUdp_${Tag}_$p"
                Remove-NetFirewallRule -DisplayName $ruleName -ErrorAction SilentlyContinue | Out-Null
                New-NetFirewallRule -DisplayName $ruleName -Direction Inbound -Protocol UDP -LocalPort $p -Action Allow | Out-Null
            }

            $jsonl = Join-Path $resDir "recv-$Tag.jsonl"
            $rxOut = Join-Path $resDir "recv-$Tag-stdout.txt"
            $rxErr = Join-Path $resDir "recv-$Tag-stderr.txt"
            Remove-Item -Force -ErrorAction SilentlyContinue $jsonl, $rxOut, $rxErr

            # Start data receiver FIRST so UDP 19101 is bound before answering READY!
            $rxArgStr = "--json receive `"udp:${PeerIp}:19102?local_bind=${LocalIp}&local_port=19101`" --count 1000 --idle-timeout-ms 8000 --timeout 90000 --out-jsonl `"$jsonl`""
            $rxProc = Start-Process -FilePath $plCli -ArgumentList $rxArgStr -NoNewWindow -PassThru -RedirectStandardOutput $rxOut -RedirectStandardError $rxErr
            [void]$rxProc.Handle

            $bound = $false
            for ($w = 0; $w -lt 100; $w++) {
                if ($rxProc.HasExited) {
                    $e = if (Test-Path $rxErr) { Get-Content -Raw $rxErr -ErrorAction SilentlyContinue } else { "" }
                    throw "Guest B data receiver exited early ($Tag, rc=$($rxProc.ExitCode)): $e"
                }
                $ep = Get-NetUDPEndpoint -LocalAddress $LocalIp -LocalPort 19101 -ErrorAction SilentlyContinue
                if ($ep) { $bound = $true; break }
                Start-Sleep -Milliseconds 100
            }
            if (-not $bound) {
                Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                throw "Guest B UDP 19101 endpoint was not bound within 10s ($Tag)"
            }
            Write-RigLog "Guest B data receiver bound on ${LocalIp}:19101 ($Tag)"

            # Control handshake on port 19103 (triggers dynamic ARP and signals A that 19101 is listening)
            $hs = Invoke-Native $plCli @("--json", "receive", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", "--count", "1", "--idle-timeout-ms", "20000", "--timeout", "45000")
            if ($hs.ExitCode -ne 0) {
                Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                throw "Guest B control handshake recv failed ($Tag): $($hs.Output)"
            }
            $ack = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", "READY!", "--no-reply", "--timeout", "5000")
            if ($ack.ExitCode -ne 0) {
                Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                throw "Guest B control handshake ack failed ($Tag): $($ack.Output)"
            }
            Write-RigLog "Guest B sent READY! ($Tag)"

            if (-not $rxProc.WaitForExit(110000)) {
                Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                throw "Guest B data receiver timed out ($Tag)"
            }
            $rxProc.WaitForExit()
            $rxRc = [int]$rxProc.ExitCode
            $rxStdout = if (Test-Path $rxOut) { Get-Content -Raw $rxOut } else { "" }
            $rxStderr = if (Test-Path $rxErr) { Get-Content -Raw $rxErr -ErrorAction SilentlyContinue } else { "" }
            if (-not $IsMeasureTrial -and $rxRc -ne 0) {
                throw "Guest B receive failed ($Tag, rc=$rxRc): $rxStdout $rxStderr"
            }
            $rj = $null
            if ($rxStdout.Trim()) {
                try { $rj = $rxStdout | ConvertFrom-Json } catch {}
            }
            $seen = New-Object 'System.Collections.Generic.HashSet[int]'
            $minLen = 99999; $maxLen = 0
            if (Test-Path $jsonl) {
                foreach ($line in Get-Content -Path $jsonl) {
                    if (-not $line.Trim()) { continue }
                    $row = $line | ConvertFrom-Json
                    $len = [int]$row.bytes
                    if ($len -lt $minLen) { $minLen = $len }
                    if ($len -gt $maxLen) { $maxLen = $len }
                    $sq = Decode-SeqFromHex ([string]$row.payload_hex)
                    if ($sq -ge 0) { [void]$seen.Add($sq) }
                }
            }
            $missing = New-Object System.Collections.Generic.List[int]
            for ($s = 0; $s -lt 1000; $s++) { if (-not $seen.Contains($s)) { $missing.Add($s) } }

            $postNb = Get-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -ErrorAction SilentlyContinue
            $arpDyn = ($null -ne $postNb -and $postNb.State -ne "Permanent" -and $postNb.LinkLayerAddress -eq "02-50-4C-00-00-01")
            $recvCnt = if ($rj) { [int]$rj.count } else { $seen.Count }
            $trialPass = ($rxRc -eq 0 -and $recvCnt -eq 1000 -and $missing.Count -eq 0 -and $arpDyn)
            $newFailCount = if ($trialPass) { $PriorFailCount } else { $PriorFailCount + 1 }
            $stopNow = ($IsMeasureTrial -and $StopOnFailures -gt 0 -and $newFailCount -ge $StopOnFailures)
            $doneToken = if ($IsMeasureTrial) { if ($stopNow) { "DONE_STOP!" } else { "DONE_NEXT!" } } else { "DONE!" }
            for ($d = 0; $d -lt 5; $d++) {
                $null = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", $doneToken, "--no-reply", "--timeout", "5000")
                Start-Sleep -Milliseconds 350
            }
            Start-Sleep -Milliseconds 1200
            if ($DeleteJsonlOnPass -and $trialPass -and (Test-Path $jsonl)) {
                Remove-Item -Force -ErrorAction SilentlyContinue $jsonl
            }
            $tRc = if ($trialPass) { 0 } elseif ($rxRc -ne 0) { $rxRc } else { 1 }
            Write-RigLog "Guest B pass ($Tag) done: received=$recvCnt min=$minLen max=$maxLen missing=$($missing.Count) arp_dyn=$arpDyn rx_rc=$rxRc trial_rc=$tRc stop_now=$stopNow"
            return [ordered]@{
                rx_exit_code    = $rxRc
                trial_exit_code = $tRc
                passed          = [bool]$trialPass
                stop_now        = [bool]$stopNow
                received_count  = $recvCnt
                min_len         = $minLen
                max_len         = $maxLen
                sha256          = if ($rj) { [string]$rj.sha256 } else { "" }
                framed_sha256   = if ($rj) { [string]$rj.framed_sha256 } else { "" }
                missing_seqs    = @($missing)
                arp_dynamic     = [bool]$arpDyn
            }
        } else {
            # Role A: sender (allow inbound UDP 19104 for READY!/DONE! control acks inside disposable guest)
            $ruleA = "PLVNetUdp_${Tag}_19104"
            Remove-NetFirewallRule -DisplayName $ruleA -ErrorAction SilentlyContinue | Out-Null
            New-NetFirewallRule -DisplayName $ruleA -Direction Inbound -Protocol UDP -LocalPort 19104 -Action Allow | Out-Null
            $batchPath = Join-Path $env:TEMP "batch_1000_$Tag.hex"
            New-BatchHex1000 $batchPath
            $ready = $false
            for ($r = 0; $r -lt 30 -and -not $ready; $r++) {
                $hs = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19103?local_bind=${LocalIp}&local_port=19104", "READY?", "--timeout", "1500")
                if ($hs.ExitCode -eq 0 -and $hs.Output -match 'READY!') { $ready = $true; break }
                Start-Sleep -Milliseconds 500
            }
            if (-not $ready) { throw "Guest A timed out waiting for Guest B READY! ($Tag)" }
            Start-Sleep -Milliseconds 300
            $tx = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19101?local_bind=${LocalIp}&local_port=19102", "--batch-hex", $batchPath, "--pace-us", "$PaceUs", "--no-reply", "--timeout", "60000")
            if (-not $IsMeasureTrial -and $tx.ExitCode -ne 0) { throw "Guest A batch send failed ($Tag): $($tx.Output)" }
            # Wait for B's DONE! / DONE_NEXT! / DONE_STOP! ack so we do not close the L2 bridge while datagrams are still in flight
            $doneWait = Invoke-Native $plCli @("--json", "receive", "udp:${PeerIp}:19103?local_bind=${LocalIp}&local_port=19104", "--count", "1", "--idle-timeout-ms", "45000", "--timeout", "60000")
            Write-RigLog "Guest A DONE wait ($Tag): rc=$($doneWait.ExitCode)"
            if ($doneWait.ExitCode -ne 0) { throw "Guest A timed out waiting for Guest B DONE! ($Tag): $($doneWait.Output)" }
            $stopNow = ($IsMeasureTrial -and $doneWait.Output -match '444f4e455f53544f5021|DONE_STOP!')
            $tj = $null
            if ($tx.Output.Trim()) {
                try { $tj = $tx.Output | ConvertFrom-Json } catch {}
            }
            $postNb = Get-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -ErrorAction SilentlyContinue
            $arpDyn = ($null -ne $postNb -and $postNb.State -ne "Permanent" -and $postNb.LinkLayerAddress -eq "02-50-4C-00-00-02")
            Write-RigLog "Guest A pass ($Tag) done: tx_rc=$($tx.ExitCode) sent=$(if ($tj) { $tj.sent_count } else { 0 }) arp_dyn=$arpDyn stop_now=$stopNow"
            return [ordered]@{
                tx_exit_code  = [int]$tx.ExitCode
                stop_now      = [bool]$stopNow
                sent_count    = if ($tj) { [int]$tj.sent_count } else { 0 }
                total_bytes   = if ($tj) { [int64]$tj.total_bytes } else { 0 }
                sha256        = if ($tj) { [string]$tj.sha256 } else { "" }
                framed_sha256 = if ($tj) { [string]$tj.framed_sha256 } else { "" }
                arp_dynamic   = [bool]$arpDyn
            }
        }
    } finally {
        Set-Content -Path $stopFile -Value "stop" -Encoding ASCII -ErrorAction SilentlyContinue
        if (-not $bp.WaitForExit(5000)) {
            Stop-Process -Id $bp.Id -Force -ErrorAction SilentlyContinue
        }
        Remove-Item -Force -ErrorAction SilentlyContinue $stopFile
    }
}

function Invoke-MeasureQueueLoop(
    [int]$WirePort,
    [string]$LocalIp,
    [string]$PeerIp,
    [string]$MacDash,
    [int]$PaceUs = 2500,
    [int]$MaxTrials = 40,
    [int]$StopOnFailures = 5
) {
    $testExe = "C:\pl_tools\hosted_driver_load.exe"
    $plCli = "C:\pl_sdk\bin\pl-cli.exe"
    $stopFile = Join-Path $env:TEMP "pl_vnet_wire_stop_measure.flag"
    $bOut = Join-Path $resDir "wire-measure-stdout.txt"
    $bErr = Join-Path $resDir "wire-measure-stderr.txt"
    Remove-Item -Force -ErrorAction SilentlyContinue $stopFile, $bOut, $bErr

    $trials = New-Object System.Collections.Generic.List[object]
    $bp = Start-Process -FilePath $testExe `
        -ArgumentList "--vnet-wire-bridge --driver pl_vnet --guest-ip $LocalIp --mac $MacDash --wire-host 10.0.2.100 --wire-port $WirePort --duration-ms 3600000 --stop-file `"$stopFile`"" `
        -NoNewWindow -PassThru -RedirectStandardOutput $bOut -RedirectStandardError $bErr
    [void]$bp.Handle
    try {
        $ifIdx = ""
        for ($i = 0; $i -lt 200; $i++) {
            if (Test-Path $bOut) {
                $txt = Get-Content -Raw $bOut -ErrorAction SilentlyContinue
                if ($txt -match 'VNET_WIRE_BRIDGE_READY IFINDEX=(\d+)') { $ifIdx = $Matches[1]; break }
            }
            if ($bp.HasExited) { break }
            Start-Sleep -Milliseconds 100
        }
        if (-not $ifIdx) {
            $err = if (Test-Path $bErr) { Get-Content -Raw $bErr -ErrorAction SilentlyContinue } else { "" }
            throw "wire-bridge (measure) not ready: $err"
        }
        Write-RigLog "wire-bridge (measure) READY ifIndex=$ifIdx port=$WirePort pace_us=$PaceUs max_trials=$MaxTrials stop_on_failures=$StopOnFailures"

        foreach ($p in @(19101, 19103, 19104, 19105)) {
            $ruleName = "PLVNetUdp_measure_$p"
            Remove-NetFirewallRule -DisplayName $ruleName -ErrorAction SilentlyContinue | Out-Null
            New-NetFirewallRule -DisplayName $ruleName -Direction Inbound -Protocol UDP -LocalPort $p -Action Allow | Out-Null
        }

        $batchPath = Join-Path $env:TEMP "batch_1000_measure.hex"
        if ($role -eq "A") {
            New-BatchHex1000 $batchPath
        }

        $failCount = 0
        for ($t = 1; $t -le $MaxTrials; $t++) {
            $tag = ("trial_{0:D3}" -f $t)
            if ($bp.HasExited) { throw "wire-bridge (measure) exited prematurely before $tag (rc=$($bp.ExitCode))" }
            Remove-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -Confirm:$false -ErrorAction SilentlyContinue
            $preNb = Get-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -ErrorAction SilentlyContinue
            if ($preNb -and $preNb.State -eq "Permanent") {
                throw "Unexpected Permanent ARP entry before trial $t for $PeerIp"
            }

            if ($role -eq "B") {
                $jsonl = Join-Path $resDir "recv-$tag.jsonl"
                $rxOut = Join-Path $resDir "recv-$tag-stdout.txt"
                $rxErr = Join-Path $resDir "recv-$tag-stderr.txt"
                Remove-Item -Force -ErrorAction SilentlyContinue $jsonl, $rxOut, $rxErr

                $rxArgStr = "--json receive `"udp:${PeerIp}:19102?local_bind=${LocalIp}&local_port=19101`" --count 1000 --idle-timeout-ms 8000 --timeout 90000 --out-jsonl `"$jsonl`""
                $rxProc = Start-Process -FilePath $plCli -ArgumentList $rxArgStr -NoNewWindow -PassThru -RedirectStandardOutput $rxOut -RedirectStandardError $rxErr
                [void]$rxProc.Handle

                $bound = $false
                for ($w = 0; $w -lt 100; $w++) {
                    if ($rxProc.HasExited) {
                        $o = if (Test-Path $rxOut) { Get-Content -Raw $rxOut -ErrorAction SilentlyContinue } else { "" }
                        $e = if (Test-Path $rxErr) { Get-Content -Raw $rxErr -ErrorAction SilentlyContinue } else { "" }
                        throw "Guest B data receiver exited early ($tag, rc=$($rxProc.ExitCode)): stdout=$o stderr=$e"
                    }
                    $ep = Get-NetUDPEndpoint -LocalAddress $LocalIp -LocalPort 19101 -ErrorAction SilentlyContinue
                    if ($ep) { $bound = $true; break }
                    Start-Sleep -Milliseconds 100
                }
                if (-not $bound) {
                    Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                    throw "Guest B UDP 19101 endpoint was not bound within 10s ($tag)"
                }

                $hs = Invoke-Native $plCli @("--json", "receive", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", "--count", "1", "--idle-timeout-ms", "20000", "--timeout", "45000")
                if ($hs.ExitCode -ne 0) {
                    Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                    throw "Guest B control handshake recv failed ($tag): $($hs.Output)"
                }
                for ($a = 0; $a -lt 3; $a++) {
                    $ack = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", "READY!", "--no-reply", "--timeout", "5000")
                    if ($a -eq 0 -and $ack.ExitCode -ne 0) {
                        Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                        throw "Guest B control handshake ack failed ($tag): $($ack.Output)"
                    }
                    if ($a -lt 2) { Start-Sleep -Milliseconds 100 }
                }

                if (-not $rxProc.WaitForExit(110000)) {
                    Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                    throw "Guest B data receiver timed out ($tag)"
                }
                $rxProc.WaitForExit()
                $rxRc = [int]$rxProc.ExitCode
                $rxStdout = if (Test-Path $rxOut) { Get-Content -Raw $rxOut } else { "" }
                $rj = $null
                if ($rxStdout.Trim()) {
                    try { $rj = $rxStdout | ConvertFrom-Json } catch {}
                }
                $seen = New-Object 'System.Collections.Generic.HashSet[int]'
                $minLen = 99999; $maxLen = 0
                if (Test-Path $jsonl) {
                    foreach ($line in Get-Content -Path $jsonl) {
                        if (-not $line.Trim()) { continue }
                        $row = $line | ConvertFrom-Json
                        $len = [int]$row.bytes
                        if ($len -lt $minLen) { $minLen = $len }
                        if ($len -gt $maxLen) { $maxLen = $len }
                        $sq = Decode-SeqFromHex ([string]$row.payload_hex)
                        if ($sq -ge 0) { [void]$seen.Add($sq) }
                    }
                }
                $missing = New-Object System.Collections.Generic.List[int]
                for ($s = 0; $s -lt 1000; $s++) { if (-not $seen.Contains($s)) { $missing.Add($s) } }

                $postNb = Get-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -ErrorAction SilentlyContinue
                $arpDyn = ($null -ne $postNb -and $postNb.State -ne "Permanent" -and $postNb.LinkLayerAddress -eq "02-50-4C-00-00-01")
                $recvCnt = if ($rj) { [int]$rj.count } else { $seen.Count }
                $trialPass = ($rxRc -eq 0 -and $recvCnt -eq 1000 -and $missing.Count -eq 0 -and $arpDyn)
                if (-not $trialPass) { $failCount++ }
                $stopNow = ($StopOnFailures -gt 0 -and $failCount -ge $StopOnFailures)
                $doneToken = if ($stopNow) { "DONE_STOP!" } else { "DONE_NEXT!" }

                # Send TRIAL_END:<t> strictly BEFORE DONE_NEXT!/DONE_STOP! so bridge snapshots this trial cleanly
                for ($m = 0; $m -lt 2; $m++) {
                    $null = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19105?local_bind=${LocalIp}&local_port=19103", "TRIAL_END:$t", "--no-reply", "--timeout", "5000")
                    if ($m -eq 0) { Start-Sleep -Milliseconds 50 }
                }
                for ($d = 0; $d -lt 5; $d++) {
                    $null = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", $doneToken, "--no-reply", "--timeout", "5000")
                    Start-Sleep -Milliseconds 350
                }
                Start-Sleep -Milliseconds 1200
                if ($trialPass -and (Test-Path $jsonl)) {
                    Remove-Item -Force -ErrorAction SilentlyContinue $jsonl
                }
                $tRc = if ($trialPass) { 0 } elseif ($rxRc -ne 0) { $rxRc } else { 1 }
                Write-RigLog "Guest B measure ($tag) done: recv=$recvCnt missing=$($missing.Count) arp_dyn=$arpDyn pass=$trialPass fails=$failCount stop=$stopNow"
                $trials.Add([ordered]@{
                    trial           = $t
                    rx_exit_code    = $rxRc
                    trial_exit_code = $tRc
                    passed          = [bool]$trialPass
                    stop_now        = [bool]$stopNow
                    received_count  = $recvCnt
                    min_len         = $minLen
                    max_len         = $maxLen
                    sha256          = if ($rj) { [string]$rj.sha256 } else { "" }
                    framed_sha256   = if ($rj) { [string]$rj.framed_sha256 } else { "" }
                    missing_seqs    = @($missing)
                    arp_dynamic     = [bool]$arpDyn
                })
                if ($stopNow) {
                    Write-RigLog "Stopping measure_queue loop early at trial $t (stop_on_failures=$StopOnFailures)"
                    break
                }
            } else {
                $ready = $false
                for ($r = 0; $r -lt 30 -and -not $ready; $r++) {
                    $hs = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19103?local_bind=${LocalIp}&local_port=19104", "READY?", "--timeout", "1500")
                    if ($hs.ExitCode -eq 0 -and $hs.Output -match '524541445921|READY!') { $ready = $true; break }
                    Start-Sleep -Milliseconds 500
                }
                if (-not $ready) { throw "Guest A timed out waiting for Guest B READY! ($tag)" }
                Start-Sleep -Milliseconds 300
                $tx = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19101?local_bind=${LocalIp}&local_port=19102", "--batch-hex", $batchPath, "--pace-us", "$PaceUs", "--no-reply", "--timeout", "90000")
                if ($bp.HasExited) { throw "wire-bridge (measure) exited during $tag send (rc=$($bp.ExitCode))" }
                if ($tx.ExitCode -ne 0) { Write-RigLog "Guest A send non-zero ($tag, rc=$($tx.ExitCode)): $($tx.Output.Trim())" }
                $doneWait = Invoke-Native $plCli @("--json", "receive", "udp:${PeerIp}:19103?local_bind=${LocalIp}&local_port=19104", "--count", "1", "--idle-timeout-ms", "45000", "--timeout", "60000")
                if ($doneWait.ExitCode -ne 0) { throw "Guest A timed out waiting for Guest B DONE! ($tag): $($doneWait.Output)" }
                $stopNow = ($doneWait.Output -match '444f4e455f53544f5021|DONE_STOP!')
                $tj = $null
                if ($tx.Output.Trim()) {
                    try { $tj = $tx.Output | ConvertFrom-Json } catch {}
                }
                $postNb = Get-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -ErrorAction SilentlyContinue
                $arpDyn = ($null -ne $postNb -and $postNb.State -ne "Permanent" -and $postNb.LinkLayerAddress -eq "02-50-4C-00-00-02")
                Write-RigLog "Guest A measure ($tag) done: tx_rc=$($tx.ExitCode) sent=$(if ($tj) { $tj.sent_count } else { 0 }) arp_dyn=$arpDyn stop=$stopNow"
                $trials.Add([ordered]@{
                    trial         = $t
                    tx_exit_code  = [int]$tx.ExitCode
                    stop_now      = [bool]$stopNow
                    sent_count    = if ($tj) { [int]$tj.sent_count } else { 0 }
                    total_bytes   = if ($tj) { [int64]$tj.total_bytes } else { 0 }
                    sha256        = if ($tj) { [string]$tj.sha256 } else { "" }
                    framed_sha256 = if ($tj) { [string]$tj.framed_sha256 } else { "" }
                    arp_dynamic   = [bool]$arpDyn
                })
                if ($stopNow) {
                    Write-RigLog "Stopping measure_queue loop early at trial $t (stop_on_failures=$StopOnFailures)"
                    break
                }
                Start-Sleep -Milliseconds 3500
            }
        }
    } finally {
        Set-Content -Path $stopFile -Value "stop" -Encoding ASCII -ErrorAction SilentlyContinue
        if (-not $bp.WaitForExit(5000)) {
            Stop-Process -Id $bp.Id -Force -ErrorAction SilentlyContinue
        }
        Remove-Item -Force -ErrorAction SilentlyContinue $stopFile
    }
    return ,$trials.ToArray()
}

function Get-VNetDiagSnapshot([int]$IfIndex, [string]$PeerIp) {
    $snap = [ordered]@{
        sent_unicast       = $null
        sent_broadcast     = $null
        sent_multicast     = $null
        outbound_discarded = $null
        outbound_errors    = $null
        recv_unicast       = $null
        recv_discarded     = $null
        recv_errors        = $null
        neighbor_state     = ""
        neighbor_mac       = ""
        udp_sent           = $null
        udp_recv           = $null
        udp_no_ports       = $null
        udp_recv_errors    = $null
    }
    try {
        $ad = Get-NetAdapter -InterfaceIndex $IfIndex -ErrorAction SilentlyContinue
        if ($ad) {
            $st = Get-NetAdapterStatistics -Name $ad.Name -ErrorAction SilentlyContinue
            if ($st) {
                $snap.sent_unicast = [int64]$st.SentUnicastPackets
                $snap.sent_broadcast = [int64]$st.SentBroadcastPackets
                $snap.sent_multicast = [int64]$st.SentMulticastPackets
                $snap.outbound_discarded = [int64]$st.OutboundDiscardedPackets
                $snap.outbound_errors = [int64]$st.OutboundPacketErrors
                $snap.recv_unicast = [int64]$st.ReceivedUnicastPackets
                $snap.recv_discarded = [int64]$st.ReceivedDiscardedPackets
                $snap.recv_errors = [int64]$st.ReceivedPacketErrors
            }
        }
    } catch {}
    try {
        $nb = Get-NetNeighbor -InterfaceIndex $IfIndex -IPAddress $PeerIp -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($nb) {
            $snap.neighbor_state = [string]$nb.State
            $snap.neighbor_mac = [string]$nb.LinkLayerAddress
        }
    } catch {}
    try {
        $us = (Invoke-Native "netsh.exe" @("interface", "ipv4", "show", "udpstats")).Output
        if ($us -match '(?im)Datagrams\s+Received\s*:\s*(\d+)') { $snap.udp_recv = [int64]$Matches[1] }
        if ($us -match '(?im)No\s+Ports\s*:\s*(\d+)') { $snap.udp_no_ports = [int64]$Matches[1] }
        if ($us -match '(?im)Receive\s+Errors\s*:\s*(\d+)') { $snap.udp_recv_errors = [int64]$Matches[1] }
        if ($us -match '(?im)Datagrams\s+Sent\s*:\s*(\d+)') { $snap.udp_sent = [int64]$Matches[1] }
    } catch {}
    return $snap
}

function Get-VNetDiagDelta($Pre, $Post) {
    $fields = @(
        "sent_unicast", "sent_broadcast", "sent_multicast",
        "outbound_discarded", "outbound_errors",
        "recv_unicast", "recv_discarded", "recv_errors",
        "udp_sent", "udp_recv", "udp_no_ports", "udp_recv_errors"
    )
    $d = [ordered]@{}
    foreach ($f in $fields) {
        if ($null -ne $Pre[$f] -and $null -ne $Post[$f]) {
            $d[$f] = ([int64]$Post[$f] - [int64]$Pre[$f])
        } else {
            $d[$f] = $null
        }
    }
    $d["neighbor_state_pre"] = [string]$Pre["neighbor_state"]
    $d["neighbor_state_post"] = [string]$Post["neighbor_state"]
    $d["neighbor_mac_post"] = [string]$Post["neighbor_mac"]
    return $d
}

function Invoke-BidiReorderPass([string]$Tag, [int]$WirePort, [string]$LocalIp, [string]$PeerIp, [string]$MacDash, [int]$PaceUs = 2500, [bool]$RecordLoss = $false) {
    # With $RecordLoss, lost datagrams are part of the result instead of an error, so that both guests stay in step.
    $testExe = "C:\pl_tools\hosted_driver_load.exe"
    $plCli = "C:\pl_sdk\bin\pl-cli.exe"
    $stopFile = Join-Path $env:TEMP "pl_vnet_wire_stop_$Tag.flag"
    $bOut = Join-Path $resDir "wire-$Tag-stdout.txt"
    $bErr = Join-Path $resDir "wire-$Tag-stderr.txt"
    Remove-Item -Force -ErrorAction SilentlyContinue $stopFile, $bOut, $bErr

    $bidiOut = $null
    $bp = Start-Process -FilePath $testExe `
        -ArgumentList "--vnet-wire-bridge --driver pl_vnet --guest-ip $LocalIp --mac $MacDash --wire-host 10.0.2.100 --wire-port $WirePort --duration-ms 240000 --stop-file `"$stopFile`"" `
        -NoNewWindow -PassThru -RedirectStandardOutput $bOut -RedirectStandardError $bErr
    [void]$bp.Handle
    try {
        $ifIdx = ""
        for ($i = 0; $i -lt 200; $i++) {
            if (Test-Path $bOut) {
                $txt = Get-Content -Raw $bOut -ErrorAction SilentlyContinue
                if ($txt -match 'VNET_WIRE_BRIDGE_READY IFINDEX=(\d+)') { $ifIdx = $Matches[1]; break }
            }
            if ($bp.HasExited) { break }
            Start-Sleep -Milliseconds 100
        }
        if (-not $ifIdx) {
            $err = if (Test-Path $bErr) { Get-Content -Raw $bErr -ErrorAction SilentlyContinue } else { "" }
            throw "wire-bridge ($Tag) not ready: $err"
        }
        Write-RigLog "wire-bridge ($Tag) READY ifIndex=$ifIdx port=$WirePort pace_us=$PaceUs"

        Remove-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -Confirm:$false -ErrorAction SilentlyContinue
        foreach ($p in @(19101, 19103, 19104, 19201)) {
            $ruleName = "PLVNetUdp_${Tag}_$p"
            Remove-NetFirewallRule -DisplayName $ruleName -ErrorAction SilentlyContinue | Out-Null
            New-NetFirewallRule -DisplayName $ruleName -Direction Inbound -Protocol UDP -LocalPort $p -Action Allow | Out-Null
        }

        $rxLocalPort = if ($role -eq "B") { 19101 } else { 19201 }
        $rxPeerPort  = if ($role -eq "B") { 19102 } else { 19202 }
        $txLocalPort = if ($role -eq "A") { 19102 } else { 19202 }
        $txPeerPort  = if ($role -eq "A") { 19101 } else { 19201 }
        $expectedPeerMac = if ($role -eq "A") { "02-50-4C-00-00-02" } else { "02-50-4C-00-00-01" }

        $jsonl = Join-Path $resDir "recv-$Tag.jsonl"
        $rxOut = Join-Path $resDir "recv-$Tag-stdout.txt"
        $rxErr = Join-Path $resDir "recv-$Tag-stderr.txt"
        Remove-Item -Force -ErrorAction SilentlyContinue $jsonl, $rxOut, $rxErr

        $rxArgStr = "--json receive `"udp:${PeerIp}:${rxPeerPort}?local_bind=${LocalIp}&local_port=${rxLocalPort}`" --count 1000 --idle-timeout-ms 8000 --timeout 90000 --out-jsonl `"$jsonl`""
        $rxProc = Start-Process -FilePath $plCli -ArgumentList $rxArgStr -NoNewWindow -PassThru -RedirectStandardOutput $rxOut -RedirectStandardError $rxErr
        [void]$rxProc.Handle

        $bound = $false
        for ($w = 0; $w -lt 100; $w++) {
            if ($rxProc.HasExited) {
                $o = if (Test-Path $rxOut) { Get-Content -Raw $rxOut -ErrorAction SilentlyContinue } else { "" }
                $e = if (Test-Path $rxErr) { Get-Content -Raw $rxErr -ErrorAction SilentlyContinue } else { "" }
                throw "Guest $role bidi receiver exited early ($Tag, rc=$($rxProc.ExitCode)): stdout=$o stderr=$e"
            }
            $ep = Get-NetUDPEndpoint -LocalAddress $LocalIp -LocalPort $rxLocalPort -ErrorAction SilentlyContinue
            if ($ep) { $bound = $true; break }
            Start-Sleep -Milliseconds 100
        }
        if (-not $bound) {
            Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
            throw "Guest $role UDP $rxLocalPort not bound within 10s ($Tag)"
        }
        Write-RigLog "Guest $role bidi receiver bound on ${LocalIp}:${rxLocalPort} ($Tag)"

        $batchPath = Join-Path $env:TEMP "batch_1000_$Tag.hex"
        New-BatchHex1000 $batchPath

        if ($role -eq "A") {
            $go = $false
            for ($r = 0; $r -lt 40 -and -not $go; $r++) {
                $hs = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19103?local_bind=${LocalIp}&local_port=19104", "BIDI_READY?", "--timeout", "1500")
                if ($hs.ExitCode -eq 0 -and $hs.Output -match '424944495f474f21|BIDI_GO!') { $go = $true; break }
                Start-Sleep -Milliseconds 400
            }
            if (-not $go) {
                Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                throw "Guest A timed out waiting for BIDI_GO! ($Tag)"
            }
        } else {
            $hs = Invoke-Native $plCli @("--json", "receive", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", "--count", "1", "--idle-timeout-ms", "20000", "--timeout", "45000")
            if ($hs.ExitCode -ne 0) {
                Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                throw "Guest B timed out waiting for BIDI_READY? ($Tag): $($hs.Output)"
            }
            # Discard passively learned Stale neighbor entry from BIDI_READY? so BIDI_GO! resolves A into Reachable.
            Remove-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -Confirm:$false -ErrorAction SilentlyContinue
            $ack = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", "BIDI_GO!", "--no-reply", "--timeout", "5000")
            if ($ack.ExitCode -ne 0) {
                Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
                throw "Guest B failed sending BIDI_GO! ($Tag): $($ack.Output)"
            }
            for ($g = 0; $g -lt 3; $g++) {
                Start-Sleep -Milliseconds 100
                $null = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", "BIDI_GO!", "--no-reply", "--timeout", "5000")
            }
        }
        Write-RigLog "Guest $role bidi start synchronized ($Tag)"
        $diagPre = Get-VNetDiagSnapshot ([int]$ifIdx) $PeerIp

        $sendStartUtc = [DateTime]::UtcNow.ToString("o")
        $tx = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:${txPeerPort}?local_bind=${LocalIp}&local_port=${txLocalPort}", "--batch-hex", $batchPath, "--pace-us", "$PaceUs", "--no-reply", "--timeout", "90000")
        $sendEndUtc = [DateTime]::UtcNow.ToString("o")
        if ($tx.ExitCode -ne 0) {
            Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
            throw "Guest $role bidi send failed ($Tag): $($tx.Output)"
        }

        if (-not $rxProc.WaitForExit(110000)) {
            Stop-Process -Id $rxProc.Id -Force -ErrorAction SilentlyContinue
            throw "Guest $role bidi receiver timed out ($Tag)"
        }
        $rxProc.WaitForExit()
        $diagPost = Get-VNetDiagSnapshot ([int]$ifIdx) $PeerIp
        $netStatsDelta = Get-VNetDiagDelta $diagPre $diagPost
        Write-RigLog "Guest $role bidi net_stats ($Tag): tx_uni=$($netStatsDelta.sent_unicast) out_disc=$($netStatsDelta.outbound_discarded) out_err=$($netStatsDelta.outbound_errors) rx_uni=$($netStatsDelta.recv_unicast) rx_disc=$($netStatsDelta.recv_discarded) rx_err=$($netStatsDelta.recv_errors) udp_tx=$($netStatsDelta.udp_sent) udp_rx=$($netStatsDelta.udp_recv) udp_err=$($netStatsDelta.udp_recv_errors) nb=$($netStatsDelta.neighbor_state_pre)->$($netStatsDelta.neighbor_state_post)"
        $rxStdout = if (Test-Path $rxOut) { Get-Content -Raw $rxOut } else { "" }
        $rxStderr = if (Test-Path $rxErr) { Get-Content -Raw $rxErr -ErrorAction SilentlyContinue } else { "" }
        if ($rxProc.ExitCode -ne 0 -and -not $RecordLoss) {
            throw "Guest $role bidi receive failed ($Tag, rc=$($rxProc.ExitCode)): $rxStdout $rxStderr"
        }

        if ($role -eq "A") {
            $acked = $false
            for ($d = 0; $d -lt 20 -and -not $acked; $d++) {
                $dw = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19103?local_bind=${LocalIp}&local_port=19104", "BIDI_DONE?", "--timeout", "2000")
                if ($dw.ExitCode -eq 0 -and $dw.Output -match '424944495f444f4e455f41434b21|BIDI_DONE_ACK!') { $acked = $true; break }
                Start-Sleep -Milliseconds 300
            }
            if (-not $acked) { throw "Guest A timed out waiting for BIDI_DONE_ACK! ($Tag)" }
        } else {
            $dw = Invoke-Native $plCli @("--json", "receive", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", "--count", "1", "--idle-timeout-ms", "45000", "--timeout", "60000")
            if ($dw.ExitCode -ne 0) { throw "Guest B timed out waiting for BIDI_DONE? ($Tag): $($dw.Output)" }
            for ($d = 0; $d -lt 5; $d++) {
                $null = Invoke-Native $plCli @("--json", "send", "udp:${PeerIp}:19104?local_bind=${LocalIp}&local_port=19103", "BIDI_DONE_ACK!", "--no-reply", "--timeout", "5000")
                Start-Sleep -Milliseconds 250
            }
            Start-Sleep -Milliseconds 1000
        }

        $tj = $tx.Output | ConvertFrom-Json
        $rj = if ($RecordLoss) { try { $rxStdout | ConvertFrom-Json } catch { $null } } else { $rxStdout | ConvertFrom-Json }
        $seenSeqs = New-Object System.Collections.Generic.List[int]
        $seenSet = New-Object 'System.Collections.Generic.HashSet[int]'
        $bySeq = @{}
        $minLen = 99999; $maxLen = 0
        if (Test-Path $jsonl) {
            foreach ($line in Get-Content -Path $jsonl) {
                if (-not $line.Trim()) { continue }
                $row = $line | ConvertFrom-Json
                $len = [int]$row.bytes
                if ($len -lt $minLen) { $minLen = $len }
                if ($len -gt $maxLen) { $maxLen = $len }
                $ph = [string]$row.payload_hex
                $sq = Decode-SeqFromHex $ph
                if ($sq -ge 0) {
                    $seenSeqs.Add([int]$sq)
                    [void]$seenSet.Add([int]$sq)
                    $bySeq[[int]$sq] = (ConvertFrom-HexToBytes $ph)
                }
            }
        }
        $missing = New-Object System.Collections.Generic.List[int]
        for ($s = 0; $s -lt 1000; $s++) { if (-not $seenSet.Contains($s)) { $missing.Add($s) } }
        $sortedFramedSha = Compute-SortedFramedSha256 $bySeq
        $swappedPairs = Find-InversionPairs ($seenSeqs.ToArray())

        $postNb = Get-NetNeighbor -InterfaceIndex ([int]$ifIdx) -IPAddress $PeerIp -ErrorAction SilentlyContinue
        $arpDyn = ($null -ne $postNb -and $postNb.State -ne "Permanent" -and $postNb.LinkLayerAddress -eq $expectedPeerMac)
        Write-RigLog "Guest $role bidi pass ($Tag) done: sent=$($tj.sent_count) recv=$($rj.count) missing=$($missing.Count) swaps=$($swappedPairs.Count) arp_dyn=$arpDyn"
        $bidiOut = [ordered]@{
            arp_dynamic     = [bool]$arpDyn
            net_stats_delta = $netStatsDelta
            tx = [ordered]@{
                sent_count     = [int]$tj.sent_count
                total_bytes    = [int64]$tj.total_bytes
                sha256         = [string]$tj.sha256
                framed_sha256  = [string]$tj.framed_sha256
                send_start_utc = $sendStartUtc
                send_end_utc   = $sendEndUtc
            }
            rx = [ordered]@{
                received_count         = $(if ($RecordLoss) { $seenSeqs.Count } else { [int]$rj.count })
                min_len                = $minLen
                max_len                = $maxLen
                arrival_sha256         = [string]$rj.sha256
                arrival_framed_sha256  = [string]$rj.framed_sha256
                sorted_framed_sha256   = $sortedFramedSha
                missing_seqs           = $missing.ToArray()
                observed_swapped_pairs = $swappedPairs.ToArray()
            }
        }
    } finally {
        Set-Content -Path $stopFile -Value "stop" -Encoding ASCII -ErrorAction SilentlyContinue
        if (-not $bp.WaitForExit(5000)) {
            Stop-Process -Id $bp.Id -Force -ErrorAction SilentlyContinue
        }
        Remove-Item -Force -ErrorAction SilentlyContinue $stopFile
    }
    return $bidiOut
}

try {
    if ($role -eq "BASE") {
        New-Item -ItemType Directory -Force -Path "C:\pl_tools", "C:\pl_drivers\pl_vnet", "C:\pl_sdk\bin" | Out-Null
        Copy-Item (Join-Path $plioRoot "tools\hosted_driver_load.exe") "C:\pl_tools\hosted_driver_load.exe" -Force
        Copy-Item (Join-Path $plioRoot "drivers\pl_vnet\*") "C:\pl_drivers\pl_vnet\" -Force
        Copy-Item (Join-Path $plioRoot "sdk\pl-cli.exe") "C:\pl_sdk\bin\pl-cli.exe" -Force

        # Ephemeral throwaway code-signing cert (private key deleted before base shutdown)
        $certWork = "C:\pl_cert_tmp"
        New-Item -ItemType Directory -Force -Path $certWork | Out-Null
        $cerPath = Join-Path $certWork "guest_throwaway.cer"
        $certThumb = $null
        try {
            $cryptSvc = Get-Service -Name "CryptSvc" -ErrorAction SilentlyContinue
            if ($cryptSvc -and $cryptSvc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Running) {
                Start-Service -Name "CryptSvc" -ErrorAction SilentlyContinue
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
            foreach ($t in @("C:\pl_drivers\pl_vnet\pl_vnet.sys", "C:\pl_drivers\pl_vnet\pl_vnet.cat")) {
                $sigRes = Set-AuthenticodeSignature -FilePath $t -Certificate $cert -HashAlgorithm SHA256
                if ($sigRes.Status -ne [System.Management.Automation.SignatureStatus]::Valid) {
                    throw "Set-AuthenticodeSignature failed on ${t}: $($sigRes.Status) $($sigRes.StatusMessage)"
                }
            }
        } finally {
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

        $bcdRes = Invoke-Native "bcdedit.exe" @("/set", "testsigning", "on")
        if ($bcdRes.ExitCode -ne 0) { throw "bcdedit /set testsigning on failed: $($bcdRes.Output)" }

        $wdfRegPath = "HKLM:\SYSTEM\CurrentControlSet\Services\pl_vnet\Parameters\Wdf"
        New-Item -Path $wdfRegPath -Force | Out-Null
        Set-ItemProperty -Path $wdfRegPath -Name "VerifierOn" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "VerboseOn" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "VerifyDownLevel" -Value 1 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "DbgBreakOnError" -Value 0 -Type DWord -Force
        Set-ItemProperty -Path $wdfRegPath -Name "EnhancedVerifierOptions" -Value 1 -Type DWord -Force

        $verRes = Invoke-Native "verifier.exe" @("/standard", "/driver", "pl_vnet.sys")
        if ($verRes.ExitCode -ne 0 -and $verRes.ExitCode -ne 2) {
            throw "verifier.exe /standard failed (exit=$($verRes.ExitCode)): $($verRes.Output)"
        }

        Schedule-NextRun
        Write-RigLog "PL_TWO_GUEST_BASE_PREP_DONE"
        Flush-PlioVolume
        & shutdown.exe /s /t 0
        Start-Sleep -Seconds 30
        exit 0
    }

    # Roles A & B: verify TESTSIGNING enabled and install/start pl_vnet under Driver Verifier
    $os = Get-CimInstance Win32_OperatingSystem
    $startOpts = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Control" -ErrorAction SilentlyContinue).SystemStartOptions
    if ("$startOpts" -notmatch 'TESTSIGNING') {
        throw "TESTSIGNING not active on role $role (SystemStartOptions=$startOpts)"
    }
    $infPath = "C:\pl_drivers\pl_vnet\pl_vnet.inf"
    $pnpRes = Invoke-Native "pnputil.exe" @("/add-driver", $infPath, "/install")
    Write-RigLog "pnputil pl_vnet exit=$($pnpRes.ExitCode)"
    if ($pnpRes.ExitCode -ne 0 -and $pnpRes.ExitCode -ne 3010) {
        throw "pnputil /add-driver failed (exit=$($pnpRes.ExitCode)): $($pnpRes.Output)"
    }
    $instRes = Invoke-Native "C:\pl_tools\hosted_driver_load.exe" @("--install-and-test", "--driver", "pl_vnet", "--inf", $infPath)
    Set-Content -Path (Join-Path $resDir "install-pl_vnet.json") -Value $instRes.Output.Trim() -Encoding UTF8
    if ($instRes.ExitCode -ne 0) {
        throw "hosted_driver_load --install-and-test failed (exit=$($instRes.ExitCode)): $($instRes.Output)"
    }
    $instObj = $instRes.Output.Trim() | ConvertFrom-Json
    if (-not ($instObj.started -and $instObj.hello_ok -and $instObj.extra_ok -and ($instObj.problem_number -eq 0))) {
        throw "pl_vnet install gate failed: $($instRes.Output)"
    }

    if ($role -eq "B") {
        Set-GuestBMacOverride
    }

    $localIp = if ($role -eq "A") { "192.0.2.2" } else { "192.0.2.3" }
    $peerIp  = if ($role -eq "A") { "192.0.2.3" } else { "192.0.2.2" }
    $macDash = if ($role -eq "A") { "02-50-4C-00-00-01" } else { "02-50-4C-00-00-02" }
    $paceUs = if ($null -ne $meta.pace_us) { [int]$meta.pace_us } else { 2500 }
    $mode = if ($meta.mode) { [string]$meta.mode } else { "standard" }
    $maxTrials = if ($null -ne $meta.max_trials) { [int]$meta.max_trials } else { 1 }
    $stopOnFailures = if ($null -ne $meta.stop_on_failures) { [int]$meta.stop_on_failures } else { 0 }

    if ($mode -eq "two_way_repeat") {
        $passes = @()
        for ($n = 1; $n -le $maxTrials; $n++) {
            try {
                $res = Invoke-BidiReorderPass "two_way_$n" ([int]$meta.bidi_port + 10 * ($n - 1)) $localIp $peerIp $macDash -PaceUs $paceUs -RecordLoss $true
                $passes += [ordered]@{ pass = $n; error = $null; result = $res }
            } catch {
                Write-RigLog "two-way pass $n was not completed: $($_.Exception.Message)"
                $passes += [ordered]@{ pass = $n; error = $_.Exception.Message; result = $null }
            }
        }

        $vqPost = (Invoke-Native "verifier.exe" @("/query")).Output
        Set-Content -Path (Join-Path $resDir "verifier-query-post.txt") -Value $vqPost -Encoding UTF8
        $postParsed = Parse-VerifierQuery $vqPost "pl_vnet.sys"
        $null = Invoke-Native "C:\pl_tools\hosted_driver_load.exe" @("--remove", "--driver", "pl_vnet")
        $summary = [ordered]@{
            role               = $role
            mode               = "two_way_repeat"
            pace_us            = $paceUs
            status             = "pass"
            verifier_active    = [bool]($postParsed.flags_nonzero -and $postParsed.driver_listed)
            verifier_flags_hex = $postParsed.flags_hex
            minidump_count     = @(Get-ChildItem -Path (Join-Path $env:SystemRoot "Minidump") -Filter "*.dmp" -ErrorAction SilentlyContinue).Count
            passes             = @($passes)
        }
        Set-Content -Path (Join-Path $resDir "summary.json") -Value ($summary | ConvertTo-Json -Depth 8) -Encoding UTF8
        Write-RigLog "PL_TWO_GUEST_${role}_TWO_WAY_REPEAT_DONE passes=$($passes.Count)"
    } elseif ($mode -eq "measure_queue") {
        $trials = Invoke-MeasureQueueLoop ([int]$meta.clean_port) $localIp $peerIp $macDash -PaceUs $paceUs -MaxTrials $maxTrials -StopOnFailures $stopOnFailures

        $vqPost = (Invoke-Native "verifier.exe" @("/query")).Output
        Set-Content -Path (Join-Path $resDir "verifier-query-post.txt") -Value $vqPost -Encoding UTF8
        $postParsed = Parse-VerifierQuery $vqPost "pl_vnet.sys"

        $remRes = Invoke-Native "C:\pl_tools\hosted_driver_load.exe" @("--remove", "--driver", "pl_vnet")
        Write-RigLog "hosted_driver_load --remove exit=$($remRes.ExitCode)"

        $minidumps = @(Get-ChildItem -Path (Join-Path $env:SystemRoot "Minidump") -Filter "*.dmp" -ErrorAction SilentlyContinue).Count

        $summary = [ordered]@{
            role                     = $role
            mode                     = "measure_queue"
            pace_us                  = $paceUs
            max_trials               = $maxTrials
            stop_on_failures         = $stopOnFailures
            status                   = "pass"
            verifier_active          = [bool]($postParsed.flags_nonzero -and $postParsed.driver_listed)
            verifier_flags_hex       = $postParsed.flags_hex
            verifier_summary_nonzero = [bool]$postParsed.summary_nonzero
            verifier_load_count      = $postParsed.load_count
            verifier_unload_count    = $postParsed.unload_count
            verifier_counters        = $postParsed.counters
            minidump_count           = $minidumps
            trials                   = @($trials)
        }
        Set-Content -Path (Join-Path $resDir "summary.json") -Value ($summary | ConvertTo-Json -Depth 8) -Encoding UTF8
        Write-RigLog "PL_TWO_GUEST_${role}_MEASURE_DONE trials=$($trials.Count) dv=$($postParsed.flags_hex) summary_nz=$($postParsed.summary_nonzero)"
    } else {
        $cleanRes = Invoke-BridgePass "clean" ([int]$meta.clean_port) $localIp $peerIp $macDash -PaceUs $paceUs -KeepIp $true
        $lossRes  = Invoke-BridgePass "loss5" ([int]$meta.loss_port)  $localIp $peerIp $macDash -PaceUs $paceUs -KeepIp $true
        $bidiRes  = Invoke-BidiReorderPass "bidi_reorder" ([int]$meta.bidi_port) $localIp $peerIp $macDash -PaceUs $paceUs

        $vqPost = (Invoke-Native "verifier.exe" @("/query")).Output
        Set-Content -Path (Join-Path $resDir "verifier-query-post.txt") -Value $vqPost -Encoding UTF8
        $postParsed = Parse-VerifierQuery $vqPost "pl_vnet.sys"

        $remRes = Invoke-Native "C:\pl_tools\hosted_driver_load.exe" @("--remove", "--driver", "pl_vnet")
        Write-RigLog "hosted_driver_load --remove exit=$($remRes.ExitCode)"

        $minidumps = @(Get-ChildItem -Path (Join-Path $env:SystemRoot "Minidump") -Filter "*.dmp" -ErrorAction SilentlyContinue).Count

        $summary = [ordered]@{
            role                     = $role
            mode                     = "standard"
            pace_us                  = $paceUs
            status                   = "pass"
            verifier_active          = [bool]($postParsed.flags_nonzero -and $postParsed.driver_listed)
            verifier_flags_hex       = $postParsed.flags_hex
            verifier_summary_nonzero = [bool]$postParsed.summary_nonzero
            verifier_load_count      = $postParsed.load_count
            verifier_unload_count    = $postParsed.unload_count
            verifier_counters        = $postParsed.counters
            minidump_count           = $minidumps
            clean                    = $cleanRes
            loss5                    = $lossRes
            bidi_reorder             = $bidiRes
        }
        Set-Content -Path (Join-Path $resDir "summary.json") -Value ($summary | ConvertTo-Json -Depth 8) -Encoding UTF8
        Write-RigLog "PL_TWO_GUEST_${role}_PASS dv=$($postParsed.flags_hex) summary_nz=$($postParsed.summary_nonzero)"
    }
} catch {
    $errSummary = [ordered]@{ role = $role; status = "fail"; error = $_.Exception.Message }
    Set-Content -Path (Join-Path $resDir "summary.json") -Value ($errSummary | ConvertTo-Json -Depth 4) -Encoding UTF8
    Write-RigLog "PL_TWO_GUEST_${role}_FAIL: $($_.Exception.Message)"
}
Flush-PlioVolume
& shutdown.exe /s /t 0
Start-Sleep -Seconds 30
