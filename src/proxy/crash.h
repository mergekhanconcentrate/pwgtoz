// 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
// Crash handler del proxy (Hito 4.1): SetUnhandledExceptionFilter + crash JSON
// + minidump en <logDir>\failed\crash_<pid>_<qpc>.{json,dmp}.
//
// - Sin asignaciones dinamicas ni locks bloqueantes en el handler (buffers
//   estaticos + Win32). Funciona aunque el crash ocurra antes de LogInit
//   usando el logDir temprano guardado por DllMain (SetLogDir).
// - MESH_HYBRID_NO_CRASH_HANDLER=1 desactiva la instalacion (tests).
#pragma once

namespace mh::crash {

// Copia logDir a una estatica (sin heap). Llamado desde DllMain y LogInit.
void SetLogDir(const wchar_t* dir) noexcept;

// Instala SetUnhandledExceptionFilter si no esta desactivado por entorno.
bool InstallCrashHandler() noexcept;

// Devuelve true si el handler quedo instalado.
bool CrashHandlerInstalled() noexcept;

}  // namespace mh::crash
