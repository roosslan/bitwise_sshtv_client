[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Version,
    [Parameter(Mandatory)][string]$ClientExe,
    [string]$Builder
)

$ErrorActionPreference = 'Stop'
if ($Version -notmatch '^\d+\.\d+\.\d+$') { throw 'Expected a version in major.minor.patch format.' }
$repo = Split-Path -Parent $PSScriptRoot
$work = Join-Path $repo 'build/ci'
$dist = Join-Path $work 'dist'
$payload = Join-Path $work 'payload'
New-Item -ItemType Directory -Force $dist, $payload | Out-Null
Copy-Item -LiteralPath $ClientExe -Destination (Join-Path $payload 'bitwise_sshtv.exe') -Force

if (-not $Builder) {
    $Builder = Join-Path $work 'xpsbuild.exe'
    if (-not (Test-Path -LiteralPath $Builder)) {
        Invoke-WebRequest -Uri 'https://github.com/roosslan/cabxp64_installer/releases/download/v1.0.0/xpsbuild.exe' -OutFile $Builder
    }
}
$expected = 'E346E0F6A98AB5693C687915F36E8D200BD59199C7A25F329F8C33CB11259D77'
if ((Get-FileHash -LiteralPath $Builder -Algorithm SHA256).Hash -ne $expected) {
    throw 'xpsbuild.exe does not match the pinned cabxp64_installer v1.0.0 release.'
}
$project = Join-Path $repo 'installer/bitwise_sshtv.xsp'
& $Builder --build $project --version $Version --mode single --out $dist --define "XPS_PAYLOAD=$payload"
if ($LASTEXITCODE -ne 0) { throw "xpsbuild.exe exited with code $LASTEXITCODE." }

$installer = Join-Path $dist 'Bitwise-SSHTV-Setup.exe'
if (-not (Test-Path -LiteralPath $installer -PathType Leaf)) { throw 'Installer is missing from the build output.' }
$versioned = Join-Path $dist "Bitwise-SSHTV-${Version}-win-x64-Setup.exe"
Move-Item -LiteralPath $installer -Destination $versioned -Force
Write-Host "Built $versioned"

$cabName = "Bitwise-SSHTV-${Version}-win-x64-Portable.cab"
$cab = Join-Path $dist $cabName
$directives = Join-Path $work 'portable.ddf'
@"
.Set Cabinet=ON
.Set Compress=ON
.Set CompressionType=MSZIP
.Set CabinetNameTemplate=$cabName
.Set DiskDirectoryTemplate=dist
.Set MaxDiskSize=0
.Set InfFileName=portable.inf
.Set RptFileName=portable.rpt
payload\bitwise_sshtv.exe bitwise_sshtv.exe
"@ | Set-Content -LiteralPath $directives -Encoding ascii
Push-Location $work
try {
    & makecab.exe /V0 /F portable.ddf
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $cab -PathType Leaf)) {
        throw 'Could not build the portable CAB.'
    }
} finally {
    Pop-Location
}
Write-Host "Built $cab"
