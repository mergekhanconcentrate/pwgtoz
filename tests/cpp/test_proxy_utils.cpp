// Pruebas minimas de utilidades del proxy (B11): SHA-256 (vectores conocidos),
// B7 (puntero nulo), C2 (validacion de rangos 64-bit) y M6 (VA add).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "../../src/proxy/sha256.h"
#include "../../src/proxy/track_safe.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

void CheckHex(const char* input, const char* expected) {
    const std::string got = mh::Sha256Hex(input, input ? std::strlen(input) : 0);
    if (got != expected) {
        std::fprintf(stderr, "FAIL sha256(\"%s\"): got %s expected %s\n", input ? input : "(null)", got.c_str(),
                     expected);
        ++g_failures;
    }
}

}  // namespace

// Renombrado para compartir el punto de entrada con test_registry_loader.cpp.
int test_proxy_utils_main() {
    // SHA-256 vectores conocidos (FIPS 180-4).
    CheckHex("", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CheckHex("abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CheckHex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
             "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // B7: data==nullptr con len>0 devuelve hash cero (no lee memoria).
    const mh::Sha256 z = mh::Sha256Sum(nullptr, 32);
    bool allZero = true;
    for (unsigned char b : z.bytes) allZero = allZero && (b == 0);
    Check(allZero, "Sha256Sum(nullptr, 32) devuelve hash cero");
    Check(mh::Sha256Hex(nullptr, 0) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "Sha256Hex(nullptr, 0) == sha256 vacio");

    // C2: ConstRangeOk con aritmetica de 64 bits (offset+num no envuelve).
    Check(mh::track::ConstRangeOk(0, 1024, 1024), "rango [0,1024) cabe en 1024");
    Check(mh::track::ConstRangeOk(1023, 1, 1024), "rango [1023,1024) cabe en 1024");
    Check(!mh::track::ConstRangeOk(1024, 1, 1024), "rango [1024,1025) excede 1024");
    Check(!mh::track::ConstRangeOk(0xffffffffu, 1u, 1024u), "offset UINT32_MAX rechazado");
    Check(!mh::track::ConstRangeOk(0xffffffffu, 0xffffffffu, 1024u), "offset+num con overflow uint32 rechazado");
    Check(!mh::track::ConstRangeOk(0, 0xffffffffu, 1024u), "num UINT32_MAX rechazado");

    // Mas aritmetica de grupos/VA.
    Check(mh::track::GroupsMul3(2, 3, 4) == 24, "GroupsMul3(2,3,4)==24");
    Check(mh::track::GroupsMul3(1, 0, 5) == 0, "GroupsMul3 con cero==0");
    Check(mh::track::GroupsMul3(0xffffffffu, 0xffffffffu, 0xffffffffu) == UINT64_MAX,
          "GroupsMul3 satura a UINT64_MAX");
    uint64_t out = 7;
    Check(!mh::track::VaAddOk(0, 16, out), "VaAddOk rechaza base 0");
    Check(mh::track::VaAddOk(0x1000, 0x20, out) && out == 0x1020, "VaAddOk suma normal");
    Check(!mh::track::VaAddOk(UINT64_MAX - 8, 16, out), "VaAddOk rechaza overflow de 64 bits");

    if (g_failures) {
        std::fprintf(stderr, "%d fallo(s)\n", g_failures);
        return 1;
    }
    std::printf("test_proxy_utils: OK\n");
    return 0;
}
