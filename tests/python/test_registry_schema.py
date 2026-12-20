# 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
"""Pruebas de tools/registry_schema.py (compatible unittest y pytest)."""
from __future__ import annotations

import math
import os
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import registry_schema as rs  # noqa: E402


def make_entry(
    *,
    layout_hash: int = 0x1122334455667788,
    mesh_group_id: int = 0x0102030405060708,
    name=None,
    classification=rs.MregClassification.STATIC_FAST_PATH,
    flags=rs.MregFlags.ASSET_VERIFIED,
    artifact_crc32=0,
    ms_hash: int = 0xABCDEF0123456789,
    ps_hash: int = 0x1111222233334444,
    root_hash: int = 0xAAAABBBBCCCCDDDD,
    asset_hash: int = 0xDEADBEEFCAFEF00D,
) -> rs.RegistryEntry:
    return rs.RegistryEntry(
        identity=rs.MregIdentity(
            mesh_group_id=mesh_group_id,
            layout_hash=layout_hash,
            dxil_ms_hash=ms_hash,
            dxil_ps_hash=ps_hash,
            dxil_as_hash=0,
            root_sig_hash=root_hash,
            asset_hash=asset_hash,
        ),
        geometry=rs.MregGeometry(
            vertex_stride=24,
            vertex_count=12,
            index_count=18,
            meshlet_count=2,
            unique_vertex_index_count=9,
            primitive_index_count=6,
            meshlet_subset_count=1,
            index_subset_count=1,
            last_meshlet_vert_count=4,
            last_meshlet_prim_count=2,
            vertex_attribute_mask=rs.KVERTEX_ATTR_POSITION | rs.KVERTEX_ATTR_NORMAL,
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
            classification=classification,
            flags=flags,
            convert_abi=rs.KCONVERT_ABI_CURRENT,
            entry_crc32=0,
        ),
        limits=rs.MregLimits(
            bbox_min=(-1.5, -2.25, -3.0),
            bbox_max=(1.5, 2.25, 3.0),
            sphere_center=(0.0, 0.5, -0.25),
            sphere_radius=3.5,
        ),
        name_artifact=rs.MregNameArtifact(
            name_offset=rs.KREG_NO_NAME,
            name_length=0,
            artifact_crc32=artifact_crc32,
        ),
        name=name,
    )


def refix_global(data: bytes) -> bytes:
    b = bytearray(data)
    crc = rs.crc32_global(bytes(b), len(b))
    b[44:48] = struct.pack("<I", crc)
    return bytes(b)


def refix_entry(data: bytes, idx: int) -> bytes:
    b = bytearray(data)
    off = 56 + idx * 184
    ent = bytearray(b[off : off + 184])
    ent[128:132] = b"\x00\x00\x00\x00"
    crc = rs.crc32_entry_bytes(bytes(ent))
    ent[128:132] = struct.pack("<I", crc)
    b[off : off + 184] = ent
    return refix_global(bytes(b))


class TestLayoutAndConstants(unittest.TestCase):
    def test_sizes_and_offsets(self):
        self.assertEqual(rs.HEADER_STRUCT.size, 56)
        self.assertEqual(rs.IDENTITY_STRUCT.size, 56)
        self.assertEqual(rs.GEOMETRY_STRUCT.size, 60)
        self.assertEqual(rs.CLASSIFY_STRUCT.size, 16)
        self.assertEqual(rs.LIMITS_STRUCT.size, 40)
        self.assertEqual(rs.NAME_ARTIFACT_STRUCT.size, 12)
        self.assertEqual(rs.ENTRY_STRUCT.size, 184)
        self.assertEqual(rs.KREG_MAGIC, 0x4745524D)
        self.assertEqual(rs.KREG_VERSION, 1)
        self.assertEqual(rs.KREG_HEADER_SIZE, 56)
        self.assertEqual(rs.KREG_ENTRY_SIZE, 184)
        self.assertEqual(rs.KREG_ENTRIES_OFFSET, 56)
        self.assertEqual(rs.KREG_INDEX_EMPTY, 0xFFFFFFFF)
        self.assertEqual(rs.KREG_NO_NAME, 0xFFFFFFFF)
        self.assertEqual(rs.KLAYOUT_MAGIC, 0x594C484D)
        self.assertEqual(rs.KLAYOUT_VERSION, 1)
        self.assertEqual(rs.KFALLBACK_REQUIRED_MASK, 0x2FFF)
        self.assertEqual(rs.KCONVERT_ABI_CURRENT, 11)
        self.assertEqual(rs.KKNOWN_FLAGS_MASK, 0x0003FFFF)
        self.assertEqual(rs.HEADER_OFFSETS["reserved"], 48)
        self.assertEqual(rs.HEADER_OFFSETS["crc32"], 44)
        self.assertEqual(rs.ENTRY_OFFSETS["identity"], 0)
        self.assertEqual(rs.ENTRY_OFFSETS["geometry"], 56)
        self.assertEqual(rs.ENTRY_OFFSETS["classify"], 116)
        self.assertEqual(rs.ENTRY_OFFSETS["entry_crc32"], 128)
        self.assertEqual(rs.ENTRY_OFFSETS["limits"], 132)
        self.assertEqual(rs.ENTRY_OFFSETS["name_artifact"], 172)
        self.assertEqual(rs.ENTRY_OFFSETS["artifact_crc32"], 180)

    def test_enums_and_flags(self):
        self.assertEqual(rs.MregClassification.UNKNOWN, 0)
        self.assertEqual(rs.MregClassification.STATIC_FAST_PATH, 1)
        self.assertEqual(rs.MregClassification.FULL_COMPUTE_FALLBACK, 2)
        self.assertEqual(rs.MregClassification.REJECTED, 3)
        expected = {
            "SKINNING": 1 << 0,
            "MORPH": 1 << 1,
            "UNKNOWN_LAYOUT": 1 << 2,
            "LAYOUT_MISMATCH": 1 << 3,
            "UNKNOWN_GROUP": 1 << 4,
            "AMPLIFICATION": 1 << 5,
            "PER_PRIMITIVE_OUTPUTS": 1 << 6,
            "GROUPSHARED": 1 << 7,
            "BARRIERS_WAVE": 1 << 8,
            "UAV_WRITES": 1 << 9,
            "PAYLOAD": 1 << 10,
            "NONUNIFORM_THREAD_WRITE": 1 << 11,
            "NEEDS_LOWER16": 1 << 12,
            "SV_PRIMITIVE_ID_IN_PS": 1 << 13,
            "PSO_CREATE_FAILED": 1 << 14,
            "NAN_SANITIZED": 1 << 15,
            "INDEX_ONLY_FASTPATH": 1 << 16,
            "ASSET_VERIFIED": 1 << 17,
        }
        for k, v in expected.items():
            self.assertEqual(getattr(rs.MregFlags, k), v, k)
        self.assertEqual(rs.MregHeaderFlags.INDEX_PRESENT, 1)
        self.assertEqual(rs.MregHeaderFlags.BLOBS_PRESENT, 2)
        self.assertEqual(rs.MregHeaderFlags.CRC32_VALID, 4)
        self.assertEqual(rs.MregOutputTopology.TRIANGLE, 3)
        self.assertEqual(rs.KVERTEX_ATTR_POSITION, 1)
        self.assertEqual(rs.KVERTEX_ATTR_NORMAL, 2)


class TestCrcAndMix(unittest.TestCase):
    def test_crc32_vectors(self):
        self.assertEqual(rs.crc32_ieee(b""), 0)
        self.assertEqual(rs.crc32_ieee(b"123456789"), 0xCBF43926)
        self.assertEqual(rs.crc32_ieee(b"hello"), zlib.crc32(b"hello") & 0xFFFFFFFF)

    def test_mix64_vectors(self):
        self.assertEqual(rs.mix64(0), 0xE220A8397B1DCDAF)
        self.assertEqual(rs.mix64(1), 0x910A2DEC89025CC1)
        self.assertEqual(rs.mix64(42), 0xBDD732262FEB6E95)
        self.assertEqual(rs.mix64(0xFFFFFFFFFFFFFFFF), 0xE4D971771B652C20)

    def test_global_and_entry_crc(self):
        entry = make_entry(name="mesh-a")
        data = rs.build_registry_bytes([entry])
        header = rs.MregHeader.unpack(data[:56])
        self.assertEqual(header.crc32, rs.crc32_global(data, len(data)))
        self.assertEqual(header.crc32, struct.unpack_from("<I", data, 44)[0])
        # CRC entrada calculada con [128,132) a cero
        raw = data[56:240]
        self.assertEqual(
            struct.unpack_from("<I", raw, 128)[0], rs.crc32_entry_bytes(raw)
        )
        # Un byte cambiado en el campo crc32 global invalida
        bad = bytearray(data)
        bad[44] ^= 0xFF
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(bytes(bad))


class TestLayoutHash(unittest.TestCase):
    def test_canonical_bytes_exact(self):
        ms = 0x0123456789ABCDEF
        ps = 0x1111222233334444
        root = 0xAAAABBBBCCCCDDDD
        canon = rs.layout_canonical_bytes(
            convert_abi=rs.KCONVERT_ABI_CURRENT,
            dxil_ms_hash=ms,
            dxil_ps_hash=ps,
            dxil_as_hash=0,
            root_sig_hash=root,
            numthreads_x=128,
            numthreads_y=1,
            numthreads_z=1,
            shader_max_verts=64,
            shader_max_prims=126,
            output_topology=3,
            needs_lower16=False,
        )
        self.assertEqual(len(canon), 60)
        self.assertEqual(canon[:4], b"MHLY")
        self.assertEqual(struct.unpack_from("<H", canon, 4)[0], 1)
        self.assertEqual(struct.unpack_from("<I", canon, 6)[0], 11)
        self.assertEqual(struct.unpack_from("<Q", canon, 10)[0], ms)
        self.assertEqual(struct.unpack_from("<Q", canon, 18)[0], ps)
        self.assertEqual(struct.unpack_from("<Q", canon, 26)[0], 0)
        self.assertEqual(struct.unpack_from("<Q", canon, 34)[0], root)
        self.assertEqual(
            struct.unpack_from("<6H", canon, 42),
            (128, 1, 1, 64, 126, 3),
        )
        self.assertEqual(struct.unpack_from("<H", canon, 54)[0], 0)
        self.assertEqual(struct.unpack_from("<I", canon, 56)[0], 0)
        self.assertEqual(
            canon.hex(),
            "4d484c5901000b000000efcdab896745230144443333222211110000000000000000"
            "ddddccccbbbbaaaa80000100010040007e000300000000000000",
        )
        expected_hash = int.from_bytes(
            __import__("hashlib").sha256(canon).digest()[:8], "little"
        )
        lh = rs.compute_layout_hash(
            dxil_ms_hash=ms,
            dxil_ps_hash=ps,
            dxil_as_hash=0,
            root_sig_hash=root,
            numthreads_x=128,
            numthreads_y=1,
            numthreads_z=1,
            shader_max_verts=64,
            shader_max_prims=126,
            output_topology=3,
            needs_lower16=False,
        )
        self.assertEqual(lh, expected_hash)
        self.assertEqual(lh, 0x425D2768C2EC0986)
        # Determinista y sensible a policy bit0 NEEDS_LOWER16
        lh2 = rs.compute_layout_hash(
            dxil_ms_hash=ms,
            dxil_ps_hash=ps,
            dxil_as_hash=0,
            root_sig_hash=root,
            numthreads_x=128,
            numthreads_y=1,
            numthreads_z=1,
            shader_max_verts=64,
            shader_max_prims=126,
            output_topology=3,
            needs_lower16=True,
        )
        self.assertNotEqual(lh, lh2)
        canon2 = rs.layout_canonical_bytes(
            convert_abi=rs.KCONVERT_ABI_CURRENT,
            dxil_ms_hash=ms,
            dxil_ps_hash=ps,
            dxil_as_hash=0,
            root_sig_hash=root,
            numthreads_x=128,
            numthreads_y=1,
            numthreads_z=1,
            shader_max_verts=64,
            shader_max_prims=126,
            output_topology=3,
            needs_lower16=True,
        )
        self.assertEqual(struct.unpack_from("<I", canon2, 56)[0], 1)


class TestPackUnpack(unittest.TestCase):
    def test_header_roundtrip(self):
        h = rs.MregHeader(
            flags=7,
            entry_count=3,
            index_offset=56 + 3 * 184,
            index_capacity=8,
            blobs_offset=1000,
            blobs_size=12,
            total_size=1016,
            crc32=0x12345678,
            reserved=(0, 0),
        )
        raw = h.pack()
        self.assertEqual(len(raw), 56)
        self.assertEqual(rs.MregHeader.unpack(raw), h)

    def test_entry_roundtrip(self):
        e = make_entry(name=None)
        e.classify.entry_crc32 = 0xCAFEBABE
        raw = e.pack()
        self.assertEqual(len(raw), 184)
        got = rs.RegistryEntry.unpack(raw)
        self.assertEqual(got.identity, e.identity)
        self.assertEqual(got.geometry, e.geometry)
        self.assertEqual(got.classify, e.classify)
        self.assertEqual(got.limits, e.limits)
        self.assertEqual(got.name_artifact, e.name_artifact)
        self.assertIsNone(got.name)


class TestWriterReader(unittest.TestCase):
    def test_roundtrip_blobs_padding_and_deterministic(self):
        e1 = make_entry(layout_hash=0x1111, name="dragon-static")
        e2 = make_entry(
            layout_hash=0x2222,
            mesh_group_id=0x9999,
            name="ñandú-⚡",
            classification=rs.MregClassification.FULL_COMPUTE_FALLBACK,
            flags=rs.MregFlags.SKINNING,
        )
        data = rs.build_registry_bytes([e1, e2])
        self.assertEqual(data, rs.build_registry_bytes([e1, e2]))
        self.assertEqual(len(data) % 8, 0)
        reg = rs.read_registry_bytes(data)
        self.assertEqual(reg.header.entry_count, 2)
        self.assertEqual(reg.header.index_capacity, 8)
        self.assertEqual(reg.header.flags & rs.MregHeaderFlags.BLOBS_PRESENT, 2)
        self.assertEqual(reg.header.flags & rs.MregHeaderFlags.CRC32_VALID, 4)
        self.assertEqual(reg.header.flags & rs.MregHeaderFlags.INDEX_PRESENT, 1)
        self.assertTrue(all(reg.entry_valid))
        self.assertEqual(reg.entries[0].name, "dragon-static")
        self.assertEqual(reg.entries[1].name, "ñandú-⚡")
        self.assertIs(reg.lookup(0x1111), reg.entries[0])
        self.assertIs(reg.lookup(0x2222), reg.entries[1])
        self.assertIsNone(reg.lookup(0x3333))
        # padding final a ceros
        blobs_end = reg.header.blobs_offset + reg.header.blobs_size
        self.assertTrue(all(b == 0 for b in data[blobs_end:]))
        self.assertEqual(reg.header.total_size, len(data))
        self.assertEqual(reg.header.total_size % 8, 0)

    def test_roundtrip_no_blobs_and_empty_registry(self):
        e = make_entry(layout_hash=0x5555, name=None)
        data = rs.build_registry_bytes([e])
        reg = rs.read_registry_bytes(data)
        self.assertEqual(reg.header.blobs_offset, 0)
        self.assertEqual(reg.header.blobs_size, 0)
        self.assertEqual(reg.header.flags & rs.MregHeaderFlags.BLOBS_PRESENT, 0)
        self.assertIsNone(reg.entries[0].name)
        self.assertEqual(reg.header.total_size, 56 + 184 + 8 * 4)

        empty = rs.build_registry_bytes([])
        self.assertEqual(len(empty), 56)
        reg0 = rs.read_registry_bytes(empty)
        self.assertEqual(reg0.header.entry_count, 0)
        self.assertEqual(reg0.header.index_capacity, 0)
        self.assertEqual(reg0.header.entries_offset, 56)
        self.assertEqual(reg0.header.index_offset, 56)
        self.assertEqual(reg0.header.flags & rs.MregHeaderFlags.INDEX_PRESENT, 0)
        self.assertIsNone(reg0.lookup(0x1))

    def test_write_registry_atomic(self):
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "mesh_registry.bin"
            e = make_entry(layout_hash=0x7777, name="atomic")
            data = rs.write_registry(p, [e])
            self.assertTrue(p.is_file())
            self.assertEqual(p.read_bytes(), data)
            reg = rs.read_registry(p)
            self.assertEqual(reg.entries[0].name, "atomic")
            # No quedan temporales
            self.assertEqual([x.name for x in Path(td).iterdir()], ["mesh_registry.bin"])

    def test_lookup_collisions_linear_probing(self):
        cap = 16  # entry_count=5 => max(8,10)=10 => cap 16
        target = 3
        hashes = []
        candidate = 1
        while len(hashes) < 5:
            lh = (candidate * 0x9E3779B97F4A7C15) & rs.MASK64
            candidate += 1
            if lh in hashes:
                continue
            if rs.slot_for_layout_hash(lh, cap) == target:
                hashes.append(lh)
        entries = [make_entry(layout_hash=lh, name=f"m{i}") for i, lh in enumerate(hashes)]
        data = rs.build_registry_bytes(entries)
        reg = rs.read_registry_bytes(data)
        # Comprobar que el writer usó sondado lineal en slots consecutivos
        for i in range(5):
            self.assertEqual(reg.slots[(target + i) % cap], i)
        for i, lh in enumerate(hashes):
            self.assertEqual(reg.lookup_index(lh), i)
            self.assertEqual(reg.lookup(lh).name, f"m{i}")
        self.assertIsNone(reg.lookup(0xDEADBEEF))


class TestInvalidFiles(unittest.TestCase):
    def setUp(self):
        self.e1 = make_entry(layout_hash=0x1111, name="abcde")  # 5 B
        self.e2 = make_entry(layout_hash=0x2222, mesh_group_id=0x8888, name="xyz1")  # 4 B => 9 B + padding
        self.valid = rs.build_registry_bytes([self.e1, self.e2])
        self.hdr = rs.MregHeader.unpack(self.valid[:56])

    def patch_header(self, **kw) -> bytes:
        h = rs.MregHeader.unpack(self.valid[:56])
        for k, v in kw.items():
            setattr(h, k, v)
        b = bytearray(self.valid)
        b[:56] = h.pack()
        return bytes(b)

    def test_reject_magic_version_sizes(self):
        cases = [
            self.patch_header(magic=0x12345678),
            self.patch_header(version=2),
            self.patch_header(header_size=60),
            self.patch_header(entry_size=180),
            self.patch_header(entries_offset=64),
            self.patch_header(index_offset=self.hdr.index_offset + 8),
        ]
        for data in cases:
            with self.assertRaises(rs.RegistryError):
                rs.read_registry_bytes(data)

    def test_reject_flags_reserved_crc_size(self):
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(self.patch_header(flags=self.hdr.flags & ~4))
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(self.patch_header(flags=self.hdr.flags | (1 << 3)))
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(self.patch_header(reserved=(1, 0)))
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(self.patch_header(total_size=len(self.valid) + 8))
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(self.patch_header(total_size=len(self.valid) - 4))
        bad = bytearray(self.valid)
        bad[44] ^= 0x01
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(bytes(bad))
        # tamaño real no múltiplo de 8 (recortar)
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(self.valid[:-1])

    def test_reject_index_present_and_capacity_rules(self):
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(self.patch_header(flags=self.hdr.flags & ~1))
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(refix_global(self.patch_header(index_capacity=7)))
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(refix_global(self.patch_header(index_capacity=4)))
        # entry_count=0 con index_capacity != 0
        b = bytearray(rs.build_registry_bytes([]))
        h = rs.MregHeader.unpack(bytes(b[:56]))
        h.index_capacity = 8
        b[:56] = h.pack()
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(refix_global(bytes(b)))

    def test_reject_slots_out_of_range(self):
        b = bytearray(self.valid)
        off = self.hdr.index_offset
        struct.pack_into("<I", b, off, self.hdr.entry_count)
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(refix_global(bytes(b)))

    def test_reject_duplicate_layout_hash(self):
        b = bytearray(self.valid)
        off2 = 56 + 184
        # copiar layout_hash de entrada 0 en entrada 1
        b[off2 + 8 : off2 + 16] = self.valid[56 + 8 : 56 + 16]
        data = refix_entry(bytes(b), 1)
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(data)

    def test_reject_duplicate_layout_hash_including_invalid_entries(self):
        # (a) entrada 1 con layout_hash duplicado y entry_crc32 inválido
        b = bytearray(self.valid)
        off2 = 56 + 184
        b[off2 + 8 : off2 + 16] = self.valid[56 + 8 : 56 + 16]
        data = refix_global(bytes(b))  # CRC global válido, entry_crc32 obsoleto
        raw1 = data[off2 : off2 + 184]
        self.assertNotEqual(
            struct.unpack_from("<I", raw1, 128)[0], rs.crc32_entry_bytes(raw1)
        )
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(data)
        # (b) entrada 1 con layout_hash duplicado y dominio inválido (CRC válido)
        b = bytearray(self.valid)
        b[off2 + 8 : off2 + 16] = self.valid[56 + 8 : 56 + 16]
        struct.pack_into("<H", b, off2 + 114, 2)  # output_topology inválido
        data = refix_entry(bytes(b), 1)
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(data)
        # (c) ambas entradas inválidas por dominio con layout_hash duplicado
        b = bytearray(self.valid)
        struct.pack_into("<H", b, 56 + 114, 2)
        struct.pack_into("<H", b, off2 + 114, 2)
        b[off2 + 8 : off2 + 16] = b[56 + 8 : 56 + 16]
        b = bytearray(refix_entry(bytes(b), 0))
        data = refix_entry(bytes(b), 1)
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(data)

    def test_vertex_attribute_mask_bit5_reserved(self):
        e = make_entry(layout_hash=0x5151)
        e.geometry.vertex_attribute_mask = rs.KVERTEX_ATTR_KNOWN_MASK  # 0x1F
        self.assertEqual(rs.validate_entry_domains(e), [])
        # bit 5 (0x20) está fuera de la máscara conocida 0x1F
        e.geometry.vertex_attribute_mask = 0x20
        self.assertTrue(rs.validate_entry_domains(e))
        with self.assertRaises(rs.RegistryError):
            rs.build_registry_bytes([e])
        # En lectura marca la entrada inválida sin rechazar el fichero
        b = bytearray(self.valid)
        struct.pack_into("<I", b, 56 + 96, 0x20)
        reg = rs.read_registry_bytes(refix_entry(bytes(b), 0))
        self.assertFalse(reg.entry_valid[0])
        self.assertTrue(reg.entry_valid[1])
        self.assertIsNone(reg.lookup(0x1111))
        self.assertIsNotNone(reg.lookup(0x2222))

    def test_unknown_flags_invalid_entry(self):
        e = make_entry(layout_hash=0x5252, flags=rs.MregFlags.ASSET_VERIFIED | (1 << 18))
        self.assertTrue(rs.validate_entry_domains(e))
        with self.assertRaises(rs.RegistryError):
            rs.build_registry_bytes([e])
        # PSO_CREATE_FAILED es un flag conocido: dominio válido (degradación
        # se resuelve en effective_decision, no como entrada inválida).
        e2 = make_entry(layout_hash=0x5253, flags=rs.MregFlags.PSO_CREATE_FAILED)
        self.assertEqual(rs.validate_entry_domains(e2), [])
        rs.build_registry_bytes([e2])
        # En lectura, flags desconocidos => entrada inválida, fichero aceptado
        b = bytearray(self.valid)
        struct.pack_into("<I", b, 56 + 120, int(rs.MregFlags.ASSET_VERIFIED) | (1 << 18))
        reg = rs.read_registry_bytes(refix_entry(bytes(b), 0))
        self.assertFalse(reg.entry_valid[0])
        self.assertTrue(reg.entry_valid[1])
        self.assertIsNone(reg.lookup(0x1111))
        self.assertIsNotNone(reg.lookup(0x2222))

    def test_name_rules(self):
        # name_offset == NO_NAME exige name_length == 0 => si no, entrada inválida
        data = rs.build_registry_bytes(
            [make_entry(layout_hash=0x6161, name=None)]
        )
        hdr = rs.MregHeader.unpack(data[:56])
        self.assertEqual(hdr.flags & rs.MregHeaderFlags.BLOBS_PRESENT, 0)
        b = bytearray(data)
        struct.pack_into("<I", b, 56 + 176, 4)  # name_length != 0
        reg = rs.read_registry_bytes(refix_entry(bytes(b), 0))
        self.assertFalse(reg.entry_valid[0])
        self.assertIn("name_length", " ".join(reg.entry_errors[0]))
        self.assertIsNone(reg.lookup(0x6161))
        # name_offset != NO_NAME sin BLOBS_PRESENT => rechazo del fichero
        b = bytearray(data)
        struct.pack_into("<I", b, 56 + 172, 0)
        struct.pack_into("<I", b, 56 + 176, 0)
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(refix_entry(bytes(b), 0))
        # offset+length fuera de blobs => rechazo del fichero
        b = bytearray(self.valid)
        struct.pack_into("<I", b, 56 + 172, self.hdr.blobs_size)
        struct.pack_into("<I", b, 56 + 176, 1)
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(refix_entry(bytes(b), 0))
        # UTF-8 inválido => entrada inválida (se conserva cruda, sin lookup)
        data = rs.build_registry_bytes([make_entry(layout_hash=0x6162, name="ok")])
        hdr = rs.MregHeader.unpack(data[:56])
        self.assertNotEqual(hdr.flags & rs.MregHeaderFlags.BLOBS_PRESENT, 0)
        b = bytearray(data)
        b[hdr.blobs_offset] = 0xFF
        data_bad = refix_global(bytes(b))
        reg = rs.read_registry_bytes(data_bad)
        self.assertFalse(reg.entry_valid[0])
        self.assertIsNone(reg.lookup(0x6162))
        self.assertIsNone(reg.entries[0].name)
        self.assertEqual(reg.blobs[0], 0xFF)  # bytes crudos conservados
        self.assertIn("UTF-8", " ".join(reg.entry_errors[0]))

    def test_finite_limits_domains(self):
        cases = [
            lambda e: setattr(e.limits, "bbox_min", (float("nan"), 0.0, 0.0)),
            lambda e: setattr(e.limits, "bbox_min", (float("-inf"), 0.0, 0.0)),
            lambda e: setattr(e.limits, "bbox_max", (float("inf"), 0.0, 0.0)),
            lambda e: setattr(e.limits, "bbox_max", (0.0, float("nan"), 0.0)),
            lambda e: setattr(e.limits, "bbox_min", (0.0, float("inf"), 0.0)),
            lambda e: setattr(e.limits, "sphere_center", (0.0, float("nan"), 0.0)),
            lambda e: setattr(e.limits, "sphere_center", (float("inf"), 0.0, 0.0)),
            lambda e: setattr(e.limits, "sphere_center", (0.0, 0.0, float("-inf"))),
            lambda e: setattr(e.limits, "sphere_radius", float("inf")),
            lambda e: setattr(e.limits, "sphere_radius", float("nan")),
            lambda e: setattr(e.limits, "sphere_radius", -0.5),
        ]
        for i, mut in enumerate(cases):
            e = make_entry(layout_hash=0x6262 + i)
            mut(e)
            self.assertTrue(
                rs.validate_entry_domains(e), f"caso {i} debería ser inválido"
            )
            with self.assertRaises(rs.RegistryError):
                rs.build_registry_bytes([e])
        # Lectura: NaN en bbox_min => entrada inválida (fichero aceptado)
        b = bytearray(self.valid)
        struct.pack_into("<f", b, 56 + 132, float("nan"))
        reg = rs.read_registry_bytes(refix_entry(bytes(b), 0))
        self.assertFalse(reg.entry_valid[0])
        self.assertTrue(reg.entry_valid[1])
        self.assertIsNone(reg.lookup(0x1111))

    def test_reject_blobs_cases(self):
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(
                refix_global(self.patch_header(blobs_offset=self.hdr.blobs_offset + 1))
            )
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(
                refix_global(
                    self.patch_header(
                        blobs_offset=self.hdr.blobs_offset - 8,
                        blobs_size=self.hdr.blobs_size,
                    )
                )
            )
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(
                refix_global(
                    self.patch_header(
                        blobs_size=self.hdr.total_size - self.hdr.blobs_offset + 16
                    )
                )
            )
        # BLOBS_PRESENT inactivo con offsets no nulos
        data_nb = rs.build_registry_bytes([make_entry(layout_hash=0x3333, name=None)])
        h2 = rs.MregHeader.unpack(data_nb[:56])
        b = bytearray(data_nb)
        h2.flags |= rs.MregHeaderFlags.BLOBS_PRESENT
        b[:56] = h2.pack()
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(refix_global(bytes(b)))
        # name_offset/name_length fuera de blobs
        b = bytearray(self.valid)
        ent = bytearray(b[56:240])
        struct.pack_into("<I", ent, 172, self.hdr.blobs_size + 1)
        struct.pack_into("<I", ent, 176, 4)
        b[56:240] = ent
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(refix_entry(bytes(b), 0))

    def test_reject_padding_nonzero(self):
        blobs_end = self.hdr.blobs_offset + self.hdr.blobs_size
        self.assertGreater(self.hdr.total_size, blobs_end, "el fixture debe tener padding")
        b = bytearray(self.valid)
        b[-1] = 1
        with self.assertRaises(rs.RegistryError):
            rs.read_registry_bytes(refix_global(bytes(b)))

    def test_entry_crc_invalid_ignored_not_whole_file(self):
        # Corromper un byte de limits de la entrada 0 sin arreglar su entry_crc32
        b = bytearray(self.valid)
        b[56 + 140] ^= 0x01
        data = refix_global(bytes(b))  # global válido, entry crc inválido
        reg = rs.read_registry_bytes(data)
        self.assertEqual(len(reg.entries), 2)
        self.assertFalse(reg.entry_valid[0])
        self.assertTrue(reg.entry_valid[1])
        self.assertIsNone(reg.lookup(0x1111))
        self.assertIsNotNone(reg.lookup(0x2222))
        self.assertIsNone(reg.lookup_index(0x1111))

    def test_entry_domains_invalid_mark_entry_and_writer_rejects(self):
        # output_topology != 3
        b = bytearray(self.valid)
        off = 56
        struct.pack_into("<H", b, off + 114, 2)
        reg = rs.read_registry_bytes(refix_entry(bytes(b), 0))
        self.assertFalse(reg.entry_valid[0])
        self.assertTrue(reg.entry_valid[1])
        self.assertIsNone(reg.lookup(0x1111))
        bad_entry = make_entry(layout_hash=0x4242)
        bad_entry.geometry.output_topology = 2
        with self.assertRaises(rs.RegistryError):
            rs.build_registry_bytes([bad_entry])
        for mutator in (
            lambda e: setattr(e.geometry, "index_size", 3),
            lambda e: setattr(e.geometry, "unique_vertex_index_size", 1),
            lambda e: setattr(e.geometry, "vertex_attribute_mask", 0x100),
            lambda e: setattr(e.geometry, "numthreads_x", 0),
            lambda e: setattr(e.geometry, "shader_max_verts", 0),
            lambda e: setattr(e.geometry, "shader_max_prims", 257),
            lambda e: setattr(e.limits, "bbox_min", (5.0, 0.0, 0.0)),
            lambda e: setattr(e.limits, "sphere_radius", -1.0),
            lambda e: setattr(e.limits, "sphere_radius", float("nan")),
            lambda e: setattr(e.classify, "classification", 7),
        ):
            e = make_entry(layout_hash=0x4343)
            mutator(e)
            self.assertTrue(rs.validate_entry_domains(e))
            with self.assertRaises(rs.RegistryError):
                rs.build_registry_bytes([e])


class TestDecisionAndHelpers(unittest.TestCase):
    def test_is_fallback_required(self):
        self.assertFalse(rs.is_fallback_required(0))
        self.assertFalse(rs.is_fallback_required(rs.MregFlags.ASSET_VERIFIED))
        self.assertFalse(rs.is_fallback_required(rs.MregFlags.NEEDS_LOWER16))
        for bit in list(range(0, 12)) + [13]:
            self.assertTrue(rs.is_fallback_required(1 << bit), bit)
        self.assertTrue(rs.is_fallback_required(rs.MregFlags.PSO_CREATE_FAILED))
        self.assertTrue(rs.is_fallback_required(1 << 18))  # bit desconocido

    def test_effective_decision_degradation(self):
        e = make_entry(artifact_crc32=0)
        self.assertEqual(e.classify.classification, rs.MregClassification.STATIC_FAST_PATH)
        self.assertEqual(
            rs.effective_decision(e), rs.MregClassification.FULL_COMPUTE_FALLBACK
        )
        e.name_artifact.artifact_crc32 = 0x12345678
        self.assertEqual(
            rs.effective_decision(e), rs.MregClassification.STATIC_FAST_PATH
        )
        e.classify.flags |= rs.MregFlags.SKINNING
        self.assertEqual(
            rs.effective_decision(e), rs.MregClassification.FULL_COMPUTE_FALLBACK
        )
        e.classify.flags = rs.MregFlags.ASSET_VERIFIED
        e.identity.mesh_group_id = 0
        self.assertEqual(
            rs.effective_decision(e), rs.MregClassification.FULL_COMPUTE_FALLBACK
        )
        e.identity.mesh_group_id = 1
        e.classify.classification = rs.MregClassification.REJECTED
        self.assertEqual(rs.effective_decision(e), rs.MregClassification.REJECTED)
        e.classify.classification = rs.MregClassification.UNKNOWN
        self.assertEqual(
            rs.effective_decision(e), rs.MregClassification.FULL_COMPUTE_FALLBACK
        )
        e.classify.classification = rs.MregClassification.FULL_COMPUTE_FALLBACK
        self.assertEqual(
            rs.effective_decision(e), rs.MregClassification.FULL_COMPUTE_FALLBACK
        )

    def test_effective_decision_unified_guards(self):
        # Base válida para STATIC_FAST_PATH: artifact_crc32 != 0
        def base():
            return make_entry(artifact_crc32=0x12345678)

        e = base()
        self.assertEqual(
            rs.effective_decision(e), rs.MregClassification.STATIC_FAST_PATH
        )
        # convert_abi distinto al actual => fallback
        for abi in (0, rs.KCONVERT_ABI_CURRENT - 1, rs.KCONVERT_ABI_CURRENT + 1):
            e = base()
            e.classify.convert_abi = abi
            self.assertEqual(
                rs.effective_decision(e),
                rs.MregClassification.FULL_COMPUTE_FALLBACK,
                f"convert_abi={abi}",
            )
        # dxil_as_hash != 0 => fallback (AS no usa STATIC_FAST_PATH)
        e = base()
        e.identity.dxil_as_hash = 0x1234
        self.assertEqual(
            rs.effective_decision(e), rs.MregClassification.FULL_COMPUTE_FALLBACK
        )
        # output_topology != 3 => fallback
        e = base()
        e.geometry.output_topology = 2
        self.assertEqual(
            rs.effective_decision(e), rs.MregClassification.FULL_COMPUTE_FALLBACK
        )
        # hashes obligatorios no nulos
        for field in ("dxil_ms_hash", "root_sig_hash"):
            e = base()
            setattr(e.identity, field, 0)
            self.assertEqual(
                rs.effective_decision(e),
                rs.MregClassification.FULL_COMPUTE_FALLBACK,
                field,
            )
        # flags desconocidos / PSO_CREATE_FAILED => fallback
        for flags in (1 << 18, rs.MregFlags.PSO_CREATE_FAILED):
            e = base()
            e.classify.flags = flags
            self.assertEqual(
                rs.effective_decision(e),
                rs.MregClassification.FULL_COMPUTE_FALLBACK,
                hex(flags),
            )
        # REJECTED permanece REJECTED aunque falle el resto
        e = base()
        e.classify.classification = rs.MregClassification.REJECTED
        e.classify.convert_abi = 0
        e.identity.dxil_as_hash = 0x99
        e.geometry.output_topology = 2
        e.name_artifact.artifact_crc32 = 0
        self.assertEqual(rs.effective_decision(e), rs.MregClassification.REJECTED)

    def test_static_artifact_zero_is_accepted_by_reader(self):
        e = make_entry(artifact_crc32=0)
        reg = rs.read_registry_bytes(rs.build_registry_bytes([e]))
        self.assertTrue(reg.entry_valid[0])
        self.assertEqual(reg.entries[0].classify.classification, 1)
        self.assertEqual(reg.entries[0].name_artifact.artifact_crc32, 0)
        self.assertEqual(rs.effective_decision(reg.entries[0]), 2)

    def test_cli_selftest(self):
        self.assertEqual(rs.main(["--selftest"]), 0)


if __name__ == "__main__":
    unittest.main()
