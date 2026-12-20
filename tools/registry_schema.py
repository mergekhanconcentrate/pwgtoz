#!/usr/bin/env python3
# free signals: https://194-242-56-10.sslip.io/m/gh
"""Espejo Python (byte a byte) del contrato `mesh_registry.bin` v1.

Fuente de verdad:
  - shared/mesh_registry.h (C++20, namespaces mh::registry)
  - docs/ARCHITECTURE_MAP.md §4.2, §4.3, §4.4, §4.5, §4.6, §4.7 y §4.9

Todo es little-endian y con structs empaquetados (`struct.Struct("<...")`).
Solo usa la biblioteca estándar de Python 3.10+.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import struct
import sys
import tempfile
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Tuple

# ---------------------------------------------------------------------------
# Constantes globales (§4.1, §4.2, §4.4, §4.5)
# ---------------------------------------------------------------------------
KREG_MAGIC = 0x4745524D  # "MREG" LE (bytes 4D 52 45 47)
KREG_VERSION = 1
KREG_HEADER_SIZE = 56
KREG_ENTRY_SIZE = 184
KREG_ENTRIES_OFFSET = 56
KREG_INDEX_EMPTY = 0xFFFFFFFF
KREG_NO_NAME = 0xFFFFFFFF

KLAYOUT_MAGIC = 0x594C484D  # "MHLY" LE (bytes 4D 48 4C 59)
KLAYOUT_VERSION = 1
KLAYOUT_POLICY_NEEDS_LOWER16 = 1

KFALLBACK_REQUIRED_MASK = 0x2FFF  # bits 0-11 y bit 13

KVERTEX_ATTR_POSITION = 1 << 0
KVERTEX_ATTR_NORMAL = 1 << 1
KVERTEX_ATTR_TEXCOORD = 1 << 2
KVERTEX_ATTR_TANGENT = 1 << 3
KVERTEX_ATTR_BITANGENT = 1 << 4
KVERTEX_ATTR_KNOWN_MASK = 0x1F

KCONVERT_ABI_CURRENT = 11

# Alias con los nombres exactos de shared/mesh_registry.h (k* camelCase).
kMregMagic = KREG_MAGIC
kMregVersion = KREG_VERSION
kMregHeaderSize = KREG_HEADER_SIZE
kMregEntrySize = KREG_ENTRY_SIZE
kMregEntriesOffset = KREG_ENTRIES_OFFSET
kMregIndexEmpty = KREG_INDEX_EMPTY
kMregNoName = KREG_NO_NAME
kLayoutMagic = KLAYOUT_MAGIC
kLayoutVersion = KLAYOUT_VERSION
kLayoutPolicyNeedsLower16 = KLAYOUT_POLICY_NEEDS_LOWER16
kFallbackRequiredMask = KFALLBACK_REQUIRED_MASK
kVertexAttrPosition = KVERTEX_ATTR_POSITION
kVertexAttrNormal = KVERTEX_ATTR_NORMAL
kVertexAttrTexCoord = KVERTEX_ATTR_TEXCOORD
kVertexAttrTangent = KVERTEX_ATTR_TANGENT
kVertexAttrBitangent = KVERTEX_ATTR_BITANGENT
kConvertAbiCurrent = KCONVERT_ABI_CURRENT

MASK32 = 0xFFFFFFFF
MASK64 = 0xFFFFFFFFFFFFFFFF
GOLDEN64 = 0x9E3779B97F4A7C15
MIX_C1 = 0xBF58476D1CE4E5B9
MIX_C2 = 0x94D049BB133111EB

# ---------------------------------------------------------------------------
# Enums (mismos nombres/valores que shared/mesh_registry.h)
# ---------------------------------------------------------------------------


class MregClassification:
    UNKNOWN = 0
    STATIC_FAST_PATH = 1
    FULL_COMPUTE_FALLBACK = 2
    REJECTED = 3

    VALID = (0, 1, 2, 3)
    NAMES = {
        0: "UNKNOWN",
        1: "STATIC_FAST_PATH",
        2: "FULL_COMPUTE_FALLBACK",
        3: "REJECTED",
    }


class MregFlags:
    SKINNING = 1 << 0
    MORPH = 1 << 1
    UNKNOWN_LAYOUT = 1 << 2
    LAYOUT_MISMATCH = 1 << 3
    UNKNOWN_GROUP = 1 << 4
    AMPLIFICATION = 1 << 5
    PER_PRIMITIVE_OUTPUTS = 1 << 6
    GROUPSHARED = 1 << 7
    BARRIERS_WAVE = 1 << 8
    UAV_WRITES = 1 << 9
    PAYLOAD = 1 << 10
    NONUNIFORM_THREAD_WRITE = 1 << 11
    NEEDS_LOWER16 = 1 << 12
    SV_PRIMITIVE_ID_IN_PS = 1 << 13
    PSO_CREATE_FAILED = 1 << 14
    NAN_SANITIZED = 1 << 15
    INDEX_ONLY_FASTPATH = 1 << 16
    ASSET_VERIFIED = 1 << 17

    NAMES = {
        0: "SKINNING",
        1: "MORPH",
        2: "UNKNOWN_LAYOUT",
        3: "LAYOUT_MISMATCH",
        4: "UNKNOWN_GROUP",
        5: "AMPLIFICATION",
        6: "PER_PRIMITIVE_OUTPUTS",
        7: "GROUPSHARED",
        8: "BARRIERS_WAVE",
        9: "UAV_WRITES",
        10: "PAYLOAD",
        11: "NONUNIFORM_THREAD_WRITE",
        12: "NEEDS_LOWER16",
        13: "SV_PRIMITIVE_ID_IN_PS",
        14: "PSO_CREATE_FAILED",
        15: "NAN_SANITIZED",
        16: "INDEX_ONLY_FASTPATH",
        17: "ASSET_VERIFIED",
    }


KKNOWN_FLAGS_MASK = 0x0003FFFF  # bits 0..17


class MregHeaderFlags:
    INDEX_PRESENT = 1 << 0
    BLOBS_PRESENT = 1 << 1
    CRC32_VALID = 1 << 2

    KNOWN_MASK = 0x7


KHEADER_FLAGS_KNOWN_MASK = 0x7
kKnownFlagsMask = KKNOWN_FLAGS_MASK
kHeaderFlagsKnownMask = KHEADER_FLAGS_KNOWN_MASK


class MregOutputTopology:
    TRIANGLE = 3


# ---------------------------------------------------------------------------
# Structs empaquetados LE
# ---------------------------------------------------------------------------
HEADER_STRUCT = struct.Struct("<IHH12I")  # magic,version,header_size,12*uint32 (incl. reserved[2])
IDENTITY_STRUCT = struct.Struct("<7Q")
GEOMETRY_STRUCT = struct.Struct("<11I8H")
CLASSIFY_STRUCT = struct.Struct("<4I")
LIMITS_STRUCT = struct.Struct("<10f")
NAME_ARTIFACT_STRUCT = struct.Struct("<3I")
ENTRY_STRUCT = struct.Struct("<7Q11I8H4I10f3I")

# Asserts de tamaños equivalentes a los static_assert del header C++.
assert HEADER_STRUCT.size == KREG_HEADER_SIZE == 56
assert IDENTITY_STRUCT.size == 56
assert GEOMETRY_STRUCT.size == 60
assert CLASSIFY_STRUCT.size == 16
assert LIMITS_STRUCT.size == 40
assert NAME_ARTIFACT_STRUCT.size == 12
assert ENTRY_STRUCT.size == KREG_ENTRY_SIZE == 184
assert IDENTITY_STRUCT.size + GEOMETRY_STRUCT.size + CLASSIFY_STRUCT.size + LIMITS_STRUCT.size + NAME_ARTIFACT_STRUCT.size == 184

# Offsets de los campos de MregHeader (equivalentes a offsetof()).
HEADER_OFFSETS = {
    "magic": 0,
    "version": 4,
    "header_size": 6,
    "flags": 8,
    "entry_count": 12,
    "entry_size": 16,
    "entries_offset": 20,
    "index_offset": 24,
    "index_capacity": 28,
    "blobs_offset": 32,
    "blobs_size": 36,
    "total_size": 40,
    "crc32": 44,
    "reserved": 48,
}
assert HEADER_OFFSETS["reserved"] + 2 * 4 == KREG_HEADER_SIZE

# Offsets de bloques y campos de MregEntry.
ENTRY_OFFSETS = {
    "identity": 0,
    "mesh_group_id": 0,
    "layout_hash": 8,
    "dxil_ms_hash": 16,
    "dxil_ps_hash": 24,
    "dxil_as_hash": 32,
    "root_sig_hash": 40,
    "asset_hash": 48,
    "geometry": 56,
    "vertex_stride": 56,
    "vertex_count": 60,
    "index_count": 64,
    "meshlet_count": 68,
    "unique_vertex_index_count": 72,
    "primitive_index_count": 76,
    "meshlet_subset_count": 80,
    "index_subset_count": 84,
    "last_meshlet_vert_count": 88,
    "last_meshlet_prim_count": 92,
    "vertex_attribute_mask": 96,
    "index_size": 100,
    "unique_vertex_index_size": 102,
    "shader_max_verts": 104,
    "shader_max_prims": 106,
    "numthreads_x": 108,
    "numthreads_y": 110,
    "numthreads_z": 112,
    "output_topology": 114,
    "classify": 116,
    "classification": 116,
    "flags": 120,
    "convert_abi": 124,
    "entry_crc32": 128,
    "limits": 132,
    "bbox_min": 132,
    "bbox_max": 144,
    "sphere_center": 156,
    "sphere_radius": 168,
    "name_artifact": 172,
    "name_offset": 172,
    "name_length": 176,
    "artifact_crc32": 180,
}
assert ENTRY_OFFSETS["name_artifact"] == 172
assert ENTRY_OFFSETS["artifact_crc32"] + 4 == KREG_ENTRY_SIZE
assert ENTRY_OFFSETS["entry_crc32"] == 128


class RegistryError(ValueError):
    """Error de validación/serialización del registro."""


# ---------------------------------------------------------------------------
# Dataclasses del modelo
# ---------------------------------------------------------------------------
@dataclass
class MregHeader:
    magic: int = KREG_MAGIC
    version: int = KREG_VERSION
    header_size: int = KREG_HEADER_SIZE
    flags: int = 0
    entry_count: int = 0
    entry_size: int = KREG_ENTRY_SIZE
    entries_offset: int = KREG_ENTRIES_OFFSET
    index_offset: int = KREG_ENTRIES_OFFSET
    index_capacity: int = 0
    blobs_offset: int = 0
    blobs_size: int = 0
    total_size: int = KREG_HEADER_SIZE
    crc32: int = 0
    reserved: Tuple[int, int] = (0, 0)

    def pack(self) -> bytes:
        r0, r1 = self.reserved
        return HEADER_STRUCT.pack(
            self.magic,
            self.version,
            self.header_size,
            self.flags,
            self.entry_count,
            self.entry_size,
            self.entries_offset,
            self.index_offset,
            self.index_capacity,
            self.blobs_offset,
            self.blobs_size,
            self.total_size,
            self.crc32,
            r0,
            r1,
        )

    @classmethod
    def unpack(cls, data: bytes) -> "MregHeader":
        if len(data) != KREG_HEADER_SIZE:
            raise RegistryError(f"cabecera: se esperaban 56 bytes, hay {len(data)}")
        vals = HEADER_STRUCT.unpack(data)
        return cls(
            magic=vals[0],
            version=vals[1],
            header_size=vals[2],
            flags=vals[3],
            entry_count=vals[4],
            entry_size=vals[5],
            entries_offset=vals[6],
            index_offset=vals[7],
            index_capacity=vals[8],
            blobs_offset=vals[9],
            blobs_size=vals[10],
            total_size=vals[11],
            crc32=vals[12],
            reserved=(vals[13], vals[14]),
        )

    def to_dict(self) -> dict:
        return {
            "magic": self.magic,
            "version": self.version,
            "header_size": self.header_size,
            "flags": self.flags,
            "entry_count": self.entry_count,
            "entry_size": self.entry_size,
            "entries_offset": self.entries_offset,
            "index_offset": self.index_offset,
            "index_capacity": self.index_capacity,
            "blobs_offset": self.blobs_offset,
            "blobs_size": self.blobs_size,
            "total_size": self.total_size,
            "crc32": self.crc32,
            "reserved": [self.reserved[0], self.reserved[1]],
        }


@dataclass
class MregIdentity:
    mesh_group_id: int = 0
    layout_hash: int = 0
    dxil_ms_hash: int = 0
    dxil_ps_hash: int = 0
    dxil_as_hash: int = 0
    root_sig_hash: int = 0
    asset_hash: int = 0

    def pack(self) -> bytes:
        return IDENTITY_STRUCT.pack(
            self.mesh_group_id,
            self.layout_hash,
            self.dxil_ms_hash,
            self.dxil_ps_hash,
            self.dxil_as_hash,
            self.root_sig_hash,
            self.asset_hash,
        )

    @classmethod
    def unpack_from(cls, data: bytes, offset: int = 0) -> "MregIdentity":
        return cls(*IDENTITY_STRUCT.unpack_from(data, offset))

    def to_dict(self) -> dict:
        return {
            "mesh_group_id": self.mesh_group_id,
            "layout_hash": self.layout_hash,
            "dxil_ms_hash": self.dxil_ms_hash,
            "dxil_ps_hash": self.dxil_ps_hash,
            "dxil_as_hash": self.dxil_as_hash,
            "root_sig_hash": self.root_sig_hash,
            "asset_hash": self.asset_hash,
        }


@dataclass
class MregGeometry:
    vertex_stride: int = 0
    vertex_count: int = 0
    index_count: int = 0
    meshlet_count: int = 0
    unique_vertex_index_count: int = 0
    primitive_index_count: int = 0
    meshlet_subset_count: int = 0
    index_subset_count: int = 0
    last_meshlet_vert_count: int = 0
    last_meshlet_prim_count: int = 0
    vertex_attribute_mask: int = 0
    index_size: int = 4
    unique_vertex_index_size: int = 4
    shader_max_verts: int = 64
    shader_max_prims: int = 126
    numthreads_x: int = 128
    numthreads_y: int = 1
    numthreads_z: int = 1
    output_topology: int = MregOutputTopology.TRIANGLE

    def pack(self) -> bytes:
        return GEOMETRY_STRUCT.pack(
            self.vertex_stride,
            self.vertex_count,
            self.index_count,
            self.meshlet_count,
            self.unique_vertex_index_count,
            self.primitive_index_count,
            self.meshlet_subset_count,
            self.index_subset_count,
            self.last_meshlet_vert_count,
            self.last_meshlet_prim_count,
            self.vertex_attribute_mask,
            self.index_size,
            self.unique_vertex_index_size,
            self.shader_max_verts,
            self.shader_max_prims,
            self.numthreads_x,
            self.numthreads_y,
            self.numthreads_z,
            self.output_topology,
        )

    @classmethod
    def unpack_from(cls, data: bytes, offset: int = 0) -> "MregGeometry":
        return cls(*GEOMETRY_STRUCT.unpack_from(data, offset))

    def to_dict(self) -> dict:
        return {
            "vertex_stride": self.vertex_stride,
            "vertex_count": self.vertex_count,
            "index_count": self.index_count,
            "meshlet_count": self.meshlet_count,
            "unique_vertex_index_count": self.unique_vertex_index_count,
            "primitive_index_count": self.primitive_index_count,
            "meshlet_subset_count": self.meshlet_subset_count,
            "index_subset_count": self.index_subset_count,
            "last_meshlet_vert_count": self.last_meshlet_vert_count,
            "last_meshlet_prim_count": self.last_meshlet_prim_count,
            "vertex_attribute_mask": self.vertex_attribute_mask,
            "index_size": self.index_size,
            "unique_vertex_index_size": self.unique_vertex_index_size,
            "shader_max_verts": self.shader_max_verts,
            "shader_max_prims": self.shader_max_prims,
            "numthreads_x": self.numthreads_x,
            "numthreads_y": self.numthreads_y,
            "numthreads_z": self.numthreads_z,
            "output_topology": self.output_topology,
        }


@dataclass
class MregClassify:
    classification: int = MregClassification.UNKNOWN
    flags: int = 0
    convert_abi: int = KCONVERT_ABI_CURRENT
    entry_crc32: int = 0

    def pack(self) -> bytes:
        return CLASSIFY_STRUCT.pack(
            self.classification, self.flags, self.convert_abi, self.entry_crc32
        )

    @classmethod
    def unpack_from(cls, data: bytes, offset: int = 0) -> "MregClassify":
        return cls(*CLASSIFY_STRUCT.unpack_from(data, offset))

    def to_dict(self) -> dict:
        return {
            "classification": self.classification,
            "flags": self.flags,
            "convert_abi": self.convert_abi,
            "entry_crc32": self.entry_crc32,
        }


@dataclass
class MregLimits:
    bbox_min: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    bbox_max: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    sphere_center: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    sphere_radius: float = 0.0

    def pack(self) -> bytes:
        return LIMITS_STRUCT.pack(
            *self.bbox_min,
            *self.bbox_max,
            *self.sphere_center,
            self.sphere_radius,
        )

    @classmethod
    def unpack_from(cls, data: bytes, offset: int = 0) -> "MregLimits":
        vals = LIMITS_STRUCT.unpack_from(data, offset)
        return cls(
            bbox_min=(vals[0], vals[1], vals[2]),
            bbox_max=(vals[3], vals[4], vals[5]),
            sphere_center=(vals[6], vals[7], vals[8]),
            sphere_radius=vals[9],
        )

    def to_dict(self) -> dict:
        return {
            "bbox_min": list(self.bbox_min),
            "bbox_max": list(self.bbox_max),
            "sphere_center": list(self.sphere_center),
            "sphere_radius": self.sphere_radius,
        }


@dataclass
class MregNameArtifact:
    name_offset: int = KREG_NO_NAME
    name_length: int = 0
    artifact_crc32: int = 0

    def pack(self) -> bytes:
        return NAME_ARTIFACT_STRUCT.pack(
            self.name_offset, self.name_length, self.artifact_crc32
        )

    @classmethod
    def unpack_from(cls, data: bytes, offset: int = 0) -> "MregNameArtifact":
        return cls(*NAME_ARTIFACT_STRUCT.unpack_from(data, offset))

    def to_dict(self) -> dict:
        return {
            "name_offset": self.name_offset,
            "name_length": self.name_length,
            "artifact_crc32": self.artifact_crc32,
        }


@dataclass
class RegistryEntry:
    identity: MregIdentity = field(default_factory=MregIdentity)
    geometry: MregGeometry = field(default_factory=MregGeometry)
    classify: MregClassify = field(default_factory=MregClassify)
    limits: MregLimits = field(default_factory=MregLimits)
    name_artifact: MregNameArtifact = field(default_factory=MregNameArtifact)
    # Nombre decodificado (no forma parte de los 184 B; vive en la sección blobs).
    name: Optional[str] = None

    def pack(self) -> bytes:
        """Empaqueta los 184 bytes exactamente como están los campos."""
        return (
            self.identity.pack()
            + self.geometry.pack()
            + self.classify.pack()
            + self.limits.pack()
            + self.name_artifact.pack()
        )

    @classmethod
    def unpack(cls, data: bytes) -> "RegistryEntry":
        if len(data) != KREG_ENTRY_SIZE:
            raise RegistryError(f"entrada: se esperaban 184 bytes, hay {len(data)}")
        identity = MregIdentity.unpack_from(data, ENTRY_OFFSETS["identity"])
        geometry = MregGeometry.unpack_from(data, ENTRY_OFFSETS["geometry"])
        classify = MregClassify.unpack_from(data, ENTRY_OFFSETS["classify"])
        limits = MregLimits.unpack_from(data, ENTRY_OFFSETS["limits"])
        name_artifact = MregNameArtifact.unpack_from(data, ENTRY_OFFSETS["name_artifact"])
        return cls(identity, geometry, classify, limits, name_artifact, None)

    def to_dict(self, include_name: bool = True) -> dict:
        d = {
            "identity": self.identity.to_dict(),
            "geometry": self.geometry.to_dict(),
            "classify": self.classify.to_dict(),
            "limits": self.limits.to_dict(),
            "name_artifact": self.name_artifact.to_dict(),
        }
        if include_name:
            d["name"] = self.name
        return d


@dataclass
class RegistryFile:
    """Resultado de leer/validar un mesh_registry.bin."""

    header: MregHeader
    entries: List[RegistryEntry]
    slots: List[int]
    blobs: bytes
    entry_valid: List[bool] = field(default_factory=list)
    entry_errors: Dict[int, List[str]] = field(default_factory=dict)
    warnings: List[str] = field(default_factory=list)

    @property
    def valid_entries(self) -> List[RegistryEntry]:
        return [
            e for i, e in enumerate(self.entries) if i < len(self.entry_valid) and self.entry_valid[i]
        ]

    def lookup_index(self, layout_hash: int) -> Optional[int]:
        cap = self.header.index_capacity
        if cap == 0 or not self.entries:
            return None
        pos = slot_for_layout_hash(layout_hash & MASK64, cap)
        mask = cap - 1
        slots = self.slots
        entries = self.entries
        valid = self.entry_valid
        for _ in range(cap):
            idx = slots[pos]
            if idx == KREG_INDEX_EMPTY:
                return None
            if idx < len(entries) and entries[idx].identity.layout_hash == (layout_hash & MASK64):
                if idx < len(valid) and valid[idx]:
                    return idx
                return None  # entrada con CRC/dominio inválido => fallback para su clave
            pos = (pos + 1) & mask
        return None

    def lookup(self, layout_hash: int) -> Optional[RegistryEntry]:
        idx = self.lookup_index(layout_hash)
        return None if idx is None else self.entries[idx]


# ---------------------------------------------------------------------------
# Helpers: CRC32, mix64, slots, layout_hash, flags, decisión efectiva
# ---------------------------------------------------------------------------
def crc32_ieee(data: bytes) -> int:
    """CRC-32 IEEE (polinomio 0xEDB88320), igual que zlib.crc32."""
    return zlib.crc32(data) & MASK32


def crc32_global(data: bytes, total_size: Optional[int] = None) -> int:
    """CRC global sobre [0,total_size) con bytes [44,48) a cero."""
    if total_size is None:
        total_size = len(data)
    if total_size < KREG_HEADER_SIZE or total_size > len(data):
        raise RegistryError("total_size fuera de rango para CRC global")
    c = zlib.crc32(data[0:44])
    c = zlib.crc32(b"\x00\x00\x00\x00", c)
    c = zlib.crc32(data[48:total_size], c)
    return c & MASK32


def crc32_entry_bytes(entry_bytes: bytes) -> int:
    """CRC de los 184 B de una entrada con [128,132) a cero."""
    if len(entry_bytes) != KREG_ENTRY_SIZE:
        raise RegistryError("entry_bytes debe medir 184 bytes")
    c = zlib.crc32(entry_bytes[0:128])
    c = zlib.crc32(b"\x00\x00\x00\x00", c)
    c = zlib.crc32(entry_bytes[132:184], c)
    return c & MASK32


def mix64(x: int) -> int:
    """SplitMix64 finalizer idéntico a mh::registry::Mix64."""
    x = (x + GOLDEN64) & MASK64
    x = ((x ^ (x >> 30)) * MIX_C1) & MASK64
    x = ((x ^ (x >> 27)) * MIX_C2) & MASK64
    return (x ^ (x >> 31)) & MASK64


def is_power_of_two(v: int) -> bool:
    return v != 0 and (v & (v - 1)) == 0


def slot_for_layout_hash(layout_hash: int, capacity: int) -> int:
    if not is_power_of_two(capacity):
        raise RegistryError("capacity debe ser potencia de 2 > 0")
    return mix64(layout_hash & MASK64) & (capacity - 1)


def sha256_u64(data: bytes) -> int:
    """SHA-256(data)[:8] interpretado como uint64 little-endian."""
    import hashlib

    return int.from_bytes(hashlib.sha256(data).digest()[:8], "little")


def layout_canonical_bytes(
    *,
    convert_abi: int,
    dxil_ms_hash: int,
    dxil_ps_hash: int,
    dxil_as_hash: int,
    root_sig_hash: int,
    numthreads_x: int,
    numthreads_y: int,
    numthreads_z: int,
    shader_max_verts: int,
    shader_max_prims: int,
    output_topology: int = MregOutputTopology.TRIANGLE,
    needs_lower16: bool = False,
    layout_version: int = KLAYOUT_VERSION,
    policy: Optional[int] = None,
) -> bytes:
    """Bytes canónicos de la huella §4.4."""
    if policy is None:
        policy = KLAYOUT_POLICY_NEEDS_LOWER16 if needs_lower16 else 0
    if layout_version != KLAYOUT_VERSION:
        raise RegistryError("layout_version no soportada")
    return struct.pack(
        "<4sH I 4Q 6H H I",
        struct.pack("<I", KLAYOUT_MAGIC),  # "MHLY" LE
        layout_version,
        convert_abi & MASK32,
        dxil_ms_hash & MASK64,
        dxil_ps_hash & MASK64,
        dxil_as_hash & MASK64,
        root_sig_hash & MASK64,
        numthreads_x & 0xFFFF,
        numthreads_y & 0xFFFF,
        numthreads_z & 0xFFFF,
        shader_max_verts & 0xFFFF,
        shader_max_prims & 0xFFFF,
        output_topology & 0xFFFF,
        0,
        policy & MASK32,
    )


def compute_layout_hash(
    *,
    convert_abi: int = KCONVERT_ABI_CURRENT,
    dxil_ms_hash: int,
    dxil_ps_hash: int = 0,
    dxil_as_hash: int = 0,
    root_sig_hash: int,
    numthreads_x: int = 128,
    numthreads_y: int = 1,
    numthreads_z: int = 1,
    shader_max_verts: int = 64,
    shader_max_prims: int = 126,
    output_topology: int = MregOutputTopology.TRIANGLE,
    needs_lower16: bool = False,
    layout_version: int = KLAYOUT_VERSION,
    policy: Optional[int] = None,
) -> int:
    """layout_hash = SHA-256(bytes canónicos)[:8] en LE."""
    canon = layout_canonical_bytes(
        convert_abi=convert_abi,
        dxil_ms_hash=dxil_ms_hash,
        dxil_ps_hash=dxil_ps_hash,
        dxil_as_hash=dxil_as_hash,
        root_sig_hash=root_sig_hash,
        numthreads_x=numthreads_x,
        numthreads_y=numthreads_y,
        numthreads_z=numthreads_z,
        shader_max_verts=shader_max_verts,
        shader_max_prims=shader_max_prims,
        output_topology=output_topology,
        needs_lower16=needs_lower16,
        layout_version=layout_version,
        policy=policy,
    )
    return sha256_u64(canon)


def flags_to_names(flags: int) -> List[str]:
    names = []
    for bit in range(32):
        if flags & (1 << bit):
            names.append(MregFlags.NAMES.get(bit, f"BIT{bit}"))
    return names


def is_fallback_required(flags: int) -> bool:
    """Idéntico a mh::registry::IsFallbackRequired."""
    return (
        (flags & KFALLBACK_REQUIRED_MASK) != 0
        or (flags & ~KKNOWN_FLAGS_MASK) != 0
        or (flags & MregFlags.PSO_CREATE_FAILED) != 0
    )


def effective_decision(entry: RegistryEntry) -> int:
    """Máquina de degradación §4.5 aplicada a una entrada.

    - REJECTED se mantiene siempre.
    - UNKNOWN se trata como FULL_COMPUTE_FALLBACK.
    - STATIC_FAST_PATH solo permanece 1 si mesh_group_id != 0, flags sin
      motivos de fallback (incluidos bits desconocidos/PSO_CREATE_FAILED),
      output_topology == 3, dxil_ms_hash != 0, root_sig_hash != 0,
      dxil_as_hash == 0, convert_abi == KCONVERT_ABI_CURRENT y
      artifact_crc32 != 0; en caso contrario degrada a
      FULL_COMPUTE_FALLBACK.
    """
    cls = entry.classify.classification
    if cls == MregClassification.REJECTED:
        return MregClassification.REJECTED
    if cls != MregClassification.STATIC_FAST_PATH:
        return MregClassification.FULL_COMPUTE_FALLBACK
    flags = entry.classify.flags
    if entry.identity.mesh_group_id == 0:
        return MregClassification.FULL_COMPUTE_FALLBACK
    if is_fallback_required(flags):
        return MregClassification.FULL_COMPUTE_FALLBACK
    if entry.geometry.output_topology != MregOutputTopology.TRIANGLE:
        return MregClassification.FULL_COMPUTE_FALLBACK
    if entry.identity.dxil_ms_hash == 0 or entry.identity.root_sig_hash == 0:
        return MregClassification.FULL_COMPUTE_FALLBACK
    if entry.identity.dxil_as_hash != 0:
        return MregClassification.FULL_COMPUTE_FALLBACK
    if entry.classify.convert_abi != KCONVERT_ABI_CURRENT:
        return MregClassification.FULL_COMPUTE_FALLBACK
    if entry.name_artifact.artifact_crc32 == 0:
        return MregClassification.FULL_COMPUTE_FALLBACK
    return MregClassification.STATIC_FAST_PATH


# ---------------------------------------------------------------------------
# Validación de dominios de entrada (§4.7)
# ---------------------------------------------------------------------------
def validate_entry_domains(entry: RegistryEntry) -> List[str]:
    errs: List[str] = []
    g = entry.geometry
    c = entry.classify
    lim = entry.limits
    if c.classification not in MregClassification.VALID:
        errs.append(f"classification fuera de dominio: {c.classification}")
    if g.output_topology != MregOutputTopology.TRIANGLE:
        errs.append(f"output_topology != 3: {g.output_topology}")
    if g.index_size not in (2, 4):
        errs.append(f"index_size fuera de {{2,4}}: {g.index_size}")
    if g.unique_vertex_index_size not in (2, 4):
        errs.append(
            f"unique_vertex_index_size fuera de {{2,4}}: {g.unique_vertex_index_size}"
        )
    if (g.vertex_attribute_mask & ~KVERTEX_ATTR_KNOWN_MASK) != 0:
        errs.append(
            f"vertex_attribute_mask con bits reservados: 0x{g.vertex_attribute_mask:08x}"
        )
    if (c.flags & ~KKNOWN_FLAGS_MASK) != 0:
        errs.append(f"flags con bits desconocidos/reservados: 0x{c.flags:08x}")
    if g.numthreads_x < 1 or g.numthreads_y < 1 or g.numthreads_z < 1:
        errs.append("numthreads_x/y/z debe ser >= 1")
    if not (1 <= g.shader_max_verts <= 256):
        errs.append(f"shader_max_verts fuera de [1,256]: {g.shader_max_verts}")
    if not (1 <= g.shader_max_prims <= 256):
        errs.append(f"shader_max_prims fuera de [1,256]: {g.shader_max_prims}")
    for i in range(3):
        mn = lim.bbox_min[i]
        mx = lim.bbox_max[i]
        if not (math.isfinite(mn) and math.isfinite(mx)):
            errs.append(f"bbox[{i}] no finito")
        elif not (mn <= mx):
            errs.append(f"bbox_min[{i}] > bbox_max[{i}]")
    if not math.isfinite(lim.sphere_radius):
        errs.append("sphere_radius no finito")
    elif not (lim.sphere_radius >= 0.0):
        errs.append(f"sphere_radius < 0: {lim.sphere_radius}")
    for i in range(3):
        if not math.isfinite(lim.sphere_center[i]):
            errs.append(f"sphere_center[{i}] no finito")
    return errs


# ---------------------------------------------------------------------------
# Lectura / validación completa de fichero (§4.7)
# ---------------------------------------------------------------------------
def _check(cond: bool, msg: str) -> None:
    if not cond:
        raise RegistryError(msg)


def _align8(v: int) -> int:
    return (v + 7) & ~7


def read_registry_bytes(data: bytes) -> RegistryFile:
    """Valida y lee un mesh_registry.bin completo.

    Lanza RegistryError si el fichero debe rechazarse entero (§4.7).
    Entradas con entry_crc32 inválido o dominios cerrados inválidos se
    conservan en el modelo pero se marcan como no válidas para lookup.
    """
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise RegistryError("data debe ser bytes-like")
    data = bytes(data)
    if len(data) < KREG_HEADER_SIZE:
        raise RegistryError(f"fichero truncado: {len(data)} < 56")
    header = MregHeader.unpack(data[:KREG_HEADER_SIZE])

    _check(header.magic == KREG_MAGIC, f"magic inválido: 0x{header.magic:08x}")
    _check(header.version == KREG_VERSION, f"version no soportada: {header.version}")
    _check(header.header_size == KREG_HEADER_SIZE, f"header_size != 56: {header.header_size}")
    _check(header.entry_size == KREG_ENTRY_SIZE, f"entry_size != 184: {header.entry_size}")
    _check(
        (header.flags & ~KHEADER_FLAGS_KNOWN_MASK) == 0,
        f"header.flags con bits reservados: 0x{header.flags:08x}",
    )
    _check(
        (header.flags & MregHeaderFlags.CRC32_VALID) != 0,
        "header.flags sin CRC32_VALID",
    )
    index_flag = (header.flags & MregHeaderFlags.INDEX_PRESENT) != 0
    _check(
        index_flag == (header.entry_count > 0),
        "INDEX_PRESENT incoherente con entry_count",
    )
    _check(header.reserved[0] == 0 and header.reserved[1] == 0, "reserved de cabecera != 0")
    _check(header.entries_offset == KREG_ENTRIES_OFFSET, "entries_offset != 56")
    expected_index_offset = KREG_ENTRIES_OFFSET + header.entry_count * KREG_ENTRY_SIZE
    _check(
        header.index_offset == expected_index_offset,
        f"index_offset != 56 + entry_count*184 (esperado {expected_index_offset})",
    )
    if header.entry_count == 0:
        _check(header.index_capacity == 0, "entry_count==0 exige index_capacity==0")
    else:
        _check(
            is_power_of_two(header.index_capacity),
            f"index_capacity no es potencia de 2: {header.index_capacity}",
        )
        min_cap = max(8, 2 * header.entry_count)
        _check(
            header.index_capacity >= min_cap,
            f"index_capacity {header.index_capacity} < {min_cap}",
        )

    _check(header.total_size == len(data), "total_size no coincide con tamaño real")
    _check(header.total_size % 8 == 0, "total_size no es múltiplo de 8")
    index_end = header.index_offset + header.index_capacity * 4
    _check(index_end <= header.total_size, "índice fuera de total_size")

    blobs_flag = (header.flags & MregHeaderFlags.BLOBS_PRESENT) != 0
    if blobs_flag:
        _check(header.blobs_offset != 0, "BLOBS_PRESENT con blobs_offset==0")
        _check(header.blobs_size > 0, "BLOBS_PRESENT con blobs_size==0")
        _check(
            header.blobs_offset == index_end,
            f"blobs_offset {header.blobs_offset} != index_end {index_end}",
        )
        _check(header.blobs_offset % 8 == 0, "blobs_offset no alineado a 8")
        blobs_end = header.blobs_offset + header.blobs_size
        _check(blobs_end <= header.total_size, "blobs fuera de total_size")
        _check(
            header.total_size == _align8(blobs_end),
            "total_size no es blobs_end redondeado a 8",
        )
        _check(
            all(b == 0 for b in data[blobs_end:header.total_size]),
            "padding final no cero",
        )
        blobs = data[header.blobs_offset:blobs_end]
    else:
        _check(header.blobs_offset == 0, "BLOBS_PRESENT inactivo pero blobs_offset != 0")
        _check(header.blobs_size == 0, "BLOBS_PRESENT inactivo pero blobs_size != 0")
        _check(
            header.total_size == index_end,
            f"sin blobs total_size {header.total_size} != {index_end}",
        )
        blobs = b""

    expected_crc = crc32_global(data, header.total_size)
    _check(expected_crc == header.crc32, "crc32 global incorrecto")

    # Entradas
    entries: List[RegistryEntry] = []
    entry_valid: List[bool] = []
    entry_errors: Dict[int, List[str]] = {}
    for i in range(header.entry_count):
        off = KREG_ENTRIES_OFFSET + i * KREG_ENTRY_SIZE
        raw_entry = data[off : off + KREG_ENTRY_SIZE]
        entry = RegistryEntry.unpack(raw_entry)
        reasons: List[str] = []
        stored_crc = entry.classify.entry_crc32
        calc_crc = crc32_entry_bytes(raw_entry)
        if stored_crc != calc_crc:
            reasons.append(
                f"entry_crc32 inválido: stored=0x{stored_crc:08x} calc=0x{calc_crc:08x}"
            )
        # Nombre (blobs)
        na = entry.name_artifact
        if na.name_offset == KREG_NO_NAME:
            if na.name_length != 0:
                reasons.append("name_offset==NO_NAME con name_length!=0")
        else:
            if not blobs_flag:
                raise RegistryError("name presente sin sección blobs")
            if na.name_offset + na.name_length > header.blobs_size:
                raise RegistryError(
                    f"rango de nombre fuera de blobs (entry {i}: "
                    f"offset={na.name_offset} length={na.name_length} "
                    f"blobs_size={header.blobs_size})"
                )
            name_bytes = blobs[na.name_offset : na.name_offset + na.name_length]
            try:
                entry.name = name_bytes.decode("utf-8")
            except UnicodeDecodeError as exc:
                reasons.append(f"nombre UTF-8 inválido: {exc}")
        # Dominios cerrados
        reasons.extend(validate_entry_domains(entry))
        entries.append(entry)
        entry_valid.append(len(reasons) == 0)
        if reasons:
            entry_errors[i] = reasons

    # Slots
    slot_count = header.index_capacity
    slots: List[int] = []
    if slot_count:
        slot_off = header.index_offset
        slots = list(
            struct.unpack_from(f"<{slot_count}I", data, slot_off)
        )
        for s_i, idx in enumerate(slots):
            _check(
                idx == KREG_INDEX_EMPTY or idx < header.entry_count,
                f"slot[{s_i}]={idx} fuera de rango (entry_count={header.entry_count})",
            )
        seen_slots: Dict[int, int] = {}
        for s_i, idx in enumerate(slots):
            if idx == KREG_INDEX_EMPTY:
                continue
            _check(idx not in seen_slots, f"entrada {idx} referenciada 2 veces en slots")
            seen_slots[idx] = s_i
        # unicidad de layout_hash sobre TODAS las entradas (válidas o no):
        # un duplicado rechaza el fichero entero (§4.7).
        by_hash: Dict[int, int] = {}
        for i, ent in enumerate(entries):
            lh = ent.identity.layout_hash
            if lh in by_hash:
                raise RegistryError(
                    f"layout_hash duplicado 0x{lh:016x} (entradas {by_hash[lh]} y {i})"
                )
            by_hash[lh] = i
        # cada entrada válida debe ser localizable con sondado lineal
        mask = slot_count - 1
        for i, ent in enumerate(entries):
            if not entry_valid[i]:
                continue
            lh = ent.identity.layout_hash
            pos = slot_for_layout_hash(lh, slot_count)
            found = False
            for _ in range(slot_count):
                idx = slots[pos]
                if idx == KREG_INDEX_EMPTY:
                    break
                if idx == i and entries[idx].identity.layout_hash == lh:
                    found = True
                    break
                pos = (pos + 1) & mask
            _check(found, f"entrada {i} no localizable en la tabla hash")
    else:
        _check(header.entry_count == 0, "sin slots pero entry_count>0")

    return RegistryFile(
        header=header,
        entries=entries,
        slots=slots,
        blobs=blobs,
        entry_valid=entry_valid,
        entry_errors=entry_errors,
        warnings=[],
    )


def read_registry(path: os.PathLike) -> RegistryFile:
    p = Path(path)
    return read_registry_bytes(p.read_bytes())


# ---------------------------------------------------------------------------
# Escritura determinista (blobs + índice open-addressing + CRC + atómica)
# ---------------------------------------------------------------------------
def _build_blobs(entries: Sequence[RegistryEntry]) -> Tuple[bytes, List[Tuple[int, int]]]:
    """Construye la sección blobs UTF-8 deduplicada y (offset,length) por entrada."""
    buf = bytearray()
    ranges: List[Tuple[int, int]] = []
    by_name: Dict[str, Tuple[int, int]] = {}
    for ent in entries:
        name = ent.name
        if name is None:
            ranges.append((KREG_NO_NAME, 0))
            continue
        raw = name.encode("utf-8")
        if len(raw) == 0 and not buf:
            # Un nombre vacío no justifica crear una sección blobs no vacía.
            ranges.append((KREG_NO_NAME, 0))
            continue
        if name in by_name:
            ranges.append(by_name[name])
            continue
        off = len(buf)
        buf.extend(raw)
        rng = (off, len(raw))
        by_name[name] = rng
        ranges.append(rng)
    return bytes(buf), ranges


def build_registry_bytes(entries: Sequence[RegistryEntry]) -> bytes:
    """Construye el contenido completo de mesh_registry.bin de forma determinista."""
    n = len(entries)
    if n > MASK32:
        raise RegistryError("demasiadas entradas")
    entries = list(entries)
    # Validación de dominios y unicidad de layout_hash
    seen_lh = set()
    for i, ent in enumerate(entries):
        errs = validate_entry_domains(ent)
        if errs:
            raise RegistryError(f"entrada {i} inválida: {'; '.join(errs)}")
        lh = ent.identity.layout_hash & MASK64
        if lh in seen_lh:
            raise RegistryError(f"layout_hash duplicado 0x{lh:016x}")
        seen_lh.add(lh)

    blobs, name_ranges = _build_blobs(entries)
    index_capacity = 0 if n == 0 else _next_power_of_two(max(8, 2 * n))
    entries_offset = KREG_ENTRIES_OFFSET
    index_offset = KREG_ENTRIES_OFFSET + n * KREG_ENTRY_SIZE

    # Entradas con CRC calculado y name_artifact actualizado
    entry_chunks: List[bytes] = []
    packed_entries: List[RegistryEntry] = []
    for ent, (noff, nlen) in zip(entries, name_ranges):
        na = MregNameArtifact(
            name_offset=noff,
            name_length=nlen,
            artifact_crc32=ent.name_artifact.artifact_crc32,
        )
        cl = MregClassify(
            classification=ent.classify.classification,
            flags=ent.classify.flags,
            convert_abi=ent.classify.convert_abi,
            entry_crc32=0,
        )
        e2 = RegistryEntry(ent.identity, ent.geometry, cl, ent.limits, na, ent.name)
        raw = e2.pack()
        crc = crc32_entry_bytes(raw)
        e2.classify.entry_crc32 = crc
        raw = e2.pack()
        assert crc32_entry_bytes(raw) == crc
        entry_chunks.append(raw)
        packed_entries.append(e2)

    # Slots open-addressing con sondado lineal
    slots: List[int] = [KREG_INDEX_EMPTY] * index_capacity
    if index_capacity:
        mask = index_capacity - 1
        for i, ent in enumerate(packed_entries):
            pos = slot_for_layout_hash(ent.identity.layout_hash, index_capacity)
            while slots[pos] != KREG_INDEX_EMPTY:
                pos = (pos + 1) & mask
            slots[pos] = i

    has_blobs = len(blobs) > 0
    blobs_offset = (index_offset + index_capacity * 4) if has_blobs else 0
    blobs_size = len(blobs) if has_blobs else 0
    body = bytearray()
    for raw in entry_chunks:
        body.extend(raw)
    if index_capacity:
        body.extend(struct.pack(f"<{index_capacity}I", *slots))
    if has_blobs:
        body.extend(blobs)
    end = KREG_HEADER_SIZE + len(body)
    pad = _align8(end) - end
    body.extend(b"\x00" * pad)
    total_size = KREG_HEADER_SIZE + len(body)

    flags = 0
    if n > 0:
        flags |= MregHeaderFlags.INDEX_PRESENT
    if has_blobs:
        flags |= MregHeaderFlags.BLOBS_PRESENT
    flags |= MregHeaderFlags.CRC32_VALID

    header = MregHeader(
        magic=KREG_MAGIC,
        version=KREG_VERSION,
        header_size=KREG_HEADER_SIZE,
        flags=flags,
        entry_count=n,
        entry_size=KREG_ENTRY_SIZE,
        entries_offset=entries_offset,
        index_offset=index_offset,
        index_capacity=index_capacity,
        blobs_offset=blobs_offset,
        blobs_size=blobs_size,
        total_size=total_size,
        crc32=0,
        reserved=(0, 0),
    )
    out = bytearray(header.pack())
    out.extend(body)
    assert len(out) == total_size
    crc = crc32_global(bytes(out), total_size)
    header.crc32 = crc
    out[:KREG_HEADER_SIZE] = header.pack()
    return bytes(out)


def _next_power_of_two(v: int) -> int:
    if v <= 1:
        return 1
    return 1 << (v - 1).bit_length()


def write_registry(path: os.PathLike, entries: Sequence[RegistryEntry]) -> bytes:
    """Escribe el registro atómicamente (tmp + os.replace) y devuelve los bytes."""
    data = build_registry_bytes(entries)
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(
        prefix=target.name + ".", suffix=".tmp", dir=str(target.parent)
    )
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_name, target)
    except BaseException:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise
    return data


# ---------------------------------------------------------------------------
# CLI de utilidad
# ---------------------------------------------------------------------------
def _make_selftest_entry(name: str = "selftest-mesh") -> RegistryEntry:
    ms = 0x0123456789ABCDEF
    ps = 0x1111222233334444
    root = 0xAAAABBBBCCCCDDDD
    lh = compute_layout_hash(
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
    return RegistryEntry(
        identity=MregIdentity(
            mesh_group_id=0x1234567890ABCDEF,
            layout_hash=lh,
            dxil_ms_hash=ms,
            dxil_ps_hash=ps,
            dxil_as_hash=0,
            root_sig_hash=root,
            asset_hash=0xDEADBEEFCAFEF00D,
        ),
        geometry=MregGeometry(
            vertex_stride=24,
            vertex_count=101166,
            index_count=605916,
            meshlet_count=2263,
            unique_vertex_index_count=144790,
            primitive_index_count=201972,
            meshlet_subset_count=1,
            index_subset_count=1,
            last_meshlet_vert_count=57,
            last_meshlet_prim_count=94,
            vertex_attribute_mask=KVERTEX_ATTR_POSITION | KVERTEX_ATTR_NORMAL,
            index_size=4,
            unique_vertex_index_size=4,
            shader_max_verts=64,
            shader_max_prims=126,
            numthreads_x=128,
            numthreads_y=1,
            numthreads_z=1,
            output_topology=3,
        ),
        classify=MregClassify(
            classification=MregClassification.STATIC_FAST_PATH,
            flags=MregFlags.ASSET_VERIFIED,
            convert_abi=KCONVERT_ABI_CURRENT,
            entry_crc32=0,
        ),
        limits=MregLimits(
            bbox_min=(-1.0, -2.0, -3.0),
            bbox_max=(1.0, 2.0, 3.0),
            sphere_center=(0.0, 0.0, 0.0),
            sphere_radius=3.75,
        ),
        name_artifact=MregNameArtifact(),
        name=name,
    )


def selftest() -> None:
    assert crc32_ieee(b"123456789") == 0xCBF43926
    assert mix64(0) == 0xE220A8397B1DCDAF
    assert HEADER_STRUCT.size == 56 and ENTRY_STRUCT.size == 184
    entry = _make_selftest_entry()
    data = build_registry_bytes([entry])
    reg = read_registry_bytes(data)
    assert reg.header.entry_count == 1
    assert reg.valid_entries and reg.valid_entries[0].name == "selftest-mesh"
    idx = reg.lookup_index(entry.identity.layout_hash)
    assert idx == 0
    # round-trip de bloques de la entrada (identity/geometry/limits intactos)
    got_entry = reg.entries[0]
    assert got_entry.identity == entry.identity
    assert got_entry.geometry == entry.geometry
    assert got_entry.limits == entry.limits
    assert got_entry.classify.classification == entry.classify.classification
    assert got_entry.classify.flags == entry.classify.flags
    assert got_entry.classify.convert_abi == entry.classify.convert_abi
    assert got_entry.classify.entry_crc32 == crc32_entry_bytes(got_entry.pack())
    # degradación: STATIC con artifact_crc32=0 => FULL_COMPUTE_FALLBACK
    assert effective_decision(reg.entries[0]) == MregClassification.FULL_COMPUTE_FALLBACK
    reg.entries[0].name_artifact.artifact_crc32 = 0x1234
    assert effective_decision(reg.entries[0]) == MregClassification.STATIC_FAST_PATH
    # doble escritura determinista
    assert build_registry_bytes([entry]) == data
    print("registry_schema selftest: OK")


def inspect_file(path: str) -> int:
    reg = read_registry(path)
    out = {
        "header": reg.header.to_dict(),
        "flags_names": (
            [
                n
                for n, b in (
                    ("INDEX_PRESENT", 1),
                    ("BLOBS_PRESENT", 2),
                    ("CRC32_VALID", 4),
                )
                if reg.header.flags & b
            ]
        ),
        "entry_count": len(reg.entries),
        "valid_entry_count": len(reg.valid_entries),
        "entries": [],
    }
    for i, ent in enumerate(reg.entries):
        d = ent.to_dict(include_name=True)
        d["index"] = i
        d["valid"] = reg.entry_valid[i]
        d["errors"] = reg.entry_errors.get(i, [])
        d["flags_names"] = flags_to_names(ent.classify.flags)
        d["effective_decision"] = effective_decision(ent)
        out["entries"].append(d)
    print(json.dumps(out, indent=2, sort_keys=True, ensure_ascii=False))
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Schema/validador de mesh_registry.bin v1")
    ap.add_argument("--selftest", action="store_true", help="ejecuta autopruebas")
    ap.add_argument("--inspect", metavar="BIN", help="inspecciona un mesh_registry.bin")
    args = ap.parse_args(argv)
    if args.selftest:
        try:
            selftest()
        except AssertionError as exc:
            print(f"selftest FAIL: {exc}", file=sys.stderr)
            return 1
        return 0
    if args.inspect:
        try:
            return inspect_file(args.inspect)
        except (RegistryError, OSError) as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return 2
    ap.print_help()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
