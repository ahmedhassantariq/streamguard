<#
.SYNOPSIS
  Downloads (hash-checked) OBS sources + prebuilt obs-deps and Qt 6, and
  builds the libobs / obs-frontend-api SDK StreamGuard links against.

.DESCRIPTION
  Result layout under -Dest (default .deps next to this repo):
    deps\   obs-deps (FFmpeg, x264, ...)      -> FFMPEG_ROOT
    qt6\    Qt 6
    sdk\    libobs + obs-frontend-api (CMake packages)
  Then configure StreamGuard with:
    cmake --preset windows-x64-deps

  Needs Visual Studio 2022 or later with the C++ workload, and CMake 3.28+.
  Keep -Dest short (e.g. C:\sgdeps): OBS' build trips over long paths.
#>
param(
    [string]$Dest = (Join-Path $PSScriptRoot '..\.deps'),
    [string]$Generator = '',
    [string]$Config = 'RelWithDebInfo'
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

# Pinned versions and SHA-256 hashes. The plugin must be built against the
# OBS release it runs in: OBS bundles FFmpeg and Qt, and their DLL names change
# between OBS releases (OBS 33 ships FFmpeg 8: avcodec-62.dll). These match
# obs-studio 33.0.3's CMakePresets.json.
$ObsVersion = '33.0.3'
$DepsVersion = '2026-10-23'
$Downloads = @(
    @{ Name = 'obs.zip';  Url = "https://github.com/obsproject/obs-studio/archive/refs/tags/$ObsVersion.zip";
       Hash = '85a9d6d3dcdb6c972a445e8f0b3c03e1db9d914e9666c3a94bf0a15df4cadce7' },
    @{ Name = 'deps.zip'; Url = "https://github.com/obsproject/obs-deps/releases/download/$DepsVersion/windows-deps-$DepsVersion-x64.zip";
       Hash = '7508972a867a0ef68c26cd8bdba61fd999edd0a92fa9eb9585774de9bf51bfbe' },
    @{ Name = 'qt6.zip';  Url = "https://github.com/obsproject/obs-deps/releases/download/$DepsVersion/windows-deps-qt6-$DepsVersion-x64.zip";
       Hash = '78cd7a138464bb6edcdd3b85fcd63a5a7c69e369629963f3bc395bab74fb3f47' }
)

New-Item -ItemType Directory -Force $Dest | Out-Null
$Dest = (Resolve-Path $Dest).Path

foreach ($d in $Downloads) {
    $file = Join-Path $Dest $d.Name
    if (-not (Test-Path $file)) {
        Write-Host "Downloading $($d.Url)"
        Invoke-WebRequest -Uri $d.Url -OutFile $file
    }
    $actual = (Get-FileHash -Algorithm SHA256 $file).Hash.ToLower()
    if ($actual -ne $d.Hash) {
        Remove-Item $file
        throw "Hash mismatch for $($d.Name): $actual"
    }
}

$obsSrc = Join-Path $Dest "obs-studio-$ObsVersion"
if (-not (Test-Path $obsSrc)) { Expand-Archive (Join-Path $Dest 'obs.zip') -DestinationPath $Dest }
foreach ($pair in @(@('deps.zip', 'deps'), @('qt6.zip', 'qt6'))) {
    $target = Join-Path $Dest $pair[1]
    if (-not (Test-Path $target)) { Expand-Archive (Join-Path $Dest $pair[0]) -DestinationPath $target }
}

$sdk = Join-Path $Dest 'sdk'
if (Test-Path (Join-Path $sdk 'cmake\obs-frontend-apiConfig.cmake')) {
    Write-Host "OBS SDK already built in $sdk"
    exit 0
}

$prefix = "$((Join-Path $Dest 'deps') -replace '\\','/');$((Join-Path $Dest 'qt6') -replace '\\','/')"
$cmakeArgs = @('-S', $obsSrc, '-B', (Join-Path $obsSrc 'build_x64'), '-A', 'x64',
    '-DOBS_CMAKE_VERSION:STRING=3.0.0', '-DENABLE_PLUGINS:BOOL=OFF', '-DENABLE_FRONTEND:BOOL=OFF',
    '-DENABLE_SCRIPTING:BOOL=OFF', "-DOBS_VERSION_OVERRIDE:STRING=$ObsVersion", "-DCMAKE_PREFIX_PATH=$prefix")
if ($Generator) { $cmakeArgs = @('-G', $Generator) + $cmakeArgs }

Write-Host 'Configuring libobs'
& cmake @cmakeArgs
if ($LASTEXITCODE) { throw 'OBS configure failed' }
Write-Host 'Building libobs + obs-frontend-api'
& cmake --build (Join-Path $obsSrc 'build_x64') --target obs-frontend-api --config $Config --parallel
if ($LASTEXITCODE) { throw 'OBS build failed' }
& cmake --install (Join-Path $obsSrc 'build_x64') --component Development --config $Config --prefix $sdk
if ($LASTEXITCODE) { throw 'OBS install failed' }
Write-Host "OBS SDK ready in $sdk"
