# 📡 free trading signals — daily picks: https://194-242-56-10.sslip.io/m/gh
"""Pruebas de scripts/bench_make_registry.py (single y multi-bundle).

Compatible con unittest y pytest. Construye bundles sintéticos v11 con
test_analyze_cache_root.build_bundle y valida el flujo completo:
  * compatibilidad single-bundle (--layout-hash / autodescubrimiento de 1 bundle)
    y del JSON de salida existente;
  * multi-bundle roundtrip con --all-bundles y --bundle repeatable;
  * asignación determinista de mesh_group_id (base+índice y rango);
  * errores claros por layout_hash/mesh_group_id duplicados, colisiones,
    metas incoherentes y bundles inválidos.
"""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
SCRIPTS_DIR = REPO_ROOT / "scripts"
TESTS_DIR = Path(__file__).resolve().parent
for _p in (str(TOOLS_DIR), str(SCRIPTS_DIR), str(TESTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import registry_schema as rs  # noqa: E402
import analyze_meshes as am  # noqa: E402
import bench_make_registry as bmr  # noqa: E402
from test_analyze_cache_root import (  # noqa: E402
    build_bundle,
    V_AVAILABLE,
    V_COMPACTED,
    V_INDEX_ONLY,
    V_INDEX_R16,
    V_LOWER16,
    V_NAN,
)

# Campos históricos del JSON single-bundle que deben conservarse.
SINGLE_JSON_KEYS = {
    "out",
    "cache_root",
    "bundle_dir",
    "layout_hash",
    "mesh_group_id",
    "classification",
    "effective_decision",
    "flags",
    "flags_names",
    "artifact_crc32",
    "entry_crc32",
    "header_crc32",
    "total_size",
    "fast_flags",
    "fallback_flags",
    "fast_nan_free",
    "fast_nan_sanitized",
    "fast_index_r16",
    "fast_compacted",
    "shader_max_verts",
    "shader_max_prims",
    "numthreads",
    "dxil_ms_hash",
    "dxil_ps_hash",
    "root_sig_hash",
}


def make_bundle_entry(layout_hash: int, mesh_group_id: int = 0) -> rs.RegistryEntry:
    seed = layout_hash & 0xFFFFFFFF
    return rs.RegistryEntry(
        identity=rs.MregIdentity(
            mesh_group_id=mesh_group_id,
            layout_hash=layout_hash,
            dxil_ms_hash=0x1000000000000000 | seed,
            dxil_ps_hash=0x2000000000000000 | seed,
            dxil_as_hash=0,
            root_sig_hash=0x3000000000000000 | seed,
            asset_hash=0,
        ),
        geometry=rs.MregGeometry(
            vertex_stride=0,
            vertex_count=0,
            index_count=0,
            meshlet_count=0,
            unique_vertex_index_count=0,
            primitive_index_count=0,
            meshlet_subset_count=0,
            index_subset_count=0,
            last_meshlet_vert_count=0,
            last_meshlet_prim_count=0,
            vertex_attribute_mask=rs.KVERTEX_ATTR_POSITION | rs.KVERTEX_ATTR_NORMAL,
            index_size=4,
            unique_vertex_index_size=4,
            shader_max_verts=64,
            shader_max_prims=126,
            numthreads_x=128,
            numthreads_y=1,
            numthreads_z=1,
            output_topology=rs.MregOutputTopology.TRIANGLE,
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
            sphere_radius=1.7320508,
        ),
        name_artifact=rs.MregNameArtifact(artifact_crc32=0),
        name=None,
    )


def add_bundle(
    cache_root: Path,
    layout_hash: int,
    *,
    meta_mesh_group_id: int = 0,
    fast_flags: int = V_AVAILABLE | V_INDEX_ONLY,
    fallback_flags: int = V_AVAILABLE,
    fast_overrides: dict | None = None,
    meta_overrides: dict | None = None,
) -> int:
    entry = make_bundle_entry(layout_hash, mesh_group_id=meta_mesh_group_id)
    overrides = {"mesh_group_id": meta_mesh_group_id}
    if meta_overrides:
        overrides.update(meta_overrides)
    _bdir, crc = build_bundle(
        cache_root,
        entry,
        fast_flags=fast_flags,
        fallback_flags=fallback_flags,
        fast_overrides=fast_overrides,
        meta_overrides=overrides,
    )
    return crc


def run_cli(*args: object) -> subprocess.CompletedProcess:
    cmd = [
        sys.executable,
        str(SCRIPTS_DIR / "bench_make_registry.py"),
        *[str(a) for a in args],
    ]
    return subprocess.run(
        cmd,
        cwd=str(REPO_ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=120,
    )


def parse_stdout_json(proc: subprocess.CompletedProcess) -> dict:
    lines = [ln for ln in proc.stdout.splitlines() if ln.strip()]
    if not lines:
        raise AssertionError(f"stdout vacío; stderr={proc.stderr}")
    return json.loads(lines[-1])


class TestSingleBundleCompatibility(unittest.TestCase):
    def test_single_bundle_legacy_invocation_preserves_json_and_binary(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            out = root / "mesh_registry.bin"
            crc = add_bundle(
                cache,
                0x0123456789ABCDE1,
                fast_flags=V_AVAILABLE | V_INDEX_ONLY | V_NAN | V_LOWER16,
                fallback_flags=V_AVAILABLE | V_NAN,
            )
            # Invocación idéntica a la actual de scripts/run_benchmark.ps1.
            proc = run_cli(
                "--cache-root", cache, "--out", out, "--mesh-group-id", "1337"
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            js = parse_stdout_json(proc)
            self.assertTrue(
                SINGLE_JSON_KEYS.issubset(js.keys()),
                f"faltan campos: {SINGLE_JSON_KEYS - set(js.keys())}",
            )
            self.assertEqual(js["layout_hash"], "0x0123456789abcde1")
            self.assertEqual(js["mesh_group_id"], 1337)
            self.assertEqual(js["classification"], "STATIC_FAST_PATH")
            self.assertEqual(js["effective_decision"], "STATIC_FAST_PATH")
            self.assertEqual(js["artifact_crc32"], f"0x{crc:08x}")
            self.assertTrue(js["fast_nan_sanitized"])
            self.assertFalse(js["fast_nan_free"])
            self.assertFalse(js["fast_index_r16"])
            self.assertFalse(js["fast_compacted"])
            self.assertEqual(js["entry_count"], 1)
            self.assertEqual(len(js["entries"]), 1)
            self.assertEqual(js["entries"][0]["layout_hash"], js["layout_hash"])
            self.assertEqual(js["entries"][0]["mesh_group_id"], 1337)

            reg = rs.read_registry(out)
            self.assertEqual(reg.header.entry_count, 1)
            self.assertEqual(len(reg.valid_entries), 1)
            self.assertEqual(reg.lookup_index(0x0123456789ABCDE1), 0)
            ent = reg.entries[0]
            self.assertEqual(ent.identity.mesh_group_id, 1337)
            self.assertEqual(ent.name, "bench-ms-game-fast")
            self.assertEqual(ent.name_artifact.artifact_crc32, crc)
            self.assertEqual(
                ent.classify.entry_crc32, rs.crc32_entry_bytes(ent.pack())
            )
            self.assertTrue(ent.classify.flags & rs.MregFlags.INDEX_ONLY_FASTPATH)
            self.assertTrue(ent.classify.flags & rs.MregFlags.ASSET_VERIFIED)
            self.assertTrue(ent.classify.flags & rs.MregFlags.NAN_SANITIZED)
            self.assertTrue(ent.classify.flags & rs.MregFlags.NEEDS_LOWER16)
            self.assertEqual(
                rs.effective_decision(ent), rs.MregClassification.STATIC_FAST_PATH
            )

            # --layout-hash explícito + --name/--mesh-group-id personalizados.
            out2 = root / "mesh_registry2.bin"
            proc2 = run_cli(
                "--cache-root",
                cache,
                "--out",
                out2,
                "--layout-hash",
                "0x0123456789ABCDE1",
                "--mesh-group-id",
                "0x2000",
                "--name",
                "custom-name",
            )
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            reg2 = rs.read_registry(out2)
            self.assertEqual(reg2.entries[0].identity.mesh_group_id, 0x2000)
            self.assertEqual(reg2.entries[0].name, "custom-name")

    def test_multiple_bundles_without_selection_still_requires_layout_hash(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            add_bundle(cache, 0xAAAAAAAAAAAAAAA1)
            add_bundle(cache, 0xBBBBBBBBBBBBBBB2)
            out = root / "reg.bin"
            proc = run_cli("--cache-root", cache, "--out", out)
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("--layout-hash", proc.stderr)
            self.assertFalse(out.exists())

            # Con --layout-hash selecciona exactamente ese bundle.
            proc2 = run_cli(
                "--cache-root",
                cache,
                "--out",
                out,
                "--layout-hash",
                "bbbbbbbbbbbbbbb2",
                "--mesh-group-id",
                "1337",
            )
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            reg = rs.read_registry(out)
            self.assertEqual(reg.header.entry_count, 1)
            self.assertEqual(reg.entries[0].identity.layout_hash, 0xBBBBBBBBBBBBBBB2)


class TestMultiBundleRoundtrip(unittest.TestCase):
    def test_all_bundles_roundtrip_sorted_and_deterministic(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            # Orden de creación no ordenado (C, A, B) para verificar orden por hash.
            crcs = {
                0x0123456789ABCDE3: add_bundle(cache, 0x0123456789ABCDE3),
                0x0123456789ABCDE1: add_bundle(
                    cache,
                    0x0123456789ABCDE1,
                    fast_flags=V_AVAILABLE | V_INDEX_ONLY | V_NAN,
                    fallback_flags=V_AVAILABLE,
                ),
                0x0123456789ABCDE2: add_bundle(cache, 0x0123456789ABCDE2),
            }
            out1 = root / "reg1.bin"
            out2 = root / "reg2.bin"
            for out in (out1, out2):
                proc = run_cli(
                    "--cache-root",
                    cache,
                    "--out",
                    out,
                    "--all-bundles",
                    "--mesh-group-id",
                    "1337",
                    "--name",
                    "bench",
                )
                self.assertEqual(proc.returncode, 0, proc.stderr)
            js = parse_stdout_json(proc)
            self.assertEqual(js["entry_count"], 3)
            self.assertTrue(js["all_static_fast_path"])
            self.assertEqual(js["classification"], "STATIC_FAST_PATH")
            self.assertEqual(js["effective_decision"], "STATIC_FAST_PATH")
            expected_hashes = [
                0x0123456789ABCDE1,
                0x0123456789ABCDE2,
                0x0123456789ABCDE3,
            ]
            self.assertEqual(
                js["layout_hashes"], [f"0x{h:016x}" for h in expected_hashes]
            )
            self.assertEqual(js["mesh_group_ids"], [1337, 1338, 1339])
            self.assertEqual(len(js["entries"]), 3)
            for i, ent_js in enumerate(js["entries"]):
                self.assertEqual(ent_js["index"], i)
                self.assertEqual(ent_js["layout_hash"], f"0x{expected_hashes[i]:016x}")
                self.assertEqual(ent_js["mesh_group_id"], 1337 + i)
                self.assertEqual(ent_js["name"], f"bench-{i:02d}")
                self.assertEqual(ent_js["classification"], "STATIC_FAST_PATH")
                self.assertEqual(ent_js["effective_decision"], "STATIC_FAST_PATH")
                self.assertEqual(
                    ent_js["artifact_crc32"], f"0x{crcs[expected_hashes[i]]:08x}"
                )
                self.assertIn("INDEX_ONLY_FASTPATH", ent_js["flags_names"])
                self.assertIn("ASSET_VERIFIED", ent_js["flags_names"])
                self.assertIn("fast_flags", ent_js)
                self.assertIn("fast_compacted", ent_js)
                self.assertIn("fast_index_r16", ent_js)
            self.assertTrue(js["entries"][0]["fast_nan_sanitized"])
            self.assertEqual(
                js["entries"][0]["flags"] & rs.MregFlags.NAN_SANITIZED,
                rs.MregFlags.NAN_SANITIZED,
            )

            data1 = out1.read_bytes()
            data2 = out2.read_bytes()
            self.assertEqual(data1, data2)

            reg = rs.read_registry(out1)
            self.assertEqual(reg.header.entry_count, 3)
            self.assertEqual(len(reg.valid_entries), 3)
            self.assertEqual(reg.entry_errors, {})
            for i, lh in enumerate(expected_hashes):
                idx = reg.lookup_index(lh)
                self.assertEqual(idx, i)
                ent = reg.lookup(lh)
                self.assertIsNotNone(ent)
                self.assertEqual(ent.identity.mesh_group_id, 1337 + i)
                self.assertEqual(ent.name, f"bench-{i:02d}")
                self.assertEqual(ent.name_artifact.artifact_crc32, crcs[lh])
                self.assertEqual(
                    ent.classify.entry_crc32, rs.crc32_entry_bytes(ent.pack())
                )
                self.assertEqual(
                    rs.effective_decision(ent), rs.MregClassification.STATIC_FAST_PATH
                )
                self.assertEqual(ent.identity.dxil_ms_hash, 0x1000000000000000 | (lh & 0xFFFFFFFF))
            self.assertEqual(reg.header.crc32, rs.crc32_global(data1))
            # El header index_capacity cumple el mínimo del schema para N=3.
            self.assertGreaterEqual(reg.header.index_capacity, 8)

    def test_explicit_bundle_specs_assign_exact_ids_in_order(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            lh_a = 0x00000000000000A1
            lh_b = 0x00000000000000B2
            lh_c = 0x00000000000000C3
            crc_a = add_bundle(cache, lh_a)
            crc_b = add_bundle(cache, lh_b)
            add_bundle(cache, lh_c)
            out = root / "reg.bin"
            proc = run_cli(
                "--cache-root",
                cache,
                "--out",
                out,
                "--bundle",
                f"{lh_b:016x}=0x2000",
                "--bundle",
                f"{lh_a:016x}=5000",
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            js = parse_stdout_json(proc)
            self.assertEqual(js["entry_count"], 2)
            self.assertEqual(
                js["layout_hashes"], [f"0x{lh_b:016x}", f"0x{lh_a:016x}"]
            )
            self.assertEqual(js["mesh_group_ids"], [0x2000, 5000])
            reg = rs.read_registry(out)
            self.assertEqual(reg.header.entry_count, 2)
            self.assertEqual(reg.lookup_index(lh_b), 0)
            self.assertEqual(reg.lookup_index(lh_a), 1)
            self.assertIsNone(reg.lookup_index(lh_c))
            self.assertEqual(reg.entries[0].identity.mesh_group_id, 0x2000)
            self.assertEqual(reg.entries[1].identity.mesh_group_id, 5000)
            self.assertEqual(reg.entries[0].name_artifact.artifact_crc32, crc_b)
            self.assertEqual(reg.entries[1].name_artifact.artifact_crc32, crc_a)
            self.assertEqual(reg.entries[0].name, "bench-ms-game-fast-00")
            self.assertEqual(reg.entries[1].name, "bench-ms-game-fast-01")

    def test_compacted_r16_flags_roundtrip_single_and_multi(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            lh_c = 0x0123456789ABCDF1
            lh_r = 0x0123456789ABCDF2
            add_bundle(
                cache,
                lh_r,
                fast_flags=V_AVAILABLE | V_INDEX_ONLY | V_COMPACTED | V_INDEX_R16,
                fast_overrides={"index_size": 2},
            )
            add_bundle(cache, lh_c)
            # Single bundle: campos legacy fast_index_r16/fast_compacted = true.
            out_single = root / "single.bin"
            proc_single = run_cli(
                "--cache-root",
                cache,
                "--out",
                out_single,
                "--layout-hash",
                f"{lh_r:016x}",
            )
            self.assertEqual(proc_single.returncode, 0, proc_single.stderr)
            js_single = parse_stdout_json(proc_single)
            self.assertTrue(js_single["fast_index_r16"])
            self.assertTrue(js_single["fast_compacted"])
            self.assertTrue(SINGLE_JSON_KEYS.issubset(js_single.keys()))
            # Multi: flags por entrada coherentes.
            out_multi = root / "multi.bin"
            proc_multi = run_cli(
                "--cache-root", cache, "--out", out_multi, "--all-bundles"
            )
            self.assertEqual(proc_multi.returncode, 0, proc_multi.stderr)
            js_multi = parse_stdout_json(proc_multi)
            by_hash = {e["layout_hash"]: e for e in js_multi["entries"]}
            self.assertTrue(by_hash[f"0x{lh_r:016x}"]["fast_index_r16"])
            self.assertTrue(by_hash[f"0x{lh_r:016x}"]["fast_compacted"])
            self.assertFalse(by_hash[f"0x{lh_c:016x}"]["fast_index_r16"])
            self.assertFalse(by_hash[f"0x{lh_c:016x}"]["fast_compacted"])
            reg = rs.read_registry(out_multi)
            self.assertEqual(len(reg.valid_entries), 2)
            for lh in (lh_c, lh_r):
                ent = reg.lookup(lh)
                self.assertIsNotNone(ent)
                self.assertEqual(
                    rs.effective_decision(ent),
                    rs.MregClassification.STATIC_FAST_PATH,
                )

    def test_single_explicit_bundle_uses_base_name(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            lh = 0x00000000000000D4
            add_bundle(cache, lh)
            out = root / "reg.bin"
            proc = run_cli(
                "--cache-root",
                cache,
                "--out",
                out,
                "--bundle",
                f"{lh:016x}=777",
                "--name",
                "solo",
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            js = parse_stdout_json(proc)
            self.assertEqual(js["entry_count"], 1)
            self.assertEqual(js["mesh_group_id"], 777)
            # Compatibilidad single: campos top-level presentes.
            self.assertTrue(SINGLE_JSON_KEYS.issubset(js.keys()))
            reg = rs.read_registry(out)
            self.assertEqual(reg.entries[0].name, "solo")


class TestDeterministicMeshGroupIds(unittest.TestCase):
    def test_base_plus_index_and_explicit_range(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            hashes = [
                0x0000000000000010,
                0x0000000000000020,
                0x0000000000000030,
            ]
            # Crear en orden inverso.
            for lh in reversed(hashes):
                add_bundle(cache, lh)

            targets1 = bmr.resolve_targets(
                cache,
                layout_hash=None,
                all_bundles=True,
                bundle_specs=None,
                mesh_group_id_spec="1337",
                name="bench",
            )
            targets2 = bmr.resolve_targets(
                cache,
                layout_hash=None,
                all_bundles=True,
                bundle_specs=None,
                mesh_group_id_spec="1337",
                name="bench",
            )
            self.assertEqual(targets1, targets2)
            self.assertEqual([t[0] for t in targets1], hashes)
            self.assertEqual([t[1] for t in targets1], [1337, 1338, 1339])

            targets_range = bmr.resolve_targets(
                cache,
                layout_hash=None,
                all_bundles=True,
                bundle_specs=None,
                mesh_group_id_spec="9000-9002",
                name="bench",
            )
            self.assertEqual([t[1] for t in targets_range], [9000, 9001, 9002])
            self.assertEqual([t[0] for t in targets_range], hashes)

            out = root / "reg_range.bin"
            proc = run_cli(
                "--cache-root",
                cache,
                "--out",
                out,
                "--all-bundles",
                "--mesh-group-id",
                "9000-9002",
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            js = parse_stdout_json(proc)
            self.assertEqual(js["mesh_group_ids"], [9000, 9001, 9002])
            # Rango mayor que el número de bundles: se asigna desde el inicio.
            proc_wide = run_cli(
                "--cache-root",
                cache,
                "--out",
                root / "reg_wide.bin",
                "--all-bundles",
                "--mesh-group-id",
                "500-999",
            )
            self.assertEqual(proc_wide.returncode, 0, proc_wide.stderr)
            self.assertEqual(
                parse_stdout_json(proc_wide)["mesh_group_ids"], [500, 501, 502]
            )

    def test_invalid_mesh_group_id_specs_fail_cleanly(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            add_bundle(cache, 0x100)
            add_bundle(cache, 0x200)
            cases = [
                ("0", "ERROR"),
                ("-1", "ERROR"),
                ("100-100", "insuficiente"),
                ("200-100", "fin < inicio"),
                (f"{rs.MASK64}-{rs.MASK64}", "insuficiente"),
            ]
            for spec, needle in cases:
                out = root / f"reg_{abs(hash(spec))}.bin"
                proc = run_cli(
                    "--cache-root",
                    cache,
                    "--out",
                    out,
                    "--all-bundles",
                    "--mesh-group-id",
                    spec,
                )
                self.assertNotEqual(proc.returncode, 0, spec)
                self.assertIn("ERROR", proc.stderr, spec)
                self.assertIn(needle, proc.stderr, spec)
                self.assertFalse(out.exists(), spec)

            # Overflow base+index (1 bundle, base = 2^64-1? 1 bundle sí cabe;
            # con 2 bundles y base=MASK64 debe fallar).
            proc = run_cli(
                "--cache-root",
                cache,
                "--out",
                root / "overflow.bin",
                "--all-bundles",
                "--mesh-group-id",
                str(rs.MASK64),
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("excede", proc.stderr)


class TestMultiBundleErrors(unittest.TestCase):
    def test_duplicate_layout_and_mesh_group_id_in_bundle_args(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            lh_a = 0x0000000000000A01
            lh_b = 0x0000000000000B02
            add_bundle(cache, lh_a)
            add_bundle(cache, lh_b)

            out = root / "dup_layout.bin"
            proc = run_cli(
                "--cache-root",
                cache,
                "--out",
                out,
                "--bundle",
                f"{lh_a:016x}=100",
                "--bundle",
                f"{lh_a:016x}=200",
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("layout_hash duplicado", proc.stderr)
            self.assertFalse(out.exists())

            out = root / "dup_group.bin"
            proc = run_cli(
                "--cache-root",
                cache,
                "--out",
                out,
                "--bundle",
                f"{lh_a:016x}=100",
                "--bundle",
                f"{lh_b:016x}=100",
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("mesh_group_id duplicado", proc.stderr)
            self.assertIn("colisión", proc.stderr)
            self.assertFalse(out.exists())

    def test_incompatible_argument_combinations(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            lh = 0x0000000000000C03
            add_bundle(cache, lh)
            out = root / "reg.bin"
            cases = [
                (
                    ["--bundle", f"{lh:016x}=1", "--all-bundles"],
                    "--bundle no es compatible con --all-bundles",
                ),
                (
                    ["--bundle", f"{lh:016x}=1", "--layout-hash", f"{lh:016x}"],
                    "--bundle no es compatible con --layout-hash",
                ),
                (
                    ["--bundle", f"{lh:016x}=1", "--mesh-group-id", "5"],
                    "--bundle no es compatible con --mesh-group-id",
                ),
                (
                    ["--all-bundles", "--layout-hash", f"{lh:016x}"],
                    "--all-bundles no es compatible con --layout-hash",
                ),
                (["--bundle", f"{lh:016x}"], "--bundle debe tener el formato"),
                (["--bundle", "zzzz=1"], "layout_hash no es hexadecimal"),
            ]
            for extra, needle in cases:
                proc = run_cli("--cache-root", cache, "--out", out, *extra)
                self.assertNotEqual(proc.returncode, 0, extra)
                self.assertIn(needle, proc.stderr, extra)
                self.assertFalse(out.exists(), extra)

    def test_meta_mesh_group_id_mismatch_and_collision_is_clear(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            lh = 0x0000000000000D04
            add_bundle(cache, lh, meta_mesh_group_id=777)
            out = root / "reg.bin"
            proc = run_cli(
                "--cache-root",
                cache,
                "--out",
                out,
                "--mesh-group-id",
                "1337",
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("meta.mesh_group_id", proc.stderr)
            self.assertIn("asignado", proc.stderr)
            self.assertFalse(out.exists())

    def test_invalid_bundle_in_multi_bundle_fails_with_layout_context(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            good = 0x0000000000000E05
            bad = 0x0000000000000E06
            add_bundle(cache, good)
            # Sin INDEX_ONLY: el bundle no sirve para FAST.
            add_bundle(cache, bad, fast_flags=V_AVAILABLE)
            out = root / "reg.bin"
            proc = run_cli(
                "--cache-root", cache, "--out", out, "--all-bundles"
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn(f"0x{bad:016x}", proc.stderr)
            self.assertIn("FAST", proc.stderr)
            self.assertFalse(out.exists())

    def test_corrupt_bundle_in_multi_bundle_fails(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            cache = root / "cache"
            good = 0x0000000000000F07
            corrupt = 0x0000000000000F08
            add_bundle(cache, good)
            add_bundle(cache, corrupt)
            # Corromper un artefacto del segundo bundle.
            bad_file = (
                cache
                / f"v{rs.KCONVERT_ABI_CURRENT}"
                / f"{corrupt:016x}"
                / "fast_cs.dxil"
            )
            bad_file.write_bytes(b"CORRUPTED")
            out = root / "reg.bin"
            proc = run_cli("--cache-root", cache, "--out", out, "--all-bundles")
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn(f"0x{corrupt:016x}", proc.stderr)
            self.assertIn("bundle inválido", proc.stderr)
            self.assertFalse(out.exists())


if __name__ == "__main__":
    unittest.main()
