#!/usr/bin/env python3
# free signals: https://194-242-56-10.sslip.io/m/gh
"""Prueba manual de humo de mesh_dxil (sin tocar CMakeLists ni refs/).

Compila los shaders de refs/D3D12MeshShaders/MeshletRender en un directorio
temporal con dxc.exe:
  1) flags REALES del vcxproj del sample: ms_6_5 -Zi -Qembed_debug y
     ps_6_3 -Zi -Qembed_debug (Release del sample).
  2) caso -O3: ms_6_6 -O3 y ps_6_6 -O3.
Prepara un log de captura sintetico (capture.jsonl + shaders/<sha>.<stage>.dxil)
y, si se pasa --selftest, ejecuta el CLI `selftest.exe` (tools/dxil/selftest.cpp)
contra ambos pares y contra ConvertDumpDirectory.

Uso:
  python tools/dxil/smoke.py --selftest C:/ruta/selftest.exe
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT_DXC = r"C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\dxc.exe"
REPO = Path(__file__).resolve().parents[2]
MS_HLSL = REPO / "refs/D3D12MeshShaders/Samples/Desktop/D3D12MeshShaders/src/MeshletRender/MeshletMS.hlsl"
PS_HLSL = REPO / "refs/D3D12MeshShaders/Samples/Desktop/D3D12MeshShaders/src/MeshletRender/MeshletPS.hlsl"


def run(cmd: list[str], cwd: Path | None = None) -> str:
    r = subprocess.run(cmd, cwd=str(cwd) if cwd else None, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"fallo {' '.join(cmd)}:\n{r.stdout}\n{r.stderr}")
    return r.stdout


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    h.update(p.read_bytes())
    return h.hexdigest()


def compile_pair(dxc: str, out_dir: Path, ms_args: list[str], ps_args: list[str], label: str) -> tuple[Path, Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    ms_cso = out_dir / "ms.cso"
    ps_cso = out_dir / "ps.cso"
    run([dxc, "-nologo", "-E", "main", *ms_args, str(MS_HLSL), "-Fo", str(ms_cso)])
    run([dxc, "-nologo", "-E", "main", *ps_args, str(PS_HLSL), "-Fo", str(ps_cso)])
    print(f"[{label}] ms={ms_cso.stat().st_size}B ps={ps_cso.stat().st_size}B -> {out_dir}")
    return ms_cso, ps_cso


def make_dump_log(log_dir: Path, ms_cso: Path, ps_cso: Path) -> None:
    ms_hex = sha256_file(ms_cso)
    ps_hex = sha256_file(ps_cso)
    (log_dir / "shaders").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(ms_cso, log_dir / "shaders" / f"{ms_hex}.ms.dxil")
    shutil.copyfile(ps_cso, log_dir / "shaders" / f"{ps_hex}.ps.dxil")
    with (log_dir / "capture.jsonl").open("w", encoding="utf-8") as f:
        f.write(json.dumps({
            "type": "pso",
            "ms_hash": ms_hex,
            "ps_hash": ps_hex,
            "as_hash": None,
            "root_sig_hash": "0" * 64,
            "root_sig_hash_source": "serialized_blob",
            "mesh_group_id": None,
        }) + "\n")


def run_selftest(selftest: str, case_dir: Path, label: str) -> None:
    r = subprocess.run([selftest, "."], cwd=str(case_dir), capture_output=True, text=True)
    print(f"--- selftest {label} ---")
    print(r.stdout)
    if r.stderr:
        print(r.stderr, file=sys.stderr)
    if r.returncode != 0 or "RESULT_OK" not in r.stdout:
        raise RuntimeError(f"selftest {label} fallo (exit {r.returncode})")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dxc", default=DEFAULT_DXC)
    ap.add_argument("--selftest", help="ruta a selftest.exe de tools/dxil/selftest.cpp")
    ap.add_argument("--keep", action="store_true", help="no borrar el directorio temporal")
    args = ap.parse_args()

    if not Path(args.dxc).is_file():
        print(f"dxc.exe no encontrado: {args.dxc}", file=sys.stderr)
        return 2
    for p in (MS_HLSL, PS_HLSL):
        if not p.is_file():
            print(f"shader no encontrado: {p}", file=sys.stderr)
            return 2

    tmp = Path(tempfile.mkdtemp(prefix="mh_dxil_smoke_"))
    try:
        # 1) Flags reales del sample (vcxproj): MS ms_6_5 -Zi -Qembed_debug, PS ps_6_3 -Zi -Qembed_debug.
        debug_dir = tmp / "debug_65"
        debug_ms, debug_ps = compile_pair(
            args.dxc, debug_dir,
            ["-T", "ms_6_5", "-Zi", "-Qembed_debug"],
            ["-T", "ps_6_3", "-Zi", "-Qembed_debug"],
            "debug ms_6_5/ps_6_3 -Zi",
        )
        # 2) Caso -O3 actual (SM 6.6).
        opt_dir = tmp / "opt_66"
        opt_ms, opt_ps = compile_pair(
            args.dxc, opt_dir,
            ["-T", "ms_6_6", "-O3"],
            ["-T", "ps_6_6", "-O3"],
            "opt ms_6_6/ps_6_6 -O3",
        )
        print(f"shaders compilados en {tmp}")
        log_dir = tmp / "dump_log"
        make_dump_log(log_dir, debug_ms, debug_ps)

        if args.selftest:
            run_selftest(args.selftest, debug_dir, "debug ms_6_5/ps_6_3 -Zi (flags reales sample)")
            run_selftest(args.selftest, opt_dir, "opt ms_6_6/ps_6_6 -O3")
            r2 = subprocess.run([args.selftest, "dump", str(log_dir), str(tmp / "cache_dump")],
                                cwd=str(tmp), capture_output=True, text=True)
            print("--- selftest dump ---")
            print(r2.stdout)
            if r2.stderr:
                print(r2.stderr, file=sys.stderr)
            if r2.returncode != 0:
                raise RuntimeError(f"selftest dump fallo (exit {r2.returncode})")
        return 0
    except Exception as exc:  # noqa: BLE001
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    finally:
        if not args.keep:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
