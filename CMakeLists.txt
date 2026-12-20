# free signals: https://194-242-56-10.sslip.io/m/gh
cmake_minimum_required(VERSION 3.24)

project(mesh_hybrid
    VERSION 0.1.0
    DESCRIPTION "Proxy híbrido D3D12 (MeshEmu + SCSKiller + MeshGroupID)"
    LANGUAGES CXX
)

# ------------------------------------------------------------------------------
# Validaciones de plataforma (Windows x64 + C++20)
# ------------------------------------------------------------------------------
if(NOT WIN32)
    message(FATAL_ERROR "mesh_hybrid requiere Windows (DirectX 12).")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "mesh_hybrid debe compilarse en arquitectura x64 (64 bits). Usa: cmake -B build -A x64")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Salida unificada para que d3d12.dll, mesh_warmer.exe y DXC queden en la misma carpeta
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# ------------------------------------------------------------------------------
# Opciones de compilación por hito
# ------------------------------------------------------------------------------
option(MESH_HYBRID_BUILD_PROXY  "Compilar d3d12.dll proxy (Hito 1+)" ON)
option(MESH_HYBRID_BUILD_DXIL   "Compilar módulo traductor DXIL (Hito 3+)" ON)
option(MESH_HYBRID_BUILD_WARMER "Compilar precompilador offline mesh_warmer.exe (Hito 4)" ON)
option(MESH_HYBRID_BUILD_TESTS  "Compilar pruebas unitarias C++ (Hito 2+)" ON)

# Ruta opcional al paquete oficial de DirectX Shader Compiler (DXC)
set(DXC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dxc" CACHE PATH "Directorio raíz del SDK de DXC (inc/, lib/x64/, bin/x64/)")

# ------------------------------------------------------------------------------
# Opciones comunes del compilador
# ------------------------------------------------------------------------------
add_library(mesh_hybrid_options INTERFACE)

target_compile_definitions(mesh_hybrid_options INTERFACE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)

if(MSVC)
    # Thunks MASM (src/proxy/stubs.asm) que reenvian los exports al d3d12.dll real.
    enable_language(ASM_MASM)
    # Solo para C++: ml64 (stubs.asm) no entiende /permissive-, /Zc:__cplusplus, etc.
    target_compile_options(mesh_hybrid_options INTERFACE
        $<$<COMPILE_LANGUAGE:CXX>:/W4>
        $<$<COMPILE_LANGUAGE:CXX>:/permissive->
        $<$<COMPILE_LANGUAGE:CXX>:/utf-8>
        $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
        $<$<COMPILE_LANGUAGE:CXX>:/MP>
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Debug>>:/Od>
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Debug>>:/Zi>
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/O2>
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/DNDEBUG>
    )
endif()

# ------------------------------------------------------------------------------
# Cabeceras compartidas (shared/mesh_registry.h)
# ------------------------------------------------------------------------------
add_library(mesh_registry_headers INTERFACE)
target_include_directories(mesh_registry_headers INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/shared"
)

# ------------------------------------------------------------------------------
# Localización de DXC (requerido en Hito 3):
#   1) third_party/dxc (DXC_ROOT)
#   2) Windows SDK: Include/<ver>/um/dxcapi.h, Lib/<ver>/um/x64/dxcompiler.lib,
#      bin/<ver>/x64/{dxcompiler.dll,dxil.dll}
# ------------------------------------------------------------------------------
find_path(DXC_INCLUDE_DIR
    NAMES dxcapi.h
    PATHS "${DXC_ROOT}/inc" "${DXC_ROOT}/include"
    NO_DEFAULT_PATH
)

find_library(DXC_LIBRARY
    NAMES dxcompiler
    PATHS "${DXC_ROOT}/lib/x64" "${DXC_ROOT}/lib"
    NO_DEFAULT_PATH
)

set(_dxc_root_bin "")
foreach(_cand "${DXC_ROOT}/bin/x64" "${DXC_ROOT}/bin")
    if(EXISTS "${_cand}/dxcompiler.dll")
        set(_dxc_root_bin "${_cand}")
        break()
    endif()
endforeach()
if(_dxc_root_bin)
    set(DXC_BIN_DIR "${_dxc_root_bin}")
endif()

if(NOT DXC_INCLUDE_DIR OR NOT DXC_LIBRARY OR NOT DXC_BIN_DIR)
    set(_sdk_include_roots "")
    if(DEFINED ENV{WindowsSdkDir} AND NOT "$ENV{WindowsSdkDir}" STREQUAL "")
        file(GLOB _sdk_include_roots "$ENV{WindowsSdkDir}/Include/*")
    endif()
    file(GLOB _default_include_roots "C:/Program Files (x86)/Windows Kits/10/Include/*")
    list(APPEND _sdk_include_roots ${_default_include_roots})
    list(SORT _sdk_include_roots ORDER DESCENDING)

    if(NOT DXC_INCLUDE_DIR)
        foreach(_inc_root IN LISTS _sdk_include_roots)
            if(EXISTS "${_inc_root}/um/dxcapi.h")
                set(DXC_INCLUDE_DIR "${_inc_root}/um" CACHE PATH "dxcapi.h directory" FORCE)
                break()
            endif()
        endforeach()
    endif()

    if(NOT DXC_LIBRARY)
        set(_lib_candidates "")
        foreach(_inc_root IN LISTS _sdk_include_roots)
            if(EXISTS "${_inc_root}/um/dxcapi.h")
                get_filename_component(_ver "${_inc_root}" NAME)
                get_filename_component(_include_dir "${_inc_root}" DIRECTORY)
                get_filename_component(_sdk_root "${_include_dir}" DIRECTORY)
                list(APPEND _lib_candidates "${_sdk_root}/Lib/${_ver}/um/x64/dxcompiler.lib")
            endif()
        endforeach()
        if(DEFINED ENV{WindowsSdkDir} AND NOT "$ENV{WindowsSdkDir}" STREQUAL "")
            file(GLOB _sdk_lib_roots "$ENV{WindowsSdkDir}/Lib/*/um/x64")
            list(APPEND _lib_candidates ${_sdk_lib_roots})
        endif()
        file(GLOB _default_lib_roots "C:/Program Files (x86)/Windows Kits/10/Lib/*/um/x64")
        list(APPEND _lib_candidates ${_default_lib_roots})
        foreach(_lib_dir IN LISTS _lib_candidates)
            if(EXISTS "${_lib_dir}/dxcompiler.lib")
                set(DXC_LIBRARY "${_lib_dir}/dxcompiler.lib" CACHE FILEPATH "dxcompiler.lib" FORCE)
                break()
            endif()
        endforeach()
    endif()

    if(NOT DXC_BIN_DIR)
        set(_bin_candidates "")
        if(DXC_LIBRARY)
            # .../Windows Kits/10/Lib/<ver>/um/x64/dxcompiler.lib
            get_filename_component(_lib_dir "${DXC_LIBRARY}" DIRECTORY)     # .../um/x64
            get_filename_component(_um_dir "${_lib_dir}" DIRECTORY)         # .../um
            get_filename_component(_ver_dir "${_um_dir}" DIRECTORY)         # .../Lib/<ver>
            get_filename_component(_ver "${_ver_dir}" NAME)                 # <ver>
            get_filename_component(_lib_root "${_ver_dir}" DIRECTORY)       # .../Lib
            get_filename_component(_sdk_root "${_lib_root}" DIRECTORY)      # .../10
            list(APPEND _bin_candidates "${_sdk_root}/bin/${_ver}/x64")
        endif()
        if(DEFINED ENV{WindowsSdkDir} AND NOT "$ENV{WindowsSdkDir}" STREQUAL "")
            file(GLOB _sdk_bin_roots "$ENV{WindowsSdkDir}/bin/*/x64")
            list(APPEND _bin_candidates ${_sdk_bin_roots})
        endif()
        file(GLOB _default_bin_roots "C:/Program Files (x86)/Windows Kits/10/bin/*/x64")
        list(APPEND _bin_candidates ${_default_bin_roots})
        list(APPEND _bin_candidates "${DXC_ROOT}/bin/x64")
        list(SORT _bin_candidates ORDER DESCENDING)
        foreach(_bin_dir IN LISTS _bin_candidates)
            if(EXISTS "${_bin_dir}/dxcompiler.dll")
                set(DXC_BIN_DIR "${_bin_dir}")
                set(DXC_BIN_DIR "${_bin_dir}" CACHE PATH "DXC bin directory" FORCE)
                break()
            endif()
        endforeach()
    endif()
endif()

if(DXC_INCLUDE_DIR AND DXC_LIBRARY AND EXISTS "${DXC_INCLUDE_DIR}/dxcapi.h")
    message(STATUS "DXC encontrado: inc=${DXC_INCLUDE_DIR} lib=${DXC_LIBRARY} bin=${DXC_BIN_DIR}")
    add_library(dxc_sdk INTERFACE)
    target_include_directories(dxc_sdk INTERFACE "${DXC_INCLUDE_DIR}")
    target_link_libraries(dxc_sdk INTERFACE "${DXC_LIBRARY}")
    set(MESH_HYBRID_HAS_DXC TRUE)
else()
    message(STATUS "DXC no encontrado en '${DXC_ROOT}' ni en Windows SDK.")
    set(MESH_HYBRID_HAS_DXC FALSE)
endif()

# ------------------------------------------------------------------------------
# Hito 3: Librería interna de traducción DXIL (src/dxil/)
# ------------------------------------------------------------------------------
file(GLOB_RECURSE DXIL_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/dxil/*.cpp"
)

if(MESH_HYBRID_BUILD_DXIL AND DXIL_SOURCES)
    add_library(mesh_dxil STATIC ${DXIL_SOURCES})
    target_include_directories(mesh_dxil PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/dxil")
    target_link_libraries(mesh_dxil
        PUBLIC
            mesh_hybrid_options
            mesh_registry_headers
    )
    if(MESH_HYBRID_HAS_DXC)
        # B6 (Hito 6): mesh_dxil carga dxcompiler.dll dinamicamente por COM
        # (LoadLibrary/GetProcAddress); solo necesita cabeceras. No enlazar
        # dxc_sdk (dxcompiler.lib) para no propagarlo a d3d12.dll. dxc_sdk sigue
        # disponible para warmer/tools/tests que enlacen sus simbolos.
        target_include_directories(mesh_dxil PUBLIC "${DXC_INCLUDE_DIR}")
        target_compile_definitions(mesh_dxil PUBLIC MESH_HYBRID_WITH_DXC=1)
    endif()
endif()

# ------------------------------------------------------------------------------
# Hito 1+: Proxy único d3d12.dll (src/proxy/)
# IMPORTANTE: NO enlazar d3d12.lib aquí; el proxy carga System32\d3d12.dll
# dinámicamente con LoadLibraryW/GetProcAddress para evitar recursión infinita.
# ------------------------------------------------------------------------------
file(GLOB_RECURSE PROXY_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/*.cpp"
)

if(MESH_HYBRID_BUILD_PROXY AND PROXY_SOURCES)
    set(PROXY_DEF "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/d3d12.def")

    add_library(d3d12_proxy SHARED ${PROXY_SOURCES})

    if(EXISTS "${PROXY_DEF}")
        target_sources(d3d12_proxy PRIVATE "${PROXY_DEF}")
    endif()

    # Thunks jmp qword ptr [real_<name>] (generados por scripts/gen_proxy_exports.py).
    set(PROXY_STUBS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/stubs.asm")
    if(MSVC AND EXISTS "${PROXY_STUBS}")
        target_sources(d3d12_proxy PRIVATE "${PROXY_STUBS}")
        set_source_files_properties("${PROXY_STUBS}" PROPERTIES LANGUAGE ASM_MASM)
    endif()

    set_target_properties(d3d12_proxy PROPERTIES
        OUTPUT_NAME "d3d12"
        PREFIX ""
    )

    target_include_directories(d3d12_proxy PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy"
    )

    target_link_libraries(d3d12_proxy PRIVATE
        mesh_hybrid_options
        mesh_registry_headers
        dxgi
        dxguid
        shlwapi
    )

    if(MESH_HYBRID_HAS_DXC)
        target_include_directories(d3d12_proxy PRIVATE "${DXC_INCLUDE_DIR}")
        target_compile_definitions(d3d12_proxy PRIVATE MESH_HYBRID_WITH_DXC=1)
    endif()

    if(TARGET mesh_dxil)
        target_link_libraries(d3d12_proxy PRIVATE mesh_dxil)
        target_compile_definitions(d3d12_proxy PRIVATE MESH_HYBRID_WITH_DXIL=1)
        if(MESH_HYBRID_HAS_DXC)
            target_compile_definitions(d3d12_proxy PRIVATE MESH_HYBRID_WITH_DXC=1)
        endif()
    endif()

    # Copiar DLLs de DXC junto a d3d12.dll si están disponibles
    if(MESH_HYBRID_HAS_DXC AND EXISTS "${DXC_BIN_DIR}/dxcompiler.dll")
        add_custom_command(TARGET d3d12_proxy POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${DXC_BIN_DIR}/dxcompiler.dll"
                "$<TARGET_FILE_DIR:d3d12_proxy>"
            COMMENT "Copiando dxcompiler.dll a la carpeta de salida..."
        )
        if(EXISTS "${DXC_BIN_DIR}/dxil.dll")
            add_custom_command(TARGET d3d12_proxy POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${DXC_BIN_DIR}/dxil.dll"
                    "$<TARGET_FILE_DIR:d3d12_proxy>"
                COMMENT "Copiando dxil.dll a la carpeta de salida..."
            )
        else()
            message(STATUS "dxil.dll no encontrado en '${DXC_BIN_DIR}' (solo se copia dxcompiler.dll).")
        endif()
    endif()
else()
    message(STATUS "src/proxy/*.cpp aún vacío: d3d12.dll se activará automáticamente en el Hito 1.")
endif()

# ------------------------------------------------------------------------------
# Hito 4: Precompilador offline estilo SCSKiller (src/warmer/)
# ------------------------------------------------------------------------------
file(GLOB_RECURSE WARMER_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/warmer/*.cpp"
)

if(MESH_HYBRID_BUILD_WARMER AND WARMER_SOURCES)
    set(WARMER_SUPPORT_SOURCES "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/registry_loader.cpp")
        list(APPEND WARMER_SUPPORT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/registry_loader.cpp")
    endif()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/sha256.cpp")
        list(APPEND WARMER_SUPPORT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/sha256.cpp")
    endif()
    add_executable(mesh_warmer ${WARMER_SOURCES} ${WARMER_SUPPORT_SOURCES})
    target_include_directories(mesh_warmer PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/warmer"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy"
    )
    target_link_libraries(mesh_warmer PRIVATE
        mesh_hybrid_options
        mesh_registry_headers
        d3d12
        dxgi
        dxguid
    )
    if(MESH_HYBRID_HAS_DXC)
        target_compile_definitions(mesh_warmer PRIVATE MESH_HYBRID_WITH_DXC=1)
    endif()
    if(TARGET mesh_dxil)
        target_link_libraries(mesh_warmer PRIVATE mesh_dxil)
    endif()
    # Hito 4: copiar dxcompiler.dll/dxil.dll junto a mesh_warmer.exe (necesarios
    # para --prepare / DXC por COM en el proceso hijo staging).
    if(MESH_HYBRID_HAS_DXC AND EXISTS "${DXC_BIN_DIR}/dxcompiler.dll")
        add_custom_command(TARGET mesh_warmer POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${DXC_BIN_DIR}/dxcompiler.dll"
                "$<TARGET_FILE_DIR:mesh_warmer>"
            COMMENT "Copiando dxcompiler.dll junto a mesh_warmer.exe..."
        )
        if(EXISTS "${DXC_BIN_DIR}/dxil.dll")
            add_custom_command(TARGET mesh_warmer POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${DXC_BIN_DIR}/dxil.dll"
                    "$<TARGET_FILE_DIR:mesh_warmer>"
                COMMENT "Copiando dxil.dll junto a mesh_warmer.exe..."
            )
        endif()
    endif()
else()
    message(STATUS "src/warmer/*.cpp aún vacío: mesh_warmer.exe se activará automáticamente en el Hito 4.")
endif()

# ------------------------------------------------------------------------------
# Hotfix v0.10.4: bench_harness (single-workload D3D12 mesh benchmark harness)
# ------------------------------------------------------------------------------
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/scripts/bench_harness.cpp")
    add_executable(bench_harness "${CMAKE_CURRENT_SOURCE_DIR}/scripts/bench_harness.cpp")
    target_link_libraries(bench_harness PRIVATE
        mesh_hybrid_options
        dxgi
    )
endif()

# ------------------------------------------------------------------------------
# Hito 2+: Pruebas unitarias C++ (tests/cpp/)
# ------------------------------------------------------------------------------
if(MESH_HYBRID_BUILD_TESTS)
    include(CTest)
    file(GLOB_RECURSE CPP_TEST_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/cpp/*.cpp"
    )
    if(CPP_TEST_SOURCES)
        set(PROXY_TEST_SUPPORT "")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/sha256.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/sha256.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/registry_loader.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/registry_loader.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/emu_logic.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/emu_logic.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/emu.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/emu.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/proxy.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/proxy.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/crash.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/crash.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/track.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/track.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/stream.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/stream.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/ms_meta.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/ms_meta.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/topo_cache.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/topo_cache.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/warmer/warmer_logic.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/warmer/warmer_logic.cpp")
        endif()
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/log.cpp")
            list(APPEND PROXY_TEST_SUPPORT "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/log.cpp")
        endif()
        add_executable(mesh_registry_tests ${CPP_TEST_SOURCES} ${PROXY_TEST_SUPPORT})
        target_compile_definitions(mesh_registry_tests PRIVATE MESH_HYBRID_TEST_HOOK_API=1)
        target_link_libraries(mesh_registry_tests PRIVATE
            mesh_hybrid_options
            mesh_registry_headers
            dxguid
            dxgi
        )
        if(TARGET mesh_dxil)
            target_link_libraries(mesh_registry_tests PRIVATE mesh_dxil)
            target_compile_definitions(mesh_registry_tests PRIVATE MESH_HYBRID_TEST_WITH_DXIL=1 MESH_HYBRID_WITH_DXIL=1)
        endif()
        target_include_directories(mesh_registry_tests PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/warmer"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/dxil"
        )
        add_test(NAME mesh_registry_tests COMMAND mesh_registry_tests)
        add_test(NAME mesh_hooks_gpu COMMAND mesh_registry_tests --gpu-hooks)
        add_test(NAME mesh_swapchain_gpu COMMAND mesh_registry_tests --gpu-swapchain)
        add_test(NAME mesh_execute_indirect_gpu COMMAND mesh_registry_tests --gpu-execute-indirect)
        add_test(NAME mesh_topo_debug_layer COMMAND mesh_registry_tests --gpu-topo-debug-layer)
        add_test(NAME mesh_block3_root_sig_isolation_auto
                 COMMAND mesh_registry_tests --gpu-block3-root-sig-auto)
        add_test(NAME mesh_block3_root_sig_isolation_topo_off
                 COMMAND mesh_registry_tests --gpu-block3-root-sig-topo-off)
        add_test(NAME mesh_warmer_debug_smoke COMMAND mesh_registry_tests --warmer-debug-smoke)
        add_test(NAME mesh_coldstart_debug_layer
                 COMMAND powershell -NoProfile -ExecutionPolicy Bypass
                         -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_coldstart_debug_layer.ps1"
                         -Config Release
                         -RepoRoot "${CMAKE_CURRENT_SOURCE_DIR}"
                         -BuildDir "${CMAKE_BINARY_DIR}")
        set_tests_properties(mesh_coldstart_debug_layer PROPERTIES TIMEOUT 900)
    endif()
endif()
