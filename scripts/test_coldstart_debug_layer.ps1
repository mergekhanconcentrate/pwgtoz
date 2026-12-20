#requires -Version 5.1
<#
test_coldstart_debug_layer.ps1 - CTest determinista y autocontenido (v0.10.4):
  1) compila ms_game.hlsl y ps_simple.hlsl (refs/MeshEmu/tests, solo lectura)
  2) genera bundle + mesh_registry.bin + sidecars con bench_harness (proxy)
  3) ejecuta mesh_warmer.exe con Agility 1.618.3 para producir
     pso_cache.bin + pipeline_lib.bin + meta_index.bin
  4) ejecuta bench_harness.exe en frio (cold 1) con Debug Layer activa
     (MESH_HYBRID_D3D12_DEBUG=1) y exige:
       exit 0, ID3D12InfoQueue errors=0 (warnings=0 si es posible),
       pixel_hash valido y PASS de pixeles contra la referencia CPU
       determinista (bench_reference.py, GPU-agnostica), y ruta cold por
       pipeline_lib/meta_index.
Todo lo temporal se crea bajo <BuildDir>\test_coldstart_debug_layer (fuera de refs/).
#>
[CmdletBinding()]
param(
    [string]$Config = 'Release',
    [string]$RepoRoot = '',
    [string]$BuildDir = ''
)

$ErrorActionPreference = 'Stop'
if (-not $RepoRoot) { $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path }
if (-not $BuildDir) { $BuildDir = Join-Path $RepoRoot 'build' }
$BinDir = Join-Path $BuildDir "bin\$Config"
$WorkDir = Join-Path $BuildDir 'test_coldstart_debug_layer'
$LogsDir = Join-Path $WorkDir 'logs'
$ShadersDir = Join-Path $WorkDir 'shaders'
$RunDir = Join-Path $WorkDir 'run'
$WarmerDir = Join-Path $WorkDir 'warmer'

function Assert-True {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) { throw $Message }
}

function Write-Utf8 {
    param([string]$Path, [string]$Text)
    $dir = Split-Path -Parent $Path
    if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    [System.IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
}

$RemovedEnvKeys = @(
    'MESH_HYBRID_NO_PSO_CACHE', 'MESH_HYBRID_PSO_CACHE', 'MESH_HYBRID_PIPELINE_LIB',
    'MESH_HYBRID_META_INDEX_PATH', 'MESH_HYBRID_META_INDEX', 'MESH_HYBRID_CACHE_DIR',
    'MESH_HYBRID_LOG_DIR', 'MESH_HYBRID_REGISTRY', 'MESH_HYBRID_CAPTURE', 'MESH_HYBRID_DUMP',
    'MESH_HYBRID_TRACE_CL', 'MESH_HYBRID_D3D12_DEBUG', 'MESH_HYBRID_DRED', 'MESH_HYBRID_PSO_CACHE',
    'MESH_HYBRID_AUTO_FAST', 'MESH_HYBRID_TOPO_CACHE', 'MESH_HYBRID_TIER0', 'MESH_HYBRID_BARRIER_FUSION',
    'HARNESS_MS_GAME', 'HARNESS_WARMUP', 'HARNESS_GRID_X', 'HARNESS_GRID_Y', 'HARNESS_PSO_COUNT',
    'HARNESS_DISPATCH_MODE', 'HARNESS_INDEX_SIZE', 'HARNESS_MS_SHADER', 'HARNESS_AS_SHADER',
    'HARNESS_RS_VIS_ALL'
)

function Invoke-Exe {
    param(
        [Parameter(Mandatory = $true)][string]$File,
        [string]$ArgLine = '',
        [string]$WorkDir = $RepoRoot,
        [hashtable]$Env = @{},
        [string]$LogBase = '',
        [int]$TimeoutMs = 300000
    )
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $File
    $psi.Arguments = $ArgLine
    $psi.WorkingDirectory = $WorkDir
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    foreach ($k in $RemovedEnvKeys) { try { $psi.EnvironmentVariables.Remove($k) } catch { } }
    foreach ($k in @($Env.Keys)) {
        if ($null -eq $Env[$k]) {
            try { $psi.EnvironmentVariables.Remove([string]$k) } catch { }
        } else {
            $psi.EnvironmentVariables[[string]$k] = [string]$Env[$k]
        }
    }
    $p = New-Object System.Diagnostics.Process
    $p.StartInfo = $psi
    if (-not $p.Start()) { throw "no se pudo iniciar: $File $ArgLine" }
    $outTask = $p.StandardOutput.ReadToEndAsync()
    $errTask = $p.StandardError.ReadToEndAsync()
    if (-not $p.WaitForExit($TimeoutMs)) {
        try { $p.Kill() } catch { }
        throw "timeout ($TimeoutMs ms): $File $ArgLine"
    }
    $stdout = $outTask.Result
    $stderr = $errTask.Result
    $code = $p.ExitCode
    $p.Dispose()
    if ($LogBase) {
        Write-Utf8 -Path ($LogBase + '.stdout.log') -Text $stdout
        Write-Utf8 -Path ($LogBase + '.stderr.log') -Text $stderr
    }
    if ($code -ne 0) {
        $so = $stdout; if ($so.Length -gt 1800) { $so = $so.Substring($so.Length - 1800) }
        $se = $stderr; if ($se.Length -gt 1800) { $se = $se.Substring($se.Length - 1800) }
        throw ("comando fallo (exit {0}): {1} {2}`n--- stdout tail ---`n{3}`n--- stderr tail ---`n{4}" -f $code, $File, $ArgLine, $so, $se)
    }
    return [pscustomobject]@{ StdOut = $stdout; StdErr = $stderr; ExitCode = $code }
}

function Get-JsonFromText {
    param([string]$Text, [string]$What)
    $lines = @($Text -split "`r?`n" | Where-Object { $_.Trim().Length -gt 0 })
    for ($i = $lines.Count - 1; $i -ge 0; --$i) {
        $ln = $lines[$i].Trim()
        if ($ln.StartsWith('{') -and $ln.EndsWith('}')) {
            try { return $ln | ConvertFrom-Json } catch { }
        }
    }
    throw "sin linea JSON en $What"
}

function Find-DxcBin {
    $cands = New-Object System.Collections.Generic.List[string]
    $cands.Add((Join-Path $RepoRoot 'third_party\dxc\bin\x64'))
    if ($env:WindowsSdkDir) {
        $b = Join-Path $env:WindowsSdkDir 'bin'
        if (Test-Path $b) {
            Get-ChildItem $b -Directory -ErrorAction SilentlyContinue | ForEach-Object {
                $cands.Add((Join-Path $_.FullName 'x64'))
            }
        }
    }
    $kitsBin = ''
    if (${env:ProgramFiles(x86)}) { $kitsBin = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin' }
    if ($kitsBin -and (Test-Path $kitsBin)) {
        Get-ChildItem $kitsBin -Directory -ErrorAction SilentlyContinue | ForEach-Object {
            $cands.Add((Join-Path $_.FullName 'x64'))
        }
    }
    $sorted = @($cands | Sort-Object -Descending -Unique)
    foreach ($c in $sorted) {
        if ((Test-Path (Join-Path $c 'dxc.exe')) -and (Test-Path (Join-Path $c 'dxcompiler.dll')) -and
            (Test-Path (Join-Path $c 'dxil.dll'))) {
            return $c
        }
    }
    return $null
}

function Find-AgilitySdkBinaries {
    param([string]$ExtractDir)
    $nupkgCands = @(
        (Join-Path $RepoRoot 'build\packages_cache\microsoft.direct3d.d3d12.1.618.3.nupkg'),
        (Join-Path $RepoRoot 'build\refs-samples\D3D12MeshShaders\src\packages\Microsoft.Direct3D.D3D12.1.618.3\Microsoft.Direct3D.D3D12.1.618.3.nupkg')
    )
    foreach ($nupkg in $nupkgCands) {
        if (Test-Path $nupkg) {
            if (Test-Path $ExtractDir) { Remove-Item -Recurse -Force $ExtractDir }
            New-Item -ItemType Directory -Force -Path $ExtractDir | Out-Null
            Add-Type -AssemblyName System.IO.Compression.FileSystem
            [System.IO.Compression.ZipFile]::ExtractToDirectory($nupkg, $ExtractDir)
            $bin = Join-Path $ExtractDir 'build\native\bin\x64'
            $core = Join-Path $bin 'D3D12Core.dll'
            $layers = Join-Path $bin 'D3D12SDKLayers.dll'
            if ((Test-Path $core) -and (Test-Path $layers)) {
                return [pscustomobject]@{ Core = $core; Layers = $layers }
            }
        }
    }
    $dirs = @(
        (Join-Path $RepoRoot 'build\samples_validation\src\packages\Microsoft.Direct3D.D3D12.1.618.3\build\native\bin\x64'),
        (Join-Path $RepoRoot 'build\refs-samples\D3D12MeshShaders\src\packages\Microsoft.Direct3D.D3D12.1.618.3\build\native\bin\x64')
    )
    foreach ($d in $dirs) {
        $core = Join-Path $d 'D3D12Core.dll'
        $layers = Join-Path $d 'D3D12SDKLayers.dll'
        if ((Test-Path $core) -and (Test-Path $layers)) {
            return [pscustomobject]@{ Core = $core; Layers = $layers }
        }
    }
    return $null
}

# ---------------------------------------------------------------------------
# 0) Preparacion de directorios y validacion de binarios
# ---------------------------------------------------------------------------
if (Test-Path $WorkDir) { Remove-Item -Recurse -Force $WorkDir }
foreach ($d in @($WorkDir, $LogsDir, $ShadersDir, $RunDir, $WarmerDir,
                 (Join-Path $RunDir 'D3D12'), (Join-Path $WarmerDir 'D3D12'),
                 (Join-Path $RunDir 'logs'), (Join-Path $RunDir 'cache\translated'))) {
    New-Item -ItemType Directory -Force -Path $d | Out-Null
}

$ProxyDll = Join-Path $BinDir 'd3d12.dll'
$WarmerExeSrc = Join-Path $BinDir 'mesh_warmer.exe'
$HarnessExeSrc = Join-Path $BinDir 'bench_harness.exe'
$DxcompilerSrc = Join-Path $BinDir 'dxcompiler.dll'
$DxilSrc = Join-Path $BinDir 'dxil.dll'
foreach ($f in @($ProxyDll, $WarmerExeSrc, $HarnessExeSrc, $DxcompilerSrc, $DxilSrc)) {
    Assert-True (Test-Path $f) "falta binario requerido: $f (ejecuta cmake --build build --config $Config)"
}

$dxcBin = Find-DxcBin
Assert-True ($null -ne $dxcBin) 'dxc.exe/dxcompiler.dll/dxil.dll no encontrados (Windows SDK o third_party/dxc)'
$dxcExe = Join-Path $dxcBin 'dxc.exe'

$sdk = Find-AgilitySdkBinaries -ExtractDir (Join-Path $WorkDir 'sdk_pkg')
Assert-True ($null -ne $sdk) 'D3D12Core.dll + D3D12SDKLayers.dll de Agility 1.618.3 no encontrados en build/ (packages_cache/refs-samples/samples_validation)'

# ---------------------------------------------------------------------------
# 1) Compilar shaders (refs/MeshEmu/tests es solo lectura -> se copian)
# ---------------------------------------------------------------------------
foreach ($h in @('ms_game.hlsl', 'ps_simple.hlsl')) {
    Copy-Item (Join-Path $RepoRoot ('refs\MeshEmu\tests\' + $h)) (Join-Path $ShadersDir $h) -Force
}
[void](Invoke-Exe -File $dxcExe -ArgLine '-nologo -T ms_6_6 -E main ms_game.hlsl -Fo ms_game.dxil' `
    -WorkDir $ShadersDir -LogBase (Join-Path $LogsDir 'dxc_ms_game'))
[void](Invoke-Exe -File $dxcExe -ArgLine '-nologo -T ps_6_6 -E main ps_simple.hlsl -Fo ps_simple.dxil' `
    -WorkDir $ShadersDir -LogBase (Join-Path $LogsDir 'dxc_ps_simple'))
Assert-True (Test-Path (Join-Path $ShadersDir 'ms_game.dxil')) 'no se genero ms_game.dxil'
Assert-True (Test-Path (Join-Path $ShadersDir 'ps_simple.dxil')) 'no se genero ps_simple.dxil'

# ---------------------------------------------------------------------------
# 2) Stage del payload en run/ y warmer/
# ---------------------------------------------------------------------------
Copy-Item $ProxyDll (Join-Path $RunDir 'd3d12.dll') -Force
Copy-Item $HarnessExeSrc (Join-Path $RunDir 'bench_harness.exe') -Force
Copy-Item $DxcompilerSrc (Join-Path $RunDir 'dxcompiler.dll') -Force
Copy-Item $DxilSrc (Join-Path $RunDir 'dxil.dll') -Force
Copy-Item (Join-Path $ShadersDir 'ms_game.dxil') (Join-Path $RunDir 'ms_game.dxil') -Force
Copy-Item (Join-Path $ShadersDir 'ps_simple.dxil') (Join-Path $RunDir 'ps_simple.dxil') -Force
Copy-Item $sdk.Core (Join-Path $RunDir 'D3D12\D3D12Core.dll') -Force
Copy-Item $sdk.Layers (Join-Path $RunDir 'D3D12\D3D12SDKLayers.dll') -Force

Copy-Item $WarmerExeSrc (Join-Path $WarmerDir 'mesh_warmer.exe') -Force
Copy-Item $DxcompilerSrc (Join-Path $WarmerDir 'dxcompiler.dll') -Force
Copy-Item $DxilSrc (Join-Path $WarmerDir 'dxil.dll') -Force
Copy-Item $sdk.Core (Join-Path $WarmerDir 'D3D12\D3D12Core.dll') -Force
Copy-Item $sdk.Layers (Join-Path $WarmerDir 'D3D12\D3D12SDKLayers.dll') -Force

$HarnessRun = Join-Path $RunDir 'bench_harness.exe'
$RunDll = Join-Path $RunDir 'd3d12.dll'
$CacheRoot = Join-Path $RunDir 'cache\translated'
$RegistryPath = Join-Path $RunDir 'logs\mesh_registry.bin'
$MakeRegistry = Join-Path $RepoRoot 'scripts\bench_make_registry.py'
$ScriptRefCpu = Join-Path $RepoRoot 'scripts\bench_reference.py'
$CpuRefRgba = Join-Path $WorkDir 'reference_cpu.rgba'

# ---------------------------------------------------------------------------
# 3) Generacion de bundle + registry + sidecars (proxy, sin caches PSO)
# ---------------------------------------------------------------------------
$genEnv = @{
    HARNESS_MS_GAME = '1'
    HARNESS_RS_VIS_ALL = '1'
    MESH_HYBRID_CACHE_DIR = $CacheRoot
    MESH_HYBRID_LOG_DIR = (Join-Path $LogsDir 'gen_bundle')
    MESH_HYBRID_CAPTURE = '1'
    MESH_HYBRID_REGISTRY = $null
}
$genRes = Invoke-Exe -File $HarnessRun -ArgLine ('"{0}" gpu direct 1 "{1}"' -f $RunDll, (Join-Path $RunDir 'gen.rgba')) `
    -WorkDir $RunDir -Env $genEnv -LogBase (Join-Path $LogsDir 'harness_gen')

$pyExe = 'python.exe'
[void](Invoke-Exe -File $pyExe -ArgLine ('"{0}" --cache-root "{1}" --out "{2}" --mesh-group-id 1337' -f `
    $MakeRegistry, $CacheRoot, $RegistryPath) -WorkDir $RepoRoot -LogBase (Join-Path $LogsDir 'make_registry_1'))
Assert-True (Test-Path $RegistryPath) 'no se creo mesh_registry.bin (paso 1)'

$prewarmEnv = @{
    HARNESS_MS_GAME = '1'
    HARNESS_RS_VIS_ALL = '1'
    MESH_HYBRID_CACHE_DIR = $CacheRoot
    MESH_HYBRID_LOG_DIR = (Join-Path $LogsDir 'prewarm')
    MESH_HYBRID_REGISTRY = $RegistryPath
    MESH_HYBRID_CAPTURE = '1'
}
[void](Invoke-Exe -File $HarnessRun -ArgLine ('"{0}" gpu direct 1 "{1}"' -f $RunDll, (Join-Path $RunDir 'prewarm.rgba')) `
    -WorkDir $RunDir -Env $prewarmEnv -LogBase (Join-Path $LogsDir 'harness_prewarm'))

[void](Invoke-Exe -File $pyExe -ArgLine ('"{0}" --cache-root "{1}" --out "{2}" --mesh-group-id 1337' -f `
    $MakeRegistry, $CacheRoot, $RegistryPath) -WorkDir $RepoRoot -LogBase (Join-Path $LogsDir 'make_registry_2'))

$warmupLogDir = Join-Path $LogsDir 'warmup'
$warmupEnv = @{
    HARNESS_MS_GAME = '1'
    HARNESS_RS_VIS_ALL = '1'
    MESH_HYBRID_CACHE_DIR = $CacheRoot
    MESH_HYBRID_LOG_DIR = $warmupLogDir
    MESH_HYBRID_REGISTRY = $RegistryPath
    MESH_HYBRID_CAPTURE = '1'
    MESH_HYBRID_DUMP = '1'
}
[void](Invoke-Exe -File $HarnessRun -ArgLine ('"{0}" gpu direct 1 "{1}"' -f $RunDll, (Join-Path $RunDir 'warmup.rgba')) `
    -WorkDir $RunDir -Env $warmupEnv -LogBase (Join-Path $LogsDir 'harness_warmup'))

$SidecarRs = Join-Path $warmupLogDir 'rs'
$SidecarShaders = Join-Path $warmupLogDir 'shaders'
Assert-True (Test-Path $SidecarRs) "no se genero directorio de sidecars RS: $SidecarRs"
Assert-True (Test-Path $SidecarShaders) "no se genero directorio de sidecars shaders: $SidecarShaders"
$rsFiles = @(Get-ChildItem $SidecarRs -Filter '*.bin' -File -ErrorAction SilentlyContinue)
$psFiles = @(Get-ChildItem $SidecarShaders -Filter '*.ps.dxil' -File -ErrorAction SilentlyContinue)
Assert-True ($rsFiles.Count -ge 1) "sin sidecars RS en $SidecarRs"
Assert-True ($psFiles.Count -ge 1) "sin sidecars PS en $SidecarShaders"

# ---------------------------------------------------------------------------
# 4) mesh_warmer.exe -> pso_cache.bin + pipeline_lib.bin + meta_index.bin
# ---------------------------------------------------------------------------
$PsoCachePath = Join-Path $RunDir 'cache\pso_cache.bin'
$PipelineLibPath = Join-Path $RunDir 'cache\pipeline_lib.bin'
$MetaIndexPath = Join-Path $RunDir 'cache\meta_index.bin'
foreach ($f in @($PsoCachePath, $PipelineLibPath, $MetaIndexPath)) {
    if (Test-Path $f) { Remove-Item -Force $f }
}
$WarmerLogDir = Join-Path $LogsDir 'warmer'
New-Item -ItemType Directory -Force -Path $WarmerLogDir | Out-Null
$WarmerReport = Join-Path $LogsDir 'warmer_report.json'
$warmerExe = Join-Path $WarmerDir 'mesh_warmer.exe'
$warmerArgs = ('--registry "{0}" --cache-root "{1}" --log-dir "{2}" --report "{3}" ' +
               '--pso-cache "{4}" --pipeline-lib "{5}" --exe-name bench_harness.exe ' +
               '--rs-dir "{6}" --shaders-dir "{7}" --sdk-version 618 --sdk-path .\D3D12\') -f `
              $RegistryPath, $CacheRoot, $WarmerLogDir, $WarmerReport, $PsoCachePath, $PipelineLibPath, `
              $SidecarRs, $SidecarShaders
[void](Invoke-Exe -File $warmerExe -ArgLine $warmerArgs -WorkDir $RunDir `
    -LogBase (Join-Path $LogsDir 'mesh_warmer') -TimeoutMs 600000)
Assert-True (Test-Path $WarmerReport) "mesh_warmer no genero reporte: $WarmerReport"
$wrep = Get-Content -Raw -Path $WarmerReport | ConvertFrom-Json
$wNames = @($wrep.PSObject.Properties.Name)
Assert-True ([int]$wrep.psos_failed -eq 0) ("mesh_warmer psos_failed={0}" -f $wrep.psos_failed)
Assert-True ([int]$wrep.psos_compiled -ge 1) ("mesh_warmer psos_compiled={0}" -f $wrep.psos_compiled)
Assert-True ([bool]$wrep.pso_cache_written) ("pso_cache_written=false err={0}" -f $wrep.pso_cache_error)
if ($wNames -contains 'pipeline_lib_written') {
    Assert-True ([bool]$wrep.pipeline_lib_written) ("pipeline_lib_written=false err={0}" -f $wrep.pipeline_lib_error)
}
if ($wNames -contains 'meta_index_written') {
    Assert-True ([bool]$wrep.meta_index_written) ("meta_index_written=false err={0}" -f $wrep.meta_index_error)
}
if ($wNames -contains 'd3d12_sdk_status') {
    Assert-True (([string]$wrep.d3d12_sdk_status).StartsWith('exports_enabled')) `
        ("warmer d3d12_sdk_status={0}" -f $wrep.d3d12_sdk_status)
}
foreach ($f in @($PsoCachePath, $PipelineLibPath, $MetaIndexPath)) {
    Assert-True (Test-Path $f) "mesh_warmer no genero $f"
}

# ---------------------------------------------------------------------------
# 5) ColdStart con Debug Layer + InfoQueue
# ---------------------------------------------------------------------------
# Referencia CPU determinista y GPU-agnostica (mismo grid por defecto 9x9 que
# bench_harness cold). Sustituye al antiguo hash fijo dependiente de AMD.
[void](Invoke-Exe -File $pyExe -ArgLine ('"{0}" --out "{1}"' -f $ScriptRefCpu, $CpuRefRgba) `
    -WorkDir $RepoRoot -LogBase (Join-Path $LogsDir 'cpu_reference'))
Assert-True (Test-Path $CpuRefRgba) "no se genero referencia CPU: $CpuRefRgba"

$ColdLogDir = Join-Path $RunDir 'logs\cold'
if (Test-Path $ColdLogDir) { Remove-Item -Recurse -Force $ColdLogDir }
New-Item -ItemType Directory -Force -Path $ColdLogDir | Out-Null
$ColdEnv = @{
    HARNESS_MS_GAME = '1'
    HARNESS_RS_VIS_ALL = '1'
    MESH_HYBRID_CACHE_DIR = $CacheRoot
    MESH_HYBRID_LOG_DIR = $ColdLogDir
    MESH_HYBRID_REGISTRY = $RegistryPath
    MESH_HYBRID_D3D12_DEBUG = '1'
    MESH_HYBRID_CAPTURE = '1'
}
$ColdRgba = Join-Path $RunDir 'cold.rgba'
$coldRes = Invoke-Exe -File $HarnessRun -ArgLine ('"{0}" gpu cold 1 "{1}"' -f $RunDll, $ColdRgba) `
    -WorkDir $RunDir -Env $ColdEnv -LogBase (Join-Path $LogsDir 'harness_cold') -TimeoutMs 600000
$hj = Get-JsonFromText -Text $coldRes.StdOut -What 'harness cold'
Assert-True ([string]$hj.mode -eq 'cold') ("harness cold mode={0}" -f $hj.mode)
Assert-True ([string]$hj.pixel_hash -match '^0x[0-9a-fA-F]{16}$') `
    ("harness cold pixel_hash invalido: {0}" -f $hj.pixel_hash)
Assert-True ($hj.PSObject.Properties.Name -contains 'd3d12_infoqueue_errors') 'JSON cold sin d3d12_infoqueue_errors'
Assert-True ([int]$hj.d3d12_debug_layer -eq 1 -or [string]$hj.d3d12_debug_layer -eq 'true') `
    ("harness cold d3d12_debug_layer={0}" -f $hj.d3d12_debug_layer)
Assert-True ([int]$hj.d3d12_infoqueue_errors -eq 0) `
    ("harness cold d3d12_infoqueue_errors={0}" -f $hj.d3d12_infoqueue_errors)
Assert-True ([int]$hj.d3d12_infoqueue_warnings -eq 0) `
    ("harness cold d3d12_infoqueue_warnings={0}" -f $hj.d3d12_infoqueue_warnings)
Assert-True ($coldRes.StdErr -match '\[d3d12-debug\].*errors=0') `
    ("stderr cold sin resumen [d3d12-debug] errors=0`n{0}" -f $coldRes.StdErr)
Assert-True ($coldRes.StdErr -match 'warnings=0') `
    ("stderr cold con warnings!=0`n{0}" -f $coldRes.StdErr)
Assert-True (Test-Path $ColdRgba) 'no se genero cold.rgba'

# Criterio GPU-agnostico (mismo que run_benchmark.ps1): big>2 == 0 y cobertura
# identica contra la referencia CPU determinista.
$ColdCmpLog = Join-Path $LogsDir 'cold.compare'
$cmpRes = Invoke-Exe -File $pyExe -ArgLine ('"{0}" --compare "{1}" "{2}"' -f $ScriptRefCpu, $CpuRefRgba, $ColdRgba) `
    -WorkDir $RepoRoot -LogBase $ColdCmpLog
$cmp = Get-JsonFromText -Text $cmpRes.StdOut -What 'cpu reference compare'
Assert-True ([bool]$cmp.pass -and [int]$cmp.big_pixels_gt2 -eq 0 -and
             [int]$cmp.coverage_test -eq [int]$cmp.coverage_reference) `
    ("MISMATCH cold vs CPU reference: big>2={0} diff={1} max_delta={2} cov={3}/{4} (log={5})" -f `
        $cmp.big_pixels_gt2, $cmp.differing_pixels, $cmp.max_channel_delta, `
        $cmp.coverage_test, $cmp.coverage_reference, $ColdCmpLog)

$ColdCapture = Join-Path $ColdLogDir 'capture.jsonl'
Assert-True (Test-Path $ColdCapture) "no se genero $ColdCapture"
$capText = Get-Content -Raw -Path $ColdCapture
Assert-True ($capText -match 'emu: pipeline_lib cargado') 'cold: no cargo pipeline_lib.bin'
Assert-True (($capText -match 'emu: pipeline_lib hit') -or ($capText -match 'emu: meta_index hit') -or
             ($capText -match 'emu: pso_cache hit')) 'cold: ruta sin pipeline_lib/pso_cache/meta_index hit'
Assert-True (-not ($capText -match 'driver_pso_failure')) 'cold: driver_pso_failure en capture.jsonl'
Assert-True (-not ($capText -match 'emu: pso_cache rechazado')) 'cold: pso_cache rechazado en capture.jsonl'

Write-Host ("test_coldstart_debug_layer: PASS hash={0} errors=0 warnings=0 debug_layer=1 pipeline_lib=1 meta_index=1 cpu_ref_pass=1" -f $hj.pixel_hash)
exit 0

