#include "log.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <share.h>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "sha256.h"

namespace mh {
namespace {

constexpr size_t kMaxLines = 100000;            // lineas en cola antes de descartar
constexpr size_t kMaxLineBytes = 64u << 20;     // bytes de lineas en cola
constexpr size_t kMaxDumpBytes = 64u << 20;     // bytes de blobs pendientes de volcar
constexpr size_t kMaxDumps = 512;
constexpr size_t kThrottleCap = 8192;
constexpr uint64_t kThrottleWindowUs = 1000000ull;  // 1 s
constexpr size_t kRecentCap = 64;                  // ring de ultimos eventos
constexpr size_t kRecentLineBytes = 512;

// Ring fijo (sin heap) de las ultimas lineas formateadas para el crash handler.
// Los escritores se serializan con g_recentMu; el lector de crash usa un
// seqlock optimista sin locks bloqueantes ni asignaciones.
struct RecentRing {
    char lines[kRecentCap][kRecentLineBytes];
    uint16_t lens[kRecentCap];
    uint32_t head = 0;
    uint32_t count = 0;
};
RecentRing g_recent{};
std::atomic<uint32_t> g_recentSeq{0};
std::mutex g_recentMu;

void PushRecentLine(const std::string& line) {
    try {
        size_t n = line.size();
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) --n;
        if (n >= kRecentLineBytes) n = kRecentLineBytes - 1;
        std::lock_guard<std::mutex> lk(g_recentMu);
        const uint32_t seq = g_recentSeq.load(std::memory_order_relaxed);
        g_recentSeq.store(seq + 1, std::memory_order_release);  // impar: escribiendo
        std::memcpy(g_recent.lines[g_recent.head], line.data(), n);
        g_recent.lines[g_recent.head][n] = '\0';
        g_recent.lens[g_recent.head] = static_cast<uint16_t>(n);
        g_recent.head = (g_recent.head + 1) % kRecentCap;
        if (g_recent.count < kRecentCap) ++g_recent.count;
        g_recentSeq.store(seq + 2, std::memory_order_release);  // par: estable
    } catch (...) {
    }
}

bool EnsureDirTreeW(const std::wstring& path) {
    if (path.empty()) return false;
    try {
        for (size_t i = 0; i < path.size(); ++i) {
            const wchar_t c = path[i];
            if (c != L'\\' && c != L'/') continue;
            if (i == 0) continue;
            if (i == 2 && path[1] == L':') continue;
            const std::wstring part = path.substr(0, i);
            if (!part.empty()) CreateDirectoryW(part.c_str(), nullptr);
        }
        if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            const DWORD attrs = GetFileAttributesW(path.c_str());
            return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
        }
        const DWORD attrs = GetFileAttributesW(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
    } catch (...) {
        return false;
    }
}

std::wstring CurrentExePathW() {
    try {
        std::vector<wchar_t> buf(1024);
        for (;;) {
            const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
            if (n == 0) return L"";
            if (n < buf.size() - 1 || buf.size() >= 32768) return std::wstring(buf.data(), n);
            buf.resize(buf.size() * 2);
        }
    } catch (...) {
        return L"";
    }
}

struct DumpJob {
    std::wstring path;
    std::vector<uint8_t> data;
    uint64_t hash = 0;
    bool overwrite = false;  // JSON de fallo actualizable si cambia hr/source
};

struct ThrottleEntry {
    uint64_t windowStartUs = 0;
    uint32_t suppressed = 0;
};

// Estado del logger en heap y nunca destruido (ver LogShutdownNoJoin).
struct LoggerState {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::string> lines;
    size_t lineBytes = 0;
    std::deque<DumpJob> dumps;
    size_t dumpBytes = 0;
    uint64_t droppedLines = 0;
    std::unordered_map<uint64_t, ThrottleEntry> throttle;
    std::unordered_map<uint64_t, uint32_t> diagCount;  // key -> veces vistas
    std::unordered_set<uint64_t> dumpSeen;             // rutas de dump ya encoladas
    bool started = false;
    std::atomic<bool> stop{false};
    std::thread thread;

    std::wstring logDir;
    std::wstring capturePath;
    std::wstring shadersDir;
    std::wstring failedDir;
    std::atomic<bool> dump{false};
    std::atomic<bool> capture{true};
    std::atomic<bool> enabled{false};

    std::once_flag timeOnce;
    LARGE_INTEGER freq{};
    LARGE_INTEGER origin{};
};

std::atomic<LoggerState*> g_state{nullptr};

// Devuelve el estado sin asignarlo (seguro bajo loader lock / antes de init).
LoggerState* PeekState() { return g_state.load(std::memory_order_acquire); }

// Devuelve el estado, asignandolo perezosamente. No usa call_once para que un
// fallo de asignacion no deje el logger inutilizable.
LoggerState* GetState() {
    LoggerState* s = g_state.load(std::memory_order_acquire);
    if (s) return s;
    LoggerState* fresh = new (std::nothrow) LoggerState();
    if (!fresh) return nullptr;
    LoggerState* expected = nullptr;
    if (g_state.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel)) return fresh;
    delete fresh;
    return expected;
}

// ---------------------------------------------------------------- tiempo -----

void InitTime(LoggerState& st) {
    std::call_once(st.timeOnce, [&st] {
        QueryPerformanceFrequency(&st.freq);
        QueryPerformanceCounter(&st.origin);
        if (st.freq.QuadPart <= 0) st.freq.QuadPart = 1;
    });
}

// ---------------------------------------------------------------- ficheros ---

FILE* OpenAppend(const std::wstring& path) {
    return _wfsopen(path.c_str(), L"ab", _SH_DENYNO);
}

void WriteDumps(const std::deque<DumpJob>& jobs) {
    if (jobs.empty()) return;
    for (const DumpJob& j : jobs) {
        const size_t slash = j.path.find_last_of(L'\\');
        if (slash != std::wstring::npos) CreateDirectoryW(j.path.substr(0, slash).c_str(), nullptr);
        if (!j.overwrite && GetFileAttributesW(j.path.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        FILE* f = _wfsopen(j.path.c_str(), L"wb", _SH_DENYWR);
        if (!f) continue;
        if (!j.data.empty()) fwrite(j.data.data(), 1, j.data.size(), f);
        fflush(f);
        fclose(f);
    }
}

// Escritura sincrona y durable (temp + flush + MoveFileExW replace). Si la
// escritura atomica falla, sobrescribe directamente con flush.
bool WriteFileSyncAtomic(const std::wstring& path, const char* data, size_t len) {
    try {
        const size_t slash = path.find_last_of(L'\\');
        if (slash != std::wstring::npos) EnsureDirTreeW(path.substr(0, slash));
        static std::atomic<uint64_t> counter{0};
        const uint64_t c = counter.fetch_add(1, std::memory_order_relaxed);
        wchar_t suffix[96];
        swprintf_s(suffix, L".%lu.%llu.tmp", (unsigned long)GetCurrentProcessId(),
                   (unsigned long long)c);
        std::wstring tmp = path + suffix;
        bool ok = false;
        if (len <= 0xFFFFFFFFull) {
            HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                   nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                ok = WriteFile(h, data, static_cast<DWORD>(len), &written, nullptr) != 0 && written == len;
                if (ok) ok = FlushFileBuffers(h) != 0;
                CloseHandle(h);
                if (ok) {
                    ok = MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
                }
                if (!ok) DeleteFileW(tmp.c_str());
            }
        }
        if (!ok && len <= 0xFFFFFFFFull) {
            HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                ok = WriteFile(h, data, static_cast<DWORD>(len), &written, nullptr) != 0 && written == len;
                if (ok) FlushFileBuffers(h);
                CloseHandle(h);
            }
        }
        return ok;
    } catch (...) {
        return false;
    }
}

bool AppendCaptureLineSync(const std::wstring& path, const std::string& line) {
    try {
        std::lock_guard<std::mutex> lk(CaptureFileMutex());
        FILE* f = _wfsopen(path.c_str(), L"ab", _SH_DENYNO);
        if (!f) return false;
        const bool ok = line.empty() || fwrite(line.data(), 1, line.size(), f) == line.size();
        fflush(f);
        fclose(f);
        return ok;
    } catch (...) {
        return false;
    }
}

std::string BuildEventLine(const char* type, const std::string& fields) {
    char hdr[96];
    std::snprintf(hdr, sizeof hdr, "{\"time_us\":%llu,\"qpc\":%llu,\"type\":\"%s\"",
                  static_cast<unsigned long long>(NowUs()), static_cast<unsigned long long>(NowQpc()), type);
    std::string line(hdr);
    if (!fields.empty()) {
        line += ',';
        line += fields;
    }
    line += "}\n";
    return line;
}

void FlushLoop(LoggerState* st) {
    for (;;) {
        std::deque<std::string> lines;
        std::deque<DumpJob> dumps;
        uint64_t dropped = 0;
        {
            std::unique_lock<std::mutex> lk(st->mu);
            if (st->lines.empty() && st->dumps.empty()) {
                if (st->stop.load(std::memory_order_relaxed)) return;
                // Despierta con el primer evento (notify_one) o a los 100 ms; lo
                // que llegue mientras se escribe se agrupa en el siguiente lote.
                st->cv.wait_for(lk, std::chrono::milliseconds(100));
            }
            lines.swap(st->lines);
            dumps.swap(st->dumps);
            st->lineBytes = 0;
            st->dumpBytes = 0;
            dropped = st->droppedLines;
            st->droppedLines = 0;
            if (st->stop.load() && lines.empty() && dumps.empty()) return;
        }
        try {
            WriteDumps(dumps);
        } catch (...) {
        }
        if (lines.empty() && !dropped) continue;
        {
            std::lock_guard<std::mutex> flk(CaptureFileMutex());
            FILE* f = OpenAppend(st->capturePath);
            if (!f) {
                // no se puede escribir: desactivar para no acumular memoria
                st->enabled.store(false);
                continue;
            }
            if (dropped) {
                // B1: misma forma que cualquier linea (time_us, qpc, type).
                LARGE_INTEGER c;
                QueryPerformanceCounter(&c);
                uint64_t qpc = (uint64_t)c.QuadPart;
                uint64_t tUs = 0;
                const int64_t delta = c.QuadPart - st->origin.QuadPart;
                if (delta > 0) {
                    const uint64_t fq = (uint64_t)st->freq.QuadPart;
                    const uint64_t du = (uint64_t)delta;
                    tUs = (du / fq) * 1000000ull + ((du % fq) * 1000000ull) / fq;
                }
                fprintf(f, "{\"time_us\":%llu,\"qpc\":%llu,\"type\":\"log_dropped\",\"count\":%llu}\n",
                        (unsigned long long)tUs, (unsigned long long)qpc, (unsigned long long)dropped);
            }
            for (const std::string& l : lines) fwrite(l.data(), 1, l.size(), f);
            fflush(f);
            fclose(f);
        }
    }
}

void EnsureStartedLocked(LoggerState& st) {
    if (st.started) return;
    st.started = true;
    st.thread = std::thread(FlushLoop, &st);
}

// ------------------------------------------------------------------ JSON -----

void AppendEscaped(std::string& out, const char* p, size_t n) {
    static const char* kHex = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)p[i];
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                out += "\\u00";
                out += kHex[c >> 4];
                out += kHex[c & 15];
            } else {
                out += (char)c;
            }
        }
    }
}

void InitTimeChecked(LoggerState& st) { InitTime(st); }

// Encola un dump en <dir>/<shaHex>.<stage>.dxil. Comprueba los topes ANTES de
// copiar el bytecode al vector (M2). La clave de dedupe es la ruta completa
// (shaHex + stage): el contenido es direccionado por hash, de modo que un
// mismo bytecode no se reescribe. Los blobs DXIL rechazados (logs/failed/*.dxil)
// solo se encolan si MESH_HYBRID_DUMP=1 (opt-in documentado en log.h); el JSON
// de fallo se escribe siempre.
void EnqueueDump(const std::wstring& dir, const std::string& shaHex, const char* stage, const void* data, size_t len,
                 const wchar_t* ext = L"dxil") {
    LoggerState* st = PeekState();
    if (!st || !st->enabled.load() || !st->dump.load() || !data || !len || !stage) return;
    if (len > kMaxDumpBytes) return;  // imposible aunque haya hueco contable
    try {
        DumpJob j;
        j.path = dir + L"\\" + std::wstring(shaHex.begin(), shaHex.end()) + L"." +
                 std::wstring(stage, stage + strlen(stage)) + L"." + ext;
        j.hash = Fnv1a64(j.path.data(), j.path.size() * sizeof(wchar_t));
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->dumpSeen.count(j.hash)) return;  // una sola vez por ruta
        if (st->dumps.size() >= kMaxDumps || st->dumpBytes + len > kMaxDumpBytes) return;
        j.data.assign((const uint8_t*)data, (const uint8_t*)data + len);
        st->dumpSeen.insert(j.hash);
        st->dumpBytes += len;
        st->dumps.push_back(std::move(j));
        EnsureStartedLocked(*st);
        st->cv.notify_one();
    } catch (...) {
    }
}

}  // namespace

std::mutex& CaptureFileMutex() noexcept {
    static std::mutex m;
    return m;
}

bool LogInit(const std::wstring& logDir, bool dumpEnabled, bool deferred, const std::wstring& registryPath,
             bool captureEnabled) {
    LoggerState* st = GetState();
    if (!st) return false;
    try {
        InitTimeChecked(*st);
        st->enabled.store(false);
        st->logDir = logDir;
        st->dump.store(dumpEnabled);
        st->capture.store(captureEnabled || dumpEnabled);
        if (logDir.empty()) return false;
        if (!EnsureDirTreeW(logDir)) return false;
        const DWORD attrs = GetFileAttributesW(logDir.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return false;
        st->capturePath = logDir + L"\\capture.jsonl";
        st->shadersDir = logDir + L"\\shaders";
        st->failedDir = logDir + L"\\failed";
        CreateDirectoryW(st->failedDir.c_str(), nullptr);
        CreateDirectoryW(st->shadersDir.c_str(), nullptr);
        // session_start sincrono (el fichero puede tener ya el marcador temprano
        // proxy_attach escrito por DllMain: se hace append).
        std::string f;
        JsonAdd(f, "log_dir", JsonStrW(logDir));
        JsonAdd(f, "exe", JsonStrW(CurrentExePathW()));
        JsonAdd(f, "dump", JsonBool(dumpEnabled));
        JsonAdd(f, "deferred", JsonBool(deferred));
        JsonAdd(f, "registry_path", registryPath.empty() ? "null" : JsonStrW(registryPath));
        const std::string line = BuildEventLine("session_start", f);
        if (!AppendCaptureLineSync(st->capturePath, line)) return false;
        PushRecentLine(line);
        st->enabled.store(true);
        return true;
    } catch (...) {
        st->enabled.store(false);
        return false;
    }
}

bool LogIsEnabled() {
    LoggerState* st = PeekState();
    return st && st->enabled.load();
}
bool CaptureIsEnabled() {
    LoggerState* st = PeekState();
    return st && st->enabled.load() && st->capture.load();
}
bool DumpIsEnabled() {
    LoggerState* st = PeekState();
    return st && st->dump.load() && st->enabled.load();
}
const std::wstring& LogDir() {
    LoggerState* st = PeekState();
    static const std::wstring kEmpty;
    return st ? st->logDir : kEmpty;
}

uint64_t NowQpc() {
    LoggerState* st = GetState();
    if (!st) return 0;
    InitTimeChecked(*st);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}

uint64_t NowUs() {
    LoggerState* st = GetState();
    if (!st) return 0;
    InitTimeChecked(*st);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const int64_t d = c.QuadPart - st->origin.QuadPart;
    if (d <= 0) return 0;
    // conversion evitando desbordar: us * freq puede pasarse de 64 bits con sesiones largas
    const uint64_t f = (uint64_t)st->freq.QuadPart;
    const uint64_t du = (uint64_t)d;
    return (du / f) * 1000000ull + ((du % f) * 1000000ull) / f;
}

void EmitImpl(const char* type, const std::string& fields, const std::string& dedupeKey, bool force) {
    LoggerState* st = PeekState();
    if (!st || !st->enabled.load()) return;
    if (!force && !st->capture.load()) return;
    try {
        const uint64_t tUs = NowUs();
        const uint64_t qpc = NowQpc();
        uint32_t repeats = 1;
        if (!dedupeKey.empty()) {
            const uint64_t sig = Fnv1a64(dedupeKey.data(), dedupeKey.size());
            std::lock_guard<std::mutex> lk(st->mu);
            auto it = st->throttle.find(sig);
            if (it != st->throttle.end() && tUs >= it->second.windowStartUs &&
                tUs - it->second.windowStartUs < kThrottleWindowUs) {
                ++it->second.suppressed;
                return;
            }
            if (it != st->throttle.end()) {
                repeats = it->second.suppressed + 1;
                it->second.windowStartUs = tUs;
                it->second.suppressed = 0;
            } else if (st->throttle.size() < kThrottleCap) {
                st->throttle.emplace(sig, ThrottleEntry{tUs, 0});
            }
        }
        std::string line;
        line.reserve(128 + fields.size());
        line += "{\"time_us\":";
        line += std::to_string(tUs);
        line += ",\"qpc\":";
        line += std::to_string(qpc);
        line += ",\"type\":\"";
        AppendEscaped(line, type, strlen(type));
        line += '"';
        if (repeats > 1) {
            line += ",\"repeats\":";
            line += std::to_string(repeats);
        }
        if (!fields.empty()) {
            line += ',';
            line += fields;
        }
        line += "}\n";
        PushRecentLine(line);
        std::lock_guard<std::mutex> lk(st->mu);
        if (st->lines.size() >= kMaxLines || st->lineBytes + line.size() > kMaxLineBytes) {
            ++st->droppedLines;
            return;
        }
        st->lines.push_back(std::move(line));
        st->lineBytes += st->lines.back().size();
        EnsureStartedLocked(*st);
        st->cv.notify_one();
    } catch (...) {
        // nunca propagar al juego
    }
}

void Emit(const char* type, const std::string& fields, const std::string& dedupeKey) {
    EmitImpl(type, fields, dedupeKey, false);
}

void DiagLog(const char* level, const std::string& msg) {
    LoggerState* st = PeekState();
    if (!st || !st->enabled.load()) return;
    try {
        // Limite por mensaje: primeras 8 veces y luego solo cada 1024.
        const uint64_t key = Fnv1a64(msg.data(), msg.size());
        uint32_t n = 0;
        {
            std::lock_guard<std::mutex> lk(st->mu);
            n = ++st->diagCount[key];
        }
        if (n > 8 && (n & 1023u) != 0) return;
        std::string f;
        JsonAdd(f, "level", JsonStr(level));
        JsonAdd(f, "msg", JsonStr(msg));
        // Los diagnosticos (incluidos fallos/warnings) siguen activos con la
        // captura opt-in desactivada; solo se suprimen los eventos capture-only.
        EmitImpl("log", f, std::string(), true);
    } catch (...) {
    }
}

void QueueShaderDump(const std::string& shaHex, const char* stage, const void* data, size_t len) {
    LoggerState* st = PeekState();
    if (!st) return;
    EnqueueDump(st->shadersDir, shaHex, stage, data, len);
}

void QueueFailedShaderDump(const std::string& shaHex, const char* stage, const void* data, size_t len) {
    LoggerState* st = PeekState();
    if (!st) return;
    EnqueueDump(st->failedDir, shaHex, stage, data, len);
}

void QueueRsSidecar(uint64_t rootSigHash64, const char* kind, const void* data, size_t len) {
    LoggerState* st = PeekState();
    if (!st || !st->enabled.load() || !st->dump.load() || st->logDir.empty()) return;
    if (!kind || !data || !len) return;
    char h16[24];
    snprintf(h16, sizeof h16, "%016llx", static_cast<unsigned long long>(rootSigHash64));
    EnqueueDump(st->logDir + L"\\rs", std::string(h16), kind, data, len, L"bin");
}

void QueuePsoFailure(const std::string& msHash, const std::string& psHash, const std::string& asHash, int32_t hr,
                     const char* source, const PsoFailureContext* ctx) {
    LoggerState* st = PeekState();
    if (!st || !st->enabled.load() || st->logDir.empty()) return;
    try {
        char hrb[16];
        snprintf(hrb, sizeof hrb, "0x%08x", (unsigned)hr);
        const char* src = source ? source : "CreatePipelineState";
        std::string content = "{\"time_us\":";
        content += std::to_string(NowUs());
        content += ",\"type\":\"pso_failed\",\"source\":";
        content += JsonStr(src);
        // hresult + alias historico hr (compatibilidad con Hito 1).
        content += ",\"hr\":\"";
        content += hrb;
        content += "\",\"hresult\":\"";
        content += hrb;
        content += "\",\"ms_hash\":";
        content += msHash.empty() ? "null" : JsonStr(msHash);
        content += ",\"ps_hash\":";
        content += psHash.empty() ? "null" : JsonStr(psHash);
        content += ",\"as_hash\":";
        content += asHash.empty() ? "null" : JsonStr(asHash);
        content += ",\"layout_hash\":";
        content += (ctx && !ctx->layoutHash.empty()) ? JsonStr(ctx->layoutHash) : "null";
        content += ",\"root_sig_hash\":";
        content += (ctx && !ctx->rootSigHash.empty()) ? JsonStr(ctx->rootSigHash) : "null";
        content += ",\"flags\":";
        content += (ctx && ctx->hasFlags) ? std::to_string(ctx->flags) : "null";
        content += ",\"reason\":";
        content += JsonStr((ctx && !ctx->reason.empty()) ? ctx->reason : std::string(src));
        content += ",\"mesh_group_id\":";
        content += (ctx && ctx->hasMeshGroupId) ? std::to_string(ctx->meshGroupId) : "null";
        content += "}\n";
        DumpJob j;
        if (ctx && ctx->contractName) {
            // <mesh_group_id|unknown>_<ms_hash16>.json (Hito 3)
            std::string h16 = "0000000000000000";
            if (msHash.size() >= 16) {
                bool hexOk = true;
                uint8_t bytes[8] = {};
                for (int i = 0; i < 16; ++i) {
                    const char c = msHash[static_cast<size_t>(i)];
                    int v = -1;
                    if (c >= '0' && c <= '9') v = c - '0';
                    else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
                    else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
                    if (v < 0) {
                        hexOk = false;
                        break;
                    }
                    if ((i & 1) == 0)
                        bytes[i / 2] = static_cast<uint8_t>(v << 4);
                    else
                        bytes[i / 2] |= static_cast<uint8_t>(v);
                }
                if (hexOk) {
                    uint64_t v = 0;
                    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(bytes[i]) << (8 * i);
                    char b[32];
                    snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
                    h16 = b;
                }
            }
            const std::string mg = (ctx->hasMeshGroupId && ctx->meshGroupId != 0)
                                       ? std::to_string(ctx->meshGroupId)
                                       : std::string("unknown");
            j.path = st->failedDir + L"\\" + std::wstring(mg.begin(), mg.end()) + L"_" +
                     std::wstring(h16.begin(), h16.end()) + L".json";
        } else if (msHash.empty()) {
            char name[96];
            char h16[17];
            snprintf(h16, sizeof h16, "%016llx", (unsigned long long)Fnv1a64(src, strlen(src)));
            snprintf(name, sizeof name, "unknown_%08x_%s.json", (unsigned)hr, h16);
            j.path = st->failedDir + L"\\" + std::wstring(name, name + strlen(name));
        } else {
            j.path = st->failedDir + L"\\" + std::wstring(msHash.begin(), msHash.end()) + L".json";
        }
        // Obs. 5: la clave de dedupe incluye hr y source, no solo la ruta, para
        // no suprimir fallos distintos del mismo ms_hash. El JSON se sobrescribe.
        std::wstring dedupe = j.path;
        dedupe += L'|';
        dedupe += std::wstring(hrb, hrb + strlen(hrb));
        dedupe += L'|';
        dedupe += std::wstring(src, src + strlen(src));
        j.hash = Fnv1a64(dedupe.data(), dedupe.size() * sizeof(wchar_t));
        j.overwrite = true;
        if (content.size() > kMaxDumpBytes) return;
        // Dedupe por (ruta, hr, source) bajo mutex; la escritura del JSON es
        // SINCRONA (no depende del hilo flusher): un crash inmediato no lo pierde.
        {
            std::lock_guard<std::mutex> lk(st->mu);
            if (st->dumpSeen.count(j.hash)) return;
            st->dumpSeen.insert(j.hash);
        }
        CreateDirectoryW(st->failedDir.c_str(), nullptr);
        if (!WriteFileSyncAtomic(j.path, content.data(), content.size())) {
            DiagLog("warn", "QueuePsoFailure: no se pudo escribir JSON de fallo sincronamente");
        }
    } catch (...) {
    }
}

void LogFlushBestEffort() noexcept {
    try {
        LoggerState* st = PeekState();
        if (!st) return;
        std::unique_lock<std::mutex> lk(st->mu, std::try_to_lock);
        if (!lk.owns_lock()) return;
        if (!st->dumps.empty()) {
            try {
                WriteDumps(st->dumps);
            } catch (...) {
            }
            st->dumps.clear();
            st->dumpBytes = 0;
        }
        if (st->lines.empty() && st->droppedLines == 0) return;
        if (st->capturePath.empty()) return;
        // No bloquear en best-effort (crash handler): si otro writer tiene el
        // mutex de captura, las lineas quedan en cola para el flusher.
        std::unique_lock<std::mutex> capLk(CaptureFileMutex(), std::try_to_lock);
        if (!capLk.owns_lock()) return;
        FILE* f = OpenAppend(st->capturePath);
        if (!f) return;
        if (st->droppedLines) {
            LARGE_INTEGER c;
            QueryPerformanceCounter(&c);
            const uint64_t qpc = static_cast<uint64_t>(c.QuadPart);
            uint64_t tUs = 0;
            const int64_t delta = c.QuadPart - st->origin.QuadPart;
            if (delta > 0) {
                const uint64_t fq = static_cast<uint64_t>(st->freq.QuadPart);
                const uint64_t du = static_cast<uint64_t>(delta);
                tUs = (du / fq) * 1000000ull + ((du % fq) * 1000000ull) / fq;
            }
            fprintf(f, "{\"time_us\":%llu,\"qpc\":%llu,\"type\":\"log_dropped\",\"count\":%llu}\n",
                    static_cast<unsigned long long>(tUs), static_cast<unsigned long long>(qpc),
                    static_cast<unsigned long long>(st->droppedLines));
        }
        for (const std::string& l : st->lines) fwrite(l.data(), 1, l.size(), f);
        fflush(f);
        fclose(f);
        st->lines.clear();
        st->lineBytes = 0;
        st->droppedLines = 0;
    } catch (...) {
    }
}

size_t SnapshotRecentLines(char* outFlat, size_t stride, size_t maxLines) noexcept {
    if (!outFlat || stride < 2 || maxLines == 0) return 0;
    if (maxLines > kRecentCap) maxLines = kRecentCap;
    for (size_t attempt = 0; attempt < 16; ++attempt) {
        const uint32_t s1 = g_recentSeq.load(std::memory_order_acquire);
        if (s1 & 1u) continue;  // escritor en curso: reintentar
        const uint32_t count = g_recent.count < kRecentCap ? g_recent.count : static_cast<uint32_t>(kRecentCap);
        const uint32_t head = g_recent.head;
        const size_t n = count < maxLines ? static_cast<size_t>(count) : maxLines;
        uint16_t lens[kRecentCap];
        char tmp[kRecentCap][kRecentLineBytes];
        const size_t total = g_recent.count < kRecentCap ? g_recent.count : kRecentCap;
        for (uint32_t i = 0; i < total; ++i) {
            const uint32_t idx = (head + kRecentCap - total + i) % kRecentCap;
            const uint16_t len = g_recent.lens[idx];
            const size_t clen = len < kRecentLineBytes ? len : (kRecentLineBytes - 1);
            std::memcpy(tmp[i], g_recent.lines[idx], clen);
            tmp[i][clen] = '\0';
            lens[i] = static_cast<uint16_t>(clen);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t s2 = g_recentSeq.load(std::memory_order_acquire);
        if (s1 != s2 || (s2 & 1u)) continue;
        const size_t start = total > n ? (total - n) : 0;
        const size_t outN = total - start;
        for (size_t i = 0; i < outN; ++i) {
            const size_t clen = lens[start + i] < stride - 1 ? lens[start + i] : (stride - 1);
            std::memcpy(outFlat + i * stride, tmp[start + i], clen);
            outFlat[i * stride + clen] = '\0';
        }
        return outN;
    }
    // Fallback: copia best-effort sin garantia de consistencia.
    const uint32_t s1 = g_recentSeq.load(std::memory_order_relaxed);
    (void)s1;
    const uint32_t total = g_recent.count < kRecentCap ? g_recent.count : kRecentCap;
    const size_t n = total < maxLines ? total : maxLines;
    const size_t start = total > n ? (total - n) : 0;
    for (size_t i = 0; i < n; ++i) {
        const uint32_t idx = (g_recent.head + kRecentCap - total + start + i) % kRecentCap;
        const size_t clen = g_recent.lens[idx] < stride - 1 ? g_recent.lens[idx] : (stride - 1);
        std::memcpy(outFlat + i * stride, g_recent.lines[idx], clen);
        outFlat[i * stride + clen] = '\0';
    }
    return n;
}

void LogShutdown() {
    LoggerState* st = PeekState();
    if (!st) return;
    bool haveThread = false;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->stop.store(true);
        st->cv.notify_all();
        haveThread = st->started && st->thread.joinable();
    }
    if (haveThread && st->thread.get_id() != std::this_thread::get_id()) st->thread.join();
    st->enabled.store(false);
}

void LogShutdownNoJoin() {
    // M3: sin join y sin asignar estado (seguro bajo loader lock). Vuelca lo
    // pendiente best-effort (try_lock) antes de marcar stop/desactivar.
    LogFlushBestEffort();
    LoggerState* st = PeekState();
    if (!st) return;
    st->enabled.store(false);
    st->stop.store(true);
    st->cv.notify_all();
}

std::string JsonStr(const std::string& utf8) {
    std::string out = "\"";
    AppendEscaped(out, utf8.data(), utf8.size());
    out += '"';
    return out;
}

std::string JsonStrW(const std::wstring& s) {
    if (s.empty()) return "\"\"";
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "\"\"";
    std::string u;
    u.resize((size_t)n);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), u.data(), n, nullptr, nullptr);
    return JsonStr(u);
}

std::string JsonPtr(const void* p) {
    char b[32];
    snprintf(b, sizeof b, "0x%llx", (unsigned long long)(uintptr_t)p);
    return std::string("\"") + b + "\"";
}

std::string JsonPtrOrNull(const void* p) { return p ? JsonPtr(p) : "null"; }

std::string JsonU64(uint64_t v) { return std::to_string(v); }
std::string JsonI64(int64_t v) { return std::to_string(v); }

void JsonAdd(std::string& fields, const char* key, const std::string& raw) {
    if (!fields.empty()) fields += ',';
    fields += '"';
    fields += key;
    fields += "\":";
    fields += raw;
}

}  // namespace mh
