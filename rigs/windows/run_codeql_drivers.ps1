[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$ReportDir,
    [string]$DbDir = "$env:RUNNER_TEMP\codeql-drivers-db"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$virtRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$slnPath = Join-Path $virtRoot "windows\PeripheralLinkDrivers.sln"
New-Item -ItemType Directory -Force -Path $ReportDir | Out-Null

function Resolve-CodeQlExe {
    $cmd = Get-Command codeql -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }

    foreach ($root in @($env:AGENT_TOOLSDIRECTORY, "C:\hostedtoolcache\windows", "C:\Program Files")) {
        if ($root -and (Test-Path $root)) {
            $hit = Get-ChildItem -Path $root -Recurse -Filter "codeql.exe" -ErrorAction SilentlyContinue |
                Sort-Object FullName -Descending | Select-Object -First 1
            if ($hit) { return $hit.FullName }
        }
    }

    $dlDir = Join-Path $env:RUNNER_TEMP "codeql-cli"
    $exe = Join-Path $dlDir "codeql\codeql.exe"
    if (Test-Path $exe) { return $exe }

    New-Item -ItemType Directory -Force -Path $dlDir | Out-Null
    $tgz = Join-Path $dlDir "codeql-bundle-win64.tar.gz"
    Write-Host "Downloading official CodeQL bundle for win64..."
    Invoke-WebRequest -Uri "https://github.com/github/codeql-action/releases/latest/download/codeql-bundle-win64.tar.gz" -OutFile $tgz -UseBasicParsing
    tar -xzf $tgz -C $dlDir
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $exe)) {
        throw "Failed to extract codeql.exe from official bundle"
    }
    Remove-Item $tgz -Force -ErrorAction SilentlyContinue
    return $exe
}

$codeql = Resolve-CodeQlExe
Write-Host "Using CodeQL CLI: $codeql"
& $codeql version

Write-Host "=== Downloading microsoft/windows-drivers@1.10.0 and referenced packs ==="
& $codeql pack download microsoft/windows-drivers@1.10.0 microsoft/cpp-queries@0.0.5
if ($LASTEXITCODE -ne 0) { throw "codeql pack download microsoft/windows-drivers@1.10.0 microsoft/cpp-queries@0.0.5 failed" }

$suitesDir = Join-Path $env:USERPROFILE ".codeql\packages\microsoft\windows-drivers\1.10.0\windows-driver-suites"
if (Test-Path $suitesDir) {
    $extraPacks = New-Object System.Collections.Generic.HashSet[string]
    Get-ChildItem -Path $suitesDir -Filter "*.qls" | ForEach-Object {
        $txt = Get-Content -Raw $_.FullName
        foreach ($m in [regex]::Matches($txt, '([a-zA-Z0-9._-]+/[a-zA-Z0-9._-]+@[0-9a-zA-Z._-]+)')) {
            [void]$extraPacks.Add($m.Groups[1].Value)
        }
    }
    foreach ($p in $extraPacks) {
        if ($p -ne "microsoft/windows-drivers@1.10.0" -and $p -ne "microsoft/cpp-queries@0.0.5") {
            Write-Host "Downloading suite dependency pack: $p"
            & $codeql pack download $p
            if ($LASTEXITCODE -ne 0) { throw "codeql pack download $p failed" }
        }
    }
}

if (Test-Path $DbDir) { Remove-Item -Recurse -Force $DbDir }
$buildCmd = "msbuild `"$slnPath`" /p:Configuration=Release /p:Platform=x64 /t:Rebuild /m:1 /nr:false"
Write-Host "=== Creating CodeQL database via: $buildCmd ==="
& $codeql database create $DbDir --language=cpp --source-root=$virtRoot --command=$buildCmd
if ($LASTEXITCODE -ne 0) { throw "codeql database create failed" }

$srcZip = Join-Path $DbDir "src.zip"
if (-not (Test-Path $srcZip)) { throw "CodeQL database missing src.zip at $srcZip" }
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [System.IO.Compression.ZipFile]::OpenRead($srcZip)
try {
    $entryNames = @($zip.Entries | ForEach-Object { $_.FullName })
}
finally {
    $zip.Dispose()
}
$expectedSources = @("pl_vserial.c", "pl_vhid.c", "pl_vnet.c", "pl_vusb.c")
foreach ($srcName in $expectedSources) {
    $matched = $entryNames | Where-Object { $_ -like "*$srcName" } | Select-Object -First 1
    if (-not $matched) {
        throw "CodeQL database src.zip did not extract $srcName (MSBuild tracer missed C compilation)"
    }
    Write-Host "Verified CodeQL extracted source: $matched"
}

$mustfixSarif = Join-Path $ReportDir "codeql-mustfix.sarif"
$recSarif = Join-Path $ReportDir "codeql-recommended.sarif"

Write-Host "=== Analyzing with microsoft/windows-drivers:windows-driver-suites/mustfix.qls ==="
& $codeql database analyze $DbDir "microsoft/windows-drivers@1.10.0:windows-driver-suites/mustfix.qls" --download --format=sarifv2.1.0 --output=$mustfixSarif --ram=6144 --threads=4
if ($LASTEXITCODE -ne 0) { throw "codeql database analyze (mustfix.qls) failed" }

Write-Host "=== Analyzing with microsoft/windows-drivers:windows-driver-suites/recommended.qls ==="
& $codeql database analyze $DbDir "microsoft/windows-drivers@1.10.0:windows-driver-suites/recommended.qls" --download --format=sarifv2.1.0 --output=$recSarif --ram=6144 --threads=4
if ($LASTEXITCODE -ne 0) { throw "codeql database analyze (recommended.qls) failed" }

function Get-Prop($obj, [string]$name) {
    if ($null -eq $obj) { return $null }
    $prop = $obj.PSObject.Properties[$name]
    if ($null -eq $prop) { return $null }
    return $prop.Value
}

function Get-SarifSummary([string]$sarifPath) {
    $data = Get-Content -Raw -Encoding UTF8 $sarifPath | ConvertFrom-Json
    $list = @()
    $ruleCount = 0
    foreach ($run in @(Get-Prop $data "runs")) {
        if ($null -eq $run) { continue }
        $tool = Get-Prop $run "tool"
        $driver = Get-Prop $tool "driver"
        $drvRules = Get-Prop $driver "rules"
        if ($null -ne $drvRules) {
            $ruleCount += @($drvRules).Count
        }
        $exts = Get-Prop $tool "extensions"
        if ($null -ne $exts) {
            foreach ($ext in @($exts)) {
                $extRules = Get-Prop $ext "rules"
                if ($null -ne $extRules) {
                    $ruleCount += @($extRules).Count
                }
            }
        }
        $results = Get-Prop $run "results"
        if ($null -ne $results) {
            foreach ($r in @($results)) {
                if ($null -eq $r) { continue }
                $locs = @()
                $rawLocs = Get-Prop $r "locations"
                if ($null -ne $rawLocs) {
                    foreach ($loc in @($rawLocs)) {
                        $phys = Get-Prop $loc "physicalLocation"
                        $art = Get-Prop $phys "artifactLocation"
                        $reg = Get-Prop $phys "region"
                        $uri = Get-Prop $art "uri"
                        $line = Get-Prop $reg "startLine"
                        if ($null -eq $uri) { $uri = "" }
                        if ($null -eq $line) { $line = 0 }
                        $locs += "${uri}:${line}"
                    }
                }
                $msgObj = Get-Prop $r "message"
                $msgText = Get-Prop $msgObj "text"
                if ($null -eq $msgText) { $msgText = "" }
                $list += [PSCustomObject]@{
                    ruleId    = Get-Prop $r "ruleId"
                    level     = Get-Prop $r "level"
                    locations = $locs
                    message   = $msgText
                }
            }
        }
    }
    if ($ruleCount -eq 0) {
        throw "CodeQL SARIF $sarifPath has 0 evaluated rules"
    }
    return [PSCustomObject]@{
        rule_count = $ruleCount
        findings   = $list
    }
}

$mfInfo = Get-SarifSummary $mustfixSarif
$rcInfo = Get-SarifSummary $recSarif
$mf = $mfInfo.findings
$rc = $rcInfo.findings

$summaryPath = Join-Path $ReportDir "codeql-summary.json"
$summary = [PSCustomObject]@{
    mustfix_rules        = $mfInfo.rule_count
    recommended_rules    = $rcInfo.rule_count
    mustfix_count        = $mf.Count
    recommended_count    = $rc.Count
    mustfix_findings     = $mf
    recommended_findings = $rc
}
$summary | ConvertTo-Json -Depth 6 | Set-Content -Path $summaryPath -Encoding UTF8

Write-Host "CodeQL mustfix.qls findings: $($mf.Count)"
foreach ($item in $mf) {
    Write-Host ("  [MUSTFIX] {0} ({1}): {2}" -f $item.ruleId, ($item.locations -join ','), $item.message)
}
Write-Host "CodeQL recommended.qls findings: $($rc.Count)"
foreach ($item in $rc) {
    Write-Host ("  [RECOMMENDED] {0} ({1}): {2}" -f $item.ruleId, ($item.locations -join ','), $item.message)
}

if ($mf.Count -gt 0 -or $rc.Count -gt 0) {
    throw "CodeQL reported driver findings (mustfix=$($mf.Count), recommended=$($rc.Count)); see $summaryPath"
}
Write-Host "CodeQL driver suites (mustfix.qls + recommended.qls) passed with 0 findings."
