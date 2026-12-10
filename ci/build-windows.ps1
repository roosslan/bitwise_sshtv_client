[CmdletBinding()]
param([Parameter(Mandatory)][ValidateRange(1, 2147483647)][int]$PushNumber)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$base = [regex]::Match((Get-Content -LiteralPath (Join-Path $repo 'CMakeLists.txt') -Raw),
                     'project\(BitwiseSSHTV VERSION (?<major>\d+)\.(?<minor>\d+)\.\d+\b')
if (-not $base.Success) { throw 'Could not determine the base version from CMakeLists.txt.' }
$version = '{0}.{1}.0' -f $base.Groups['major'].Value, ([long]$base.Groups['minor'].Value + $PushNumber)
Write-Host "Building Bitwise SSHTV Client $version"

function Invoke-BuildTool([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program exited with code $LASTEXITCODE." }
}

$work = Join-Path $repo 'build/ci'
$vcpkg = Join-Path $work 'vcpkg'
$build = Join-Path $work 'client'
$revision = 'd7174ea7ca8398c3aa270ce7d8e48470913fd71b'
if (-not (Test-Path -LiteralPath (Join-Path $vcpkg '.git'))) {
    New-Item -ItemType Directory -Force $vcpkg | Out-Null
    Invoke-BuildTool git @('-C', $vcpkg, 'init', '--quiet')
    Invoke-BuildTool git @('-C', $vcpkg, 'fetch', '--depth', '1',
        'https://github.com/microsoft/vcpkg.git', $revision)
    Invoke-BuildTool git @('-C', $vcpkg, 'checkout', '--quiet', '--detach', $revision)
}
$actualRevision = & git -C $vcpkg rev-parse HEAD
if ($LASTEXITCODE -ne 0 -or $actualRevision -ne $revision) { throw 'Unexpected vcpkg revision.' }

$vcpkgExe = Join-Path $vcpkg 'vcpkg.exe'
if (-not (Test-Path -LiteralPath $vcpkgExe)) {
    Invoke-BuildTool (Join-Path $vcpkg 'bootstrap-vcpkg.bat') @('-disableMetrics')
}
$triplet = 'x64-windows-static'
Invoke-BuildTool $vcpkgExe @('install', "libssh[zlib]:$triplet", "tomlplusplus:$triplet")
$toolchain = Join-Path $vcpkg 'scripts/buildsystems/vcpkg.cmake'
Invoke-BuildTool cmake @('-S', $repo, '-B', $build, '-G', 'Visual Studio 17 2022', '-A', 'x64',
    "-DCMAKE_TOOLCHAIN_FILE=$toolchain", "-DVCPKG_TARGET_TRIPLET=$triplet",
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>',
    "-DBITWISE_SSHTV_VERSION=$version")
Invoke-BuildTool cmake @('--build', $build, '--config', 'Release', '--parallel')

& (Join-Path $PSScriptRoot 'package-windows.ps1') -Version $version -ClientExe (Join-Path $build 'Release/bitwise_sshtv.exe')
if ($env:GITHUB_OUTPUT) { "version=$version" >> $env:GITHUB_OUTPUT }
