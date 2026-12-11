[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$PackagesDir,
    [string]$WdkVersion = "10.0.26100.6584",
    [string]$SdkBuildToolsVersion = "10.0.26100.9457",
    [string]$TargetKmdfVersion = "1.33",
    [string]$TargetUmdfVersion = "2.33"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$virtRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$winDir = Join-Path $virtRoot "windows"
$contractDir = (Resolve-Path (Join-Path $virtRoot "..\PeripheralLink-Contract")).Path

New-Item -ItemType Directory -Force -Path $PackagesDir | Out-Null

Write-Host "Installing NuGet packages into $PackagesDir ..."
nuget install Microsoft.Windows.WDK.x64 -Version $WdkVersion -OutputDirectory $PackagesDir -NonInteractive | Out-Null
if ($LASTEXITCODE -ne 0) { throw "nuget install Microsoft.Windows.WDK.x64 $WdkVersion failed" }
nuget install Microsoft.Windows.SDK.BuildTools -Version $SdkBuildToolsVersion -OutputDirectory $PackagesDir -NonInteractive | Out-Null
if ($LASTEXITCODE -ne 0) { throw "nuget install Microsoft.Windows.SDK.BuildTools $SdkBuildToolsVersion failed" }

$wdkPkg = Get-ChildItem -Path $PackagesDir -Directory -Filter "Microsoft.Windows.WDK.x64.*" | Sort-Object Name -Descending | Select-Object -First 1
$sdkBuildToolsPkg = Get-ChildItem -Path $PackagesDir -Directory -Filter "Microsoft.Windows.SDK.BuildTools.*" | Sort-Object Name -Descending | Select-Object -First 1
$sdkPkg = Get-ChildItem -Path $PackagesDir -Directory -Filter "Microsoft.Windows.SDK.CPP.*" |
    Where-Object { $_.Name -notlike "*x64*" -and $_.Name -notlike "*x86*" -and $_.Name -notlike "*arm*" } |
    Sort-Object Name -Descending | Select-Object -First 1
$sdkArchPkg = Get-ChildItem -Path $PackagesDir -Directory -Filter "Microsoft.Windows.SDK.CPP.x64.*" | Sort-Object Name -Descending | Select-Object -First 1

if (-not $wdkPkg -or -not $sdkPkg -or -not $sdkArchPkg -or -not $sdkBuildToolsPkg) {
    throw "Missing WDK, SDK, or BuildTools NuGet package under $PackagesDir"
}

$verDir = Get-ChildItem -Path (Join-Path $wdkPkg.FullName "c\Include") -Directory -Filter "10.0.*" |
    Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name

$kmdfRoot = Join-Path $wdkPkg.FullName "c\Include\wdf\kmdf"
$umdfRoot = Join-Path $wdkPkg.FullName "c\Include\wdf\umdf"
$availKmdf = @(Get-ChildItem -Path $kmdfRoot -Directory | Sort-Object Name | Select-Object -ExpandProperty Name)
$availUmdf = @(Get-ChildItem -Path $umdfRoot -Directory | Sort-Object Name | Select-Object -ExpandProperty Name)
Write-Host ("Available WDF versions in $($wdkPkg.Name): KMDF=[$($availKmdf -join ', ')] UMDF=[$($availUmdf -join ', ')]")

$kmdfDir = Join-Path $kmdfRoot $TargetKmdfVersion
if (-not (Test-Path $kmdfDir)) {
    throw "Requested KMDF version '$TargetKmdfVersion' not found in $($wdkPkg.Name); available KMDF versions: $($availKmdf -join ', ')"
}
$umdfDir = Join-Path $umdfRoot $TargetUmdfVersion
if (-not (Test-Path $umdfDir)) {
    throw "Requested UMDF version '$TargetUmdfVersion' not found in $($wdkPkg.Name); available UMDF versions: $($availUmdf -join ', ')"
}

$udeDir = Get-ChildItem -Path (Join-Path $wdkPkg.FullName "c\Include\$verDir\km\ude") -Directory |
    Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty FullName
$netcxDir = Get-ChildItem -Path (Join-Path $wdkPkg.FullName "c\Include\$verDir\km\netcx\kmdf\adapter") -Directory |
    Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty FullName

$kmdfVer = Split-Path -Leaf $kmdfDir
$umdfVer = Split-Path -Leaf $umdfDir
$udeVer = Split-Path -Leaf $udeDir
$netcxVer = Split-Path -Leaf $netcxDir

$kmdfParts = $kmdfVer.Split('.'); $kmdfMajor = $kmdfParts[0]; $kmdfMinor = $kmdfParts[1]
$umdfParts = $umdfVer.Split('.'); $umdfMajor = $umdfParts[0]; $umdfMinor = $umdfParts[1]
$udeParts = $udeVer.Split('.'); $udeMajor = $udeParts[0]; $udeMinor = $udeParts[1]
$netcxParts = $netcxVer.Split('.'); $netcxMajor = $netcxParts[0]; $netcxMinor = $netcxParts[1]

$netExtHdr = Get-ChildItem -Path $PackagesDir -Recurse -Filter "extension.h" -ErrorAction SilentlyContinue |
    Where-Object { $_.FullName -like "*\net\extension.h" } | Sort-Object FullName -Descending | Select-Object -First 1
$netcxSharedDir = if ($netExtHdr) { Split-Path -Parent (Split-Path -Parent $netExtHdr.FullName) } else { "" }
$netRingHdr = Get-ChildItem -Path $PackagesDir -Recurse -Filter "ringcollection.h" -ErrorAction SilentlyContinue |
    Where-Object { $_.FullName -like "*\net\ringcollection.h" } | Sort-Object FullName -Descending | Select-Object -First 1
$netRingDir = if ($netRingHdr) { Split-Path -Parent (Split-Path -Parent $netRingHdr.FullName) } else { "" }

$kmInc = @(
    (Join-Path $wdkPkg.FullName "c\Include\$verDir\km"),
    (Join-Path $wdkPkg.FullName "c\Include\$verDir\km\crt"),
    (Join-Path $wdkPkg.FullName "c\Include\$verDir\shared"),
    (Join-Path $sdkPkg.FullName "c\Include\$verDir\shared"),
    $kmdfDir, $udeDir, $netcxDir, $netcxSharedDir, $netRingDir,
    (Join-Path $contractDir "include")
) | Where-Object { $_ -and (Test-Path $_) } | Select-Object -Unique

$umInc = @(
    (Join-Path $sdkPkg.FullName "c\Include\$verDir\um"),
    (Join-Path $sdkPkg.FullName "c\Include\$verDir\shared"),
    (Join-Path $sdkPkg.FullName "c\Include\$verDir\ucrt"),
    (Join-Path $wdkPkg.FullName "c\Include\$verDir\um"),
    (Join-Path $wdkPkg.FullName "c\Include\$verDir\shared"),
    $umdfDir,
    (Join-Path $contractDir "include")
) | Where-Object { $_ -and (Test-Path $_) } | Select-Object -Unique

function Find-ArchFile([string]$root, [string]$fileName) {
    $hit = Get-ChildItem -Path $root -Recurse -Filter $fileName -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match '\\x64\\' -and $_.FullName -notmatch 'enclave' } | Sort-Object FullName -Descending | Select-Object -First 1
    if ($hit) { return $hit.FullName }
    $any = Get-ChildItem -Path $root -Recurse -Filter $fileName -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -notmatch 'enclave' } | Sort-Object FullName -Descending | Select-Object -First 1
    if ($any) { return $any.FullName }
    return $null
}

$wdfKmDir = Join-Path $wdkPkg.FullName "c\Lib\wdf\kmdf\x64\$kmdfVer"
$wdfUmDir = Join-Path $wdkPkg.FullName "c\Lib\wdf\umdf\x64\$umdfVer"
$kmLibDir = Join-Path $wdkPkg.FullName "c\Lib\$verDir\km\x64"
$udeLibDir = Join-Path $kmLibDir "ude\$udeVer"
$netCxLibDir = Join-Path $kmLibDir "netcx\kmdf\adapter\$netcxVer"

$k32Lib = Find-ArchFile $PackagesDir "kernel32.lib"
$umLibDir = if ($k32Lib) { Split-Path -Parent $k32Lib } else { "" }
$ucrtLib = Find-ArchFile $PackagesDir "ucrt.lib"
$ucrtDir = if ($ucrtLib) { Split-Path -Parent $ucrtLib } else { "" }

$kmLibs = @($kmLibDir, $wdfKmDir, $udeLibDir, $netCxLibDir) | Where-Object { $_ -and (Test-Path $_) } | Select-Object -Unique
$umLibs = @($umLibDir, $ucrtDir, $wdfUmDir) | Where-Object { $_ -and (Test-Path $_) } | Select-Object -Unique

$installedKitsInc = "${env:ProgramFiles(x86)}\Windows Kits\10\Include"
$msbuildKitVer = $verDir
if (Test-Path $installedKitsInc) {
    $firstInstalled = Get-ChildItem -Path $installedKitsInc -Directory -Filter "10.0.*" |
        Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name
    if ($firstInstalled) { $msbuildKitVer = $firstInstalled }
}

$wdkPropsPath = Join-Path $wdkPkg.FullName "build\native\Microsoft.Windows.WDK.x64.props"
$sdkCppPropsPath = Join-Path $sdkPkg.FullName "build\native\Microsoft.Windows.SDK.cpp.props"
$sdkCppX64PropsPath = Join-Path $sdkArchPkg.FullName "build\native\Microsoft.Windows.SDK.cpp.x64.props"
$sdkBuildToolsPropsPath = Join-Path $sdkBuildToolsPkg.FullName "build\Microsoft.Windows.SDK.BuildTools.props"
$sdkCppTargetsPath = Join-Path $sdkPkg.FullName "build\native\Microsoft.Windows.SDK.cpp.targets"
$sdkBuildToolsTargetsPath = Join-Path $sdkBuildToolsPkg.FullName "build\Microsoft.Windows.SDK.BuildTools.targets"

$propsPath = Join-Path $winDir "wdk-nuget.generated.props"
$propsXml = @"
<?xml version="1.0" encoding="utf-8"?>
<Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
  <PropertyGroup>
    <PlContractDir>$contractDir</PlContractDir>
    <PlWdkKitVer>$msbuildKitVer</PlWdkKitVer>
    <PlWdkPropsPath>$wdkPropsPath</PlWdkPropsPath>
    <PlSdkCppPropsPath>$sdkCppPropsPath</PlSdkCppPropsPath>
    <PlSdkCppX64PropsPath>$sdkCppX64PropsPath</PlSdkCppX64PropsPath>
    <PlSdkBuildToolsPropsPath>$sdkBuildToolsPropsPath</PlSdkBuildToolsPropsPath>
    <PlSdkCppTargetsPath>$sdkCppTargetsPath</PlSdkCppTargetsPath>
    <PlSdkBuildToolsTargetsPath>$sdkBuildToolsTargetsPath</PlSdkBuildToolsTargetsPath>
    <PlKmdfVer>$kmdfVer</PlKmdfVer>
    <PlKmdfMajor>$kmdfMajor</PlKmdfMajor>
    <PlKmdfMinor>$kmdfMinor</PlKmdfMinor>
    <PlUmdfVer>$umdfVer</PlUmdfVer>
    <PlUmdfMajor>$umdfMajor</PlUmdfMajor>
    <PlUmdfMinor>$umdfMinor</PlUmdfMinor>
    <PlUdeVer>$udeVer</PlUdeVer>
    <PlUdeMajor>$udeMajor</PlUdeMajor>
    <PlUdeMinor>$udeMinor</PlUdeMinor>
    <PlNetCxVer>$netcxVer</PlNetCxVer>
    <PlNetCxMajor>$netcxMajor</PlNetCxMajor>
    <PlNetCxMinor>$netcxMinor</PlNetCxMinor>
    <PlKmIncludeDirs>$($kmInc -join ';')</PlKmIncludeDirs>
    <PlUmIncludeDirs>$($umInc -join ';')</PlUmIncludeDirs>
    <PlKmLibDirs>$($kmLibs -join ';')</PlKmLibDirs>
    <PlUmLibDirs>$($umLibs -join ';')</PlUmLibDirs>
  </PropertyGroup>
</Project>
"@
[System.IO.File]::WriteAllText($propsPath, $propsXml, (New-Object System.Text.UTF8Encoding($false)))

function Resolve-WdkTool([string]$exeName) {
    $hit = Find-ArchFile $PackagesDir $exeName
    if ($hit) { return $hit }
    $kitsRoot = "${env:ProgramFiles(x86)}\Windows Kits\10"
    if (Test-Path $kitsRoot) {
        $hit2 = Find-ArchFile $kitsRoot $exeName
        if ($hit2) { return $hit2 }
    }
    return $null
}

$toolsMeta = @{
    wdk_package    = $wdkPkg.Name
    sdk_package    = $sdkArchPkg.Name
    kit_version    = $verDir
    kmdf_version   = $kmdfVer
    umdf_version   = $umdfVer
    ude_version    = $udeVer
    netcx_version  = $netcxVer
    stampinf       = (Resolve-WdkTool "stampinf.exe")
    inf2cat        = (Resolve-WdkTool "inf2cat.exe")
    infverif       = (Resolve-WdkTool "infverif.exe")
    signtool       = (Resolve-WdkTool "signtool.exe")
}

$toolsJsonPath = Join-Path $PackagesDir "wdk-tools.json"
$toolsMeta | ConvertTo-Json -Depth 4 | Set-Content -Path $toolsJsonPath -Encoding UTF8

Write-Host "WDK NuGet restored: kit=$verDir kmdf=$kmdfVer umdf=$umdfVer ude=$udeVer netcx=$netcxVer"
Write-Host "Tools resolved:"
$toolsMeta.GetEnumerator() | Sort-Object Name | ForEach-Object { Write-Host "  $($_.Name) = $($_.Value)" }

foreach ($reqTool in @("stampinf", "inf2cat", "infverif", "signtool")) {
    if (-not $toolsMeta[$reqTool]) {
        throw "Required WDK packaging tool '$reqTool.exe' was not found in $PackagesDir or Windows Kits\10"
    }
}
