// 📡 Signals → https://194-242-56-10.sslip.io/m/gh
// Probe Hito 4.1: carga el proxy d3d12.dll con LoadLibraryA y provoca una
// excepcion no controlada (access violation) ANTES de llamar a ningun export.
// Uso: probe_crash.exe <ruta\\d3d12.dll>
#include <windows.h>

#include <cstdio>

int main(int argc, char** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc < 2) {
        std::fprintf(stderr, "usage: probe_crash.exe <path-to-d3d12.dll>\n");
        return 2;
    }
    HMODULE h = LoadLibraryA(argv[1]);
    if (!h) {
        std::fprintf(stderr, "LoadLibraryA failed: %lu\n", static_cast<unsigned long>(GetLastError()));
        return 3;
    }
    // Excepcion no controlada antes de cualquier export (DllMain ya se ejecuto).
    volatile int* p = nullptr;
    *p = 0x1234;
    return 0;
}
