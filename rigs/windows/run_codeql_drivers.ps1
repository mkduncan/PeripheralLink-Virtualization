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

Write-Host "=== Downloading microsoft/windows-drivers CodeQL pack ==="
& $codeql pack download microsoft/windows-drivers
if ($LASTEXITCODE -ne 0) { throw "codeql pack download microsoft/windows-drivers failed" }

if (Test-Path $DbDir) { Remove-Item -Recurse -Force $DbDir }
$buildCmd = "msbuild `"$slnPath`" /p:Configuration=Release /p:Platform=x64 /t:Rebuild /m:1"
Write-Host "=== Creating CodeQL database via: $buildCmd ==="
& $codeql database create $DbDir --language=cpp --source-root=$virtRoot --command=$buildCmd
if ($LASTEXITCODE -ne 0) { throw "codeql database create failed" }

$mustfixSarif = Join-Path $ReportDir "codeql-mustfix.sarif"
$recSarif = Join-Path $ReportDir "codeql-recommended.sarif"

Write-Host "=== Analyzing with microsoft/windows-drivers:windows-driver-suites/mustfix.qls ==="
& $codeql database analyze $DbDir "microsoft/windows-drivers:windows-driver-suites/mustfix.qls" --format=sarifv2.1.0 --output=$mustfixSarif --ram=6144 --threads=4
if ($LASTEXITCODE -ne 0) { throw "codeql database analyze (mustfix.qls) failed" }

Write-Host "=== Analyzing with microsoft/windows-drivers:windows-driver-suites/recommended.qls ==="
& $codeql database analyze $DbDir "microsoft/windows-drivers:windows-driver-suites/recommended.qls" --format=sarifv2.1.0 --output=$recSarif --ram=6144 --threads=4
if ($LASTEXITCODE -ne 0) { throw "codeql database analyze (recommended.qls) failed" }

function Get-SarifFindings([string]$sarifPath) {
    $data = Get-Content -Raw -Encoding UTF8 $sarifPath | ConvertFrom-Json
    $list = @()
    foreach ($run in @($data.runs)) {
        foreach ($r in @($run.results)) {
            $locs = @()
            foreach ($loc in @($r.locations)) {
                $phys = $loc.physicalLocation
                $uri = if ($phys -and $phys.artifactLocation) { $phys.artifactLocation.uri } else { "" }
                $line = if ($phys -and $phys.region) { $phys.region.startLine } else { 0 }
                $locs += "${uri}:${line}"
            }
            $list += [PSCustomObject]@{
                ruleId    = $r.ruleId
                level     = $r.level
                locations = $locs
                message   = if ($r.message) { $r.message.text } else { "" }
            }
        }
    }
    return ,$list
}

$mf = Get-SarifFindings $mustfixSarif
$rc = Get-SarifFindings $recSarif

$summaryPath = Join-Path $ReportDir "codeql-summary.json"
$summary = [PSCustomObject]@{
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
