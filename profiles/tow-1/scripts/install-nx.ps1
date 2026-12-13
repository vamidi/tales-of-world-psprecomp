param(
    [Parameter(Mandatory = $true)]
    [string]$SdRoot,

    # Copy the extracted game tree as well (eboot.dec + root/, ~341 MB).
    [switch]$Game
)

$ErrorActionPreference = 'Stop'

$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$nro = Join-Path $repo 'out\tow-1-nx\Tow1NX.nro'
if (-not (Test-Path $nro)) {
    throw "Tow1NX.nro not found at $nro. Run profiles\tow-1\scripts\build-nx.bat first."
}

$destination = Join-Path $SdRoot 'switch\tow1'
New-Item -ItemType Directory -Force (Join-Path $destination 'logs') | Out-Null
New-Item -ItemType Directory -Force (Join-Path $destination 'game') | Out-Null

Copy-Item $nro (Join-Path $destination 'Tow1NX.nro') -Force
Write-Host "Installed $destination\Tow1NX.nro"

if ($Game) {
    $source = Join-Path $repo 'profiles\tow-1\game'
    if (-not (Test-Path (Join-Path $source 'eboot.dec'))) {
        throw "Game files not found under $source"
    }
    Copy-Item (Join-Path $source 'eboot.dec') (Join-Path $destination 'game\eboot.dec') -Force

    # Copy the *contents* of root/ so re-running does not nest root/root.
    $rootDestination = Join-Path $destination 'game\root'
    New-Item -ItemType Directory -Force $rootDestination | Out-Null
    Copy-Item (Join-Path $source 'root\*') $rootDestination -Recurse -Force

    # The UMD device (umd1:) is backed by the raw ISO image, and the game reads
    # its archives through it (sector-addressed), so it is not optional.
    $iso = Join-Path $source 'tow1.iso'
    if (Test-Path $iso) {
        Copy-Item $iso (Join-Path $destination 'game\tow1.iso') -Force
    } else {
        Write-Warning "tow1.iso not found; the game will fail to load its archives."
    }
    Write-Host "Copied eboot.dec, game root and ISO to $destination\game"
}

Write-Host ''
Write-Host 'Layout:'
Write-Host '  sdmc:/switch/tow1/Tow1NX.nro'
Write-Host '  sdmc:/switch/tow1/game/eboot.dec'
Write-Host '  sdmc:/switch/tow1/game/root/PSP_GAME/...'
Write-Host '  sdmc:/switch/tow1/game/tow1.iso (raw UMD image)'
Write-Host '  sdmc:/switch/tow1/logs/tow1.log (created on first run)'
