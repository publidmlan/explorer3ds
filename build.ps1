#Requires -Version 5.1
#
# Compila Explorer3DS con la imagen oficial devkitpro/devkitarm (Docker) o,
# si no hay Docker, con una distro WSL que tenga devkitPro instalado.
# Deja los artefactos en out\.
#
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root
$out = Join-Path $root 'out'
New-Item -ItemType Directory -Force -Path $out | Out-Null

function Have($cmd) { return [bool](Get-Command $cmd -ErrorAction SilentlyContinue) }

$built = $false

if (Have docker) {
    Write-Host '==> Compilando con Docker (devkitpro/devkitarm)...'
    try {
        docker build -t explorer3ds .
        if ($LASTEXITCODE -ne 0) { throw "docker build fallo ($LASTEXITCODE)" }

        $id = (docker create explorer3ds).Trim()
        try {
            docker cp "${id}:/work/Explorer3DS.3dsx" "$out\"
            docker cp "${id}:/work/Explorer3DS.smdh" "$out\"
        } finally {
            docker rm $id | Out-Null
        }
        $built = $true
    } catch {
        Write-Warning "No se pudo usar Docker: $($_.Exception.Message)"
        Write-Warning 'Se intentara con devkitPro en WSL...'
    }
}

if (-not $built) {
    $distros = @(wsl -l -q 2>$null) -replace "`0", "" |
        ForEach-Object { $_.Trim() } |
        Where-Object { $_ -ne '' }

    if ($distros -notcontains 'devkitpro') {
        throw "No hay Docker ni la distro WSL 'devkitpro'. Instala Docker Desktop o devkitPro (ver README)."
    }

    Write-Host '==> Compilando con devkitPro en WSL...'
    $rootFwd = $root -replace '\\', '/'
    $wslSrc = (wsl -d devkitpro -- wslpath -a "$rootFwd").Trim()

    $script = Join-Path $env:TEMP 'explorer3ds_wsl_build.sh'
    $content = @'
set -e
export DEVKITPRO=/opt/devkitpro
export DEVKITARM=/opt/devkitpro/devkitARM
rm -rf /tmp/explorer3ds-build
mkdir -p /tmp/explorer3ds-build
cp -r "__SRC__/." /tmp/explorer3ds-build/
cd /tmp/explorer3ds-build
make -j$(nproc)
mkdir -p "__SRC__/out"
cp Explorer3DS.3dsx Explorer3DS.smdh "__SRC__/out/"
'@
    $content = $content.Replace('__SRC__', $wslSrc)
    [IO.File]::WriteAllText(
        $script,
        ($content -replace "`r`n", "`n"),
        (New-Object System.Text.UTF8Encoding($false))
    )

    $scriptWsl = (wsl -d devkitpro -- wslpath -a "$($script -replace '\\', '/')").Trim()
    wsl -d devkitpro -- bash $scriptWsl
    if ($LASTEXITCODE -ne 0) { throw "La compilacion en WSL fallo ($LASTEXITCODE)" }
    $built = $true
}

if ($built) {
    Write-Host '==> Listo: out\Explorer3DS.3dsx'
}
