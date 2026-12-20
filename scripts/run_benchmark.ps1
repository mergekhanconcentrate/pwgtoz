#requires -Version 5.1
<#
run_benchmark.ps1 — Reproducible A/B benchmark of mesh-shader emulation proxies on the same GPU/workload.

Configurations compared under identical workload (ms_game.hlsl + ps_simple.hlsl, 9x9 groups, 256x256,
direct DispatchMesh x N in one command list, D3D12 timestamp queries):
  1) meshemu_vs        refs/MeshEmu v0.3.1-beta (ABI v10), VS mode (index-only CS + mesh-as-VS)
  2) meshemu_fallback  refs/MeshEmu v0.3.1-beta, fallback forced with MESHEMU_NO_VS_MODE=1 (separate cache)
  3) mh_fallback       mesh-hybrid (build/bin/Release/d3d12.dll) with no registry (full Compute+Vertex fallback)
  4) mh_fast           mesh-hybrid with mesh_registry.bin STATIC_FAST_PATH generated from the bundle

Everything is built/copied under build/bench/ (gitignored); refs/ is never modified.
The script writes build/bench/results.json + readable logs and prints a summary table.

Parameters: -Mode Standard|ColdStart|Large|Indirect, -Frames 1000, -Repeats 5, -Warmup 200, -SkipBuild
  -Mode Standard  : benchmark actual 9x9 (default).
  -Mode Large     : escena 27x30 (810 grupos, ~10x vs 9x9), misma metodologia directa.
  -Mode ColdStart : PSO creation + primer frame en proceso fresco (MeshEmu vs mesh-hybrid
                    FAST con/sin cache/pso_cache.bin generado por mesh_warmer.exe).
                    -PsoCount N (1..32, defecto 1) crea N PSOs por proceso (ps_simple.dxil
                    + ps_simple_<i>.dxil con el mismo color y bytecode PS distinto).
  -Mode Indirect  : misma escena 9x9 con DispatchMesh indirecto (HARNESS_DISPATCH_MODE=indirect,
                    ExecuteIndirect(DISPATCH_MESH), HARNESS_PSO_COUNT=1) para mh_fallback y mh_fast.
(harness itself defaults to warmup 20; the script passes 200 warmup dispatches and 5
interleaved repetitions to reduce timer noise on the iGPU; both stay within the 4096-slot
upload ring: 200 + 1000 dispatches.)
#>
[CmdletBinding()]
param(
    [ValidateSet('Standard', 'ColdStart', 'ColdStartHeavy', 'Large', 'Indirect', 'IndirectLarge', 'AsMs', 'MultiDispatch')]
    [string]$Mode = 'Standard',
    [int]$Frames = 1000,
    [int]$Repeats = 5,
    [int]$Warmup = 200,
    [int]$PsoCount = 1,
    [switch]$SkipBuild,
    [switch]$D3D12Debug
)

$ErrorActionPreference = 'Stop'
# Debug Layer opcional (opt-in -D3D12Debug o MESH_HYBRID_D3D12_DEBUG=1): se
# activa solo en ejecuciones mesh-hybrid (ColdStart/ColdStartHeavy) con
# HARNESS_RS_VIS_ALL=1 para que el root signature sea valido en GPUs sin mesh
# nativo; los hijos MeshEmu/referencia no heredan el flag.
$enableD3D12Debug = $D3D12Debug.IsPresent -or ($env:MESH_HYBRID_D3D12_DEBUG -eq '1')
if ($enableD3D12Debug) {
    $env:MESH_HYBRID_D3D12_DEBUG = $null
    $env:HARNESS_RS_VIS_ALL = $null
}
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$BenchRoot = Join-Path $RepoRoot 'build\bench'
$WorkDir = Join-Path $BenchRoot 'work'
$ShadersDir = Join-Path $WorkDir 'shaders'
$BinDir = Join-Path $WorkDir 'bin'
$RunsDir = Join-Path $BenchRoot 'runs'
$LogsDir = Join-Path $BenchRoot 'logs'
$RefDir = Join-Path $BenchRoot 'ref'
$MeshemuSrc = Join-Path $WorkDir 'meshemu_src'
$HarnessExe = Join-Path $BinDir 'bench_harness.exe'
$ScriptBenchHarness = Join-Path $RepoRoot 'scripts\bench_harness.cpp'
$ScriptMakeRegistry = Join-Path $RepoRoot 'scripts\bench_make_registry.py'
$ScriptReference = Join-Path $RepoRoot 'scripts\bench_reference.py'
$ResultsPath = Join-Path $BenchRoot 'results.json'

$isLargeScene = ($Mode -eq 'Large' -or $Mode -eq 'IndirectLarge')
$isIndirectMode = ($Mode -eq 'Indirect' -or $Mode -eq 'IndirectLarge')
$isColdStartMode = ($Mode -eq 'ColdStart' -or $Mode -eq 'ColdStartHeavy')
$isColdHeavy = ($Mode -eq 'ColdStartHeavy')
$isAsMsMode = ($Mode -eq 'AsMs')
$isMultiDispatchMode = ($Mode -eq 'MultiDispatch')
if ($isColdHeavy -and -not $PSBoundParameters.ContainsKey('PsoCount')) { $PsoCount = 16 }
if ($isMultiDispatchMode -and -not $PSBoundParameters.ContainsKey('Frames')) { $Frames = 32 }
if ($isMultiDispatchMode -and -not $PSBoundParameters.ContainsKey('Warmup')) { $Warmup = 32 }
$gridX = 9
$gridY = 9
if ($isLargeScene) { $gridX = 27; $gridY = 30 }
$runDispatchMode = $(if ($isIndirectMode) { 'indirect' } else { 'direct' })
$sceneDesc = $(if ($isLargeScene) { '27x30 mesh groups (810; ~10x vs 9x9) / 256x256 RGBA8' } else { '9x9 mesh groups / 256x256 RGBA8' })
$workloadSummary = $(if ($isLargeScene) { '27x30 groups (810; ~10x vs 9x9) / 256x256 RGBA8' } else { '9x9 groups / 256x256 RGBA8' })
$cpuRefName = $(if ($isLargeScene) { 'cpu_reference_large.rgba' } else { 'cpu_reference.rgba' })
# Indirect/IndirectLarge: hash directo de referencia obtenido del warmup direct
# de la misma sesion/GPU (mh_fallback + mh_fast directos, mismo grid).
$directReferenceHash = $null

$script:CommandHistory = New-Object System.Collections.ArrayList

function Assert-True {
    param([bool]$Condition, [string]$Message)
    if (-not $Condition) { throw $Message }
}

function Write-LogFile {
    param([string]$Path, [string]$Text)
    $dir = Split-Path -Parent $Path
    if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    [System.IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
}

function Get-Sha256Hex {
    param([string]$Path)
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $bytes = [System.IO.File]::ReadAllBytes($Path)
        return (($sha.ComputeHash($bytes) | ForEach-Object { $_.ToString('x2') }) -join '')
    } finally { $sha.Dispose() }
}

function Invoke-Proc {
    param(
        [Parameter(Mandatory = $true)][string]$FileName,
        [string]$ArgLine = '',
        [string]$WorkingDirectory = $RepoRoot,
        [hashtable]$EnvVars = @{},
        [string]$LogPath = '',
        [string]$Name = '',
        [int]$TimeoutMs = 300000
    )
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $FileName
    $psi.Arguments = $ArgLine
    $psi.WorkingDirectory = $WorkingDirectory
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    if ($EnvVars) {
        foreach ($k in @($EnvVars.Keys)) {
            if ($null -eq $EnvVars[$k]) {
                try { $psi.EnvironmentVariables.Remove([string]$k) } catch { }
            } else {
                $psi.EnvironmentVariables[[string]$k] = [string]$EnvVars[$k]
            }
        }
    }
    $p = New-Object System.Diagnostics.Process
    $p.StartInfo = $psi
    $started = $p.Start()
    if (-not $started) { throw "no se pudo iniciar: $FileName $ArgLine" }
    $outTask = $p.StandardOutput.ReadToEndAsync()
    $errTask = $p.StandardError.ReadToEndAsync()
    if (-not $p.WaitForExit($TimeoutMs)) {
        try { $p.Kill() } catch { }
        throw "timeout ($TimeoutMs ms): $FileName $ArgLine"
    }
    $stdout = $outTask.Result
    $stderr = $errTask.Result
    $code = $p.ExitCode
    $p.Dispose()

    if ($LogPath) {
        $text = "COMMAND: $FileName $ArgLine`r`nCWD: $WorkingDirectory`r`nEXIT: $code`r`n--- STDOUT ---`r`n$stdout`r`n--- STDERR ---`r`n$stderr`r`n"
        Write-LogFile -Path $LogPath -Text $text
    }
    if ($Name) {
        [void]$script:CommandHistory.Add([ordered]@{
            name = $Name
            file = $FileName
            args = $ArgLine
            cwd = $WorkingDirectory
            exit_code = $code
            log = $(if ($LogPath) { $LogPath } else { $null })
        })
    }
    return [pscustomobject]@{ ExitCode = $code; StdOut = $stdout; StdErr = $stderr }
}

function Invoke-ProcOrThrow {
    param(
        [string]$FileName,
        [string]$ArgLine = '',
        [string]$WorkingDirectory = $RepoRoot,
        [hashtable]$EnvVars = @{},
        [string]$LogPath = '',
        [string]$Name = '',
        [int]$TimeoutMs = 300000
    )
    $r = Invoke-Proc -FileName $FileName -ArgLine $ArgLine -WorkingDirectory $WorkingDirectory -EnvVars $EnvVars -LogPath $LogPath -Name $Name -TimeoutMs $TimeoutMs
    if ($r.ExitCode -ne 0) {
        $tail = ($r.StdErr + "`n" + $r.StdOut)
        if ($tail.Length -gt 1500) { $tail = $tail.Substring($tail.Length - 1500) }
        throw ("comando fallo (exit {0}): {1} {2}`n--- salida (tail) ---`n{3}`nlog: {4}" -f $r.ExitCode, $FileName, $ArgLine, $tail, $LogPath)
    }
    return $r
}

function Get-JsonFromLine {
    param([string]$Text, [string]$What = 'salida')
    if (-not $Text) { throw "sin $What para parsear JSON" }
    $lines = @($Text -split "`r?`n" | Where-Object { $_.Trim().Length -gt 0 })
    for ($i = $lines.Count - 1; $i -ge 0; --$i) {
        $ln = $lines[$i].Trim()
        if ($ln.StartsWith('{') -and $ln.EndsWith('}')) {
            try { return $ln | ConvertFrom-Json } catch { }
        }
    }
    throw "no hay linea JSON en $What : $Text"
}

function Find-DxcBin {
    $cands = New-Object System.Collections.Generic.List[string]
    $cands.Add((Join-Path $RepoRoot 'third_party\dxc\bin\x64'))
    $roots = New-Object System.Collections.Generic.List[string]
    if ($env:WindowsSdkDir) {
        $b = Join-Path $env:WindowsSdkDir 'bin'
        if (Test-Path $b) {
            Get-ChildItem $b -Directory -ErrorAction SilentlyContinue | ForEach-Object { $roots.Add((Join-Path $_.FullName 'x64')) }
        }
    }
    $kitsBin = 'C:\Program Files (x86)\Windows Kits\10\bin'
    if (Test-Path $kitsBin) {
        Get-ChildItem $kitsBin -Directory -ErrorAction SilentlyContinue | ForEach-Object { $roots.Add((Join-Path $_.FullName 'x64')) }
    }
    ($roots | Sort-Object -Descending -Unique) | ForEach-Object { $cands.Add($_) }
    foreach ($c in $cands) {
        if ((Test-Path (Join-Path $c 'dxc.exe')) -and (Test-Path (Join-Path $c 'dxcompiler.dll')) -and (Test-Path (Join-Path $c 'dxil.dll'))) {
            return $c
        }
    }
    return $null
}

function Find-AgilityCore {
    param([string]$ExtractDir)
    $cands = @(
        (Join-Path $RepoRoot 'build\refs-samples\D3D12MeshShaders\src\packages\Microsoft.Direct3D.D3D12.1.618.3\build\native\bin\x64\D3D12Core.dll'),
        (Join-Path $RepoRoot 'build\refs-samples\D3D12MeshShaders\src\MeshletRender\bin\x64\Release\D3D12\D3D12Core.dll'),
        (Join-Path $RepoRoot 'build\warm_sample\sample_run\D3D12\D3D12Core.dll')
    )
    if ($env:USERPROFILE) {
        $cands += (Join-Path $env:USERPROFILE '.nuget\packages\microsoft.direct3d.d3d12\1.618.3\build\native\bin\x64\D3D12Core.dll')
    }
    foreach ($c in $cands) {
        if ($c -and (Test-Path $c)) { return $c }
    }
    # Try the cached Agility SDK nupkg.
    $nupkgCands = @(
        (Join-Path $RepoRoot 'build\packages_cache\microsoft.direct3d.d3d12.1.618.3.nupkg'),
        (Join-Path $RepoRoot 'build\refs-samples\D3D12MeshShaders\src\packages\Microsoft.Direct3D.D3D12.1.618.3\Microsoft.Direct3D.D3D12.1.618.3.nupkg')
    )
    foreach ($nupkg in $nupkgCands) {
        if (Test-Path $nupkg) {
            if (Test-Path $ExtractDir) { Remove-Item $ExtractDir -Recurse -Force }
            New-Item -ItemType Directory -Force -Path $ExtractDir | Out-Null
            Add-Type -AssemblyName System.IO.Compression.FileSystem
            [System.IO.Compression.ZipFile]::ExtractToDirectory($nupkg, $ExtractDir)
            $hit = Join-Path $ExtractDir 'build\native\bin\x64\D3D12Core.dll'
            if (Test-Path $hit) { return $hit }
        }
    }
    throw 'No se encontro D3D12Core.dll de Agility SDK 1.618.3 (build/refs-samples, build/packages_cache o ~/.nuget).'
}

function Find-SdkLayers {
    param([string]$CorePath)
    $cands = New-Object System.Collections.Generic.List[string]
    if ($CorePath) {
        $cands.Add((Join-Path (Split-Path -Parent $CorePath) 'D3D12SDKLayers.dll'))
    }
    $cands.Add((Join-Path $RepoRoot 'build\samples_validation\src\packages\Microsoft.Direct3D.D3D12.1.618.3\build\native\bin\x64\d3d12SDKLayers.dll'))
    $cands.Add((Join-Path $RepoRoot 'build\refs-samples\D3D12MeshShaders\src\packages\Microsoft.Direct3D.D3D12.1.618.3\build\native\bin\x64\d3d12SDKLayers.dll'))
    $cands.Add((Join-Path $RepoRoot 'build\samples_validation\src\MeshletRender\bin\x64\Release\D3D12\d3d12SDKLayers.dll'))
    if ($env:USERPROFILE) {
        $cands.Add((Join-Path $env:USERPROFILE '.nuget\packages\microsoft.direct3d.d3d12\1.618.3\build\native\bin\x64\d3d12SDKLayers.dll'))
    }
    foreach ($c in $cands) {
        if ($c -and (Test-Path $c)) { return $c }
    }
    return $null
}

function Test-MeshHybridProxyFresh {
    param([string]$DllPath)
    if (-not (Test-Path $DllPath)) { return $false }
    $dllTime = (Get-Item $DllPath).LastWriteTimeUtc
    $sources = @()
    $sources += Get-ChildItem (Join-Path $RepoRoot 'src\proxy') -File -Recurse -ErrorAction SilentlyContinue
    $sources += Get-ChildItem (Join-Path $RepoRoot 'src\dxil') -File -Recurse -ErrorAction SilentlyContinue
    $mr = Join-Path $RepoRoot 'shared\mesh_registry.h'
    if (Test-Path $mr) { $sources += Get-Item $mr }
    $cm = Join-Path $RepoRoot 'CMakeLists.txt'
    if (Test-Path $cm) { $sources += Get-Item $cm }
    foreach ($s in $sources) {
        if ($s.Extension -in @('.cpp', '.h', '.hpp', '.asm', '.inc', '.def', '.txt') -and $s.LastWriteTimeUtc -gt $dllTime) {
            return $false
        }
    }
    return $true
}

function New-RunDirectory {
    param([string]$Name, [string]$D3D12Core, [string]$Harness)
    $dir = Join-Path $RunsDir $Name
    if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    New-Item -ItemType Directory -Force -Path (Join-Path $dir 'D3D12') | Out-Null
    Copy-Item $D3D12Core (Join-Path $dir 'D3D12\D3D12Core.dll') -Force
    $runLayers = Find-SdkLayers -CorePath $D3D12Core
    if ($runLayers) { Copy-Item $runLayers (Join-Path $dir 'D3D12\D3D12SDKLayers.dll') -Force }
    Copy-Item $Harness $dir -Force
    Copy-Item (Join-Path $ShadersDir 'ms_game.dxil') $dir -Force
    Copy-Item (Join-Path $ShadersDir 'ms_simple.dxil') $dir -Force
    Copy-Item (Join-Path $ShadersDir 'ps_simple.dxil') $dir -Force
    # Multi-PSO: variantes ps_simple_<i>.dxil (i>=1) junto a ps_simple.dxil.
    Get-ChildItem $ShadersDir -Filter 'ps_simple_*.dxil' -File -ErrorAction SilentlyContinue | ForEach-Object {
        Copy-Item $_.FullName $dir -Force
    }
    return $dir
}

function Invoke-HarnessRun {
    param(
        [string]$RunDir,
        [string]$DllPath,
        [string]$Adapter = 'gpu',
        [string]$Mode = 'direct',
        [int]$FrameCount = 1,
        [string]$OutFile = '',
        [hashtable]$EnvVars = @{},
        [string]$StdoutLog = '',
        [string]$Name = '',
        [int]$TimeoutMs = 600000
    )
    $harness = Join-Path $RunDir 'bench_harness.exe'
    if (-not $OutFile) { $OutFile = Join-Path $RunDir 'out.rgba' }
    $argLine = '"{0}" {1} {2} {3} "{4}"' -f $DllPath, $Adapter, $Mode, $FrameCount, $OutFile
    $r = Invoke-ProcOrThrow -FileName $harness -ArgLine $argLine -WorkingDirectory $RunDir -EnvVars $EnvVars -LogPath $StdoutLog -Name $Name -TimeoutMs $TimeoutMs
    if ($StdoutLog) {
        # Invoke-Proc already wrote stdout+stderr; also keep a clean JSON file for convenience.
        $jsonPath = [System.IO.Path]::ChangeExtension($StdoutLog, '.json')
        Write-LogFile -Path $jsonPath -Text $r.StdOut
    }
    $j = Get-JsonFromLine -Text $r.StdOut -What "harness $Name"
    return [pscustomobject]@{ Json = $j; StdOut = $r.StdOut; StdErr = $r.StdErr }
}

function Get-CaptureSummary {
    param([string]$Path)
    $res = [ordered]@{
        path = $Path
        exists = (Test-Path $Path)
        events = 0
        parse_errors = 0
        log_events = 0
        warning_events = 0
        error_events = 0
        dispatch_events = 0
        execute_indirect_mesh_events = 0
        emulated_dispatches = 0
        skipped_dispatches = 0
        pso_events = 0
        pso_failed_events = 0
        proxy_attach_events = 0
        session_start_events = 0
        session_registry_path = $null
        registry_loaded = $false
        registry_missing = $false
        variant_fast_count = 0
        variant_fallback_count = 0
        fast_abi11_evidence = $false
        barrier_fusion_flushes = 0
        topo_cache_hits = 0
        topo_cache_misses = 0
        indirect_fast_count = 0
        indirect_fast_evidence = $false
        fast_lines = @()
        indirect_fast_lines = @()
        variant_group_ids = @()
        convert_events = @()
        mesh_pso_events = @()
        registry_events = @()
        warning_messages = @()
    }
    if (-not $res.exists) { return $res }
    $lines = Get-Content -Path $Path -ErrorAction Stop
    $groupIds = New-Object System.Collections.Generic.List[string]
    $fastLines = New-Object System.Collections.Generic.List[string]
    $indFastLines = New-Object System.Collections.Generic.List[string]
    $converts = New-Object System.Collections.Generic.List[string]
    $psoLines = New-Object System.Collections.Generic.List[string]
    $regLines = New-Object System.Collections.Generic.List[string]
    $warns = New-Object System.Collections.Generic.List[string]
    foreach ($ln in $lines) {
        if (-not $ln -or $ln.Trim().Length -eq 0) { continue }
        $ev = $null
        try { $ev = $ln | ConvertFrom-Json } catch { $res.parse_errors++; continue }
        $res.events++
        $t = $ev.type
        if ($t -eq 'log') {
            $res.log_events++
            if ($ev.level -eq 'warn') { $res.warning_events++; if ($warns.Count -lt 10) { $warns.Add([string]$ev.msg) } }
            if ($ev.level -eq 'error') { $res.error_events++; if ($warns.Count -lt 10) { $warns.Add([string]$ev.msg) } }
            $msg = [string]$ev.msg
            if ($msg -match 'variant=(FAST|FALLBACK)') {
                if ($Matches[1] -eq 'FAST') {
                    $res.variant_fast_count++
                    $fastLines.Add($msg)
                    if ($msg -match 'DispatchMesh emulado variant=FAST' -and
                        $msg -match '\bcompacted=(0|1)\b' -and
                        $msg -match '\bindex_r16=1\b' -and
                        $msg -match '\bidx_size=2\b') {
                        $res.fast_abi11_evidence = $true
                    }
                    # Hito 9: ruta Tier-0 Indexed (TopologyCache). Solo se ejecuta con
                    # fast.indexR16=true, por lo que la linea topo_cache=hit/miss es
                    # evidencia de FAST ABI11 (sustituye a la linea compacted/index_r16).
                    if ($msg -match 'DispatchMesh emulado variant=FAST' -and
                        $msg -match '\btopo_cache=(hit|miss)\b') {
                        $res.fast_abi11_evidence = $true
                    }
                } else {
                    $res.variant_fallback_count++
                }
                if ($msg -match 'mesh_group_id=(\d+)') { $groupIds.Add($Matches[1]) }
            }
            if ($msg -match 'ExecuteIndirect\(DISPATCH_MESH\) emulado') {
                if ($msg -match 'variant=FAST') {
                    $res.indirect_fast_count++
                    $indFastLines.Add($msg)
                    # Hito 7: acepta FAST R16 tanto compacted=1 como direct (compacted=0).
                    $ok = $true
                    $hasCompacted = $false
                    $hasIndexR16 = $false
                    if ($msg -match 'compacted=([01])') { $hasCompacted = $true }
                    if ($msg -match 'index_r16=(\d+)') { $hasIndexR16 = ($Matches[1] -eq '1'); if (-not $hasIndexR16) { $ok = $false } }
                    if ($msg -match 'idx_size=(\d+)') { if ($Matches[1] -ne '2') { $ok = $false } }
                    if ($ok -and $hasCompacted -and $hasIndexR16) { $res.indirect_fast_evidence = $true }
                }
            }
            if ($msg -match 'emu: barrier_fusion flush batch=(\d+)') {
                $res.barrier_fusion_flushes++
            }
            if ($msg -match 'topo_cache=hit') { $res.topo_cache_hits++ }
            if ($msg -match 'topo_cache=miss') { $res.topo_cache_misses++ }
            if ($msg -match 'ConvertMeshShader') { $converts.Add($msg) }
            if ($msg -match 'emu: mesh PSO') { $psoLines.Add($msg) }
            if ($msg -match '^registry cargado') { $res.registry_loaded = $true; $regLines.Add($msg) }
            if ($msg -match '^registry no cargado') { $res.registry_missing = $true; $regLines.Add($msg) }
        } elseif ($t -eq 'dispatch_mesh') {
            $res.dispatch_events++
            if ($ev.PSObject.Properties.Name -contains 'emulated') {
                if ($ev.emulated -eq $true) { $res.emulated_dispatches++ } else { $res.skipped_dispatches++ }
            }
        } elseif ($t -eq 'execute_indirect_mesh') {
            $res.execute_indirect_mesh_events++
        } elseif ($t -eq 'pso') {
            $res.pso_events++
        } elseif ($t -eq 'pso_failed') {
            $res.pso_failed_events++
        } elseif ($t -eq 'proxy_attach') {
            $res.proxy_attach_events++
        } elseif ($t -eq 'session_start') {
            $res.session_start_events++
            if ($ev.PSObject.Properties.Name -contains 'registry_path' -and $ev.registry_path) {
                $res.session_registry_path = [string]$ev.registry_path
            }
        }
    }
    $res.variant_group_ids = @($groupIds | Select-Object -Unique)
    $res.fast_lines = @($fastLines)
    $res.indirect_fast_lines = @($indFastLines)
    $res.convert_events = @($converts)
    $res.mesh_pso_events = @($psoLines)
    $res.registry_events = @($regLines)
    $res.warning_messages = @($warns)
    return $res
}

function Get-MeshemuLogSummary {
    param([string]$Path)
    $res = [ordered]@{
        path = $Path
        exists = (Test-Path $Path)
        emulated_pso = $false
        null_pso = $false
        dispatch_skipped = $false
        emulation_resources_ready = $false
        shader_model_line = ''
        emulated_pso_lines = @()
    }
    if (-not $res.exists) { return $res }
    $text = Get-Content -Raw -Path $Path
    $res.emulated_pso = ($text -match 'mesh PSO .* -> emulated')
    $res.null_pso = ($text -match 'mesh PSO .* -> null')
    $res.dispatch_skipped = ($text -match 'DispatchMesh skipped')
    $res.emulation_resources_ready = ($text -match 'emulation resources ready')
    if ($text -match 'GPU: shader model [0-9a-fA-F]+') { $res.shader_model_line = $Matches[0] }
    $psoLines = New-Object System.Collections.Generic.List[string]
    foreach ($ln in ($text -split "`r?`n")) {
        if ($ln -match 'mesh PSO ') { $psoLines.Add($ln.Trim()) }
    }
    $res.emulated_pso_lines = @($psoLines)
    return $res
}

function Get-Stats {
    param([double[]]$Values)
    $arr = @($Values | ForEach-Object { [double]$_ })
    Assert-True ($arr.Count -gt 0) 'Get-Stats: lista vacia'
    $n = $arr.Count
    # Sort numerically.
    $sorted = @($arr | Sort-Object)
    if ($n % 2 -eq 1) {
        $median = [double]$sorted[[int](($n - 1) / 2)]
    } else {
        $median = ([double]$sorted[$n / 2 - 1] + [double]$sorted[$n / 2]) / 2.0
    }
    $m = $arr | Measure-Object -Average -Minimum -Maximum
    $mean = [double]$m.Average
    $std = 0.0
    if ($n -gt 1) {
        $sum = 0.0
        foreach ($x in $arr) { $sum += ($x - $mean) * ($x - $mean) }
        $std = [Math]::Sqrt($sum / ($n - 1))
    }
    return [ordered]@{
        n = $n
        median = [Math]::Round($median, 6)
        mean = [Math]::Round($mean, 6)
        std = [Math]::Round($std, 6)
        min = [Math]::Round([double]$m.Minimum, 6)
        max = [Math]::Round([double]$m.Maximum, 6)
    }
}

function Assert-RegistryFastAbi11 {
    param($RegJson, [string]$What = 'registry')
    if ($null -eq $RegJson) { return }
    # Single-bundle: campos en la raiz; multi-bundle (--all-bundles): un objeto por
    # entrada en .entries. Se valida cada entrada presente.
    $names = @($RegJson.PSObject.Properties.Name)
    $objs = @()
    if ($names -contains 'entries') { $objs = @($RegJson.entries) } else { $objs = @($RegJson) }
    foreach ($o in $objs) {
        $on = @($o.PSObject.Properties.Name)
        if ($on -contains 'fast_index_r16') {
            Assert-True ([bool]$o.fast_index_r16) ("mesh-hybrid fast ({0}): fast_index_r16 no es true ({1})" -f $What, $o.fast_index_r16)
        }
    }
}

function Assert-RegistryNanFreeFast {
    param($RegJson, [string]$What = 'registry')
    # Valida el bit NanFreeFast 0x40 en fast_flags (single-bundle en la raiz o
    # multi-bundle en cada elemento de .entries).
    $names = @($RegJson.PSObject.Properties.Name)
    $objs = @()
    if ($names -contains 'entries') { $objs = @($RegJson.entries) } else { $objs = @($RegJson) }
    Assert-True ($objs.Count -ge 1) ("mesh-hybrid fast ({0}): resumen de registro sin entradas" -f $What)
    foreach ($o in $objs) {
        $ffRaw = [string]$o.fast_flags
        $ffHex = $ffRaw -replace '^0[xX]', ''
        Assert-True ($ffHex -match '^[0-9a-fA-F]+$') ("mesh-hybrid fast ({0}): fast_flags hex invalido: {1}" -f $What, $ffRaw)
        $ffVal = [Convert]::ToUInt32($ffHex, 16)
        Assert-True (($ffVal -band 0x40) -ne 0) ("mesh-hybrid fast ({0}): fast_flags no tiene bit NanFreeFast 0x40 ({1})" -f $What, $ffRaw)
        if (@($o.PSObject.Properties.Name) -contains 'fast_nan_free') {
            Assert-True ([bool]$o.fast_nan_free) ("mesh-hybrid fast ({0}): fast_nan_free no es true ({1})" -f $What, $o.fast_nan_free)
        }
    }
}

function Get-RegistryMeshGroupIds {
    param($RegJson)
    # Lista de mesh_group_id (como strings) declarados por el resumen de
    # bench_make_registry: soporta .entries (siempre presente), .mesh_group_ids
    # (multi-bundle) y .mesh_group_id (single-bundle).
    $ids = New-Object System.Collections.Generic.List[string]
    if ($null -eq $RegJson) { return @() }
    $names = @($RegJson.PSObject.Properties.Name)
    if ($names -contains 'entries') {
        foreach ($e in @($RegJson.entries)) {
            if ($null -ne $e -and (@($e.PSObject.Properties.Name) -contains 'mesh_group_id')) {
                $ids.Add([string]$e.mesh_group_id)
            }
        }
    }
    if ($ids.Count -eq 0 -and $names -contains 'mesh_group_ids') {
        foreach ($g in @($RegJson.mesh_group_ids)) { $ids.Add([string]$g) }
    }
    if ($ids.Count -eq 0 -and $names -contains 'mesh_group_id') {
        $ids.Add([string]$RegJson.mesh_group_id)
    }
    return @($ids | Select-Object -Unique)
}

function Get-PsoCacheLogInfo {
    param([string]$Path)
    $res = [ordered]@{
        path = $Path
        exists = (Test-Path $Path)
        seen = $false
        loaded = $false
        hit_count = 0
        rejected_count = 0
        ignored_count = 0
        lines = @()
        loaded_lines = @()
        hit_lines = @()
        rejected_lines = @()
        ignored_lines = @()
        error_lines = @()
    }
    if (-not $res.exists) { return $res }
    $lines = New-Object System.Collections.Generic.List[string]
    $loadedLines = New-Object System.Collections.Generic.List[string]
    $hitLines = New-Object System.Collections.Generic.List[string]
    $rejectedLines = New-Object System.Collections.Generic.List[string]
    $ignoredLines = New-Object System.Collections.Generic.List[string]
    $errs = New-Object System.Collections.Generic.List[string]
    foreach ($ln in @(Get-Content -Path $Path -ErrorAction SilentlyContinue)) {
        if (-not $ln -or $ln.Trim().Length -eq 0) { continue }
        $ev = $null
        try { $ev = $ln | ConvertFrom-Json } catch { continue }
        if ($ev.type -ne 'log') { continue }
        $msg = [string]$ev.msg
        if ($msg -match '(?i)(pso[_-]?cache|pipeline_lib)') {
            $res.seen = $true
            $lines.Add($msg)
            if ($msg -match 'emu: (pso_cache|pipeline_lib) cargado') { $res.loaded = $true; $loadedLines.Add($msg) }
            if ($msg -match 'emu: (pso_cache|pipeline_lib) hit') { $res.hit_count++; $hitLines.Add($msg) }
            if ($msg -match 'emu: pso_cache rechazado') { $res.rejected_count++; $rejectedLines.Add($msg) }
            if ($msg -match 'emu: pso_cache ignorado') { $res.ignored_count++; $ignoredLines.Add($msg) }
            $bad = ([string]$ev.level -eq 'error') -or ($msg -match '(?i)error|fail|fallo|inval|rechaz|corrupt|no encontrado|missing')
            if ($bad) { $errs.Add($msg) }
        }
    }
    $res.lines = @($lines)
    $res.loaded_lines = @($loadedLines)
    $res.hit_lines = @($hitLines)
    $res.rejected_lines = @($rejectedLines)
    $res.ignored_lines = @($ignoredLines)
    $res.error_lines = @($errs)
    return $res
}

# Validacion temprana de parametros (antes de borrar build/bench).
Assert-True ($PsoCount -ge 1 -and $PsoCount -le 32) ("-PsoCount debe estar en 1..32 (recibido {0})" -f $PsoCount)
Assert-True ($PsoCount -eq 1 -or $isColdStartMode) ("-PsoCount > 1 solo es valido con -Mode ColdStart o ColdStartHeavy (Mode={0})" -f $Mode)

# ---------------------------------------------------------------------------
# 0) Clean/start workspace
# ---------------------------------------------------------------------------
Write-Host "[1/7] Preparando workspace build/bench ..."
if (Test-Path $BenchRoot) { Remove-Item $BenchRoot -Recurse -Force }
foreach ($d in @($BenchRoot, $WorkDir, $ShadersDir, $BinDir, $RunsDir, $LogsDir, $RefDir)) {
    New-Item -ItemType Directory -Force -Path $d | Out-Null
}
Assert-True ($Frames -gt 0) '-Frames debe ser > 0'
Assert-True ($Repeats -gt 0) '-Repeats debe ser > 0'
Assert-True ($Warmup -ge 0) '-Warmup debe ser >= 0'
Assert-True ($Warmup + $Frames -le 4096) 'Warmup+Frames debe caber en el upload ring de 4096 slots'

$dxcBin = Find-DxcBin
Assert-True ($null -ne $dxcBin) 'dxc.exe/dxcompiler.dll/dxil.dll no encontrados en third_party/dxc ni Windows SDK'
$dxcExe = Join-Path $dxcBin 'dxc.exe'
$dxcVerRes = Invoke-Proc -FileName $dxcExe -ArgLine '--version' -WorkingDirectory $RepoRoot -Name 'dxc --version'
$dxcVersion = (($dxcVerRes.StdOut + ' ' + $dxcVerRes.StdErr) -split "`r?`n" | Where-Object { $_.Trim().Length -gt 0 } | Select-Object -First 1)
if (-not $dxcVersion) { $dxcVersion = 'unknown' }
Write-Host "      DXC: $dxcBin ($dxcVersion)"
Write-LogFile -Path (Join-Path $LogsDir 'dxc_version.txt') -Text ($dxcVerRes.StdOut + $dxcVerRes.StdErr)

$agilityCore = Find-AgilityCore -ExtractDir (Join-Path $WorkDir 'agility_extract')
$agilityCoreVersion = (Get-Item $agilityCore).VersionInfo.FileVersion
$agilityLayers = Find-SdkLayers -CorePath $agilityCore
Write-Host "      Agility D3D12Core: $agilityCore ($agilityCoreVersion)"
if ($agilityLayers) { Write-Host "      Agility D3D12SDKLayers: $agilityLayers" }
else { Write-Host '      Agility D3D12SDKLayers: no disponible (Debug Layer opcional)' }

# ---------------------------------------------------------------------------
# 1) Build/validate mesh-hybrid proxy
# ---------------------------------------------------------------------------
Write-Host "[2/7] Validando/compilando proxy mesh-hybrid ..."
$mhOutDir = Join-Path $RepoRoot 'build\bin\Release'
$mhDll = Join-Path $mhOutDir 'd3d12.dll'
if (-not $SkipBuild -and -not (Test-MeshHybridProxyFresh $mhDll)) {
    Write-Host "      compilando d3d12_proxy (Release) ..."
    Invoke-ProcOrThrow -FileName 'cmake.exe' -ArgLine '-B build -A x64' -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'configure_mesh_hybrid.log') -Name 'cmake configure' | Out-Null
    Invoke-ProcOrThrow -FileName 'cmake.exe' -ArgLine '--build build --config Release --target d3d12_proxy' -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'build_mesh_hybrid.log') -Name 'cmake build d3d12_proxy' -TimeoutMs 600000 | Out-Null
}
Assert-True (Test-Path $mhDll) "no existe $mhDll (compila Release o quita -SkipBuild)"
foreach ($dep in @('dxcompiler.dll', 'dxil.dll')) {
    $dest = Join-Path $mhOutDir $dep
    if (-not (Test-Path $dest)) { Copy-Item (Join-Path $dxcBin $dep) $dest -Force }
    Assert-True (Test-Path $dest) "falta $dest junto a d3d12.dll"
}
$mhDllSha = Get-Sha256Hex $mhDll
Write-Host "      mesh-hybrid d3d12.dll sha256=$mhDllSha"

# ---------------------------------------------------------------------------
# 2) Copy refs/MeshEmu (never modify refs/) and build dxasm + proxy + shaders + harness
# ---------------------------------------------------------------------------
Write-Host "[3/7] Copiando refs/MeshEmu y compilando herramientas ..."
Copy-Item (Join-Path $RepoRoot 'refs\MeshEmu') $MeshemuSrc -Recurse -Force
$meshemuVersion = (Get-Content -Raw (Join-Path $MeshemuSrc 'VERSION')).Trim()
foreach ($f in @('dxc.exe', 'dxcompiler.dll', 'dxil.dll')) {
    Copy-Item (Join-Path $dxcBin $f) (Join-Path $MeshemuSrc ('converter\' + $f)) -Force
}
Invoke-ProcOrThrow -FileName 'cmd.exe' -ArgLine '/c build.cmd' -WorkingDirectory (Join-Path $MeshemuSrc 'converter') -LogPath (Join-Path $LogsDir 'build_dxasm.log') -Name 'build meshemu dxasm' -TimeoutMs 300000 | Out-Null
$dxasmExe = Join-Path $MeshemuSrc 'converter\dxasm.exe'
Assert-True (Test-Path $dxasmExe) "no se genero $dxasmExe"
$meshemuProxyEnv = @{ DXC_DIR = (Join-Path $MeshemuSrc 'converter') }
Invoke-ProcOrThrow -FileName 'cmd.exe' -ArgLine '/c build.cmd' -WorkingDirectory (Join-Path $MeshemuSrc 'proxy') -EnvVars $meshemuProxyEnv -LogPath (Join-Path $LogsDir 'build_meshemu_proxy.log') -Name 'build meshemu proxy' -TimeoutMs 300000 | Out-Null
$meshemuProxyDll = Join-Path $MeshemuSrc 'proxy\d3d12.dll'
Assert-True (Test-Path $meshemuProxyDll) "no se genero $meshemuProxyDll"

# Shaders: HLSL from the MeshEmu copy, compiled with the Windows SDK DXC.
foreach ($h in @('ms_simple.hlsl', 'ms_game.hlsl', 'ps_simple.hlsl')) {
    Copy-Item (Join-Path $MeshemuSrc ('tests\' + $h)) (Join-Path $ShadersDir $h) -Force
}
$compileShaders = @(
    @{ Type = 'ms_6_6'; Src = 'ms_game.hlsl'; Out = 'ms_game.dxil' },
    @{ Type = 'ms_6_6'; Src = 'ms_simple.hlsl'; Out = 'ms_simple.dxil' },
    @{ Type = 'ps_6_6'; Src = 'ps_simple.hlsl'; Out = 'ps_simple.dxil' }
)
foreach ($cs in $compileShaders) {
    $arg = '-nologo -T {0} -E main {1} -Fo {2}' -f $cs.Type, $cs.Src, $cs.Out
    Invoke-ProcOrThrow -FileName $dxcExe -ArgLine $arg -WorkingDirectory $ShadersDir -LogPath (Join-Path $LogsDir ('compile_' + $cs.Out + '.log')) -Name ('dxc ' + $cs.Out) | Out-Null
    Assert-True (Test-Path (Join-Path $ShadersDir $cs.Out)) "no se genero $($cs.Out)"
}

# Multi-PSO (ColdStart -PsoCount N): ps_simple_<i>.dxil (i=1..N-1). Mismo contrato
# de entrada/salida y mismo color que ps_simple.hlsl, pero bytecode distinto (rama
# muerta sobre SV_Position con #define PS_VARIANT_ID). El PSO [0] sigue usando
# ps_simple.dxil, por lo que el pixel hash es identico.
if ($PsoCount -gt 1) {
    Write-Host ("      generando {0} variantes PS (ps_simple_<i>.dxil) para PsoCount={1} ..." -f ($PsoCount - 1), $PsoCount)
    for ($vi = 1; $vi -lt $PsoCount; $vi++) {
        $vSrc = "ps_simple_v$vi.hlsl"
        $vOut = "ps_simple_$vi.dxil"
        if ($isColdHeavy) {
            # Hito 7 Fase 2: 16 shaders distintos no triviales con bucles,
            # trigonometria y constantes unicas para impedir deduplicacion del
            # driver. El resultado matematico converge a 0 en el termino extra
            # (sin^2 + cos^2 - 1) * 0.0 tras evaluacion dinamica sobre SV_Position.
            $vText = @(
                "#define PS_VARIANT_ID $vi",
                'struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };',
                '',
                'float4 main(VOut i) : SV_Target',
                '{',
                '    float x = i.pos.x * (0.013 + 0.0017 * PS_VARIANT_ID) + i.pos.y * (0.019 + 0.0023 * PS_VARIANT_ID);',
                '    float acc = 0.0;',
                '    [loop] for (int k = 0; k < (6 + (PS_VARIANT_ID % 5)); ++k) {',
                '        float a = x + k * (0.37 + 0.07 * PS_VARIANT_ID);',
                '        float s = sin(a);',
                '        float c = cos(a);',
                '        acc += (s * s + c * c) - 1.0;',
                '        x = x * 1.01 + s * 0.03;',
                '    }',
                '    if (i.pos.x < -1.0 * (PS_VARIANT_ID + abs(acc))) discard;',
                '    float kZero = (abs(acc) > 1000000.0) ? acc : 0.0;',
                '    return float4(frac(i.uv * 4) + kZero, 0.5 + kZero, 1);',
                '}'
            ) -join "`r`n"
        } else {
            $vText = @(
                "#define PS_VARIANT_ID $vi",
                'struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };',
                '',
                'float4 main(VOut i) : SV_Target',
                '{',
                '    // Rama muerta: SV_Position.x (coordenada de pixel) nunca es < -1.0 * PS_VARIANT_ID.',
                '    if (i.pos.x < -1.0 * (PS_VARIANT_ID)) discard;',
                '    return float4(frac(i.uv * 4), 0.5, 1);',
                '}'
            ) -join "`r`n"
        }
        Write-LogFile -Path (Join-Path $ShadersDir $vSrc) -Text ($vText + "`r`n")
        $vArg = '-nologo -T ps_6_6 -E main {0} -Fo {1}' -f $vSrc, $vOut
        Invoke-ProcOrThrow -FileName $dxcExe -ArgLine $vArg -WorkingDirectory $ShadersDir -LogPath (Join-Path $LogsDir ('compile_' + $vOut + '.log')) -Name ('dxc ' + $vOut) | Out-Null
        Assert-True (Test-Path (Join-Path $ShadersDir $vOut)) "no se genero $vOut"
        $vSha = Get-Sha256Hex (Join-Path $ShadersDir $vOut)
        $baseSha = Get-Sha256Hex (Join-Path $ShadersDir 'ps_simple.dxil')
        Assert-True ($vSha -ne $baseSha) "variante $vOut tiene el mismo bytecode que ps_simple.dxil"
    }
}

# bench_harness.exe (MSVC via the copied MeshEmu vc.cmd helper).
$buildHarnessCmd = Join-Path $WorkDir 'build_harness.cmd'
$harnessCmdText = @(
    '@echo off',
    ('call "{0}" cl /nologo /O2 /EHsc /std:c++20 /D_CRT_SECURE_NO_WARNINGS /utf-8 "{1}" /Fe:"{2}" /Fo:"{3}" d3d12.lib dxgi.lib' -f (Join-Path $MeshemuSrc 'vc.cmd'), $ScriptBenchHarness, $HarnessExe, (Join-Path $BinDir 'bench_harness.obj'))
) -join "`r`n"
Write-LogFile -Path $buildHarnessCmd -Text ($harnessCmdText + "`r`n")
Invoke-ProcOrThrow -FileName 'cmd.exe' -ArgLine ('/c "' + $buildHarnessCmd + '"') -WorkingDirectory $BinDir -LogPath (Join-Path $LogsDir 'build_bench_harness.log') -Name 'build bench_harness' -TimeoutMs 300000 | Out-Null
Assert-True (Test-Path $HarnessExe) "no se genero $HarnessExe"

# Real GPU / WARP capability probes (System32 d3d12.dll, no proxy, with Agility D3D12Core).
Write-Host "[4/7] Sondeando capacidades reales (GPU/WARP) y referencia de pixeles ..."
$capsDir = Join-Path $RefDir 'caps'
New-Item -ItemType Directory -Force -Path (Join-Path $capsDir 'D3D12') | Out-Null
Copy-Item $HarnessExe $capsDir -Force
Copy-Item $agilityCore (Join-Path $capsDir 'D3D12\D3D12Core.dll') -Force
if ($agilityLayers) { Copy-Item $agilityLayers (Join-Path $capsDir 'D3D12\D3D12SDKLayers.dll') -Force }
$sysD3d = Join-Path $env:WINDIR 'System32\d3d12.dll'
$capsEnv = @{ HARNESS_MS_GAME = '1'; HARNESS_WARMUP = [string]$Warmup; HARNESS_GRID_X = [string]$gridX; HARNESS_GRID_Y = [string]$gridY }
$gpuCapsRun = Invoke-HarnessRun -RunDir $capsDir -DllPath $sysD3d -Adapter 'gpu' -Mode 'caps' -FrameCount 0 -OutFile (Join-Path $capsDir 'dummy.rgba') -EnvVars $capsEnv -StdoutLog (Join-Path $LogsDir 'caps_gpu.log') -Name 'caps gpu real'
$warpCapsRun = Invoke-HarnessRun -RunDir $capsDir -DllPath $sysD3d -Adapter 'warp' -Mode 'caps' -FrameCount 0 -OutFile (Join-Path $capsDir 'dummy.rgba') -EnvVars $capsEnv -StdoutLog (Join-Path $LogsDir 'caps_warp.log') -Name 'caps warp real'
$gpuCaps = $gpuCapsRun.Json
$warpCaps = $warpCapsRun.Json
Write-Host ("      GPU real: {0} | MeshShaderTier={1} HighestShaderModel={2}" -f $gpuCaps.adapter_name, $gpuCaps.MeshShaderTier, $gpuCaps.HighestShaderModel)
Write-Host ("      WARP real: {0} | MeshShaderTier={1} HighestShaderModel={2}" -f $warpCaps.adapter_name, $warpCaps.MeshShaderTier, $warpCaps.HighestShaderModel)

# CPU deterministic reference (always generated; independent mathematical ground truth).
$refDirRun = Join-Path $RefDir 'refrun'
New-Item -ItemType Directory -Force -Path (Join-Path $refDirRun 'D3D12') | Out-Null
Copy-Item $agilityCore (Join-Path $refDirRun 'D3D12\D3D12Core.dll') -Force
if ($agilityLayers) { Copy-Item $agilityLayers (Join-Path $refDirRun 'D3D12\D3D12SDKLayers.dll') -Force }
Copy-Item $HarnessExe $refDirRun -Force
Copy-Item (Join-Path $ShadersDir 'ms_game.dxil') $refDirRun -Force
Copy-Item (Join-Path $ShadersDir 'ms_simple.dxil') $refDirRun -Force
Copy-Item (Join-Path $ShadersDir 'ps_simple.dxil') $refDirRun -Force
# Multi-PSO: copiar tambien las variantes ps_simple_<i>.dxil si existen.
Get-ChildItem $ShadersDir -Filter 'ps_simple_*.dxil' -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item $_.FullName $refDirRun -Force
}
$cpuRefRgba = Join-Path $RefDir $cpuRefName
$cpuRefRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --out "{1}" --grid-x {2} --grid-y {3}' -f $ScriptReference, $cpuRefRgba, $gridX, $gridY) -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'cpu_reference.log') -Name 'cpu reference' -TimeoutMs 600000
$cpuRefJson = Get-JsonFromLine -Text $cpuRefRes.StdOut -What 'cpu reference'

# WARP reference: only possible when WARP actually exposes native mesh shaders.
$warpAvailable = ([int]$warpCaps.MeshShaderTier -ge 10)
$warpRef = [ordered]@{
    available = $warpAvailable
    caps = $warpCaps
    reason = ''
    rgba = $null
    pixel_hash = $null
    covered_pixels = $null
    run = $null
}
if ($warpAvailable) {
    Write-Host "      WARP soporta mesh shaders; renderizando referencia WARP (frames=1) ..."
    $warpOut = Join-Path $RefDir 'warp_reference.rgba'
    $warpCapsEnv = @{ HARNESS_MS_GAME = '1'; HARNESS_WARMUP = [string]$Warmup; HARNESS_GRID_X = [string]$gridX; HARNESS_GRID_Y = [string]$gridY }
    $warpRun = Invoke-HarnessRun -RunDir $refDirRun -DllPath $sysD3d -Adapter 'warp' -Mode 'direct' -FrameCount 1 -OutFile $warpOut -EnvVars $warpCapsEnv -StdoutLog (Join-Path $LogsDir 'warp_reference.log') -Name 'warp reference direct' -TimeoutMs 600000
    $warpRef.rgba = $warpOut
    $warpRef.pixel_hash = [string]$warpRun.Json.pixel_hash
    $warpRef.covered_pixels = [int]$warpRun.Json.covered_pixels
    $warpRef.run = $warpRun.Json
} else {
    $warpRef.reason = ("WARP sin mesh shaders en este host: MeshShaderTier={0}, HighestShaderModel={1} (System32 d3d12.dll + Agility D3D12Core {2}; FL 12_2 no soportado)" -f $warpCaps.MeshShaderTier, $warpCaps.HighestShaderModel, $agilityCoreVersion)
    Write-Host ("      AVISO: referencia WARP no disponible -> {0}" -f $warpRef.reason)
    Write-Host ("      Usando referencia CPU determinista: hash={0}, covered={1}, tris={2}" -f $cpuRefJson.pixel_hash, $cpuRefJson.covered_pixels, $cpuRefJson.triangles)
}
if ($warpAvailable) {
    $refKind = 'warp'
    $refRgba = $warpRef.rgba
    $refHash = $warpRef.pixel_hash
    $refCovered = [int]$warpRef.covered_pixels
} else {
    $refKind = 'cpu_reference'
    $refRgba = $cpuRefRgba
    $refHash = [string]$cpuRefJson.pixel_hash
    $refCovered = [int]$cpuRefJson.covered_pixels
}

$baseEnv = @{
    HARNESS_MS_GAME = '1'
    HARNESS_WARMUP = [string]$Warmup
    HARNESS_GRID_X = [string]$gridX
    HARNESS_GRID_Y = [string]$gridY
    # Hito 6: el entorno base elimina siempre MESH_HYBRID_AUTO_FAST heredado para que
    # las configs con registro usen el comportamiento por defecto del proxy; solo
    # mh_fallback lo fija explicitamente a '0' (FALLBACK total, sin auto-FAST).
    MESH_HYBRID_AUTO_FAST = $null
    # Dispatch (Standard/Large/Indirect): 'indirect' solo en -Mode Indirect.
    # El resto de mandos indirectos se limpian para usar sus defectos (count buffer
    # off, args/count offset 0, count heap upload, sin prefijo), salvo MAX_COUNT=1.
    HARNESS_DISPATCH_MODE = $(if ($isIndirectMode) { 'indirect' } else { $null })
    HARNESS_INDIRECT_MAX_COUNT = $(if ($isIndirectMode) { '1' } else { $null })
    HARNESS_INDIRECT_COUNT_BUFFER = $null
    HARNESS_INDIRECT_COUNT = $null
    HARNESS_INDIRECT_ARGS_OFFSET = $null
    HARNESS_INDIRECT_COUNT_OFFSET = $null
    HARNESS_INDIRECT_COUNT_HEAP = $null
    HARNESS_INDIRECT_PREFIX_ROOT_CONSTANT = $null
    # Multi-PSO: ColdStart/ColdStartHeavy con -PsoCount N; Indirect con 1; Standard/Large sin override.
    HARNESS_PSO_COUNT = $(if ($isColdStartMode) { [string]$PsoCount } elseif ($isIndirectMode) { '1' } else { $null })
    MESHEMU_NO_VS_MODE = $null
    MESH_HYBRID_LOG_DIR = $null
    MESH_HYBRID_CACHE_DIR = $null
    MESH_HYBRID_REGISTRY = $null
    MESH_HYBRID_CAPTURE = $null
    MESH_HYBRID_DUMP = $null
    MESH_HYBRID_STRICT_NAN = $null
    MESH_HYBRID_PSO_CACHE = $null
    MESH_HYBRID_TOPO_CACHE = $null
}

function Merge-Env {
    param([hashtable]$Base, [hashtable]$Overrides)
    $out = @{}
    foreach ($k in $Base.Keys) { $out[$k] = $Base[$k] }
    foreach ($k in $Overrides.Keys) { $out[$k] = $Overrides[$k] }
    return $out
}

# ---------------------------------------------------------------------------
# AsMs (Hito 7 Fase 3): Amplification Shader real con culling ~50% + Mesh Shader
# ---------------------------------------------------------------------------
if ($isAsMsMode) {
    Write-Host "[5/7] AsMs: compilando as_cull.hlsl + ms_cull.hlsl y ejecutando benchmark ..."
    $asHlsl = @'
struct Payload { uint meshletIds[32]; };
groupshared Payload s_Payload;
[numthreads(32, 1, 1)]
void main(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    bool visible = (((gid.x + gid.y) & 1) == 0) && (gtid == 0);
    uint count = WaveActiveCountBits(visible);
    if (visible) {
        s_Payload.meshletIds[0] = (gid.y << 16) | gid.x;
    }
    DispatchMesh(count, 1, 1, s_Payload);
}
'@
    $msCullHlsl = @'
struct Payload { uint meshletIds[32]; };
struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float3 unused : TEXCOORD1; };
cbuffer CB : register(b0) { float4 xform; uint groupsX; };
[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void main(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, in payload Payload payload,
          out vertices VOut verts[64], out indices uint3 tris[98])
{
    uint packed = payload.meshletIds[0];
    uint gx = packed & 0xFFFFu;
    uint gy = (packed >> 16) & 0xFFFFu;
    uint numTris = (gx & 1) ? 90 : 98;
    SetMeshOutputCounts(64, numTris);
    if (gtid < 64) {
        float2 p = float2(gx * 7 + (gtid % 8), gy * 7 + (gtid / 8));
        verts[gtid].pos = float4(p * xform.xy + xform.zw, 0.5, 1);
        verts[gtid].uv = p / 64.0;
        verts[gtid].unused = float3(p, gx);
    }
    if (gtid < numTris) {
        uint q = gtid / 2, x = q % 7, y = q / 7, v = y * 8 + x;
        tris[gtid] = (gtid & 1) ? uint3(v + 1, v + 9, v + 8) : uint3(v, v + 1, v + 8);
    }
}
'@
    [System.IO.File]::WriteAllText((Join-Path $ShadersDir 'as_cull.hlsl'), $asHlsl, (New-Object System.Text.UTF8Encoding($false)))
    [System.IO.File]::WriteAllText((Join-Path $ShadersDir 'ms_cull.hlsl'), $msCullHlsl, (New-Object System.Text.UTF8Encoding($false)))
    Invoke-ProcOrThrow -FileName $dxcExe -ArgLine '-nologo -T as_6_5 -E main as_cull.hlsl -Fo as_cull.dxil' -WorkingDirectory $ShadersDir -LogPath (Join-Path $LogsDir 'compile_as_cull.log') -Name 'dxc as_cull.dxil' | Out-Null
    Invoke-ProcOrThrow -FileName $dxcExe -ArgLine '-nologo -T ms_6_5 -E main ms_cull.hlsl -Fo ms_cull.dxil' -WorkingDirectory $ShadersDir -LogPath (Join-Path $LogsDir 'compile_ms_cull.log') -Name 'dxc ms_cull.dxil' | Out-Null

    $asRunDir = New-RunDirectory -Name 'as_ms' -D3D12Core $agilityCore -Harness $HarnessExe
    Copy-Item (Join-Path $ShadersDir 'as_cull.dxil') (Join-Path $asRunDir 'as_cull.dxil') -Force
    Copy-Item (Join-Path $ShadersDir 'ms_cull.dxil') (Join-Path $asRunDir 'ms_cull.dxil') -Force
    Copy-Item (Join-Path $RepoRoot 'build\bin\Release\d3d12.dll') (Join-Path $asRunDir 'd3d12.dll') -Force
    foreach ($dxcf in @('dxcompiler.dll', 'dxil.dll')) {
        Copy-Item (Join-Path $dxcBin $dxcf) (Join-Path $asRunDir $dxcf) -Force
    }

    $asLogs = Join-Path $asRunDir 'logs'
    $asCache = Join-Path $asRunDir 'cache'
    $asWarmLogs = Join-Path $asLogs 'warmup'
    New-Item -ItemType Directory -Force -Path $asLogs, $asCache, $asWarmLogs | Out-Null
    $proxyDllPath = Join-Path $asRunDir 'd3d12.dll'
    $asDllSha = Get-Sha256Hex $proxyDllPath
    $fullCovered = [int]$cpuRefJson.covered_pixels

    # Referencia WARP nativa si esta disponible; si no, paridad determinista entre repeticiones
    # y verificacion de culling (~50% menos pixeles cubiertos que la rejilla completa).
    $asRefHash = $null
    $asRefCovered = $null
    $asRefKind = 'deterministic_self+cull_check'
    $warpAsDir = Join-Path $RunsDir 'as_ms_warp'
    if ($warpAvailable) {
        if (Test-Path $warpAsDir) { Remove-Item $warpAsDir -Recurse -Force }
        New-Item -ItemType Directory -Force -Path $warpAsDir | Out-Null
        foreach ($f in @('bench_harness.exe', 'ps_simple.dxil', 'ms_game.dxil')) {
            $src = if ($f -eq 'bench_harness.exe') { $HarnessExe } else { Join-Path $ShadersDir $f }
            Copy-Item $src (Join-Path $warpAsDir $f) -Force
        }
        Copy-Item (Join-Path $ShadersDir 'as_cull.dxil') (Join-Path $warpAsDir 'as_cull.dxil') -Force
        Copy-Item (Join-Path $ShadersDir 'ms_cull.dxil') (Join-Path $warpAsDir 'ms_cull.dxil') -Force
        if (Test-Path (Join-Path $BinDir 'D3D12')) {
            Copy-Item (Join-Path $BinDir 'D3D12') (Join-Path $warpAsDir 'D3D12') -Recurse -Force
        }
        $warpOut = Join-Path $warpAsDir 'warp_ref.rgba'
        $wEnv = Merge-Env $baseEnv @{ HARNESS_AS_SHADER = 'as_cull.dxil'; HARNESS_MS_SHADER = 'ms_cull.dxil'; HARNESS_WARMUP = '0' }
        $wRes = Invoke-ProcOrThrow -FileName (Join-Path $warpAsDir 'bench_harness.exe') -ArgLine ('"{0}" warp direct 1 "{1}"' -f $SystemD3D12, $warpOut) -WorkingDirectory $warpAsDir -EnvVars $wEnv -LogPath (Join-Path $LogsDir 'as_ms_warp.log') -Name 'as_ms warp ref'
        $wLine = ($wRes.Stdout -split "`r?`n" | Where-Object { $_ -match '^\{' } | Select-Object -Last 1)
        if ($wLine) {
            $wObj = $wLine | ConvertFrom-Json
            $asRefHash = [string]$wObj.pixel_hash
            $asRefCovered = [int]$wObj.covered_pixels
            $asRefKind = 'warp_native_as_ms'
        }
    }

    # 1) Warmup/evidencia con captura ON en log dir propio (logs\warmup).
    #    Las repeticiones medidas se ejecutan despues con captura OFF (logs\rep<N>).
    $asWarmEnv = Merge-Env $baseEnv @{
        HARNESS_AS_SHADER = 'as_cull.dxil'
        HARNESS_MS_SHADER = 'ms_cull.dxil'
        MESH_HYBRID_LOG_DIR = $asWarmLogs
        MESH_HYBRID_CACHE_DIR = $asCache
        MESH_HYBRID_CAPTURE = '1'
        MESH_HYBRID_AUTO_FAST = '0'
    }
    $asWarmOut = Join-Path $asRunDir 'warmup.rgba'
    $asWarmRes = Invoke-ProcOrThrow -FileName (Join-Path $asRunDir 'bench_harness.exe') -ArgLine ('"{0}" gpu direct 1 "{1}"' -f $proxyDllPath, $asWarmOut) -WorkingDirectory $asRunDir -EnvVars $asWarmEnv -LogPath (Join-Path $LogsDir 'as_ms_warmup.log') -Name 'as_ms warmup' -TimeoutMs 180000
    $asWarmLine = ($asWarmRes.Stdout -split "`r?`n" | Where-Object { $_ -match '^\{' } | Select-Object -Last 1)
    Assert-True ([bool]$asWarmLine) 'as_ms warmup sin linea JSON'
    $asWarmObj = $asWarmLine | ConvertFrom-Json
    $asWarmHash = [string]$asWarmObj.pixel_hash
    $asWarmCovered = [int]$asWarmObj.covered_pixels
    if ($null -eq $asRefHash) {
        $asRefHash = $asWarmHash
        $asRefCovered = $asWarmCovered
        $asRefKind = 'deterministic_self+cull_check'
    }
    Assert-True ($asWarmHash -eq $asRefHash) ("as_ms warmup pixel_hash mismatch: $asWarmHash != $asRefHash")
    Assert-True ($asWarmCovered -eq [int]$asRefCovered) ("as_ms warmup covered mismatch: $asWarmCovered != $asRefCovered")
    Assert-True ($asRefCovered -gt 0 -and $asRefCovered -lt $fullCovered) ("as_ms culling invalido: covered=$asRefCovered full=$fullCovered")
    $failedDirAs = Join-Path $asWarmLogs 'failed'
    $failCountAs = @(Get-ChildItem $failedDirAs -File -ErrorAction SilentlyContinue).Count
    Assert-True ($failCountAs -eq 0) ("as_ms logs/warmup/failed no vacio ($failCountAs)")
    $asWarmCapPath = Join-Path $asWarmLogs 'capture.jsonl'
    $capInfo = Get-CaptureSummary -Path $asWarmCapPath
    Assert-True ($capInfo.exists) "as_ms warmup no genero $asWarmCapPath"
    Assert-True ($capInfo.emulated_dispatches -gt 0) "as_ms warmup emulated_dispatches == 0"
    Assert-True ($capInfo.skipped_dispatches -eq 0) ("as_ms warmup skipped_dispatches=$($capInfo.skipped_dispatches)")

    # 2) Repeticiones medidas con MESH_HYBRID_CAPTURE OFF y log dir por repeticion.
    $gpuSamples = New-Object System.Collections.Generic.List[double]
    $cpuSamples = New-Object System.Collections.Generic.List[double]
    $hashes = New-Object System.Collections.Generic.List[string]
    $coveredList = New-Object System.Collections.Generic.List[int]
    $lastObj = $null
    $repDispatchEventsMax = 0
    for ($rep = 1; $rep -le $Repeats; $rep++) {
        $repLogDir = Join-Path $asLogs ("rep{0}" -f $rep)
        if (Test-Path $repLogDir) { Remove-Item $repLogDir -Recurse -Force }
        New-Item -ItemType Directory -Force -Path $repLogDir | Out-Null
        $repEnv = Merge-Env $baseEnv @{
            HARNESS_AS_SHADER = 'as_cull.dxil'
            HARNESS_MS_SHADER = 'ms_cull.dxil'
            MESH_HYBRID_LOG_DIR = $repLogDir
            MESH_HYBRID_CACHE_DIR = $asCache
            MESH_HYBRID_CAPTURE = $null
            MESH_HYBRID_AUTO_FAST = '0'
        }
        $outRgba = Join-Path $asRunDir ("out_r$rep.rgba")
        $rRes = Invoke-ProcOrThrow -FileName (Join-Path $asRunDir 'bench_harness.exe') -ArgLine ('"{0}" gpu direct {1} "{2}"' -f $proxyDllPath, $Frames, $outRgba) -WorkingDirectory $asRunDir -EnvVars $repEnv -LogPath (Join-Path $LogsDir ("as_ms_r$rep.log")) -Name ("as_ms rep $rep") -TimeoutMs 180000
        $line = ($rRes.Stdout -split "`r?`n" | Where-Object { $_ -match '^\{' } | Select-Object -Last 1)
        Assert-True ([bool]$line) "as_ms rep $rep sin linea JSON"
        $obj = $line | ConvertFrom-Json
        $lastObj = $obj
        Assert-True ([string]$obj.pixel_hash -eq $asRefHash) ("as_ms rep $rep pixel_hash mismatch: $($obj.pixel_hash) != $asRefHash")
        Assert-True ([int]$obj.covered_pixels -eq $asRefCovered) ("as_ms rep $rep covered mismatch: $($obj.covered_pixels) != $asRefCovered")
        $repCapPath = Join-Path $repLogDir 'capture.jsonl'
        $repCap = Get-CaptureSummary -Path $repCapPath
        Assert-True ($repCap.exists) "as_ms rep $rep no genero $repCapPath"
        Assert-True ($repCap.dispatch_events -eq 0) ("as_ms rep $rep registro dispatch_mesh con captura OFF ($($repCap.dispatch_events)) (ver $repCapPath)")
        if ([int]$repCap.dispatch_events -gt $repDispatchEventsMax) { $repDispatchEventsMax = [int]$repCap.dispatch_events }
        $repFailCount = @(Get-ChildItem (Join-Path $repLogDir 'failed') -File -ErrorAction SilentlyContinue).Count
        Assert-True ($repFailCount -eq 0) ("as_ms rep $rep logs/rep$rep/failed no vacio ($repFailCount)")
        $gpuSamples.Add([double]$obj.gpu_us_per_dispatch)
        $cpuSamples.Add([double]$obj.cpu_us_per_dispatch)
        $hashes.Add([string]$obj.pixel_hash)
        $coveredList.Add([int]$obj.covered_pixels)
        Write-Host ("  rep {0}/{1}: gpu={2:N2} us cpu={3:N2} us hash={4} covered={5} capture_dispatch_events={6}" -f $rep, $Repeats, [double]$obj.gpu_us_per_dispatch, [double]$obj.cpu_us_per_dispatch, [string]$obj.pixel_hash, [int]$obj.covered_pixels, [int]$repCap.dispatch_events)
    }

    $gSorted = @($gpuSamples | Sort-Object)
    $cSorted = @($cpuSamples | Sort-Object)
    $midIdx = [int][Math]::Floor($gSorted.Count / 2)
    $gMed = [double]$gSorted[$midIdx]
    $cMed = [double]$cSorted[$midIdx]
    $cullPct = [Math]::Round(100.0 * (1.0 - ([double]$asRefCovered / [double]$fullCovered)), 2)

    $asReport = [ordered]@{
        mode = 'AsMs'
        timestamp_utc = (Get-Date).ToUniversalTime().ToString('o')
        grid = ('{0}x{1}' -f $gridX, $gridY)
        frames = $Frames
        repeats = $Repeats
        warmup = $Warmup
        mesh_hybrid_dll_sha256 = $asDllSha
        capture = 'off_reps'
        reference_kind = $asRefKind
        pixel_hash = $asRefHash
        covered_pixels = $asRefCovered
        full_uncull_covered_pixels = $fullCovered
        culled_pixel_pct = $cullPct
        gpu_us_median = [Math]::Round($gMed, 4)
        gpu_us_min = [Math]::Round([double]$gSorted[0], 4)
        gpu_us_max = [Math]::Round([double]$gSorted[-1], 4)
        cpu_us_median = [Math]::Round($cMed, 4)
        gpu_samples_us = $gpuSamples
        cpu_samples_us = $cpuSamples
        emulated_dispatches = $capInfo.emulated_dispatches
        skipped_dispatches = $capInfo.skipped_dispatches
        warmup_capture = $asWarmCapPath
        warmup_emulated_dispatches = $capInfo.emulated_dispatches
        warmup_skipped_dispatches = $capInfo.skipped_dispatches
        warmup_failed_files = $failCountAs
        warmup_pixel_hash = $asWarmHash
        warmup_covered_pixels = $asWarmCovered
        reps_dispatch_events_max = $repDispatchEventsMax
        failed_files = $failCountAs
    }
    $asJson = $asReport | ConvertTo-Json -Depth 6
    [System.IO.File]::WriteAllText($ResultsPath, $asJson, (New-Object System.Text.UTF8Encoding($false)))
    $summary = @(
        ("Mode: AsMs | Grid: {0}x{1} | Frames: {2} | Repeats: {3} | Warmup: {4}" -f $gridX, $gridY, $Frames, $Repeats, $Warmup),
        ("DLL sha256: {0}" -f $asDllSha),
        ("Reference: {0} | hash={1} | covered={2}/{3} (culled={4}%)" -f $asRefKind, $asRefHash, $asRefCovered, $fullCovered, $cullPct),
        ("mh_fallback (AS+MS): gpu_median={0:N2} us (min={1:N2}, max={2:N2}) | cpu_median={3:N2} us" -f $gMed, [double]$gSorted[0], [double]$gSorted[-1], $cMed),
        ("Counters: emulated={0} skipped={1} failed_files={2}" -f $capInfo.emulated_dispatches, $capInfo.skipped_dispatches, $failCountAs),
        ("Warmup capture: {0} | emulated={1} skipped={2} failed={3} hash={4} covered={5}" -f $asWarmCapPath, $capInfo.emulated_dispatches, $capInfo.skipped_dispatches, $failCountAs, $asWarmHash, $asWarmCovered),
        ("Measured reps: capture=off (logs/rep<N>, dispatch_mesh events max={0})" -f $repDispatchEventsMax)
    )
    $summaryPath = Join-Path $BenchRoot 'summary.txt'
    [System.IO.File]::WriteAllText($summaryPath, ($summary -join "`r`n") + "`r`n", (New-Object System.Text.UTF8Encoding($false)))
    foreach ($ln in $summary) { Write-Host $ln }
    Write-Host ("results: {0}" -f $ResultsPath)
    exit 0
}

# ---------------------------------------------------------------------------
# ColdStart / ColdStartHeavy: PSO creation + first frame in fresh processes
# ---------------------------------------------------------------------------
if ($isColdStartMode) {
    Write-Host ("[5/7] {0}: preparando configuraciones (PSO creation + primer frame, PsoCount={1}) ..." -f $Mode, $PsoCount)

    function Copy-MhColdPayload {
        param([string]$RunDir, [string]$CacheRoot, [string]$RegistryPath)
        foreach ($f in @(@($mhDll, 'd3d12.dll'), @((Join-Path $mhOutDir 'dxcompiler.dll'), 'dxcompiler.dll'), @((Join-Path $mhOutDir 'dxil.dll'), 'dxil.dll'))) {
            Copy-Item $f[0] (Join-Path $RunDir $f[1]) -Force
        }
        $dstCache = Join-Path $RunDir 'cache\translated'
        $dstCacheParent = Split-Path -Parent $dstCache
        New-Item -ItemType Directory -Force -Path $dstCacheParent | Out-Null
        Copy-Item $CacheRoot $dstCache -Recurse -Force
        $dstLogs = Join-Path $RunDir 'logs'
        New-Item -ItemType Directory -Force -Path $dstLogs | Out-Null
        $dstReg = Join-Path $dstLogs 'mesh_registry.bin'
        Copy-Item $RegistryPath $dstReg -Force
        return [pscustomobject]@{ CacheRoot = $dstCache; Registry = $dstReg }
    }

    # --- meshemu_cold: dump + convert.py una vez (cache de conversion), sin cache PSO ---
    Write-Host '      [meshemu_cold] dump + convert.py (cache de conversion) ...'
    $meRun = New-RunDirectory -Name 'meshemu_cold' -D3D12Core $agilityCore -Harness $HarnessExe
    $meDll = Join-Path $meRun 'd3d12.dll'
    Copy-Item $meshemuProxyDll $meDll -Force
    $meGenEnv = Merge-Env -Base $baseEnv -Overrides @{ MESHEMU_NO_VS_MODE = $null }
    [void](Invoke-HarnessRun -RunDir $meRun -DllPath $meDll -Adapter 'gpu' -Mode 'direct' -FrameCount 1 -OutFile (Join-Path $meRun 'gen.rgba') -EnvVars $meGenEnv -StdoutLog (Join-Path $LogsDir 'meshemu_cold_gen.log') -Name 'meshemu_cold gen dump')
    Assert-True (Test-Path (Join-Path $meRun 'meshemu\meshemu.log')) 'MeshEmu meshemu_cold no creo meshemu\meshemu.log'
    Copy-Item (Join-Path $meRun 'meshemu\meshemu.log') (Join-Path $LogsDir 'meshemu_cold_gen_preconvert.log') -Force
    $meDumps = @(Get-ChildItem (Join-Path $meRun 'meshemu\dump') -Filter '*.pair' -ErrorAction SilentlyContinue)
    Assert-True ($meDumps.Count -ge 1) 'MeshEmu meshemu_cold no volco ningun .pair en meshemu\dump'
    $convPy = Join-Path $MeshemuSrc 'converter\convert.py'
    $meConvLog = Join-Path $LogsDir 'meshemu_cold_convert.log'
    $meConvRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('-I "{0}" "meshemu\dump" "meshemu\cache"' -f $convPy) -WorkingDirectory $meRun -EnvVars $meGenEnv -LogPath $meConvLog -Name 'meshemu_cold convert.py' -TimeoutMs 300000
    $meConvText = $meConvRes.StdOut + "`n" + $meConvRes.StdErr
    Assert-True ($meConvText -match ("{0} converted, 0 failed" -f $PsoCount)) ("conversion MeshEmu meshemu_cold no reporto '{0} converted, 0 failed' (ver {1})" -f $PsoCount, $meConvLog)
    Assert-True ($meConvText -match 'VS mode \(mesh shader as vertex shader') "conversion MeshEmu meshemu_cold no eligio VS mode (ver $meConvLog)"
    $meCacheFiles = @(Get-ChildItem (Join-Path $meRun 'meshemu\cache') -ErrorAction SilentlyContinue)
    Assert-True ($meCacheFiles.Count -ge 3) 'MeshEmu meshemu_cold cache incompleto en meshemu\cache'
    $meReps = New-Object System.Collections.ArrayList
    $meLogPath = Join-Path $meRun 'meshemu\meshemu.log'
    for ($rep = 1; $rep -le $Repeats; $rep++) {
        $outRgba = Join-Path $meRun ("cold_rep{0}.rgba" -f $rep)
        $stdoutLog = Join-Path $LogsDir ("meshemu_cold_rep{0}.harness.log" -f $rep)
        $repEnv = Merge-Env -Base $baseEnv -Overrides @{ MESHEMU_NO_VS_MODE = $null }
        $hres = Invoke-HarnessRun -RunDir $meRun -DllPath $meDll -Adapter 'gpu' -Mode 'cold' -FrameCount 1 -OutFile $outRgba -EnvVars $repEnv -StdoutLog $stdoutLog -Name ("meshemu_cold cold rep{0}" -f $rep) -TimeoutMs 600000
        $hj = $hres.Json
        Assert-True ([string]$hj.mode -eq 'cold') "meshemu_cold rep$rep no reporto mode=cold"
        Assert-True ([int]$hj.grid_x -eq $gridX -and [int]$hj.grid_y -eq $gridY) "meshemu_cold rep$rep grid=$($hj.grid_x)x$($hj.grid_y) != ${gridX}x${gridY}"
        Assert-True ([int]$hj.covered_pixels -eq $refCovered) "harness meshemu_cold rep$rep covered=$($hj.covered_pixels) != ref=$refCovered"
        foreach ($k in @('pso_create_ms', 'pso_count', 'pso_create_ms_per_pso', 'pso_create_ms_each', 'record_ms', 'first_frame_ms', 'first_dispatch_gpu_ms', 'pixel_hash')) {
            Assert-True ($hj.PSObject.Properties.Name -contains $k) "harness meshemu_cold rep$rep JSON sin $k"
        }
        Assert-True ([int]$hj.pso_count -eq $PsoCount) "harness meshemu_cold rep$rep pso_count=$($hj.pso_count) != PsoCount=$PsoCount"
        Assert-True (@($hj.pso_create_ms_each).Count -eq $PsoCount) "harness meshemu_cold rep$rep pso_create_ms_each tiene $(@($hj.pso_create_ms_each).Count) elementos != PsoCount=$PsoCount"
        if ($PsoCount -eq 1) { Assert-True ([Math]::Abs([double]$hj.pso_create_ms_per_pso - [double]$hj.pso_create_ms) -le 1e-6) "harness meshemu_cold rep$rep pso_create_ms_per_pso != pso_create_ms con PsoCount=1" }
        $cmpLog = Join-Path $LogsDir ("meshemu_cold_rep{0}.compare.log" -f $rep)
        $cmpRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --compare "{1}" "{2}"' -f $ScriptReference, $refRgba, $outRgba) -WorkingDirectory $RepoRoot -LogPath $cmpLog -Name ("meshemu_cold rep{0} compare" -f $rep)
        $cmp = Get-JsonFromLine -Text $cmpRes.StdOut -What ("meshemu_cold rep{0} compare" -f $rep)
        if (-not [bool]$cmp.pass) {
            throw ("MISMATCH meshemu_cold rep{0}: big>2={1} diff={2} max_delta={3} cov={4}/{5} (ref={6}, raw={7}, log={8})" -f $rep, $cmp.big_pixels_gt2, $cmp.differing_pixels, $cmp.max_channel_delta, $cmp.coverage_test, $cmp.coverage_reference, $refKind, $outRgba, $cmpLog)
        }
        Copy-Item $meLogPath (Join-Path $LogsDir ("meshemu_cold_rep{0}.meshemu.log" -f $rep)) -Force
        $mlog = Get-MeshemuLogSummary -Path $meLogPath
        Assert-True ($mlog.emulated_pso) "MeshEmu meshemu_cold rep$rep no muestra 'mesh PSO ... -> emulated' (ver $meLogPath)"
        Assert-True (-not $mlog.null_pso) "MeshEmu meshemu_cold rep$rep tiene 'mesh PSO ... -> null' (ver $meLogPath)"
        $rec = [ordered]@{
            rep = $rep
            pso_count = [int]$hj.pso_count
            pso_create_ms = [double]$hj.pso_create_ms
            pso_create_ms_per_pso = [double]$hj.pso_create_ms_per_pso
            pso_create_ms_each = @($hj.pso_create_ms_each | ForEach-Object { [double]$_ })
            record_ms = [double]$hj.record_ms
            first_frame_ms = [double]$hj.first_frame_ms
            first_dispatch_gpu_ms = [double]$hj.first_dispatch_gpu_ms
            cpu_ms_total = [double]$hj.cpu_ms_total
            wall_ms_total = [double]$hj.wall_ms_total
            pixel_hash = [string]$hj.pixel_hash
            covered_pixels = [int]$hj.covered_pixels
            covered_pixels_total = [int]$hj.pixels_total
            MeshShaderTier = [int]$hj.MeshShaderTier
            HighestShaderModel = [string]$hj.HighestShaderModel
            adapter = [string]$hj.adapter
            adapter_name = [string]$hj.adapter_name
            rgba = $outRgba
            harness_log = $stdoutLog
            harness_json = [System.IO.Path]::ChangeExtension($stdoutLog, '.json')
            compare_log = $cmpLog
            compare = $cmp
            emulated_pso = [bool]$mlog.emulated_pso
        }
        [void]$meReps.Add($rec)
        Write-Host ("      rep{0} {1,-14} pso_count={2} pso_create={3,8:F2} ms (per_pso={4,7:F3}) record={5,7:F2} ms first_frame={6,8:F2} ms first_disp_gpu={7,7:F3} ms hash={8}" -f $rep, 'meshemu_cold', $hj.pso_count, $hj.pso_create_ms, $hj.pso_create_ms_per_pso, $hj.record_ms, $hj.first_frame_ms, $hj.first_dispatch_gpu_ms, $hj.pixel_hash)
    }
    $coldConfigs = @{}
    $coldConfigs['meshemu_cold'] = [pscustomobject]@{
        Name = 'meshemu_cold'
        Label = 'MeshEmu v0.3.1 VS mode (proceso fresco, sin cache PSO)'
        Kind = 'meshemu'
        ExpectedVariant = 'VS mode (index-only CS + mesh-as-VS)'
        RunDir = $meRun
        Dll = $meDll
        ConversionLog = $meConvLog
        ConversionMode = 'VS mode'
        Reps = $meReps
    }
    # --- mesh-hybrid FAST artifacts (bundle v11 + registry + verificacion, una vez) ---
    Write-Host '      [mh_prep] generacion bundle v11 + mesh_registry.bin FAST + verificacion ...'
    $prepRun = New-RunDirectory -Name 'mh_prep' -D3D12Core $agilityCore -Harness $HarnessExe
    foreach ($f in @(@($mhDll, 'd3d12.dll'), @((Join-Path $mhOutDir 'dxcompiler.dll'), 'dxcompiler.dll'), @((Join-Path $mhOutDir 'dxil.dll'), 'dxil.dll'))) {
        Copy-Item $f[0] (Join-Path $prepRun $f[1]) -Force
    }
    $prepDll = Join-Path $prepRun 'd3d12.dll'
    $prepCache = Join-Path $prepRun 'cache\translated'
    $prepGenLogDir = Join-Path $prepRun 'logs\gen_bundle'
    New-Item -ItemType Directory -Force -Path $prepGenLogDir | Out-Null
    $mhDebugVal = $(if ($enableD3D12Debug) { '1' } else { $null })
    $prepGenEnv = Merge-Env -Base $baseEnv -Overrides @{ MESH_HYBRID_CACHE_DIR = $prepCache; MESH_HYBRID_LOG_DIR = $prepGenLogDir; MESH_HYBRID_REGISTRY = $null; MESH_HYBRID_CAPTURE = '1'; MESH_HYBRID_D3D12_DEBUG = $mhDebugVal; HARNESS_RS_VIS_ALL = $mhDebugVal }
    [void](Invoke-HarnessRun -RunDir $prepRun -DllPath $prepDll -Adapter 'gpu' -Mode 'direct' -FrameCount 1 -OutFile (Join-Path $prepRun 'gen.rgba') -EnvVars $prepGenEnv -StdoutLog (Join-Path $LogsDir 'cold_mh_gen.log') -Name 'mh_prep gen bundle')
    $prepGenCap = Get-CaptureSummary -Path (Join-Path $prepGenLogDir 'capture.jsonl')
    Assert-True ($prepGenCap.exists) 'mh_prep: no se creo capture.jsonl de generacion'
    Assert-True ($prepGenCap.convert_events.Count -ge 1) 'mh_prep: no se registro ConvertMeshShader en generacion'
    Assert-True ($prepGenCap.convert_events[0] -match 'ok=1') 'mh_prep: ConvertMeshShader no ok=1 en generacion'
    Assert-True ($prepGenCap.convert_events[0] -match 'allow_fast=1') 'mh_prep: conversion no tuvo allow_fast=1'
    Assert-True ($prepGenCap.pso_failed_events -eq 0) 'mh_prep: pso_failed durante generacion'

    $prepRegistry = Join-Path $prepRun 'logs\mesh_registry.bin'
    # Multi-PSO: cada bytecode PS distinto produce su propio layout_hash -> N bundles
    # en cache\translated\v11; bench_make_registry necesita --all-bundles (ids
    # 1337..1337+N-1). Con PsoCount=1 se mantiene el comando single-bundle original.
    $regMultiFlag = $(if ($PsoCount -gt 1) { ' --all-bundles' } else { '' })
    $mkRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --cache-root "{1}" --out "{2}" --mesh-group-id 1337{3}' -f $ScriptMakeRegistry, $prepCache, $prepRegistry, $regMultiFlag) -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'cold_mh_make_registry.log') -Name 'bench_make_registry cold' -TimeoutMs 120000
    $regJson = Get-JsonFromLine -Text $mkRes.StdOut -What 'bench_make_registry cold'
    Assert-True ([string]$regJson.effective_decision -eq 'STATIC_FAST_PATH') 'registry no quedo STATIC_FAST_PATH'
    Assert-True ([int]$regJson.entry_count -eq $PsoCount) "registry cold: entry_count=$($regJson.entry_count) != PsoCount=$PsoCount"
    Assert-True (Test-Path $prepRegistry) "no se genero $prepRegistry"
    Assert-RegistryFastAbi11 -RegJson $regJson -What 'cold preparacion'

    $prepPrewarmLog = Join-Path $prepRun 'logs\prewarm_nanfree'
    New-Item -ItemType Directory -Force -Path $prepPrewarmLog | Out-Null
    $prepPrewarmEnv = Merge-Env -Base $baseEnv -Overrides @{ MESH_HYBRID_CACHE_DIR = $prepCache; MESH_HYBRID_LOG_DIR = $prepPrewarmLog; MESH_HYBRID_REGISTRY = $prepRegistry; MESH_HYBRID_CAPTURE = '1'; MESH_HYBRID_D3D12_DEBUG = $mhDebugVal; HARNESS_RS_VIS_ALL = $mhDebugVal }
    [void](Invoke-HarnessRun -RunDir $prepRun -DllPath $prepDll -Adapter 'gpu' -Mode 'direct' -FrameCount 1 -OutFile (Join-Path $prepRun 'prewarm.rgba') -EnvVars $prepPrewarmEnv -StdoutLog (Join-Path $LogsDir 'cold_mh_prewarm.log') -Name 'mh_prep prewarm nanfree')
    $prepPrewarmCap = Get-CaptureSummary -Path (Join-Path $prepPrewarmLog 'capture.jsonl')
    Assert-True ($prepPrewarmCap.exists) 'mh_prep prewarm: no se creo capture.jsonl'
    Assert-True ($prepPrewarmCap.convert_events.Count -ge 1) 'mh_prep prewarm: no se registro ConvertMeshShader'
    Assert-True ($prepPrewarmCap.convert_events[0] -match 'ok=1') 'mh_prep prewarm: ConvertMeshShader no ok=1'
    Assert-True ($prepPrewarmCap.convert_events[0] -match 'nan_free=1') 'mh_prep prewarm: la reconversion no genero NanFreeFast (nan_free=0)'
    Assert-True ($prepPrewarmCap.convert_events[0] -match 'allow_fast=1') 'mh_prep prewarm: conversion no tuvo allow_fast=1'
    Assert-True ($prepPrewarmCap.convert_events[0] -match 'force_fallback=0') 'mh_prep prewarm: conversion no pidio FAST (force_fallback=1)'
    Assert-True ($prepPrewarmCap.convert_events[0] -match 'from_cache=0') 'mh_prep prewarm: no se reconvirtio el bundle cacheado sanitizado (from_cache=1)'
    Assert-True ($prepPrewarmCap.error_events -eq 0) 'mh_prep prewarm: registro error_events'

    $mk2Res = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --cache-root "{1}" --out "{2}" --mesh-group-id 1337{3}' -f $ScriptMakeRegistry, $prepCache, $prepRegistry, $regMultiFlag) -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'cold_mh_make_registry2.log') -Name 'bench_make_registry cold nanfree' -TimeoutMs 120000
    $regJson2 = Get-JsonFromLine -Text $mk2Res.StdOut -What 'bench_make_registry cold nanfree'
    Assert-True ([string]$regJson2.effective_decision -eq 'STATIC_FAST_PATH') 'registry NanFree no quedo STATIC_FAST_PATH'
    Assert-True ([int]$regJson2.entry_count -eq $PsoCount) "registry cold nanfree: entry_count=$($regJson2.entry_count) != PsoCount=$PsoCount"
    Assert-True (Test-Path $prepRegistry) "no se genero $prepRegistry (nanfree)"
    Assert-RegistryNanFreeFast -RegJson $regJson2 -What 'cold nanfree'
    Assert-RegistryFastAbi11 -RegJson $regJson2 -What 'cold nanfree'
    # Multi-PSO: el harness crea N PSOs (uno por variante PS); el registro contiene
    # una entrada por bundle con mesh_group_id 1337..1337+N-1. Solo se dibuja con
    # PSO[0], que puede corresponder a cualquiera de las entradas.
    $coldExpectedMgids = @(Get-RegistryMeshGroupIds -RegJson $regJson2)
    Assert-True ($coldExpectedMgids.Count -eq $PsoCount) "registry cold: mesh_group_ids esperados=$($coldExpectedMgids.Count) != PsoCount=$PsoCount"
    if ($PsoCount -eq 1) { Assert-True ($coldExpectedMgids -contains '1337') "registry cold: mesh_group_ids esperados no contiene 1337 ($($coldExpectedMgids -join ','))" }
    Copy-Item $prepRegistry (Join-Path $LogsDir 'mesh_registry.bin') -Force
    $prepWarmLog = Join-Path $prepRun 'logs\warmup_fast'
    New-Item -ItemType Directory -Force -Path $prepWarmLog | Out-Null
    $prepWarmEnv = Merge-Env -Base $baseEnv -Overrides @{ MESH_HYBRID_CACHE_DIR = $prepCache; MESH_HYBRID_LOG_DIR = $prepWarmLog; MESH_HYBRID_REGISTRY = $prepRegistry; MESH_HYBRID_CAPTURE = '1'; MESH_HYBRID_DUMP = '1'; MESH_HYBRID_D3D12_DEBUG = $mhDebugVal; HARNESS_RS_VIS_ALL = $mhDebugVal }
    [void](Invoke-HarnessRun -RunDir $prepRun -DllPath $prepDll -Adapter 'gpu' -Mode 'direct' -FrameCount 1 -OutFile (Join-Path $prepRun 'warmup.rgba') -EnvVars $prepWarmEnv -StdoutLog (Join-Path $LogsDir 'cold_mh_warmup.log') -Name 'mh_prep warmup fast')
    $prepWarmRsDir = Join-Path $prepWarmLog 'rs'
    $prepWarmShadersDir = Join-Path $prepWarmLog 'shaders'
    Assert-True (Test-Path $prepWarmRsDir) "mesh-hybrid fast cold warmup: falta directorio sidecars RS ($prepWarmRsDir)"
    Assert-True (Test-Path $prepWarmShadersDir) "mesh-hybrid fast cold warmup: falta directorio sidecars shaders ($prepWarmShadersDir)"
    $prepWarmPsFiles = @(Get-ChildItem $prepWarmShadersDir -Filter '*.ps.dxil' -File -ErrorAction SilentlyContinue)
    Assert-True ($prepWarmPsFiles.Count -ge 1) "mesh-hybrid fast cold warmup: no se volco ningun *.ps.dxil en $prepWarmShadersDir"
    $prepWarmRsFiles = @(Get-ChildItem $prepWarmRsDir -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -match '\.(compute|gfx|orig)\.bin$' })
    Assert-True ($prepWarmRsFiles.Count -ge 1) "mesh-hybrid fast cold warmup: no se volco ningun *.orig/gfx/compute.bin en $prepWarmRsDir"
    $prepWarmCap = Get-CaptureSummary -Path (Join-Path $prepWarmLog 'capture.jsonl')
    Assert-True ($prepWarmCap.exists) 'mesh-hybrid fast cold: no se creo capture.jsonl de warmup'
    Assert-True ($prepWarmCap.variant_fast_count -ge 1) 'mesh-hybrid fast cold warmup NO registro variant=FAST'
    Assert-True ($prepWarmCap.variant_fallback_count -eq 0) 'mesh-hybrid fast cold warmup registro variant=FALLBACK inesperadamente'
    Assert-True ($prepWarmCap.registry_loaded) 'mesh-hybrid fast cold warmup no cargo el registro'
    Assert-True ($prepWarmCap.pso_failed_events -eq 0) 'mesh-hybrid fast cold warmup registro pso_failed'
    Assert-True ($prepWarmCap.emulated_dispatches -ge 1) 'mesh-hybrid fast cold warmup no registro DispatchMesh emulado'
    Assert-True ($prepWarmCap.convert_events.Count -ge 1) 'mesh-hybrid fast cold warmup no registro ConvertMeshShader'
    Assert-True ($prepWarmCap.convert_events[0] -match 'ok=1') 'mesh-hybrid fast cold warmup: ConvertMeshShader no ok=1'
    Assert-True ($prepWarmCap.convert_events[0] -match 'from_cache=1') 'mesh-hybrid fast cold warmup no reutilizo el bundle cacheado NanFree'
    Assert-True ($prepWarmCap.convert_events[0] -match 'allow_fast=1' -and $prepWarmCap.convert_events[0] -match 'force_fallback=0') 'mesh-hybrid fast cold warmup no pidio FAST en ConvertMeshShader'
    Assert-True ($prepWarmCap.convert_events[0] -match 'nan_free=1') 'mesh-hybrid fast cold warmup no uso bundle NanFreeFast (nan_free=0)'
    Assert-True ($prepWarmCap.fast_abi11_evidence) ("mesh-hybrid fast cold warmup: falta evidencia ABI11 (index_r16=1 idx_size=2) en 'DispatchMesh emulado variant=FAST' (ver {0})" -f $prepWarmCap.path)
    $prepWarmFailed = @(Get-ChildItem (Join-Path $prepWarmLog 'failed') -File -ErrorAction SilentlyContinue)
    Assert-True ($prepWarmFailed.Count -eq 0) ("mesh-hybrid fast cold warmup tiene ficheros en failed/: {0}" -f (($prepWarmFailed | ForEach-Object { $_.Name }) -join ', '))
    $prepWarmCmpRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --compare "{1}" "{2}"' -f $ScriptReference, $refRgba, (Join-Path $prepRun 'warmup.rgba')) -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'cold_mh_warmup_compare.log') -Name 'mh_prep warmup compare'
    $prepWarmCmp = Get-JsonFromLine -Text $prepWarmCmpRes.StdOut -What 'mh_prep warmup compare'
    Assert-True ([bool]$prepWarmCmp.pass) ("mesh-hybrid fast cold warmup no coincide con referencia: big={0} cov={1}/{2}" -f $prepWarmCmp.big_pixels_gt2, $prepWarmCmp.coverage_test, $prepWarmCmp.coverage_reference)

    # --- mh_cold: bundle+registro, sin pso_cache.bin ---
    Write-Host '      [mh_cold] copiando bundle+registro (sin pso_cache.bin) ...'
    $mhColdRun = New-RunDirectory -Name 'mh_cold' -D3D12Core $agilityCore -Harness $HarnessExe
    $mhColdPayload = Copy-MhColdPayload -RunDir $mhColdRun -CacheRoot $prepCache -RegistryPath $prepRegistry
    $mhColdCache = $mhColdPayload.CacheRoot
    $mhColdRegistry = $mhColdPayload.Registry
    $mhColdCacheParent = Split-Path -Parent $mhColdCache
    $mhColdPsoCache = Join-Path $mhColdCacheParent 'pso_cache.bin'
    if (Test-Path -LiteralPath $mhColdPsoCache) { Remove-Item -LiteralPath $mhColdPsoCache -Force }

    # --- mh_prewarmed: mesh_warmer.exe -> pso_cache.bin ---
    Write-Host '      [mh_prewarmed] mesh_warmer.exe -> pso_cache.bin ...'
    $mhPreRun = New-RunDirectory -Name 'mh_prewarmed' -D3D12Core $agilityCore -Harness $HarnessExe
    $mhPrePayload = Copy-MhColdPayload -RunDir $mhPreRun -CacheRoot $prepCache -RegistryPath $prepRegistry
    $mhPreCache = $mhPrePayload.CacheRoot
    $mhPreRegistry = $mhPrePayload.Registry
    $mhPrePsoCache = Join-Path (Split-Path -Parent $mhPreCache) 'pso_cache.bin'
    $mhPrePipeLib = Join-Path (Split-Path -Parent $mhPreCache) 'pipeline_lib.bin'
    if (Test-Path -LiteralPath $mhPrePsoCache) { Remove-Item -LiteralPath $mhPrePsoCache -Force }
    if (Test-Path -LiteralPath $mhPrePipeLib) { Remove-Item -LiteralPath $mhPrePipeLib -Force }

    $warmerExe = Join-Path $mhOutDir 'mesh_warmer.exe'
    if (-not (Test-Path $warmerExe)) {
        Assert-True (-not $SkipBuild) "no existe $warmerExe y -SkipBuild esta activo"
        Write-Host '      mesh_warmer.exe ausente: compilando target mesh_warmer ...'
        if (-not (Test-Path (Join-Path $RepoRoot 'build\CMakeCache.txt'))) {
            Invoke-ProcOrThrow -FileName 'cmake.exe' -ArgLine '-B build -A x64' -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'configure_mesh_warmer.log') -Name 'cmake configure warmer' | Out-Null
        }
        Invoke-ProcOrThrow -FileName 'cmake.exe' -ArgLine '--build build --config Release --target mesh_warmer' -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'build_mesh_warmer.log') -Name 'cmake build mesh_warmer' -TimeoutMs 600000 | Out-Null
    }
    Assert-True (Test-Path $warmerExe) "no existe $warmerExe"
    foreach ($dep in @('dxcompiler.dll', 'dxil.dll')) {
        $dest = Join-Path $mhOutDir $dep
        if (-not (Test-Path $dest)) { Copy-Item (Join-Path $dxcBin $dep) $dest -Force }
        Assert-True (Test-Path $dest) "falta $dest junto a mesh_warmer.exe"
    }
    # Hito 5B (M-1): Agility 1.618.3 junto a mesh_warmer.exe para que el
    # CachedPSO use el mismo runtime que proxy/harness/sample.
    $warmerAgilityDir = Join-Path (Split-Path -Parent $warmerExe) 'D3D12'
    New-Item -ItemType Directory -Force -Path $warmerAgilityDir | Out-Null
    $warmerAgilityCore = Join-Path $warmerAgilityDir 'D3D12Core.dll'
    Copy-Item $agilityCore $warmerAgilityCore -Force
    Assert-True (Test-Path $warmerAgilityCore) "no se copio D3D12Core.dll a $warmerAgilityCore"
    if ($agilityLayers) { Copy-Item $agilityLayers (Join-Path $warmerAgilityDir 'D3D12SDKLayers.dll') -Force }
    $warmerLogDir = Join-Path $mhPreRun 'warmer_logs'
    New-Item -ItemType Directory -Force -Path $warmerLogDir | Out-Null
    $warmerReportPath = Join-Path $mhPreRun 'warmer_report.json'
    $warmerArgLine = '--registry "{0}" --cache-root "{1}" --log-dir "{2}" --report "{3}" --pso-cache "{4}" --pipeline-lib "{5}" --exe-name bench_harness.exe --rs-dir "{6}" --shaders-dir "{7}" --sdk-version 618 --sdk-path .\D3D12\' -f $mhPreRegistry, $mhPreCache, $warmerLogDir, $warmerReportPath, $mhPrePsoCache, $mhPrePipeLib, $prepWarmRsDir, $prepWarmShadersDir
    [void](Invoke-ProcOrThrow -FileName $warmerExe -ArgLine $warmerArgLine -WorkingDirectory $mhPreRun -EnvVars @{ MESH_HYBRID_PSO_CACHE = $null } -LogPath (Join-Path $LogsDir 'cold_mesh_warmer.log') -Name 'mesh_warmer pso cache' -TimeoutMs 600000)
    Assert-True (Test-Path $warmerReportPath) "mesh_warmer no genero reporte $warmerReportPath"
    $warmerRep = Get-Content -Raw -Path $warmerReportPath | ConvertFrom-Json
    $warmerNames = @($warmerRep.PSObject.Properties.Name)
    Assert-True ($warmerNames -contains 'psos_failed') 'warmer_report.json sin psos_failed'
    Assert-True ([int]$warmerRep.psos_failed -eq 0) ("mesh_warmer pso cache: psos_failed={0}" -f $warmerRep.psos_failed)
    Assert-True ($warmerNames -contains 'psos_compiled') 'warmer_report.json sin psos_compiled'
    Assert-True ([int]$warmerRep.psos_compiled -ge $PsoCount) ("mesh_warmer pso cache: psos_compiled={0} < PsoCount={1}" -f $warmerRep.psos_compiled, $PsoCount)
    if ($warmerNames -contains 'psos_total') {
        Assert-True ([int]$warmerRep.psos_total -ge $PsoCount) ("mesh_warmer pso cache: psos_total={0} < PsoCount={1}" -f $warmerRep.psos_total, $PsoCount)
    }
    Assert-True ($warmerNames -contains 'bundles_valid') 'warmer_report.json sin bundles_valid'
    Assert-True ([int]$warmerRep.bundles_valid -ge $PsoCount) ("mesh_warmer pso cache: bundles_valid={0} < PsoCount={1}" -f $warmerRep.bundles_valid, $PsoCount)
    Assert-True ($warmerNames -contains 'pso_cache_written') 'warmer_report.json sin pso_cache_written (mesh_warmer sin soporte CachedPSO?)'
    Assert-True ([bool]$warmerRep.pso_cache_written) ("mesh_warmer no escribio pso_cache.bin (written={0}, error={1})" -f $warmerRep.pso_cache_written, $warmerRep.pso_cache_error)
    Assert-True ($warmerNames -contains 'pso_cache_entries') 'warmer_report.json sin pso_cache_entries'
    Assert-True ([int]$warmerRep.pso_cache_entries -ge $PsoCount) ("pso_cache_entries={0} < PsoCount={1}" -f $warmerRep.pso_cache_entries, $PsoCount)
    $psoSrc = $null
    if ($warmerNames -contains 'pso_cache_path' -and $warmerRep.pso_cache_path) {
        $rp = [string]$warmerRep.pso_cache_path
        $cands = @($rp)
        if (-not [System.IO.Path]::IsPathRooted($rp)) {
            $cands += @((Join-Path $mhPreRun $rp), (Join-Path $RepoRoot $rp))
        }
        foreach ($cand in $cands) {
            if ($cand -and (Test-Path -LiteralPath $cand)) { $psoSrc = (Resolve-Path -LiteralPath $cand).Path; break }
        }
    }
    if (-not $psoSrc -and (Test-Path -LiteralPath $mhPrePsoCache)) { $psoSrc = (Resolve-Path -LiteralPath $mhPrePsoCache).Path }
    if (-not $psoSrc) {
        $foundPso = @(Get-ChildItem -Path $mhPreRun -Recurse -Filter 'pso_cache.bin' -File -ErrorAction SilentlyContinue | Select-Object -First 1)
        if ($foundPso.Count -ge 1) { $psoSrc = $foundPso[0].FullName }
    }
    Assert-True ($null -ne $psoSrc) "no se encontro pso_cache.bin generado por mesh_warmer (report=$warmerReportPath)"
    if ($psoSrc -ine $mhPrePsoCache) {
        Copy-Item -LiteralPath $psoSrc -Destination $mhPrePsoCache -Force
    }
    Assert-True (Test-Path -LiteralPath $mhPrePsoCache) "no existe $mhPrePsoCache tras copiar pso_cache.bin"
    Write-Host ("      pso_cache.bin: {0} (entries={1})" -f $mhPrePsoCache, $warmerRep.pso_cache_entries)
    if ($warmerNames -contains 'pipeline_lib_written') {
        Write-Host ("      pipeline_lib.bin: written={0} entries={1} bytes={2} err={3}" -f $warmerRep.pipeline_lib_written, $warmerRep.pipeline_lib_entries, $warmerRep.pipeline_lib_bytes, $warmerRep.pipeline_lib_error)
    }
    $mhColdDefs = @(
        [pscustomobject]@{
            Name = 'mh_prewarmed'
            Label = 'mesh-hybrid FAST ABI11 con CachedPSO (mesh_warmer pso_cache.bin)'
            ExpectedVariant = 'FAST'
            RunDir = $mhPreRun
            CacheRoot = $mhPreCache
            Registry = $mhPreRegistry
            PsoCache = $mhPrePsoCache
            UsePsoCache = $true
        },
        [pscustomobject]@{
            Name = 'mh_cold'
            Label = 'mesh-hybrid FAST ABI11 sin pso_cache.bin (referencia CachedPSO off)'
            ExpectedVariant = 'FAST'
            RunDir = $mhColdRun
            CacheRoot = $mhColdCache
            Registry = $mhColdRegistry
            PsoCache = $null
            UsePsoCache = $false
        }
    )
    foreach ($cfg in $mhColdDefs) {
        $name = $cfg.Name
        Write-Host ("      [{0}] midiendo {1} repeticiones en procesos frescos (cold) ..." -f $name, $Repeats)
        $run = $cfg.RunDir
        $dll = Join-Path $run 'd3d12.dll'
        $reps = New-Object System.Collections.ArrayList
        $psoLogSeen = $false
        $psoLogLoaded = $false
        $psoLogHits = 0
        $psoLogRejected = 0
        $psoLogIgnored = 0
        $psoLogLines = New-Object System.Collections.Generic.List[string]
        $psoLogErrors = New-Object System.Collections.Generic.List[string]
        for ($rep = 1; $rep -le $Repeats; $rep++) {
            $outRgba = Join-Path $run ("cold_rep{0}.rgba" -f $rep)
            $stdoutLog = Join-Path $LogsDir ("{0}_cold_rep{1}.harness.log" -f $name, $rep)
            $repLogDir = Join-Path $run ("logs\cold_rep{0}" -f $rep)
            if (Test-Path $repLogDir) { Remove-Item $repLogDir -Recurse -Force }
            New-Item -ItemType Directory -Force -Path $repLogDir | Out-Null
            $envOver = @{}
            $envOver['MESH_HYBRID_CAPTURE'] = $null
            $envOver['MESH_HYBRID_DUMP'] = $null
            $envOver['MESH_HYBRID_CACHE_DIR'] = $cfg.CacheRoot
            $envOver['MESH_HYBRID_LOG_DIR'] = $repLogDir
            $envOver['MESH_HYBRID_REGISTRY'] = $cfg.Registry
            if ($cfg.UsePsoCache) { $envOver['MESH_HYBRID_PSO_CACHE'] = $cfg.PsoCache; $envOver['MESH_HYBRID_PIPELINE_LIB'] = $mhPrePipeLib } else { $envOver['MESH_HYBRID_PSO_CACHE'] = $null; $envOver['MESH_HYBRID_PIPELINE_LIB'] = $null }
            $envOver['MESH_HYBRID_D3D12_DEBUG'] = $mhDebugVal
            $envOver['HARNESS_RS_VIS_ALL'] = $mhDebugVal
            $runEnv = Merge-Env -Base $baseEnv -Overrides $envOver
            $hres = Invoke-HarnessRun -RunDir $run -DllPath $dll -Adapter 'gpu' -Mode 'cold' -FrameCount 1 -OutFile $outRgba -EnvVars $runEnv -StdoutLog $stdoutLog -Name ("{0} cold rep{1}" -f $name, $rep) -TimeoutMs 600000
            $hj = $hres.Json
            Assert-True ([string]$hj.mode -eq 'cold') "$name rep$rep no reporto mode=cold"
            Assert-True ([int]$hj.grid_x -eq $gridX -and [int]$hj.grid_y -eq $gridY) "$name rep$rep grid=$($hj.grid_x)x$($hj.grid_y) != ${gridX}x${gridY}"
            Assert-True ([int]$hj.covered_pixels -eq $refCovered) "harness $name cold rep$rep covered=$($hj.covered_pixels) != ref=$refCovered"
            foreach ($k in @('pso_create_ms', 'pso_count', 'pso_create_ms_per_pso', 'pso_create_ms_each', 'record_ms', 'first_frame_ms', 'first_dispatch_gpu_ms', 'pixel_hash')) {
                Assert-True ($hj.PSObject.Properties.Name -contains $k) "harness $name cold rep$rep JSON sin $k"
            }
            Assert-True ([int]$hj.pso_count -eq $PsoCount) "harness $name cold rep$rep pso_count=$($hj.pso_count) != PsoCount=$PsoCount"
            if ($enableD3D12Debug) {
                Assert-True ([int]$hj.d3d12_infoqueue_errors -eq 0) ("harness $name cold rep$rep d3d12_infoqueue_errors=$($hj.d3d12_infoqueue_errors)")
                Assert-True ([int]$hj.d3d12_infoqueue_warnings -eq 0) ("harness $name cold rep$rep d3d12_infoqueue_warnings=$($hj.d3d12_infoqueue_warnings)")
            }
            Assert-True (@($hj.pso_create_ms_each).Count -eq $PsoCount) "harness $name cold rep$rep pso_create_ms_each tiene $(@($hj.pso_create_ms_each).Count) elementos != PsoCount=$PsoCount"
            if ($PsoCount -eq 1) { Assert-True ([Math]::Abs([double]$hj.pso_create_ms_per_pso - [double]$hj.pso_create_ms) -le 1e-6) "harness $name cold rep$rep pso_create_ms_per_pso != pso_create_ms con PsoCount=1" }
            $cmpLog = Join-Path $LogsDir ("{0}_cold_rep{1}.compare.log" -f $name, $rep)
            $cmpRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --compare "{1}" "{2}"' -f $ScriptReference, $refRgba, $outRgba) -WorkingDirectory $RepoRoot -LogPath $cmpLog -Name ("{0} cold rep{1} compare" -f $name, $rep)
            $cmp = Get-JsonFromLine -Text $cmpRes.StdOut -What ("{0} cold rep{1} compare" -f $name, $rep)
            if (-not [bool]$cmp.pass) {
                throw ("MISMATCH {0} cold rep{1}: big>2={2} diff={3} max_delta={4} cov={5}/{6} (ref={7}, raw={8}, log={9})" -f $name, $rep, $cmp.big_pixels_gt2, $cmp.differing_pixels, $cmp.max_channel_delta, $cmp.coverage_test, $cmp.coverage_reference, $refKind, $outRgba, $cmpLog)
            }
            $capPath = Join-Path $repLogDir 'capture.jsonl'
            $cap = Get-CaptureSummary -Path $capPath
            Assert-True ($cap.exists) "mesh-hybrid $name cold rep$rep no genero $capPath"
            Assert-True ($cap.variant_fast_count -ge 1) "mesh-hybrid $name cold rep$rep NO registro variant=FAST"
            Assert-True ($cap.variant_fallback_count -eq 0) "mesh-hybrid $name cold rep$rep registro variant=FALLBACK inesperado"
            $regPathRep = [string]$cap.session_registry_path
            $regPathExpected = [string]$cfg.Registry
            Assert-True ($regPathRep -and ($regPathRep -ieq $regPathExpected)) "mesh-hybrid $name cold rep$rep no uso el mesh_registry.bin esperado (esperado=$regPathExpected, session=$regPathRep)"
            # Hito 9: con TopologyCache auto (defecto) la linea FAST es
            # 'topo_cache=hit/miss' y no incluye mesh_group_id; el registro usado ya
            # se valida via session_registry_path.
            $capTopoTouches = [int]$cap.topo_cache_hits + [int]$cap.topo_cache_misses
            if ($PsoCount -eq 1) {
                Assert-True (($cap.variant_group_ids -contains '1337') -or ($capTopoTouches -ge 1)) "mesh-hybrid $name cold rep$rep no uso mesh_group_id=1337 ni topo_cache (observados: $($cap.variant_group_ids -join ','))"
            } else {
                # Multi-PSO: el harness crea N PSOs (uno por variante PS) y solo dibuja
                # con PSO[0], que puede corresponder a cualquier entrada del registro.
                $obsMgids = @($cap.variant_group_ids)
                if ($obsMgids.Count -ge 1) {
                    if ($coldExpectedMgids.Count -ge 1) {
                        $matchedMgids = @($obsMgids | Where-Object { $coldExpectedMgids -contains $_ })
                        Assert-True ($matchedMgids.Count -ge 1) "mesh-hybrid $name cold rep$rep mesh_group_id observado ($($obsMgids -join ',')) fuera del registro (esperados: $($coldExpectedMgids -join ','))"
                    }
                } else {
                    Assert-True ($capTopoTouches -ge 1) "mesh-hybrid $name cold rep$rep no registro ningun mesh_group_id ni topo_cache (observados: ninguno)"
                }
            }
            Assert-True ($cap.pso_failed_events -eq 0) "mesh-hybrid $name cold rep$rep registro pso_failed"
            Assert-True ($cap.fast_abi11_evidence) ("mesh-hybrid {0} cold rep{1}: falta evidencia ABI11 (index_r16=1 idx_size=2) en 'DispatchMesh emulado variant=FAST' (ver {2})" -f $name, $rep, $capPath)
            $failedFiles = @(Get-ChildItem (Join-Path $repLogDir 'failed') -File -ErrorAction SilentlyContinue)
            Assert-True ($failedFiles.Count -eq 0) ("mesh-hybrid {0} cold rep{1} tiene ficheros en failed/: {2}" -f $name, $rep, (($failedFiles | ForEach-Object { $_.Name }) -join ', '))
            $psoInfo = Get-PsoCacheLogInfo -Path $capPath
            if ($psoInfo.seen) {
                $psoLogSeen = $true
                foreach ($pl in $psoInfo.lines) { if ($psoLogLines.Count -lt 40) { $psoLogLines.Add($pl) } }
                foreach ($pe in $psoInfo.error_lines) { if ($psoLogErrors.Count -lt 20) { $psoLogErrors.Add($pe) } }
            }
            if ($psoInfo.loaded) { $psoLogLoaded = $true }
            $psoLogHits += [int]$psoInfo.hit_count
            $psoLogRejected += [int]$psoInfo.rejected_count
            $psoLogIgnored += [int]$psoInfo.ignored_count
            if ($cfg.UsePsoCache) {
                Assert-True ($psoInfo.seen) ("{0} cold rep{1}: capture.jsonl sin diagnostico pso_cache (ver {2})" -f $name, $rep, $capPath)
                Assert-True ($psoInfo.error_lines.Count -eq 0) ("{0} cold rep{1}: log diagnostico pso_cache indica error: {2}" -f $name, $rep, ($psoInfo.error_lines -join ' | '))
                Assert-True ($psoInfo.loaded) ("{0} cold rep{1}: log pso_cache sin 'emu: pso_cache cargado' (ver {2})" -f $name, $rep, $capPath)
                Assert-True ([int]$psoInfo.hit_count -ge 1) ("{0} cold rep{1}: log pso_cache sin 'emu: pso_cache hit' (ver {2})" -f $name, $rep, $capPath)
                Assert-True ([int]$psoInfo.rejected_count -eq 0) ("{0} cold rep{1}: log pso_cache con {2} 'rechazado' (ver {3})" -f $name, $rep, $psoInfo.rejected_count, $capPath)
                Assert-True ([int]$psoInfo.ignored_count -eq 0) ("{0} cold rep{1}: log pso_cache con {2} 'ignorado' (ver {3})" -f $name, $rep, $psoInfo.ignored_count, $capPath)
            }
            $rec = [ordered]@{
                rep = $rep
                pso_count = [int]$hj.pso_count
                pso_create_ms = [double]$hj.pso_create_ms
                pso_create_ms_per_pso = [double]$hj.pso_create_ms_per_pso
                pso_create_ms_each = @($hj.pso_create_ms_each | ForEach-Object { [double]$_ })
                record_ms = [double]$hj.record_ms
                first_frame_ms = [double]$hj.first_frame_ms
                first_dispatch_gpu_ms = [double]$hj.first_dispatch_gpu_ms
                cpu_ms_total = [double]$hj.cpu_ms_total
                wall_ms_total = [double]$hj.wall_ms_total
                pixel_hash = [string]$hj.pixel_hash
                covered_pixels = [int]$hj.covered_pixels
                covered_pixels_total = [int]$hj.pixels_total
                MeshShaderTier = [int]$hj.MeshShaderTier
                HighestShaderModel = [string]$hj.HighestShaderModel
                adapter = [string]$hj.adapter
                adapter_name = [string]$hj.adapter_name
                rgba = $outRgba
                harness_log = $stdoutLog
                harness_json = [System.IO.Path]::ChangeExtension($stdoutLog, '.json')
                compare_log = $cmpLog
                compare = $cmp
                pso_cache_log_seen = [bool]$psoInfo.seen
                pso_cache_loaded = [bool]$psoInfo.loaded
                pso_cache_hits = [int]$psoInfo.hit_count
                pso_cache_rejected = [int]$psoInfo.rejected_count
                pso_cache_ignored = [int]$psoInfo.ignored_count
                variant_fast_count = [int]$cap.variant_fast_count
                fast_abi11_evidence = [bool]$cap.fast_abi11_evidence
            }
            [void]$reps.Add($rec)
            Write-Host ("      rep{0} {1,-14} pso_count={2} pso_create={3,8:F2} ms (per_pso={4,7:F3}) record={5,7:F2} ms first_frame={6,8:F2} ms first_disp_gpu={7,7:F3} ms hash={8}" -f $rep, $name, $hj.pso_count, $hj.pso_create_ms, $hj.pso_create_ms_per_pso, $hj.record_ms, $hj.first_frame_ms, $hj.first_dispatch_gpu_ms, $hj.pixel_hash)
        }
        $coldConfigs[$name] = [pscustomobject]@{
            Name = $name
            Label = $cfg.Label
            Kind = 'meshhybrid'
            ExpectedVariant = $cfg.ExpectedVariant
            RunDir = $run
            Dll = $dll
            CacheRoot = $cfg.CacheRoot
            RegistryPath = $cfg.Registry
            PsoCachePath = $cfg.PsoCache
            PsoCacheLogSeen = $psoLogSeen
            PsoCacheLogLoaded = [bool]$psoLogLoaded
            PsoCacheLogHits = [int]$psoLogHits
            PsoCacheLogRejected = [int]$psoLogRejected
            PsoCacheLogIgnored = [int]$psoLogIgnored
            PsoCacheLogLines = @($psoLogLines)
            PsoCacheLogErrors = @($psoLogErrors)
            RegistrySummary = $regJson2
            WarmupCapture = $prepWarmCap
            WarmerReport = $(if ($name -eq 'mh_prewarmed') { $warmerRep } else { $null })
            PrewarmCapture = $prepPrewarmCap
            Reps = $reps
        }
    }
    Write-Host "[7/7] Agregando resultados ColdStart ..."
    $coldOrder = @('meshemu_cold', 'mh_prewarmed', 'mh_cold')
    $coldOut = [ordered]@{}
    foreach ($name in $coldOrder) {
        $st = $coldConfigs[$name]
        $reps = @($st.Reps)
        Assert-True ($reps.Count -eq $Repeats) "config $name tiene $($reps.Count) reps != $Repeats"
        $psoVals = @($reps | ForEach-Object { [double]$_.pso_create_ms })
        $psoPerPsoVals = @($reps | ForEach-Object { [double]$_.pso_create_ms_per_pso })
        $recordVals = @($reps | ForEach-Object { [double]$_.record_ms })
        $frameVals = @($reps | ForEach-Object { [double]$_.first_frame_ms })
        $dispVals = @($reps | ForEach-Object { [double]$_.first_dispatch_gpu_ms })
        $hashes = @($reps | ForEach-Object { [string]$_.pixel_hash } | Select-Object -Unique)
        $allIdentical = @($reps | Where-Object { -not [bool]$_.compare.identical }).Count -eq 0
        $allPass = @($reps | Where-Object { -not [bool]$_.compare.pass }).Count -eq 0
        $maxDiff = 0
        $maxDelta = 0
        $maxBig = 0
        foreach ($r in $reps) {
            if ([int]$r.compare.differing_pixels -gt $maxDiff) { $maxDiff = [int]$r.compare.differing_pixels }
            if ([int]$r.compare.max_channel_delta -gt $maxDelta) { $maxDelta = [int]$r.compare.max_channel_delta }
            if ([int]$r.compare.big_pixels_gt2 -gt $maxBig) { $maxBig = [int]$r.compare.big_pixels_gt2 }
        }
        $variants = [ordered]@{}
        if ($st.Kind -eq 'meshemu') {
            $variants['conversion_mode'] = $st.ConversionMode
            $variants['conversion_log'] = $st.ConversionLog
        } else {
            $variants['expected'] = $st.ExpectedVariant
            $variants['warmup_capture'] = $st.WarmupCapture
            $variants['registry'] = $st.RegistrySummary
            $variants['prewarm_capture'] = $st.PrewarmCapture.path
            $variants['pso_cache_path'] = $st.PsoCachePath
            $variants['pso_cache_log_seen'] = [bool]$st.PsoCacheLogSeen
            $variants['pso_cache_log_loaded'] = [bool]$st.PsoCacheLogLoaded
            $variants['pso_cache_log_hits'] = [int]$st.PsoCacheLogHits
            $variants['pso_cache_log_rejected'] = [int]$st.PsoCacheLogRejected
            $variants['pso_cache_log_ignored'] = [int]$st.PsoCacheLogIgnored
            $variants['pso_cache_log_lines'] = @($st.PsoCacheLogLines)
            $variants['pso_cache_log_errors'] = @($st.PsoCacheLogErrors)
            if ($null -ne $st.WarmerReport) { $variants['warmer_report'] = $st.WarmerReport }
        }
        $coldOut[$name] = [ordered]@{
            label = $st.Label
            proxy = $(if ($st.Kind -eq 'meshemu') { 'refs/MeshEmu ' + $meshemuVersion + ' (ABI v10)' } else { 'mesh-hybrid build/bin/Release/d3d12.dll' })
            expected_variant = $st.ExpectedVariant
            variant_verified = $true
            variant_evidence = $variants
            pso_count = $PsoCount
            run_dir = $st.RunDir
            repeats = $reps
            aggregate = [ordered]@{
                n = $Repeats
                pso_count = $PsoCount
                pso_create_ms = Get-Stats $psoVals
                pso_create_ms_per_pso = Get-Stats $psoPerPsoVals
                record_ms = Get-Stats $recordVals
                first_frame_ms = Get-Stats $frameVals
                first_dispatch_gpu_ms = Get-Stats $dispVals
                delta_vs_meshemu_cold_pct = [ordered]@{ pso_create_ms = $null; pso_create_ms_per_pso = $null; record_ms = $null; first_frame_ms = $null; first_dispatch_gpu_ms = $null }
                delta_vs_mh_cold_pct = [ordered]@{ pso_create_ms = $null; pso_create_ms_per_pso = $null; record_ms = $null; first_frame_ms = $null; first_dispatch_gpu_ms = $null }
            }
            pixel_match = [ordered]@{
                reference_kind = $refKind
                reference_rgba = $refRgba
                reference_hash = $refHash
                selected_reference_covered = $refCovered
                pass_all = $allPass
                identical_all = $allIdentical
                differing_pixels_max = $maxDiff
                max_channel_delta = $maxDelta
                big_pixels_gt2_max = $maxBig
                test_hashes = @($hashes)
            }
            logs = [ordered]@{
                run_dir = $st.RunDir
                per_rep_logs = @($reps | ForEach-Object { $_.harness_log })
                per_rep_compare_logs = @($reps | ForEach-Object { $_.compare_log })
            }
        }
    }
    $coldMetrics = @('pso_create_ms', 'pso_create_ms_per_pso', 'record_ms', 'first_frame_ms', 'first_dispatch_gpu_ms')
    foreach ($m in $coldMetrics) {
        $baseMe = [double]$coldOut['meshemu_cold'].aggregate[$m].median
        $baseMh = [double]$coldOut['mh_cold'].aggregate[$m].median
        foreach ($name in $coldOrder) {
            $v = [double]$coldOut[$name].aggregate[$m].median
            if ($baseMe -gt 0) { $coldOut[$name].aggregate.delta_vs_meshemu_cold_pct[$m] = [Math]::Round(($v - $baseMe) / $baseMe * 100.0, 3) }
            if ($baseMh -gt 0) { $coldOut[$name].aggregate.delta_vs_mh_cold_pct[$m] = [Math]::Round(($v - $baseMh) / $baseMh * 100.0, 3) }
        }
    }
    $osInfo = Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue
    $results = [ordered]@{
        schema = 'mesh-hybrid-bench-v1'
        benchmark_mode = $Mode
        grid_x = $gridX
        grid_y = $gridY
        generated_at_utc = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
        host = [ordered]@{
            computer = $env:COMPUTERNAME
            os_caption = $(if ($osInfo) { [string]$osInfo.Caption } else { '' })
            os_version = $(if ($osInfo) { [string]$osInfo.Version } else { [System.Environment]::OSVersion.VersionString })
            os_build = $(if ($osInfo) { [string]$osInfo.BuildNumber } else { '' })
            powershell = $PSVersionTable.PSVersion.ToString()
            gpu = $gpuCaps.adapter_name
            gpu_caps_real = $gpuCaps
            warp_caps_real = $warpCaps
        }
        environment = [ordered]@{
            dxc_bin = $dxcBin
            dxc_version = $dxcVersion
            agility_d3d12core = [ordered]@{ path = $agilityCore; version = $agilityCoreVersion; sdk_version = 618 }
            meshemu_version = $meshemuVersion
            meshemu_proxy_sha256 = (Get-Sha256Hex $meshemuProxyDll)
            mesh_hybrid_dll = $mhDll
            mesh_hybrid_dll_sha256 = $mhDllSha
            mesh_warmer = $warmerExe
            mesh_warmer_sha256 = (Get-Sha256Hex $warmerExe)
            bench_harness = $HarnessExe
            bench_harness_sha256 = (Get-Sha256Hex $HarnessExe)
            shader_ms_game_sha256 = (Get-Sha256Hex (Join-Path $ShadersDir 'ms_game.dxil'))
            shader_ps_simple_sha256 = (Get-Sha256Hex (Join-Path $ShadersDir 'ps_simple.dxil'))
            pso_cache = $mhPrePsoCache
            pso_cache_sha256 = (Get-Sha256Hex $mhPrePsoCache)
        }
        workload = [ordered]@{
            scene = $sceneDesc
            grid_x = $gridX
            grid_y = $gridY
            shader = ('ms_game.hlsl (HARNESS_MS_GAME=1) + ps_simple.hlsl' + $(if ($PsoCount -gt 1) { ' + ps_simple_<i>.dxil (i=1..N-1, mismo color)' } else { '' }))
            pso_count = $PsoCount
            mode = 'cold: 1 frame per fresh process, no warmup; pso_create_ms + record_ms + first_frame_ms + first_dispatch_gpu_ms'
            frames_per_process = 1
            repeats = $Repeats
            root_signature = 'b0: 5 dwords (MESH); b1: 1 dword index_size=4 (MESH); DENY_* flags'
            metric_definitions = [ordered]@{
                pso_count = 'N PSOs created per cold process (HARNESS_PSO_COUNT=$PsoCount); only PSO[0] is drawn'
                pso_create_ms = 'wall time of N ID3D12Device::CreatePipelineState calls in the cold process (steady_clock, TOTAL ms)'
                pso_create_ms_per_pso = 'pso_create_ms / N (mean PSO creation time)'
                pso_create_ms_each = 'per-PSO creation wall time array (N entries, creation order)'
                record_ms = 'command list recording time from the first command through Close() (ms)'
                first_frame_ms = 'wall time from ExecuteCommandLists until the fence completes the frame (submit + GPU wait, ms)'
                first_dispatch_gpu_ms = 'D3D12 timestamp delta around the single DispatchMesh (0 if timestamps unavailable)'
                delta_pct = '(config_median - baseline_median) / baseline_median * 100; negative = faster than baseline'
            }
        }
        reference = [ordered]@{
            selected_kind = $refKind
            reference_rgba = $refRgba
            reference_hash = $refHash
            reference_covered_pixels = $refCovered
            cpu_reference = $cpuRefJson
            warp = $warpRef
        }
        configs = $coldOut
        commands = @($script:CommandHistory)
    }
    $resultsJson = $results | ConvertTo-Json -Depth 20
    Write-LogFile -Path $ResultsPath -Text $resultsJson
    $summaryLines = New-Object System.Collections.Generic.List[string]
    $summaryLines.Add('=== mesh-hybrid benchmark results (ColdStart) ===')
    $summaryLines.Add(("GPU: {0} | real MeshShaderTier={1} | HighestShaderModel={2} | WARP MeshShaderTier={3}" -f $gpuCaps.adapter_name, $gpuCaps.MeshShaderTier, $gpuCaps.HighestShaderModel, $warpCaps.MeshShaderTier))
    $summaryLines.Add(("Mode: ColdStart | Workload: {0} | ms_game.hlsl (HARNESS_MS_GAME=1) + ps_simple.hlsl | cold 1 frame/proceso fresco | repeats={1} (procesos frescos)" -f $workloadSummary, $Repeats))
    $summaryLines.Add(("PSO count per process: {0} (HARNESS_PSO_COUNT; pso_create_ms es el TOTAL de los {0} PSOs; solo se dibuja con PSO[0])" -f $PsoCount))
    $summaryLines.Add(("Reference pixels: {0} (hash={1}, covered={2})" -f $refKind, $refHash, $refCovered))
    if (-not $warpAvailable) { $summaryLines.Add(("NOTE: WARP reference unavailable -> {0}" -f $warpRef.reason)) }
    $summaryLines.Add('')
    $header = '{0,-15} {1,-15} {2,11} {3,17} {4,11} {5,17} {6,11} {7,17} {8,11} {9}' -f 'config', 'variant', 'pso_med', 'pso_mean+-std', 'frame_med', 'frame_mean+-std', 'gpu_med', 'gpu_mean+-std', 'rec_med', 'pixel_match'
    $summaryLines.Add($header)
    $summaryLines.Add(('-' * 180))
    foreach ($name in $coldOrder) {
        $c = $coldOut[$name]
        $agg = $c.aggregate
        $pm = $c.pixel_match
        $pixTxt = 'PASS'
        if (-not $pm.pass_all) { $pixTxt = 'FAIL' }
        elseif (-not $pm.identical_all) { $pixTxt = ('PASS(d={0},max={1})' -f $pm.differing_pixels_max, $pm.max_channel_delta) }
        else { $pixTxt = 'PASS(exact)' }
        $variantShort = $c.expected_variant
        if ($name -eq 'meshemu_cold') { $variantShort = 'VS-mode' }
        elseif ($name -eq 'mh_prewarmed') { $variantShort = 'FAST+CachedPSO' }
        elseif ($name -eq 'mh_cold') { $variantShort = 'FAST' }
        $psoS = $agg.pso_create_ms
        $ffS = $agg.first_frame_ms
        $gpuS = $agg.first_dispatch_gpu_ms
        $recS = $agg.record_ms
        $line = '{0,-15} {1,-15} {2,11:F3} {3,17} {4,11:F3} {5,17} {6,11:F3} {7,17} {8,11:F3} {9}' -f $name, $variantShort, [double]$psoS.median, ('{0:F3}+-{1:F3}' -f [double]$psoS.mean, [double]$psoS.std), [double]$ffS.median, ('{0:F3}+-{1:F3}' -f [double]$ffS.mean, [double]$ffS.std), [double]$gpuS.median, ('{0:F3}+-{1:F3}' -f [double]$gpuS.mean, [double]$gpuS.std), [double]$recS.median, $pixTxt
        $summaryLines.Add($line)
    }
    $summaryLines.Add('')
    $summaryLines.Add(("PSO creation detail (pso_count={0}):" -f $PsoCount))
    foreach ($name in $coldOrder) {
        $agg = $coldOut[$name].aggregate
        $each0 = @($coldOut[$name].repeats[0].pso_create_ms_each | ForEach-Object { '{0:F3}' -f [double]$_ }) -join ','
        $summaryLines.Add(('  {0,-15} total_med={1,8:F3} ms per_pso_med={2,8:F3} ms each_rep1=[{3}]' -f $name, [double]$agg.pso_create_ms.median, [double]$agg.pso_create_ms_per_pso.median, $each0))
    }
    $summaryLines.Add('')
    $summaryLines.Add('Deltas vs meshemu_cold (median %, negative = faster than meshemu_cold):')
    foreach ($name in $coldOrder) {
        $d = $coldOut[$name].aggregate.delta_vs_meshemu_cold_pct
        $summaryLines.Add(('  {0,-15} pso_create_ms={1}% pso_create_ms_per_pso={2}% record_ms={3}% first_frame_ms={4}% first_dispatch_gpu_ms={5}%' -f $name, $d['pso_create_ms'], $d['pso_create_ms_per_pso'], $d['record_ms'], $d['first_frame_ms'], $d['first_dispatch_gpu_ms']))
    }
    $summaryLines.Add('CachedPSO gain: mh_prewarmed vs mh_cold (median %, negative = faster with pso_cache.bin):')
    $dg = $coldOut['mh_prewarmed'].aggregate.delta_vs_mh_cold_pct
    $summaryLines.Add(('  mh_prewarmed vs mh_cold: pso_create_ms={0}% record_ms={1}% first_frame_ms={2}% first_dispatch_gpu_ms={3}%' -f $dg['pso_create_ms'], $dg['record_ms'], $dg['first_frame_ms'], $dg['first_dispatch_gpu_ms']))
    $summaryLines.Add('')
    $summaryLines.Add(("Configs verified: " + (($coldOrder | ForEach-Object { '{0}({1})' -f $_, $coldOut[$_].expected_variant }) -join ', ')))
    $summaryLines.Add(("Results JSON: {0}" -f $ResultsPath))
    $summaryLines.Add(("Logs: {0}" -f $LogsDir))
    $summaryLines.Add(("Artifacts: {0}" -f $BenchRoot))
    $summaryText = $summaryLines -join "`r`n"
    Write-LogFile -Path (Join-Path $BenchRoot 'summary.txt') -Text ($summaryText + "`r`n")
    Write-Host ''
    Write-Host $summaryText

    Assert-True (Test-Path $ResultsPath) "no se escribio $ResultsPath"
    $parsed = Get-Content -Raw $ResultsPath | ConvertFrom-Json
    Assert-True ([string]$parsed.benchmark_mode -eq $Mode) "results.json sin benchmark_mode=$Mode"
    Assert-True ($null -ne $parsed.configs.meshemu_cold) 'results.json sin config meshemu_cold'
    Assert-True ($null -ne $parsed.configs.mh_prewarmed) 'results.json sin config mh_prewarmed'
    Assert-True ($null -ne $parsed.configs.mh_cold) 'results.json sin config mh_cold'
    Assert-True ([int]$parsed.configs.mh_cold.pso_count -eq $PsoCount) "results.json mh_cold.pso_count=$($parsed.configs.mh_cold.pso_count) != PsoCount=$PsoCount"
    Assert-True ([int]$parsed.configs.mh_prewarmed.pso_count -eq $PsoCount) "results.json mh_prewarmed.pso_count=$($parsed.configs.mh_prewarmed.pso_count) != PsoCount=$PsoCount"
    Assert-True ([int]$parsed.configs.meshemu_cold.pso_count -eq $PsoCount) "results.json meshemu_cold.pso_count=$($parsed.configs.meshemu_cold.pso_count) != PsoCount=$PsoCount"
    Write-Host ''
    Write-Host 'run_benchmark.ps1: OK'
    return
}

# ---------------------------------------------------------------------------
# 3) Prepare the 4 configurations (warmup/conversion/bundle/registry)
# ---------------------------------------------------------------------------
Write-Host "[5/7] Preparando configuraciones (conversion/bundle/registro) ..."
$configOrder = @('meshemu_vs', 'meshemu_fallback', 'mh_fallback', 'mh_fast', 'mh_fast_dynamic')
if ($isIndirectMode) { $configOrder = @('mh_fallback', 'mh_fast') }
if ($isMultiDispatchMode) { $configOrder = @('mh_fast_nofusion', 'mh_fast_dynamic', 'mh_fast') }
$configStates = @{}

# --- MeshEmu configs (VS mode and forced fallback) ---
# Indirect/MultiDispatch solo comparan las configs mesh-hybrid.
if (-not $isIndirectMode -and -not $isMultiDispatchMode) {
foreach ($cfg in @(
        @{ Name = 'meshemu_vs'; ForceFallback = $false; Label = 'MeshEmu v0.3.1 VS mode (ABI v10)'; ExpectMode = 'VS mode' },
        @{ Name = 'meshemu_fallback'; ForceFallback = $true; Label = 'MeshEmu v0.3.1 FALLBACK (MESHEMU_NO_VS_MODE=1)'; ExpectMode = 'fallback' }
    )) {
    $name = $cfg.Name
    Write-Host ("      [{0}] copia + generacion dump + conversion ..." -f $name)
    $run = New-RunDirectory -Name $name -D3D12Core $agilityCore -Harness $HarnessExe
    $dll = Join-Path $run 'd3d12.dll'
    Copy-Item $meshemuProxyDll $dll -Force
    $envGen = Merge-Env -Base $baseEnv -Overrides @{ MESHEMU_NO_VS_MODE = $null }
    # 1) First pass dumps the mesh/pixel shader pair (no cache yet -> draw skipped).
    $genOut = Invoke-HarnessRun -RunDir $run -DllPath $dll -Adapter 'gpu' -Mode 'direct' -FrameCount 1 -OutFile (Join-Path $run 'gen.rgba') -EnvVars $envGen -StdoutLog (Join-Path $LogsDir ($name + '_gen.log')) -Name ($name + ' gen dump')
    Assert-True (Test-Path (Join-Path $run 'meshemu\meshemu.log')) "MeshEmu $name no creo meshemu\meshemu.log"
    Copy-Item (Join-Path $run 'meshemu\meshemu.log') (Join-Path $LogsDir ($name + '_gen_preconvert.log')) -Force
    $dumps = @(Get-ChildItem (Join-Path $run 'meshemu\dump') -Filter '*.pair' -ErrorAction SilentlyContinue)
    Assert-True ($dumps.Count -ge 1) "MeshEmu $name no volco ningun .pair en meshemu\dump"
    # 2) Run MeshEmu converter (separate cache per config; MESHEMU_NO_VS_MODE=1 for fallback).
    $convPy = Join-Path $MeshemuSrc 'converter\convert.py'
    $convEnv = Merge-Env -Base $baseEnv -Overrides @{ }
    if ($cfg.ForceFallback) { $convEnv['MESHEMU_NO_VS_MODE'] = '1' } else { $convEnv['MESHEMU_NO_VS_MODE'] = $null }
    $convLog = Join-Path $LogsDir ($name + '_convert.log')
    $convRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('-I "{0}" "meshemu\dump" "meshemu\cache"' -f $convPy) -WorkingDirectory $run -EnvVars $convEnv -LogPath $convLog -Name ($name + ' convert.py') -TimeoutMs 300000
    $convText = $convRes.StdOut + "`n" + $convRes.StdErr
    Assert-True ($convText -match '1 converted, 0 failed') "conversion MeshEmu $name no reporto '1 converted, 0 failed' (ver $convLog)"
    if ($cfg.ForceFallback) {
        Assert-True ($convText -match 'fallback \(') "conversion MeshEmu $name no eligio fallback (ver $convLog)"
        Assert-True ($convText -notmatch 'VS mode \(') "conversion MeshEmu $name no debio usar VS mode (ver $convLog)"
    } else {
        Assert-True ($convText -match 'VS mode \(mesh shader as vertex shader') "conversion MeshEmu $name no eligio VS mode (ver $convLog)"
    }
    $cacheFiles = @(Get-ChildItem (Join-Path $run 'meshemu\cache') -ErrorAction SilentlyContinue)
    Assert-True ($cacheFiles.Count -ge 3) "MeshEmu $name cache incompleto en meshemu\cache"
    # 3) Post-conversion warmup (ensures PSOs are built/emulated and image is valid).
    $envWarm = Merge-Env -Base $baseEnv -Overrides @{ MESHEMU_NO_VS_MODE = $null }
    $warmRun = Invoke-HarnessRun -RunDir $run -DllPath $dll -Adapter 'gpu' -Mode 'direct' -FrameCount 1 -OutFile (Join-Path $run 'warmup.rgba') -EnvVars $envWarm -StdoutLog (Join-Path $LogsDir ($name + '_warmup.log')) -Name ($name + ' warmup')
    Copy-Item (Join-Path $run 'meshemu\meshemu.log') (Join-Path $LogsDir ($name + '_warmup.meshemu.log')) -Force
    $warmLog = Get-MeshemuLogSummary -Path (Join-Path $run 'meshemu\meshemu.log')
    Assert-True ($warmLog.emulated_pso) "MeshEmu $name warmup no muestra PSO emulado (ver meshemu.log)"
    Assert-True (-not $warmLog.null_pso) "MeshEmu $name warmup construyo PSO null (ver meshemu.log)"
    $warmCmpRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --compare "{1}" "{2}"' -f $ScriptReference, $refRgba, (Join-Path $run 'warmup.rgba')) -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir ($name + '_warmup_compare.log')) -Name ($name + ' warmup compare')
    $warmCmp = Get-JsonFromLine -Text $warmCmpRes.StdOut -What ($name + ' warmup compare')
    Assert-True ([bool]$warmCmp.pass) ("MeshEmu {0} warmup no coincide con la referencia ({1}): big={2} cov={3}/{4} (ver {5})" -f $name, $refKind, $warmCmp.big_pixels_gt2, $warmCmp.coverage_test, $warmCmp.coverage_reference, $name + '_warmup_compare.log')

    $configStates[$name] = [pscustomobject]@{
        Name = $name
        Label = $cfg.Label
        Kind = 'meshemu'
        ExpectedVariant = $(if ($cfg.ForceFallback) { 'FALLBACK (forced MESHEMU_NO_VS_MODE=1)' } else { 'VS mode (index-only CS + mesh-as-VS)' })
        RunDir = $run
        Dll = $dll
        ConversionLog = $convLog
        ConversionMode = $cfg.ExpectMode
        WarmupCompare = $warmCmp
        WarmupLog = $warmLog
        Reps = New-Object System.Collections.ArrayList
    }
}
}  # if (-not $isIndirectMode)

# --- mesh-hybrid FALLBACK ---
Write-Host "      [mh_fallback] copia + generacion bundle (sin registro) ..."
$mhFbRun = New-RunDirectory -Name 'mh_fallback' -D3D12Core $agilityCore -Harness $HarnessExe
foreach ($f in @(@($mhDll, 'd3d12.dll'), @((Join-Path $mhOutDir 'dxcompiler.dll'), 'dxcompiler.dll'), @((Join-Path $mhOutDir 'dxil.dll'), 'dxil.dll'))) {
    Copy-Item $f[0] (Join-Path $mhFbRun $f[1]) -Force
}
$mhFbDll = Join-Path $mhFbRun 'd3d12.dll'
$mhFbCache = Join-Path $mhFbRun 'cache\translated'
$mhFbGenLog = Join-Path $mhFbRun 'logs\warmup'
New-Item -ItemType Directory -Force -Path $mhFbGenLog | Out-Null
$mhFbGenEnv = Merge-Env -Base $baseEnv -Overrides @{ MESH_HYBRID_CACHE_DIR = $mhFbCache; MESH_HYBRID_LOG_DIR = $mhFbGenLog; MESH_HYBRID_REGISTRY = $null; MESH_HYBRID_CAPTURE = '1'; MESH_HYBRID_AUTO_FAST = '0' }
$mhFbWarm = Invoke-HarnessRun -RunDir $mhFbRun -DllPath $mhFbDll -Adapter 'gpu' -Mode 'direct' -FrameCount 1 -OutFile (Join-Path $mhFbRun 'warmup.rgba') -EnvVars $mhFbGenEnv -StdoutLog (Join-Path $LogsDir 'mh_fallback_warmup.log') -Name 'mh_fallback warmup'
$mhFbWarmCap = Get-CaptureSummary -Path (Join-Path $mhFbGenLog 'capture.jsonl')
Assert-True ($mhFbWarmCap.exists) 'mesh-hybrid fallback: no se creo capture.jsonl de warmup'
Assert-True ($mhFbWarmCap.variant_fallback_count -ge 1) 'mesh-hybrid fallback warmup no registro variant=FALLBACK'
Assert-True ($mhFbWarmCap.variant_fast_count -eq 0) 'mesh-hybrid fallback warmup registro variant=FAST inesperadamente'
Assert-True ($mhFbWarmCap.pso_failed_events -eq 0) 'mesh-hybrid fallback warmup registro pso_failed'
if ($isIndirectMode) {
    Assert-True ($mhFbWarmCap.execute_indirect_mesh_events -ge 1) 'mesh-hybrid fallback warmup no registro execute_indirect_mesh'
} else {
    Assert-True ($mhFbWarmCap.emulated_dispatches -ge 1) 'mesh-hybrid fallback warmup no registro DispatchMesh emulado'
}
$mhFbWarmCmpRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --compare "{1}" "{2}"' -f $ScriptReference, $refRgba, (Join-Path $mhFbRun 'warmup.rgba')) -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'mh_fallback_warmup_compare.log') -Name 'mh_fallback warmup compare'
$mhFbWarmCmp = Get-JsonFromLine -Text $mhFbWarmCmpRes.StdOut -What 'mh_fallback warmup compare'
Assert-True ([bool]$mhFbWarmCmp.pass) ("mesh-hybrid fallback warmup no coincide con referencia: big={0} cov={1}/{2}" -f $mhFbWarmCmp.big_pixels_gt2, $mhFbWarmCmp.coverage_test, $mhFbWarmCmp.coverage_reference)
$mhFbBundles = @(Get-ChildItem (Join-Path $mhFbCache 'v11') -Directory -ErrorAction SilentlyContinue)
Assert-True ($mhFbBundles.Count -ge 1) "mesh-hybrid fallback no genero bundle en $mhFbCache\v11"

$configStates['mh_fallback'] = [pscustomobject]@{
    Name = 'mh_fallback'
    Label = 'mesh-hybrid FALLBACK (sin registro)'
    Kind = 'meshhybrid'
    ExpectedVariant = 'FALLBACK'
    RunDir = $mhFbRun
    Dll = $mhFbDll
    CacheRoot = $mhFbCache
    RegistryPath = $null
    AutoFast = '0'
    TopoCache = $null
    WarmupCompare = $mhFbWarmCmp
    WarmupCapture = $mhFbWarmCap
    Reps = New-Object System.Collections.ArrayList
}

# --- mesh-hybrid FAST (generate bundle -> registry -> prewarm NanFree -> registry2 -> verify FAST) ---
Write-Host "      [mh_fast] generacion bundle + mesh_registry.bin FAST (NanFree) ..."
$mhFastRun = New-RunDirectory -Name 'mh_fast' -D3D12Core $agilityCore -Harness $HarnessExe
foreach ($f in @(@($mhDll, 'd3d12.dll'), @((Join-Path $mhOutDir 'dxcompiler.dll'), 'dxcompiler.dll'), @((Join-Path $mhOutDir 'dxil.dll'), 'dxil.dll'))) {
    Copy-Item $f[0] (Join-Path $mhFastRun $f[1]) -Force
}
$mhFastDll = Join-Path $mhFastRun 'd3d12.dll'
$mhFastCache = Join-Path $mhFastRun 'cache\translated'
$mhFastGenLog = Join-Path $mhFastRun 'logs\gen_bundle'
New-Item -ItemType Directory -Force -Path $mhFastGenLog | Out-Null
$mhFastGenEnv = Merge-Env -Base $baseEnv -Overrides @{ MESH_HYBRID_CACHE_DIR = $mhFastCache; MESH_HYBRID_LOG_DIR = $mhFastGenLog; MESH_HYBRID_REGISTRY = $null; MESH_HYBRID_CAPTURE = '1' }
$mhFastGen = Invoke-HarnessRun -RunDir $mhFastRun -DllPath $mhFastDll -Adapter 'gpu' -Mode 'direct' -FrameCount 1 -OutFile (Join-Path $mhFastRun 'gen.rgba') -EnvVars $mhFastGenEnv -StdoutLog (Join-Path $LogsDir 'mh_fast_gen.log') -Name 'mh_fast gen bundle'
$mhFastGenCap = Get-CaptureSummary -Path (Join-Path $mhFastGenLog 'capture.jsonl')
Assert-True ($mhFastGenCap.exists) 'mesh-hybrid fast: no se creo capture.jsonl de generacion'
Assert-True ($mhFastGenCap.convert_events.Count -ge 1) 'mesh-hybrid fast: no se registro ConvertMeshShader en generacion'
Assert-True ($mhFastGenCap.convert_events[0] -match 'ok=1') 'mesh-hybrid fast: ConvertMeshShader no ok=1 en generacion'
Assert-True ($mhFastGenCap.convert_events[0] -match 'allow_fast=1') 'mesh-hybrid fast: conversion no tuvo allow_fast=1'
Assert-True ($mhFastGenCap.pso_failed_events -eq 0) 'mesh-hybrid fast: pso_failed durante generacion'

$mhFastRegistry = Join-Path $mhFastRun 'logs\mesh_registry.bin'
$mkRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --cache-root "{1}" --out "{2}" --mesh-group-id 1337' -f $ScriptMakeRegistry, $mhFastCache, $mhFastRegistry) -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'mh_fast_make_registry.log') -Name 'bench_make_registry' -TimeoutMs 120000
$regJson = Get-JsonFromLine -Text $mkRes.StdOut -What 'bench_make_registry'
Assert-True ([string]$regJson.effective_decision -eq 'STATIC_FAST_PATH') 'registry no quedo STATIC_FAST_PATH'
Assert-True (Test-Path $mhFastRegistry) "no se genero $mhFastRegistry"
Assert-RegistryFastAbi11 -RegJson $regJson -What 'generacion'
Copy-Item $mhFastRegistry (Join-Path $LogsDir 'mesh_registry.bin') -Force

# Pre-warmup con el registro antiguo (bundle cacheado sanitizado): debe forzar
# la reconversion atomica a NanFreeFast. El antiguo artifact_crc32 puede generar
# un fallo de validacion FAST en logs\prewarm_nanfree\failed (no es fatal).
$mhFastPrewarmLog = Join-Path $mhFastRun 'logs\prewarm_nanfree'
New-Item -ItemType Directory -Force -Path $mhFastPrewarmLog | Out-Null
$mhFastPrewarmEnv = Merge-Env -Base $baseEnv -Overrides @{ MESH_HYBRID_CACHE_DIR = $mhFastCache; MESH_HYBRID_LOG_DIR = $mhFastPrewarmLog; MESH_HYBRID_REGISTRY = $mhFastRegistry; MESH_HYBRID_CAPTURE = '1' }
$mhFastPrewarm = Invoke-HarnessRun -RunDir $mhFastRun -DllPath $mhFastDll -Adapter 'gpu' -Mode 'direct' -FrameCount 1 -OutFile (Join-Path $mhFastRun 'prewarm.rgba') -EnvVars $mhFastPrewarmEnv -StdoutLog (Join-Path $LogsDir 'mh_fast_prewarm.log') -Name 'mh_fast prewarm nanfree'
$mhFastPrewarmCap = Get-CaptureSummary -Path (Join-Path $mhFastPrewarmLog 'capture.jsonl')
Assert-True ($mhFastPrewarmCap.exists) 'mesh-hybrid fast prewarm: no se creo capture.jsonl'
Assert-True ($mhFastPrewarmCap.convert_events.Count -ge 1) 'mesh-hybrid fast prewarm: no se registro ConvertMeshShader'
Assert-True ($mhFastPrewarmCap.convert_events[0] -match 'ok=1') 'mesh-hybrid fast prewarm: ConvertMeshShader no ok=1'
Assert-True ($mhFastPrewarmCap.convert_events[0] -match 'nan_free=1') 'mesh-hybrid fast prewarm: la reconversion no genero NanFreeFast (nan_free=0)'
Assert-True ($mhFastPrewarmCap.convert_events[0] -match 'allow_fast=1') 'mesh-hybrid fast prewarm: conversion no tuvo allow_fast=1'
Assert-True ($mhFastPrewarmCap.convert_events[0] -match 'force_fallback=0') 'mesh-hybrid fast prewarm: conversion no pidio FAST (force_fallback=1)'
Assert-True ($mhFastPrewarmCap.convert_events[0] -match 'from_cache=0') 'mesh-hybrid fast prewarm: no se reconvirtio el bundle cacheado sanitizado (from_cache=1)'
Assert-True ($mhFastPrewarmCap.error_events -eq 0) 'mesh-hybrid fast prewarm: registro error_events'

# Segundo registro: ya apunta al bundle NanFreeFast (fast_flags bit 0x40).
$mk2Res = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --cache-root "{1}" --out "{2}" --mesh-group-id 1337' -f $ScriptMakeRegistry, $mhFastCache, $mhFastRegistry) -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'mh_fast_make_registry2.log') -Name 'bench_make_registry nanfree' -TimeoutMs 120000
$regJson2 = Get-JsonFromLine -Text $mk2Res.StdOut -What 'bench_make_registry nanfree'
Assert-True ([string]$regJson2.effective_decision -eq 'STATIC_FAST_PATH') 'registry NanFree no quedo STATIC_FAST_PATH'
Assert-True (Test-Path $mhFastRegistry) "no se genero $mhFastRegistry (nanfree)"
$ffRaw = [string]$regJson2.fast_flags
$ffHex = $ffRaw -replace '^0[xX]', ''
Assert-True ($ffHex -match '^[0-9a-fA-F]+$') "mesh-hybrid fast: fast_flags hex invalido: $ffRaw"
$ffVal = [Convert]::ToUInt32($ffHex, 16)
Assert-True (($ffVal -band 0x40) -ne 0) "mesh-hybrid fast: fast_flags no tiene bit NanFreeFast 0x40 ($ffRaw)"
if ($regJson2.PSObject.Properties.Name -contains 'fast_nan_free') {
    Assert-True ([bool]$regJson2.fast_nan_free) "mesh-hybrid fast: fast_nan_free no es true ($($regJson2.fast_nan_free))"
}
Assert-RegistryFastAbi11 -RegJson $regJson2 -What 'nanfree'
Copy-Item $mhFastRegistry (Join-Path $LogsDir 'mesh_registry.bin') -Force

$mhFastWarmLog = Join-Path $mhFastRun 'logs\warmup_fast'
New-Item -ItemType Directory -Force -Path $mhFastWarmLog | Out-Null
$mhFastWarmFrames = $(if ($isMultiDispatchMode) { $Frames } else { 1 })
# Hito 9: en directo (Standard/Large/MultiDispatch) mh_fast usa Tier-0 Indexed con
# TopologyCache auto; en Indirect/IndirectLarge no aplica (ExecuteIndirect no usa topo cache).
$mhFastWarmTopo = $(if ($isIndirectMode) { $null } else { 'auto' })
$mhFastWarmEnv = Merge-Env -Base $baseEnv -Overrides @{
    MESH_HYBRID_CACHE_DIR = $mhFastCache
    MESH_HYBRID_LOG_DIR = $mhFastWarmLog
    MESH_HYBRID_REGISTRY = $mhFastRegistry
    MESH_HYBRID_CAPTURE = '1'
    MESH_HYBRID_BARRIER_FUSION = $(if ($isMultiDispatchMode) { 'auto' } else { $null })
    MESH_HYBRID_TOPO_CACHE = $mhFastWarmTopo
}
$mhFastWarm = Invoke-HarnessRun -RunDir $mhFastRun -DllPath $mhFastDll -Adapter 'gpu' -Mode 'direct' -FrameCount $mhFastWarmFrames -OutFile (Join-Path $mhFastRun 'warmup.rgba') -EnvVars $mhFastWarmEnv -StdoutLog (Join-Path $LogsDir 'mh_fast_warmup.log') -Name 'mh_fast warmup'
$mhFastWarmCap = Get-CaptureSummary -Path (Join-Path $mhFastWarmLog 'capture.jsonl')
Assert-True ($mhFastWarmCap.exists) 'mesh-hybrid fast: no se creo capture.jsonl de warmup'
Assert-True ($mhFastWarmCap.variant_fast_count -ge 1) 'mesh-hybrid fast warmup NO registro variant=FAST (revisar registro/bundle)'
Assert-True ($mhFastWarmCap.variant_fallback_count -eq 0) 'mesh-hybrid fast warmup registro variant=FALLBACK inesperadamente'
Assert-True ($mhFastWarmCap.registry_loaded) 'mesh-hybrid fast warmup no cargo el registro'
Assert-True ($mhFastWarmCap.pso_failed_events -eq 0) 'mesh-hybrid fast warmup registro pso_failed'
if ($isIndirectMode) {
    Assert-True ($mhFastWarmCap.execute_indirect_mesh_events -ge 1) 'mesh-hybrid fast warmup no registro execute_indirect_mesh'
} else {
    Assert-True ($mhFastWarmCap.emulated_dispatches -ge 1) 'mesh-hybrid fast warmup no registro DispatchMesh emulado'
}
Assert-True ($mhFastWarmCap.convert_events.Count -ge 1) 'mesh-hybrid fast warmup no registro ConvertMeshShader'
Assert-True ($mhFastWarmCap.convert_events[0] -match 'ok=1') 'mesh-hybrid fast warmup: ConvertMeshShader no ok=1'
Assert-True ($mhFastWarmCap.convert_events[0] -match 'from_cache=1') 'mesh-hybrid fast warmup no reutilizo el bundle cacheado NanFree'
Assert-True ($mhFastWarmCap.convert_events[0] -match 'allow_fast=1' -and $mhFastWarmCap.convert_events[0] -match 'force_fallback=0') 'mesh-hybrid fast warmup no pidio FAST en ConvertMeshShader'
Assert-True ($mhFastWarmCap.convert_events[0] -match 'nan_free=1') 'mesh-hybrid fast warmup no uso bundle NanFreeFast (nan_free=0)'
$mhFastWarmTopoTouches = [int]$mhFastWarmCap.topo_cache_hits + [int]$mhFastWarmCap.topo_cache_misses
if ($isIndirectMode) {
    Assert-True ($mhFastWarmCap.indirect_fast_evidence) ("mesh-hybrid fast indirect warmup: falta evidencia 'ExecuteIndirect(DISPATCH_MESH) emulado ... variant=FAST ... index_r16=1 idx_size=2' (ver {0})" -f $mhFastWarmCap.path)
    Assert-True ($mhFastWarmTopoTouches -eq 0) ("mesh-hybrid fast indirect warmup: no debe usar topo_cache (observados {0} eventos) (ver {1})" -f $mhFastWarmTopoTouches, $mhFastWarmCap.path)
} else {
    Assert-True ($mhFastWarmCap.fast_abi11_evidence) ("mesh-hybrid fast warmup: falta evidencia ABI11 (topo_cache=hit/miss o index_r16=1 idx_size=2) en 'DispatchMesh emulado variant=FAST' (ver {0})" -f $mhFastWarmCap.path)
    Assert-True ($mhFastWarmTopoTouches -ge 1) ("mesh-hybrid fast warmup: topo_cache=auto sin eventos topo_cache hit/miss (ver {0})" -f $mhFastWarmCap.path)
}
if ($isMultiDispatchMode) {
    # mh_fast usa TopologyCache auto: la fusion de barreras se valida en mh_fast_dynamic (topo_cache=off).
    Write-Host ("        [probe] mh_fast warmup: topo_hits={0} topo_misses={1} barrier_fusion_flushes={2}" -f $mhFastWarmCap.topo_cache_hits, $mhFastWarmCap.topo_cache_misses, $mhFastWarmCap.barrier_fusion_flushes)
}
$mhFastWarmFailedDir = Join-Path $mhFastWarmLog 'failed'
$mhFastWarmFailedFiles = @(Get-ChildItem $mhFastWarmFailedDir -File -ErrorAction SilentlyContinue)
Assert-True ($mhFastWarmFailedFiles.Count -eq 0) ("mesh-hybrid fast warmup tiene ficheros en failed/: {0}" -f (($mhFastWarmFailedFiles | ForEach-Object { $_.Name }) -join ', '))
$mhFastWarmCmpRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --compare "{1}" "{2}"' -f $ScriptReference, $refRgba, (Join-Path $mhFastRun 'warmup.rgba')) -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'mh_fast_warmup_compare.log') -Name 'mh_fast warmup compare'
$mhFastWarmCmp = Get-JsonFromLine -Text $mhFastWarmCmpRes.StdOut -What 'mh_fast warmup compare'
Assert-True ([bool]$mhFastWarmCmp.pass) ("mesh-hybrid fast warmup no coincide con referencia: big={0} cov={1}/{2}" -f $mhFastWarmCmp.big_pixels_gt2, $mhFastWarmCmp.coverage_test, $mhFastWarmCmp.coverage_reference)

if ($isIndirectMode) {
    # Referencia de hash agnostica de GPU: warmups directos de la misma sesion
    # y mismo grid (mh_fallback y mh_fast); ambos deben existir y coincidir.
    $directFbHash = [string]$mhFbWarm.Json.pixel_hash
    $directFastHash = [string]$mhFastWarm.Json.pixel_hash
    Assert-True ([string]$mhFbWarm.Json.mode -eq 'direct') "Indirect: warmup mh_fallback no fue direct (mode=$($mhFbWarm.Json.mode))"
    Assert-True ([string]$mhFastWarm.Json.mode -eq 'direct') "Indirect: warmup mh_fast no fue direct (mode=$($mhFastWarm.Json.mode))"
    Assert-True ([int]$mhFbWarm.Json.grid_x -eq $gridX -and [int]$mhFbWarm.Json.grid_y -eq $gridY) ("Indirect: warmup directo mh_fallback grid={0}x{1} != {2}x{3}" -f $mhFbWarm.Json.grid_x, $mhFbWarm.Json.grid_y, $gridX, $gridY)
    Assert-True ([int]$mhFastWarm.Json.grid_x -eq $gridX -and [int]$mhFastWarm.Json.grid_y -eq $gridY) ("Indirect: warmup directo mh_fast grid={0}x{1} != {2}x{3}" -f $mhFastWarm.Json.grid_x, $mhFastWarm.Json.grid_y, $gridX, $gridY)
    Assert-True ([string]$mhFbWarm.Json.adapter_name -eq [string]$mhFastWarm.Json.adapter_name) ("Indirect: warmups directos en GPUs distintas: mh_fallback={0} mh_fast={1}" -f $mhFbWarm.Json.adapter_name, $mhFastWarm.Json.adapter_name)
    Assert-True ($directFbHash -match '^0x[0-9a-fA-F]{16}$') "Indirect: warmup directo mh_fallback sin pixel_hash valido: '$directFbHash'"
    Assert-True ($directFastHash -match '^0x[0-9a-fA-F]{16}$') "Indirect: warmup directo mh_fast sin pixel_hash valido: '$directFastHash'"
    Assert-True ($directFbHash -eq $directFastHash) ("Indirect: warmups directos no coinciden (mh_fallback={0}, mh_fast={1}); no hay hash directo de referencia fiable" -f $directFbHash, $directFastHash)
    $directReferenceHash = $directFbHash
}

# --- mh_fast_dynamic (Hito 9): mismo bundle+registry que mh_fast, TopologyCache=off ---
# Captura de warmup propia para verificar la ruta dinamica (log antiguo FAST R16) y
# que no se toca TopologyCache.
$mhFastDynWarmCap = $mhFastWarmCap
$mhFastDynWarmCmp = $mhFastWarmCmp
if (-not $isIndirectMode) {
    Write-Host '      [mh_fast_dynamic] warmup capture (topo_cache=off) ...'
    $mhFastDynWarmLog = Join-Path $mhFastRun 'logs\warmup_dynamic'
    New-Item -ItemType Directory -Force -Path $mhFastDynWarmLog | Out-Null
    $mhFastDynWarmEnv = Merge-Env -Base $baseEnv -Overrides @{
        MESH_HYBRID_CACHE_DIR = $mhFastCache
        MESH_HYBRID_LOG_DIR = $mhFastDynWarmLog
        MESH_HYBRID_REGISTRY = $mhFastRegistry
        MESH_HYBRID_CAPTURE = '1'
        MESH_HYBRID_BARRIER_FUSION = $(if ($isMultiDispatchMode) { 'auto' } else { $null })
        MESH_HYBRID_TOPO_CACHE = 'off'
    }
    $mhFastDynWarm = Invoke-HarnessRun -RunDir $mhFastRun -DllPath $mhFastDll -Adapter 'gpu' -Mode 'direct' -FrameCount $mhFastWarmFrames -OutFile (Join-Path $mhFastRun 'warmup_dynamic.rgba') -EnvVars $mhFastDynWarmEnv -StdoutLog (Join-Path $LogsDir 'mh_fast_dynamic_warmup.log') -Name 'mh_fast_dynamic warmup'
    $mhFastDynWarmCap = Get-CaptureSummary -Path (Join-Path $mhFastDynWarmLog 'capture.jsonl')
    Assert-True ($mhFastDynWarmCap.exists) 'mesh-hybrid dynamic: no se creo capture.jsonl de warmup'
    Assert-True ($mhFastDynWarmCap.variant_fast_count -ge 1) 'mesh-hybrid dynamic warmup NO registro variant=FAST'
    Assert-True ($mhFastDynWarmCap.variant_fallback_count -eq 0) 'mesh-hybrid dynamic warmup registro variant=FALLBACK inesperadamente'
    Assert-True ($mhFastDynWarmCap.registry_loaded) 'mesh-hybrid dynamic warmup no cargo el registro'
    Assert-True ($mhFastDynWarmCap.pso_failed_events -eq 0) 'mesh-hybrid dynamic warmup registro pso_failed'
    Assert-True ($mhFastDynWarmCap.emulated_dispatches -ge 1) 'mesh-hybrid dynamic warmup no registro DispatchMesh emulado'
    Assert-True ($mhFastDynWarmCap.convert_events.Count -ge 1 -and $mhFastDynWarmCap.convert_events[0] -match 'from_cache=1') 'mesh-hybrid dynamic warmup no reutilizo el bundle cacheado NanFree'
    Assert-True ($mhFastDynWarmCap.convert_events[0] -match 'allow_fast=1' -and $mhFastDynWarmCap.convert_events[0] -match 'force_fallback=0') 'mesh-hybrid dynamic warmup no pidio FAST en ConvertMeshShader'
    Assert-True ($mhFastDynWarmCap.convert_events[0] -match 'nan_free=1') 'mesh-hybrid dynamic warmup no uso bundle NanFreeFast (nan_free=0)'
    Assert-True ($mhFastDynWarmCap.fast_abi11_evidence) ("mesh-hybrid dynamic warmup: falta evidencia ABI11 (compacted=.. index_r16=1 idx_size=2) en 'DispatchMesh emulado variant=FAST' (ver {0})" -f $mhFastDynWarmCap.path)
    $mhFastDynTopoTouches = [int]$mhFastDynWarmCap.topo_cache_hits + [int]$mhFastDynWarmCap.topo_cache_misses
    Assert-True ($mhFastDynTopoTouches -eq 0) ("mesh-hybrid dynamic warmup: topo_cache=off pero se observaron {0} eventos topo_cache (ver {1})" -f $mhFastDynTopoTouches, $mhFastDynWarmCap.path)
    if ($isMultiDispatchMode) {
        Assert-True ($mhFastDynWarmCap.barrier_fusion_flushes -ge 1) ("mesh-hybrid dynamic MultiDispatch warmup: falta evidencia 'emu: barrier_fusion flush batch=' (ver {0})" -f $mhFastDynWarmCap.path)
    }
    $mhFastDynWarmFailedDir = Join-Path $mhFastDynWarmLog 'failed'
    $mhFastDynWarmFailedFiles = @(Get-ChildItem $mhFastDynWarmFailedDir -File -ErrorAction SilentlyContinue)
    Assert-True ($mhFastDynWarmFailedFiles.Count -eq 0) ("mesh-hybrid dynamic warmup tiene ficheros en failed/: {0}" -f (($mhFastDynWarmFailedFiles | ForEach-Object { $_.Name }) -join ', '))
    $mhFastDynWarmCmpRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --compare "{1}" "{2}"' -f $ScriptReference, $refRgba, (Join-Path $mhFastRun 'warmup_dynamic.rgba')) -WorkingDirectory $RepoRoot -LogPath (Join-Path $LogsDir 'mh_fast_dynamic_warmup_compare.log') -Name 'mh_fast_dynamic warmup compare'
    $mhFastDynWarmCmp = Get-JsonFromLine -Text $mhFastDynWarmCmpRes.StdOut -What 'mh_fast_dynamic warmup compare'
    Assert-True ([bool]$mhFastDynWarmCmp.pass) ("mesh-hybrid dynamic warmup no coincide con referencia: big={0} cov={1}/{2}" -f $mhFastDynWarmCmp.big_pixels_gt2, $mhFastDynWarmCmp.coverage_test, $mhFastDynWarmCmp.coverage_reference)
    if ($isMultiDispatchMode) {
        Write-Host ("        [probe] mh_fast_dynamic warmup: topo_hits={0} topo_misses={1} barrier_fusion_flushes={2}" -f $mhFastDynWarmCap.topo_cache_hits, $mhFastDynWarmCap.topo_cache_misses, $mhFastDynWarmCap.barrier_fusion_flushes)
    }
}

$configStates['mh_fast'] = [pscustomobject]@{
    Name = 'mh_fast'
    Label = 'mesh-hybrid FAST (STATIC_FAST_PATH, registry)'
    Kind = 'meshhybrid'
    ExpectedVariant = 'FAST'
    RunDir = $mhFastRun
    Dll = $mhFastDll
    CacheRoot = $mhFastCache
    RegistryPath = $mhFastRegistry
    RegistrySummary = $regJson2
    AutoFast = $null
    BarrierFusion = $(if ($isMultiDispatchMode) { 'auto' } else { $null })
    TopoCache = $mhFastWarmTopo
    PrewarmCapture = $mhFastPrewarmCap
    WarmupCompare = $mhFastWarmCmp
    WarmupCapture = $mhFastWarmCap
    Reps = New-Object System.Collections.ArrayList
}

if (-not $isIndirectMode) {
    $configStates['mh_fast_dynamic'] = [pscustomobject]@{
        Name = 'mh_fast_dynamic'
        Label = 'mesh-hybrid Dynamic (topo_cache=off)'
        Kind = 'meshhybrid'
        ExpectedVariant = 'FAST'
        RunDir = $mhFastRun
        Dll = $mhFastDll
        CacheRoot = $mhFastCache
        RegistryPath = $mhFastRegistry
        RegistrySummary = $regJson2
        AutoFast = $null
        BarrierFusion = $(if ($isMultiDispatchMode) { 'auto' } else { $null })
        TopoCache = 'off'
        PrewarmCapture = $mhFastPrewarmCap
        WarmupCompare = $mhFastDynWarmCmp
        WarmupCapture = $mhFastDynWarmCap
        Reps = New-Object System.Collections.ArrayList
    }
}

if ($isMultiDispatchMode) {
    $configStates['mh_fast_nofusion'] = [pscustomobject]@{
        Name = 'mh_fast_nofusion'
        Label = 'mesh-hybrid FAST (Barrier Fusion OFF)'
        Kind = 'meshhybrid'
        ExpectedVariant = 'FAST'
        RunDir = $mhFastRun
        Dll = $mhFastDll
        CacheRoot = $mhFastCache
        RegistryPath = $mhFastRegistry
        RegistrySummary = $regJson2
        AutoFast = $null
        BarrierFusion = 'off'
        TopoCache = 'off'
        PrewarmCapture = $mhFastPrewarmCap
        WarmupCompare = $mhFastDynWarmCmp
        WarmupCapture = $mhFastDynWarmCap
        Reps = New-Object System.Collections.ArrayList
    }
}

# ---------------------------------------------------------------------------
# 4) Measurements (interleaved round-robin to cancel GPU clock drift)
# ---------------------------------------------------------------------------
Write-Host "[6/7] Midiendo $Repeats repeticiones x $Frames dispatches (intercaladas) ..."
for ($rep = 1; $rep -le $Repeats; $rep++) {
    $order = @($configOrder)
    if (($rep % 2) -eq 0) { [array]::Reverse($order) }
    foreach ($name in $order) {
        $st = $configStates[$name]
        $run = $st.RunDir
        $outRgba = Join-Path $run ("rep{0}.rgba" -f $rep)
        $stdoutLog = Join-Path $LogsDir ("{0}_rep{1}.harness.log" -f $name, $rep)
        $envOver = @{}
        $envOver['MESH_HYBRID_CAPTURE'] = $null
        $envOver['MESH_HYBRID_DUMP'] = $null
        if ($st.Kind -eq 'meshhybrid') {
            $repLogDir = Join-Path $run ("logs\rep{0}" -f $rep)
            New-Item -ItemType Directory -Force -Path $repLogDir | Out-Null
            $envOver['MESH_HYBRID_CACHE_DIR'] = $st.CacheRoot
            $envOver['MESH_HYBRID_LOG_DIR'] = $repLogDir
            $envOver['MESH_HYBRID_REGISTRY'] = $st.RegistryPath
            if ($st.PSObject.Properties.Name -contains 'AutoFast' -and $null -ne $st.AutoFast) {
                $envOver['MESH_HYBRID_AUTO_FAST'] = [string]$st.AutoFast
            } else {
                $envOver['MESH_HYBRID_AUTO_FAST'] = $null
            }
            if ($st.PSObject.Properties.Name -contains 'BarrierFusion' -and $null -ne $st.BarrierFusion) {
                $envOver['MESH_HYBRID_BARRIER_FUSION'] = [string]$st.BarrierFusion
            } else {
                $envOver['MESH_HYBRID_BARRIER_FUSION'] = $null
            }
            if ($st.PSObject.Properties.Name -contains 'TopoCache' -and $null -ne $st.TopoCache) {
                $envOver['MESH_HYBRID_TOPO_CACHE'] = [string]$st.TopoCache
            } else {
                $envOver['MESH_HYBRID_TOPO_CACHE'] = $null
            }
        } else {
            $envOver['MESHEMU_NO_VS_MODE'] = $null
        }
        $runEnv = Merge-Env -Base $baseEnv -Overrides $envOver
        $hres = Invoke-HarnessRun -RunDir $run -DllPath $st.Dll -Adapter 'gpu' -Mode 'direct' -FrameCount $Frames -OutFile $outRgba -EnvVars $runEnv -StdoutLog $stdoutLog -Name ("{0} rep{1}" -f $name, $rep) -TimeoutMs 600000
        $hj = $hres.Json
        Assert-True ([int]$hj.dispatches -eq $Frames) "harness $name rep$rep reporto dispatches=$($hj.dispatches) != $Frames"
        Assert-True ([int]$hj.covered_pixels -eq $refCovered) "harness $name rep$rep covered=$($hj.covered_pixels) != ref=$refCovered"
        if ($isIndirectMode) {
            Assert-True ([string]$hj.dispatch_mode -eq 'indirect') "harness $name rep$rep dispatch_mode=$($hj.dispatch_mode) != indirect"
            $expectedIndRepHash = [string]$directReferenceHash
            Assert-True ($expectedIndRepHash -match '^0x[0-9a-fA-F]{16}$') "Indirect: sin direct_reference_hash valido para comparar pixel_hash"
            Assert-True ([string]$hj.pixel_hash -eq $expectedIndRepHash) ("mesh-hybrid {0} {1} rep{2}: pixel_hash={3} != direct_reference_hash={4}" -f $Mode, $name, $rep, $hj.pixel_hash, $expectedIndRepHash)
        }

        # Compare pixels against selected reference.
        $cmpLog = Join-Path $LogsDir ("{0}_rep{1}.compare.log" -f $name, $rep)
        $cmpRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --compare "{1}" "{2}"' -f $ScriptReference, $refRgba, $outRgba) -WorkingDirectory $RepoRoot -LogPath $cmpLog -Name ("{0} rep{1} compare" -f $name, $rep)
        $cmp = Get-JsonFromLine -Text $cmpRes.StdOut -What ("{0} rep{1} compare" -f $name, $rep)
        if (-not [bool]$cmp.pass) {
            throw ("MISMATCH {0} rep{1}: big>2={2} diff={3} max_delta={4} cov={5}/{6} (ref={7}, raw={8}, log={9})" -f $name, $rep, $cmp.big_pixels_gt2, $cmp.differing_pixels, $cmp.max_channel_delta, $cmp.coverage_test, $cmp.coverage_reference, $refKind, $outRgba, $cmpLog)
        }
        if (-not [bool]$cmp.identical) {
            Write-Host ("      AVISO: {0} rep{1} difiere de la referencia solo en precision (diff={2}, max_delta={3}/255, big>2=0)" -f $name, $rep, $cmp.differing_pixels, $cmp.max_channel_delta)
        }
        if ($isIndirectMode) {
            # Indirect exige PASS explicito contra la referencia CPU determinista
            # en cada repeticion (si la referencia seleccionada ya es CPU, el
            # compare anterior es el de CPU; si es WARP, se compara ademas CPU).
            $cpuCmp = $cmp
            $cpuCmpLog = $cmpLog
            if ($refKind -ne 'cpu_reference') {
                $cpuCmpLog = Join-Path $LogsDir ("{0}_rep{1}.cpu_compare.log" -f $name, $rep)
                $cpuCmpRes = Invoke-ProcOrThrow -FileName 'python.exe' -ArgLine ('"{0}" --compare "{1}" "{2}"' -f $ScriptReference, $cpuRefRgba, $outRgba) -WorkingDirectory $RepoRoot -LogPath $cpuCmpLog -Name ("{0} rep{1} cpu compare" -f $name, $rep)
                $cpuCmp = Get-JsonFromLine -Text $cpuCmpRes.StdOut -What ("{0} rep{1} cpu compare" -f $name, $rep)
            }
            Assert-True ([bool]$cpuCmp.pass -and [int]$cpuCmp.big_pixels_gt2 -eq 0 -and [int]$cpuCmp.coverage_test -eq [int]$cpuCmp.coverage_reference) ("mesh-hybrid Indirect {0} rep{1} no PASS contra referencia CPU: big={2} diff={3} cov={4}/{5} (raw={6}, log={7})" -f $name, $rep, $cpuCmp.big_pixels_gt2, $cpuCmp.differing_pixels, $cpuCmp.coverage_test, $cpuCmp.coverage_reference, $outRgba, $cpuCmpLog)
        }

        # Variant evidence per rep.
        $evidence = [ordered]@{}
        if ($st.Kind -eq 'meshemu') {
            $proxyLogDest = Join-Path $LogsDir ("{0}_rep{1}.meshemu.log" -f $name, $rep)
            Copy-Item (Join-Path $run 'meshemu\meshemu.log') $proxyLogDest -Force
            $mlog = Get-MeshemuLogSummary -Path $proxyLogDest
            Assert-True ($mlog.emulated_pso) "MeshEmu $name rep$rep no muestra 'mesh PSO ... -> emulated' (ver $proxyLogDest)"
            Assert-True (-not $mlog.null_pso) "MeshEmu $name rep$rep tiene 'mesh PSO ... -> null' (ver $proxyLogDest)"
            Assert-True (-not $mlog.dispatch_skipped) "MeshEmu $name rep$rep tiene 'DispatchMesh skipped' (ver $proxyLogDest)"
            $evidence = [ordered]@{
                kind = 'meshemu_log'
                log = $proxyLogDest
                emulated_pso = $mlog.emulated_pso
                shader_model_line = $mlog.shader_model_line
                emulated_pso_lines = $mlog.emulated_pso_lines
                conversion_log = $st.ConversionLog
                conversion_mode = $st.ConversionMode
            }
        } else {
            $capPath = Join-Path $run ("logs\rep{0}\capture.jsonl" -f $rep)
            $cap = Get-CaptureSummary -Path $capPath
            Assert-True ($cap.exists) "mesh-hybrid $name rep$rep no genero $capPath"
            Assert-True ($cap.proxy_attach_events -ge 1) "mesh-hybrid $name rep$rep capture.jsonl sin proxy_attach (ver $capPath)"
            Assert-True ($cap.session_start_events -ge 1) "mesh-hybrid $name rep$rep capture.jsonl sin session_start (ver $capPath)"
            Assert-True ($cap.pso_failed_events -eq 0) "mesh-hybrid $name rep$rep registro pso_failed (ver $capPath)"
            Assert-True ($cap.dispatch_events -eq 0) "mesh-hybrid $name rep$rep registro dispatch_mesh con captura OFF (ver $capPath)"
            $failedDir = Join-Path $run ("logs\rep{0}\failed" -f $rep)
            $failedFiles = @(Get-ChildItem $failedDir -File -ErrorAction SilentlyContinue)
            Assert-True ($failedFiles.Count -eq 0) ("mesh-hybrid {0} rep{1} tiene ficheros en failed/: {2}" -f $name, $rep, (($failedFiles | ForEach-Object { $_.Name }) -join ', '))
            # Evidencia de variante/registro/conversion desde la captura de warmup
            # (con MESH_HYBRID_CAPTURE=1); las repeticiones miden con captura OFF.
            $wcap = $st.WarmupCapture
            Assert-True ($wcap.exists) "mesh-hybrid $name rep$rep sin captura de warmup"
            if ($isIndirectMode) {
                Assert-True (($wcap.dispatch_events + $wcap.execute_indirect_mesh_events) -ge 1) ("mesh-hybrid {0} warmup: captura sin dispatch_mesh/execute_indirect_mesh (ver {1})" -f $name, $wcap.path)
                if ($name -eq 'mh_fast') {
                    Assert-True ($wcap.variant_fast_count -ge 1) "mesh-hybrid FAST indirect warmup NO registro variant=FAST (ver $($wcap.path))"
                    Assert-True ($wcap.variant_fallback_count -eq 0) "mesh-hybrid FAST indirect warmup registro variant=FALLBACK (ver $($wcap.path))"
                    Assert-True ($wcap.registry_loaded) "mesh-hybrid FAST indirect warmup no cargo mesh_registry.bin (ver $($wcap.path))"
                    Assert-True ($wcap.convert_events.Count -ge 1 -and $wcap.convert_events[0] -match 'from_cache=1') "mesh-hybrid FAST indirect warmup no reutilizo el bundle cacheado (ver $($wcap.path))"
                    Assert-True ($wcap.convert_events[0] -match 'allow_fast=1' -and $wcap.convert_events[0] -match 'force_fallback=0') "mesh-hybrid FAST indirect warmup no pidio FAST en ConvertMeshShader (ver $($wcap.path))"
                    Assert-True ($wcap.convert_events[0] -match 'nan_free=1') "mesh-hybrid FAST indirect warmup no uso variante NanFreeFast (ver $($wcap.path))"
                    Assert-True ($wcap.indirect_fast_evidence) ("mesh-hybrid FAST indirect warmup: falta evidencia 'ExecuteIndirect(DISPATCH_MESH) emulado ... variant=FAST ... index_r16=1 idx_size=2' (ver $($wcap.path))")
                    Assert-True (@($wcap.indirect_fast_lines).Count -ge 1) "mesh-hybrid FAST indirect warmup: sin lineas 'ExecuteIndirect(DISPATCH_MESH) emulado ... variant=FAST' (ver $($wcap.path))"
                } else {
                    Assert-True ($wcap.variant_fallback_count -ge 1) "mesh-hybrid FALLBACK indirect warmup NO registro variant=FALLBACK (ver $($wcap.path))"
                    Assert-True ($wcap.variant_fast_count -eq 0) "mesh-hybrid FALLBACK indirect warmup registro variant=FAST (ver $($wcap.path))"
                    Assert-True ($wcap.registry_missing) "mesh-hybrid FALLBACK indirect warmup cargo un registro inesperado (ver $($wcap.path))"
                }
            } elseif ($name -eq 'mh_fast' -or $name -eq 'mh_fast_nofusion' -or $name -eq 'mh_fast_dynamic') {
                Assert-True ($wcap.variant_fast_count -ge 1) "mesh-hybrid FAST warmup NO registro variant=FAST (ver $($wcap.path))"
                Assert-True ($wcap.variant_fallback_count -eq 0) "mesh-hybrid FAST warmup registro variant=FALLBACK (ver $($wcap.path))"
                Assert-True ($wcap.registry_loaded) "mesh-hybrid FAST warmup no cargo mesh_registry.bin (ver $($wcap.path))"
                $wTopoTouches = [int]$wcap.topo_cache_hits + [int]$wcap.topo_cache_misses
                $stTopo = $null
                if ($st.PSObject.Properties.Name -contains 'TopoCache') { $stTopo = $st.TopoCache }
                if ($null -eq $stTopo -or [string]$stTopo -ne 'auto') {
                    Assert-True (($wcap.variant_group_ids -contains '1337')) "mesh-hybrid FAST warmup no uso mesh_group_id=1337 (observados: $($wcap.variant_group_ids -join ','))"
                } else {
                    # Hito 9: la linea topo_cache=hit/miss no incluye mesh_group_id; la ruta
                    # Tier-0 Indexed solo se activa con registro FAST y fast.indexR16=true.
                    Assert-True ($wTopoTouches -ge 1) "mesh-hybrid FAST warmup: topo_cache=auto sin eventos topo_cache hit/miss (ver $($wcap.path))"
                }
                Assert-True ($wcap.convert_events.Count -ge 1 -and $wcap.convert_events[0] -match 'from_cache=1') "mesh-hybrid FAST warmup no reutilizo el bundle cacheado (ver $($wcap.path))"
                Assert-True ($wcap.convert_events[0] -match 'allow_fast=1' -and $wcap.convert_events[0] -match 'force_fallback=0') "mesh-hybrid FAST warmup no pidio FAST en ConvertMeshShader (ver $($wcap.path))"
                Assert-True ($wcap.convert_events[0] -match 'nan_free=1') "mesh-hybrid FAST warmup no uso variante NanFreeFast (ver $($wcap.path))"
                Assert-True ($wcap.fast_abi11_evidence) ("mesh-hybrid FAST warmup: falta evidencia ABI11 (topo_cache=hit/miss o index_r16=1 idx_size=2) en 'DispatchMesh emulado variant=FAST' (ver $($wcap.path))")
                if ($null -ne $stTopo -and [string]$stTopo -eq 'auto') {
                    Assert-True ($wTopoTouches -ge 1) ("mesh-hybrid FAST warmup: topo_cache=auto sin eventos topo_cache hit/miss (ver $($wcap.path))")
                } elseif ($null -ne $stTopo -and [string]$stTopo -eq 'off') {
                    Assert-True ($wTopoTouches -eq 0) ("mesh-hybrid FAST warmup: topo_cache=off pero se observaron $wTopoTouches eventos topo_cache (ver $($wcap.path))")
                }
                if ($isMultiDispatchMode -and ($name -eq 'mh_fast_dynamic' -or $name -eq 'mh_fast_nofusion')) {
                    Assert-True ($wcap.barrier_fusion_flushes -ge 1) ("mesh-hybrid {0} MultiDispatch warmup: falta evidencia 'emu: barrier_fusion flush batch=' (ver {1})" -f $name, $wcap.path)
                }
            } else {
                Assert-True ($wcap.variant_fallback_count -ge 1) "mesh-hybrid FALLBACK warmup NO registro variant=FALLBACK (ver $($wcap.path))"
                Assert-True ($wcap.variant_fast_count -eq 0) "mesh-hybrid FALLBACK warmup registro variant=FAST (ver $($wcap.path))"
                Assert-True ($wcap.registry_missing) "mesh-hybrid FALLBACK warmup cargo un registro inesperado (ver $($wcap.path))"
            }
            $evidence = [ordered]@{
                kind = 'capture_jsonl'
                dispatch_mode = $runDispatchMode
                capture = $capPath
                proxy_attach_events = $cap.proxy_attach_events
                session_start_events = $cap.session_start_events
                dispatch_events = $cap.dispatch_events
                pso_failed_events = $cap.pso_failed_events
                warmup_capture = $wcap.path
                variant_fast_count = $wcap.variant_fast_count
                variant_fallback_count = $wcap.variant_fallback_count
                fast_abi11_evidence = $wcap.fast_abi11_evidence
                topo_cache_hits = $wcap.topo_cache_hits
                topo_cache_misses = $wcap.topo_cache_misses
                barrier_fusion_flushes = $wcap.barrier_fusion_flushes
                fast_lines = $wcap.fast_lines
                variant_group_ids = $wcap.variant_group_ids
                registry_loaded = $wcap.registry_loaded
                registry_missing = $wcap.registry_missing
                emulated_dispatches = $wcap.emulated_dispatches
                execute_indirect_mesh_events = $wcap.execute_indirect_mesh_events
                indirect_fast_count = $wcap.indirect_fast_count
                indirect_fast_evidence = $wcap.indirect_fast_evidence
                indirect_fast_lines = $wcap.indirect_fast_lines
                pso_events = $wcap.pso_events
                convert_events = $wcap.convert_events
                mesh_pso_events = $wcap.mesh_pso_events
                registry_events = $wcap.registry_events
                warning_events = $wcap.warning_events
                error_events = $wcap.error_events
            }
        }

        $msPerFrame = [double]$hj.gpu_us_per_dispatch / 1000.0
        $fpsEq = 0.0
        if ($msPerFrame -gt 0) { $fpsEq = 1000.0 / $msPerFrame }
        $repRec = [ordered]@{
            rep = $rep
            gpu_ms_total = [double]$hj.gpu_ms_total
            gpu_us_per_dispatch = [double]$hj.gpu_us_per_dispatch
            gpu_ms_per_dispatch = [double]$hj.gpu_ms_per_dispatch
            ms_per_frame_equiv = [Math]::Round($msPerFrame, 9)
            fps_equiv = [Math]::Round($fpsEq, 6)
            cpu_ms_total = [double]$hj.cpu_ms_total
            cpu_us_per_dispatch = [double]$hj.cpu_us_per_dispatch
            wall_ms_total = [double]$hj.wall_ms_total
            timestamp_freq = [double]$hj.timestamp_freq
            timestamp_start = [string]$hj.timestamp_start
            timestamp_end = [string]$hj.timestamp_end
            pixel_hash = [string]$hj.pixel_hash
            covered_pixels = [int]$hj.covered_pixels
            covered_pixels_total = [int]$hj.pixels_total
            MeshShaderTier = [int]$hj.MeshShaderTier
            HighestShaderModel = [string]$hj.HighestShaderModel
            adapter = [string]$hj.adapter
            adapter_name = [string]$hj.adapter_name
            rgba = $outRgba
            harness_log = $stdoutLog
            harness_json = [System.IO.Path]::ChangeExtension($stdoutLog, '.json')
            compare_log = $cmpLog
            compare = $cmp
            evidence = $evidence
        }
        [void]$st.Reps.Add($repRec)
        Write-Host ("      rep{0} {1,-16} gpu={2,8:F2} us/disp  cpu={3,7:F2} us/disp  hash={4}" -f $rep, $name, $hj.gpu_us_per_dispatch, $hj.cpu_us_per_dispatch, $hj.pixel_hash)
    }
}

# ---------------------------------------------------------------------------
# 5) Aggregate + results.json + summary
# ---------------------------------------------------------------------------
Write-Host "[7/7] Agregando resultados ..."
$configsOut = [ordered]@{}
foreach ($name in $configOrder) {
    $st = $configStates[$name]
    $reps = @($st.Reps)
    Assert-True ($reps.Count -eq $Repeats) "config $name tiene $($reps.Count) reps != $Repeats"
    $gpuUs = @($reps | ForEach-Object { [double]$_.gpu_us_per_dispatch })
    $gpuMsTotal = @($reps | ForEach-Object { [double]$_.gpu_ms_total })
    $msPer = @($reps | ForEach-Object { [double]$_.ms_per_frame_equiv })
    $fps = @($reps | ForEach-Object { [double]$_.fps_equiv })
    $cpuMs = @($reps | ForEach-Object { [double]$_.cpu_ms_total })
    $cpuUs = @($reps | ForEach-Object { [double]$_.cpu_us_per_dispatch })
    $wallMs = @($reps | ForEach-Object { [double]$_.wall_ms_total })
    $hashes = @($reps | ForEach-Object { [string]$_.pixel_hash } | Select-Object -Unique)
    $allIdentical = @($reps | Where-Object { -not [bool]$_.compare.identical }).Count -eq 0
    $allPass = @($reps | Where-Object { -not [bool]$_.compare.pass }).Count -eq 0
    $maxDiff = 0
    $maxDelta = 0
    $maxBig = 0
    foreach ($r in $reps) {
        if ([int]$r.compare.differing_pixels -gt $maxDiff) { $maxDiff = [int]$r.compare.differing_pixels }
        if ([int]$r.compare.max_channel_delta -gt $maxDelta) { $maxDelta = [int]$r.compare.max_channel_delta }
        if ([int]$r.compare.big_pixels_gt2 -gt $maxBig) { $maxBig = [int]$r.compare.big_pixels_gt2 }
    }

    $variants = [ordered]@{}
    if ($st.Kind -eq 'meshemu') {
        $variants['conversion_mode'] = $st.ConversionMode
        $variants['conversion_log'] = $st.ConversionLog
        $variants['warmup_log'] = $st.WarmupLog
    } else {
        $variants['expected'] = $st.ExpectedVariant
        $variants['warmup_capture'] = $st.WarmupCapture
        if ($st.PSObject.Properties.Name -contains 'RegistrySummary') { $variants['registry'] = $st.RegistrySummary }
        if ($st.PSObject.Properties.Name -contains 'PrewarmCapture') { $variants['prewarm_capture'] = $st.PrewarmCapture.path }
    }

    $cfgOut = [ordered]@{
        label = $st.Label
        proxy = $(if ($st.Kind -eq 'meshemu') { 'refs/MeshEmu ' + $meshemuVersion + ' (ABI v10)' } else { 'mesh-hybrid build/bin/Release/d3d12.dll' })
        expected_variant = $st.ExpectedVariant
        variant_verified = $true
        variant_evidence = $variants
        warmup_compare = $st.WarmupCompare
        run_dir = $st.RunDir
        repeats = $reps
        aggregate = [ordered]@{
            n = $Repeats
            gpu_us_per_dispatch = Get-Stats $gpuUs
            gpu_ms_total = Get-Stats $gpuMsTotal
            ms_per_frame_equiv = Get-Stats $msPer
            fps_equiv = Get-Stats $fps
            cpu_ms_total = Get-Stats $cpuMs
            cpu_us_per_dispatch = Get-Stats $cpuUs
            wall_ms_total = Get-Stats $wallMs
            delta_vs_meshemu_vs_pct = $null
            delta_vs_meshemu_fallback_pct = $null
            delta_vs_mh_fallback_pct = $null
        }
        pixel_match = [ordered]@{
            reference_kind = $refKind
            reference_rgba = $refRgba
            reference_hash = $refHash
            selected_reference_covered = $refCovered
            pass_all = $allPass
            identical_all = $allIdentical
            differing_pixels_max = $maxDiff
            max_channel_delta = $maxDelta
            big_pixels_gt2_max = $maxBig
            test_hashes = @($hashes)
        }
        logs = [ordered]@{
            run_dir = $st.RunDir
            warmup_harness_log = $(if ($st.Kind -eq 'meshemu') { Join-Path $LogsDir ($name + '_warmup.log') } else { Join-Path $LogsDir ($name + '_warmup.log') })
            warmup_compare_log = $(if ($st.Kind -eq 'meshemu') { Join-Path $LogsDir ($name + '_warmup_compare.log') } else { Join-Path $LogsDir ($name + '_warmup_compare.log') })
            per_rep_logs = @($reps | ForEach-Object { $_.harness_log })
        }
    }
    $configsOut[$name] = $cfgOut
}

# Deltas (%) relative to baselines (negative = faster than baseline).
# Indirect solo mide mh_fallback/mh_fast: los baselines MeshEmu pueden no existir.
$baseVs = 0.0
if ($configsOut.Contains('meshemu_vs')) { $baseVs = [double]$configsOut['meshemu_vs'].aggregate.gpu_us_per_dispatch.median }
$baseMeFb = 0.0
if ($configsOut.Contains('meshemu_fallback')) { $baseMeFb = [double]$configsOut['meshemu_fallback'].aggregate.gpu_us_per_dispatch.median }
$baseMhFb = 0.0
if ($configsOut.Contains('mh_fallback')) { $baseMhFb = [double]$configsOut['mh_fallback'].aggregate.gpu_us_per_dispatch.median }
foreach ($name in $configOrder) {
    $v = [double]$configsOut[$name].aggregate.gpu_us_per_dispatch.median
    if ($baseVs -gt 0) { $configsOut[$name].aggregate.delta_vs_meshemu_vs_pct = [Math]::Round(($v - $baseVs) / $baseVs * 100.0, 3) }
    if ($baseMeFb -gt 0) { $configsOut[$name].aggregate.delta_vs_meshemu_fallback_pct = [Math]::Round(($v - $baseMeFb) / $baseMeFb * 100.0, 3) }
    if ($baseMhFb -gt 0) { $configsOut[$name].aggregate.delta_vs_mh_fallback_pct = [Math]::Round(($v - $baseMhFb) / $baseMhFb * 100.0, 3) }
}
# Hito 7 Fase 1: deltas por repeticion intercalada (evita ocultar deriva termica).
for ($ri = 0; $ri -lt $Repeats; $ri++) {
    $repBaseVs = if ($configsOut.Contains('meshemu_vs')) { [double]$configsOut['meshemu_vs'].repeats[$ri].gpu_us_per_dispatch } else { 0.0 }
    $repBaseMhFb = if ($configsOut.Contains('mh_fallback')) { [double]$configsOut['mh_fallback'].repeats[$ri].gpu_us_per_dispatch } else { 0.0 }
    foreach ($name in $configOrder) {
        $rv = [double]$configsOut[$name].repeats[$ri].gpu_us_per_dispatch
        $configsOut[$name].repeats[$ri]['delta_vs_meshemu_vs_pct'] = if ($repBaseVs -gt 0) { [Math]::Round(($rv - $repBaseVs) / $repBaseVs * 100.0, 3) } else { $null }
        $configsOut[$name].repeats[$ri]['delta_vs_mh_fallback_pct'] = if ($repBaseMhFb -gt 0) { [Math]::Round(($rv - $repBaseMhFb) / $repBaseMhFb * 100.0, 3) } else { $null }
    }
}

$osInfo = Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue
$results = [ordered]@{
    schema = 'mesh-hybrid-bench-v1'
    benchmark_mode = $Mode
    mode = $Mode
    dispatch_mode = $runDispatchMode
    grid_x = $gridX
    grid_y = $gridY
    generated_at_utc = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    host = [ordered]@{
        computer = $env:COMPUTERNAME
        os_caption = $(if ($osInfo) { [string]$osInfo.Caption } else { '' })
        os_version = $(if ($osInfo) { [string]$osInfo.Version } else { [System.Environment]::OSVersion.VersionString })
        os_build = $(if ($osInfo) { [string]$osInfo.BuildNumber } else { '' })
        powershell = $PSVersionTable.PSVersion.ToString()
        gpu = $gpuCaps.adapter_name
        gpu_caps_real = $gpuCaps
        warp_caps_real = $warpCaps
    }
    environment = [ordered]@{
        dxc_bin = $dxcBin
        dxc_version = $dxcVersion
        agility_d3d12core = [ordered]@{ path = $agilityCore; version = $agilityCoreVersion; sdk_version = 618 }
        meshemu_version = $meshemuVersion
        meshemu_proxy_sha256 = (Get-Sha256Hex $meshemuProxyDll)
        mesh_hybrid_dll = $mhDll
        mesh_hybrid_dll_sha256 = $mhDllSha
        bench_harness = $HarnessExe
        bench_harness_sha256 = (Get-Sha256Hex $HarnessExe)
        shader_ms_game_sha256 = (Get-Sha256Hex (Join-Path $ShadersDir 'ms_game.dxil'))
        shader_ps_simple_sha256 = (Get-Sha256Hex (Join-Path $ShadersDir 'ps_simple.dxil'))
    }
    workload = [ordered]@{
        scene = $sceneDesc
        grid_x = $gridX
        grid_y = $gridY
        shader = 'ms_game.hlsl (HARNESS_MS_GAME=1) + ps_simple.hlsl'
        dispatch_mode = $runDispatchMode
        mode = $(if ($isIndirectMode) { 'indirect ExecuteIndirect(DISPATCH_MESH) x N in one command list (D3D12 timestamp queries around loop)' } else { 'direct DispatchMesh x N in one command list (D3D12 timestamp queries around loop)' })
        dispatches = $Frames
        warmup_dispatches = $Warmup
        repeats = $Repeats
        root_signature = 'b0: 5 dwords (MESH); b1: 1 dword index_size=4 (MESH); DENY_* flags'
        metric_definitions = [ordered]@{
            gpu_ms_total = 'GPU timestamp delta for N measured dispatches (warmup excluded)'
            gpu_us_per_dispatch = 'gpu_ms_total * 1000 / N'
            ms_per_frame_equiv = 'gpu_us_per_dispatch / 1000 (dispatch treated as one frame)'
            fps_equiv = '1000 / ms_per_frame_equiv'
            delta_pct = '(config_median - baseline_median) / baseline_median * 100; negative = faster than baseline'
        }
    }
    reference = [ordered]@{
        selected_kind = $refKind
        reference_rgba = $refRgba
        reference_hash = $refHash
        reference_covered_pixels = $refCovered
        cpu_reference = $cpuRefJson
        warp = $warpRef
    }
    configs = $configsOut
    commands = @($script:CommandHistory)
}

if ($isIndirectMode) {
    Assert-True ($null -ne $directReferenceHash -and ([string]$directReferenceHash) -match '^0x[0-9a-fA-F]{16}$') "Indirect: direct_reference_hash invalido antes de serializar results.json"
    $results['reference']['direct_reference_hash'] = [string]$directReferenceHash
    $results['reference']['direct_reference_source'] = 'warmup_direct_same_session_gpu'
    foreach ($n in @('mh_fallback', 'mh_fast')) {
        $pmOut = $results['configs'][$n]['pixel_match']
        $pmOut['direct_reference_hash'] = [string]$directReferenceHash
        $directMatchAll = $true
        foreach ($rp in @($results['configs'][$n]['repeats'])) {
            if ([string]$rp['pixel_hash'] -ne [string]$directReferenceHash) { $directMatchAll = $false }
        }
        $pmOut['direct_reference_match'] = $directMatchAll
    }
}

$resultsJson = $results | ConvertTo-Json -Depth 20
Write-LogFile -Path $ResultsPath -Text $resultsJson

# Readable summary text.
$summaryLines = New-Object System.Collections.Generic.List[string]
$summaryLines.Add('=== mesh-hybrid benchmark results ===')
$summaryLines.Add(("GPU: {0} | real MeshShaderTier={1} | HighestShaderModel={2} | WARP MeshShaderTier={3}" -f $gpuCaps.adapter_name, $gpuCaps.MeshShaderTier, $gpuCaps.HighestShaderModel, $warpCaps.MeshShaderTier))
$dispatchSummary = $(if ($isIndirectMode) { 'indirect ExecuteIndirect(DISPATCH_MESH)' } else { 'direct' })
$summaryLines.Add(("Mode: {0} | Workload: {1} | ms_game.hlsl (HARNESS_MS_GAME=1) + ps_simple.hlsl | {2} | N={3} | warmup={4} | repeats={5}" -f $Mode, $workloadSummary, $dispatchSummary, $Frames, $Warmup, $Repeats))
$summaryLines.Add(("Reference pixels: {0} (hash={1}, covered={2})" -f $refKind, $refHash, $refCovered))
if ($isIndirectMode) {
    $summaryLines.Add(("Direct warmup reference: hash={0} (warmups directos misma sesion/GPU: mh_fallback + mh_fast)" -f $directReferenceHash))
}
if (-not $warpAvailable) { $summaryLines.Add(("NOTE: WARP reference unavailable -> {0}" -f $warpRef.reason)) }
if ($refKind -eq 'cpu_reference') { $summaryLines.Add('NOTE: CPU reference is a deterministic rasterizer; accepted tolerance is big>2/255 == 0 (same as MeshEmu tests/compare.py).') }
$summaryLines.Add('')
$header = '{0,-17} {1,-18} {2,12} {3,12} {4,11} {5,15} {6,15} {7,15} {8}' -f 'config', 'variant', 'us/dispatch', 'ms/frame', 'FPS eq', 'dvsMeEmuVS%', 'dvsMeEmuFB%', 'dvsMhFB%', 'pixel_match'
$summaryLines.Add($header)
$summaryLines.Add(('-' * 140))
foreach ($name in $configOrder) {
    $c = $configsOut[$name]
    $agg = $c.aggregate
    $us = [double]$agg.gpu_us_per_dispatch.median
    $ms = [double]$agg.ms_per_frame_equiv.median
    $fps = [double]$agg.fps_equiv.median
    $dVs = $agg.delta_vs_meshemu_vs_pct
    $dMe = $agg.delta_vs_meshemu_fallback_pct
    $dMh = $agg.delta_vs_mh_fallback_pct
    # Indirect no tiene baselines MeshEmu (*_pct = null): mostrar 'n/a' sin romper el formato.
    $dVsTxt = $(if ($null -eq $dVs) { 'n/a' } else { '{0:F2}' -f [double]$dVs })
    $dMeTxt = $(if ($null -eq $dMe) { 'n/a' } else { '{0:F2}' -f [double]$dMe })
    $dMhTxt = $(if ($null -eq $dMh) { 'n/a' } else { '{0:F2}' -f [double]$dMh })
    $pm = $c.pixel_match
    $pixTxt = 'PASS'
    if (-not $pm.pass_all) { $pixTxt = 'FAIL' }
    elseif (-not $pm.identical_all) { $pixTxt = ('PASS(d={0},max={1})' -f $pm.differing_pixels_max, $pm.max_channel_delta) }
    else { $pixTxt = 'PASS(exact)' }
    $variantShort = $c.expected_variant
    if ($name -eq 'meshemu_vs') { $variantShort = 'VS-mode' }
    elseif ($name -eq 'meshemu_fallback') { $variantShort = 'FALLBACK(forced)' }
    elseif ($name -eq 'mh_fallback') { $variantShort = 'FALLBACK' }
    elseif ($name -eq 'mh_fast_nofusion') { $variantShort = 'FAST(nofusion)' }
    elseif ($name -eq 'mh_fast_dynamic') { $variantShort = 'FAST(dynamic)' }
    elseif ($name -eq 'mh_fast') { $variantShort = 'FAST' }
    $line = '{0,-17} {1,-18} {2,12:F2} {3,12:F6} {4,12:F2} {5,15} {6,15} {7,15} {8}' -f $name, $variantShort, $us, $ms, $fps, $dVsTxt, $dMeTxt, $dMhTxt, $pixTxt
    $summaryLines.Add($line)
}
$summaryLines.Add('')
$summaryLines.Add(("Configs verified: " + (($configOrder | ForEach-Object { '{0}({1})' -f $_, $configsOut[$_].expected_variant }) -join ', ')))
$summaryLines.Add('')
$summaryLines.Add('Per-repeat interleaved deltas (mh_fast GPU us/disp):')
for ($ri = 0; $ri -lt $Repeats; $ri++) {
    $fr = $configsOut['mh_fast'].repeats[$ri]
    $dVsR = if ($null -ne $fr.delta_vs_meshemu_vs_pct) { '{0:+0.00;-0.00;0.00}%' -f [double]$fr.delta_vs_meshemu_vs_pct } else { 'n/a' }
    $dFbR = if ($null -ne $fr.delta_vs_mh_fallback_pct) { '{0:+0.00;-0.00;0.00}%' -f [double]$fr.delta_vs_mh_fallback_pct } else { 'n/a' }
    $summaryLines.Add(('  rep{0}: mh_fast={1:F3} us (cpu={2:F3}) dvsMeEmuVS={3} dvsMhFB={4}' -f ($ri + 1), [double]$fr.gpu_us_per_dispatch, [double]$fr.cpu_us_per_dispatch, $dVsR, $dFbR))
}
if ($isIndirectMode) {
    $summaryLines.Add('')
    $summaryLines.Add('Indirect capture evidence (warmup capture, ExecuteIndirect(DISPATCH_MESH)):')
    foreach ($name in $configOrder) {
        $wc = $configStates[$name].WarmupCapture
        $summaryLines.Add(('  {0,-14} dispatch_mesh={1} execute_indirect_mesh={2} variant=FAST_lines={3} fast_evidence={4} fallback={5} topo_hits={6} topo_misses={7}' -f $name, [int]$wc.dispatch_events, [int]$wc.execute_indirect_mesh_events, [int]$wc.indirect_fast_count, [bool]$wc.indirect_fast_evidence, [int]$wc.variant_fallback_count, [int]$wc.topo_cache_hits, [int]$wc.topo_cache_misses))
        $firstInd = @($wc.indirect_fast_lines) | Select-Object -First 1
        if ($firstInd) { $summaryLines.Add(('    ' + [string]$firstInd)) }
    }
} else {
    $summaryLines.Add('')
    $summaryLines.Add('Topo cache / FAST evidence (warmup capture, Hito 9):')
    foreach ($name in $configOrder) {
        $wc = $configStates[$name].WarmupCapture
        if ($null -eq $wc -or -not $wc.exists) { continue }
        $summaryLines.Add(('  {0,-16} variant_fast={1} fallback={2} topo_hits={3} topo_misses={4} fast_abi11={5} fusion_flushes={6}' -f $name, [int]$wc.variant_fast_count, [int]$wc.variant_fallback_count, [int]$wc.topo_cache_hits, [int]$wc.topo_cache_misses, [bool]$wc.fast_abi11_evidence, [int]$wc.barrier_fusion_flushes))
    }
}
$summaryLines.Add(("Results JSON: {0}" -f $ResultsPath))
$summaryLines.Add(("Logs: {0}" -f $LogsDir))
$summaryLines.Add(("Artifacts: {0}" -f $BenchRoot))
$summaryText = $summaryLines -join "`r`n"
Write-LogFile -Path (Join-Path $BenchRoot 'summary.txt') -Text ($summaryText + "`r`n")
Write-Host ''
Write-Host $summaryText

# Final sanity checks on the result file.
Assert-True (Test-Path $ResultsPath) "no se escribio $ResultsPath"
$parsed = Get-Content -Raw $ResultsPath | ConvertFrom-Json
Assert-True ($null -ne $parsed.configs.mh_fast) 'results.json sin config mh_fast'
if (-not $isIndirectMode) {
    Assert-True ($null -ne $parsed.configs.mh_fast_dynamic) 'results.json sin config mh_fast_dynamic'
    Assert-True ([bool]$parsed.configs.mh_fast_dynamic.pixel_match.pass_all) 'results.json mh_fast_dynamic pixel_match.pass_all != true'
}
if ($isMultiDispatchMode) {
    Assert-True ($null -ne $parsed.configs.mh_fast_nofusion) 'results.json MultiDispatch sin config mh_fast_nofusion'
    Assert-True ($null -ne $parsed.configs.mh_fast_dynamic) 'results.json MultiDispatch sin config mh_fast_dynamic'
    Assert-True ([bool]$parsed.configs.mh_fast_nofusion.pixel_match.pass_all) 'results.json MultiDispatch mh_fast_nofusion pixel_match.pass_all != true'
    Assert-True ([bool]$parsed.configs.mh_fast_dynamic.pixel_match.pass_all) 'results.json MultiDispatch mh_fast_dynamic pixel_match.pass_all != true'
    Assert-True ([bool]$parsed.configs.mh_fast.pixel_match.pass_all) 'results.json MultiDispatch mh_fast pixel_match.pass_all != true'
}
if ($isIndirectMode) {
    Assert-True ([string]$parsed.mode -eq $Mode) "results.json sin mode=$Mode (mode=$($parsed.mode))"
    Assert-True ([string]$parsed.dispatch_mode -eq 'indirect') "results.json sin dispatch_mode=indirect (dispatch_mode=$($parsed.dispatch_mode))"
    Assert-True ($null -ne $parsed.configs.mh_fallback) "results.json $Mode sin config mh_fallback"
    Assert-True ($null -ne $parsed.configs.mh_fast) "results.json $Mode sin config mh_fast"
    $expectedIndHash = [string]$directReferenceHash
    Assert-True ($expectedIndHash -match '^0x[0-9a-fA-F]{16}$') "results.json Indirect sin direct_reference_hash valido"
    Assert-True ([string]$parsed.reference.direct_reference_hash -eq $expectedIndHash) "results.json Indirect reference.direct_reference_hash=$($parsed.reference.direct_reference_hash) != $expectedIndHash"
    foreach ($n in @('mh_fallback', 'mh_fast')) {
        $cfgI = $parsed.configs.$n
        Assert-True ([bool]$cfgI.pixel_match.pass_all) "results.json $Mode $n pixel_match.pass_all != true"
        $hs = @($cfgI.pixel_match.test_hashes)
        Assert-True (($hs.Count -eq 1) -and ([string]$hs[0] -eq $expectedIndHash)) "results.json $Mode $n pixel_hash=$($hs -join ',') != direct_reference_hash=$expectedIndHash"
        Assert-True ([string]$cfgI.pixel_match.direct_reference_hash -eq $expectedIndHash) "results.json $Mode $n pixel_match.direct_reference_hash != $expectedIndHash"
        Assert-True ([bool]$cfgI.pixel_match.direct_reference_match) "results.json $Mode $n pixel_match.direct_reference_match != true"
        $allDirectReps = $true
        foreach ($rp in @($cfgI.repeats)) {
            if ([string]$rp.pixel_hash -ne $expectedIndHash) { $allDirectReps = $false }
        }
        Assert-True $allDirectReps "results.json $Mode $n con repeticiones pixel_hash != direct_reference_hash=$expectedIndHash"
        $indEv = $false
        foreach ($rp in @($cfgI.repeats)) {
            if ([int]$rp.evidence.execute_indirect_mesh_events -gt 0) { $indEv = $true }
        }
        Assert-True $indEv "results.json Indirect $n sin evidencia execute_indirect_mesh > 0"
    }
    $evFast = @($parsed.configs.mh_fast.repeats)[0].evidence
    Assert-True ([bool]$evFast.indirect_fast_evidence) 'results.json Indirect mh_fast sin indirect_fast_evidence'
    $indFastLines = @($evFast.indirect_fast_lines)
    Assert-True ($indFastLines.Count -ge 1) 'results.json Indirect mh_fast sin lineas indirect_fast_lines'
    $fastLine0 = [string]$indFastLines[0]
    Assert-True ($fastLine0 -match 'ExecuteIndirect\(DISPATCH_MESH\) emulado') "results.json Indirect mh_fast: linea sin 'ExecuteIndirect(DISPATCH_MESH) emulado': $fastLine0"
    Assert-True ($fastLine0 -match '\bvariant=FAST\b') "results.json Indirect mh_fast: linea sin variant=FAST: $fastLine0"
    Assert-True ($fastLine0 -match '\bcompacted=(0|1)\b') "results.json Indirect mh_fast: linea sin compacted=0/1: $fastLine0"
    Assert-True ($fastLine0 -match '\bindex_r16=1\b') "results.json Indirect mh_fast: linea sin index_r16=1: $fastLine0"
    if ($fastLine0 -match '\bidx_size=(\d+)\b') { Assert-True ($Matches[1] -eq '2') "results.json Indirect mh_fast: idx_size=$($Matches[1]) != 2 en: $fastLine0" }
}
Write-Host ''
Write-Host 'run_benchmark.ps1: OK'
