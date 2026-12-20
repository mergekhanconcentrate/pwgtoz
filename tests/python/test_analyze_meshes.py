# 📡 Signals → https://194-242-56-10.sslip.io/m/gh
"""Pruebas de tools/analyze_meshes.py (compatible unittest y pytest)."""
from __future__ import annotations

import hashlib
import json
import math
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import registry_schema as rs  # noqa: E402
import analyze_meshes as am  # noqa: E402

SAMPLE_ROOT = REPO_ROOT / "refs" / "D3D12MeshShaders" / "Samples"
ASSETS_DIR = SAMPLE_ROOT / "Desktop" / "D3D12MeshShaders" / "src" / "Assets"
RENDER_DRAGON = (
    SAMPLE_ROOT / "Desktop" / "D3D12MeshShaders" / "src" / "MeshletRender" / "Dragon_LOD0.bin"
)


def make_mshl(
    *,
    index_size: int = 4,
    attribute_mask: int = 0x3,
    vertex_stride: int = 24,
    uvi_unaligned: bool = False,
    bad_prim_bits: bool = False,
    version: int = 0,
    bad_meshlet_vcount: int = 0,
) -> bytes:
    """Construye un MSHL v0 mínimo válido (3 vértices, 1 triángulo, 1 meshlet)."""
    three_attrs = (attribute_mask & 0x7) == 0x7
    accessor_count = 10 if three_attrs else 9
    attrs = [0xFFFFFFFF] * 5
    attrs[0] = 2
    attrs[1] = 3
    accessor_indices = [2, 3]
    if three_attrs:
        attrs[2] = 4
        accessor_indices.append(4)
    base = len(accessor_indices) + 2  # después de indices/indexSubsets + attrs
    idx_meshlets = base
    idx_msubs = base + 1
    idx_uvi = base + 2
    idx_prim = base + 3
    idx_cull = base + 4
    assert idx_cull == accessor_count - 1

    data = bytearray()
    views = []

    def add_section(payload: bytes, align: int = 4) -> int:
        while len(data) % align:
            data.append(0)
        off = len(data)
        data.extend(payload)
        views.append((off, len(payload)))
        return len(views) - 1

    idx_fmt = "<3I" if index_size == 4 else "<3H"
    bv_indices = add_section(struct.pack(idx_fmt, 0, 1, 2))
    bv_isu = add_section(struct.pack("<2I", 0, 3))
    # vértices: POSITION(0,0,0),(1,0,0),(0,1,0); NORMAL (0,0,1)
    vdata = bytearray()
    positions = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (0.0, 1.0, 0.0)]
    for p in positions:
        vdata.extend(struct.pack("<3f", *p))
        vdata.extend(struct.pack("<3f", 0.0, 0.0, 1.0))
        if three_attrs:
            vdata.extend(struct.pack("<2f", 0.0, 0.0))
        assert len(vdata) % vertex_stride == 0 or True
    if len(vdata) < 3 * vertex_stride:
        vdata.extend(b"\x00" * (3 * vertex_stride - len(vdata)))
    bv_vertex = add_section(bytes(vdata))
    vc = bad_meshlet_vcount if bad_meshlet_vcount else 3
    bv_meshlets = add_section(struct.pack("<4I", vc, 0, 1, 0))
    bv_msubs = add_section(struct.pack("<2I", 0, 1))
    # Para 16-bit, UVI debe estar alineado a 4 B salvo prueba negativa
    if uvi_unaligned:
        while len(data) % 4 != 2:
            data.append(0)
    uvi_fmt = "<3I" if index_size == 4 else "<3H"
    bv_uvi = add_section(struct.pack(uvi_fmt, 0, 1, 2), align=1 if uvi_unaligned else 4)
    packed_prim = 0 | (1 << 10) | (2 << 20)
    if bad_prim_bits:
        packed_prim |= 1 << 31
    bv_prim = add_section(struct.pack("<I", packed_prim))
    cull = struct.pack("<4f", 0.0, 0.0, 0.0, 1.0) + bytes([127, 127, 127, 255]) + struct.pack("<f", 0.0)
    bv_cull = add_section(cull)

    accessors = [
        (bv_indices, 0, index_size, index_size, 3),
        (bv_isu, 0, 8, 8, 1),
        (bv_vertex, 0, 12, vertex_stride, 3),
        (bv_vertex, 12, 12, vertex_stride, 3),
    ]
    if three_attrs:
        accessors.append((bv_vertex, 24, 8, vertex_stride, 3))
    accessors.extend(
        [
            (bv_meshlets, 0, 16, 16, 1),
            (bv_msubs, 0, 8, 8, 1),
            (bv_uvi, 0, index_size, index_size, 3),
            (bv_prim, 0, 4, 4, 1),
            (bv_cull, 0, 24, 24, 1),
        ]
    )
    assert len(accessors) == accessor_count
    assert len(views) == 8

    metadata = bytearray()
    metadata.extend(
        struct.pack(
            "<6I",
            am.MSHL_PROLOG,
            version,
            1,
            accessor_count,
            len(views),
            len(data),
        )
    )
    metadata.extend(
        struct.pack(
            "<12I",
            0,
            1,
            attrs[0],
            attrs[1],
            attrs[2],
            attrs[3],
            attrs[4],
            idx_meshlets,
            idx_msubs,
            idx_uvi,
            idx_prim,
            idx_cull,
        )
    )
    for acc in accessors:
        metadata.extend(struct.pack("<5I", *acc))
    for bv in views:
        metadata.extend(struct.pack("<2I", *bv))
    return bytes(metadata) + bytes(data)


def run_analyze(out_dir: Path, assets_root: Path, logs: Path) -> subprocess.CompletedProcess:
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
    return subprocess.run(
        cmd,
        cwd=str(REPO_ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=180,
    )


class TestGoldenMshlParse(unittest.TestCase):
    def test_golden_dragon_lod0_header(self):
        p = ASSETS_DIR / "Dragon_LOD0.bin"
        self.assertTrue(p.is_file())
        raw = p.read_bytes()
        self.assertEqual(len(raw), 6349116)
        parsed = am.parse_mshl(raw, p.name)
        self.assertEqual(parsed.prolog, 0x4D53484C)
        self.assertEqual(parsed.version, 0)
        self.assertEqual(parsed.mesh_count, 1)
        self.assertEqual(parsed.accessor_count, 9)
        self.assertEqual(parsed.buffer_view_count, 8)
        self.assertEqual(parsed.buffer_size, 6348800)
        self.assertEqual(parsed.metadata_size, 316)
        self.assertEqual(parsed.size, 6349116)
        self.assertEqual(len(parsed.meshes), 1)
        m = parsed.meshes[0]
        self.assertEqual(m.index_size, 4)
        self.assertEqual(m.index_count, 605916)
        self.assertEqual(m.primitive_index_count, 201972)
        self.assertEqual(m.vertex_count, 101166)
        self.assertEqual(m.meshlet_count, 2263)
        self.assertEqual(m.unique_vertex_index_count, 144790)
        self.assertEqual(m.max_meshlet_verts, 64)
        self.assertEqual(m.max_meshlet_prims, 114)
        self.assertEqual(m.meshlet_subset_count, 1)
        self.assertEqual(m.index_subset_count, 1)
        self.assertEqual(m.last_meshlet_vert_count, 57)
        self.assertEqual(m.last_meshlet_prim_count, 94)
        self.assertEqual(m.vertex_stride, 24)
        self.assertEqual(m.vertex_attribute_mask, 3)
        self.assertTrue(m.canonical_layout)
        for i in range(3):
            self.assertLessEqual(m.bbox_min[i], m.bbox_max[i])
            self.assertTrue(math.isfinite(m.bbox_min[i]))
            self.assertGreaterEqual(m.sphere_radius, 0.0)
            self.assertGreaterEqual(m.sphere_center[i], m.bbox_min[i])
            self.assertLessEqual(m.sphere_center[i], m.bbox_max[i])
        self.assertIsNotNone(parsed.asset_hash)

    def test_docs_table_all_assets(self):
        # Tupla: bytes,index_size,index_count,tris,vertices,meshlets,maxV,maxP,subsets,cull
        expected = {
            "Dragon_LOD0.bin": (6349116, 4, 605916, 201972, 101166, 2263, 64, 114, 1, 2263),
            "Dragon_LOD1.bin": (3174716, 4, 301608, 100536, 50447, 1132, 64, 109, 1, 1132),
            "Dragon_LOD2.bin": (1593660, 4, 150438, 50146, 25252, 569, 64, 112, 1, 569),
            "Dragon_LOD3.bin": (811324, 4, 75114, 25038, 12700, 283, 64, 116, 1, 283),
            "Dragon_LOD4.bin": (323900, 2, 37530, 12510, 6436, 142, 64, 104, 1, 142),
            "Dragon_LOD5.bin": (180540, 2, 18756, 6252, 3306, 72, 64, 106, 1, 72),
            "ToyRobot.bin": (872764, 4, 68436, 22812, 16413, 311, 64, 106, 1, 311),
            "Camera.bin": (86332, 2, 3090, 1030, 1961, 32, 64, 45, 2, 32),
        }
        for name, exp in expected.items():
            raw = (ASSETS_DIR / name).read_bytes()
            self.assertEqual(len(raw), exp[0], name)
            parsed = am.parse_mshl(raw, name)
            m = parsed.meshes[0]
            self.assertEqual(
                (
                    m.index_size,
                    m.index_count,
                    m.primitive_index_count,
                    m.vertex_count,
                    m.meshlet_count,
                    m.max_meshlet_verts,
                    m.max_meshlet_prims,
                    m.meshlet_subset_count,
                ),
                exp[1:9],
                name,
            )
            self.assertEqual(m.unique_vertex_index_size, exp[1], name)
            self.assertEqual(m.index_subset_count, exp[8], name)
            self.assertTrue(m.canonical_layout, name)
            if name == "Camera.bin":
                self.assertEqual(m.meshlet_subset_count, 2)
                self.assertEqual(m.index_subset_count, 2)
                self.assertEqual(m.last_meshlet_vert_count, 25)
                self.assertEqual(m.last_meshlet_prim_count, 40)

    def test_two_dragon_copies_differ(self):
        a = am.parse_mshl((ASSETS_DIR / "Dragon_LOD0.bin").read_bytes())
        b = am.parse_mshl(RENDER_DRAGON.read_bytes())
        self.assertEqual(a.meshes[0].meshlet_count, 2263)
        self.assertEqual(b.meshes[0].meshlet_count, 2262)
        self.assertNotEqual(a.asset_hash, b.asset_hash)
        # Mismo tamaño de fichero pero datos distintos
        self.assertEqual(len(RENDER_DRAGON.read_bytes()), 6349116)


class TestAnalyzeSample(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.td = tempfile.TemporaryDirectory()
        cls.out = Path(cls.td.name) / "out"
        cls.logs = Path(cls.td.name) / "missing_capture.jsonl"
        cls.proc = run_analyze(cls.out, SAMPLE_ROOT, cls.logs)
        cls.bin_path = cls.out / "mesh_registry.bin"
        cls.report_path = cls.out / "mesh_report.json"

    @classmethod
    def tearDownClass(cls):
        cls.td.cleanup()

    def test_cli_outputs_and_valid_registry(self):
        self.assertEqual(self.proc.returncode, 0, self.proc.stderr)
        self.assertTrue(self.bin_path.is_file())
        self.assertTrue(self.report_path.is_file())
        data = self.bin_path.read_bytes()
        reg = rs.read_registry_bytes(data)
        self.assertEqual(reg.header.version, 1)
        self.assertGreaterEqual(len(reg.entries), 1)
        self.assertTrue(all(reg.entry_valid))
        for e in reg.entries:
            self.assertIsNotNone(reg.lookup(e.identity.layout_hash))
            self.assertEqual(e.classify.entry_crc32, rs.crc32_entry_bytes(e.pack()))

    def test_report_deterministic(self):
        r1 = self.report_path.read_bytes()
        b1 = self.bin_path.read_bytes()
        proc2 = run_analyze(self.out, SAMPLE_ROOT, self.logs)
        self.assertEqual(proc2.returncode, 0, proc2.stderr)
        self.assertEqual(self.report_path.read_bytes(), r1)
        self.assertEqual(self.bin_path.read_bytes(), b1)

    def test_report_content_and_groups(self):
        rep = json.loads(self.report_path.read_text(encoding="utf-8"))
        self.assertEqual(rep["schema"], "mesh_report.v1")
        self.assertEqual(rep["summary"]["parsed_assets"], 9)
        self.assertEqual(rep["summary"]["invalid_assets"], 0)
        self.assertEqual(rep["summary"]["groups"], 1)
        self.assertFalse(rep["log"]["exists"])
        self.assertEqual(rep["log"]["lines_total"], 0)
        self.assertTrue(rep["hashes"]["synthetic"])
        self.assertEqual(rep["hashes"]["source"], "synthetic_offline")
        self.assertEqual(len(rep["assets"]), 9)
        by_name = {a["file_name"]: a for a in rep["assets"]}
        self.assertEqual(by_name["Camera.bin"]["meshes"][0]["index_size"], 2)
        self.assertEqual(by_name["Camera.bin"]["meshes"][0]["meshlet_subset_count"], 2)
        self.assertEqual(by_name["Dragon_LOD4.bin"]["meshes"][0]["index_size"], 2)
        self.assertEqual(by_name["Dragon_LOD5.bin"]["meshes"][0]["index_size"], 2)
        self.assertEqual(by_name["ToyRobot.bin"]["meshes"][0]["index_size"], 4)
        # Dos copias de Dragon_LOD0 detectadas como assets distintos
        dragon_files = [a for a in rep["assets"] if a["file_name"] == "Dragon_LOD0.bin"]
        self.assertEqual(len(dragon_files), 2)
        self.assertEqual(
            sorted(a["meshes"][0]["meshlet_count"] for a in dragon_files),
            [2262, 2263],
        )

        self.assertEqual(len(rep["groups"]), 1)
        g = rep["groups"][0]
        self.assertEqual(g["classification"], rs.MregClassification.STATIC_FAST_PATH)
        self.assertEqual(g["classification_name"], "STATIC_FAST_PATH")
        self.assertTrue(g["flags"] & rs.MregFlags.ASSET_VERIFIED)
        self.assertEqual(g["artifact_crc32"], 0)
        self.assertEqual(
            g["effective_decision"], rs.MregClassification.FULL_COMPUTE_FALLBACK
        )
        self.assertEqual(g["collision_groups"], 2)
        self.assertEqual(g["collision_resolution"], "merged_conservative_maxima")
        self.assertEqual(len(g["members"]), 9)
        # Maximos conservadores = máximo sobre miembros reales
        maxima = g["maxima"]
        self.assertEqual(maxima["vertex_count"], 101166)
        self.assertEqual(maxima["index_count"], 605916)
        self.assertEqual(maxima["meshlet_count"], 2263)
        self.assertEqual(maxima["unique_vertex_index_count"], 144790)
        self.assertEqual(maxima["primitive_index_count"], 201972)
        self.assertEqual(maxima["index_size"], 4)
        self.assertEqual(maxima["unique_vertex_index_size"], 4)
        self.assertEqual(maxima["vertex_stride"], 24)
        # M-6: sin --cache-root el bin exporta 0 provisional; el stride de
        # entrada (24) y el origen del valor aplicado viven en el reporte
        self.assertEqual(g["input_vertex_stride"], 24)
        self.assertEqual(g["registry_vertex_stride"], 0)
        self.assertEqual(
            g["registry_vertex_stride_source"], "provisional_zero"
        )
        self.assertIn("meta.bin", g["vertex_stride_note"])
        self.assertIn("provisional", g["vertex_stride_note"])
        self.assertEqual(g["maxima"]["vertex_attribute_mask"], 3)
        for m in g["members"]:
            self.assertEqual(m["input_vertex_stride"], m["vertex_stride"])
        for field in (
            "vertex_count",
            "index_count",
            "meshlet_count",
            "unique_vertex_index_count",
            "primitive_index_count",
            "meshlet_subset_count",
            "index_subset_count",
            "last_meshlet_vert_count",
            "last_meshlet_prim_count",
            "index_size",
            "unique_vertex_index_size",
            "vertex_stride",
        ):
            self.assertEqual(
                maxima[field],
                max(m[field] for m in g["members"]),
                f"maxima[{field}]",
            )
        self.assertEqual(
            g["bbox_min"],
            [min(m["bbox_min"][i] for m in g["members"]) for i in range(3)],
        )
        self.assertEqual(
            g["bbox_max"],
            [max(m["bbox_max"][i] for m in g["members"]) for i in range(3)],
        )
        # La esfera del grupo envuelve las esferas de todos los miembros
        for m in g["members"]:
            dx = g["sphere_center"][0] - m["sphere_center"][0]
            dy = g["sphere_center"][1] - m["sphere_center"][1]
            dz = g["sphere_center"][2] - m["sphere_center"][2]
            self.assertLessEqual(
                math.sqrt(dx * dx + dy * dy + dz * dz) + m["sphere_radius"],
                g["sphere_radius"] + 1e-4,
            )
        # La entrada del bin coincide con el grupo
        reg = rs.read_registry(self.bin_path)
        lh = int(g["layout_hash"], 16)
        ent = reg.lookup(lh)
        self.assertIsNotNone(ent)
        self.assertEqual(ent.name, g["name"])
        self.assertEqual(ent.identity.mesh_group_id, int(g["mesh_group_id"], 16))
        self.assertEqual(ent.geometry.vertex_count, maxima["vertex_count"])
        self.assertEqual(ent.geometry.index_count, maxima["index_count"])
        self.assertEqual(ent.geometry.meshlet_count, maxima["meshlet_count"])
        self.assertEqual(ent.geometry.vertex_stride, 0)
        self.assertEqual(ent.classify.classification, 1)
        self.assertEqual(ent.classify.entry_crc32, rs.crc32_entry_bytes(ent.pack()))

    def test_refs_untouched_read_only(self):
        # El analizador no debe crear ficheros dentro de refs/
        self.assertFalse((SAMPLE_ROOT / "mesh_registry.bin").exists())
        self.assertFalse((SAMPLE_ROOT / "mesh_report.json").exists())


class TestLogsAndClassification(unittest.TestCase):
    def _write_assets(self, root: Path, files: dict) -> None:
        root.mkdir(parents=True, exist_ok=True)
        for name, data in files.items():
            (root / name).write_bytes(data)

    def test_captured_pso_hashes_and_dynamic_rejected_cases(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            assets = root / "assets"
            self._write_assets(assets, {"tiny.bin": make_mshl()})
            logs = root / "capture.jsonl"
            ms_hex = hashlib.sha256(b"ms-primary").hexdigest()
            ps_hex = hashlib.sha256(b"ps-primary").hexdigest()
            root_hex = hashlib.sha256(b"root-primary").hexdigest()
            ms_skin = hashlib.sha256(b"ms-skin").hexdigest()
            ms_morph = hashlib.sha256(b"ms-morph").hexdigest()
            ms_amp = hashlib.sha256(b"ms-amp").hexdigest()
            as_amp = hashlib.sha256(b"as-amp").hexdigest()
            lines = [
                "",
                "{esto no es json",
                json.dumps(
                    {
                        "type": "pso",
                        "pso_va": "0x1000",
                        "ms_hash": ms_hex,
                        "ps_hash": ps_hex,
                        "as_hash": None,
                        "root_sig_hash": root_hex,
                        "root_sig_hash_source": "serialized_blob",
                        "mesh_group_id": None,
                    }
                ),
                json.dumps(
                    {
                        "type": "pso",
                        "pso_va": "0x2000",
                        "ms_hash": ms_skin,
                        "ps_hash": ps_hex,
                        "as_hash": None,
                        "root_sig_hash": root_hex,
                        "root_sig_hash_source": "serialized_blob",
                        "skinning": True,
                    }
                ),
                json.dumps(
                    {
                        "type": "pso",
                        "pso_va": "0x3000",
                        "ms_hash": ms_morph,
                        "ps_hash": ps_hex,
                        "as_hash": None,
                        "root_sig_hash": root_hex,
                        "root_sig_hash_source": "serialized_blob",
                        "morph": True,
                    }
                ),
                json.dumps(
                    {
                        "type": "pso",
                        "pso_va": "0x4000",
                        "ms_hash": ms_amp,
                        "ps_hash": ps_hex,
                        "as_hash": as_amp,
                        "root_sig_hash": root_hex,
                        "root_sig_hash_source": "serialized_blob",
                        "amplification": True,
                    }
                ),
                json.dumps(
                    {
                        "type": "dispatch_mesh",
                        "cmdlist_va": "0x55",
                        "pso_va": "0x1000",
                        "pso_ms_hash": ms_hex,
                        "topology": 4,
                        "x": 71,
                        "y": 1,
                        "z": 1,
                        "groups": 71,
                        "dispatch_seq": 1,
                    }
                ),
                json.dumps(
                    {
                        "type": "execute_indirect_mesh",
                        "cmdlist_va": "0x55",
                        "pso_va": "0x1000",
                        "pso_ms_hash": ms_hex,
                        "groups": None,
                        "groups_note": "gpu-only",
                        "dispatch_seq": 2,
                        "max_count": 8,
                    }
                ),
                "[]",
            ]
            logs.write_text("\n".join(lines) + "\n", encoding="utf-8")
            out = root / "out"
            proc = run_analyze(out, assets, logs)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            self.assertEqual(rep["hashes"]["source"], "captured")
            self.assertFalse(rep["hashes"]["synthetic"])
            self.assertEqual(rep["log"]["invalid_lines_count"], 2)
            self.assertEqual(rep["log"]["event_counts"]["pso"], 4)
            self.assertEqual(rep["log"]["event_counts"]["dispatch_mesh"], 1)
            self.assertEqual(rep["log"]["event_counts"]["execute_indirect_mesh"], 1)
            self.assertEqual(rep["log"]["dispatch_mesh"]["count"], 1)
            self.assertEqual(rep["log"]["execute_indirect_mesh"]["count"], 1)
            self.assertEqual(len(rep["log"]["pso_events"]), 4)

            def h64(hexstr: str) -> int:
                return int.from_bytes(bytes.fromhex(hexstr[:16]), "little")

            expected_primary_lh = rs.compute_layout_hash(
                dxil_ms_hash=h64(ms_hex),
                dxil_ps_hash=h64(ps_hex),
                dxil_as_hash=0,
                root_sig_hash=h64(root_hex),
                numthreads_x=128,
                numthreads_y=1,
                numthreads_z=1,
                shader_max_verts=64,
                shader_max_prims=126,
                output_topology=3,
                needs_lower16=False,
            )
            expected_skin_lh = rs.compute_layout_hash(
                dxil_ms_hash=h64(ms_skin),
                dxil_ps_hash=h64(ps_hex),
                dxil_as_hash=0,
                root_sig_hash=h64(root_hex),
            )
            expected_morph_lh = rs.compute_layout_hash(
                dxil_ms_hash=h64(ms_morph),
                dxil_ps_hash=h64(ps_hex),
                dxil_as_hash=0,
                root_sig_hash=h64(root_hex),
            )
            expected_amp_lh = rs.compute_layout_hash(
                dxil_ms_hash=h64(ms_amp),
                dxil_ps_hash=h64(ps_hex),
                dxil_as_hash=h64(as_amp),
                root_sig_hash=h64(root_hex),
            )
            self.assertEqual(rep["hashes"]["dxil_ms_hash"], f"0x{h64(ms_hex):016x}")
            self.assertEqual(rep["hashes"]["dxil_ps_hash"], f"0x{h64(ps_hex):016x}")
            self.assertEqual(rep["hashes"]["root_sig_hash"], f"0x{h64(root_hex):016x}")
            groups = {int(g["layout_hash"], 16): g for g in rep["groups"]}
            self.assertEqual(
                set(groups.keys()),
                {expected_primary_lh, expected_skin_lh, expected_morph_lh, expected_amp_lh},
            )
            gp = groups[expected_primary_lh]
            self.assertEqual(gp["classification"], 1)
            self.assertTrue(gp["flags"] & rs.MregFlags.ASSET_VERIFIED)
            self.assertTrue(any(m["source"] == "asset" for m in gp["members"]))
            self.assertEqual(gp["maxima"]["vertex_count"], 3)
            gs = groups[expected_skin_lh]
            self.assertEqual(gs["classification"], 2)
            self.assertTrue(gs["flags"] & rs.MregFlags.SKINNING)
            self.assertTrue(gs["flags_names"])
            self.assertEqual(gs["members"][0]["source"], "log_pso")
            gm = groups[expected_morph_lh]
            self.assertEqual(gm["classification"], 2)
            self.assertTrue(gm["flags"] & rs.MregFlags.MORPH)
            ga = groups[expected_amp_lh]
            self.assertEqual(ga["classification"], 3)
            self.assertTrue(ga["flags"] & rs.MregFlags.AMPLIFICATION)
            # bin válido con 4 entradas y lookup O(1)
            reg = rs.read_registry(out / "mesh_registry.bin")
            self.assertEqual(reg.header.entry_count, 4)
            self.assertTrue(all(reg.entry_valid))
            for lh in groups:
                self.assertIsNotNone(reg.lookup(lh))
                self.assertEqual(reg.lookup(lh).geometry.vertex_stride, 0)
            self.assertEqual(gp["input_vertex_stride"], 24)
            self.assertEqual(gp["registry_vertex_stride"], 0)

    def test_same_layout_hash_pso_deform_flags_merge_conservative(self):
        """B-1: PSOs con el mismo layout_hash que un asset no se descartan;
        sus flags de deformación/unknown_layout degradan el grupo conservadoramente.
        """
        ms_hex = hashlib.sha256(b"ms-merge").hexdigest()
        ps_hex = hashlib.sha256(b"ps-merge").hexdigest()
        root_hex = hashlib.sha256(b"root-merge").hexdigest()
        scenarios = [
            ({"skinning": True}, rs.MregFlags.SKINNING),
            ({"morph": True}, rs.MregFlags.MORPH),
            ({"unknown_layout": True}, rs.MregFlags.UNKNOWN_LAYOUT),
            (
                {"skinning": True, "morph": True, "unknown_layout": True},
                rs.MregFlags.SKINNING
                | rs.MregFlags.MORPH
                | rs.MregFlags.UNKNOWN_LAYOUT,
            ),
        ]
        for dirty_fields, expected_flags in scenarios:
            with self.subTest(dirty=dirty_fields), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                assets = root / "assets"
                self._write_assets(assets, {"tiny.bin": make_mshl()})
                clean = {
                    "type": "pso",
                    "pso_va": "0x1000",
                    "ms_hash": ms_hex,
                    "ps_hash": ps_hex,
                    "as_hash": None,
                    "root_sig_hash": root_hex,
                    "root_sig_hash_source": "serialized_blob",
                }
                dirty = dict(clean, pso_va="0x2000", **dirty_fields)
                logs = root / "capture.jsonl"
                logs.write_text(
                    json.dumps(clean) + "\n" + json.dumps(dirty) + "\n",
                    encoding="utf-8",
                )
                out = root / "out"
                proc = run_analyze(out, assets, logs)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                rep = json.loads(
                    (out / "mesh_report.json").read_text(encoding="utf-8")
                )
                self.assertEqual(rep["hashes"]["source"], "captured")
                self.assertEqual(rep["summary"]["groups"], 1)
                self.assertEqual(len(rep["groups"]), 1)
                g = rep["groups"][0]
                self.assertEqual(g["classification"], 2)
                self.assertEqual(g["classification_name"], "FULL_COMPUTE_FALLBACK")
                self.assertTrue(g["flags"] & expected_flags)
                self.assertTrue(g["flags"] & rs.MregFlags.ASSET_VERIFIED)
                self.assertTrue(g["fallback_required"])
                self.assertEqual(g["effective_decision"], 2)
                # El PSO primario no se duplica como miembro log-only
                self.assertEqual(len(g["members"]), 1)
                self.assertEqual(g["members"][0]["source"], "asset")
                self.assertFalse(
                    any(m["source"] == "log_pso" for m in g["members"])
                )
                self.assertEqual(len(rep["log"]["pso_events"]), 2)
                reg = rs.read_registry(out / "mesh_registry.bin")
                self.assertEqual(reg.header.entry_count, 1)
                ent = reg.entries[0]
                self.assertEqual(ent.classify.classification, 2)
                self.assertTrue(ent.classify.flags & expected_flags)
                self.assertEqual(ent.geometry.vertex_stride, 0)

    def test_same_layout_hash_clean_pso_remains_static(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            assets = root / "assets"
            self._write_assets(assets, {"tiny.bin": make_mshl()})
            ms_hex = hashlib.sha256(b"ms-clean").hexdigest()
            ps_hex = hashlib.sha256(b"ps-clean").hexdigest()
            root_hex = hashlib.sha256(b"root-clean").hexdigest()
            event = {
                "type": "pso",
                "pso_va": "0x1000",
                "ms_hash": ms_hex,
                "ps_hash": ps_hex,
                "as_hash": None,
                "root_sig_hash": root_hex,
                "root_sig_hash_source": "serialized_blob",
            }
            logs = root / "capture.jsonl"
            logs.write_text(
                json.dumps(event) + "\n" + json.dumps(dict(event, pso_va="0x2000")) + "\n",
                encoding="utf-8",
            )
            out = root / "out"
            proc = run_analyze(out, assets, logs)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            self.assertEqual(rep["summary"]["groups"], 1)
            g = rep["groups"][0]
            self.assertEqual(g["classification"], 1)
            self.assertEqual(g["classification_name"], "STATIC_FAST_PATH")
            self.assertTrue(g["flags"] & rs.MregFlags.ASSET_VERIFIED)
            self.assertFalse(g["fallback_required"])
            self.assertEqual(g["effective_decision"], 2)  # artifact_crc32=0
            self.assertEqual(len(g["members"]), 1)
            self.assertEqual(g["members"][0]["source"], "asset")
            reg = rs.read_registry(out / "mesh_registry.bin")
            self.assertEqual(reg.header.entry_count, 1)
            self.assertEqual(reg.entries[0].classify.classification, 1)
            self.assertEqual(reg.entries[0].geometry.vertex_stride, 0)

    def test_logs_only_without_assets_conservative(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            assets = root / "assets"
            assets.mkdir()
            ms_a = hashlib.sha256(b"ms-only-a").hexdigest()
            ms_b = hashlib.sha256(b"ms-only-b").hexdigest()
            ps_hex = hashlib.sha256(b"ps-only").hexdigest()
            root_hex = hashlib.sha256(b"root-only").hexdigest()
            base = {
                "type": "pso",
                "ps_hash": ps_hex,
                "as_hash": None,
                "root_sig_hash": root_hex,
                "root_sig_hash_source": "serialized_blob",
            }
            logs = root / "capture.jsonl"
            logs.write_text(
                "\n".join(
                    [
                        json.dumps(dict(base, pso_va="0x1000", ms_hash=ms_a)),
                        json.dumps(
                            dict(
                                base,
                                pso_va="0x2000",
                                ms_hash=ms_b,
                                skinning=True,
                            )
                        ),
                    ]
                )
                + "\n",
                encoding="utf-8",
            )
            out = root / "out"
            proc = run_analyze(out, assets, logs)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            self.assertEqual(rep["summary"]["groups"], 2)
            groups = rep["groups"]
            # El primario sin assets (ms_a, estático) degrada a fallback
            primary_g = next(
                g
                for g in groups
                if any(m["label"] == "pso@1" for m in g["members"])
            )
            self.assertEqual(primary_g["classification"], 2)
            self.assertTrue(primary_g["flags"] & rs.MregFlags.UNKNOWN_GROUP)
            # El PSO con skinning conserva su flag y fallback
            skin_g = next(g for g in groups if g is not primary_g)
            self.assertEqual(skin_g["classification"], 2)
            self.assertTrue(skin_g["flags"] & rs.MregFlags.SKINNING)
            for g in groups:
                self.assertEqual(len(g["members"]), 1)
                self.assertEqual(g["members"][0]["source"], "log_pso")

    def test_missing_and_empty_logs_synthetic(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            assets = root / "assets"
            self._write_assets(assets, {"tiny.bin": make_mshl()})
            empty_log = root / "empty.jsonl"
            empty_log.write_text("", encoding="utf-8")
            out = root / "out"
            proc = run_analyze(out, assets, empty_log)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            self.assertTrue(rep["log"]["exists"])
            self.assertEqual(rep["log"]["lines_total"], 0)
            self.assertEqual(rep["hashes"]["source"], "synthetic_offline")
            self.assertTrue(rep["hashes"]["synthetic"])
            self.assertEqual(rep["summary"]["groups"], 1)
            g = rep["groups"][0]
            self.assertEqual(g["classification"], 1)
            self.assertEqual(g["maxima"]["vertex_count"], 3)

            missing = root / "no_existe.jsonl"
            out2 = root / "out2"
            proc2 = run_analyze(out2, assets, missing)
            self.assertEqual(proc2.returncode, 0, proc2.stderr)
            rep2 = json.loads((out2 / "mesh_report.json").read_text(encoding="utf-8"))
            self.assertFalse(rep2["log"]["exists"])
            self.assertTrue(rep2["hashes"]["synthetic"])
            self.assertEqual(
                rep2["groups"][0]["layout_hash"], rep["groups"][0]["layout_hash"]
            )

    def test_root_sig_unknown_degrades_fallback(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            assets = root / "assets"
            self._write_assets(assets, {"tiny.bin": make_mshl()})
            logs = root / "capture.jsonl"
            ms_hex = hashlib.sha256(b"ms-x").hexdigest()
            logs.write_text(
                json.dumps(
                    {
                        "type": "pso",
                        "ms_hash": ms_hex,
                        "ps_hash": None,
                        "as_hash": None,
                        "root_sig_hash": None,
                        "root_sig_hash_source": "unknown",
                    }
                )
                + "\n",
                encoding="utf-8",
            )
            out = root / "out"
            proc = run_analyze(out, assets, logs)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            g = rep["groups"][0]
            self.assertEqual(g["classification"], 2)
            self.assertTrue(g["flags"] & rs.MregFlags.UNKNOWN_LAYOUT)
            self.assertEqual(rep["hashes"]["source"], "captured")


class TestVertexStrideSyncMetadata(unittest.TestCase):
    """Coherencia de validate_meta_against_entry/apply_bundle_to_entry con
    entry.geometry.vertex_stride (FAST VS mode=0, FALLBACK=vertex_bytes)."""

    def test_validate_meta_accepts_provisional_and_applied_stride(self):
        with tempfile.TemporaryDirectory() as td:
            # Import perezoso para evitar ciclo (cache_root importa make_mshl).
            from test_analyze_cache_root import (  # noqa: WPS433
                V_AVAILABLE,
                V_INDEX_ONLY,
                build_bundle,
                prepare_case,
            )

            root, _assets, _logs, _out, base_entry = prepare_case(td)
            cache_root = root / "cache"
            # Bundle FAST+FALLBACK: meta.fast.vertex_bytes=0 y stride 0
            build_bundle(cache_root, base_entry)
            meta, _arts, _crc = am.load_bundle(
                cache_root,
                base_entry.identity.layout_hash,
                rs.KCONVERT_ABI_CURRENT,
            )
            self.assertEqual(meta.fast.vertex_bytes, 0)
            am.validate_meta_against_entry(meta, base_entry)
            fast_entry = rs.read_registry(_out / "mesh_registry.bin").entries[0]
            res = am.apply_bundle_to_entry(fast_entry, cache_root)
            self.assertTrue(res.ok)
            self.assertEqual(res.vertex_stride, 0)
            self.assertEqual(res.vertex_stride_source, "fast_index_only_vs_mode")
            self.assertEqual(fast_entry.geometry.vertex_stride, 0)
            am.validate_meta_against_entry(meta, fast_entry)
            # FAST con stride distinto de 0 es incoherente
            bad = rs.read_registry(_out / "mesh_registry.bin").entries[0]
            bad.geometry.vertex_stride = 24
            with self.assertRaises(am.BundleError):
                am.validate_meta_against_entry(meta, bad)

    def test_validate_meta_fallback_only_stride_coherence(self):
        with tempfile.TemporaryDirectory() as td:
            from test_analyze_cache_root import (  # noqa: WPS433
                V_AVAILABLE,
                build_bundle,
                prepare_case,
            )

            root, _assets, _logs, _out, base_entry = prepare_case(td)
            cache_root = root / "cache"
            build_bundle(
                cache_root,
                base_entry,
                fast_flags=0,
                fast_cs=None,
                fast_vs=None,
                fallback_flags=V_AVAILABLE,
                fallback_overrides={"vertex_bytes": 48},
            )
            meta, _arts, _crc = am.load_bundle(
                cache_root,
                base_entry.identity.layout_hash,
                rs.KCONVERT_ABI_CURRENT,
            )
            # Entrada provisional 0 aceptada antes de aplicar
            am.validate_meta_against_entry(meta, base_entry)
            applied = rs.read_registry(_out / "mesh_registry.bin").entries[0]
            res = am.apply_bundle_to_entry(applied, cache_root)
            self.assertTrue(res.ok)
            self.assertEqual(res.vertex_stride, 48)
            self.assertEqual(res.vertex_stride_source, "fallback_meta_vertex_bytes")
            self.assertEqual(applied.geometry.vertex_stride, 48)
            # Resultado aplicado == meta.fallback.vertex_bytes aceptado
            am.validate_meta_against_entry(meta, applied)
            # Stride incoherente rechazado
            applied.geometry.vertex_stride = 32
            with self.assertRaises(am.BundleError):
                am.validate_meta_against_entry(meta, applied)

    def test_no_cache_root_apply_not_requested_keeps_zero(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            assets = root / "assets"
            assets.mkdir()
            (assets / "tiny.bin").write_bytes(make_mshl())
            out = root / "out"
            proc = run_analyze(out, assets, root / "missing.jsonl")
            self.assertEqual(proc.returncode, 0, proc.stderr)
            reg = rs.read_registry(out / "mesh_registry.bin")
            self.assertEqual(reg.entries[0].geometry.vertex_stride, 0)
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            g = rep["groups"][0]
            self.assertEqual(g["registry_vertex_stride"], 0)
            self.assertEqual(
                g["registry_vertex_stride_source"], "provisional_zero"
            )
            self.assertNotIn("bundle", g)


class TestInvalidAssetsAndLayouts(unittest.TestCase):
    def test_invalid_files_reported_not_written(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            assets = root / "assets"
            assets.mkdir()
            good = make_mshl()
            (assets / "good.bin").write_bytes(good)
            # prolog MSHL pero versión != 0
            (assets / "bad_version.bin").write_bytes(
                make_mshl(version=1)
            )
            # truncado
            (assets / "truncated.bin").write_bytes(good[:100])
            # UVI 16-bit desalineado a 4 B
            (assets / "bad_uvi.bin").write_bytes(
                make_mshl(index_size=2, uvi_unaligned=True)
            )
            # bits 30-31 de PackedTriangle
            (assets / "bad_prim.bin").write_bytes(make_mshl(bad_prim_bits=True))
            # meshlet > 64 verts
            (assets / "bad_meshlet.bin").write_bytes(
                make_mshl(bad_meshlet_vcount=65)
            )
            # no MSHL: debe ignorarse en silencio (no es asset)
            (assets / "notes.txt").write_text("hola", encoding="utf-8")
            out = root / "out"
            proc = run_analyze(out, assets, root / "missing.jsonl")
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            self.assertEqual(rep["summary"]["parsed_assets"], 1)
            self.assertEqual(rep["summary"]["invalid_assets"], 5)
            self.assertEqual(rep["summary"]["ignored_non_mshl_files"], 1)
            self.assertEqual(rep["summary"]["groups"], 1)
            invalids = {Path(x["path"]).name for x in rep["invalid_assets"]}
            self.assertEqual(
                invalids,
                {
                    "bad_version.bin",
                    "truncated.bin",
                    "bad_uvi.bin",
                    "bad_prim.bin",
                    "bad_meshlet.bin",
                },
            )
            reg = rs.read_registry(out / "mesh_registry.bin")
            self.assertEqual(reg.header.entry_count, 1)
            self.assertEqual(reg.entries[0].geometry.vertex_count, 3)
            self.assertEqual(reg.entries[0].geometry.vertex_stride, 0)

    def test_all_invalid_gives_empty_valid_registry(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            assets = root / "assets"
            assets.mkdir()
            (assets / "bad.bin").write_bytes(make_mshl(version=3))
            out = root / "out"
            proc = run_analyze(out, assets, root / "missing.jsonl")
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            self.assertEqual(rep["summary"]["groups"], 0)
            self.assertEqual(rep["summary"]["invalid_assets"], 1)
            reg = rs.read_registry(out / "mesh_registry.bin")
            self.assertEqual(reg.header.entry_count, 0)
            self.assertEqual(reg.header.index_capacity, 0)
            self.assertEqual(len((out / "mesh_registry.bin").read_bytes()), 56)

    def test_unsupported_layout_classified_fallback(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            assets = root / "assets"
            assets.mkdir()
            # 3 atributos (POSITION|NORMAL|TEXCOORD) y stride 32
            (assets / "wide.bin").write_bytes(
                make_mshl(index_size=4, attribute_mask=0x7, vertex_stride=32)
            )
            out = root / "out"
            proc = run_analyze(out, assets, root / "missing.jsonl")
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rep = json.loads((out / "mesh_report.json").read_text(encoding="utf-8"))
            a = rep["assets"][0]
            m = a["meshes"][0]
            self.assertFalse(m["canonical_layout"])
            self.assertEqual(m["vertex_attribute_mask"], 0x7)
            self.assertEqual(m["vertex_stride"], 32)
            g = rep["groups"][0]
            self.assertEqual(g["classification"], 2)
            self.assertTrue(g["flags"] & rs.MregFlags.UNKNOWN_LAYOUT)
            self.assertTrue(g["flags_names"])
            self.assertEqual(g["maxima"]["vertex_stride"], 32)
            self.assertEqual(g["input_vertex_stride"], 32)
            self.assertEqual(g["registry_vertex_stride"], 0)
            reg = rs.read_registry(out / "mesh_registry.bin")
            self.assertEqual(reg.header.entry_count, 1)
            self.assertEqual(reg.entries[0].classify.classification, 2)
            self.assertEqual(reg.entries[0].geometry.vertex_stride, 0)


if __name__ == "__main__":
    unittest.main()
