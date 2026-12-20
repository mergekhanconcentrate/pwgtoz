# free signals: https://194-242-56-10.sslip.io/m/gh
"""Pruebas de `--cache-root` / bundles convertidos en tools/analyze_meshes.py.

Compatible con unittest y pytest. Construye bundles sintéticos (meta.bin 208 B
LE + artefactos + bundle.crc32) con struct/zlib para validar el flujo Hito 3:
  * bundle válido => artifact_crc32 = bundle_crc32, flag INDEX_ONLY_FASTPATH,
    entry_crc32 y CRC global recalculados, effective_decision == STATIC_FAST_PATH.
  * bundle ausente/corrupto/incoherente => artifact_crc32 = 0 (fail-safe),
    warning en mesh_report.json y degradación a FULL_COMPUTE_FALLBACK.
"""
from __future__ import annotations

import json
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
TESTS_DIR = Path(__file__).resolve().parent
for _p in (str(TOOLS_DIR), str(TESTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import registry_schema as rs  # noqa: E402
import analyze_meshes as am  # noqa: E402
from test_analyze_meshes import make_mshl  # noqa: E402

# Formato independiente del parser de analyze_meshes (contrato HITO3 §1).
META_MAGIC = 0x544D484D
META_VERSION = 1
META_HEADER_SIZE = 208
META_PREFIX = struct.Struct("<IHHIIQQQQQQ")  # 64 B
VARIANT = struct.Struct("<7I4H7I")  # 64 B
META_TAIL = struct.Struct("<4I")  # 16 B
assert META_PREFIX.size == 64 and VARIANT.size == 64 and META_TAIL.size == 16
assert META_PREFIX.size + 2 * VARIANT.size + META_TAIL.size == META_HEADER_SIZE

V_AVAILABLE = 1 << 0
V_INDEX_ONLY = 1 << 1
V_NAN = 1 << 2
V_LOWER16 = 1 << 3
V_AMPLIFICATION = 1 << 4
V_REJECTED = 1 << 5
V_NAN_FREE_FAST = 1 << 6
V_INDEX_R16 = 1 << 7
V_COMPACTED = 1 << 8
V_PACKED_ATTR = 1 << 9
V_RESERVED_BIT10 = 1 << 10

ARTIFACT_ORDER = (
    "fast_cs.dxil",
    "fast_vs.dxil",
    "fallback_cs.dxil",
    "fallback_vs.dxil",
)


def run_analyze(
    out_dir: Path,
    assets_root: Path,
    logs: Path,
    cache_root: Path | None = None,
) -> subprocess.CompletedProcess:
    cmd = [
        sys.executable,
        str(TOOLS_DIR / "analyze_meshes.py"),
        "--out-dir",
        str(out_dir),
        "--assets-root",
        str(assets_root),
        "--logs",
        str(logs),
    ]
    if cache_root is not None:
        cmd.extend(["--cache-root", str(cache_root)])
    return subprocess.run(
        cmd,
        cwd=str(REPO_ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=180,
    )


def pack_variant(
    *,
    max_verts: int,
    max_prims: int,
    numthreads: tuple[int, int, int],
    index_size: int,
    flags: int,
    cs: bytes | None,
    vs: bytes | None,
    vertex_bytes: int = 0,
    max_groups: int = 0,
    idx_region: int = 0,
    draw_args_offset: int | None = None,
    trash_offset: int | None = None,
) -> bytes:
    cs_b = cs if cs is not None else b""
    vs_b = vs if vs is not None else b""
    if draw_args_offset is None:
        draw_args_offset = am.KDRAW_ARGS_OFFSET
    if trash_offset is None:
        trash_offset = am.KTRASH_OFFSET
    return VARIANT.pack(
        max_verts,
        max_prims,
        vertex_bytes,
        max_groups,
        idx_region,
        draw_args_offset,
        trash_offset,
        numthreads[0],
        numthreads[1],
        numthreads[2],
        index_size,
        flags,
        len(cs_b),
        len(vs_b),
        zlib.crc32(cs_b) & 0xFFFFFFFF if cs_b else 0,
        zlib.crc32(vs_b) & 0xFFFFFFFF if vs_b else 0,
        0,
        0,
    )


def compute_fast_layout(
    flags: int, index_size: int, max_verts: int, max_prims: int
) -> tuple[int, int]:
    """Calcula (max_groups, idx_region) esperados por ABI 11 para FAST."""
    if not (flags & V_AVAILABLE):
        return 0, 0
    if not (1 <= max_verts <= 256) or not (1 <= max_prims <= 256):
        return 0, 0
    if index_size not in (2, 4):
        return 0, 0
    if flags & V_COMPACTED:
        idx_bytes = max_prims * 3 * index_size
        limit = am.KMAX_FAST_GROUPS
        if index_size == 2:
            limit = min(limit, 65536 // max_verts)
        exp_groups = min(am.KSCRATCH_CAP // idx_bytes, limit)
    else:
        idx_bytes = max_prims * 12
        exp_groups = am.KSCRATCH_CAP // idx_bytes
    exp_region = ((exp_groups * idx_bytes + 255) // 256) * 256
    while exp_groups > 0 and exp_region > am.KSCRATCH_CAP:
        exp_groups -= 1
        exp_region = ((exp_groups * idx_bytes + 255) // 256) * 256
    return exp_groups, exp_region


def build_bundle(
    cache_root: Path,
    entry: rs.RegistryEntry,
    *,
    fast_flags: int = V_AVAILABLE | V_INDEX_ONLY,
    fallback_flags: int = V_AVAILABLE,
    fast_cs: bytes | None = b"FAST-CS-DXIL-0123456789",
    fast_vs: bytes | None = b"FAST-VS-DXIL-ABCDEFGHIJ",
    fallback_cs: bytes | None = b"FALLBACK-CS-DXIL-0123456789",
    fallback_vs: bytes | None = b"FALLBACK-VS-DXIL-ABCDEFGHIJ",
    meta_overrides: dict | None = None,
    fast_overrides: dict | None = None,
    fallback_overrides: dict | None = None,
    bundle_crc_override: int | None = None,
    write_crc_file: bool = True,
    crc_text_override: str | None = None,
) -> tuple[Path, int]:
    """Crea un bundle sintético válido (salvo overrides) y devuelve (dir, crc)."""
    geo = entry.geometry
    ident = entry.identity
    abi = rs.KCONVERT_ABI_CURRENT
    lh = ident.layout_hash
    fields = {
        "magic": META_MAGIC,
        "version": META_VERSION,
        "header_size": META_HEADER_SIZE,
        "convert_abi": abi,
        "reserved0": 0,
        "layout_hash": lh,
        "mesh_group_id": ident.mesh_group_id,
        "dxil_ms_hash": ident.dxil_ms_hash,
        "dxil_ps_hash": ident.dxil_ps_hash,
        "dxil_as_hash": ident.dxil_as_hash,
        "root_sig_hash": ident.root_sig_hash,
    }
    if meta_overrides:
        fields.update(meta_overrides)
    nt = (geo.numthreads_x, geo.numthreads_y, geo.numthreads_z)
    fopts = {
        "max_verts": geo.shader_max_verts,
        "max_prims": geo.shader_max_prims,
        "numthreads": nt,
        # ABI 11: index_size de SALIDA en scratch. Legacy FAST R32 = 4;
        # R16 (V_INDEX_R16) = 2. El fallback siempre usa 4.
        "index_size": 4,
        "flags": fast_flags,
        "vertex_bytes": 0,
        "draw_args_offset": am.KDRAW_ARGS_OFFSET,
        "trash_offset": am.KTRASH_OFFSET,
    }
    bopts = {
        "max_verts": geo.shader_max_verts,
        "max_prims": geo.shader_max_prims,
        "numthreads": nt,
        "index_size": 4,
        "flags": fallback_flags,
        "vertex_bytes": 24,
        "draw_args_offset": am.KDRAW_ARGS_OFFSET,
        "trash_offset": am.KTRASH_OFFSET,
    }
    if fast_overrides:
        fopts.update(fast_overrides)
    if fallback_overrides:
        bopts.update(fallback_overrides)
    fgroups, fregion = compute_fast_layout(
        fopts["flags"],
        fopts["index_size"],
        fopts["max_verts"],
        fopts["max_prims"],
    )
    fopts.setdefault("max_groups", fgroups)
    fopts.setdefault("idx_region", fregion)
    # El analizador conserva la validez laxa previa para fallback (layout no
    # validado); los fixtures usan 0 salvo override.
    bopts.setdefault("max_groups", 0)
    bopts.setdefault("idx_region", 0)

    payloads = {
        "fast_cs.dxil": fast_cs,
        "fast_vs.dxil": fast_vs,
        "fallback_cs.dxil": fallback_cs,
        "fallback_vs.dxil": fallback_vs,
    }
    fast_meta = pack_variant(
        max_verts=fopts["max_verts"],
        max_prims=fopts["max_prims"],
        numthreads=fopts["numthreads"],
        index_size=fopts["index_size"],
        flags=fopts["flags"],
        cs=fast_cs,
        vs=fast_vs,
        vertex_bytes=fopts["vertex_bytes"],
        max_groups=fopts["max_groups"],
        idx_region=fopts["idx_region"],
        draw_args_offset=fopts["draw_args_offset"],
        trash_offset=fopts["trash_offset"],
    )
    fallback_meta = pack_variant(
        max_verts=bopts["max_verts"],
        max_prims=bopts["max_prims"],
        numthreads=bopts["numthreads"],
        index_size=bopts["index_size"],
        flags=bopts["flags"],
        cs=fallback_cs,
        vs=fallback_vs,
        vertex_bytes=bopts["vertex_bytes"],
        max_groups=bopts["max_groups"],
        idx_region=bopts["idx_region"],
        draw_args_offset=bopts["draw_args_offset"],
        trash_offset=bopts["trash_offset"],
    )
    head = META_PREFIX.pack(
        fields["magic"],
        fields["version"],
        fields["header_size"],
        fields["convert_abi"],
        fields["reserved0"],
        fields["layout_hash"],
        fields["mesh_group_id"],
        fields["dxil_ms_hash"],
        fields["dxil_ps_hash"],
        fields["dxil_as_hash"],
        fields["root_sig_hash"],
    )
    tail = META_TAIL.pack(0, 0, 0, 0)
    meta = bytearray(head + fast_meta + fallback_meta + tail)
    assert len(meta) == META_HEADER_SIZE

    chunks = b"".join(
        payloads[name] for name in ARTIFACT_ORDER if payloads[name] is not None
    )
    calc_crc = zlib.crc32(bytes(meta) + chunks) & 0xFFFFFFFF
    final_crc = calc_crc if bundle_crc_override is None else bundle_crc_override
    meta[192:196] = struct.pack("<I", final_crc)
    meta[196:208] = b"\x00" * 12

    bdir = cache_root / f"v{abi}" / f"{lh:016x}"
    bdir.mkdir(parents=True, exist_ok=True)
    (bdir / "meta.bin").write_bytes(bytes(meta))
    for name, payload in payloads.items():
        if payload is not None and len(payload) > 0:
            (bdir / name).write_bytes(payload)
    if write_crc_file:
        text = (
            crc_text_override
            if crc_text_override is not None
            else f"{final_crc:08x}\n"
        )
        (bdir / "bundle.crc32").write_text(text, encoding="ascii")
    return bdir, final_crc


def prepare_case(td: str) -> tuple[Path, Path, Path, Path, rs.RegistryEntry]:
    """Crea assets mínimos y ejecuta un análisis base SIN --cache-root."""
    root = Path(td)
    assets = root / "assets"
    assets.mkdir(parents=True, exist_ok=True)
    (assets / "tiny.bin").write_bytes(make_mshl())
    logs = root / "missing_capture.jsonl"
    out = root / "out"
    proc = run_analyze(out, assets, logs)
    if proc.returncode != 0:
        raise AssertionError(f"análisis base falló: {proc.stderr}")
    reg = rs.read_registry(out / "mesh_registry.bin")
    if len(reg.entries) != 1:
        raise AssertionError(f"se esperaba 1 entrada base, hay {len(reg.entries)}")
    return root, assets, logs, out, reg.entries[0]


class TestCacheRootValidBundle(unittest.TestCase):
    def test_valid_bundle_enables_fast_path(self):
        with tempfile.TemporaryDirectory() as td:
            root, assets, logs, out_base, base_entry = prepare_case(td)
            # Sin --cache-root: comportamiento fail-safe de siempre.
            self.assertEqual(base_entry.name_artifact.artifact_crc32, 0)
            self.assertEqual(
                rs.effective_decision(base_entry),
                rs.MregClassification.FULL_COMPUTE_FALLBACK,
            )
            self.assertFalse(
                base_entry.classify.flags & rs.MregFlags.INDEX_ONLY_FASTPATH
            )

            cache_root = root / "cache" / "translated"
            bdir, expected_crc = build_bundle(
                cache_root,
                base_entry,
                fast_flags=V_AVAILABLE | V_INDEX_ONLY | V_NAN | V_LOWER16,
                fallback_flags=V_AVAILABLE | V_NAN,
            )
            self.assertNotEqual(expected_crc, 0)
            self.assertEqual(bdir, cache_root / f"v{rs.KCONVERT_ABI_CURRENT}" / f"{base_entry.identity.layout_hash:016x}")

            out = root / "out_cache"
            proc = run_analyze(out, assets, logs, cache_root)
            self.assertEqual(proc.returncode, 0, proc.stderr)

            data = (out / "mesh_registry.bin").read_bytes()
            reg = rs.read_registry_bytes(data)
            self.assertTrue(all(reg.entry_valid))
            self.assertEqual(len(reg.entries), 1)
            ent = reg.entries[0]
            self.assertEqual(ent.identity.layout_hash, base_entry.identity.layout_hash)
            self.assertEqual(ent.name_artifact.artifact_crc32, expected_crc)
            self.assertEqual(
                ent.classify.flags & rs.MregFlags.INDEX_ONLY_FASTPATH,
                rs.MregFlags.INDEX_ONLY_FASTPATH,
            )
            self.assertTrue(ent.classify.flags & rs.MregFlags.NAN_SANITIZED)
            self.assertTrue(ent.classify.flags & rs.MregFlags.NEEDS_LOWER16)
            self.assertEqual(
                rs.effective_decision(ent), rs.MregClassification.STATIC_FAST_PATH
            )
            # FAST + FALLBACK (fallback.vertex_bytes=24): ruta FAST VS mode => 0
            self.assertEqual(ent.geometry.vertex_stride, 0)
            # CRCs recalculados y coherentes con el binario
            self.assertEqual(ent.classify.entry_crc32, rs.crc32_entry_bytes(ent.pack()))
            self.assertEqual(reg.header.crc32, rs.crc32_global(data))
            # lookup O(1) sigue funcionando
            self.assertIsNotNone(reg.lookup(ent.identity.layout_hash))

            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            g = rep["groups"][0]
            self.assertEqual(g["artifact_crc32"], expected_crc)
            self.assertEqual(g["effective_decision"], rs.MregClassification.STATIC_FAST_PATH)
            self.assertTrue(g["flags"] & rs.MregFlags.INDEX_ONLY_FASTPATH)
            self.assertEqual(g["bundle"]["status"], "valid")
            self.assertTrue(g["bundle"]["fast_available"])
            self.assertEqual(g["bundle"]["artifact_crc32"], expected_crc)
            self.assertIsNone(g["artifact_note"])
            self.assertEqual(g["registry_vertex_stride"], 0)
            self.assertEqual(
                g["registry_vertex_stride_source"], "fast_index_only_vs_mode"
            )
            self.assertEqual(g["bundle"]["vertex_stride"], 0)
            self.assertEqual(
                g["bundle"]["vertex_stride_source"], "fast_index_only_vs_mode"
            )
            # El stride de entrada del asset se conserva (24) en el reporte
            self.assertEqual(g["input_vertex_stride"], 24)
            self.assertEqual(g["maxima"]["vertex_stride"], 24)
            self.assertIn("VS mode", g["vertex_stride_note"])
            self.assertEqual(rep["summary"]["bundles_valid"], 1)
            self.assertEqual(rep["summary"]["bundles_missing"], 0)
            self.assertEqual(rep["summary"]["bundles_invalid"], 0)
            self.assertEqual(rep["summary"]["fast_path_entries"], 1)
            self.assertEqual(rep["environment"]["arguments"]["cache_root"], str(cache_root))
            self.assertEqual(rep["warnings"], [])

            # Determinismo con --cache-root
            r1 = (out / "mesh_report.json").read_bytes()
            b1 = data
            proc2 = run_analyze(out, assets, logs, cache_root)
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            self.assertEqual((out / "mesh_report.json").read_bytes(), r1)
            self.assertEqual((out / "mesh_registry.bin").read_bytes(), b1)

            # parse_meta_file / load_bundle son coherentes con el contrato
            meta_raw = (bdir / "meta.bin").read_bytes()
            self.assertEqual(len(meta_raw), 208)
            meta = am.parse_meta_file(meta_raw)
            self.assertEqual(meta.layout_hash, base_entry.identity.layout_hash)
            self.assertEqual(meta.bundle_crc32, expected_crc)
            self.assertEqual(meta.fast.flags & V_AVAILABLE, V_AVAILABLE)
            self.assertEqual(meta.fast.flags & V_INDEX_ONLY, V_INDEX_ONLY)
            meta2, arts, crc2 = am.load_bundle(
                cache_root, base_entry.identity.layout_hash, rs.KCONVERT_ABI_CURRENT
            )
            self.assertEqual(crc2, expected_crc)
            self.assertEqual(meta2.layout_hash, meta.layout_hash)
            self.assertEqual(len(arts), 4)
            for name in ARTIFACT_ORDER:
                self.assertIn(name, arts)

    def test_valid_bundle_without_index_only_does_not_set_fast_flag(self):
        with tempfile.TemporaryDirectory() as td:
            root, assets, logs, _out_base, base_entry = prepare_case(td)
            cache_root = root / "cache"
            # FAST disponible pero sin INDEX_ONLY -> no se marca bit 16.
            _bdir, expected_crc = build_bundle(
                cache_root, base_entry, fast_flags=V_AVAILABLE
            )
            out = root / "out_cache"
            proc = run_analyze(out, assets, logs, cache_root)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            ent = rs.read_registry(out / "mesh_registry.bin").entries[0]
            self.assertEqual(ent.name_artifact.artifact_crc32, expected_crc)
            self.assertFalse(
                ent.classify.flags & rs.MregFlags.INDEX_ONLY_FASTPATH
            )
            # FAST AVAILABLE sin INDEX_ONLY no cuenta como FAST realmente
            # disponible: se aplica el stride empaquetado del FALLBACK.
            self.assertEqual(ent.geometry.vertex_stride, 24)

    def test_valid_fallback_only_bundle_fills_crc_without_index_only(self):
        with tempfile.TemporaryDirectory() as td:
            root, assets, logs, _out_base, base_entry = prepare_case(td)
            cache_root = root / "cache"
            _bdir, expected_crc = build_bundle(
                cache_root,
                base_entry,
                fast_flags=0,
                fast_cs=None,
                fast_vs=None,
                fallback_flags=V_AVAILABLE | V_NAN,
                fallback_overrides={"vertex_bytes": 24},
            )
            out = root / "out_cache"
            proc = run_analyze(out, assets, logs, cache_root)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            ent = rs.read_registry(out / "mesh_registry.bin").entries[0]
            self.assertEqual(ent.name_artifact.artifact_crc32, expected_crc)
            self.assertFalse(
                ent.classify.flags & rs.MregFlags.INDEX_ONLY_FASTPATH
            )
            self.assertTrue(ent.classify.flags & rs.MregFlags.NAN_SANITIZED)
            # FALLBACK-only: stride empaquetado del fallback (24), sin FAST
            self.assertEqual(ent.geometry.vertex_stride, 24)
            self.assertEqual(
                ent.classify.classification, base_entry.classify.classification
            )
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            g = rep["groups"][0]
            self.assertFalse(g["bundle"]["fast_available"])
            self.assertEqual(g["registry_vertex_stride"], 24)
            self.assertEqual(
                g["registry_vertex_stride_source"], "fallback_meta_vertex_bytes"
            )
            self.assertEqual(g["bundle"]["vertex_stride"], 24)
            self.assertEqual(
                g["bundle"]["vertex_stride_source"], "fallback_meta_vertex_bytes"
            )
            self.assertEqual(g["input_vertex_stride"], 24)
            self.assertIn("meta.bin.fallback.vertex_bytes", g["vertex_stride_note"])
            self.assertFalse(
                g["flags"] & rs.MregFlags.INDEX_ONLY_FASTPATH
            )
            self.assertEqual(rep["summary"]["bundles_valid"], 1)

    def test_fallback_only_bundle_on_dynamic_asset_stays_fallback(self):
        """FALLBACK-only con fallback.vertex_bytes != stride de entrada y asset
        no canónico: clasificación conservadora (2) y stride del fallback.
        """
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            assets = root / "assets"
            assets.mkdir(parents=True, exist_ok=True)
            # 3 atributos (máscara 0x7) y stride 32 => no canónico => FALLBACK
            (assets / "wide.bin").write_bytes(
                make_mshl(index_size=4, attribute_mask=0x7, vertex_stride=32)
            )
            logs = root / "missing_capture.jsonl"
            out_base = root / "out_base"
            proc = run_analyze(out_base, assets, logs)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            base_entry = rs.read_registry(out_base / "mesh_registry.bin").entries[0]
            self.assertEqual(base_entry.classify.classification, 2)
            self.assertEqual(base_entry.geometry.vertex_stride, 0)

            cache_root = root / "cache"
            _bdir, expected_crc = build_bundle(
                cache_root,
                base_entry,
                fast_flags=0,
                fast_cs=None,
                fast_vs=None,
                fallback_flags=V_AVAILABLE | V_LOWER16,
                fallback_overrides={"vertex_bytes": 48},
            )
            out = root / "out_cache"
            proc2 = run_analyze(out, assets, logs, cache_root)
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            ent = rs.read_registry(out / "mesh_registry.bin").entries[0]
            self.assertEqual(ent.name_artifact.artifact_crc32, expected_crc)
            self.assertEqual(ent.classify.classification, 2)
            self.assertEqual(ent.geometry.vertex_stride, 48)
            self.assertTrue(ent.classify.flags & rs.MregFlags.NEEDS_LOWER16)
            self.assertFalse(ent.classify.flags & rs.MregFlags.INDEX_ONLY_FASTPATH)
            self.assertEqual(
                rs.effective_decision(ent),
                rs.MregClassification.FULL_COMPUTE_FALLBACK,
            )
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            g = rep["groups"][0]
            self.assertEqual(g["classification"], 2)
            self.assertEqual(g["effective_decision"], 2)
            self.assertEqual(g["registry_vertex_stride"], 48)
            self.assertEqual(
                g["registry_vertex_stride_source"], "fallback_meta_vertex_bytes"
            )
            self.assertEqual(g["input_vertex_stride"], 32)
            self.assertEqual(rep["summary"]["fast_path_entries"], 0)


class TestCacheRootFailSafe(unittest.TestCase):
    def _assert_fallback_result(
        self,
        out: Path,
        expected_status: str,
        *,
        expect_warning_substr: str | None = None,
    ) -> None:
        reg = rs.read_registry(out / "mesh_registry.bin")
        self.assertEqual(len(reg.entries), 1)
        ent = reg.entries[0]
        self.assertEqual(ent.name_artifact.artifact_crc32, 0)
        self.assertFalse(ent.classify.flags & rs.MregFlags.INDEX_ONLY_FASTPATH)
        self.assertEqual(
            rs.effective_decision(ent),
            rs.MregClassification.FULL_COMPUTE_FALLBACK,
        )
        # Bundle inválido/ausente => fail-safe: stride provisional 0
        self.assertEqual(ent.geometry.vertex_stride, 0)
        self.assertEqual(ent.classify.entry_crc32, rs.crc32_entry_bytes(ent.pack()))
        rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
        g = rep["groups"][0]
        self.assertEqual(g["artifact_crc32"], 0)
        self.assertEqual(
            g["effective_decision"], rs.MregClassification.FULL_COMPUTE_FALLBACK
        )
        self.assertEqual(g["registry_vertex_stride"], 0)
        self.assertEqual(g["registry_vertex_stride_source"], "provisional_zero")
        self.assertEqual(g["bundle"]["status"], expected_status)
        self.assertEqual(g["bundle"]["vertex_stride"], 0)
        self.assertEqual(g["bundle"]["vertex_stride_source"], "provisional_zero")
        self.assertTrue(rep["warnings"])
        if expect_warning_substr:
            self.assertTrue(
                any(expect_warning_substr in w for w in rep["warnings"]),
                rep["warnings"],
            )

    def test_missing_bundle_and_missing_cache_root(self):
        with tempfile.TemporaryDirectory() as td:
            root, assets, logs, _out_base, _base = prepare_case(td)
            # cache_root inexistente / vacío => missing
            out = root / "out_missing"
            proc = run_analyze(out, assets, logs, root / "does_not_exist")
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self._assert_fallback_result(
                out, "missing", expect_warning_substr="ausente"
            )
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            self.assertEqual(rep["summary"]["bundles_missing"], 1)
            self.assertEqual(rep["summary"]["fast_path_entries"], 0)

    def test_corrupt_and_mismatched_bundles_fail_safe(self):
        cases = [
            "bad_magic",
            "bad_version",
            "bad_header_size",
            "tampered_artifact",
            "truncated_artifact",
            "missing_artifact",
            "bad_meta_bundle_crc",
            "zero_bundle_crc",
            "bad_bundle_crc_file",
            "missing_bundle_crc_file",
            "bad_bundle_crc_format",
            "wrong_layout_hash_meta",
            "wrong_ms_hash",
            "wrong_root_sig_hash",
            "wrong_mesh_group_id",
            "wrong_max_verts",
            "wrong_max_prims",
            "wrong_numthreads",
            "wrong_index_size",
            "fast_vertex_bytes_nonzero",
        ]
        for case in cases:
            with self.subTest(case=case), tempfile.TemporaryDirectory() as td:
                root, assets, logs, _out_base, base_entry = prepare_case(td)
                cache_root = root / "cache"
                ident = base_entry.identity
                geo = base_entry.geometry
                nt = (geo.numthreads_x, geo.numthreads_y, geo.numthreads_z)
                if case == "wrong_layout_hash_meta":
                    bdir, _crc = build_bundle(
                        cache_root,
                        base_entry,
                        meta_overrides={"layout_hash": ident.layout_hash ^ 0x1},
                    )
                    bdir = cache_root / f"v{rs.KCONVERT_ABI_CURRENT}" / f"{ident.layout_hash:016x}"
                elif case == "wrong_ms_hash":
                    build_bundle(
                        cache_root,
                        base_entry,
                        meta_overrides={"dxil_ms_hash": ident.dxil_ms_hash ^ 0x1},
                    )
                elif case == "wrong_root_sig_hash":
                    build_bundle(
                        cache_root,
                        base_entry,
                        meta_overrides={"root_sig_hash": ident.root_sig_hash ^ 0x1},
                    )
                elif case == "wrong_mesh_group_id":
                    build_bundle(
                        cache_root,
                        base_entry,
                        meta_overrides={"mesh_group_id": ident.mesh_group_id ^ 0x1},
                    )
                elif case == "wrong_max_verts":
                    build_bundle(
                        cache_root,
                        base_entry,
                        fast_overrides={"max_verts": max(1, geo.shader_max_verts - 1)},
                    )
                elif case == "wrong_max_prims":
                    build_bundle(
                        cache_root,
                        base_entry,
                        fast_overrides={"max_prims": max(1, geo.shader_max_prims - 1)},
                    )
                elif case == "wrong_numthreads":
                    build_bundle(
                        cache_root,
                        base_entry,
                        fast_overrides={
                            "numthreads": (nt[0] * 2, nt[1], nt[2])
                        },
                    )
                elif case == "wrong_index_size":
                    other_idx = 2 if geo.index_size != 2 else 4
                    build_bundle(
                        cache_root,
                        base_entry,
                        fast_overrides={"index_size": other_idx},
                    )
                elif case == "fast_vertex_bytes_nonzero":
                    build_bundle(
                        cache_root,
                        base_entry,
                        fast_overrides={"vertex_bytes": 24},
                    )
                elif case == "bad_meta_bundle_crc":
                    build_bundle(cache_root, base_entry)
                    bdir = cache_root / f"v{rs.KCONVERT_ABI_CURRENT}" / f"{ident.layout_hash:016x}"
                    raw = bytearray((bdir / "meta.bin").read_bytes())
                    raw[192] ^= 0xFF
                    (bdir / "meta.bin").write_bytes(bytes(raw))
                elif case == "zero_bundle_crc":
                    build_bundle(
                        cache_root,
                        base_entry,
                        bundle_crc_override=0,
                    )
                elif case == "bad_bundle_crc_file":
                    build_bundle(
                        cache_root,
                        base_entry,
                        crc_text_override="00000000\n",
                    )
                elif case == "missing_bundle_crc_file":
                    build_bundle(cache_root, base_entry, write_crc_file=False)
                elif case == "bad_bundle_crc_format":
                    build_bundle(
                        cache_root, base_entry, crc_text_override="zzzzzzzz\n"
                    )
                else:
                    bdir, _crc = build_bundle(cache_root, base_entry)
                    bdir = cache_root / f"v{rs.KCONVERT_ABI_CURRENT}" / f"{ident.layout_hash:016x}"
                    if case == "bad_magic":
                        raw = bytearray((bdir / "meta.bin").read_bytes())
                        raw[0:4] = struct.pack("<I", 0x12345678)
                        (bdir / "meta.bin").write_bytes(bytes(raw))
                    elif case == "bad_version":
                        raw = bytearray((bdir / "meta.bin").read_bytes())
                        raw[4:6] = struct.pack("<H", 2)
                        (bdir / "meta.bin").write_bytes(bytes(raw))
                    elif case == "bad_header_size":
                        raw = bytearray((bdir / "meta.bin").read_bytes())
                        raw[6:8] = struct.pack("<H", 207)
                        (bdir / "meta.bin").write_bytes(bytes(raw))
                    elif case == "tampered_artifact":
                        p = bdir / "fast_cs.dxil"
                        data = bytearray(p.read_bytes())
                        data[0] ^= 0x01
                        p.write_bytes(bytes(data))
                    elif case == "truncated_artifact":
                        p = bdir / "fast_vs.dxil"
                        p.write_bytes(p.read_bytes()[:-1])
                    elif case == "missing_artifact":
                        (bdir / "fallback_cs.dxil").unlink()
                    else:  # pragma: no cover
                        raise AssertionError(case)
                out = root / "out_cache"
                proc = run_analyze(out, assets, logs, cache_root)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self._assert_fallback_result(out, "invalid")


class TestNanFreeFastVariant(unittest.TestCase):
    """Hito 5A Fase 2: bit NAN_FREE_FAST (1<<6) en meta.bin VariantMeta.flags."""

    def test_valid_nan_free_fast_bundle_loads_and_applies(self):
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out_base, base_entry = prepare_case(td)
            cache_root = root / "cache"
            bdir, expected_crc = build_bundle(
                cache_root,
                base_entry,
                fast_flags=V_AVAILABLE | V_INDEX_ONLY | V_NAN_FREE_FAST,
                fallback_flags=V_AVAILABLE | V_NAN,
            )
            self.assertNotEqual(expected_crc, 0)
            self.assertEqual(
                bdir,
                cache_root / f"v{rs.KCONVERT_ABI_CURRENT}" / f"{base_entry.identity.layout_hash:016x}",
            )

            meta, artifacts, crc = am.load_bundle(
                cache_root,
                base_entry.identity.layout_hash,
                rs.KCONVERT_ABI_CURRENT,
            )
            self.assertEqual(crc, expected_crc)
            self.assertEqual(meta.fast.flags & V_NAN_FREE_FAST, V_NAN_FREE_FAST)
            self.assertFalse(meta.fast.flags & V_NAN)
            self.assertTrue(meta.fallback.flags & V_NAN)
            self.assertFalse(meta.fallback.flags & V_NAN_FREE_FAST)
            self.assertEqual(set(artifacts), set(ARTIFACT_ORDER))

            res = am.apply_bundle_to_entry(base_entry, cache_root)
            self.assertTrue(res.ok, res.error)
            self.assertEqual(res.status, "valid")
            self.assertIsNone(res.error)
            self.assertEqual(res.artifact_crc32, expected_crc)
            self.assertTrue(res.fast_available)
            self.assertEqual(res.vertex_stride, 0)
            self.assertEqual(res.vertex_stride_source, "fast_index_only_vs_mode")

            ent = base_entry
            self.assertEqual(ent.name_artifact.artifact_crc32, expected_crc)
            self.assertEqual(
                ent.classify.flags & rs.MregFlags.INDEX_ONLY_FASTPATH,
                rs.MregFlags.INDEX_ONLY_FASTPATH,
            )
            # El fallback lleva V_NAN => se propaga NAN_SANITIZED.
            self.assertTrue(ent.classify.flags & rs.MregFlags.NAN_SANITIZED)
            self.assertFalse(ent.classify.flags & rs.MregFlags.NEEDS_LOWER16)
            self.assertEqual(ent.geometry.vertex_stride, 0)
            # apply_bundle_to_entry invalida entry_crc32; se recalcula al
            # serializar el registro.
            self.assertEqual(ent.classify.entry_crc32, 0)

    def test_invalid_nan_free_fast_flag_combinations_raise_bundle_error(self):
        cases = [
            (
                "nan_free_in_fallback",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fallback_flags": V_AVAILABLE
                    | V_INDEX_ONLY
                    | V_NAN_FREE_FAST,
                },
            ),
            (
                "nan_free_with_nan_sanitized_in_fast",
                {
                    "fast_flags": V_AVAILABLE
                    | V_INDEX_ONLY
                    | V_NAN
                    | V_NAN_FREE_FAST,
                },
            ),
            (
                "nan_free_without_available_nor_index_only",
                {"fast_flags": V_NAN_FREE_FAST},
            ),
            (
                "nan_free_without_index_only",
                {"fast_flags": V_AVAILABLE | V_NAN_FREE_FAST},
            ),
            (
                "nan_free_without_available",
                {"fast_flags": V_INDEX_ONLY | V_NAN_FREE_FAST},
            ),
            (
                "packed_attr_bit9_in_fast",
                {"fast_flags": V_AVAILABLE | V_INDEX_ONLY | V_PACKED_ATTR},
            ),
            (
                "reserved_bit10_in_fast",
                {"fast_flags": V_AVAILABLE | V_INDEX_ONLY | V_RESERVED_BIT10},
            ),
            (
                "reserved_bit10_in_fallback",
                {"fallback_flags": V_AVAILABLE | V_RESERVED_BIT10},
            ),
        ]
        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out_base, base_entry = prepare_case(td)
            cache_root = root / "cache"
            lh = base_entry.identity.layout_hash
            for name, kwargs in cases:
                with self.subTest(case=name):
                    build_bundle(cache_root, base_entry, **kwargs)
                    with self.assertRaises(am.BundleError):
                        am.load_bundle(cache_root, lh, rs.KCONVERT_ABI_CURRENT)
                    # Fail-safe: no debe mutar la entrada ni marcar fast path.
                    res = am.apply_bundle_to_entry(base_entry, cache_root)
                    self.assertFalse(res.ok)
                    self.assertEqual(res.status, "invalid")
                    self.assertEqual(res.artifact_crc32, 0)
                    self.assertEqual(base_entry.name_artifact.artifact_crc32, 0)
                    self.assertFalse(
                        base_entry.classify.flags
                        & rs.MregFlags.INDEX_ONLY_FASTPATH
                    )


class TestHito5BFlagsAbi11(unittest.TestCase):
    """Hito 5B ABI 11: INDEX_R16 (bit 7), COMPACTED (bit 8) e index_size de
    salida en scratch (fallback=4; fast=2 sii INDEX_R16, 4 legacy)."""

    def test_valid_r16_and_compacted_bundles(self):
        cases = [
            (
                "fast_r32_legacy",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fast_overrides": {"index_size": 4},
                },
            ),
            (
                "fast_compacted_r32",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY | V_COMPACTED,
                    "fast_overrides": {"index_size": 4},
                },
            ),
            (
                "fast_compacted_r16",
                {
                    "fast_flags": V_AVAILABLE
                    | V_INDEX_ONLY
                    | V_INDEX_R16
                    | V_COMPACTED,
                    "fast_overrides": {"index_size": 2, "max_verts": 64},
                },
            ),
        ]
        expected_layout = {
            "fast_r32_legacy": (177536, 268434432),
            "fast_compacted_r32": (3264, 4935168),
            "fast_compacted_r16": (1024, 774144),
        }
        for name, kwargs in cases:
            with self.subTest(case=name), tempfile.TemporaryDirectory() as td:
                root, _assets, _logs, _out_base, base_entry = prepare_case(td)
                cache_root = root / "cache"
                lh = base_entry.identity.layout_hash
                _bdir, expected_crc = build_bundle(cache_root, base_entry, **kwargs)
                meta, _arts, crc = am.load_bundle(
                    cache_root, lh, rs.KCONVERT_ABI_CURRENT
                )
                self.assertEqual(crc, expected_crc)
                self.assertEqual(meta.fast.index_size, kwargs["fast_overrides"]["index_size"])
                self.assertEqual(meta.fallback.index_size, 4)
                self.assertEqual(
                    (meta.fast.max_groups, meta.fast.idx_region),
                    expected_layout[name],
                )
                self.assertEqual(meta.fast.draw_args_offset, am.KDRAW_ARGS_OFFSET)
                self.assertEqual(meta.fast.trash_offset, am.KTRASH_OFFSET)
                self.assertEqual(meta.fallback.draw_args_offset, am.KDRAW_ARGS_OFFSET)
                self.assertEqual(meta.fallback.trash_offset, am.KTRASH_OFFSET)
                res = am.apply_bundle_to_entry(base_entry, cache_root)
                self.assertTrue(res.ok, res.error)
                self.assertEqual(res.status, "valid")
                self.assertEqual(res.artifact_crc32, expected_crc)
                # MregGeometry.index_size sigue siendo el de ENTRADA del asset
                self.assertEqual(base_entry.geometry.index_size, 4)
                self.assertEqual(
                    base_entry.classify.flags & rs.MregFlags.INDEX_ONLY_FASTPATH,
                    rs.MregFlags.INDEX_ONLY_FASTPATH,
                )
                self.assertEqual(
                    rs.effective_decision(base_entry),
                    rs.MregClassification.STATIC_FAST_PATH,
                )

    def test_invalid_abi11_flags_and_index_size(self):
        cases = [
            (
                "index_r16_in_fallback",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fallback_flags": V_AVAILABLE | V_INDEX_R16,
                },
            ),
            (
                "compacted_in_fallback",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fallback_flags": V_AVAILABLE | V_COMPACTED,
                },
            ),
            (
                "index_r16_without_available",
                {"fast_flags": V_INDEX_R16},
            ),
            (
                "index_r16_without_index_only",
                {"fast_flags": V_AVAILABLE | V_INDEX_R16},
            ),
            (
                "compacted_without_available",
                {"fast_flags": V_COMPACTED},
            ),
            (
                "compacted_without_index_only",
                {"fast_flags": V_AVAILABLE | V_COMPACTED},
            ),
            (
                "index_r16_with_index_size_4",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY | V_INDEX_R16,
                    "fast_overrides": {"index_size": 4},
                },
            ),
            (
                "index_size_2_without_index_r16",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fast_overrides": {"index_size": 2},
                },
            ),
            (
                "fast_index_size_1",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fast_overrides": {"index_size": 1},
                },
            ),
            (
                "fallback_index_size_2",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fallback_overrides": {"index_size": 2},
                },
            ),
            (
                "compacted_max_groups_too_large",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY | V_COMPACTED,
                    "fast_overrides": {"max_groups": 3265},
                },
            ),
            (
                "compacted_max_groups_zero",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY | V_COMPACTED,
                    "fast_overrides": {"max_groups": 0},
                },
            ),
            (
                "compacted_max_verts_zero",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY | V_COMPACTED,
                    "fast_overrides": {"max_groups": 3264, "max_verts": 0},
                },
            ),
            (
                "compacted_max_verts_too_large",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY | V_COMPACTED,
                    "fast_overrides": {"max_groups": 3264, "max_verts": 257},
                },
            ),
            (
                "compacted_max_prims_zero",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY | V_COMPACTED,
                    "fast_overrides": {"max_groups": 3264, "max_prims": 0},
                },
            ),
            (
                "compacted_max_prims_too_large",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY | V_COMPACTED,
                    "fast_overrides": {"max_groups": 3264, "max_prims": 257},
                },
            ),
            (
                "compacted_r16_max_groups_1025",
                {
                    "fast_flags": V_AVAILABLE
                    | V_INDEX_ONLY
                    | V_INDEX_R16
                    | V_COMPACTED,
                    "fast_overrides": {
                        "index_size": 2,
                        "max_verts": 64,
                        "max_groups": 1025,
                    },
                },
            ),
            (
                "compacted_r16_idx_region_wrong",
                {
                    "fast_flags": V_AVAILABLE
                    | V_INDEX_ONLY
                    | V_INDEX_R16
                    | V_COMPACTED,
                    "fast_overrides": {
                        "index_size": 2,
                        "max_verts": 64,
                        "idx_region": 774144 + 256,
                    },
                },
            ),
            (
                "compacted_r16_max_verts_zero",
                {
                    "fast_flags": V_AVAILABLE
                    | V_INDEX_ONLY
                    | V_INDEX_R16
                    | V_COMPACTED,
                    "fast_overrides": {"index_size": 2, "max_verts": 0},
                },
            ),
            (
                "compacted_r16_max_verts_too_large",
                {
                    "fast_flags": V_AVAILABLE
                    | V_INDEX_ONLY
                    | V_INDEX_R16
                    | V_COMPACTED,
                    "fast_overrides": {"index_size": 2, "max_verts": 257},
                },
            ),
            (
                "legacy_idx_region_incoherent",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fast_overrides": {"idx_region": 268434432 + 256},
                },
            ),
            (
                "legacy_max_groups_incoherent",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fast_overrides": {"max_groups": 177537},
                },
            ),
            (
                "draw_args_offset_wrong",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fast_overrides": {"draw_args_offset": 0},
                },
            ),
            (
                "trash_offset_wrong",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fast_overrides": {"trash_offset": am.KTRASH_OFFSET + 4},
                },
            ),
            (
                "fallback_draw_args_offset_wrong",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fallback_overrides": {"draw_args_offset": 0},
                },
            ),
            (
                "fallback_trash_offset_wrong",
                {
                    "fast_flags": V_AVAILABLE | V_INDEX_ONLY,
                    "fallback_overrides": {"trash_offset": 0},
                },
            ),
        ]
        for name, kwargs in cases:
            with self.subTest(case=name), tempfile.TemporaryDirectory() as td:
                root, _assets, _logs, _out_base, base_entry = prepare_case(td)
                cache_root = root / "cache"
                lh = base_entry.identity.layout_hash
                build_bundle(cache_root, base_entry, **kwargs)
                with self.assertRaises(am.BundleError):
                    am.load_bundle(cache_root, lh, rs.KCONVERT_ABI_CURRENT)
                res = am.apply_bundle_to_entry(base_entry, cache_root)
                self.assertFalse(res.ok)
                self.assertEqual(res.status, "invalid")
                self.assertEqual(res.artifact_crc32, 0)
                self.assertEqual(base_entry.name_artifact.artifact_crc32, 0)

    def test_unavailable_fast_index_size_matches_rust_validation(self):
        """Paridad con validate_variant_basic: FAST no disponible admite
        index_size en {0,2,4} (el warmer Rust emite 0) y rechaza otros."""
        for index_size in (0, 2, 4):
            with self.subTest(index_size=index_size), tempfile.TemporaryDirectory() as td:
                root, _assets, _logs, _out_base, base_entry = prepare_case(td)
                cache_root = root / "cache"
                lh = base_entry.identity.layout_hash
                build_bundle(
                    cache_root,
                    base_entry,
                    fast_flags=0,
                    fast_cs=None,
                    fast_vs=None,
                    fast_overrides={"index_size": index_size},
                    fallback_flags=V_AVAILABLE | V_NAN,
                )
                meta, arts, _crc = am.load_bundle(
                    cache_root, lh, rs.KCONVERT_ABI_CURRENT
                )
                self.assertEqual(meta.fast.flags, 0)
                self.assertEqual(meta.fast.index_size, index_size)
                self.assertEqual(set(arts), {"fallback_cs.dxil", "fallback_vs.dxil"})

        with tempfile.TemporaryDirectory() as td:
            root, _assets, _logs, _out_base, base_entry = prepare_case(td)
            cache_root = root / "cache"
            lh = base_entry.identity.layout_hash
            build_bundle(
                cache_root,
                base_entry,
                fast_flags=0,
                fast_cs=None,
                fast_vs=None,
                fast_overrides={"index_size": 1},
                fallback_flags=V_AVAILABLE | V_NAN,
            )
            with self.assertRaises(am.BundleError):
                am.load_bundle(cache_root, lh, rs.KCONVERT_ABI_CURRENT)


if __name__ == "__main__":
    unittest.main()
