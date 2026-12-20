#requires -Version 5.1
<#
build_and_warm.ps1 — Hito 4/4.1: compila Release, construye el .exe real
D3D12MeshletRender (copia en build/refs-samples, restore NuGet sin nuget.exe,
MSBuild Release x64), ejecuta el flujo offline (emit-sample-rs -> analyze ->
prepare -> analyze --cache-root -> mesh_warmer --exe-name) y ejecuta el sample
real con el proxy (build/warm_sample/sample_run), verificando capture.jsonl y
crashes. Nunca modifica refs/.

Parametros: -Config Release, -SkipBuild, -SkipSample, -SkipSampleExe,
 -SkipSampleRun, -SampleTimeoutSec N (defecto 8), -DryRun, -Threads N, -KeepStage.
#>
[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Config = 'Release',
    [switch]$SkipBuild,
    [switch]$SkipSample,
    [switch]$SkipSampleExe,
    [switch]$SkipSampleRun,
    [int]$SampleTimeoutSec = 8,
    [switch]$DryRun,
    [int]$Threads = 0,
    [switch]$KeepStage
)

$ErrorActionPreference = 'Stop'
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path

function Invoke-Native {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string[]]$Arguments
    )
    & $FilePath @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "comando fallo (exit $LASTEXITCODE): $FilePath $($Arguments -join ' ')"
    }
}

function Invoke-SampleProcess {
    param(
        [Parameter(Mandatory = $true)][string]$RunExe,
        [Parameter(Mandatory = $true)][string]$WorkingDir,
        [Parameter(Mandatory = $true)][string]$LogDir,
        [int]$TimeoutSec = 8,
        [string]$CacheDir = ''
    )
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $RunExe
    $psi.WorkingDirectory = $WorkingDir
    $psi.UseShellExecute = $false
    $psi.EnvironmentVariables['MESH_HYBRID_LOG_DIR'] = $LogDir
    foreach ($k in @('MESH_HYBRID_CACHE_DIR', 'MESH_HYBRID_REGISTRY', 'MESH_HYBRID_NO_CRASH_HANDLER', 'MESH_HYBRID_CAPTURE', 'MESH_HYBRID_PSO_CACHE')) {
        if ($psi.EnvironmentVariables.ContainsKey($k)) { $psi.EnvironmentVariables.Remove($k) }
    }
    if ($CacheDir) { $psi.EnvironmentVariables['MESH_HYBRID_CACHE_DIR'] = $CacheDir }
    # Hito 5A: captura opt-in; el sample/analisis offline necesitan pso/dispatch_mesh.
    $psi.EnvironmentVariables['MESH_HYBRID_CAPTURE'] = '1'
    $sampleProc = [System.Diagnostics.Process]::Start($psi)
    if (-not $sampleProc) { throw "no se pudo lanzar $RunExe" }
    $samplePid = $sampleProc.Id
    $timeoutMs = [Math]::Max(1, $TimeoutSec) * 1000
    $exited = $sampleProc.WaitForExit($timeoutMs)
    $closedByScript = $false
    $killedByScript = $false
    if (-not $exited) {
        $closedByScript = $true
        try { [void]$sampleProc.CloseMainWindow() } catch { }
        $exited = $sampleProc.WaitForExit(5000)
        if (-not $exited) {
            $killedByScript = $true
            try { $sampleProc.Kill() } catch { }
            [void]$sampleProc.WaitForExit(5000)
        }
    }
    $sampleExit = $null
    if ($sampleProc.HasExited) { $sampleExit = $sampleProc.ExitCode }
    try { $sampleProc.Dispose() } catch { }
    return [pscustomobject]@{
        Pid = $samplePid
        ExitCode = $sampleExit
        ClosedByScript = $closedByScript
        KilledByScript = $killedByScript
    }
}

function Find-DxcBin {
    $cands = New-Object System.Collections.Generic.List[string]
    $cands.Add((Join-Path $RepoRoot 'third_party\dxc\bin\x64'))
    $sdkRoots = New-Object System.Collections.Generic.List[string]
    if ($env:WindowsSdkDir) {
        $b = Join-Path $env:WindowsSdkDir 'bin'
        if (Test-Path $b) {
            Get-ChildItem $b -Directory -ErrorAction SilentlyContinue | ForEach-Object {
                $sdkRoots.Add((Join-Path $_.FullName 'x64'))
            }
        }
    }
    $kitsBin = 'C:\Program Files (x86)\Windows Kits\10\bin'
    if (Test-Path $kitsBin) {
        Get-ChildItem $kitsBin -Directory -ErrorAction SilentlyContinue | ForEach-Object {
            $sdkRoots.Add((Join-Path $_.FullName 'x64'))
        }
    }
    ($sdkRoots | Sort-Object -Descending -Unique) | ForEach-Object { $cands.Add($_) }
    foreach ($c in $cands) {
        if ((Test-Path (Join-Path $c 'dxc.exe')) -and
            (Test-Path (Join-Path $c 'dxcompiler.dll')) -and
            (Test-Path (Join-Path $c 'dxil.dll'))) {
            return $c
        }
    }
    return $null
}

function Get-Sha256Hex {
    param([Parameter(Mandatory = $true)][string]$Path)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $bytes = [System.IO.File]::ReadAllBytes($Path)
        $hash = $sha.ComputeHash($bytes)
        return (($hash | ForEach-Object { $_.ToString('x2') }) -join '')
    } finally {
        $sha.Dispose()
    }
}

function Find-MSBuild {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) {
        $vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
    }
    if (Test-Path $vswhere) {
        $found = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild `
            -find 'MSBuild\**\Bin\MSBuild.exe' 2>$null | Select-Object -First 1
        if ($found -and (Test-Path $found.Trim())) { return $found.Trim() }
    }
    $fallbacks = @(
        'C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe',
        'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe',
        'C:\Program Files\Microsoft Visual Studio\2022\Professional\MSBuild\Current\Bin\MSBuild.exe',
        'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\MSBuild\Current\Bin\MSBuild.exe'
    )
    foreach ($fb in $fallbacks) { if (Test-Path $fb) { return $fb } }
    throw 'MSBuild.exe no encontrado (vswhere ni fallback)'
}

function Restore-NuGetPackages {
    param(
        [Parameter(Mandatory = $true)][string]$PackagesDir,
        [Parameter(Mandatory = $true)][string]$CacheDir
    )
    $pkgs = @(
        @{ Id = 'Microsoft.Direct3D.D3D12'; Version = '1.618.3'; Folder = 'Microsoft.Direct3D.D3D12.1.618.3' },
        @{ Id = 'Microsoft.Direct3D.DXC'; Version = '1.8.2505.32'; Folder = 'Microsoft.Direct3D.DXC.1.8.2505.32' }
    )
    New-Item -ItemType Directory -Force -Path $PackagesDir | Out-Null
    New-Item -ItemType Directory -Force -Path $CacheDir | Out-Null
    try { [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12 } catch { }
    foreach ($p in $pkgs) {
        $target = Join-Path $PackagesDir $p.Folder
        $props = Join-Path $target ("build\native\" + $p.Id + ".props")
        $targets = Join-Path $target ("build\native\" + $p.Id + ".targets")
        if ((Test-Path $props) -and (Test-Path $targets)) {
            Write-Host ("  NuGet {0} ya extraido" -f $p.Folder)
            continue
        }
        $nupkg = Join-Path $CacheDir ($p.Id.ToLower() + '.' + $p.Version + '.nupkg')
        if (-not (Test-Path $nupkg)) {
            $url = 'https://api.nuget.org/v3-flatcontainer/' + $p.Id.ToLower() + '/' + $p.Version + '/' +
                $p.Id.ToLower() + '.' + $p.Version + '.nupkg'
            Write-Host ("  descargando {0}" -f $url)
            Invoke-WebRequest -Uri $url -OutFile $nupkg -UseBasicParsing -TimeoutSec 300
        }
        if (-not (Test-Path $nupkg)) { throw "no se pudo obtener $nupkg" }
        if (Test-Path $target) { Remove-Item $target -Recurse -Force }
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [System.IO.Compression.ZipFile]::ExtractToDirectory($nupkg, $target)
        if (-not ((Test-Path $props) -and (Test-Path $targets))) {
            throw "paquete NuGet incompleto: $target (faltan props/targets)"
        }
    }
}

function Find-D3D12CoreDll {
    param([Parameter(Mandatory = $true)][string]$PackagesDir)
    $pkg = Join-Path $PackagesDir 'Microsoft.Direct3D.D3D12.1.618.3'
    if (-not (Test-Path $pkg)) { return $null }
    $hits = @(Get-ChildItem $pkg -Recurse -Filter 'D3D12Core.dll' -ErrorAction SilentlyContinue |
        Sort-Object FullName)
    if ($hits.Count -eq 0) { return $null }
    $x64 = $hits | Where-Object { $_.FullName -match '\\x64\\' } | Select-Object -First 1
    if ($x64) { return $x64.FullName }
    return $hits[0].FullName
}

Push-Location $RepoRoot
try {
    $buildDir = Join-Path $RepoRoot 'build'
    $outDir = Join-Path $buildDir ("bin\" + $Config)
    $warmer = Join-Path $outDir 'mesh_warmer.exe'
    $proxy = Join-Path $outDir 'd3d12.dll'

    # ------------------------------------------------------------------
    # 1) Build Release (d3d12_proxy + mesh_warmer + tests)
    # ------------------------------------------------------------------
    if (-not $SkipBuild) {
        Write-Host "[1/6] cmake configure/build ($Config) ..."
        Invoke-Native -FilePath 'cmake' -Arguments @('-B', $buildDir, '-A', 'x64')
        Invoke-Native -FilePath 'cmake' -Arguments @('--build', $buildDir, '--config', $Config, '--target',
            'd3d12_proxy', 'mesh_warmer', 'mesh_registry_tests')
    } else {
        Write-Host "[1/6] -SkipBuild: usando binarios existentes"
    }
    if (-not (Test-Path $warmer)) { throw "no existe $warmer (compila primero o quita -SkipBuild)" }
    if (-not (Test-Path $proxy)) { throw "no existe $proxy (compila primero o quita -SkipBuild)" }

    # ------------------------------------------------------------------
    # 2) Copiar dxcompiler.dll / dxil.dll junto a d3d12.dll y mesh_warmer.exe
    # ------------------------------------------------------------------
    $dxcBin = Find-DxcBin
    if (-not $dxcBin) {
        throw "dxc.exe/dxcompiler.dll/dxil.dll no encontrados en third_party/dxc/bin/x64 ni Windows SDK bin/<ver>/x64"
    }
    Write-Host "[2/6] DXC: $dxcBin"
    foreach ($destDir in @((Split-Path -Parent $proxy), (Split-Path -Parent $warmer))) {
        Copy-Item (Join-Path $dxcBin 'dxcompiler.dll') (Join-Path $destDir 'dxcompiler.dll') -Force
        Copy-Item (Join-Path $dxcBin 'dxil.dll') (Join-Path $destDir 'dxil.dll') -Force
    }
    foreach ($dll in @('dxcompiler.dll', 'dxil.dll')) {
        if (-not (Test-Path (Join-Path (Split-Path -Parent $proxy) $dll))) { throw "falta $dll junto a d3d12.dll" }
        if (-not (Test-Path (Join-Path (Split-Path -Parent $warmer) $dll))) { throw "falta $dll junto a mesh_warmer.exe" }
    }

    if ($SkipSample) {
        Write-Host "[3/6] -SkipSample: no se prepara ni ejecuta el sample D3D12MeshShaders"
        Write-Host "build_and_warm: OK (solo build/copia DXC)"
        return
    }

    # ------------------------------------------------------------------
    # 3) Preparar/compilar sample real sin escribir en refs/
    # ------------------------------------------------------------------
    Write-Host "[3/6] Preparando sample D3D12MeshShaders en build/refs-samples ..."
    $sampleRefSrc = Join-Path $RepoRoot 'refs\D3D12MeshShaders\Samples\Desktop\D3D12MeshShaders\src'
    $sampleCopy = Join-Path $RepoRoot 'build\refs-samples\D3D12MeshShaders'
    $copySrc = Join-Path $sampleCopy 'src'
    $copyMr = Join-Path $copySrc 'MeshletRender'
    New-Item -ItemType Directory -Force -Path $copyMr | Out-Null
    Copy-Item (Join-Path $sampleRefSrc 'MeshletRender\*') $copyMr -Recurse -Force

    $assetsRef = Join-Path $sampleRefSrc 'Assets'
    $assetsCopy = Join-Path $copySrc 'Assets'
    if (-not (Test-Path $assetsRef)) { throw "no existe $assetsRef" }
    if (Test-Path $assetsCopy) { Remove-Item $assetsCopy -Recurse -Force }
    Copy-Item $assetsRef $assetsCopy -Recurse -Force

    $packagesDir = Join-Path $copySrc 'packages'
    $packagesCache = Join-Path $buildDir 'packages_cache'
    Restore-NuGetPackages -PackagesDir $packagesDir -CacheDir $packagesCache

    $sampleExeDir = Join-Path $copyMr ("bin\x64\" + $Config)
    $sampleExe = Join-Path $sampleExeDir 'D3D12MeshletRender.exe'
    $sampleCoreDll = $null
    if (-not $SkipSampleExe) {
        $msbuild = Find-MSBuild
        $vcxproj = Join-Path $copyMr 'D3D12MeshletRender.vcxproj'
        Write-Host ("  MSBuild: {0} ({1}|x64)" -f $msbuild, $Config)
        $oldPath = $env:PATH
        $env:PATH = $dxcBin + ';' + $env:PATH
        try {
            Invoke-Native -FilePath $msbuild -Arguments @($vcxproj, ("/p:Configuration=" + $Config),
                '/p:Platform=x64', '/m', '/nologo', '/v:minimal')
        } finally {
            $env:PATH = $oldPath
        }
        if (-not (Test-Path $sampleExe)) { throw "no se genero $sampleExe" }
        $msExeCso = Join-Path $sampleExeDir 'MeshletMS.cso'
        $psExeCso = Join-Path $sampleExeDir 'MeshletPS.cso'
        if (-not (Test-Path $msExeCso)) { throw "no se genero $msExeCso" }
        if (-not (Test-Path $psExeCso)) { throw "no se genero $psExeCso" }
        $coreCandidate = Join-Path $sampleExeDir 'D3D12\D3D12Core.dll'
        if (Test-Path $coreCandidate) {
            $sampleCoreDll = $coreCandidate
        } else {
            $sampleCoreDll = Find-D3D12CoreDll -PackagesDir $packagesDir
        }
        if (-not $sampleCoreDll -or -not (Test-Path $sampleCoreDll)) {
            throw "D3D12Core.dll no encontrado en el paquete Microsoft.Direct3D.D3D12.1.618.3"
        }
        if (-not (Test-Path (Join-Path $assetsCopy 'Dragon_LOD0.bin'))) {
            throw "falta asset Dragon_LOD0.bin en $assetsCopy"
        }
        Write-Host ("  sample exe OK: {0}" -f $sampleExe)
    } else {
        Write-Host "[3/6] -SkipSampleExe: no se compila D3D12MeshletRender.exe"
        if (Test-Path $sampleExe) {
            $coreCandidate = Join-Path $sampleExeDir 'D3D12\D3D12Core.dll'
            if (Test-Path $coreCandidate) { $sampleCoreDll = $coreCandidate }
            else { $sampleCoreDll = Find-D3D12CoreDll -PackagesDir $packagesDir }
        }
    }

    # Hito 5B (M-1): Agility 1.618.3 junto a mesh_warmer.exe para
    # --sdk-version 618 --sdk-path .\D3D12\ (mismo runtime que sample/proxy).
    if (-not $sampleCoreDll -or -not (Test-Path $sampleCoreDll)) {
        $sampleCoreDll = Find-D3D12CoreDll -PackagesDir $packagesDir
    }
    if (-not $sampleCoreDll -or -not (Test-Path $sampleCoreDll)) {
        throw "no hay D3D12Core.dll de Agility 1.618.3 para mesh_warmer"
    }
    $warmerAgilityDir = Join-Path (Split-Path -Parent $warmer) 'D3D12'
    New-Item -ItemType Directory -Force -Path $warmerAgilityDir | Out-Null
    $warmerAgilityCore = Join-Path $warmerAgilityDir 'D3D12Core.dll'
    Copy-Item $sampleCoreDll $warmerAgilityCore -Force
    if (-not (Test-Path $warmerAgilityCore)) { throw "no se copio D3D12Core.dll a $warmerAgilityCore" }
    Write-Host ("  Agility D3D12Core junto a mesh_warmer: {0}" -f $warmerAgilityCore)

    $msHlsl = Join-Path $copyMr 'MeshletMS.hlsl'
    $psHlsl = Join-Path $copyMr 'MeshletPS.hlsl'
    $dxcExe = Join-Path $dxcBin 'dxc.exe'

    $warmSample = Join-Path $RepoRoot 'build\warm_sample'
    if (Test-Path $warmSample) { Remove-Item $warmSample -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $warmSample | Out-Null
    $msCso = Join-Path $warmSample 'MeshletMS.cso'
    $psCso = Join-Path $warmSample 'MeshletPS.cso'
    Invoke-Native -FilePath $dxcExe -Arguments @('-nologo', '-E', 'main', '-T', 'ms_6_5', '-Zi', '-Qembed_debug',
        $msHlsl, '-Fo', $msCso)
    Invoke-Native -FilePath $dxcExe -Arguments @('-nologo', '-E', 'main', '-T', 'ps_6_3', '-Zi', '-Qembed_debug',
        $psHlsl, '-Fo', $psCso)

    # ------------------------------------------------------------------
    # 4) Workspace limpio build/warm_sample: emit RS, capture, analyze,
    #    prepare, analyze --cache-root y mesh_warmer --exe-name
    # ------------------------------------------------------------------
    Write-Host "[4/6] Workspace $warmSample ..."
    $emitOut = & $warmer --emit-sample-rs $warmSample
    if ($LASTEXITCODE -ne 0) { throw "mesh_warmer --emit-sample-rs fallo (exit $LASTEXITCODE)" }
    if ($emitOut) { $emitOut | ForEach-Object { Write-Host $_ } }
    $rsDir = Join-Path $warmSample 'rs'
    $origRs = Get-ChildItem $rsDir -Filter '*.orig.bin' -ErrorAction SilentlyContinue | Sort-Object Name | Select-Object -First 1
    if (-not $origRs) { throw "no se genero rs/*.orig.bin en $rsDir" }
    $rootSigHash = Get-Sha256Hex $origRs.FullName

    $shadersDir = Join-Path $warmSample 'shaders'
    New-Item -ItemType Directory -Force -Path $shadersDir | Out-Null
    $msSha = Get-Sha256Hex $msCso
    $psSha = Get-Sha256Hex $psCso
    Copy-Item $msCso (Join-Path $shadersDir ($msSha + '.ms.dxil')) -Force
    Copy-Item $psCso (Join-Path $shadersDir ($psSha + '.ps.dxil')) -Force

    $capturePath = Join-Path $warmSample 'capture.jsonl'
    $captureLine = '{"type":"pso","ms_hash":"' + $msSha + '","ps_hash":"' + $psSha +
        '","as_hash":null,"root_sig_hash":"' + $rootSigHash +
        '","root_sig_hash_source":"serialized_blob","mesh_group_id":null}'
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($capturePath, ($captureLine + "`n"), $utf8NoBom)

    $regDir = Join-Path $warmSample 'reg'
    New-Item -ItemType Directory -Force -Path $regDir | Out-Null
    $registry = Join-Path $regDir 'mesh_registry.bin'
    $cacheRootRel = 'cache\translated'
    $analyzePy = Join-Path $RepoRoot 'tools\analyze_meshes.py'

    Write-Host "  analyze_meshes.py (sin cache)..."
    Invoke-Native -FilePath 'python' -Arguments @($analyzePy, '--assets-root', $assetsCopy, '--logs',
        $capturePath, '--out-dir', $regDir)

    # Cache limpio en cada ejecucion para no arrastrar bundles de layout_hash
    # antiguos (root_sig_hash/layout pueden cambiar con las fuentes del sample).
    $cacheRootAbs = Join-Path $RepoRoot $cacheRootRel
    if (Test-Path $cacheRootAbs) { Remove-Item $cacheRootAbs -Recurse -Force }
    $psoCacheRepo = Join-Path $RepoRoot 'cache\pso_cache.bin'
    if (Test-Path $psoCacheRepo) {
        Remove-Item $psoCacheRepo -Force
        Write-Host "  cache\pso_cache.bin previo eliminado"
    }

    Write-Host "  mesh_warmer --prepare..."
    Invoke-Native -FilePath $warmer -Arguments @('--prepare', '--log-dir', $warmSample, '--registry', $registry,
        '--cache-root', $cacheRootRel)

    Write-Host "  analyze_meshes.py --cache-root $cacheRootRel..."
    Invoke-Native -FilePath 'python' -Arguments @($analyzePy, '--assets-root', $assetsCopy, '--logs',
        $capturePath, '--cache-root', $cacheRootRel, '--out-dir', $regDir)

    $report = Join-Path $warmSample 'warmer_report.json'
    $warmArgs = @(
        '--registry', $registry,
        '--log-dir', $warmSample,
        '--cache-root', $cacheRootRel,
        '--rs-dir', $rsDir,
        '--shaders-dir', $shadersDir,
        '--report', $report,
        '--exe-name', 'D3D12MeshletRender.exe',
        '--pso-cache', 'cache\pso_cache.bin',
        '--sdk-version', '618',
        '--sdk-path', '.\D3D12\'
    )
    if ($Threads -gt 0) { $warmArgs += @('--threads', [string]$Threads) }
    if ($DryRun) { $warmArgs += '--dry-run' }
    if ($KeepStage) { $warmArgs += '--keep-stage' }

    Write-Host "  mesh_warmer --exe-name D3D12MeshletRender.exe..."
    $oldPsoCacheEnv = $env:MESH_HYBRID_PSO_CACHE
    try {
        Remove-Item Env:MESH_HYBRID_PSO_CACHE -ErrorAction SilentlyContinue
        Invoke-Native -FilePath $warmer -Arguments $warmArgs
    } finally {
        if ($null -ne $oldPsoCacheEnv) { $env:MESH_HYBRID_PSO_CACHE = $oldPsoCacheEnv }
    }

    if (-not (Test-Path $report)) { throw "no existe el reporte $report" }
    $rep = Get-Content -Raw -Path $report | ConvertFrom-Json
    if ($DryRun) {
        if ([int]$rep.psos_total -lt 1) { throw "dry-run: psos_total=$($rep.psos_total) < 1" }
        if ([int]$rep.psos_failed -ne 0) { throw "dry-run: psos_failed=$($rep.psos_failed)" }
    } else {
        if ([int]$rep.psos_compiled -lt 1) { throw "psos_compiled=$($rep.psos_compiled) < 1" }
        if ([int]$rep.psos_failed -ne 0) { throw "psos_failed=$($rep.psos_failed)" }
    }
    $psoCacheRepo = Join-Path $RepoRoot 'cache\pso_cache.bin'
    $psoCacheInfo = $null
    if (-not $DryRun) {
        $repNames = @($rep.PSObject.Properties.Name)
        if (-not ($repNames -contains 'pso_cache_written')) {
            throw 'warmer_report.json sin pso_cache_written (mesh_warmer sin soporte CachedPSO)'
        }
        if (-not [bool]$rep.pso_cache_written) {
            throw ("mesh_warmer no escribio cache/pso_cache.bin (pso_cache_written={0}, error={1})" -f $rep.pso_cache_written, $rep.pso_cache_error)
        }
        if (-not ($repNames -contains 'pso_cache_entries')) {
            throw 'warmer_report.json sin pso_cache_entries'
        }
        if ([int]$rep.pso_cache_entries -lt 1) {
            throw ("pso_cache_entries={0} < 1" -f $rep.pso_cache_entries)
        }
        if (-not (Test-Path $psoCacheRepo)) { throw "no se genero $psoCacheRepo" }
        $psoCacheItem = Get-Item $psoCacheRepo
        $psoCacheInfo = [ordered]@{
            path = $psoCacheRepo
            entries = [int]$rep.pso_cache_entries
            bytes = $psoCacheItem.Length
            last_write_utc = $psoCacheItem.LastWriteTimeUtc
            sha256 = (Get-Sha256Hex $psoCacheRepo)
        }
        Write-Host ("OK: pso_cache.bin entries={0} bytes={1} sha256={2}" -f $psoCacheInfo.entries, $psoCacheInfo.bytes, $psoCacheInfo.sha256)
    } else {
        Write-Host 'dry-run: pso_cache.bin no requerido'
    }
    Write-Host ("OK: psos_total={0} compiled={1} failed={2} bundles_valid={3} commit={4} adapter={5}" -f `
        $rep.psos_total, $rep.psos_compiled, $rep.psos_failed, $rep.bundles_valid, $rep.commit_status, $rep.adapter)
    Write-Host ("report: {0}" -f $report)

    # ------------------------------------------------------------------
    # 6) Ejecutar el sample real con el proxy en build/warm_sample/sample_run
    # ------------------------------------------------------------------
    if ($SkipSampleRun) {
        Write-Host "[6/6] -SkipSampleRun: no se ejecuta D3D12MeshletRender.exe"
        return
    }
    if (-not (Test-Path $sampleExe)) {
        Write-Host ("[6/6] -SkipSampleExe sin exe previo: no se ejecuta el sample ({0} no existe)" -f $sampleExe)
        return
    }
    if (-not $sampleCoreDll -or -not (Test-Path $sampleCoreDll)) {
        throw "no hay D3D12Core.dll para ejecutar el sample"
    }
    $cacheRootAbs = Join-Path $RepoRoot $cacheRootRel
    if (-not (Test-Path $cacheRootAbs)) { throw "no existe cache root $cacheRootAbs" }

    # ------------------------------------------------------------------
    # 5b) Hito 5A NanFree 2-pass: prewarm con registro 1 (bundle sanitizado)
    #     reconvierte atomicamente a NanFreeFast; despues se regenera el
    #     registro desde la cache y el sample final usa from_cache=1 nan_free=1.
    # ------------------------------------------------------------------
    Write-Host "[5b/6] prewarm NanFree con proxy (registro 1 -> reconversion)..."
    $prewarmRun = Join-Path $warmSample 'prewarm_run'
    if (Test-Path $prewarmRun) { Remove-Item $prewarmRun -Recurse -Force }
    $prewarmAssets = Join-Path $prewarmRun 'Assets'
    $prewarmD3D12 = Join-Path $prewarmRun 'D3D12'
    $prewarmLogs = Join-Path $prewarmRun 'logs'
    $prewarmCwd = Join-Path $prewarmRun 'run'
    foreach ($d in @($prewarmRun, $prewarmAssets, $prewarmD3D12, $prewarmLogs, $prewarmCwd)) {
        New-Item -ItemType Directory -Force -Path $d | Out-Null
    }
    $prewarmExe = Join-Path $prewarmRun 'D3D12MeshletRender.exe'
    Copy-Item $sampleExe $prewarmExe -Force
    Copy-Item $msCso (Join-Path $prewarmRun 'MeshletMS.cso') -Force
    Copy-Item $psCso (Join-Path $prewarmRun 'MeshletPS.cso') -Force
    Copy-Item $sampleCoreDll (Join-Path $prewarmD3D12 'D3D12Core.dll') -Force
    Copy-Item (Join-Path $assetsCopy '*') $prewarmAssets -Recurse -Force
    Copy-Item $proxy (Join-Path $prewarmRun 'd3d12.dll') -Force
    Copy-Item (Join-Path $dxcBin 'dxcompiler.dll') (Join-Path $prewarmRun 'dxcompiler.dll') -Force
    Copy-Item (Join-Path $dxcBin 'dxil.dll') (Join-Path $prewarmRun 'dxil.dll') -Force
    Copy-Item $registry (Join-Path $prewarmLogs 'mesh_registry.bin') -Force
    $prewarmProc = Invoke-SampleProcess -RunExe $prewarmExe -WorkingDir $prewarmCwd -LogDir $prewarmLogs `
        -TimeoutSec $SampleTimeoutSec -CacheDir $cacheRootAbs
    Write-Host ("[5b/6] prewarm exe={0} pid={1} exit={2} closedByScript={3} killed={4}" -f `
        $prewarmExe, $prewarmProc.Pid, $prewarmProc.ExitCode, $prewarmProc.ClosedByScript, $prewarmProc.KilledByScript)

    $prewarmCapture = Join-Path $prewarmLogs 'capture.jsonl'
    if (-not (Test-Path $prewarmCapture)) { throw "prewarm NanFree no genero $prewarmCapture" }
    $prewarmConvertMsgs = New-Object System.Collections.Generic.List[string]
    foreach ($ln in @(Get-Content -Path $prewarmCapture)) {
        if (-not $ln -or $ln.Trim().Length -eq 0) { continue }
        try { $ev = $ln | ConvertFrom-Json } catch { continue }
        if ($ev.type -eq 'log' -and $ev.msg -match 'ConvertMeshShader') {
            $prewarmConvertMsgs.Add([string]$ev.msg)
        }
    }
    if ($prewarmConvertMsgs.Count -lt 1) { throw 'prewarm NanFree no registro ConvertMeshShader' }
    $prewarmConv = $prewarmConvertMsgs[0]
    if ($prewarmConv -notmatch 'ok=1') { throw ("prewarm NanFree: ConvertMeshShader no ok=1: {0}" -f $prewarmConv) }
    if ($prewarmConv -notmatch 'nan_free=1') { throw ("prewarm NanFree no reconvirtio a NanFreeFast (nan_free=0): {0}" -f $prewarmConv) }
    if ($prewarmConv -notmatch 'from_cache=0') { throw ("prewarm NanFree no reconvirtio el bundle cacheado sanitizado (from_cache=1): {0}" -f $prewarmConv) }

    Write-Host "  analyze_meshes.py --cache-root $cacheRootRel (registro NanFree)..."
    Invoke-Native -FilePath 'python' -Arguments @($analyzePy, '--assets-root', $assetsCopy, '--logs',
        $capturePath, '--cache-root', $cacheRootRel, '--out-dir', $regDir)
    $meshReportPath = Join-Path $regDir 'mesh_report.json'
    if (-not (Test-Path $meshReportPath)) { throw "no existe $meshReportPath tras regenerar registro NanFree" }
    $meshRep = Get-Content -Raw -Path $meshReportPath | ConvertFrom-Json
    $expectFastVariant = ([int]$meshRep.summary.fast_path_entries -ge 1)
    if (-not $expectFastVariant) { throw 'el registro NanFree regenerado no tiene entradas STATIC_FAST_PATH' }
    if (-not (Test-Path $registry)) { throw "no se regenero $registry (NanFree)" }

    # Hito 5B (M-2): el bundle NanFree final tiene otro bundle_crc32 que el
    # sanitizado inicial; regenerar cache/pso_cache.bin con mesh_warmer sobre el
    # bundle+registro NanFree definitivos antes de copiarlo a sample_run.
    Write-Host "  mesh_warmer --exe-name D3D12MeshletRender.exe (NanFree final, pso_cache)..."
    $psoCacheInfoPreNanFree = $psoCacheInfo
    if (Test-Path $psoCacheRepo) { Remove-Item $psoCacheRepo -Force }
    $oldPsoCacheEnvFinal = $env:MESH_HYBRID_PSO_CACHE
    try {
        Remove-Item Env:MESH_HYBRID_PSO_CACHE -ErrorAction SilentlyContinue
        Invoke-Native -FilePath $warmer -Arguments $warmArgs
    } finally {
        if ($null -ne $oldPsoCacheEnvFinal) { $env:MESH_HYBRID_PSO_CACHE = $oldPsoCacheEnvFinal }
    }
    if (-not (Test-Path $report)) { throw "no existe el reporte $report tras regenerar pso_cache NanFree" }
    $repFinal = Get-Content -Raw -Path $report | ConvertFrom-Json
    if ($DryRun) {
        if ([int]$repFinal.psos_total -lt 1) { throw "dry-run: psos_total=$($repFinal.psos_total) < 1 (final)" }
        if ([int]$repFinal.psos_failed -ne 0) { throw "dry-run: psos_failed=$($repFinal.psos_failed) (final)" }
    } else {
        if ([int]$repFinal.psos_compiled -lt 1) { throw "psos_compiled=$($repFinal.psos_compiled) < 1 (final)" }
        if ([int]$repFinal.psos_failed -ne 0) { throw "psos_failed=$($repFinal.psos_failed) (final)" }
        if ([int]$repFinal.bundles_valid -lt 1) { throw "bundles_valid=$($repFinal.bundles_valid) < 1 (final)" }
        $repFinalNames = @($repFinal.PSObject.Properties.Name)
        if (-not ($repFinalNames -contains 'pso_cache_written')) { throw 'warmer_report.json final sin pso_cache_written' }
        if (-not [bool]$repFinal.pso_cache_written) {
            throw ("mesh_warmer final no escribio cache/pso_cache.bin (pso_cache_written={0}, error={1})" -f $repFinal.pso_cache_written, $repFinal.pso_cache_error)
        }
        if (-not ($repFinalNames -contains 'pso_cache_entries')) { throw 'warmer_report.json final sin pso_cache_entries' }
        if ([int]$repFinal.pso_cache_entries -lt 1) { throw ("pso_cache_entries final={0} < 1" -f $repFinal.pso_cache_entries) }
        if (-not (Test-Path $psoCacheRepo)) { throw "no se genero $psoCacheRepo tras regenerar NanFree" }
        $psoCacheItemFinal = Get-Item $psoCacheRepo
        $psoCacheInfoFinal = [ordered]@{
            path = $psoCacheRepo
            entries = [int]$repFinal.pso_cache_entries
            bytes = $psoCacheItemFinal.Length
            last_write_utc = $psoCacheItemFinal.LastWriteTimeUtc
            sha256 = (Get-Sha256Hex $psoCacheRepo)
        }
        if ($null -ne $psoCacheInfoPreNanFree) {
            $sameBytes = ($psoCacheInfoFinal.bytes -eq $psoCacheInfoPreNanFree.bytes)
            $sameHash = ($psoCacheInfoFinal.sha256 -eq $psoCacheInfoPreNanFree.sha256)
            $notNewer = ($psoCacheInfoFinal.last_write_utc -le $psoCacheInfoPreNanFree.last_write_utc)
            if ($sameHash -and $sameBytes -and $notNewer) {
                throw "cache/pso_cache.bin no se actualizo tras regenerar el bundle/registro NanFree"
            }
        }
        $psoCacheInfo = $psoCacheInfoFinal
        Write-Host ("OK: pso_cache.bin NanFree entries={0} bytes={1} sha256={2}" -f $psoCacheInfo.entries, $psoCacheInfo.bytes, $psoCacheInfo.sha256)
    }

    Write-Host "[6/6] Ejecutando sample real con proxy en build/warm_sample/sample_run ..."
    $sampleRun = Join-Path $warmSample 'sample_run'
    if (Test-Path $sampleRun) { Remove-Item $sampleRun -Recurse -Force }
    $sampleRunAssets = Join-Path $sampleRun 'Assets'
    $sampleRunD3D12 = Join-Path $sampleRun 'D3D12'
    $sampleRunLogs = Join-Path $sampleRun 'logs'
    $sampleRunCache = Join-Path $sampleRun 'cache'
    $sampleRunCwd = Join-Path $sampleRun 'run'
    foreach ($d in @($sampleRun, $sampleRunAssets, $sampleRunD3D12, $sampleRunLogs, $sampleRunCache, $sampleRunCwd)) {
        New-Item -ItemType Directory -Force -Path $d | Out-Null
    }
    $runExe = Join-Path $sampleRun 'D3D12MeshletRender.exe'
    Copy-Item $sampleExe $runExe -Force
    Copy-Item $msCso (Join-Path $sampleRun 'MeshletMS.cso') -Force
    Copy-Item $psCso (Join-Path $sampleRun 'MeshletPS.cso') -Force
    Copy-Item $sampleCoreDll (Join-Path $sampleRunD3D12 'D3D12Core.dll') -Force
    Copy-Item (Join-Path $assetsCopy '*') $sampleRunAssets -Recurse -Force
    Copy-Item $proxy (Join-Path $sampleRun 'd3d12.dll') -Force
    Copy-Item (Join-Path $dxcBin 'dxcompiler.dll') (Join-Path $sampleRun 'dxcompiler.dll') -Force
    Copy-Item (Join-Path $dxcBin 'dxil.dll') (Join-Path $sampleRun 'dxil.dll') -Force
    Copy-Item $registry (Join-Path $sampleRunLogs 'mesh_registry.bin') -Force
    Copy-Item $cacheRootAbs (Join-Path $sampleRunCache 'translated') -Recurse -Force
    if (-not $DryRun -and $psoCacheInfo) {
        $sampleRunPsoCache = Join-Path $sampleRunCache 'pso_cache.bin'
        Copy-Item $psoCacheRepo $sampleRunPsoCache -Force
        if (-not (Test-Path $sampleRunPsoCache)) { throw "no se copio pso_cache.bin a $sampleRunPsoCache" }
    }

    $sampleProc = Invoke-SampleProcess -RunExe $runExe -WorkingDir $sampleRunCwd -LogDir $sampleRunLogs `
        -TimeoutSec $SampleTimeoutSec
    $samplePid = $sampleProc.Pid
    $sampleExit = $sampleProc.ExitCode
    $closedByScript = $sampleProc.ClosedByScript
    $killedByScript = $sampleProc.KilledByScript

    $captureFile = Join-Path $sampleRunLogs 'capture.jsonl'
    $attachCount = 0
    $sessionCount = 0
    $psoCount = 0
    $dispatchCount = 0
    $logErrorCount = 0
    $parseErrors = 0
    $emulatedDispatches = 0
    $skippedDispatches = 0
    $legacyDispatches = 0
    $convertCount = 0
    $convertFromCacheNanFree = 0
    $variantFastCount = 0
    $variantFallbackCount = 0
    $psoCacheLoadedCount = 0
    $psoCacheHitCount = 0
    $psoCacheRejectedCount = 0
    $psoCacheIgnoredCount = 0
    if (Test-Path $captureFile) {
        foreach ($ln in @(Get-Content -Path $captureFile)) {
            if (-not $ln -or $ln.Trim().Length -eq 0) { continue }
            try { $ev = $ln | ConvertFrom-Json } catch { ++$parseErrors; continue }
            switch ($ev.type) {
                'proxy_attach' { ++$attachCount }
                'session_start' { ++$sessionCount }
                'pso' { ++$psoCount }
                'dispatch_mesh' {
                    ++$dispatchCount
                    # El proxy emite emulated=true|false en dispatch_mesh.
                    if ($ev.PSObject.Properties.Name -contains 'emulated') {
                        if ($ev.emulated -eq $true) { ++$emulatedDispatches }
                        else { ++$skippedDispatches }
                    } else {
                        ++$legacyDispatches
                    }
                }
                'log' {
                    if ($ev.level -eq 'error' -or $ev.level -eq 'warn') { ++$logErrorCount }
                    if ($ev.msg -match 'ConvertMeshShader') {
                        ++$convertCount
                        if ($ev.msg -match 'from_cache=1' -and $ev.msg -match 'nan_free=1') { ++$convertFromCacheNanFree }
                    }
                    if ($ev.msg -match 'DispatchMesh emulado variant=FAST') { ++$variantFastCount }
                    elseif ($ev.msg -match 'DispatchMesh emulado variant=FALLBACK') { ++$variantFallbackCount }
                    if ($ev.msg -match 'emu: pso_cache') {
                        if ($ev.msg -match 'emu: pso_cache cargado') { ++$psoCacheLoadedCount }
                        if ($ev.msg -match 'emu: pso_cache hit') { ++$psoCacheHitCount }
                        if ($ev.msg -match 'emu: pso_cache rechazado') { ++$psoCacheRejectedCount }
                        if ($ev.msg -match 'emu: pso_cache ignorado') { ++$psoCacheIgnoredCount }
                    }
                }
            }
        }
    }
    $failedDirRun = Join-Path $sampleRunLogs 'failed'
    $crashJsons = @(Get-ChildItem $failedDirRun -Filter 'crash_*.json' -ErrorAction SilentlyContinue)
    $crashDmps = @(Get-ChildItem $failedDirRun -Filter 'crash_*.dmp' -ErrorAction SilentlyContinue)
    $failJsons = @(Get-ChildItem $failedDirRun -Filter '*.json' -ErrorAction SilentlyContinue)

    Write-Host ("[6/6] sample exe={0} pid={1} exit={2} closedByScript={3} killed={4}" -f `
        $runExe, $samplePid, $sampleExit, $closedByScript, $killedByScript)
    Write-Host ("[6/6] capture: PROXY_ATTACH={0} SESSION_START={1} PSO={2} DISPATCH_MESH={3} emulated={4} skipped={5} log_warn_err={6} parse_errors={7}" -f `
        $attachCount, $sessionCount, $psoCount, $dispatchCount, $emulatedDispatches, $skippedDispatches, $logErrorCount, $parseErrors)
    Write-Host ("[6/6] pso_cache: cargado={0} hit={1} rechazado={2} ignorado={3}" -f `
        $psoCacheLoadedCount, $psoCacheHitCount, $psoCacheRejectedCount, $psoCacheIgnoredCount)

    if ($crashJsons.Count -gt 0 -or $crashDmps.Count -gt 0) {
        Write-Host "ERROR: crash detectado durante el sample:"
        foreach ($f in $crashJsons) {
            Write-Host ("  crash json: {0}" -f $f.FullName)
            try { Get-Content -Raw -Path $f.FullName | Write-Host } catch { }
        }
        foreach ($f in $crashDmps) {
            Write-Host ("  crash dmp: {0} ({1} bytes)" -f $f.FullName, (Get-Item $f.FullName).Length)
        }
        foreach ($f in $failJsons) {
            if ($crashJsons.FullName -notcontains $f.FullName) {
                Write-Host ("  failed json: {0}" -f $f.FullName)
                try { Get-Content -Raw -Path $f.FullName | Write-Host } catch { }
            }
        }
        throw "el sample con proxy ha fallado (crash en $failedDirRun)"
    }
    if (-not (Test-Path $captureFile)) { throw "no existe $captureFile tras ejecutar el sample" }
    if ($killedByScript) {
        throw "el sample no termino 5 s tras CloseMainWindow; se mato (pid=$samplePid)"
    }
    if ($sampleExit -ne 0) {
        Write-Host "ERROR: exit code no cero; diagnosticos en $failedDirRun :"
        foreach ($f in $failJsons) {
            Write-Host ("  failed json: {0}" -f $f.FullName)
            try { Get-Content -Raw -Path $f.FullName | Write-Host } catch { }
        }
        throw "el sample termino con exit code $sampleExit"
    }
    if ($failJsons.Count -gt 0) {
        Write-Host ("ERROR: sample final genero {0} fichero(s) en {1}:" -f $failJsons.Count, $failedDirRun)
        foreach ($f in $failJsons) {
            Write-Host ("  failed json: {0}" -f $f.FullName)
            try { Get-Content -Raw -Path $f.FullName | Write-Host } catch { }
        }
        throw "el sample con proxy ha dejado ficheros en logs/failed ($failedDirRun)"
    }
    if ($attachCount -lt 1) { throw "capture.jsonl sin evento proxy_attach" }
    if ($sessionCount -lt 1) { throw "capture.jsonl sin evento session_start" }
    if ($psoCount -lt 1) { throw "capture.jsonl sin eventos pso del sample" }
    if ($dispatchCount -lt 1) {
        Write-Warning "capture.jsonl sin dispatch_mesh (solo pso/emulacion; el frame no llego a DispatchMesh)"
    }
    if ($dispatchCount -lt 1 -or $emulatedDispatches -le 0) {
        throw ("capture.jsonl con {0} dispatch_mesh pero 0 emulados (skipped={1}): regresion, todos los DispatchMesh se saltaron" -f `
            $dispatchCount, $skippedDispatches)
    }
    if ($skippedDispatches -gt 0) {
        throw ("capture.jsonl con {0} dispatch_mesh saltados (emulated={1}, skipped={2}): regresion de emulacion" -f `
            $dispatchCount, $emulatedDispatches, $skippedDispatches)
    }
    if ($convertCount -lt 1 -or $convertFromCacheNanFree -ne $convertCount) {
        throw ("sample final: ConvertMeshShader no fue from_cache=1 nan_free=1 (eventos={0}, ok={1})" -f `
            $convertCount, $convertFromCacheNanFree)
    }
    if ($expectFastVariant) {
        if ($variantFastCount -lt 1) { throw "sample final no registro DispatchMesh emulado variant=FAST" }
        if ($variantFallbackCount -ne 0) { throw "sample final registro DispatchMesh emulado variant=FALLBACK inesperado" }
    }
    if (-not $DryRun) {
        if ($psoCacheLoadedCount -lt 1) {
            throw "sample final: capture.jsonl sin 'emu: pso_cache cargado' (CachedPSO no cargado)"
        }
        if ($psoCacheHitCount -lt 1) {
            throw "sample final: capture.jsonl sin 'emu: pso_cache hit' (CachedPSO no reutilizado)"
        }
        if ($psoCacheRejectedCount -ne 0) {
            throw ("sample final: capture.jsonl con {0} 'emu: pso_cache rechazado'" -f $psoCacheRejectedCount)
        }
        if ($psoCacheIgnoredCount -ne 0) {
            throw ("sample final: capture.jsonl con {0} 'emu: pso_cache ignorado'" -f $psoCacheIgnoredCount)
        }
    }
    if ($convertFromCacheNanFree -eq $convertCount -and $convertCount -ge 1 -and $failJsons.Count -eq 0) {
        Write-Host ("[6/6] soft-check OK: sample final from_cache=1 nan_free=1 (eventos={0}) y failed/ vacio" -f $convertCount)
    } else {
        Write-Warning ("soft-check: sample final from_cache=1 nan_free=1 eventos={0}/{1}, failed={2}" -f $convertFromCacheNanFree, $convertCount, $failJsons.Count)
    }
    if ($psoCacheInfo) {
        $sampleRunPsoCacheCheck = Join-Path $sampleRunCache 'pso_cache.bin'
        if (Test-Path $sampleRunPsoCacheCheck) {
            Write-Host ("[6/6] soft-check OK: pso_cache.bin presente en {0}" -f $sampleRunPsoCacheCheck)
        } else {
            Write-Warning ("soft-check: falta pso_cache.bin en {0}" -f $sampleRunCache)
        }
    }
    Write-Host ("[6/6] SAMPLE OK: exe={0} pid={1} exit={2} pso={3} dispatch_mesh={4}" -f `
        $runExe, $samplePid, $sampleExit, $psoCount, $dispatchCount)
    Write-Host ("[6/6] evidencia: {0}" -f $captureFile)
} finally {
    Pop-Location
}
