# Hito 4.1 — Endurecimiento de diagnóstico y ejecución real del sample

> Contrato congelado tras analizar el incidente "sin artefactos de fallo en
> disco". Objetivo: que cualquier arranque/fallo del proxy o del warmer deje
> evidencia durable y accionable (capture.jsonl, JSON de fallo, crash JSON y
> minidump), que `mesh_warmer.exe` sea utilizable sin flags en el repo y que
> `scripts/build_and_warm.ps1` construya y ejecute el `.exe` real de
> `D3D12MeshletShaders` con el proxy.

## 1. Diagnóstico del incidente actual (causas raíz)

1. `DllMain` no inicializaba logging y, si `ShouldDeferRealLoad()` era TRUE,
   devolvía `FALSE` abortando la carga del proxy sin dejar rastro. Debe
   mantenerse cargado y diferir solo la carga del `d3d12.dll` real al primer
   export (`EnsureRealLoaded`), sin fallar la carga del DLL.
2. `LogInit` solo se ejecutaba perezosamente en el primer export; `capture.jsonl`
   solo se abría en el primer flush del hilo flusher (~100 ms). Un fallo antes
   del primer export o del primer flush dejaba `logs/` vacío.
3. `QueuePsoFailure` encolaba el JSON en la cola asíncrona de dumps: un crash
   inmediato podía perder el JSON de fallo.
4. `LogShutdownNoJoin` no volcaba la cola pendiente; `DLL_PROCESS_DETACH` podía
   perder los últimos eventos.
5. No existía manejador de excepciones no controladas ni minidump; no había
   `logs/failed/crash_*.json` ni `logs/failed/crash_*.dmp`.
6. `mesh_warmer.exe` ejecutado directamente desde `build/bin/Release` sin
   `--registry` solo buscaba `<exeDir>\logs\mesh_registry.bin`, fallaba con
   `registry_invalid` sin `MeshGroupID`/`HRESULT` y sin artefacto en
   `logs/failed/`.
7. `scripts/build_and_warm.ps1` preparaba CSOs/registro/DXIL, pero no construía
   el `.exe` real `D3D12MeshletRender.exe` ni lo ejecutaba con el proxy; por eso
   no existían `logs/capture.jsonl` del sample ni dumps del proceso real.

## 2. Proxy (`src/proxy/`) — evidencia durable

### 2.1 `DllMain` y carga diferida
- `DllMain(DLL_PROCESS_ATTACH)` **nunca** devuelve `FALSE` por
  `ShouldDeferRealLoad()`: guarda estado `g_deferredRealLoad`, escribe el
  marcador temprano y devuelve `TRUE`; no llama a `LoadLibraryW(System32\d3d12.dll)`
  en ese caso. `EnsureRealLoaded()` (primer export) carga el real cuando
  corresponda y registra el evento.
- `ShouldDeferRealLoad()` conserva la condición conservadora actual
  (`D3D12SDKPath` presente con valor nulo, `D3D12SDKVersion` presente, System32
  `d3d12.dll` no cargado) pero su efecto es solo diferir la carga, nunca
  rechazarla.

### 2.2 Marcador temprano y `LogInit`
- En `DLL_PROCESS_ATTACH`, usando solo Win32 (`GetModuleFileNameW`,
  `GetEnvironmentVariableW`, `CreateDirectoryW`, `CreateFileW`, `WriteFile`,
  `CloseHandle`, buffers en pila; sin CRT pesado, sin hilos, sin `std::string`),
  crear el directorio de logs (`MESH_HYBRID_LOG_DIR` →
  `<proxyDir>\logs` → `<exeDir>\logs`) y **escribir síncronamente** en
  `<logDir>\capture.jsonl` una línea JSON `{"time_us":0,"qpc":<qpc>,"type":"proxy_attach","pid":<pid>,"deferred":<bool>,"module":"<path>"}`
  (append + flush). Debe existir ya tras `DllMain` aunque el proceso muera antes
  de cualquier export.
- `LogInit` crea `<logDir>`, `<logDir>\failed` y `<logDir>\shaders`; abre/crea
  `capture.jsonl` y escribe síncronamente un evento `session_start`
  (`log_dir`, `exe`, `dump`, `deferred`, `registry_path`) antes de arrancar el
  hilo flusher. Si el fichero ya tiene el marcador temprano, hace append.
- El logger mantiene un anillo de los últimos 64 eventos formateados
  (`recentLines`) accesible para el crash handler.

### 2.3 Escritura síncrona de fallos
- `QueuePsoFailure` escribe el JSON de `<logDir>\failed\...` de forma
  **síncrona** (temporada/atómica: escribir `.tmp` y `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)`
  o sobrescritura directa con flush) antes de retornar; ya no depende del hilo
  flusher. Mantiene dedupe/sobrescritura por `(path, hr, source)`, límites de
  tamaño, formato Hito 3 (`hresult`/`hr`, hashes, `layout_hash`,
  `root_sig_hash`, `flags`, `reason`, `mesh_group_id`) y blobs DXIL solo con
  `MESH_HYBRID_DUMP=1` (los blobs pueden seguir asíncronos, pero el JSON no).
- Añadir helper público `mh::LogFlushBestEffort()` (sin lanzar): intenta volcar
  síncronamente líneas pendientes y dumps JSON pendientes a disco sin bloquearse
  (mutex `try_lock`; si no se obtiene, sale). Usado por el crash handler y por
  `LogShutdownNoJoin`.
- `LogShutdownNoJoin()` (teardown/DllMain) llama a
  `LogFlushBestEffort()` antes de marcar stop/desactivar; no hace `join()` ni
  espera al hilo flusher. El proceso normal conserva `LogShutdown()` con join.

### 2.4 Crash handler y minidump (`src/proxy/crash.{h,cpp}` nuevo o en `log.cpp`)
- Registrar `SetUnhandledExceptionFilter` en `DLL_PROCESS_ATTACH` (o primera
  inicialización segura) y guardar el filtro anterior; el handler:
  1. Vuelca con `LogFlushBestEffort()` lo pendiente (capture.jsonl).
  2. Escribe síncronamente `<logDir>\failed\crash_<pid>_<qpc>.json` (usando
     solo Win32 o buffers preasignados; `try/catch` total) con:
     `timestamp_utc`, `pid`, `tid`, `exception_code` (`"0x%08x"`),
     `exception_address` (`"0x%llx"`), `exception_module` (ruta o nombre si se
     puede resolver con `GetModuleHandleExW`/`GetModuleFileNameW`),
     `exception_flags`, `exception_records`, `log_dir`, `crash_dump` (ruta del
     `.dmp` o `null`), `last_events` (array de las últimas líneas de
     `recentLines`, máximo 32, escapadas como strings JSON).
  3. Genera minidump con `MiniDumpWriteDump` (cargar `dbghelp.dll` por
     `LoadLibraryW`/`GetProcAddress` dentro del handler; si falla, seguir sin
     dump) a `<logDir>\failed\crash_<pid>_<qpc>.dmp` con
     `MiniDumpNormal|MiniDumpWithThreadInfo|MiniDumpWithUnloadedModules`.
  4. Devuelve `EXCEPTION_EXECUTE_HANDLER` (o llama al filtro anterior si era
     distinto de nullptr y no es el nuestro; documentar). No debe deadlockear
     ni asignar memoria dinámica en el handler (usar buffers estáticos y
     Win32 `CreateFileW`/`WriteFile`; las cadenas de `recentLines` pueden
     copiarse a un buffer fijo).
- El handler debe funcionar aunque el crash ocurra antes de `LogInit` (estado
  temprano de `logDir` guardado en variables estáticas por `DllMain`), y
  también si `logs/` no existía (crear directorios).
- Variable `MESH_HYBRID_NO_CRASH_HANDLER=1` permite desactivarlo en tests.
- Añadir pruebas: script/probe que cargue el proxy y provoque una excepción no
  controlada tras `DllMain` (sin llamar exports) y verifique que existen
  `logs/capture.jsonl` con `proxy_attach`, `logs/failed/crash_*.json` válido
  con `exception_code` y `logs/failed/crash_*.dmp` no vacío. Verificar también
  que `QueuePsoFailure` deja el JSON en disco antes de un crash inmediato
  (puede ser test unitario llamando a `mh::LogInit` + `QueuePsoFailure` y
  comprobando el fichero sin `LogShutdown`).

## 3. Warmer (`src/warmer/`) — sin fallos opacos

- **Autodescubrimiento** solo cuando NO se pasa `--registry` explícito ni
  `MESH_HYBRID_REGISTRY`:
  - Candidatos de registro en orden: `<logDir>\mesh_registry.bin`,
    `<exeDir>\mesh_registry.bin`, `<exeDir>\logs\mesh_registry.bin`,
    `<cwd>\logs\mesh_registry.bin`, `<cwd>\mesh_registry.bin`,
    `<cwd>\warm_sample\reg\mesh_registry.bin`, `<cwd>\build\warm_sample\reg\mesh_registry.bin`,
    y ancestros de `<cwd>`/`<exeDir>` (hasta 4 niveles) con esos subdirectorios.
    Se usa el primer fichero existente; si existe pero es inválido, error.
  - Candidatos de cache root si no se pasa `--cache-root` ni
    `MESH_HYBRID_CACHE_DIR`: `<exeDir>\cache\translated`,
    `<cwd>\cache\translated`, `<cwd>\build\warm_sample\cache\translated`,
    ancestros de cwd/exeDir hasta 4 niveles con `cache\translated`. Si no hay
    ninguno con bundles, se usa el primero por defecto (warning `no_bundles`).
- Si el registro no se encuentra/carga:
  - Reporte: `fatal_error` (`registry_missing` o `registry_invalid: ...`) +
    `fatal_hresult` (`0x80070002` `HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)` si
    no existe; `E_FAIL`/`0x80004005` si corrupto) + `registry_candidates[]` con
    todas las rutas probadas.
  - Escribir **siempre** artefacto de fallo en `<failed_dir>` con
    `hresult`/`hr` (`0x%08x`), `source="mesh_warmer"`, `stage="registry"`,
    `variant=""`, `layout_hash=null`, `root_sig_hash=null`, `flags=null`,
    `mesh_group_id=null`, `reason="registry_missing|registry_invalid"`,
    `searched[]`; nombre `unknown_registry_<fnv16>.json`. Añadirlo a
    `report.failed[]` con `file`.
  - Exit 1 y sin crear device.
- Direct run desde la raíz del repo tras `scripts/build_and_warm.ps1` debe
  encontrar `build/warm_sample/reg/mesh_registry.bin` y `cache/translated` y
  ejecutar el warm (o al menos `--dry-run` sin `registry_invalid`).
- Actualizar tests `tests/cpp/test_warmer_logic.cpp` para autodescubrimiento,
  reporte de candidatos, artefacto `unknown_registry_*.json` y `fatal_hresult`.

## 4. `scripts/build_and_warm.ps1` — construir y ejecutar el sample real

Añadir fases (manteniendo el flujo offline existente y el no escribir en
`refs/`):

1. **Construir `D3D12MeshletRender.exe`** (por defecto activo; `-SkipSampleExe`
   para omitir):
   - Copiar el proyecto `MeshletRender` (y `Assets`, `packages.config`) desde
     `refs/D3D12MeshShaders` a `build/refs-samples/.../src/` (ya se copian
     Assets/HLSL; ampliar a todo `MeshletRender`).
   - Restaurar los paquetes NuGet referenciados por `packages.config` sin
     requerir `nuget.exe`: descargar desde
     `https://api.nuget.org/v3-flatcontainer/<id>/<version>/<id>.<version>.nupkg`
     (id en minúsculas) a `build/packages_cache/` si no están, y extraerlos a
     `build/refs-samples/D3D12MeshShaders/src/packages/Microsoft.Direct3D.D3D12.1.618.3/`
     y `.../Microsoft.Direct3D.DXC.1.8.2505.32/` (nombres exactos que esperan
     los `.props/.targets` del vcxproj). Si ya existen, no redescargar.
   - Localizar MSBuild con `vswhere.exe` (`Microsoft Visual Studio/Installer/vswhere.exe`
     `-latest -products * -requires Microsoft.Component.MSBuild -find MSBuild\**\Bin\MSBuild.exe`)
     y compilar `MeshletRender/D3D12MeshletRender.vcxproj` con
     `Configuration=$Config Platform=x64 /m` (soportar fallback a
     `C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe`).
   - Verificar `D3D12MeshletRender.exe`, `MeshletMS.cso`, `MeshletPS.cso`,
     `D3D12\D3D12Core.dll` (si el paquete lo copia) y assets.
2. **Directorio de ejecución con proxy** `build/warm_sample/sample_run/`
   (limpio cada vez):
   - Copiar `D3D12MeshletRender.exe`, CSOs, `Dragon_LOD0.bin`/assets que espere
     el sample (según `Model.cpp`/`DXSample`), `D3D12Core.dll` en `D3D12\` si
     aplica.
   - Copiar `build/bin/Release/d3d12.dll` (proxy), `dxcompiler.dll`, `dxil.dll`
     junto al exe.
   - Copiar el `mesh_registry.bin` generado a `logs/mesh_registry.bin` (ruta
     por defecto del proxy) y `cache/translated` a `cache/translated` junto al
     exe; fijar `MESH_HYBRID_LOG_DIR=<sample_run>\logs`.
   - Ejecutar el sample (`Start-Process` o equivalente) con timeout
     `-SampleTimeoutSec` (por defecto 8): esperar a que arranque y, si sigue
     vivo, cerrar la ventana (`CloseMainWindow`) y si no termina en 5 s matar
     el proceso. Considerar éxito del sample si no hay crash dump y
     `logs/capture.jsonl` contiene al menos un evento `pso` y un
     `dispatch_mesh` (o `pso` + emulación si el frame no llega a dispatch,
     documentar). `-SkipSampleRun` permite omitir la ejecución.
   - Verificación obligatoria tras ejecutar:
     * `logs/capture.jsonl` existe con `proxy_attach`/`session_start` y
       eventos `pso` del sample.
     * No hay `logs/failed/crash_*.json` ni `.dmp` inesperados; si el sample
       falla debe existir crash JSON/dump con HRESULT/exception code (y el
       script falla mostrando el diagnóstico).
     * Reportar resumen: ruta del exe, PID/exit code, número de eventos `pso`,
       `dispatch_mesh`, errores en `capture.jsonl`.
3. Parámetros nuevos: `-SkipSampleExe`, `-SkipSampleRun`, `-SampleTimeoutSec N`.
   Todo sin escribir en `refs/`.

## 5. Criterios de aceptación

- Build Release limpio 0 errores/0 warnings, `ctest` OK, `unittest` OK.
- Probe de crash antes de cualquier export: existen `capture.jsonl` con
  `proxy_attach`, `crash_*.json` con `exception_code` y `crash_*.dmp` > 0 B.
- `QueuePsoFailure` síncrono verificado por test.
- `mesh_warmer.exe` directo desde raíz encuentra el registro del sample;
  sin registro en ninguna ruta escribe `logs/failed/unknown_registry_*.json`
  con `hresult` y `registry_candidates[]` en el reporte.
- `scripts/build_and_warm.ps1` (sin flags) construye
  `D3D12MeshletRender.exe`, levanta el flujo offline, ejecuta el sample con el
  proxy y termina exit 0 con `logs/capture.jsonl` conteniendo eventos del
  sample y sin crashes.
- `refs/` intacto.
