#!/usr/bin/env python3
# 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
"""Genera la tabla de exports del proxy d3d12.dll a partir de una unica fuente.

Salidas (ASCII puro, sin acentos; el linker MSVC parsea .def en codepage ANSI):
  - src/proxy/d3d12.def
  - src/proxy/stubs.asm        (thunks MASM jmp QWORD PTR [real_<name>])
  - src/proxy/real_exports.inc (definiciones de los punteros real_<name>)

La numeracion de ordinales 99..117 es la tabla REAL de System32\\d3d12.dll
(Windows 10 19041.7291, verificada con dumpbin/PE), no la de refs/SCSKiller
(que esta desplazada un ordinal desde @100). Los nombres legados @1..@51 se
exportan como compatibility stubs (en esta build del runtime no existen: su
puntero real queda en not_here -> E_NOTIMPL, sin romper la carga del exe).
"""
from __future__ import annotations

import pathlib
import sys

# (ordinal, nombre exportado, clase)
# clase: "stub"  -> thunk MASM jmp [real_<name>]
#        "proxy" -> implementado en C++ (Proxy_<name>)
EXPORTS: list[tuple[int, str, str]] = [
    # --- tabla moderna: ordinales reales de System32\d3d12.dll (base 99) ---
    (99, "Ordinal99", "stub"),  # NONAME
    (100, "GetBehaviorValue", "stub"),
    (101, "D3D12CreateDevice", "proxy"),
    (102, "D3D12GetDebugInterface", "stub"),
    (103, "SetAppCompatStringPointer", "stub"),
    (104, "D3D12CoreCreateLayeredDevice", "stub"),
    (105, "D3D12CoreGetLayeredDeviceSize", "stub"),
    (106, "D3D12CoreRegisterLayers", "stub"),
    (107, "D3D12CreateRootSignatureDeserializer", "stub"),
    (108, "D3D12CreateVersionedRootSignatureDeserializer", "stub"),
    (109, "D3D12DeviceRemovedExtendedData", "stub"),  # data en Win10 19041: check runtime
    (110, "D3D12EnableExperimentalFeatures", "stub"),
    (111, "D3D12GetInterface", "proxy"),
    (112, "D3D12PIXEventsReplaceBlock", "stub"),
    (113, "D3D12PIXGetThreadInfo", "stub"),
    (114, "D3D12PIXNotifyWakeFromFenceSignal", "stub"),
    (115, "D3D12PIXReportCounter", "stub"),
    (116, "D3D12SerializeRootSignature", "proxy"),
    (117, "D3D12SerializeVersionedRootSignature", "proxy"),
    # --- nombres legados @1..@51 (compatibilidad de imports; ver AGENTS.md) ---
    (1, "D3D11CreateDeviceForD3D12", "stub"),
    (2, "D3DKMTCloseAdapter", "stub"),
    (3, "D3DKMTDestroyAllocation", "stub"),
    (4, "D3DKMTDestroyContext", "stub"),
    (5, "D3DKMTDestroyDevice", "stub"),
    (6, "D3DKMTDestroySynchronizationObject", "stub"),
    (7, "D3DKMTPresent", "stub"),
    (8, "D3DKMTQueryAdapterInfo", "stub"),
    (9, "D3DKMTSetDisplayPrivateDriverFormat", "stub"),
    (10, "D3DKMTSignalSynchronizationObject", "stub"),
    (11, "D3DKMTUnlock", "stub"),
    (12, "D3DKMTWaitForSynchronizationObject", "stub"),
    (13, "EnableFeatureLevelUpgrade", "stub"),
    (14, "OpenAdapter10", "stub"),
    (15, "OpenAdapter10_2", "stub"),
    (16, "CreateDirect3D11DeviceFromDXGIDevice", "stub"),
    (17, "CreateDirect3D11SurfaceFromDXGISurface", "stub"),
    (18, "D3D11CoreCreateDevice", "stub"),
    (19, "D3D11CoreCreateLayeredDevice", "stub"),
    (20, "D3D11CoreGetLayeredDeviceSize", "stub"),
    (21, "D3D11CoreRegisterLayers", "stub"),
    (22, "D3D11CreateDevice", "stub"),
    (23, "D3D11CreateDeviceAndSwapChain", "stub"),
    (24, "D3D11On12CreateDevice", "stub"),
    (25, "D3DKMTCreateAllocation", "stub"),
    (26, "D3DKMTCreateContext", "stub"),
    (27, "D3DKMTCreateDevice", "stub"),
    (28, "D3DKMTCreateSynchronizationObject", "stub"),
    (29, "D3DKMTEscape", "stub"),
    (30, "D3DKMTGetContextSchedulingPriority", "stub"),
    (31, "D3DKMTGetDeviceState", "stub"),
    (32, "D3DKMTGetDisplayModeList", "stub"),
    (33, "D3DKMTGetMultisampleMethodList", "stub"),
    (34, "D3DKMTGetRuntimeData", "stub"),
    (35, "D3DKMTGetSharedPrimaryHandle", "stub"),
    (36, "D3DKMTLock", "stub"),
    (37, "D3DKMTOpenAdapterFromHdc", "stub"),
    (38, "D3DKMTOpenResource", "stub"),
    (39, "D3DKMTQueryAllocationResidency", "stub"),
    (40, "D3DKMTQueryResourceInfo", "stub"),
    (41, "D3DKMTRender", "stub"),
    (42, "D3DKMTSetAllocationPriority", "stub"),
    (43, "D3DKMTSetContextSchedulingPriority", "stub"),
    (44, "D3DKMTSetDisplayMode", "stub"),
    (45, "D3DKMTSetGammaRamp", "stub"),
    (46, "D3DKMTSetVidPnSourceOwner", "stub"),
    (47, "D3DKMTWaitForVerticalBlankEvent", "stub"),
    (48, "D3DPerformance_BeginEvent", "stub"),
    (49, "D3DPerformance_EndEvent", "stub"),
    (50, "D3DPerformance_GetStatus", "stub"),
    (51, "D3DPerformance_SetMarker", "stub"),
]

ROOT = pathlib.Path(__file__).resolve().parent.parent


def gen_def() -> str:
    out = [
        "; Generado por scripts/gen_proxy_exports.py -- NO editar a mano.",
        "LIBRARY d3d12",
        "EXPORTS",
    ]
    for ordv, name, kind in EXPORTS:
        if name == "Ordinal99":
            out.append(f"    stub_Ordinal99 @{ordv} NONAME")
        elif kind == "proxy":
            out.append(f"    {name} = Proxy_{name} @{ordv}")
        else:
            out.append(f"    {name} = stub_{name} @{ordv}")
    out.append("")
    return "\n".join(out)


def gen_asm() -> str:
    out = [
        "; Generado por scripts/gen_proxy_exports.py -- NO editar a mano.",
        "; Thunks: jmp qword ptr [real_<name>]. real_<name> arranca en not_here",
        "; (E_NOTIMPL) y se rellena al cargar System32\\d3d12.dll en DllMain.",
        ".code",
        "STUB MACRO name",
        "    EXTERN real_&name:QWORD",
        "    stub_&name PROC",
        "        jmp QWORD PTR [real_&name]",
        "    stub_&name ENDP",
        "ENDM",
        "",
    ]
    for _ord, name, kind in EXPORTS:
        if kind == "stub":
            out.append(f"STUB {name}")
    out.append("")
    out.append("END")
    out.append("")
    return "\n".join(out)


def gen_real_inc() -> str:
    out = [
        "// Generado por scripts/gen_proxy_exports.py -- NO editar a mano.",
        "// Punteros a las funciones reales de System32\\d3d12.dll. Arrancan en",
        "// not_here (E_NOTIMPL) para que ningun stub salte a null jamas.",
    ]
    for _ord, name, _kind in EXPORTS:
        out.append(f'extern "C" void* real_{name} = (void*)&not_here;')
    out.append("")
    return "\n".join(out)


def gen_list_inc() -> str:
    out = [
        "// Generado por scripts/gen_proxy_exports.py -- NO editar a mano.",
        "// Entradas que ResolveRealExports() resuelve con GetProcAddress.",
        "// Se incluye DENTRO de una funcion, tras definir MH_REAL_EXPORT y",
        "// MH_REAL_EXPORT_ORDINAL.",
    ]
    for ordv, name, kind in EXPORTS:
        if kind != "stub":
            continue
        if name == "Ordinal99":
            out.append(f"MH_REAL_EXPORT_ORDINAL(Ordinal99, {ordv});")
        else:
            out.append(f"MH_REAL_EXPORT({name});")
    out.append("")
    return "\n".join(out)


def main() -> int:
    outdir = ROOT / "src" / "proxy"
    outdir.mkdir(parents=True, exist_ok=True)
    (outdir / "d3d12.def").write_text(gen_def(), encoding="ascii")
    (outdir / "stubs.asm").write_text(gen_asm(), encoding="ascii")
    (outdir / "real_exports.inc").write_text(gen_real_inc(), encoding="ascii")
    (outdir / "real_exports_list.inc").write_text(gen_list_inc(), encoding="ascii")
    print(f"OK: {len(EXPORTS)} exports -> {outdir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
