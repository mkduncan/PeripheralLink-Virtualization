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
    [string]$DriverVersion = "0.2.0.0",
    [switch]$KeepSignedPackages = $false,
    [string[]]$OnlyDrivers = @()
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$virtRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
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
    $allDrivers = @($allDrivers | Where-Object { $OnlyDrivers -contains $_.name })
}

$certDir = Join-Path $env:RUNNER_TEMP "pl-ephemeral-cert"
if (Test-Path $certDir) { Remove-Item -Recurse -Force $certDir }
New-Item -ItemType Directory -Force -Path $certDir | Out-Null

$certThumb = $null
$pfxPath = Join-Path $certDir "throwaway.pfx"
$cerPath = Join-Path $certDir "throwaway.cer"
$rngBytes = New-Object byte[] 18
[System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($rngBytes)
$pfxPass = [System.Convert]::ToBase64String($rngBytes)
$secPass = ConvertTo-SecureString -String $pfxPass -Force -AsPlainText

$results = @()
try {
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

    foreach ($drv in $allDrivers) {
        $srcBin = Join-Path $BuildOutDir $drv.binary
        $srcInf = Join-Path $virtRoot $drv.inf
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

        $stampArgs = @("-f", $dstInf, "-a", "amd64", "-d", "*", "-v", $DriverVersion)
        if ($drv.kind -eq "umdf") {
            $stampArgs += @("-u", $drv.libver)
        } else {
            $stampArgs += @("-k", $drv.libver)
        }
        $stampOut = & $tools.stampinf @stampArgs 2>&1 | Out-String
        if ($LASTEXITCODE -ne 0) { throw "stampinf failed for $($drv.name):`n$stampOut" }
        Write-Host $stampOut.Trim()

        $infVerifOut = & $tools.infverif /v /u $dstInf 2>&1 | Out-String
        if ($LASTEXITCODE -ne 0) {
            throw "InfVerif (/v /u) failed for $($drv.name) (exit=$LASTEXITCODE):`n$infVerifOut"
        }
        Write-Host $infVerifOut.Trim()

        $inf2CatOut = & $tools.inf2cat /driver:$pkgDir /os:10_X64 /uselocaltime 2>&1 | Out-String
        if ($LASTEXITCODE -ne 0) {
            throw "Inf2Cat failed for $($drv.name) (exit=$LASTEXITCODE):`n$inf2CatOut"
        }
        Write-Host $inf2CatOut.Trim()

        $catPath = Join-Path $pkgDir "$($drv.name).cat"
        if (-not (Test-Path $catPath)) { throw "Expected catalog file not generated: $catPath" }

        foreach ($signTarget in @($dstBin, $catPath)) {
            $signOut = & $tools.signtool sign /fd SHA256 /f $pfxPath /p $pfxPass $signTarget 2>&1 | Out-String
            if ($LASTEXITCODE -ne 0) {
                throw "signtool failed on $signTarget (exit=$LASTEXITCODE):`n$signOut"
            }
            $sig = Get-AuthenticodeSignature -FilePath $signTarget
            if (-not $sig.SignerCertificate -or $sig.SignerCertificate.Thumbprint -ne $cert.Thumbprint) {
                throw "Signature thumbprint verification failed on $signTarget"
            }
        }

        $results += [PSCustomObject]@{
            driver         = $drv.name
            kind           = $drv.kind
            wdf_version    = $drv.libver
            stampinf       = "pass"
            infverif_u     = "pass"
            inf2cat        = "pass"
            test_signed    = "pass (throwaway ephemeral cert)"
            cert_thumb     = $cert.Thumbprint
        }
    }

    $summary = [PSCustomObject]@{
        status        = "pass"
        driver_ver    = $DriverVersion
        wdk_package   = $tools.wdk_package
        drivers       = $results
    }
    $summaryPath = Join-Path $ReportDir "packaging-summary.json"
    $summary | ConvertTo-Json -Depth 5 | Set-Content -Path $summaryPath -Encoding UTF8
    Write-Host "Packaging & test-signing summary written to $summaryPath"
}
finally {
    if ($certThumb -and (Test-Path "Cert:\CurrentUser\My\$certThumb")) {
        Remove-Item "Cert:\CurrentUser\My\$certThumb" -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path $pfxPath) { Remove-Item $pfxPath -Force -ErrorAction SilentlyContinue }
    if (-not $KeepSignedPackages) {
        if (Test-Path $PackageOutDir) { Remove-Item -Recurse -Force $PackageOutDir -ErrorAction SilentlyContinue }
        if (Test-Path $certDir) { Remove-Item -Recurse -Force $certDir -ErrorAction SilentlyContinue }
    }
}
