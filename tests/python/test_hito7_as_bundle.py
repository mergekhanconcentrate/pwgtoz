"""Hito 7 Fase 3: pruebas Python para metadatos de bundle AS+MS (reserved[0..2])
y validacion de artefactos reales generados por MeshletCull y DynamicLOD si estan
presentes en build/samples_validation/run/.
"""

import pathlib
import struct
import unittest
import zlib

META_MAGIC = 0x544D484D  # "MHMT" LE
META_SIZE = 208
ROOT = pathlib.Path(__file__).resolve().parents[2]


def parse_meta(data: bytes) -> dict:
    assert len(data) == META_SIZE
    magic, version, hdr_sz, abi, res0 = struct.unpack_from("<IHHII", data, 0)
    layout_hash, mgid, ms_h, ps_h, as_h, rs_h = struct.unpack_from("<QQQQQQ", data, 16)
    bundle_crc, as_cs_size, as_cs_crc, as_payload = struct.unpack_from("<IIII", data, 192)
    return {
        "magic": magic,
        "version": version,
        "header_size": hdr_sz,
        "convert_abi": abi,
        "reserved0": res0,
        "layout_hash": layout_hash,
        "mesh_group_id": mgid,
        "dxil_ms_hash": ms_h,
        "dxil_ps_hash": ps_h,
        "dxil_as_hash": as_h,
        "root_sig_hash": rs_h,
        "bundle_crc32": bundle_crc,
        "as_cs_size": as_cs_size,
        "as_cs_crc32": as_cs_crc,
        "as_payload_bytes": as_payload,
    }


def compute_bundle_crc(meta_bytes: bytes, parts: list[bytes]) -> int:
    buf = bytearray(meta_bytes)
    struct.pack_into("<I", buf, 192, 0)
    crc = zlib.crc32(bytes(buf))
    for p in parts:
        if p:
            crc = zlib.crc32(p, crc)
    return crc & 0xFFFFFFFF


class TestHito7AsBundle(unittest.TestCase):
    def test_synthetic_as_bundle_crc_includes_as_cs(self):
        meta = bytearray(META_SIZE)
        as_cs = b"DXBC_AS_CS_TEST_BLOB"
        struct.pack_into("<IHHII", meta, 0, META_MAGIC, 1, META_SIZE, 11, 0)
        struct.pack_into("<Q", meta, 48, 0xDEADBEEFCAFEBABE)  # dxil_as_hash
        struct.pack_into("<III", meta, 196, len(as_cs), zlib.crc32(as_cs) & 0xFFFFFFFF, 128)
        fb_cs = b"FB_CS"
        fb_vs = b"FB_VS"
        crc = compute_bundle_crc(bytes(meta), [fb_cs, fb_vs, as_cs])
        struct.pack_into("<I", meta, 192, crc)
        parsed = parse_meta(bytes(meta))
        self.assertEqual(parsed["magic"], META_MAGIC)
        self.assertEqual(parsed["as_cs_size"], len(as_cs))
        self.assertEqual(parsed["as_payload_bytes"], 128)
        self.assertEqual(parsed["bundle_crc32"], crc)
        # Cambiar as_cs invalida el CRC del bundle
        self.assertNotEqual(compute_bundle_crc(bytes(meta), [fb_cs, fb_vs, b"TAMPERED"]), crc)

    def test_real_sample_as_bundles_if_present(self):
        checked = 0
        for sample in ("MeshletCull", "DynamicLOD"):
            base = ROOT / "build" / "samples_validation" / "run" / sample / "cache"
            cache_dir = base / "translated" / "v11"
            if not cache_dir.exists():
                cache_dir = base / "v11"
            if not cache_dir.exists():
                continue
            for bundle_dir in sorted(cache_dir.iterdir()):
                meta_path = bundle_dir / "meta.bin"
                if not meta_path.is_file():
                    continue
                raw = meta_path.read_bytes()
                m = parse_meta(raw)
                self.assertEqual(m["magic"], META_MAGIC)
                self.assertEqual(m["reserved0"], 0)
                if m["dxil_as_hash"] != 0:
                    as_path = bundle_dir / "as_cs.dxil"
                    self.assertTrue(as_path.is_file(), f"missing as_cs.dxil in {bundle_dir}")
                    as_bytes = as_path.read_bytes()
                    self.assertEqual(len(as_bytes), m["as_cs_size"])
                    self.assertEqual(zlib.crc32(as_bytes) & 0xFFFFFFFF, m["as_cs_crc32"])
                    self.assertGreater(m["as_payload_bytes"], 0)
                    self.assertLessEqual(m["as_payload_bytes"], 16384)
                    parts = []
                    for name in ("fast_cs.dxil", "fast_vs.dxil", "fallback_cs.dxil", "fallback_vs.dxil", "as_cs.dxil"):
                        p = bundle_dir / name
                        if p.is_file():
                            parts.append(p.read_bytes())
                    self.assertEqual(compute_bundle_crc(raw, parts), m["bundle_crc32"])
                    checked += 1
        # Si los samples ya se ejecutaron en este repo, debe haberse validado al menos 2 bundles AS.
        if (ROOT / "build" / "samples_validation" / "run" / "MeshletCull" / "cache").exists():
            self.assertGreaterEqual(checked, 2)


if __name__ == "__main__":
    unittest.main()
