param(
    [Parameter(Mandatory = $true)]
    [string]$SdRoot,

    # Copy the extracted game tree as well (eboot.dec + root/ + ISO, ~1.4 GB).
    [switch]$Game,

    # Link game/ as a junction instead of copying (faster while iterating).
    [switch]$Junction
)

$ErrorActionPreference = 'Stop'

$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$nro = Join-Path $repo 'out\tow-2-nx\Tow2NX.nro'
if (-not (Test-Path $nro)) {
    throw "Tow2NX.nro not found at $nro. Run profiles\tow-2\scripts\build-nx.bat first."
}

$destination = Join-Path $SdRoot 'switch\tow2'
New-Item -ItemType Directory -Force (Join-Path $destination 'logs') | Out-Null
New-Item -ItemType Directory -Force (Join-Path $destination 'game') | Out-Null

Copy-Item $nro (Join-Path $destination 'Tow2NX.nro') -Force
Write-Host "Installed $destination\Tow2NX.nro"

if ($Game) {
    $source = Join-Path $repo 'profiles\tow-2\game'
    if (-not (Test-Path (Join-Path $source 'eboot.dec'))) {
        throw "Game files not found under $source"
    }

    if ($Junction) {
        $gameDestination = Join-Path $destination 'game'
        if (Test-Path $gameDestination) {
            $existing = Get-Item $gameDestination -Force
            if ($existing.Attributes -band [System.IO.FileAttributes]::ReparsePoint) {
                # Delete the link itself; Remove-Item -Recurse can follow a
                # junction and delete the target's contents.
                [System.IO.Directory]::Delete($gameDestination, $false)
            } else {
                Remove-Item $gameDestination -Recurse -Force
            }
        }
        New-Item -ItemType Junction -Path $gameDestination -Target $source | Out-Null
        Write-Host "Junctioned $gameDestination -> $source"
    } else {
        Copy-Item (Join-Path $source 'eboot.dec') (Join-Path $destination 'game\eboot.dec') -Force

        # Copy the *contents* of root/ so re-running does not nest root/root.
        $rootDestination = Join-Path $destination 'game\root'
        New-Item -ItemType Directory -Force $rootDestination | Out-Null
        Copy-Item (Join-Path $source 'root\*') $rootDestination -Recurse -Force

        # The UMD device (umd1:) is backed by the raw ISO image, and the game
        # reads its archives through it (sector-addressed), so it is required.
        $iso = Join-Path $source 'tow2.iso'
        if (Test-Path $iso) {
            Copy-Item $iso (Join-Path $destination 'game\tow2.iso') -Force
        } else {
            Write-Warning "tow2.iso not found; the game will fail to load its archives."
        }
        Write-Host "Copied eboot.dec, game root and ISO to $destination\game"
    }
}

Write-Host ''
Write-Host 'Layout:'
Write-Host '  sdmc:/switch/tow2/Tow2NX.nro'
Write-Host '  sdmc:/switch/tow2/game/eboot.dec'
Write-Host '  sdmc:/switch/tow2/game/root/PSP_GAME/...'
Write-Host '  sdmc:/switch/tow2/game/tow2.iso (raw UMD image)'
Write-Host '  sdmc:/switch/tow2/logs/tow2.log (created on first run)'
