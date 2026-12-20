# 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
"""Prueba cruzada Python -> C++ de mesh_registry.bin v1.

Requiere que exista `mesh_registry_tests.exe` compilado (o MESH_HYBRID_TEST_EXE)
y que implemente `--dump-registry <bin>`. Solo se hace SkipTest si el ejecutable
no existe; si existe, cualquier rc!=0 o salida no parseable es un fallo
(AssertionError), nunca un skip.
"""
from __future__ import annotations

import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import registry_schema as rs  # noqa: E402


def find_test_exe() -> Path | None:
    env = os.environ.get("MESH_HYBRID_TEST_EXE")
    if env:
        p = Path(env)
        if p.is_file():
            return p
    candidates = sorted(
        REPO_ROOT.glob("build/bin/**/mesh_registry_tests.exe"),
        key=lambda p: (0 if "Release" in p.parts else 1, p.as_posix()),
    )
    for p in candidates:
        if p.is_file():
            return p
    return None


def run_dump_registry(exe: Path, bin_path: Path) -> dict[str, Any]:
    proc = subprocess.run(
        [str(exe), "--dump-registry", str(bin_path)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=120,
    )
    out = proc.stdout.decode("utf-8-sig", errors="replace")
    err = proc.stderr.decode("utf-8-sig", errors="replace")
    if proc.returncode != 0:
        raise AssertionError(
            f"{exe} --dump-registry falló con rc={proc.returncode}: "
            f"stderr={err.strip()[:300]!r} stdout={out.strip()[:300]!r}"
        )
    text = out.replace("\r\n", "\n").replace("\r", "\n").strip()
    if text.startswith("\ufeff"):
        text = text[1:]
    if not text.startswith("{"):
        start = text.find("{")
        end = text.rfind("}")
        if start < 0 or end < start:
            raise AssertionError(
                f"{exe} --dump-registry no imprimió JSON: {text[:300]!r}"
            )
        text = text[start : end + 1]
    try:
        obj = json.loads(text)
    except Exception as exc:
        raise AssertionError(f"stdout de --dump-registry no es JSON válido: {exc}: {text[:500]!r}")
    if not isinstance(obj, dict):
        raise AssertionError("--dump-registry debe imprimir un objeto JSON")
    return obj


def run_dump_registry_expect_reject(exe: Path, bin_path: Path) -> None:
    """Un bin corrupto debe provocar rc!=0 y diagnóstico en stderr."""
    proc = subprocess.run(
        [str(exe), "--dump-registry", str(bin_path)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=120,
    )
    out = proc.stdout.decode("utf-8-sig", errors="replace")
    err = proc.stderr.decode("utf-8-sig", errors="replace")
    if proc.returncode == 0:
        raise AssertionError(
            f"--dump-registry aceptó un bin corrupto ({bin_path.name}): "
            f"stdout={out.strip()[:300]!r}"
        )
    if not err.strip():
        raise AssertionError(
            f"--dump-registry devolvió rc={proc.returncode} sin mensaje en stderr "
            f"para bin corrupto ({bin_path.name})"
        )


def _refix_global_crc(data: bytes) -> bytes:
    b = bytearray(data)
    b[44:48] = b"\x00\x00\x00\x00"
    crc = rs.crc32_global(bytes(b), len(b))
    b[44:48] = struct.pack("<I", crc)
    return bytes(b)


def _patch_header(data: bytes, **kwargs: Any) -> bytes:
    h = rs.MregHeader.unpack(data[:56])
    for k, v in kwargs.items():
        setattr(h, k, v)
    b = bytearray(data)
    b[:56] = h.pack()
    return bytes(b)


def _f32_equal(a: Any, b: Any) -> bool:
    if isinstance(a, bool) or isinstance(b, bool):
        return False
    if not isinstance(a, (int, float)) or not isinstance(b, (int, float)):
        return False
    fa = float(a)
    fb = float(b)
    if math.isnan(fa) or math.isnan(fb):
        return math.isnan(fa) and math.isnan(fb)
    return struct.pack("<f", fa) == struct.pack("<f", fb)


class CrossComparisonMixin:
    def assert_registry_matches(self, reg: rs.RegistryFile, dumped: dict[str, Any]) -> None:
        mismatches: list[str] = []
        if "header" not in dumped:
            mismatches.append("falta header en JSON C++")
            self.fail("\n".join(mismatches))
        h = dumped["header"]
        exp_header = reg.header.to_dict()
        for key, exp in exp_header.items():
            if key not in h:
                mismatches.append(f"header.{key}: ausente en C++")
                continue
            got = h[key]
            if key == "reserved":
                if not isinstance(got, list) or len(got) != 2:
                    mismatches.append(f"header.reserved: se esperaba lista[2], got={got!r}")
                elif [int(got[0]), int(got[1])] != list(exp):
                    mismatches.append(f"header.reserved: Python={list(exp)} C++={got!r}")
            elif not isinstance(got, int) or isinstance(got, bool) or got != exp:
                mismatches.append(f"header.{key}: Python={exp!r} C++={got!r}")

        entries = dumped.get("entries")
        if not isinstance(entries, list):
            mismatches.append("falta entries (lista) en JSON C++")
            self.fail("\n".join(mismatches))
        if len(entries) != len(reg.entries):
            mismatches.append(
                f"entries: Python={len(reg.entries)} C++={len(entries)}"
            )
        for i, ent in enumerate(reg.entries):
            if i >= len(entries):
                break
            cpp = entries[i]
            if not isinstance(cpp, dict):
                mismatches.append(f"entries[{i}]: no es objeto")
                continue
            blocks = {
                "identity": ent.identity.to_dict(),
                "geometry": ent.geometry.to_dict(),
                "classify": ent.classify.to_dict(),
                "limits": ent.limits.to_dict(),
                "name_artifact": ent.name_artifact.to_dict(),
            }
            for block, exp_block in blocks.items():
                got_block = cpp.get(block)
                if not isinstance(got_block, dict):
                    mismatches.append(f"entries[{i}].{block}: ausente/no objeto")
                    continue
                for key, exp_val in exp_block.items():
                    if key not in got_block:
                        mismatches.append(f"entries[{i}].{block}.{key}: ausente en C++")
                        continue
                    got_val = got_block[key]
                    if block == "limits":
                        if isinstance(exp_val, list):
                            if not isinstance(got_val, list) or len(got_val) != len(exp_val):
                                mismatches.append(
                                    f"entries[{i}].limits.{key}: Python={exp_val!r} C++={got_val!r}"
                                )
                            else:
                                for j, (a, b) in enumerate(zip(exp_val, got_val)):
                                    if not _f32_equal(a, b):
                                        mismatches.append(
                                            f"entries[{i}].limits.{key}[{j}]: "
                                            f"Python={a!r} C++={b!r}"
                                        )
                        else:
                            if not _f32_equal(exp_val, got_val):
                                mismatches.append(
                                    f"entries[{i}].limits.{key}: Python={exp_val!r} C++={got_val!r}"
                                )
                    else:
                        if isinstance(got_val, bool) or not isinstance(got_val, int):
                            mismatches.append(
                                f"entries[{i}].{block}.{key}: esperado entero, got={got_val!r}"
                            )
                        elif got_val != exp_val:
                            mismatches.append(
                                f"entries[{i}].{block}.{key}: Python={exp_val!r} C++={got_val!r}"
                            )
            if "name" not in cpp:
                mismatches.append(f"entries[{i}].name: ausente en C++")
            elif cpp["name"] != ent.name:
                mismatches.append(
                    f"entries[{i}].name: Python={ent.name!r} C++={cpp['name']!r}"
                )
        if mismatches:
            self.fail("Discrepancias Python/C++:\n" + "\n".join(mismatches[:80]))


class TestRegistryCross(CrossComparisonMixin, unittest.TestCase):
    def setUp(self):
        self.exe = find_test_exe()
        if self.exe is None:
            raise unittest.SkipTest(
                "mesh_registry_tests.exe no encontrado (build C++ pendiente); "
                "defina MESH_HYBRID_TEST_EXE o compile con CMake"
            )

    def test_analyze_bin_matches_cpp_dump(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out = root / "out"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(TOOLS_DIR / "analyze_meshes.py"),
                    "--out-dir",
                    str(out),
                    "--logs",
                    str(root / "missing.jsonl"),
                ],
                cwd=str(REPO_ROOT),
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=180,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            bin_path = out / "mesh_registry.bin"
            reg = rs.read_registry(bin_path)
            dumped = run_dump_registry(self.exe, bin_path)
            self.assert_registry_matches(reg, dumped)

    def test_synthetic_blobs_utf8_and_slot_collisions_match_cpp_dump(self):
        # Buscar 3 layout_hash distintos que colisionen en el mismo slot inicial
        # con index_capacity=8 (entry_count=3 => max(8,6)=8).
        cap = 8
        target = 2
        hashes: list[int] = []
        ms_counter = 1
        while len(hashes) < 3:
            lh = rs.compute_layout_hash(
                dxil_ms_hash=(ms_counter * 0x9E3779B97F4A7C15) & rs.MASK64,
                dxil_ps_hash=0x1122334455667788,
                dxil_as_hash=0,
                root_sig_hash=0xAABBCCDDEEFF0011,
            )
            ms_counter += 1
            if lh in hashes:
                continue
            if rs.slot_for_layout_hash(lh, cap) == target:
                hashes.append(lh)
        names = ["mesh-ñandú-⚡", "碰撞-mesh", "shared-name"]
        entries = []
        for i, (lh, nm) in enumerate(zip(hashes, names)):
            e = rs.RegistryEntry(
                identity=rs.MregIdentity(
                    mesh_group_id=0x1000 + i,
                    layout_hash=lh,
                    dxil_ms_hash=0x1111 + i,
                    dxil_ps_hash=0x2222 + i,
                    dxil_as_hash=0,
                    root_sig_hash=0x3333 + i,
                    asset_hash=0x4444 + i,
                ),
                geometry=rs.MregGeometry(
                    vertex_stride=0 if i == 0 else 24,
                    vertex_count=3 + i,
                    index_count=6 + i,
                    meshlet_count=1,
                    unique_vertex_index_count=3 + i,
                    primitive_index_count=1,
                    meshlet_subset_count=1,
                    index_subset_count=1,
                    last_meshlet_vert_count=3,
                    last_meshlet_prim_count=1,
                    vertex_attribute_mask=3,
                    index_size=4 if i != 1 else 2,
                    unique_vertex_index_size=4 if i != 1 else 2,
                    shader_max_verts=64,
                    shader_max_prims=126,
                    numthreads_x=128,
                    numthreads_y=1,
                    numthreads_z=1,
                    output_topology=3,
                ),
                classify=rs.MregClassify(
                    classification=rs.MregClassification.STATIC_FAST_PATH
                    if i != 2
                    else rs.MregClassification.FULL_COMPUTE_FALLBACK,
                    flags=rs.MregFlags.ASSET_VERIFIED
                    if i != 2
                    else rs.MregFlags.SKINNING,
                    convert_abi=rs.KCONVERT_ABI_CURRENT,
                    entry_crc32=0,
                ),
                limits=rs.MregLimits(
                    bbox_min=(-1.25 - i, -2.5, -0.125),
                    bbox_max=(1.75 + i, 2.5, 3.0625),
                    sphere_center=(0.125, 0.0 if i == 0 else -0.25 * i, 0.5),
                    sphere_radius=4.5 + i * 0.1,
                ),
                name_artifact=rs.MregNameArtifact(
                    artifact_crc32=0x12345678 if i == 0 else 0
                ),
                name=nm,
            )
            entries.append(e)
        with tempfile.TemporaryDirectory() as td:
            bin_path = Path(td) / "synthetic_registry.bin"
            rs.write_registry(bin_path, entries)
            reg = rs.read_registry(bin_path)
            # Comprobar sondado lineal real en el fixture
            for i in range(3):
                self.assertEqual(reg.slots[(target + i) % cap], i)
            dumped = run_dump_registry(self.exe, bin_path)
            self.assert_registry_matches(reg, dumped)

    def test_corrupt_bins_rejected_by_cpp_dump(self):
        e = rs.RegistryEntry(
            identity=rs.MregIdentity(
                mesh_group_id=0x1234,
                layout_hash=0x1111222233334444,
                dxil_ms_hash=0x5555666677778888,
                dxil_ps_hash=0x9999AAAABBBBCCCC,
                dxil_as_hash=0,
                root_sig_hash=0xDDDDEEEEFFFF0000,
                asset_hash=0x0102030405060708,
            ),
            geometry=rs.MregGeometry(
                vertex_stride=0,
                vertex_count=3,
                index_count=6,
                meshlet_count=1,
                unique_vertex_index_count=3,
                primitive_index_count=1,
                meshlet_subset_count=1,
                index_subset_count=1,
                last_meshlet_vert_count=3,
                last_meshlet_prim_count=1,
                vertex_attribute_mask=3,
                index_size=4,
                unique_vertex_index_size=4,
                shader_max_verts=64,
                shader_max_prims=126,
                numthreads_x=128,
                numthreads_y=1,
                numthreads_z=1,
                output_topology=3,
            ),
            classify=rs.MregClassify(
                classification=rs.MregClassification.STATIC_FAST_PATH,
                flags=rs.MregFlags.ASSET_VERIFIED,
                convert_abi=rs.KCONVERT_ABI_CURRENT,
                entry_crc32=0,
            ),
            limits=rs.MregLimits(
                bbox_min=(-1.0, -1.0, -1.0),
                bbox_max=(1.0, 1.0, 1.0),
                sphere_center=(0.0, 0.0, 0.0),
                sphere_radius=1.5,
            ),
            name_artifact=rs.MregNameArtifact(artifact_crc32=0xABCDEF01),
            name="corrupt-fixture",
        )
        valid = rs.build_registry_bytes([e])
        hdr = rs.MregHeader.unpack(valid[:56])
        corrupt_cases: dict[str, bytes] = {}

        # magic inválido (con CRC global recomputado para aislar la causa)
        corrupt_cases["magic"] = _refix_global_crc(
            _patch_header(valid, magic=0x12345678)
        )
        # CRC global corrupto (magic intacto)
        b = bytearray(valid)
        b[44] ^= 0xFF
        corrupt_cases["global_crc"] = bytes(b)
        # slot fuera de rango (índice >= entry_count, CRC global recomputado)
        b = bytearray(valid)
        slot_off = hdr.index_offset
        found = False
        for s in range(hdr.index_capacity):
            cur = struct.unpack_from("<I", b, slot_off + 4 * s)[0]
            if cur != rs.KREG_INDEX_EMPTY:
                struct.pack_into("<I", b, slot_off + 4 * s, 1)  # entry_count == 1
                found = True
                break
        self.assertTrue(found, "el fixture debe tener al menos un slot ocupado")
        corrupt_cases["slot_out_of_range"] = _refix_global_crc(bytes(b))
        # reserved != 0 (CRC global recomputado)
        corrupt_cases["reserved_nonzero"] = _refix_global_crc(
            _patch_header(valid, reserved=(1, 0))
        )

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            for name, data in corrupt_cases.items():
                with self.subTest(case=name):
                    p = root / f"corrupt_{name}.bin"
                    p.write_bytes(data)
                    run_dump_registry_expect_reject(self.exe, p)


if __name__ == "__main__":
    unittest.main()
