#requires -Version 5.1
<#
validate_samples.ps1 — Hito 6 (Objetivo 1.B): compila y ejecuta en copia
temporal fuera de refs/ los samples MeshletCull, DynamicLOD y
MeshletInstancing con el proxy d3d12.dll, verificando que no cuelgan ni
crashean, sin logs/failed inesperado, y documentando el resultado de cada uno.

- Nunca modifica refs/ (solo copia).
- Reutiliza/restaura los paquetes NuGet Microsoft.Direct3D.D3D12 1.618.3 y
  Microsoft.Direct3D.DXC 1.8.2505.32 en build/samples_validation/src/packages.
- Compila con MSBuild Release|x64 (dxc.exe del Windows SDK/third_party en PATH)
  y ejecuta cada exe en build/samples_validation/run/<Sample>/bin con
  ..\Assets junto a bin (layout que espera GetAssetPath("..\Assets\...")).
- Escribe build/samples_validation/samples_report.json con el resumen.

Parametros: -Config Release, -SampleNames @(...), -TimeoutSec 8,
 -SkipBuild, -KeepStage.
#>
[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Config = 'Release',
    [string[]]$SampleNames = @('MeshletRender', 'MeshletInstancing', 'MeshletCull', 'DynamicLOD'),
    [int]$TimeoutSec = 8,
    [switch]$SkipBuild,
    [switch]$KeepStage
)

$ErrorActionPreference = 'Stop'
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path

function Invoke-Native {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string[]]$Arguments,
        [string]$WorkingDirectory = $RepoRoot
    )
    Push-Location $WorkingDirectory
    try {
        & $FilePath @Arguments
        if ($LASTEXITCODE -ne 0) {
            throw "comando fallo (exit $LASTEXITCODE): $FilePath $($Arguments -join ' ')"
        }
    } finally {
        Pop-Location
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

function Invoke-SampleProcess {
    param(
        [Parameter(Mandatory = $true)][string]$RunExe,
        [Parameter(Mandatory = $true)][string]$WorkingDir,
        [Parameter(Mandatory = $true)][string]$LogDir,
        [Parameter(Mandatory = $true)][string]$CacheDir,
        [int]$TimeoutSec = 8
    )
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $RunExe
    $psi.WorkingDirectory = $WorkingDir
    $psi.UseShellExecute = $false
    $psi.EnvironmentVariables['MESH_HYBRID_LOG_DIR'] = $LogDir
    $psi.EnvironmentVariables['MESH_HYBRID_CACHE_DIR'] = $CacheDir
    $psi.EnvironmentVariables['MESH_HYBRID_CAPTURE'] = '1'
    foreach ($k in @('MESH_HYBRID_REGISTRY', 'MESH_HYBRID_NO_CRASH_HANDLER', 'MESH_HYBRID_PSO_CACHE')) {
        if ($psi.EnvironmentVariables.ContainsKey($k)) { $psi.EnvironmentVariables.Remove($k) }
    }
    $proc = [System.Diagnostics.Process]::Start($psi)
    if (-not $proc) { throw "no se pudo lanzar $RunExe" }
    $pidValue = $proc.Id
    $timeoutMs = [Math]::Max(1, $TimeoutSec) * 1000
    $exited = $proc.WaitForExit($timeoutMs)
    $closedByScript = $false
    $killedByScript = $false
    if (-not $exited) {
        $closedByScript = $true
        try { [void]$proc.CloseMainWindow() } catch { }
        $exited = $proc.WaitForExit(5000)
        if (-not $exited) {
            $killedByScript = $true
            try { $proc.Kill() } catch { }
            [void]$proc.WaitForExit(5000)
        }
    }
    $exitCode = $null
    if ($proc.HasExited) { $exitCode = $proc.ExitCode }
    try { $proc.Dispose() } catch { }
    return [pscustomobject]@{
        Pid = $pidValue
        ExitCode = $exitCode
        ClosedByScript = $closedByScript
        KilledByScript = $killedByScript
    }
}

Push-Location $RepoRoot
try {
    $buildDir = Join-Path $RepoRoot 'build'
    $outDir = Join-Path $buildDir ("bin\" + $Config)
    $proxy = Join-Path $outDir 'd3d12.dll'
    if (-not (Test-Path $proxy)) { throw "no existe $proxy (compila el proxy primero)" }
    $dxcBin = Find-DxcBin
    if (-not $dxcBin) { throw 'dxc.exe/dxcompiler.dll/dxil.dll no encontrados' }
    $refSrc = Join-Path $RepoRoot 'refs\D3D12MeshShaders\Samples\Desktop\D3D12MeshShaders\src'
    if (-not (Test-Path $refSrc)) { throw "no existe $refSrc" }

    $workDir = Join-Path $buildDir 'samples_validation'
    $srcRoot = Join-Path $workDir 'src'
    $runRoot = Join-Path $workDir 'run'
    if (-not $KeepStage) {
        if (Test-Path $workDir) { Remove-Item $workDir -Recurse -Force }
    }
    foreach ($d in @($workDir, $srcRoot, $runRoot)) {
        New-Item -ItemType Directory -Force -Path $d | Out-Null
    }

    $assetsSrc = Join-Path $refSrc 'Assets'
    $assetsDst = Join-Path $srcRoot 'Assets'
    if (Test-Path $assetsDst) { Remove-Item $assetsDst -Recurse -Force }
    Copy-Item $assetsSrc $assetsDst -Recurse -Force

    $packagesDir = Join-Path $srcRoot 'packages'
    $packagesCache = Join-Path $buildDir 'packages_cache'
    Restore-NuGetPackages -PackagesDir $packagesDir -CacheDir $packagesCache
    $coreDll = Find-D3D12CoreDll -PackagesDir $packagesDir
    if (-not $coreDll -or -not (Test-Path $coreDll)) {
        throw 'D3D12Core.dll no encontrado en Microsoft.Direct3D.D3D12.1.618.3'
    }

    # CSO esperados por sample (derivados de los CustomBuild *.hlsl del vcxproj).
    $requiredCso = @{
        MeshletRender = @('MeshletMS.cso', 'MeshletPS.cso')
        MeshletCull = @('BoundingSphereMS.cso', 'DebugDrawPS.cso', 'FrustumMS.cso', 'MeshletAS.cso',
            'MeshletMS.cso', 'MeshletPS.cso', 'NormalConeMS.cso')
        DynamicLOD = @('MeshletAS.cso', 'MeshletMS.cso', 'MeshletPS.cso')
        MeshletInstancing = @('MeshletMS.cso', 'MeshletPS.cso')
    }

    $msbuild = $null
    if (-not $SkipBuild) { $msbuild = Find-MSBuild }
    $results = New-Object System.Collections.Generic.List[object]
    $hardFailures = New-Object System.Collections.Generic.List[string]

    foreach ($sample in $SampleNames) {
        Write-Host ("=== {0} ===" -f $sample)
        $refSample = Join-Path $refSrc $sample
        if (-not (Test-Path $refSample)) { throw "sample no encontrado: $refSample" }
        $sampleSrc = Join-Path $srcRoot $sample
        if (Test-Path $sampleSrc) { Remove-Item $sampleSrc -Recurse -Force }
        New-Item -ItemType Directory -Force -Path $sampleSrc | Out-Null
        Copy-Item (Join-Path $refSample '*') $sampleSrc -Recurse -Force

        $vcxproj = Join-Path $sampleSrc ("D3D12" + $sample + ".vcxproj")
        if (-not (Test-Path $vcxproj)) {
            # MeshletCull -> D3D12MeshletCull.vcxproj, DynamicLOD -> D3D12DynamicLOD.vcxproj,
            # MeshletInstancing -> D3D12MeshletInstancing.vcxproj
            $vcxproj = Get-ChildItem $sampleSrc -Filter '*.vcxproj' | Select-Object -First 1 -ExpandProperty FullName
        }
        if (-not $vcxproj -or -not (Test-Path $vcxproj)) { throw "vcxproj no encontrado en $sampleSrc" }

        $sampleExeDir = Join-Path $sampleSrc ("bin\x64\" + $Config)
        $sampleExeName = [System.IO.Path]::GetFileNameWithoutExtension($vcxproj) + '.exe'
        $sampleExe = Join-Path $sampleExeDir $sampleExeName

        if (-not $SkipBuild) {
            Write-Host ("  MSBuild {0} ({1}|x64)" -f (Split-Path -Leaf $vcxproj), $Config)
            $oldPath = $env:PATH
            $env:PATH = $dxcBin + ';' + $env:PATH
            try {
                & $msbuild $vcxproj ("/p:Configuration=" + $Config) '/p:Platform=x64' '/m' '/nologo' '/v:minimal'
                if ($LASTEXITCODE -ne 0) {
                    throw "MSBuild fallo para $sample (exit $LASTEXITCODE)"
                }
            } finally {
                $env:PATH = $oldPath
            }
        }
        if (-not (Test-Path $sampleExe)) {
            throw "no se genero $sampleExe (quita -SkipBuild o compila primero)"
        }
        foreach ($cso in $requiredCso[$sample]) {
            if (-not (Test-Path (Join-Path $sampleExeDir $cso))) {
                throw "falta shader compilado $cso en $sampleExeDir"
            }
        }

        # Layout de ejecucion: run/<Sample>/bin/<exe> + .cso + D3D12\D3D12Core.dll
        # + proxy + DXC; Assets en run/<Sample>/Assets (exe espera ..\Assets).
        $runDir = Join-Path $runRoot $sample
        if (Test-Path $runDir) { Remove-Item $runDir -Recurse -Force }
        $binDir = Join-Path $runDir 'bin'
        $logsDir = Join-Path $runDir 'logs'
        $cacheDir = Join-Path $runDir 'cache'
        $d3d12Dir = Join-Path $binDir 'D3D12'
        foreach ($d in @($runDir, $binDir, $logsDir, $cacheDir, $d3d12Dir)) {
            New-Item -ItemType Directory -Force -Path $d | Out-Null
        }
        Copy-Item $assetsSrc (Join-Path $runDir 'Assets') -Recurse -Force
        Copy-Item $sampleExe (Join-Path $binDir $sampleExeName) -Force
        Get-ChildItem $sampleExeDir -Filter '*.cso' | ForEach-Object {
            Copy-Item $_.FullName (Join-Path $binDir $_.Name) -Force
        }
        Copy-Item $coreDll (Join-Path $d3d12Dir 'D3D12Core.dll') -Force
        Copy-Item $proxy (Join-Path $binDir 'd3d12.dll') -Force
        Copy-Item (Join-Path $dxcBin 'dxcompiler.dll') (Join-Path $binDir 'dxcompiler.dll') -Force
        Copy-Item (Join-Path $dxcBin 'dxil.dll') (Join-Path $binDir 'dxil.dll') -Force

        $runExe = Join-Path $binDir $sampleExeName
        $procResult = Invoke-SampleProcess -RunExe $runExe -WorkingDir $binDir -LogDir $logsDir `
            -CacheDir $cacheDir -TimeoutSec $TimeoutSec

        $capturePath = Join-Path $logsDir 'capture.jsonl'
        $failedDir = Join-Path $logsDir 'failed'
        $crashJsons = @(Get-ChildItem $failedDir -Filter 'crash_*.json' -ErrorAction SilentlyContinue)
        $crashDmps = @(Get-ChildItem $failedDir -Filter 'crash_*.dmp' -ErrorAction SilentlyContinue)
        $failJsons = @(Get-ChildItem $failedDir -Filter '*.json' -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -notmatch '^crash_' })

        $attachCount = 0; $sessionCount = 0; $psoCount = 0
        $dispatchCount = 0; $emulatedDispatches = 0; $skippedDispatches = 0
        $convertOk = 0; $convertFail = 0; $fastCount = 0; $fallbackCount = 0
        $warnErrLogs = 0; $parseErrors = 0
        $notes = New-Object System.Collections.Generic.List[string]
        if (Test-Path $capturePath) {
            foreach ($ln in @(Get-Content -Path $capturePath)) {
                if (-not $ln -or $ln.Trim().Length -eq 0) { continue }
                try { $ev = $ln | ConvertFrom-Json } catch { ++$parseErrors; continue }
                switch ($ev.type) {
                    'proxy_attach' { ++$attachCount }
                    'session_start' { ++$sessionCount }
                    'pso' { ++$psoCount }
                    'dispatch_mesh' {
                        ++$dispatchCount
                        if ($ev.PSObject.Properties.Name -contains 'emulated') {
                            if ($ev.emulated -eq $true) { ++$emulatedDispatches } else { ++$skippedDispatches }
                        }
                    }
                    'log' {
                        if ($ev.level -eq 'error' -or $ev.level -eq 'warn') { ++$warnErrLogs }
                        $msg = [string]$ev.msg
                        if ($msg -match 'ConvertMeshShader') {
                            if ($msg -match 'ok=1') { ++$convertOk } else { ++$convertFail }
                            if ($msg -match 'ok=0' -or $msg -match 'fallo hr=') { ++$convertFail }
                        }
                        if ($msg -match 'DispatchMesh emulado variant=FAST') { ++$fastCount }
                        elseif ($msg -match 'DispatchMesh emulado variant=FALLBACK') { ++$fallbackCount }
                        if ($msg -match 'as_present|Amplification|AS ' -or $msg -match 'ConvertMeshShader fallo') {
                            if ($notes.Count -lt 8) { $notes.Add($msg) }
                        }
                    }
                }
            }
        }

        $status = 'OK'
        $hardFail = $false
        if ($procResult.KilledByScript) {
            $status = 'HANG_KILLED'; $hardFail = $true
            $hardFailures.Add("$sample`: hang (proceso matado tras CloseMainWindow)")
        }
        if ($procResult.ExitCode -ne 0) {
            $status = 'EXIT_' + [string]$procResult.ExitCode; $hardFail = $true
            $hardFailures.Add("$sample`: exit code $($procResult.ExitCode)")
        }
        if ($crashJsons.Count -gt 0 -or $crashDmps.Count -gt 0) {
            $status = 'CRASH'; $hardFail = $true
            $hardFailures.Add("$sample`: crash (logs/failed crash_*)")
        }
        if (-not (Test-Path $capturePath)) {
            $status = 'NO_CAPTURE'; $hardFail = $true
            $hardFailures.Add("$sample`: no se genero capture.jsonl (proxy no cargo?)")
        } elseif ($attachCount -lt 1 -or $sessionCount -lt 1) {
            $status = 'NO_ATTACH'; $hardFail = $true
            $hardFailures.Add("$sample`: capture sin proxy_attach/session_start")
        }
        # Hito 7 Fase 3: los 4 samples (incluidos AS+MS y LINE) deben emularse
        # sin logs/failed y sin dispatches omitidos.
        $expectedFail = $false
        if ($failJsons.Count -gt 0) {
            $unexpected = @($failJsons | ForEach-Object { $_.Name })
            $hardFail = $true
            $hardFailures.Add("$sample`: logs/failed no vacio ($($unexpected -join ', '))")
            if ($status -eq 'OK') { $status = 'UNEXPECTED_FAILED' }
        }
        if ($emulatedDispatches -lt 1) {
            $hardFail = $true
            $hardFailures.Add("$sample`: emulated_dispatches=0")
            if ($status -eq 'OK') { $status = 'NO_EMULATION' }
        }
        if ($skippedDispatches -gt 0) {
            $hardFail = $true
            $hardFailures.Add("$sample`: skipped_dispatches=$skippedDispatches")
            if ($status -eq 'OK') { $status = 'SKIPPED_DISPATCHES' }
        }

        $noteText = ($notes -join ' | ')
        Write-Host ("  pid={0} exit={1} closedByScript={2} killed={3}" -f `
            $procResult.Pid, $procResult.ExitCode, $procResult.ClosedByScript, $procResult.KilledByScript)
        Write-Host ("  capture: attach={0} session={1} pso={2} dispatch={3} emulated={4} skipped={5} warn_err={6}" -f `
            $attachCount, $sessionCount, $psoCount, $dispatchCount, $emulatedDispatches, $skippedDispatches, $warnErrLogs)
        Write-Host ("  variant: FAST={0} FALLBACK={1} convert_ok={2} convert_fail={3} failed_files={4} status={5}" -f `
            $fastCount, $fallbackCount, $convertOk, $convertFail, $failJsons.Count, $status)
        if ($noteText) { Write-Host ("  note: {0}" -f $noteText) }

        $results.Add([ordered]@{
            sample = $sample
            exe = $runExe
            build = (-not $SkipBuild)
            pid = $procResult.Pid
            exit_code = $procResult.ExitCode
            closed_by_script = $procResult.ClosedByScript
            killed_by_script = $procResult.KilledByScript
            status = $status
            proxy_attach = $attachCount
            session_start = $sessionCount
            pso = $psoCount
            dispatch_mesh = $dispatchCount
            emulated_dispatches = $emulatedDispatches
            skipped_dispatches = $skippedDispatches
            variant_fast = $fastCount
            variant_fallback = $fallbackCount
            convert_ok = $convertOk
            convert_fail = $convertFail
            warn_or_error_logs = $warnErrLogs
            parse_errors = $parseErrors
            crash_files = ($crashJsons.Count + $crashDmps.Count)
            failed_files = $failJsons.Count
            failed_expected = $expectedFail
            failed_notes = $noteText
            logs_dir = $logsDir
            capture = $capturePath
        })
    }

    $reportPath = Join-Path $workDir 'samples_report.json'
    $report = [ordered]@{
        config = $Config
        proxy = $proxy
        timestamp_utc = (Get-Date).ToUniversalTime().ToString('o')
        results = $results
        hard_failures = $hardFailures
        ok = ($hardFailures.Count -eq 0)
    }
    $json = $report | ConvertTo-Json -Depth 8
    [System.IO.File]::WriteAllText($reportPath, $json, (New-Object System.Text.UTF8Encoding($false)))
    Write-Host ("report: {0}" -f $reportPath)
    if ($hardFailures.Count -gt 0) {
        foreach ($hf in $hardFailures) { Write-Host ("FAIL: {0}" -f $hf) }
        throw ("validacion de samples fallo ({0} fallo(s))" -f $hardFailures.Count)
    }
    Write-Host "validate_samples: OK"
} finally {
    Pop-Location
}
