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

# Pinned versions and SHA-256 hashes (same set as obs-plugintemplate).
$ObsVersion = '31.1.1'
$DepsVersion = '2025-07-11'
$Downloads = @(
    @{ Name = 'obs.zip';  Url = "https://github.com/obsproject/obs-studio/archive/refs/tags/$ObsVersion.zip";
       Hash = '2c8427c10b55ac6d68008df2e9a3e82f4647aaad18f105e30d4713c2de678ccf' },
    @{ Name = 'deps.zip'; Url = "https://github.com/obsproject/obs-deps/releases/download/$DepsVersion/windows-deps-$DepsVersion-x64.zip";
       Hash = 'c8c642c1070dc31ce9a0f1e4cef5bb992f4bff4882255788b5da12129e85caa7' },
    @{ Name = 'qt6.zip';  Url = "https://github.com/obsproject/obs-deps/releases/download/$DepsVersion/windows-deps-qt6-$DepsVersion-x64.zip";
       Hash = '0e76bf0555dd5382838850b748d3dcfab44a1e1058441309ab54e1a65b156d0a' }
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
