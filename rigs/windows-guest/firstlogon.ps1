$ErrorActionPreference = "Continue"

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

Write-SerialLine "PL_GUEST_FIRSTLOGON_START"

try {
    $target = $null
    for ($i = 0; $i -lt 30 -and -not $target; $i++) {
        Get-Disk -ErrorAction SilentlyContinue | ForEach-Object {
            if ($_.IsOffline) { Set-Disk -Number $_.Number -IsOffline $false -ErrorAction SilentlyContinue }
            if ($_.IsReadOnly) { Set-Disk -Number $_.Number -IsReadOnly $false -ErrorAction SilentlyContinue }
        }
        $v = Get-Volume -FileSystemLabel "PLIO" -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($v -and $v.DriveLetter) {
            $c = "$($v.DriveLetter):\scripts\guest_bootstrap.ps1"
            if (Test-Path $c) { $target = $c; break }
        }
        foreach ($code in 68..90) {
            $p = "$([char]$code):\scripts\guest_bootstrap.ps1"
            if (Test-Path $p) { $target = $p; break }
        }
        if (-not $target) { Start-Sleep -Seconds 1 }
    }

    $diskInfo = ((Get-Disk -ErrorAction SilentlyContinue | Format-Table -AutoSize | Out-String) -replace '\r?\n', ' | ').Trim()
    $volInfo = ((Get-Volume -ErrorAction SilentlyContinue | Format-Table -AutoSize | Out-String) -replace '\r?\n', ' | ').Trim()
    Write-SerialLine "PL_FIRSTLOGON_DISKS $diskInfo"
    Write-SerialLine "PL_FIRSTLOGON_VOLS $volInfo"

    if ($target) {
        Write-SerialLine "PL_GUEST_LAUNCH $target"
        $global:LASTEXITCODE = 0
        & $target
        $rc = $LASTEXITCODE
        Write-SerialLine "PL_FIRSTLOGON_RETURNED rc=$rc"
        Start-Sleep -Seconds 5
    } else {
        Write-SerialLine "PL_GUEST_FIRSTLOGON_NO_PLIO"
    }
} catch {
    Write-SerialLine ("PL_FIRSTLOGON_FATAL " + ($_.Exception.Message -replace '\r?\n', ' '))
    & shutdown.exe /s /t 0
    Start-Sleep -Seconds 30
    exit 1
}

& shutdown.exe /s /t 0
Start-Sleep -Seconds 30
