#requires -Version 5.1
<#
verify_proxy_crash.ps1 — Hito 4.1: compila un mini probe (scripts/probe_crash.cpp)
que carga el proxy con LoadLibraryW y provoca un crash antes de cualquier
export; verifica evidence durable:
  - <logDir>\capture.jsonl con proxy_attach
  - <logDir>\failed\crash_*.json con exception_code
  - <logDir>\failed\crash_*.dmp > 0 bytes
Todas las rutas son relativas a la raiz del repo.
#>
[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Config = 'Release',
    [string]$ProxyPath = ''
)

$ErrorActionPreference = 'Stop'
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path

function Find-VcVars {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) {
        $vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
    }
    if (Test-Path $vswhere) {
        $inst = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
            -property installationPath 2>$null | Select-Object -First 1
        if ($inst) {
            $p = Join-Path $inst.Trim() 'VC\Auxiliary\Build\vcvars64.bat'
            if (Test-Path $p) { return $p }
        }
    }
    $globs = @(
        'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat',
        'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat',
        'C:\Program Files (x86)\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
    )
    foreach ($g in $globs) { if (Test-Path $g) { return $g } }
    return $null
}

Push-Location $RepoRoot
try {
    if (-not $ProxyPath) { $ProxyPath = Join-Path $RepoRoot ("build\bin\" + $Config + "\d3d12.dll") }
    if (-not (Test-Path $ProxyPath)) { throw "no existe el proxy: $ProxyPath (compila primero)" }
    $ProxyPath = (Resolve-Path $ProxyPath).Path

    $probeSrc = Join-Path $RepoRoot 'scripts\probe_crash.cpp'
    if (-not (Test-Path $probeSrc)) { throw "no existe $probeSrc" }
    $outDir = Join-Path $RepoRoot 'build\crash_probe'
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    $probeExe = Join-Path $outDir 'probe_crash.exe'
    $needCompile = $true
    if (Test-Path $probeExe) {
        if ((Get-Item $probeExe).LastWriteTimeUtc -ge (Get-Item $probeSrc).LastWriteTimeUtc) { $needCompile = $false }
    }
    if ($needCompile) {
        $vcvars = Find-VcVars
        if (-not $vcvars) { throw 'vcvars64.bat no encontrado (Visual Studio VC Tools)' }
        Write-Host "[crash_probe] compilando probe con $vcvars"
        Push-Location $outDir
        try {
            $cmd = 'call "' + $vcvars + '" >nul && cl /nologo /EHsc /O2 /Fe:"' + $probeExe + '" "' + $probeSrc + '"'
            & cmd.exe /d /s /c $cmd
            if ($LASTEXITCODE -ne 0) { throw "compilacion del probe fallo (exit $LASTEXITCODE)" }
        } finally {
            Pop-Location
        }
    }
    if (-not (Test-Path $probeExe)) { throw "no existe $probeExe" }

    $runDir = Join-Path $outDir 'run'
    if (Test-Path $runDir) { Remove-Item -Recurse -Force $runDir }
    New-Item -ItemType Directory -Force -Path $runDir | Out-Null
    $logsDir = Join-Path $runDir 'logs'

    $oldLog = $env:MESH_HYBRID_LOG_DIR
    $oldNoCrash = $env:MESH_HYBRID_NO_CRASH_HANDLER
    $oldDump = $env:MESH_HYBRID_DUMP
    try {
        $env:MESH_HYBRID_LOG_DIR = $logsDir
        Remove-Item Env:MESH_HYBRID_NO_CRASH_HANDLER -ErrorAction SilentlyContinue
        Remove-Item Env:MESH_HYBRID_DUMP -ErrorAction SilentlyContinue
        & $probeExe $ProxyPath 2>&1 | Out-Host
        $probeExit = $LASTEXITCODE
    } finally {
        if ($null -eq $oldLog) { Remove-Item Env:MESH_HYBRID_LOG_DIR -ErrorAction SilentlyContinue }
        else { $env:MESH_HYBRID_LOG_DIR = $oldLog }
        if ($null -eq $oldNoCrash) { Remove-Item Env:MESH_HYBRID_NO_CRASH_HANDLER -ErrorAction SilentlyContinue }
        else { $env:MESH_HYBRID_NO_CRASH_HANDLER = $oldNoCrash }
        if ($null -eq $oldDump) { Remove-Item Env:MESH_HYBRID_DUMP -ErrorAction SilentlyContinue }
        else { $env:MESH_HYBRID_DUMP = $oldDump }
    }
    Write-Host ("[crash_probe] exit code del probe: {0}" -f $probeExit)

    $capture = Join-Path $logsDir 'capture.jsonl'
    if (-not (Test-Path $capture)) { throw "falta capture.jsonl en $logsDir" }
    $lines = @(Get-Content -Path $capture | Where-Object { $_.Trim().Length -gt 0 })
    $attach = $null
    foreach ($ln in $lines) {
        try { $ev = $ln | ConvertFrom-Json } catch { continue }
        if ($ev.type -eq 'proxy_attach') { $attach = $ev; break }
    }
    if (-not $attach) { throw "capture.jsonl no contiene proxy_attach: $capture" }
    if (-not $attach.module) { throw 'proxy_attach sin campo module' }
    Write-Host ("[crash_probe] proxy_attach OK (pid={0} deferred={1} module={2})" -f `
        $attach.pid, $attach.deferred, $attach.module)

    $failedDir = Join-Path $logsDir 'failed'
    if (-not (Test-Path $failedDir)) { throw "falta directorio $failedDir" }
    $crashJsons = @(Get-ChildItem $failedDir -Filter 'crash_*.json' -ErrorAction SilentlyContinue | Sort-Object LastWriteTimeUtc -Descending)
    if ($crashJsons.Count -lt 1) { throw "no se genero crash_*.json en $failedDir" }
    $cj = $crashJsons[0]
    $cjObj = Get-Content -Raw -Path $cj.FullName | ConvertFrom-Json
    if (-not $cjObj.exception_code -or ($cjObj.exception_code -notmatch '^0x[0-9a-fA-F]{8}$')) {
        throw ("crash JSON sin exception_code valido: {0}" -f $cj.FullName)
    }
    if (-not ($cjObj.PSObject.Properties.Name -contains 'exception_records')) {
        throw 'crash JSON sin exception_records'
    }
    if (-not ($cjObj.PSObject.Properties.Name -contains 'last_events')) {
        throw 'crash JSON sin last_events'
    }
    if (-not $cjObj.log_dir) { throw 'crash JSON sin log_dir' }

    $baseName = [System.IO.Path]::GetFileNameWithoutExtension($cj.Name)
    $dmpPath = Join-Path $failedDir ($baseName + '.dmp')
    if (-not (Test-Path $dmpPath)) {
        if ($cjObj.crash_dump -and (Test-Path $cjObj.crash_dump)) {
            $dmpPath = $cjObj.crash_dump
        } else {
            throw "no existe minidump $dmpPath"
        }
    }
    $dmpSize = (Get-Item $dmpPath).Length
    if ($dmpSize -le 0) { throw "minidump vacio: $dmpPath" }

    Write-Host ("[crash_probe] crash JSON OK: {0} (exception_code={1}, module={2}, last_events={3})" -f `
        $cj.Name, $cjObj.exception_code, $cjObj.exception_module, @($cjObj.last_events).Count)
    Write-Host ("[crash_probe] minidump OK: {0} ({1} bytes)" -f $dmpPath, $dmpSize)
    Write-Host ("[crash_probe] OK: capture={0} json={1} dmp={2} size={3}" -f $capture, $cj.FullName, $dmpPath, $dmpSize)
} finally {
    Pop-Location
}
