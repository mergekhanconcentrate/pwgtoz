// src/proxy/registry_loader.h — Lector C++ O(1) de mesh_registry.bin v1 (Hito 2).
//
// - Sin dependencias de D3D12: solo <cstdint>/<span>/<string>/<vector> y el
//   contrato congelado shared/mesh_registry.h; testeable de forma aislada.
// - Carga el fichero completo en memoria una vez (sin mmap) y valida TODO
//   §4.7 con aritmetica de offsets en 64 bits. Un fichero invalido deja la
//   tabla vacia (Loaded()==false, todo a fallback) y Load* devuelve false.
// - Validacion a nivel de fichero (rechazo entero): layout_hash unico sobre
//   TODAS las entradas, slots sin referencias duplicadas y toda entrada
//   VALIDA (EntryValid) localizable por sondado lineal desde
//   SlotForLayoutHash(layout_hash, capacity) antes de un slot vacio; nombres
//   con name_offset != NO_NAME exigen BLOBS_PRESENT y rango valido (64-bit).
// - Lookup O(1) por layout_hash sobre la tabla open-addressing del propio
//   fichero (slots uint32, SlotForLayoutHash + sondado lineal). Sin
//   asignaciones dinamicas por lookup.
// - Entradas con CRC o dominio invalido (incluidos nombres invalidos) NO se
//   rechazan a nivel de fichero: se conservan para inspeccion/volcado
//   (EntryAt devuelve el raw), pero FindByLayoutHash las ignora y Resolve
//   devuelve fallback para su clave.
// - Politica de volcado (--dump-registry): se muestran TODAS las entradas
//   parseadas (incluidas las invalidas) para permitir comparacion byte a byte
//   con el espejo Python; el lookup caliente sigue ignorandolas.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "mesh_registry.h"

namespace mh::registry {

// CRC-32 IEEE (polinomio reflejado 0xEDB88320, init 0xFFFFFFFF, xorout
// 0xFFFFFFFF). Devuelve 0 si data==nullptr (y len==0). Mismo valor que
// zlib.crc32(bytes) & 0xFFFFFFFF en Python.
uint32_t Crc32Ieee(const void* data, size_t len) noexcept;

// Motivos por los que una entrada se considera invalida para lookup.
// Cualquier bit activo => la entrada se ignora (fallback para su clave).
enum EntryInvalidBits : uint32_t {
    kEntryInvalidCrc = 1u << 0,
    kEntryInvalidOutputTopology = 1u << 1,
    kEntryInvalidIndexSize = 1u << 2,
    kEntryInvalidUviSize = 1u << 3,
    kEntryInvalidVertexAttrMask = 1u << 4,
    kEntryInvalidNumThreads = 1u << 5,
    kEntryInvalidShaderMax = 1u << 6,
    kEntryInvalidBbox = 1u << 7,
    kEntryInvalidSphereRadius = 1u << 8,
    kEntryInvalidClassification = 1u << 9,
    kEntryInvalidFlags = 1u << 10,
    kEntryInvalidSphereCenter = 1u << 11,
    kEntryInvalidName = 1u << 12,  // NO_NAME+length!=0 o bytes no UTF-8
};

// Motivos de la decision efectiva devuelta por Resolve().
enum ResolveReasonBits : uint32_t {
    kReasonNone = 0,
    kReasonNotFound = 1u << 0,
    kReasonEntryInvalidCrc = 1u << 1,
    kReasonEntryInvalidDomain = 1u << 2,
    kReasonClassificationUnknown = 1u << 3,
    kReasonClassificationInvalid = 1u << 4,
    kReasonRejected = 1u << 5,
    kReasonFallbackFlags = 1u << 6,
    kReasonUnknownFlags = 1u << 7,
    kReasonPsoCreateFailed = 1u << 8,
    kReasonOutputTopology = 1u << 9,
    kReasonInvalidHashes = 1u << 10,
    kReasonMeshGroupIdZero = 1u << 11,
    kReasonArtifactMissing = 1u << 12,
    kReasonConvertAbiMismatch = 1u << 13,  // convert_abi != kConvertAbiCurrent
    kReasonAsPresent = 1u << 14,           // dxil_as_hash != 0 con STATIC_FAST_PATH
};

// Resultado de Resolve(layout_hash): entrada + decision efectiva/razon.
struct Resolution {
    bool found = false;  // true solo si la entrada es valida para lookup
    const MregEntry* entry = nullptr;
    uint32_t entryIndex = kMregIndexEmpty;
    MregClassification inputClassification = MregClassification::UNKNOWN;
    MregClassification effectiveClassification = MregClassification::FULL_COMPUTE_FALLBACK;
    uint32_t flags = 0;
    bool useFastPath = false;      // true SOLO si STATIC_FAST_PATH es seguro
                                   // (convert_abi actual, sin AS, flags/hashes/artefacto OK)
    bool fallbackRequired = true;  // true si no se puede usar ruta rapida
    bool rejected = false;         // true si la decision efectiva es REJECTED
    uint32_t entryInvalidMask = 0; // EntryInvalidBits si la entrada es invalida
    uint32_t reasonMask = 0;       // ResolveReasonBits (puede tener varios)
    const char* reason = "not_found";
};

class RegistryTable {
public:
    RegistryTable() = default;
    ~RegistryTable() = default;
    RegistryTable(const RegistryTable&) = delete;
    RegistryTable& operator=(const RegistryTable&) = delete;
    RegistryTable(RegistryTable&&) noexcept = default;
    RegistryTable& operator=(RegistryTable&&) noexcept = default;

    // Valida y carga el fichero completo desde memoria. Copia los bytes a un
    // buffer interno propio. Si falla, deja la tabla vacia (Loaded()==false).
    bool LoadFromMemory(std::span<const uint8_t> data) noexcept;

    // Lee el fichero con std::ifstream binario y delega en LoadFromMemory.
    // Si falla, deja la tabla vacia. No lanza.
    bool LoadFromFile(const wchar_t* path) noexcept;

    void Clear() noexcept;

    bool Loaded() const noexcept { return loaded_; }
    const MregHeader& Header() const noexcept { return header_; }
    uint32_t EntryCount() const noexcept { return static_cast<uint32_t>(entries_.size()); }

    // Entrada cruda (aunque su CRC/dominio sea invalido); nullptr si index >= count.
    const MregEntry* EntryAt(uint32_t index) const noexcept;

    // true si la entrada pasa CRC y dominios cerrados (apta para lookup).
    bool EntryValid(uint32_t index) const noexcept;
    // Bitmask de EntryInvalidBits para la entrada (0 si valida); 0 si index fuera.
    uint32_t EntryInvalidMask(uint32_t index) const noexcept;

    uint32_t InvalidEntryCount() const noexcept { return invalidEntryCount_; }
    uint32_t BadCrcEntryCount() const noexcept { return badCrcEntryCount_; }

    // Lookup O(1) en la tabla open-addressing del fichero. Verifica
    // layout_hash, CRC y dominios de la entrada; devuelve nullptr si no existe
    // o si la entrada es invalida (=> fallback para esa clave).
    const MregEntry* FindByLayoutHash(uint64_t layout_hash) const noexcept;

    // Nombre UTF-8 de la entrada (sin NUL). Devuelve vistas vacias si no hay
    // nombre, si el rango es invalido o si el contenido no es UTF-8 valido.
    std::string_view NameOf(const MregEntry& entry) const noexcept;

    // Lookup + decision efectiva (ver reglas en docs/ARCHITECTURE_MAP.md §4.5
    // y observacion 4 de PROGRESS.md). STATIC_FAST_PATH se degrada a
    // FULL_COMPUTE_FALLBACK si convert_abi != kConvertAbiCurrent, si hay
    // dxil_as_hash != 0, o si falla cualquier comprobacion de flags/hashes/
    // artefacto/grupo; REJECTED se mantiene. Nunca lanza.
    Resolution Resolve(uint64_t layout_hash) const noexcept;

    // Ultimo error de carga (vacio si la ultima carga tuvo exito).
    const std::string& LastError() const noexcept { return lastError_; }

private:
    void ClearInternal() noexcept;

    std::vector<uint8_t> raw_;          // fichero completo (nombres en blobs)
    std::vector<MregEntry> entries_;    // entradas parseadas (184 B cada una)
    std::vector<uint32_t> slots_;       // copia de la tabla open-addressing
    std::vector<uint32_t> invalidMask_; // EntryInvalidBits por entrada
    MregHeader header_{};
    uint32_t invalidEntryCount_ = 0;
    uint32_t badCrcEntryCount_ = 0;
    bool loaded_ = false;
    std::string lastError_;
};

// ---------------------------------------------------------------------------
// Arranque global (fail-safe, thread-safe)
// ---------------------------------------------------------------------------

// Resuelve la ruta del registro:
//   1) variable de entorno MESH_HYBRID_REGISTRY si existe y no esta vacia;
//   2) si no, <logDir>\mesh_registry.bin cuando logDir no esta vacio;
//   3) si no, <proxyDir>\mesh_registry.bin cuando proxyDir no esta vacio;
//   4) en otro caso, cadena vacia (no hay fichero que cargar).
std::wstring ResolveRegistryPath(const std::wstring& logDir, const std::wstring& proxyDir = {});

// Carga perezosa UNA vez la tabla global (thread-safe, call_once; pensada
// para llamarse desde EnsureProxyInit fuera de DllMain/loader lock). Nunca
// lanza. Si el fichero falta o es invalido, la tabla global queda vacia
// (Loaded()==false) y nunca bloquea el passthrough. Devuelve el puntero a la
// tabla global (puede ser nullptr solo si fallo la asignacion de memoria).
const RegistryTable* LoadRegistryAtStartup(const std::wstring& logDir, const std::wstring& proxyDir = {}) noexcept;

// Acceso a la tabla global inmutable. Antes de LoadRegistryAtStartup devuelve
// una tabla vacia (Loaded()==false). Nunca devuelve nullptr salvo OOM extrema.
const RegistryTable* GlobalRegistry() noexcept;

// Ruta intentada y error de la carga global (solo diagnostico; seguros de
// leer tras LoadRegistryAtStartup; devuelven referencias a estado estatico).
const std::wstring& GlobalRegistryPath() noexcept;
const std::string& GlobalRegistryError() noexcept;

}  // namespace mh::registry
