[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$PackagesDir,
    [Parameter(Mandatory = $true)]
    [string]$BuildOutDir,
    [Parameter(Mandatory = $true)]
    [string]$PackageOutDir,
    [Parameter(Mandatory = $true)]
    [string]$ReportDir,
    [string]$DriverVersion = "",
    [switch]$KeepSignedPackages = $false,
    [switch]$SkipSigning = $false,
    [string[]]$OnlyDrivers = @()
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$virtRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
if ([string]::IsNullOrWhiteSpace($DriverVersion)) {
    $cmakePath = Join-Path $virtRoot "CMakeLists.txt"
    if (-not (Test-Path $cmakePath)) {
        throw "Missing $cmakePath; cannot derive driver package version."
    }
    $cmakeContent = Get-Content -Raw $cmakePath
    if ($cmakeContent -notmatch '(?m)^\s*project\s*\(\s*PeripheralLinkVirtualization\s+VERSION\s+(\d+\.\d+\.\d+)\b') {
        throw "Failed to parse PeripheralLinkVirtualization VERSION from $cmakePath."
    }
    $DriverVersion = "$($Matches[1]).0"
}
$toolsJsonPath = Join-Path $PackagesDir "wdk-tools.json"
if (-not (Test-Path $toolsJsonPath)) {
    throw "Missing $toolsJsonPath; run restore_wdk_nuget.ps1 first."
}
$tools = Get-Content -Raw $toolsJsonPath | ConvertFrom-Json

New-Item -ItemType Directory -Force -Path $PackageOutDir, $ReportDir | Out-Null

$allDrivers = @(
    @{ name = "pl_vserial"; binary = "pl_vserial\pl_vserial.dll"; inf = "windows\serial_umdf\pl_vserial.inf"; kind = "umdf"; libver = "$($tools.umdf_version).0" },
    @{ name = "pl_vhid";    binary = "pl_vhid\pl_vhid.sys";       inf = "windows\hid_vhf\pl_vhid.inf";       kind = "kmdf"; libver = $tools.kmdf_version },
    @{ name = "pl_vnet";    binary = "pl_vnet\pl_vnet.sys";       inf = "windows\net_netadaptercx\pl_vnet.inf"; kind = "kmdf"; libver = $tools.kmdf_version },
    @{ name = "pl_vusb";    binary = "pl_vusb\pl_vusb.sys";       inf = "windows\usb_udecx\pl_vusb.inf";     kind = "kmdf"; libver = $tools.kmdf_version }
)

if ($OnlyDrivers.Count -gt 0) {
    $expandedDrivers = @($OnlyDrivers | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
    $allDrivers = @($allDrivers | Where-Object { $expandedDrivers -contains $_.name })
}

$certDir = Join-Path $env:RUNNER_TEMP "pl-ephemeral-cert"
if (Test-Path $certDir) { Remove-Item -Recurse -Force $certDir }
New-Item -ItemType Directory -Force -Path $certDir | Out-Null

$cert = $null
$certThumb = $null
$pfxPath = Join-Path $certDir "throwaway.pfx"
$cerPath = Join-Path $certDir "throwaway.cer"
$pfxPass = $null
$secPass = $null
if (-not $SkipSigning) {
    $rngBytes = New-Object byte[] 18
    [System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($rngBytes)
    $pfxPass = [System.Convert]::ToBase64String($rngBytes)
    $secPass = ConvertTo-SecureString -String $pfxPass -Force -AsPlainText
}

$results = @()
$failures = @()
try {
    if (-not $SkipSigning) {
        $cert = New-SelfSignedCertificate `
            -Type CodeSigningCert `
            -Subject "CN=PeripheralLink CI Throwaway Test Cert" `
            -KeyExportPolicy Exportable `
            -CertStoreLocation "Cert:\CurrentUser\My" `
            -NotAfter (Get-Date).AddHours(4)
        $certThumb = $cert.Thumbprint
        Export-PfxCertificate -Cert "Cert:\CurrentUser\My\$certThumb" -FilePath $pfxPath -Password $secPass | Out-Null
        Export-Certificate -Cert "Cert:\CurrentUser\My\$certThumb" -FilePath $cerPath | Out-Null
        Remove-Item "Cert:\CurrentUser\My\$certThumb" -Force
        $certThumb = $null
        Import-Certificate -FilePath $cerPath -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
    }

    foreach ($drv in $allDrivers) {
        $srcBin = Join-Path $BuildOutDir $drv.binary
        $srcInf = Join-Path $virtRoot $drv.inf
        $logPath = Join-Path $ReportDir "$($drv.name)-packaging.log"
        $logLines = New-Object System.Collections.Generic.List[string]
        $drvStatus = "pass"
        $stampStatus = "pending"
        $verMatchStatus = "pending"
        $infVerifStatus = "pending"
        $inf2CatStatus = "pending"
        $signStatus = "pending"
        $verifyStatus = "pending"
        $errMsg = ""

        try {
            if (-not (Test-Path $srcBin)) { throw "Missing built binary: $srcBin" }
            if (-not (Test-Path $srcInf)) { throw "Missing INF: $srcInf" }

            $pkgDir = Join-Path $PackageOutDir $drv.name
            if (Test-Path $pkgDir) { Remove-Item -Recurse -Force $pkgDir }
            New-Item -ItemType Directory -Force -Path $pkgDir | Out-Null

            $dstBin = Join-Path $pkgDir (Split-Path -Leaf $srcBin)
            $dstInf = Join-Path $pkgDir (Split-Path -Leaf $srcInf)
            Copy-Item -Path $srcBin -Destination $dstBin -Force
            Copy-Item -Path $srcInf -Destination $dstInf -Force

            Write-Host "=== Packaging $($drv.name) ($($drv.kind) $($drv.libver)) ==="
            $logLines.Add("=== Packaging $($drv.name) ($($drv.kind) $($drv.libver)) ===")

            $stampArgs = @("-f", $dstInf, "-a", "amd64", "-d", "*", "-v", $DriverVersion)
            if ($drv.kind -eq "umdf") {
                $stampArgs += @("-u", $drv.libver)
            } else {
                $stampArgs += @("-k", $drv.libver)
            }
            $stampOut = (& $tools.stampinf @stampArgs 2>&1 | Out-String)
            $logLines.Add("--- stampinf ---")
            $logLines.Add($stampOut.Trim())
            if ($LASTEXITCODE -ne 0) {
                $stampStatus = "fail (exit=$LASTEXITCODE)"
                throw "stampinf failed for $($drv.name):`n$stampOut"
            }
            $stampStatus = "pass"
            Write-Host $stampOut.Trim()

            $stampedContent = Get-Content -Raw $dstInf
            if ($stampedContent -notmatch "(?m)^\s*DriverVer\s*=\s*[0-9/]+,$([regex]::Escape($DriverVersion))\s*$") {
                $stampStatus = "fail (expected DriverVer=*,${DriverVersion})"
                throw "Staged INF $dstInf does not declare DriverVer with version $DriverVersion"
            }
            $verKey = if ($drv.kind -eq "umdf") { "UmdfLibraryVersion" } else { "KmdfLibraryVersion" }
            if ($stampedContent -notmatch "(?m)^\s*$verKey\s*=\s*$([regex]::Escape($drv.libver))\b") {
                $verMatchStatus = "fail (expected $verKey=$($drv.libver))"
                throw "Staged INF $dstInf does not declare $verKey = $($drv.libver)"
            }
            $verMatchStatus = "pass"

            $infVerifOut = (& $tools.infverif /v /u $dstInf 2>&1 | Out-String)
            $logLines.Add("--- infverif /v /u ---")
            $logLines.Add($infVerifOut.Trim())
            if ($LASTEXITCODE -ne 0) {
                $infVerifStatus = "fail (exit=$LASTEXITCODE)"
                throw "InfVerif (/v /u) failed for $($drv.name) (exit=$LASTEXITCODE):`n$infVerifOut"
            }
            $infVerifStatus = "pass"
            Write-Host $infVerifOut.Trim()

            $inf2CatOut = (& $tools.inf2cat /driver:$pkgDir /os:10_X64 /uselocaltime 2>&1 | Out-String)
            $logLines.Add("--- inf2cat ---")
            $logLines.Add($inf2CatOut.Trim())
            if ($LASTEXITCODE -ne 0) {
                $inf2CatStatus = "fail (exit=$LASTEXITCODE)"
                throw "Inf2Cat failed for $($drv.name) (exit=$LASTEXITCODE):`n$inf2CatOut"
            }
            $catPath = Join-Path $pkgDir "$($drv.name).cat"
            if (-not (Test-Path $catPath)) {
                $inf2CatStatus = "fail (missing cat)"
                throw "Expected catalog file not generated: $catPath"
            }
            $inf2CatStatus = "pass"
            Write-Host $inf2CatOut.Trim()

            if ($SkipSigning) {
                $signStatus = "skipped (unsigned stage)"
                $verifyStatus = "skipped"
                $logLines.Add("--- signing skipped (-SkipSigning) ---")
            }
            else {
                foreach ($signTarget in @($dstBin, $catPath)) {
                    $signOut = (& $tools.signtool sign /fd SHA256 /f $pfxPath /p $pfxPass $signTarget 2>&1 | Out-String)
                    $logLines.Add("--- signtool $(Split-Path -Leaf $signTarget) ---")
                    $logLines.Add($signOut.Trim())
                    if ($LASTEXITCODE -ne 0) {
                        $signStatus = "fail (exit=$LASTEXITCODE)"
                        throw "signtool failed on $signTarget (exit=$LASTEXITCODE):`n$signOut"
                    }
                    $sig = Get-AuthenticodeSignature -FilePath $signTarget
                    if (-not $sig.SignerCertificate -or $sig.SignerCertificate.Thumbprint -ne $cert.Thumbprint) {
                        $signStatus = "fail (thumbprint mismatch)"
                        throw "Signature thumbprint verification failed on $signTarget"
                    }
                }
                $signStatus = "pass (throwaway ephemeral cert)"

                foreach ($vCheck in @(
                    @{ label = "cat"; args = @("verify", "/v", "/pa", $catPath) },
                    @{ label = "bin"; args = @("verify", "/v", "/pa", $dstBin) },
                    @{ label = "cat+bin"; args = @("verify", "/v", "/pa", "/c", $catPath, $dstBin) }
                )) {
                    $vOut = (& $tools.signtool @($vCheck.args) 2>&1 | Out-String)
                    $logLines.Add("--- signtool verify ($($vCheck.label)) ---")
                    $logLines.Add($vOut.Trim())
                    if ($LASTEXITCODE -ne 0) {
                        $verifyStatus = "fail ($($vCheck.label) exit=$LASTEXITCODE)"
                        throw "signtool verify ($($vCheck.label)) failed (exit=$LASTEXITCODE):`n$vOut"
                    }
                }
                $verifyStatus = "pass (cat, bin, cat+bin /v /pa)"
            }
        }
        catch {
            $drvStatus = "fail"
            $errMsg = $_.Exception.Message
            $logLines.Add("ERROR: $errMsg")
            $failures += "$($drv.name): $errMsg"
            Write-Host "::error::$($drv.name): $errMsg"
        }
        finally {
            Set-Content -Path $logPath -Value ($logLines -join "`r`n") -Encoding UTF8
        }

        $results += [PSCustomObject]@{
            driver         = $drv.name
            kind           = $drv.kind
            wdf_version    = $drv.libver
            status         = $drvStatus
            stampinf       = $stampStatus
            wdf_ver_match  = $verMatchStatus
            infverif_u     = $infVerifStatus
            inf2cat        = $inf2CatStatus
            test_signed     = $signStatus
            signtool_verify = $verifyStatus
            cert_thumb      = if ($cert) { $cert.Thumbprint } else { "" }
            error           = $errMsg
        }
    }

    $summary = [PSCustomObject]@{
        status        = if ($failures.Count -eq 0) { "pass" } else { "fail" }
        driver_ver    = $DriverVersion
        wdk_package   = $tools.wdk_package
        drivers       = $results
    }
    $summaryPath = Join-Path $ReportDir "packaging-summary.json"
    $summary | ConvertTo-Json -Depth 5 | Set-Content -Path $summaryPath -Encoding UTF8
    Write-Host "Packaging & test-signing summary written to $summaryPath"
    if ($failures.Count -gt 0) {
        throw "Driver packaging failed for $($failures.Count) driver(s):`n$($failures -join "`n")"
    }
}
finally {
    if ($certThumb -and (Test-Path "Cert:\CurrentUser\My\$certThumb")) {
        Remove-Item "Cert:\CurrentUser\My\$certThumb" -Force -ErrorAction SilentlyContinue
    }
    if ($cert -and $cert.Thumbprint -and (Test-Path "Cert:\LocalMachine\Root\$($cert.Thumbprint)")) {
        Remove-Item "Cert:\LocalMachine\Root\$($cert.Thumbprint)" -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path $pfxPath) { Remove-Item $pfxPath -Force -ErrorAction SilentlyContinue }
    if (-not $KeepSignedPackages -and -not $SkipSigning) {
        if (Test-Path $PackageOutDir) { Remove-Item -Recurse -Force $PackageOutDir -ErrorAction SilentlyContinue }
        if (Test-Path $certDir) { Remove-Item -Recurse -Force $certDir -ErrorAction SilentlyContinue }
    }
    elseif ($SkipSigning -and (Test-Path $certDir)) {
        Remove-Item -Recurse -Force $certDir -ErrorAction SilentlyContinue
    }
}
