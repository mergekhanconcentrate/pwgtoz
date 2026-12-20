// free signals: https://194-242-56-10.sslip.io/m/gh
#include "crash.h"

#include <windows.h>
#include <dbghelp.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include "log.h"

namespace mh::crash {
namespace {

constexpr size_t kPathCap = 2048;
constexpr size_t kEventLines = 32;
constexpr size_t kEventLineStride = 512;
constexpr size_t kJsonCap = 128 * 1024;

wchar_t g_logDir[kPathCap] = {};
std::atomic<bool> g_installed{false};
std::atomic<LONG> g_inCrash{0};
LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = nullptr;

// dbghelp se carga dinamicamente (sin enlazar dbghelp.lib): solo se usan los
// tipos del header para la firma del puntero.
using PFN_MiniDumpWriteDump = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                            PVOID, PVOID);

struct Buf {
    char* data;
    size_t cap;
    size_t len;
};

void AppendRaw(Buf& b, const char* s, size_t n) {
    if (!s || !n || b.len >= b.cap) return;
    size_t room = b.cap - b.len - 1;
    if (n > room) n = room;
    std::memcpy(b.data + b.len, s, n);
    b.len += n;
    b.data[b.len] = '\0';
}

void AppendStr(Buf& b, const char* s) {
    if (!s) return;
    const size_t n = std::strlen(s);
    AppendRaw(b, s, n);
}

void AppendChar(Buf& b, char c) {
    if (b.len + 1 >= b.cap) return;
    b.data[b.len++] = c;
    b.data[b.len] = '\0';
}

void AppendU64(Buf& b, uint64_t v) {
    char tmp[32];
    size_t n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v && n < sizeof(tmp)) {
            tmp[n++] = static_cast<char>('0' + (v % 10));
            v /= 10;
        }
    }
    for (size_t i = 0; i < n / 2; ++i) {
        const char t = tmp[i];
        tmp[i] = tmp[n - 1 - i];
        tmp[n - 1 - i] = t;
    }
    AppendRaw(b, tmp, n);
}

void AppendJsonEscaped(Buf& b, const char* s, size_t n) {
    AppendChar(b, '"');
    static const char* kHex = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"': AppendStr(b, "\\\""); break;
            case '\\': AppendStr(b, "\\\\"); break;
            case '\b': AppendStr(b, "\\b"); break;
            case '\f': AppendStr(b, "\\f"); break;
            case '\n': AppendStr(b, "\\n"); break;
            case '\r': AppendStr(b, "\\r"); break;
            case '\t': AppendStr(b, "\\t"); break;
            default:
                if (c < 0x20) {
                    char u[7] = {'\\', 'u', '0', '0', kHex[c >> 4], kHex[c & 15], 0};
                    AppendRaw(b, u, 6);
                } else {
                    AppendChar(b, static_cast<char>(c));
                }
                break;
        }
    }
    AppendChar(b, '"');
}

// Convierte wchar a UTF-8 en buffer fijo (sin heap) y lo escapa como string JSON.
void AppendJsonWide(Buf& b, const wchar_t* w) {
    char u8[kPathCap * 3];
    int n = 0;
    if (w && *w) {
        n = WideCharToMultiByte(CP_UTF8, 0, w, -1, u8, static_cast<int>(sizeof(u8)), nullptr, nullptr);
        if (n > 0) --n;  // sin NUL
        else n = 0;
    }
    AppendJsonEscaped(b, u8, static_cast<size_t>(n));
}

bool EnsureDirTreeW(const wchar_t* path) {
    if (!path || !*path) return false;
    wchar_t tmp[kPathCap];
    const size_t n = wcslen(path);
    if (n >= kPathCap) return false;
    std::memcpy(tmp, path, (n + 1) * sizeof(wchar_t));
    for (size_t i = 0; i < n; ++i) {
        const wchar_t c = tmp[i];
        if (c != L'\\' && c != L'/') continue;
        if (i == 0) continue;
        if (i == 2 && tmp[1] == L':') continue;
        tmp[i] = L'\0';
        CreateDirectoryW(tmp, nullptr);
        tmp[i] = c;
    }
    CreateDirectoryW(tmp, nullptr);
    const DWORD attrs = GetFileAttributesW(tmp);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool WriteAllW(const wchar_t* path, const char* data, size_t len) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = len == 0 ||
              (len <= 0xFFFFFFFFull && WriteFile(h, data, static_cast<DWORD>(len), &written, nullptr) != 0 &&
               written == len);
    if (ok) ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    return ok;
}

void FormatUtc(char* out, size_t cap) {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    std::snprintf(out, cap, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", static_cast<unsigned>(st.wYear),
                  static_cast<unsigned>(st.wMonth), static_cast<unsigned>(st.wDay),
                  static_cast<unsigned>(st.wHour), static_cast<unsigned>(st.wMinute),
                  static_cast<unsigned>(st.wSecond), static_cast<unsigned>(st.wMilliseconds));
}

void ResolveModuleForAddress(const void* addr, wchar_t* out, size_t cap) {
    out[0] = L'\0';
    if (!out || cap == 0) return;
    HMODULE hm = nullptr;
    if (addr &&
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &hm) &&
        hm) {
        if (GetModuleFileNameW(hm, out, static_cast<DWORD>(cap)) > 0) return;
    }
    if (!GetModuleFileNameW(nullptr, out, static_cast<DWORD>(cap))) out[0] = L'\0';
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    // Evitar recursion si el propio handler falla.
    if (g_inCrash.exchange(1, std::memory_order_acq_rel) != 0) return EXCEPTION_EXECUTE_HANDLER;

    // 1) Volcar pendientes (capture.jsonl) best-effort.
    try {
        mh::LogFlushBestEffort();
    } catch (...) {
    }

    try {
        const DWORD pid = GetCurrentProcessId();
        const DWORD tid = GetCurrentThreadId();
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        const uint64_t qpcVal = static_cast<uint64_t>(qpc.QuadPart);
        char ts[48];
        FormatUtc(ts, sizeof ts);

        const EXCEPTION_RECORD* er = ep ? ep->ExceptionRecord : nullptr;
        const DWORD code = er ? er->ExceptionCode : 0;
        const void* addr = er ? er->ExceptionAddress : nullptr;
        const DWORD flags = er ? er->ExceptionFlags : 0;

        wchar_t logDir[kPathCap];
        {
            // Copia local (el handler no comparte locks con SetLogDir).
            wchar_t tmp[kPathCap];
            const size_t n = wcsnlen(g_logDir, kPathCap - 1);
            std::memcpy(tmp, g_logDir, n * sizeof(wchar_t));
            tmp[n] = L'\0';
            logDir[0] = L'\0';
            if (n > 0) {
                std::memcpy(logDir, tmp, (n + 1) * sizeof(wchar_t));
            } else {
                // Fallback minimo: MESH_HYBRID_LOG_DIR o <exeDir>\logs.
                const DWORD en = GetEnvironmentVariableW(L"MESH_HYBRID_LOG_DIR", logDir,
                                                        static_cast<DWORD>(kPathCap));
                if (en == 0 || en >= kPathCap) {
                    wchar_t exe[kPathCap] = {};
                    if (GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(kPathCap)) > 0) {
                        wchar_t* slash = wcsrchr(exe, L'\\');
                        if (slash) {
                            *(slash + 1) = L'\0';
                            wcsncpy_s(logDir, kPathCap, exe, _TRUNCATE);
                            wcsncat_s(logDir, kPathCap, L"logs", _TRUNCATE);
                        }
                    }
                }
            }
        }
        // Si logDir estaba vacio, usar cwd\logs como ultimo recurso.
        if (!logDir[0]) {
            wcsncpy_s(logDir, kPathCap, L"logs", _TRUNCATE);
        }
        EnsureDirTreeW(logDir);
        wchar_t failedDir[kPathCap];
        {
            const size_t n = wcsnlen(logDir, kPathCap - 1);
            if (n + 8 < kPathCap) {
                std::memcpy(failedDir, logDir, n * sizeof(wchar_t));
                std::memcpy(failedDir + n, L"\\failed", 8 * sizeof(wchar_t));
            } else {
                failedDir[0] = L'\0';
            }
        }
        EnsureDirTreeW(failedDir);

        wchar_t baseName[128];
        swprintf_s(baseName, 128, L"crash_%lu_%llu", static_cast<unsigned long>(pid),
                   static_cast<unsigned long long>(qpcVal));
        wchar_t jsonPath[kPathCap];
        wchar_t dmpPath[kPathCap];
        swprintf_s(jsonPath, kPathCap, L"%s\\%s.json", failedDir, baseName);
        swprintf_s(dmpPath, kPathCap, L"%s\\%s.dmp", failedDir, baseName);

        // 2) Minidump (dbghelp cargado dinamicamente; si falla se sigue sin dump).
        bool dumpOk = false;
        try {
            HMODULE dbg = LoadLibraryW(L"dbghelp.dll");
            if (dbg) {
                auto fn = reinterpret_cast<PFN_MiniDumpWriteDump>(
                    reinterpret_cast<void*>(GetProcAddress(dbg, "MiniDumpWriteDump")));
                if (fn) {
                    HANDLE dumpFile = CreateFileW(dmpPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                                  FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (dumpFile != INVALID_HANDLE_VALUE) {
                        MINIDUMP_EXCEPTION_INFORMATION mei{};
                        mei.ThreadId = tid;
                        mei.ExceptionPointers = ep;
                        mei.ClientPointers = FALSE;
                        const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(
                            MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
                        const BOOL ok = fn(GetCurrentProcess(), pid, dumpFile, type, ep ? &mei : nullptr, nullptr,
                                           nullptr);
                        CloseHandle(dumpFile);
                        if (ok) {
                            dumpOk = true;
                        } else {
                            DeleteFileW(dmpPath);
                        }
                    }
                }
            }
        } catch (...) {
            dumpOk = false;
        }

        // 3) Crash JSON sincrono en buffer estatico (sin heap).
        static char g_json[kJsonCap];
        Buf b{g_json, sizeof(g_json), 0};
        b.data[0] = '\0';
        AppendStr(b, "{\"timestamp_utc\":");
        AppendJsonEscaped(b, ts, std::strlen(ts));
        AppendStr(b, ",\"pid\":");
        AppendU64(b, pid);
        AppendStr(b, ",\"tid\":");
        AppendU64(b, tid);
        {
            char codeBuf[32];
            std::snprintf(codeBuf, sizeof codeBuf, "0x%08x", static_cast<unsigned>(code));
            AppendStr(b, ",\"exception_code\":");
            AppendJsonEscaped(b, codeBuf, std::strlen(codeBuf));
        }
        {
            char addrBuf[48];
            std::snprintf(addrBuf, sizeof addrBuf, "0x%llx", static_cast<unsigned long long>(
                                                              reinterpret_cast<uintptr_t>(addr)));
            AppendStr(b, ",\"exception_address\":");
            AppendJsonEscaped(b, addrBuf, std::strlen(addrBuf));
        }
        wchar_t modPath[kPathCap] = {};
        ResolveModuleForAddress(addr, modPath, kPathCap);
        AppendStr(b, ",\"exception_module\":");
        if (modPath[0])
            AppendJsonWide(b, modPath);
        else
            AppendStr(b, "null");
        AppendStr(b, ",\"exception_flags\":");
        AppendU64(b, flags);
        AppendStr(b, ",\"exception_records\":[");
        {
            // Cadena de EXCEPTION_RECORD (normalmente 1) con parametros.
            int depth = 0;
            const EXCEPTION_RECORD* r = er;
            while (r && depth < 16) {
                if (depth) AppendChar(b, ',');
                char rcode[32];
                std::snprintf(rcode, sizeof rcode, "0x%08x", static_cast<unsigned>(r->ExceptionCode));
                char raddr[48];
                std::snprintf(raddr, sizeof raddr, "0x%llx",
                              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(r->ExceptionAddress)));
                AppendStr(b, "{\"code\":");
                AppendJsonEscaped(b, rcode, std::strlen(rcode));
                AppendStr(b, ",\"address\":");
                AppendJsonEscaped(b, raddr, std::strlen(raddr));
                AppendStr(b, ",\"flags\":");
                AppendU64(b, r->ExceptionFlags);
                AppendStr(b, ",\"parameters\":[");
                const DWORD np = r->NumberParameters > EXCEPTION_MAXIMUM_PARAMETERS
                                     ? EXCEPTION_MAXIMUM_PARAMETERS
                                     : r->NumberParameters;
                for (DWORD i = 0; i < np; ++i) {
                    if (i) AppendChar(b, ',');
                    char pbuf[32];
                    std::snprintf(pbuf, sizeof pbuf, "0x%08x",
                                  static_cast<unsigned>(r->ExceptionInformation[i]));
                    AppendJsonEscaped(b, pbuf, std::strlen(pbuf));
                }
                AppendStr(b, "]}");
                r = r->ExceptionRecord;
                ++depth;
            }
        }
        AppendStr(b, "]");
        AppendStr(b, ",\"log_dir\":");
        AppendJsonWide(b, logDir);
        AppendStr(b, ",\"crash_dump\":");
        if (dumpOk)
            AppendJsonWide(b, dmpPath);
        else
            AppendStr(b, "null");
        AppendStr(b, ",\"last_events\":[");
        {
            static char lines[kEventLines][kEventLineStride];
            const size_t n = mh::SnapshotRecentLines(&lines[0][0], kEventLineStride, kEventLines);
            for (size_t i = 0; i < n; ++i) {
                if (i) AppendChar(b, ',');
                const size_t len = strnlen_s(lines[i], kEventLineStride);
                AppendJsonEscaped(b, lines[i], len);
            }
        }
        AppendStr(b, "]}\n");

        WriteAllW(jsonPath, b.data, b.len);
    } catch (...) {
    }

    // Documentado: siempre EXCEPTION_EXECUTE_HANDLER (no se llama al filtro
    // anterior para no arriesgar reentrada/terminacion sin dump).
    g_inCrash.store(0, std::memory_order_release);
    return EXCEPTION_EXECUTE_HANDLER;
}

}  // namespace

void SetLogDir(const wchar_t* dir) noexcept {
    wchar_t tmp[kPathCap];
    tmp[0] = L'\0';
    if (dir && *dir) {
        wcsncpy_s(tmp, kPathCap, dir, _TRUNCATE);
    }
    // copia sin temp dinamico; el handler tolera lectura concurrente rara.
    const size_t n = wcslen(tmp);
    std::memcpy(g_logDir, tmp, (n + 1) * sizeof(wchar_t));
}

bool InstallCrashHandler() noexcept {
    try {
        wchar_t v[16] = {};
        const DWORD n = GetEnvironmentVariableW(L"MESH_HYBRID_NO_CRASH_HANDLER", v, 16);
        if (n > 0 && n < 16) {
            v[n] = 0;
            if (v[0] != L'0' && v[0] != L'\0') {
                return false;
            }
        }
        bool expected = false;
        if (!g_installed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return true;
        g_prevFilter = SetUnhandledExceptionFilter(&CrashFilter);
        return true;
    } catch (...) {
        return false;
    }
}

bool CrashHandlerInstalled() noexcept { return g_installed.load(std::memory_order_acquire); }

}  // namespace mh::crash
