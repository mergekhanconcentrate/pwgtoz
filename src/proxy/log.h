// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
// Logger asincrono NDJSON (logs/capture.jsonl) + volcado de shaders.
// - La hebra que llama (render thread) solo formatea y encola; nunca hace I/O.
// - Un hilo flusher escribe en disco cada ~100 ms o cuando la cola crece.
// - Throttle de eventos repetidos por clave (ventana 1 s) con campo "repeats".
// - Si no se puede abrir/crear el directorio de logs, se desactiva sin romper.
// - El estado se asigna en heap y no se destruye al descargar el modulo: el
//   shutdown desde DllMain (LogShutdownNoJoin) solo senaliza stop y no hace join.
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace mh {

// Mutex compartido de escritura a capture.jsonl: serializa TODOS los writers
// (flusher asincrono, session_start/AppendCaptureLineSync, LogFlushBestEffort,
// EmitClTrace y marcador temprano proxy_attach) para evitar interleaving.
std::mutex& CaptureFileMutex() noexcept;

// Resuelve rutas (logDir ya calculado por proxy.cpp) y guarda dumpEnabled.
// Crea <logDir>, <logDir>\failed y <logDir>\shaders, y escribe de forma
// SINCRONA el evento session_start en <logDir>\capture.jsonl (append) antes
// de devolver; el hilo flusher solo se arranca al primer Emit/dump.
// captureEnabled=false (opt-in MESH_HYBRID_CAPTURE / DUMP): session_start y
// fallos sincronos de logs/failed siguen activos, pero los eventos de captura
// (Emit) se suprimen. dumpEnabled=true implica captura activa.
// Devuelve false si el logging queda desactivado. No crea hilos.
bool LogInit(const std::wstring& logDir, bool dumpEnabled, bool deferred = false,
             const std::wstring& registryPath = std::wstring(), bool captureEnabled = true);
bool LogIsEnabled();
// Captura NDJSON completa activa (MESH_HYBRID_CAPTURE=1 o MESH_HYBRID_DUMP=1).
bool CaptureIsEnabled();
bool DumpIsEnabled();
const std::wstring& LogDir();

// Tiempo: microsegundos desde el arranque del logger y QPC crudo.
uint64_t NowUs();
uint64_t NowQpc();

// Encola una linea {"time_us":..,"qpc":..,"type":..[,"repeats":N],<fields>}.
// fields: pares "clave":valor ya en JSON (sin llaves). Si dedupeKey no esta
// vacio, eventos identicos dentro de la ventana se suprimen y se resume en
// "repeats".
void Emit(const char* type, const std::string& fields, const std::string& dedupeKey = std::string());

// Diagnostico interno: evento {"type":"log","level":..,"msg":..}. Con limite
// de repeticiones por mensaje (primeras N + cada potencia de 2).
void DiagLog(const char* level, const std::string& msg);

// Encola el volcado de un bytecode a <logDir>/shaders/<sha256>.<stage>.dxil.
// Solo se escribe una vez por ruta (si existe, no se reescribe).
void QueueShaderDump(const std::string& shaHex, const char* stage, const void* data, size_t len);

// Igual que QueueShaderDump pero en <logDir>/failed/<sha256>.<stage>.dxil
// (bytecodes de un PSO mesh rechazado por el runtime/driver).
// Politica de volcado de blobs DXIL (Hito 1/2): el JSON de fallo en
// logs/failed/ se escribe SIEMPRE; los blobs DXIL rechazados (*.ms/ps/as.dxil)
// solo se vuelcan cuando MESH_HYBRID_DUMP=1 (opt-in) para acotar el uso de
// disco en juegos con muchos PSO fallidos. Esta excepcion esta documentada en
// log.cpp y en docs/ARCHITECTURE_MAP.md.
void QueueFailedShaderDump(const std::string& shaHex, const char* stage, const void* data, size_t len);

// Hito 4 (opt-in MESH_HYBRID_DUMP=1): volcado de root signatures para que
// mesh_warmer pueda reconstruir PSOs exactos en <logDir>\rs\<hash16>.<kind>.bin
// (kind = "orig" | "gfx" | "compute"). hash64 = SHA-256[:8] LE del blob orig.
void QueueRsSidecar(uint64_t rootSigHash64, const char* kind, const void* data, size_t len);

// Campos opcionales de diagnostico para QueuePsoFailure (Hito 2, obs. 3).
struct PsoFailureContext {
    std::string layoutHash;    // hex SHA-256 o vacio => null
    std::string rootSigHash;   // hex SHA-256 o vacio => null
    uint32_t flags = 0;        // MregFlags/runtime; solo se emite si hasFlags
    bool hasFlags = false;
    std::string reason;        // motivo textual; si vacio se usa `source`
    uint64_t meshGroupId = 0;  // solo se emite si hasMeshGroupId
    bool hasMeshGroupId = false;
    // Hito 3: nombre de fichero del contrato <mesh_group_id|unknown>_<ms_hash16>.json
    // (msHash16 = %016llx del primer uint64 LE del SHA-256; requiere msHash hex).
    bool contractName = false;
};

// Encola <logDir>/failed/<ms_hash>.json (se mantiene compatibilidad con el
// naming de Hito 1) con hresult/hresult alias hr, hashes, source, layout_hash,
// root_sig_hash, flags/reason y MeshGroupID cuando el driver/runtime rechaza
// un PSO. Si msHash esta vacio (stream desconocido / PSO no-mesh fallido) el
// nombre usa "unknown_<hr>_<fnv(source)>.json" (permitido por el contrato
// <mgid|unknown>_<ms_hash16>.json). La deduplicacion incluye hr y source en la
// clave; un fallo distinto sobre el mismo ms_hash actualiza el JSON.
void QueuePsoFailure(const std::string& msHash, const std::string& psHash, const std::string& asHash, int32_t hr,
                     const char* source = "CreatePipelineState", const PsoFailureContext* ctx = nullptr);

// Flush final bloqueante (join del flusher). No usar desde DllMain.
void LogShutdown();

// Flush best-effort SIN lanzar y SIN bloquearse: intenta lock con try_lock y,
// si lo obtiene, vuelca sincronamente lineas y dumps JSON pendientes a disco.
// Pensado para el crash handler y LogShutdownNoJoin.
void LogFlushBestEffort() noexcept;

// Copia hasta maxLines de las ultimas lineas formateadas (ring de 64, sin
// '\n') a outFlat con stride bytes por linea (cada una NUL-terminada).
// Seguro para el crash handler (sin asignar memoria ni tomar locks bloqueantes).
size_t SnapshotRecentLines(char* outFlat, size_t stride, size_t maxLines) noexcept;

// Senala stop al flusher SIN bloqueo ni join (seguro desde DllMain /
// DLL_PROCESS_DETACH bajo loader lock). Llama antes a LogFlushBestEffort y no
// hace join al hilo flusher.
void LogShutdownNoJoin();

// Helpers JSON.
std::string JsonStr(const std::string& utf8);
std::string JsonStrW(const std::wstring& s);
std::string JsonPtr(const void* p);
std::string JsonU64(uint64_t v);
std::string JsonI64(int64_t v);
inline std::string JsonBool(bool b) { return b ? "true" : "false"; }
// Appendea `"key":raw` a fields (antepone coma si fields no esta vacio).
void JsonAdd(std::string& fields, const char* key, const std::string& raw);
// Prefijo "0x<hex>" o null si p == nullptr.
std::string JsonPtrOrNull(const void* p);

}  // namespace mh
