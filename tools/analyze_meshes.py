#!/usr/bin/env python3
"""Analizador offline de assets MSHL v0, logs capture.jsonl y bundles convertidos.

Uso:
  python tools/analyze_meshes.py --out-dir <dir> [--assets-root <dir>] [--logs <jsonl>]
                                 [--cache-root <dir>]

Sin ``--cache-root`` el comportamiento es el de siempre: ``artifact_crc32 = 0``
y el runtime degrada ``STATIC_FAST_PATH`` a ``FULL_COMPUTE_FALLBACK``.

Con ``--cache-root <dir>`` (normalmente ``<logs>/cache/translated`` o
``cache/translated``), tras generar cada entrada se busca el bundle
``<cache-root>/v<convert_abi>/<layout_hash_hex16>/`` (contrato en
``docs/HITO3_CONTRACT.md`` §1: ``meta.bin`` 208 B LE + artefactos
``fast_cs.dxil``, ``fast_vs.dxil``, ``fallback_cs.dxil``, ``fallback_vs.dxil``
+ ``bundle.crc32``). Si el bundle es válido y coherente con el ``layout_hash``,
la identidad y la geometría de la entrada:

  * ``entry.name_artifact.artifact_crc32`` = ``meta.bin.bundle_crc32`` (CRC-32
    IEEE de ``meta.bin`` con ``bundle_crc32=0`` ‖ artefactos en orden).
  * Si la variante FAST está disponible (``flags & AVAILABLE`` e
    ``INDEX_ONLY``) se añade ``INDEX_ONLY_FASTPATH`` (bit 16) y se mapean
    ``NAN_SANITIZED`` / ``NEEDS_LOWER16`` desde los flags de variante.
  * ``entry.geometry.vertex_stride`` se sincroniza con ``meta.bin``: 0 si
    FAST (AVAILABLE|INDEX_ONLY, ruta VS mode/index-only), o
    ``meta.fallback.vertex_bytes`` si solo hay variante FALLBACK disponible;
    0 provisional si no hay ninguna variante aplicable.
  * ``entry_crc32`` y el CRC global se recalculan al escribir el registro.

Si el bundle falta, está corrupto o no coincide se deja ``artifact_crc32 = 0``
(fail-safe) y se registra un warning en ``mesh_report.json``.

Ejemplo para habilitar la ruta FAST en el flujo normal (Hito 4 ``mesh_warmer``
automatizará la conversión + este análisis):

  python tools/analyze_meshes.py --assets-root <assets> --logs logs/capture.jsonl \\
      --cache-root cache/translated --out-dir logs

Genera:
  <out-dir>/mesh_registry.bin   (contrato v1, validado por tools/registry_schema.py)
  <out-dir>/mesh_report.json    (informe determinista, claves ordenadas)

Solo biblioteca estándar. La carpeta de assets se abre en modo solo lectura.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import struct
import sys
import tempfile
import zlib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple

# Import local (tools/ está en sys.path cuando se ejecuta como script)
_TOOLS_DIR = Path(__file__).resolve().parent
if str(_TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(_TOOLS_DIR))

import registry_schema as rs  # noqa: E402

REPO_ROOT = _TOOLS_DIR.parent

# ---------------------------------------------------------------------------
# Formato MSHL v0 (docs/ARCHITECTURE_MAP.md §3.4; Model.cpp / Export.cpp)
# ---------------------------------------------------------------------------
MSHL_PROLOG = 0x4D53484C  # 'MSHL' multichar C++ => LE bytes 4C 48 53 4D
MSHL_VERSION = 0

FILE_HEADER_STRUCT = struct.Struct("<6I")  # 24 B
MESH_HEADER_STRUCT = struct.Struct("<12I")  # 48 B
ACCESSOR_STRUCT = struct.Struct("<5I")  # 20 B
BUFFER_VIEW_STRUCT = struct.Struct("<2I")  # 8 B
MESHLET_STRUCT = struct.Struct("<4I")  # 16 B
SUBSET_STRUCT = struct.Struct("<2I")  # 8 B
CULL_DATA_SIZE = 24
ATTR_COUNT = 5

ATTR_NAMES = ["POSITION", "NORMAL", "TEXCOORD", "TANGENT", "BITANGENT"]
ATTR_SIZES = [12, 12, 8, 12, 12]  # bytes por vértice (Model.cpp c_sizeMap)
ATTR_FLAG_BITS = [
    rs.KVERTEX_ATTR_POSITION,
    rs.KVERTEX_ATTR_NORMAL,
    rs.KVERTEX_ATTR_TEXCOORD,
    rs.KVERTEX_ATTR_TANGENT,
    rs.KVERTEX_ATTR_BITANGENT,
]

DEFAULT_SHADER_MAX_VERTS = 64
DEFAULT_SHADER_MAX_PRIMS = 126
DEFAULT_NUMTHREADS = (128, 1, 1)
DEFAULT_OUTPUT_TOPOLOGY = rs.MregOutputTopology.TRIANGLE

# Root signature canónica documentada del sample MeshletRender
# (MeshletRender/MeshletMS.hlsl: CBV(b0), RootConstants(b1,2), SRV(t0..t3);
#  sin static samplers ni flags). NO es una firma COM inventada: es la
#  descripción textual canónica usada solo para hashes sintéticos offline.
ROOT_SIG_CANONICAL_TEXT = (
    "MHRT|CBV(b0)|RootConstants(b1,num32bitconstants=2)|"
    "SRV(t0)|SRV(t1)|SRV(t2)|SRV(t3)|StaticSamplers=0|Flags=0"
)


class MshlError(Exception):
    pass


def f32(v: float) -> float:
    """Cuantiza a float32 y devuelve el float Python exactamente representable."""
    return struct.unpack("<f", struct.pack("<f", float(v)))[0]


def hash_hex(v: int) -> str:
    return f"0x{v & rs.MASK64:016x}"


def sha256_first8_le(data: bytes) -> int:
    return int.from_bytes(hashlib.sha256(data).digest()[:8], "little")


# ---------------------------------------------------------------------------
# Parser/validador MSHL v0
# ---------------------------------------------------------------------------
@dataclass
class MshlMeshParsed:
    mesh_index: int
    vertex_count: int
    index_count: int
    meshlet_count: int
    unique_vertex_index_count: int
    primitive_index_count: int
    meshlet_subset_count: int
    index_subset_count: int
    last_meshlet_vert_count: int
    last_meshlet_prim_count: int
    index_size: int
    unique_vertex_index_size: int
    vertex_attribute_mask: int
    vertex_stride: int
    attributes: List[Dict[str, Any]]
    bbox_min: Tuple[float, float, float]
    bbox_max: Tuple[float, float, float]
    sphere_center: Tuple[float, float, float]
    sphere_radius: float
    max_meshlet_verts: int
    max_meshlet_prims: int
    canonical_layout: bool
    layout_errors: List[str] = field(default_factory=list)


@dataclass
class MshlFileParsed:
    size: int
    prolog: int
    version: int
    mesh_count: int
    accessor_count: int
    buffer_view_count: int
    buffer_size: int
    metadata_size: int
    asset_hash: int
    meshes: List[MshlMeshParsed]


def parse_mshl(data: bytes, label: str = "<mshl>") -> MshlFileParsed:
    if len(data) < FILE_HEADER_STRUCT.size:
        raise MshlError("truncado: cabecera MSHL incompleta")
    prolog, version, mesh_count, accessor_count, buffer_view_count, buffer_size = (
        FILE_HEADER_STRUCT.unpack_from(data, 0)
    )
    if prolog != MSHL_PROLOG:
        raise MshlError(f"prolog inválido: 0x{prolog:08x}")
    if version != MSHL_VERSION:
        raise MshlError(f"versión MSHL no soportada: {version}")
    metadata_size = (
        FILE_HEADER_STRUCT.size
        + MESH_HEADER_STRUCT.size * mesh_count
        + ACCESSOR_STRUCT.size * accessor_count
        + BUFFER_VIEW_STRUCT.size * buffer_view_count
    )
    if metadata_size > len(data):
        raise MshlError(
            f"truncado: metadatos {metadata_size} B > fichero {len(data)} B"
        )
    expected_total = metadata_size + buffer_size
    if len(data) != expected_total:
        raise MshlError(
            f"tamaño incoherente: fichero {len(data)} B != metadatos+BufferSize "
            f"({metadata_size}+{buffer_size}={expected_total})"
        )
    if mesh_count == 0:
        raise MshlError("MeshCount==0")

    off = FILE_HEADER_STRUCT.size
    mesh_headers = [
        MESH_HEADER_STRUCT.unpack_from(data, off + i * MESH_HEADER_STRUCT.size)
        for i in range(mesh_count)
    ]
    off += MESH_HEADER_STRUCT.size * mesh_count
    accessors = [
        ACCESSOR_STRUCT.unpack_from(data, off + i * ACCESSOR_STRUCT.size)
        for i in range(accessor_count)
    ]
    off += ACCESSOR_STRUCT.size * accessor_count
    buffer_views = [
        BUFFER_VIEW_STRUCT.unpack_from(data, off + i * BUFFER_VIEW_STRUCT.size)
        for i in range(buffer_view_count)
    ]
    off += BUFFER_VIEW_STRUCT.size * buffer_view_count
    assert off == metadata_size
    buf = data[metadata_size : metadata_size + buffer_size]

    # Validación de todos los buffer views y accessors
    for bi, (b_off, b_size) in enumerate(buffer_views):
        if b_off + b_size > buffer_size:
            raise MshlError(
                f"BufferView[{bi}] fuera de BufferSize: offset={b_off} size={b_size}"
            )
    for ai, (bvi, a_off, a_size, a_stride, a_count) in enumerate(accessors):
        if bvi >= buffer_view_count:
            raise MshlError(f"Accessor[{ai}].BufferView {bvi} fuera de rango")
        b_off, b_size = buffer_views[bvi]
        if a_off > b_size or a_size > b_size:
            raise MshlError(f"Accessor[{ai}] Offset/Size fuera de BufferView")
        if a_stride == 0 and a_count != 0:
            raise MshlError(f"Accessor[{ai}] Stride==0 con Count={a_count}")

    def get_acc(idx: int, what: str) -> Tuple[int, int, int, int, int]:
        if idx == 0xFFFFFFFF or idx >= accessor_count:
            raise MshlError(f"{what}: accessor {idx} fuera de rango")
        return accessors[idx]

    def slice_view(acc: Tuple[int, int, int, int, int], what: str) -> bytes:
        bvi, a_off, a_size, a_stride, a_count = acc
        b_off, b_size = buffer_views[bvi]
        if a_off + a_size > b_size and not (a_count > 1 and a_stride > 0):
            pass
        return buf[b_off : b_off + b_size]

    parsed_meshes: List[MshlMeshParsed] = []
    for mi, mh in enumerate(mesh_headers):
        (
            idx_indices,
            idx_index_subsets,
            attr_pos_idx,
            attr_norm_idx,
            attr_uv_idx,
            attr_tan_idx,
            attr_bitan_idx,
            idx_meshlets,
            idx_meshlet_subsets,
            idx_uvi,
            idx_prim,
            idx_cull,
        ) = mh
        attr_indices = [attr_pos_idx, attr_norm_idx, attr_uv_idx, attr_tan_idx, attr_bitan_idx]
        acc_indices = get_acc(idx_indices, "Indices")
        acc_isu = get_acc(idx_index_subsets, "IndexSubsets")
        acc_meshlets = get_acc(idx_meshlets, "Meshlets")
        acc_msubs = get_acc(idx_meshlet_subsets, "MeshletSubsets")
        acc_uvi = get_acc(idx_uvi, "UniqueVertexIndices")
        acc_prim = get_acc(idx_prim, "PrimitiveIndices")
        acc_cull = get_acc(idx_cull, "CullData")
        for j, ai in enumerate(attr_indices):
            if ai != 0xFFFFFFFF:
                if ai >= accessor_count:
                    raise MshlError(f"Attributes[{j}] accessor {ai} fuera de rango")
                _ = accessors[ai]

        # --- Índices (IB legado) ---
        ibvi, ioff, isize, istride, icount = acc_indices
        ib_off, ib_size = buffer_views[ibvi]
        if isize not in (2, 4):
            raise MshlError(f"Indices.Size debe ser 2 o 4, es {isize}")
        if istride != isize:
            raise MshlError(f"Indices.Stride {istride} != Size {isize}")
        if icount * isize != ib_size:
            raise MshlError("Indices: Count*Size != BufferView.Size")
        if ioff != 0:
            raise MshlError(f"Indices.Offset debe ser 0 (es {ioff})")
        if icount == 0:
            raise MshlError("Indices.Count==0")
        index_size = isize
        index_count = icount

        index_values: List[int] = []
        if isize == 4:
            index_values = list(struct.unpack_from(f"<{icount}I", buf, ib_off))
        else:
            index_values = list(struct.unpack_from(f"<{icount}H", buf, ib_off))

        # --- Subsets de índices ---
        bvi, aoff, asize, astride, acount = acc_isu
        b_off, b_size = buffer_views[bvi]
        if asize != 8 or astride != 8:
            raise MshlError("IndexSubsets: Size/Stride deben ser 8")
        if acount * 8 != b_size:
            raise MshlError("IndexSubsets: Count*8 != BufferView.Size")
        if aoff != 0:
            raise MshlError("IndexSubsets.Offset debe ser 0")
        index_subset_count = acount
        if index_subset_count == 0:
            raise MshlError("IndexSubsets.Count==0")
        index_subsets = [
            SUBSET_STRUCT.unpack_from(buf, b_off + i * 8)
            for i in range(index_subset_count)
        ]
        for si, (s_off, s_cnt) in enumerate(index_subsets):
            if s_off + s_cnt > index_count:
                raise MshlError(
                    f"IndexSubsets[{si}] fuera de rango: offset={s_off} count={s_cnt} "
                    f"index_count={index_count}"
                )

        # --- Atributos de vértice ---
        attrs: List[Dict[str, Any]] = []
        vb_map: List[int] = []  # buffer views únicos en orden de aparición
        vb_stride: Dict[int, int] = {}
        vb_count: Dict[int, int] = {}
        vertex_attribute_mask = 0
        layout_errors: List[str] = []
        for j, ai in enumerate(attr_indices):
            if ai == 0xFFFFFFFF:
                continue
            vertex_attribute_mask |= ATTR_FLAG_BITS[j]
            bvi, aoff, asize, astride, acount = accessors[ai]
            b_off, b_size = buffer_views[bvi]
            if asize != ATTR_SIZES[j]:
                raise MshlError(
                    f"Attributes[{j}] Size {asize} != esperado {ATTR_SIZES[j]}"
                )
            if astride == 0 or aoff + asize > astride:
                raise MshlError(
                    f"Attributes[{j}] Offset {aoff}+Size {asize} fuera de Stride {astride}"
                )
            if acount * astride != b_size:
                raise MshlError(
                    f"Attributes[{j}]: Count*Stride {acount}*{astride} != BufferView.Size {b_size}"
                )
            if bvi not in vb_map:
                vb_map.append(bvi)
                vb_stride[bvi] = astride
                vb_count[bvi] = acount
            else:
                if vb_stride[bvi] != astride or vb_count[bvi] != acount:
                    raise MshlError(f"Attributes[{j}]: stride/count incoherente en stream {bvi}")
            attrs.append(
                {
                    "type": j,
                    "name": ATTR_NAMES[j],
                    "buffer_view": bvi,
                    "offset": aoff,
                    "size": asize,
                    "stride": astride,
                    "count": acount,
                }
            )
        if not attrs:
            raise MshlError("mesh sin atributos de vértice")
        if len(vb_map) == 1:
            vertex_count = vb_count[vb_map[0]]
            vertex_stride = vb_stride[vb_map[0]]
        else:
            # Multi-stream no soportado por la ruta estática del sample.
            vertex_count = max(vb_count.values())
            vertex_stride = max(vb_stride.values())
            layout_errors.append("múltiples vertex buffers (streams)")
        # Coherencia con Model.cpp: VertexCount = BufferView.Size / Stride
        for bvi in vb_map:
            b_off, b_size = buffer_views[bvi]
            if b_size % vb_stride[bvi] != 0:
                raise MshlError(f"vertex buffer {bvi}: Size % Stride != 0")
            if b_size // vb_stride[bvi] != vertex_count:
                raise MshlError("vertex_count incoherente entre atributos")
        if vertex_count == 0:
            raise MshlError("vertex_count==0")

        # Posición obligatoria para bounding box
        pos_attr = next((a for a in attrs if a["type"] == 0), None)
        if pos_attr is None:
            raise MshlError("falta atributo POSITION")

        # Validación de valores de índices
        for iv in index_values:
            if iv >= vertex_count:
                raise MshlError(
                    f"índice {iv} >= vertex_count {vertex_count}"
                )

        # --- Bounding box y esfera envolvente desde POSITION ---
        pos_bvi = pos_attr["buffer_view"]
        pos_b_off, pos_b_size = buffer_views[pos_bvi]
        pos_stride = pos_attr["stride"]
        pos_offset = pos_b_off + pos_attr["offset"]
        pos_count = pos_attr["count"]
        min_x = min_y = min_z = math.inf
        min_x = min_y = min_z = math.inf
        max_x = max_y = max_z = -math.inf
        positions: List[Tuple[float, float, float]] = []
        for vi in range(pos_count):
            x, y, z = struct.unpack_from("<fff", buf, pos_offset + vi * pos_stride)
            if not (math.isfinite(x) and math.isfinite(y) and math.isfinite(z)):
                raise MshlError(f"POSITION no finita en vértice {vi}")
            positions.append((x, y, z))
            if x < min_x:
                min_x = x
            if y < min_y:
                min_y = y
            if z < min_z:
                min_z = z
            if x > max_x:
                max_x = x
            if y > max_y:
                max_y = y
            if z > max_z:
                max_z = z
        center_x = (min_x + max_x) * 0.5
        center_y = (min_y + max_y) * 0.5
        center_z = (min_z + max_z) * 0.5
        radius_sq = 0.0
        for x, y, z in positions:
            dx = x - center_x
            dy = y - center_y
            dz = z - center_z
            d2 = dx * dx + dy * dy + dz * dz
            if d2 > radius_sq:
                radius_sq = d2
        radius = math.sqrt(radius_sq)
        bbox_min = (f32(min_x), f32(min_y), f32(min_z))
        bbox_max = (f32(max_x), f32(max_y), f32(max_z))
        sphere_center = (f32(center_x), f32(center_y), f32(center_z))
        sphere_radius = f32(radius)

        # --- Meshlets ---
        bvi, aoff, asize, astride, acount = acc_meshlets
        b_off, b_size = buffer_views[bvi]
        if asize != 16 or astride != 16:
            raise MshlError("Meshlets: Size/Stride deben ser 16")
        if acount * 16 != b_size:
            raise MshlError("Meshlets: Count*16 != BufferView.Size")
        if aoff != 0:
            raise MshlError("Meshlets.Offset debe ser 0")
        meshlet_count = acount
        if meshlet_count == 0:
            raise MshlError("Meshlets.Count==0")
        meshlets = [
            MESHLET_STRUCT.unpack_from(buf, b_off + i * 16)
            for i in range(meshlet_count)
        ]

        # --- MeshletSubsets ---
        bvi, aoff, asize, astride, acount = acc_msubs
        b_off, b_size = buffer_views[bvi]
        if asize != 8 or astride != 8:
            raise MshlError("MeshletSubsets: Size/Stride deben ser 8")
        if acount * 8 != b_size:
            raise MshlError("MeshletSubsets: Count*8 != BufferView.Size")
        if aoff != 0:
            raise MshlError("MeshletSubsets.Offset debe ser 0")
        meshlet_subset_count = acount
        if meshlet_subset_count == 0:
            raise MshlError("MeshletSubsets.Count==0")
        meshlet_subsets = [
            SUBSET_STRUCT.unpack_from(buf, b_off + i * 8)
            for i in range(meshlet_subset_count)
        ]
        for si, (s_off, s_cnt) in enumerate(meshlet_subsets):
            if s_off + s_cnt > meshlet_count:
                raise MshlError(
                    f"MeshletSubsets[{si}] fuera de rango: offset={s_off} count={s_cnt} "
                    f"meshlet_count={meshlet_count}"
                )

        # --- UniqueVertexIndices ---
        bvi, aoff, asize, astride, acount = acc_uvi
        ub_off, ub_size = buffer_views[bvi]
        if asize not in (2, 4):
            raise MshlError(f"UniqueVertexIndices.Size debe ser 2 o 4, es {asize}")
        if astride != asize:
            raise MshlError("UniqueVertexIndices.Stride != Size")
        if acount * asize != ub_size:
            raise MshlError("UniqueVertexIndices: Count*Size != BufferView.Size")
        if aoff != 0:
            raise MshlError("UniqueVertexIndices.Offset debe ser 0")
        if asize != index_size:
            raise MshlError(
                f"UniqueVertexIndices.Size {asize} != IndexSize {index_size}"
            )
        if asize == 2 and (ub_off % 4) != 0:
            # El shader lee pares uint32 alineados a 4 B (MeshletMS.hlsl:88-95).
            raise MshlError(
                f"UVI 16-bit no alineado a 4 B: BufferView.Offset={ub_off}"
            )
        unique_vertex_index_size = asize
        unique_vertex_index_count = acount
        if unique_vertex_index_count == 0:
            raise MshlError("UniqueVertexIndices.Count==0")
        if asize == 4:
            uvi_values = list(
                struct.unpack_from(f"<{unique_vertex_index_count}I", buf, ub_off)
            )
        else:
            uvi_values = list(
                struct.unpack_from(f"<{unique_vertex_index_count}H", buf, ub_off)
            )
        for uv in uvi_values:
            if uv >= vertex_count:
                raise MshlError(f"UVI {uv} >= vertex_count {vertex_count}")

        # --- PrimitiveIndices (PackedTriangle 10/10/10) ---
        bvi, aoff, asize, astride, acount = acc_prim
        pb_off, pb_size = buffer_views[bvi]
        if asize != 4 or astride != 4:
            raise MshlError("PrimitiveIndices: Size/Stride deben ser 4")
        if acount * 4 != pb_size:
            raise MshlError("PrimitiveIndices: Count*4 != BufferView.Size")
        if aoff != 0:
            raise MshlError("PrimitiveIndices.Offset debe ser 0")
        primitive_index_count = acount
        prim_values = list(struct.unpack_from(f"<{primitive_index_count}I", buf, pb_off))

        # --- CullData ---
        bvi, aoff, asize, astride, acount = acc_cull
        cb_off, cb_size = buffer_views[bvi]
        if asize != CULL_DATA_SIZE or astride != CULL_DATA_SIZE:
            raise MshlError("CullData: Size/Stride deben ser 24")
        if acount * CULL_DATA_SIZE != cb_size:
            raise MshlError("CullData: Count*24 != BufferView.Size")
        if aoff != 0:
            raise MshlError("CullData.Offset debe ser 0")
        if acount != meshlet_count:
            raise MshlError(
                f"CullData.Count {acount} != MeshletCount {meshlet_count}"
            )
        for ci in range(acount):
            base = cb_off + ci * CULL_DATA_SIZE
            sphere_rad = struct.unpack_from("<f", buf, base + 12)[0]
            if not math.isfinite(sphere_rad) or sphere_rad < 0.0:
                raise MshlError(f"CullData[{ci}] bounding sphere radius inválido")
            apex = struct.unpack_from("<f", buf, base + 20)[0]
            if not math.isfinite(apex):
                raise MshlError(f"CullData[{ci}] ApexOffset no finito")
            # NormalCone: [axis xyz SNORM8, w=sin(angle) UNORM8]. El sentinel
            # degenerado documentado es [127,127,127,255], pero los assets
            # también usan w=0xFF con eje arbitrario (sin(angle)=1), por lo que
            # solo se valida su presencia/rango como 4 bytes (no se rechaza).
            _nc = buf[base + 16 : base + 20]
            if len(_nc) != 4:
                raise MshlError(f"CullData[{ci}] NormalCone incompleto")

        # --- Invariantes de meshlets/PackedTriangle ---
        max_v = 0
        max_p = 0
        for mti, (vcount, voff, pcount, poff) in enumerate(meshlets):
            if vcount == 0 or vcount > DEFAULT_SHADER_MAX_VERTS:
                raise MshlError(f"Meshlet[{mti}].VertCount fuera de rango: {vcount}")
            if pcount == 0 or pcount > DEFAULT_SHADER_MAX_PRIMS:
                raise MshlError(f"Meshlet[{mti}].PrimCount fuera de rango: {pcount}")
            if voff + vcount > unique_vertex_index_count:
                raise MshlError(f"Meshlet[{mti}] VertOffset fuera de rango")
            if poff + pcount > primitive_index_count:
                raise MshlError(f"Meshlet[{mti}] PrimOffset fuera de rango")
            max_v = max(max_v, vcount)
            max_p = max(max_p, pcount)
            for j in range(pcount):
                packed = prim_values[poff + j]
                if (packed >> 30) != 0:
                    raise MshlError(
                        f"Meshlet[{mti}] primitive {j} bits 30-31 no cero: "
                        f"0x{packed:08x}"
                    )
                i0 = packed & 0x3FF
                i1 = (packed >> 10) & 0x3FF
                i2 = (packed >> 20) & 0x3FF
                if i0 >= vcount or i1 >= vcount or i2 >= vcount:
                    raise MshlError(
                        f"Meshlet[{mti}] primitive {j} índice local >= VertCount"
                    )

        last_vcount, _, last_pcount, _ = meshlets[-1]
        last_meshlet_vert_count = last_vcount
        last_meshlet_prim_count = last_pcount

        # --- Layout canónico para ruta estática (POSITION+NORMAL, stride 24) ---
        attr_offsets = {a["name"]: a["offset"] for a in attrs}
        canonical_layout = (
            len(vb_map) == 1
            and vertex_stride == 24
            and vertex_attribute_mask
            == (rs.KVERTEX_ATTR_POSITION | rs.KVERTEX_ATTR_NORMAL)
            and attr_offsets == {"POSITION": 0, "NORMAL": 12}
        )
        if not canonical_layout:
            if len(attrs) != 2 or vertex_attribute_mask != 0x3:
                layout_errors.append(
                    f"máscara de atributos 0x{vertex_attribute_mask:x} "
                    f"(esperado 0x3 POSITION|NORMAL)"
                )
            if vertex_stride != 24:
                layout_errors.append(f"vertex_stride {vertex_stride} != 24")

        parsed_meshes.append(
            MshlMeshParsed(
                mesh_index=mi,
                vertex_count=vertex_count,
                index_count=index_count,
                meshlet_count=meshlet_count,
                unique_vertex_index_count=unique_vertex_index_count,
                primitive_index_count=primitive_index_count,
                meshlet_subset_count=meshlet_subset_count,
                index_subset_count=index_subset_count,
                last_meshlet_vert_count=last_meshlet_vert_count,
                last_meshlet_prim_count=last_meshlet_prim_count,
                index_size=index_size,
                unique_vertex_index_size=unique_vertex_index_size,
                vertex_attribute_mask=vertex_attribute_mask,
                vertex_stride=vertex_stride,
                attributes=attrs,
                bbox_min=bbox_min,
                bbox_max=bbox_max,
                sphere_center=sphere_center,
                sphere_radius=sphere_radius,
                max_meshlet_verts=max_v,
                max_meshlet_prims=max_p,
                canonical_layout=canonical_layout,
                layout_errors=layout_errors,
            )
        )

    return MshlFileParsed(
        size=len(data),
        prolog=prolog,
        version=version,
        mesh_count=mesh_count,
        accessor_count=accessor_count,
        buffer_view_count=buffer_view_count,
        buffer_size=buffer_size,
        metadata_size=metadata_size,
        asset_hash=sha256_first8_le(data),
        meshes=parsed_meshes,
    )


# ---------------------------------------------------------------------------
# Shaders del sample (hashes sintéticos deterministas offline)
# ---------------------------------------------------------------------------
def normalize_shader_text(raw: bytes) -> bytes:
    text = raw.decode("utf-8-sig")
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    lines = [ln.rstrip() for ln in text.split("\n")]
    while lines and lines[-1] == "":
        lines.pop()
    return ("\n".join(lines) + "\n").encode("utf-8")


def _find_shader(assets_root: Path, name: str) -> Optional[Path]:
    candidates: List[Path] = []
    if assets_root.is_dir():
        candidates = sorted(
            (p for p in assets_root.rglob(name) if p.is_file()),
            key=lambda p: p.as_posix(),
        )
    # Preferir la copia bajo MeshletRender
    for p in candidates:
        if p.parent.name == "MeshletRender":
            return p
    if candidates:
        return candidates[0]
    # Fallback al sample del repo (solo lectura)
    default = (
        REPO_ROOT
        / "refs"
        / "D3D12MeshShaders"
        / "Samples"
        / "Desktop"
        / "D3D12MeshShaders"
        / "src"
        / "MeshletRender"
        / name
    )
    if default.is_file():
        return default
    return None


def derive_synthetic_shader_info(assets_root: Path) -> Dict[str, Any]:
    ms_path = _find_shader(assets_root, "MeshletMS.hlsl")
    ps_path = _find_shader(assets_root, "MeshletPS.hlsl")
    ms_norm = normalize_shader_text(ms_path.read_bytes()) if ms_path else b""
    ps_norm = normalize_shader_text(ps_path.read_bytes()) if ps_path else b""

    numthreads = DEFAULT_NUMTHREADS
    max_verts = DEFAULT_SHADER_MAX_VERTS
    max_prims = DEFAULT_SHADER_MAX_PRIMS
    output_topology = DEFAULT_OUTPUT_TOPOLOGY
    needs_lower16 = False
    if ms_path and ms_norm:
        ms_text = ms_norm.decode("utf-8")
        m = re.search(
            r"\[\s*NumThreads\s*\(\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*\)\s*\]",
            ms_text,
            re.IGNORECASE,
        )
        if m:
            numthreads = (int(m.group(1)), int(m.group(2)), int(m.group(3)))
        m = re.search(r"\bverts\s*\[\s*(\d+)\s*\]", ms_text)
        if m:
            max_verts = int(m.group(1))
        m = re.search(r"\btris\s*\[\s*(\d+)\s*\]", ms_text)
        if m:
            max_prims = int(m.group(1))
        if re.search(r'OutputTopology\s*\(\s*"triangle"\s*\)', ms_text, re.IGNORECASE):
            output_topology = rs.MregOutputTopology.TRIANGLE
        if re.search(r"\b(min16float|float16_t|int16_t|uint16_t)\b", ms_text):
            needs_lower16 = True

    ms_hash = sha256_first8_le(ms_norm) if ms_norm else 0
    ps_hash = sha256_first8_le(ps_norm) if ps_norm else 0
    root_hash = sha256_first8_le(ROOT_SIG_CANONICAL_TEXT.encode("utf-8"))
    return {
        "dxil_ms_hash": ms_hash,
        "dxil_ps_hash": ps_hash,
        "dxil_as_hash": 0,
        "root_sig_hash": root_hash,
        "numthreads_x": numthreads[0],
        "numthreads_y": numthreads[1],
        "numthreads_z": numthreads[2],
        "shader_max_verts": max_verts,
        "shader_max_prims": max_prims,
        "output_topology": output_topology,
        "needs_lower16": needs_lower16,
        "ms_path": ms_path,
        "ps_path": ps_path,
        "ms_norm_sha256": hashlib.sha256(ms_norm).hexdigest() if ms_norm else None,
        "ps_norm_sha256": hashlib.sha256(ps_norm).hexdigest() if ps_norm else None,
        "root_sig_canonical_text": ROOT_SIG_CANONICAL_TEXT,
    }


# ---------------------------------------------------------------------------
# Logs capture.jsonl
# ---------------------------------------------------------------------------
LOG_HINT_FLAGS = {
    "skinning": rs.MregFlags.SKINNING,
    "has_skinning": rs.MregFlags.SKINNING,
    "skin": rs.MregFlags.SKINNING,
    "morph": rs.MregFlags.MORPH,
    "has_morph": rs.MregFlags.MORPH,
    "unknown_layout": rs.MregFlags.UNKNOWN_LAYOUT,
    "layout_mismatch": rs.MregFlags.LAYOUT_MISMATCH,
    "unknown_group": rs.MregFlags.UNKNOWN_GROUP,
    "amplification": rs.MregFlags.AMPLIFICATION,
    "amplification_shader": rs.MregFlags.AMPLIFICATION,
    "per_primitive_outputs": rs.MregFlags.PER_PRIMITIVE_OUTPUTS,
    "groupshared": rs.MregFlags.GROUPSHARED,
    "barriers_wave": rs.MregFlags.BARRIERS_WAVE,
    "uav_writes": rs.MregFlags.UAV_WRITES,
    "payload": rs.MregFlags.PAYLOAD,
    "nonuniform_thread_write": rs.MregFlags.NONUNIFORM_THREAD_WRITE,
    "needs_lower16": rs.MregFlags.NEEDS_LOWER16,
    "needs16": rs.MregFlags.NEEDS_LOWER16,
    "sv_primitive_id_in_ps": rs.MregFlags.SV_PRIMITIVE_ID_IN_PS,
    "sv_primitive_id_ps": rs.MregFlags.SV_PRIMITIVE_ID_IN_PS,
    "pso_create_failed": rs.MregFlags.PSO_CREATE_FAILED,
    "nan_sanitized": rs.MregFlags.NAN_SANITIZED,
    "index_only_fastpath": rs.MregFlags.INDEX_ONLY_FASTPATH,
    "asset_verified": rs.MregFlags.ASSET_VERIFIED,
}


def parse_log_hash(value: Any) -> Optional[int]:
    if value is None:
        return None
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value & rs.MASK64
    if isinstance(value, str):
        s = value.strip().lower()
        if s.startswith("0x"):
            s = s[2:]
        if not s or s in ("null", "none", "unknown"):
            return None
        if len(s) >= 16:
            try:
                return int.from_bytes(bytes.fromhex(s[:16]), "little")
            except ValueError:
                return None
        if len(s) <= 16:
            try:
                return int(s, 16) & rs.MASK64
            except ValueError:
                return None
    return None


def parse_log_flags(event: Dict[str, Any]) -> int:
    flags = 0
    for key, bit in LOG_HINT_FLAGS.items():
        if event.get(key) is True:
            flags |= bit
    raw_flags = event.get("flags")
    if isinstance(raw_flags, bool):
        raw_flags = None
    if isinstance(raw_flags, int):
        flags |= raw_flags
    elif isinstance(raw_flags, str):
        # int en hex/decimal o lista separada por comas
        for token in re.split(r"[,\s|]+", raw_flags):
            if not token:
                continue
            if token.upper() in rs.MregFlags.NAMES.values():
                for bit, nm in rs.MregFlags.NAMES.items():
                    if nm == token.upper():
                        flags |= 1 << bit
            else:
                try:
                    flags |= int(token, 0)
                except ValueError:
                    pass
    elif isinstance(raw_flags, (list, tuple)):
        for item in raw_flags:
            if isinstance(item, int):
                flags |= item
            elif isinstance(item, str):
                up = item.upper()
                if up in rs.MregFlags.NAMES.values():
                    for bit, nm in rs.MregFlags.NAMES.items():
                        if nm == up:
                            flags |= 1 << bit
                else:
                    try:
                        flags |= int(up, 0)
                    except ValueError:
                        pass
    if event.get("as_hash") is not None:
        flags |= rs.MregFlags.AMPLIFICATION
    return flags


@dataclass
class PsoRecord:
    line: int
    raw: Dict[str, Any]
    ms_hash: Optional[int]
    ps_hash: Optional[int]
    as_hash: Optional[int]
    root_sig_hash: Optional[int]
    root_sig_source: Optional[str]
    flags: int
    classification_hint: Optional[int]
    metadata: Dict[str, Any]
    valid_root_sig: bool


@dataclass
class LogData:
    path: Path
    exists: bool
    lines_total: int = 0
    blank_lines: int = 0
    invalid_lines: List[Dict[str, Any]] = field(default_factory=list)
    event_counts: Dict[str, int] = field(default_factory=dict)
    pso_events: List[PsoRecord] = field(default_factory=list)
    dispatch_events: List[Dict[str, Any]] = field(default_factory=list)
    indirect_events: List[Dict[str, Any]] = field(default_factory=list)
    warnings: List[str] = field(default_factory=list)


def parse_logs(log_path: Path, base_meta: Dict[str, Any]) -> LogData:
    ld = LogData(path=log_path, exists=log_path.is_file())
    if not ld.exists:
        return ld
    try:
        raw = log_path.read_bytes()
    except OSError as exc:
        ld.warnings.append(f"no se pudo leer logs {log_path}: {exc}")
        return ld
    text = raw.decode("utf-8-sig", errors="replace")
    for lineno, line in enumerate(text.splitlines(), start=1):
        ld.lines_total += 1
        stripped = line.strip()
        if not stripped:
            ld.blank_lines += 1
            continue
        try:
            obj = json.loads(stripped)
        except Exception as exc:
            if len(ld.invalid_lines) < 50:
                ld.invalid_lines.append({"line": lineno, "reason": f"json inválido: {exc}"})
            continue
        if not isinstance(obj, dict):
            if len(ld.invalid_lines) < 50:
                ld.invalid_lines.append({"line": lineno, "reason": "no es objeto JSON"})
            continue
        etype = obj.get("type")
        if not isinstance(etype, str):
            if len(ld.invalid_lines) < 50:
                ld.invalid_lines.append({"line": lineno, "reason": "falta type"})
            continue
        ld.event_counts[etype] = ld.event_counts.get(etype, 0) + 1
        if etype == "pso":
            ms_hash = parse_log_hash(obj.get("ms_hash"))
            ps_hash = parse_log_hash(obj.get("ps_hash"))
            as_hash = parse_log_hash(obj.get("as_hash"))
            root_hash = parse_log_hash(obj.get("root_sig_hash"))
            root_src = obj.get("root_sig_hash_source")
            if not isinstance(root_src, str):
                root_src = None
            flags = parse_log_flags(obj)
            cls_hint = obj.get("classification")
            if isinstance(cls_hint, str):
                up = cls_hint.upper()
                names = {v: k for k, v in rs.MregClassification.NAMES.items()}
                cls_hint = names.get(up)
            if not isinstance(cls_hint, int) or cls_hint not in rs.MregClassification.VALID:
                cls_hint = None
            meta = dict(base_meta)
            for k in (
                "numthreads_x",
                "numthreads_y",
                "numthreads_z",
                "shader_max_verts",
                "shader_max_prims",
                "output_topology",
            ):
                if isinstance(obj.get(k), int):
                    meta[k] = obj[k]
            if "needs_lower16" in obj and isinstance(obj["needs_lower16"], bool):
                meta["needs_lower16"] = obj["needs_lower16"]
            if "needs16" in obj and isinstance(obj["needs16"], bool):
                meta["needs_lower16"] = obj["needs16"]
            if meta.get("needs_lower16") or (flags & rs.MregFlags.NEEDS_LOWER16):
                meta["needs_lower16"] = True
            has_ms = bool(ms_hash)
            valid_root = bool(root_hash) and root_src != "unknown"
            ld.pso_events.append(
                PsoRecord(
                    line=lineno,
                    raw=obj,
                    ms_hash=ms_hash,
                    ps_hash=ps_hash,
                    as_hash=as_hash,
                    root_sig_hash=root_hash,
                    root_sig_source=root_src,
                    flags=flags,
                    classification_hint=cls_hint,
                    metadata=meta,
                    valid_root_sig=valid_root,
                )
            )
        elif etype == "dispatch_mesh":
            if len(ld.dispatch_events) < 100:
                ld.dispatch_events.append(
                    {
                        "line": lineno,
                        "pso_va": obj.get("pso_va"),
                        "pso_ms_hash": obj.get("pso_ms_hash"),
                        "topology": obj.get("topology"),
                        "x": obj.get("x"),
                        "y": obj.get("y"),
                        "z": obj.get("z"),
                        "groups": obj.get("groups"),
                        "dispatch_seq": obj.get("dispatch_seq"),
                        "repeats": obj.get("repeats"),
                    }
                )
        elif etype == "execute_indirect_mesh":
            if len(ld.indirect_events) < 100:
                ld.indirect_events.append(
                    {
                        "line": lineno,
                        "pso_va": obj.get("pso_va"),
                        "pso_ms_hash": obj.get("pso_ms_hash"),
                        "signature_va": obj.get("signature_va"),
                        "max_count": obj.get("max_count"),
                        "groups": obj.get("groups"),
                        "groups_note": obj.get("groups_note"),
                        "dispatch_seq": obj.get("dispatch_seq"),
                        "repeats": obj.get("repeats"),
                    }
                )
    return ld


# ---------------------------------------------------------------------------
# Clasificación de PSO / layout
# ---------------------------------------------------------------------------
@dataclass
class LayoutFingerprint:
    layout_hash: int
    dxil_ms_hash: int
    dxil_ps_hash: int
    dxil_as_hash: int
    root_sig_hash: int
    numthreads_x: int
    numthreads_y: int
    numthreads_z: int
    shader_max_verts: int
    shader_max_prims: int
    output_topology: int
    needs_lower16: bool
    convert_abi: int


def make_fingerprint(hashes: Dict[str, int], meta: Dict[str, Any]) -> LayoutFingerprint:
    lh = rs.compute_layout_hash(
        convert_abi=rs.KCONVERT_ABI_CURRENT,
        dxil_ms_hash=hashes.get("dxil_ms_hash", 0) & rs.MASK64,
        dxil_ps_hash=hashes.get("dxil_ps_hash", 0) & rs.MASK64,
        dxil_as_hash=hashes.get("dxil_as_hash", 0) & rs.MASK64,
        root_sig_hash=hashes.get("root_sig_hash", 0) & rs.MASK64,
        numthreads_x=int(meta["numthreads_x"]),
        numthreads_y=int(meta["numthreads_y"]),
        numthreads_z=int(meta["numthreads_z"]),
        shader_max_verts=int(meta["shader_max_verts"]),
        shader_max_prims=int(meta["shader_max_prims"]),
        output_topology=int(meta["output_topology"]),
        needs_lower16=bool(meta.get("needs_lower16", False)),
    )
    return LayoutFingerprint(
        layout_hash=lh,
        dxil_ms_hash=hashes.get("dxil_ms_hash", 0) & rs.MASK64,
        dxil_ps_hash=hashes.get("dxil_ps_hash", 0) & rs.MASK64,
        dxil_as_hash=hashes.get("dxil_as_hash", 0) & rs.MASK64,
        root_sig_hash=hashes.get("root_sig_hash", 0) & rs.MASK64,
        numthreads_x=int(meta["numthreads_x"]),
        numthreads_y=int(meta["numthreads_y"]),
        numthreads_z=int(meta["numthreads_z"]),
        shader_max_verts=int(meta["shader_max_verts"]),
        shader_max_prims=int(meta["shader_max_prims"]),
        output_topology=int(meta["output_topology"]),
        needs_lower16=bool(meta.get("needs_lower16", False)),
        convert_abi=rs.KCONVERT_ABI_CURRENT,
    )


def classify_pso(rec: PsoRecord) -> Tuple[int, int]:
    """Devuelve (classification, flags) para un PSO capturado."""
    flags = rec.flags
    if rec.as_hash is not None:
        flags |= rs.MregFlags.AMPLIFICATION
    if rec.classification_hint is not None:
        cls = rec.classification_hint
    elif flags & rs.MregFlags.AMPLIFICATION:
        cls = rs.MregClassification.REJECTED
    elif rs.is_fallback_required(flags) or (
        flags & (rs.MregFlags.SKINNING | rs.MregFlags.MORPH)
    ):
        cls = rs.MregClassification.FULL_COMPUTE_FALLBACK
    elif not rec.ms_hash or rec.ms_hash == 0 or not rec.valid_root_sig:
        flags |= rs.MregFlags.UNKNOWN_LAYOUT
        cls = rs.MregClassification.FULL_COMPUTE_FALLBACK
    else:
        cls = rs.MregClassification.STATIC_FAST_PATH
    # Salvaguarda de seguridad: REJECTED para amplification aunque hint diga otra cosa
    if flags & rs.MregFlags.AMPLIFICATION:
        cls = rs.MregClassification.REJECTED
    if cls == rs.MregClassification.STATIC_FAST_PATH and rs.is_fallback_required(flags):
        cls = rs.MregClassification.FULL_COMPUTE_FALLBACK
    return cls, flags


def merge_pso_records(
    items: Sequence[Tuple[PsoRecord, LayoutFingerprint, int, int]]
) -> Tuple[int, int]:
    """Fusiona conservadoramente varios PSO con el mismo layout_hash.

    OR de flags y peor clasificación: REJECTED > FULL_COMPUTE_FALLBACK >
    STATIC_FAST_PATH (UNKNOWN y cualquier fallback se tratan como
    FULL_COMPUTE_FALLBACK; nunca se promociona a STATIC_FAST_PATH).
    """
    flags = 0
    classes: List[int] = []
    for _rec, _fp, cls, item_flags in items:
        flags |= item_flags
        classes.append(cls)
    if rs.MregClassification.REJECTED in classes:
        merged_cls = rs.MregClassification.REJECTED
    elif any(c != rs.MregClassification.STATIC_FAST_PATH for c in classes) or rs.is_fallback_required(flags):
        merged_cls = rs.MregClassification.FULL_COMPUTE_FALLBACK
    else:
        merged_cls = rs.MregClassification.STATIC_FAST_PATH
    return merged_cls, flags


# ---------------------------------------------------------------------------
# Miembros y grupos
# ---------------------------------------------------------------------------
@dataclass
class Member:
    source: str  # "asset" | "log_pso"
    label: str
    asset_path: Optional[str]
    mesh_index: Optional[int]
    asset_hash: int
    fingerprint: LayoutFingerprint
    classification: int
    flags: int
    has_geometry: bool
    vertex_stride: int
    vertex_attribute_mask: int
    attribute_offsets: Tuple[Tuple[str, int], ...]
    attributes: List[Dict[str, Any]] = field(default_factory=list)
    vertex_count: int = 0
    index_count: int = 0
    meshlet_count: int = 0
    unique_vertex_index_count: int = 0
    primitive_index_count: int = 0
    meshlet_subset_count: int = 0
    index_subset_count: int = 0
    last_meshlet_vert_count: int = 0
    last_meshlet_prim_count: int = 0
    index_size: int = 4
    unique_vertex_index_size: int = 4
    bbox_min: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    bbox_max: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    sphere_center: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    sphere_radius: float = 0.0
    canonical_layout: bool = False
    layout_errors: List[str] = field(default_factory=list)
    log_line: Optional[int] = None
    max_meshlet_verts: int = 0
    max_meshlet_prims: int = 0

    @property
    def vertex_layout_sig(self) -> Tuple[Any, ...]:
        if not self.has_geometry:
            return (
                self.fingerprint.layout_hash,
                "log_only",
                self.fingerprint.dxil_ms_hash,
                self.label,
            )
        return (
            self.fingerprint.layout_hash,
            self.vertex_stride,
            self.vertex_attribute_mask,
            self.attribute_offsets,
            self.index_size,
            self.unique_vertex_index_size,
        )

    @property
    def base_layout_sig(self) -> Tuple[Any, ...]:
        return (self.vertex_stride, self.vertex_attribute_mask, self.attribute_offsets)

    @property
    def sort_key(self) -> Tuple[Any, ...]:
        return (self.source, self.asset_path or "", self.mesh_index if self.mesh_index is not None else -1, self.log_line or -1, self.label)


@dataclass
class Group:
    members: List[Member]
    fingerprint: LayoutFingerprint
    mesh_group_id: int = 0
    layout_hash: int = 0
    classification: int = rs.MregClassification.FULL_COMPUTE_FALLBACK
    flags: int = 0
    vertex_stride: int = 0
    vertex_attribute_mask: int = 0
    index_size: int = 4
    unique_vertex_index_size: int = 4
    vertex_count: int = 0
    index_count: int = 0
    meshlet_count: int = 0
    unique_vertex_index_count: int = 0
    primitive_index_count: int = 0
    meshlet_subset_count: int = 0
    index_subset_count: int = 0
    last_meshlet_vert_count: int = 0
    last_meshlet_prim_count: int = 0
    bbox_min: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    bbox_max: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    sphere_center: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    sphere_radius: float = 0.0
    asset_hash: int = 0
    has_geometry: bool = False
    # Stride de entrada del asset (se conserva para agrupación/reporte).
    # El stride exportado a MregGeometry.vertex_stride se sincroniza con
    # meta.bin al aplicar un bundle (0 en FAST/VS mode; fallback.vertex_bytes
    # en FALLBACK-only) y queda 0 provisional si no hay bundle aplicable.
    registry_vertex_stride: int = 0
    registry_vertex_stride_source: str = "provisional_zero"
    canonical_layouts: List[str] = field(default_factory=list)
    collision_groups: int = 1
    collision_resolution: Optional[str] = None
    warnings: List[str] = field(default_factory=list)
    name: str = ""
    entry_index: int = -1
    # Estado del bundle convertido (solo se rellena con --cache-root).
    artifact_crc32: int = 0
    bundle_status: Optional[str] = None
    bundle_dir: Optional[str] = None
    bundle_error: Optional[str] = None
    bundle_fast_available: bool = False


def aggregate_group(members: List[Member]) -> Group:
    members = sorted(members, key=lambda m: m.sort_key)
    fp = members[0].fingerprint
    g = Group(members=members, fingerprint=fp)
    g.layout_hash = fp.layout_hash
    g.flags = 0
    g.has_geometry = any(m.has_geometry for m in members)
    if g.has_geometry:
        geom_members = [m for m in members if m.has_geometry]
        g.vertex_stride = max(m.vertex_stride for m in geom_members)
        mask = 0
        for m in geom_members:
            mask |= m.vertex_attribute_mask
        g.vertex_attribute_mask = mask
        g.index_size = max(m.index_size for m in geom_members)
        g.unique_vertex_index_size = max(m.unique_vertex_index_size for m in geom_members)
        g.vertex_count = max(m.vertex_count for m in members)
        g.index_count = max(m.index_count for m in members)
        g.meshlet_count = max(m.meshlet_count for m in members)
        g.unique_vertex_index_count = max(m.unique_vertex_index_count for m in members)
        g.primitive_index_count = max(m.primitive_index_count for m in members)
        g.meshlet_subset_count = max(m.meshlet_subset_count for m in members)
        g.index_subset_count = max(m.index_subset_count for m in members)
        g.last_meshlet_vert_count = max(m.last_meshlet_vert_count for m in members)
        g.last_meshlet_prim_count = max(m.last_meshlet_prim_count for m in members)
        g.bbox_min = tuple(min(m.bbox_min[i] for m in geom_members) for i in range(3))
        g.bbox_max = tuple(max(m.bbox_max[i] for m in geom_members) for i in range(3))
        cx = (g.bbox_min[0] + g.bbox_max[0]) * 0.5
        cy = (g.bbox_min[1] + g.bbox_max[1]) * 0.5
        cz = (g.bbox_min[2] + g.bbox_max[2]) * 0.5
        rad = 0.0
        for m in geom_members:
            dx = cx - m.sphere_center[0]
            dy = cy - m.sphere_center[1]
            dz = cz - m.sphere_center[2]
            cand = math.sqrt(dx * dx + dy * dy + dz * dz) + m.sphere_radius
            if cand > rad:
                rad = cand
        g.sphere_center = (f32(cx), f32(cy), f32(cz))
        g.sphere_radius = f32(rad)
    else:
        g.vertex_stride = 0
        g.vertex_attribute_mask = 0
        g.index_size = 4
        g.unique_vertex_index_size = 4
        g.bbox_min = (0.0, 0.0, 0.0)
        g.bbox_max = (0.0, 0.0, 0.0)
        g.sphere_center = (0.0, 0.0, 0.0)
        g.sphere_radius = 0.0

    for m in members:
        g.flags |= m.flags
        if m.layout_errors:
            g.warnings.extend(m.layout_errors)
    classes = [m.classification for m in members]
    if rs.MregClassification.REJECTED in classes:
        g.classification = rs.MregClassification.REJECTED
    elif any(c != rs.MregClassification.STATIC_FAST_PATH for c in classes) or rs.is_fallback_required(g.flags):
        g.classification = rs.MregClassification.FULL_COMPUTE_FALLBACK
    else:
        g.classification = rs.MregClassification.STATIC_FAST_PATH
    if g.classification == rs.MregClassification.STATIC_FAST_PATH:
        g.flags |= rs.MregFlags.ASSET_VERIFIED
    g.asset_hash = 0
    asset_hashes = sorted({m.asset_hash for m in members if m.asset_hash})
    if len(asset_hashes) == 1:
        g.asset_hash = asset_hashes[0]
    g.canonical_layouts = sorted(
        {f"{m.asset_path}#{m.mesh_index}" for m in members if m.canonical_layout}
    )
    # Nombre determinista de grupo
    cls_word = {
        rs.MregClassification.STATIC_FAST_PATH: "static",
        rs.MregClassification.FULL_COMPUTE_FALLBACK: "fallback",
        rs.MregClassification.REJECTED: "rejected",
        rs.MregClassification.UNKNOWN: "unknown",
    }[g.classification]
    g.name = f"meshlets-{cls_word}-v1-{g.layout_hash:016x}"
    g.mesh_group_id = compute_mesh_group_id(g)
    return g


def compute_mesh_group_id(g: Group) -> int:
    parts = [
        b"MHGR",
        struct.pack("<Q", g.layout_hash),
        struct.pack("<II", g.vertex_stride, g.vertex_attribute_mask),
        struct.pack("<HH", g.index_size, g.unique_vertex_index_size),
    ]
    asset_hashes = sorted({m.asset_hash for m in g.members if m.asset_hash})
    for ah in asset_hashes:
        parts.append(struct.pack("<Q", ah))
    if not asset_hashes:
        labels = sorted({m.label for m in g.members})
        parts.append("\x00".join(labels).encode("utf-8"))
    mid = sha256_first8_le(b"".join(parts))
    return mid if mid != 0 else 1


def merge_collision_groups(groups: List[Group]) -> Group:
    """Fusiona grupos que comparten layout_hash de forma conservadora."""
    members: List[Member] = []
    for g in groups:
        members.extend(g.members)
    merged = aggregate_group(members)
    merged.collision_groups = len(groups)
    base_sigs = {
        m.base_layout_sig
        for g in groups
        if g.has_geometry
        for m in g.members
        if m.has_geometry
    }
    vertex_props = {
        (g.vertex_stride, g.vertex_attribute_mask)
        for g in groups
        if g.has_geometry
    }
    if len(base_sigs) > 1 or len(vertex_props) > 1:
        merged.flags |= rs.MregFlags.UNKNOWN_LAYOUT | rs.MregFlags.LAYOUT_MISMATCH
        merged.classification = rs.MregClassification.FULL_COMPUTE_FALLBACK
        merged.collision_resolution = (
            "merged_incompatible_vertex_layouts_conservative_fallback"
        )
        merged.warnings.append(
            "colisión de layout_hash con layouts de vértice incompatibles: "
            "fusión conservadora a FULL_COMPUTE_FALLBACK"
        )
    else:
        merged.collision_resolution = "merged_conservative_maxima"
        merged.warnings.append(
            "colisión de layout_hash entre clases con distinto index_size/UVI: "
            "fusión conservadora con máximos (index_size max=%d, uvi_size max=%d)"
            % (merged.index_size, merged.unique_vertex_index_size)
        )
    if rs.is_fallback_required(merged.flags) and merged.classification == rs.MregClassification.STATIC_FAST_PATH:
        merged.classification = rs.MregClassification.FULL_COMPUTE_FALLBACK
    cls_word = {
        rs.MregClassification.STATIC_FAST_PATH: "static",
        rs.MregClassification.FULL_COMPUTE_FALLBACK: "fallback",
        rs.MregClassification.REJECTED: "rejected",
        rs.MregClassification.UNKNOWN: "unknown",
    }[merged.classification]
    merged.name = f"meshlets-{cls_word}-v1-{merged.layout_hash:016x}"
    merged.mesh_group_id = compute_mesh_group_id(merged)
    return merged


# ---------------------------------------------------------------------------
# Bundles convertidos (docs/HITO3_CONTRACT.md §1)
# ---------------------------------------------------------------------------
# <cache_root>/v<convert_abi>/<layout_hash_hex16>/
#   meta.bin (208 B LE packed), fast_cs.dxil, fast_vs.dxil,
#   fallback_cs.dxil, fallback_vs.dxil, bundle.crc32 (hex 8 chars).
META_MAGIC = 0x544D484D  # "MHMT" LE
META_VERSION = 1
META_HEADER_SIZE = 208
META_BUNDLE_CRC_OFFSET = 192

META_PREFIX_STRUCT = struct.Struct("<IHHIIQQQQQQ")  # 64 B
VARIANT_META_STRUCT = struct.Struct("<7I4H7I")  # 64 B
META_TAIL_STRUCT = struct.Struct("<4I")  # 16 B
assert META_PREFIX_STRUCT.size == 64
assert VARIANT_META_STRUCT.size == 64
assert META_TAIL_STRUCT.size == 16
assert META_PREFIX_STRUCT.size + 2 * VARIANT_META_STRUCT.size + META_TAIL_STRUCT.size == META_HEADER_SIZE

# Bits de VariantMeta.flags / ConvertResult.flags (HITO3_CONTRACT §1).
VARIANT_FLAG_AVAILABLE = 1 << 0
VARIANT_FLAG_INDEX_ONLY = 1 << 1
VARIANT_FLAG_NAN_SANITIZED = 1 << 2
VARIANT_FLAG_NEEDS_LOWER16 = 1 << 3
VARIANT_FLAG_AMPLIFICATION = 1 << 4
VARIANT_FLAG_REJECTED = 1 << 5
# Hito 5A Fase 2: variante FAST compilada sin clamping NaN/Inf por vértice.
# Solo se permite en la variante FAST de un asset verificado finito offline
# (STATIC_FAST_PATH|ASSET_VERIFIED) y nunca en la variante fallback. No cambia
# el esquema binario del registro (MregFlags no incorpora ningún bit nuevo).
VARIANT_FLAG_NAN_FREE_FAST = 1 << 6
# Hito 5B ABI 11: índice de salida en scratch R16 (uint16) para la variante
# FAST. Exige AVAILABLE|INDEX_ONLY y fast.index_size == 2 (si y solo si activo).
VARIANT_FLAG_INDEX_R16 = 1 << 7
# Hito 5B ABI 11: variante FAST compactada (ruta indexada compacta).
# Exige AVAILABLE|INDEX_ONLY; max_groups <= COMPACTED_MAX_GROUPS (3264).
VARIANT_FLAG_COMPACTED = 1 << 8
# Hito 8B (Tier-1): atributos interpolados FP16 en scratch de FALLBACK.
VARIANT_FLAG_PACKED_ATTR = 1 << 9
# Bits 0..9 definidos; 10..31 reservados y rechazados al parsear meta.bin.
VARIANT_FLAGS_KNOWN = (1 << 10) - 1  # 0x3FF
KAS_MAX_PAYLOAD_BYTES = 16384
# Layout de scratch del contrato ABI 11 (espejo de src/dxil/dxil_converter.h).
KSCRATCH_CAP = 256 << 20
KMAX_FAST_GROUPS = 3264
KDRAW_ARGS_OFFSET = 256 << 20
KTRASH_OFFSET = (256 << 20) + (64 << 10)
# Alias conservado para consumidores existentes (scripts/bench_make_registry.py).
COMPACTED_MAX_GROUPS = KMAX_FAST_GROUPS

BUNDLE_ARTIFACT_NAMES = (
    "fast_cs.dxil",
    "fast_vs.dxil",
    "fallback_cs.dxil",
    "fallback_vs.dxil",
)


class BundleError(Exception):
    """Bundle ausente o inválido (fail-safe: artifact_crc32 = 0)."""


class BundleMissing(BundleError):
    """No existe el directorio del bundle o falta meta.bin."""


@dataclass
class MetaVariant:
    max_verts: int = 0
    max_prims: int = 0
    vertex_bytes: int = 0
    max_groups: int = 0
    idx_region: int = 0
    draw_args_offset: int = 0
    trash_offset: int = 0
    numthreads_x: int = 0
    numthreads_y: int = 0
    numthreads_z: int = 0
    index_size: int = 0
    flags: int = 0
    cs_size: int = 0
    vs_size: int = 0
    cs_crc32: int = 0
    vs_crc32: int = 0
    reserved: Tuple[int, int] = (0, 0)


@dataclass
class MetaFile:
    magic: int
    version: int
    header_size: int
    convert_abi: int
    reserved0: int
    layout_hash: int
    mesh_group_id: int
    dxil_ms_hash: int
    dxil_ps_hash: int
    dxil_as_hash: int
    root_sig_hash: int
    fast: MetaVariant
    fallback: MetaVariant
    bundle_crc32: int
    reserved: Tuple[int, int, int]


@dataclass
class BundleApplyResult:
    ok: bool
    status: str  # "not_requested" | "valid" | "missing" | "invalid"
    error: Optional[str] = None
    artifact_crc32: int = 0
    bundle_dir: Optional[str] = None
    fast_available: bool = False
    vertex_stride: int = 0
    vertex_stride_source: str = "provisional_zero"


def _unpack_variant(data: bytes, offset: int) -> MetaVariant:
    vals = VARIANT_META_STRUCT.unpack_from(data, offset)
    return MetaVariant(
        max_verts=vals[0],
        max_prims=vals[1],
        vertex_bytes=vals[2],
        max_groups=vals[3],
        idx_region=vals[4],
        draw_args_offset=vals[5],
        trash_offset=vals[6],
        numthreads_x=vals[7],
        numthreads_y=vals[8],
        numthreads_z=vals[9],
        index_size=vals[10],
        flags=vals[11],
        cs_size=vals[12],
        vs_size=vals[13],
        cs_crc32=vals[14],
        vs_crc32=vals[15],
        reserved=(vals[16], vals[17]),
    )


def validate_variant_flags(name: str, variant: MetaVariant, is_fast: bool) -> None:
    """Valida VariantMeta.flags replicando la política C++ ValidateVariantBasic.

    * Bits 0..9 definidos (VARIANT_FLAGS_KNOWN = 0x3FF); 10..31 reservados
      => rechazo.
    * NAN_FREE_FAST, INDEX_R16 y COMPACTED solo se permiten en FAST, nunca en
      la variante fallback, y exigen AVAILABLE|INDEX_ONLY.
    * PACKED_ATTR (bit 9, Tier-1) solo se permite en la variante fallback.
    * NAN_FREE_FAST además entra en conflicto con NAN_SANITIZED.
    * flags == 0 (variante no disponible) y el resto de combinaciones válidas
      existentes se aceptan sin cambios.
    """
    flags = variant.flags
    if (flags & ~VARIANT_FLAGS_KNOWN) != 0:
        raise BundleError(
            f"meta.{name}.flags 0x{flags:x}: bits desconocidos/reservados "
            f"(máscara conocida 0x{VARIANT_FLAGS_KNOWN:x})"
        )
    if is_fast and (flags & VARIANT_FLAG_PACKED_ATTR):
        raise BundleError(
            f"meta.{name}.flags: PACKED_ATTR no está permitido en la variante fast"
        )
    fast_only = (
        ("NAN_FREE_FAST", VARIANT_FLAG_NAN_FREE_FAST),
        ("INDEX_R16", VARIANT_FLAG_INDEX_R16),
        ("COMPACTED", VARIANT_FLAG_COMPACTED),
    )
    need = VARIANT_FLAG_AVAILABLE | VARIANT_FLAG_INDEX_ONLY
    for fname, bit in fast_only:
        if not (flags & bit):
            continue
        if not is_fast:
            raise BundleError(
                f"meta.{name}.flags: {fname} no está permitido en la "
                "variante fallback"
            )
        if fname == "NAN_FREE_FAST" and (flags & VARIANT_FLAG_NAN_SANITIZED):
            raise BundleError(
                f"meta.{name}.flags: NAN_FREE_FAST entra en conflicto con "
                "NAN_SANITIZED"
            )
        if (flags & need) != need:
            raise BundleError(
                f"meta.{name}.flags: {fname} requiere AVAILABLE|INDEX_ONLY"
            )


def validate_variant_index_size(
    name: str, variant: MetaVariant, is_fast: bool
) -> None:
    """Valida la semántica ABI 11 de VariantMeta.index_size.

    * fallback: tamaño del índice de SALIDA en scratch siempre 4.
    * fast no disponible (sin AVAILABLE): index_size en {0,2,4} y se omite el
      resto de validaciones de layout (paridad con validate_variant_basic).
    * fast disponible: en {2,4}; index_size == 2 si y solo si INDEX_R16 está
      activo, y FAST no compacted (R32 legacy) exige index_size == 4 sin
      INDEX_R16.
    No se compara contra MregGeometry.index_size (ese es el tamaño de índice
    de ENTRADA del asset).
    """
    if not is_fast:
        if variant.index_size != 4:
            raise BundleError(
                f"meta.{name}.index_size {variant.index_size} != 4 "
                "(fallback siempre usa índice de salida de 4 bytes)"
            )
        return
    if not (variant.flags & VARIANT_FLAG_AVAILABLE):
        if variant.index_size not in (0, 2, 4):
            raise BundleError(
                f"meta.{name}.index_size {variant.index_size} fuera de "
                "{0,2,4} (variante fast no disponible)"
            )
        return
    if variant.index_size not in (2, 4):
        raise BundleError(
            f"meta.{name}.index_size {variant.index_size} fuera de {{2,4}}"
        )
    r16 = bool(variant.flags & VARIANT_FLAG_INDEX_R16)
    if (variant.index_size == 2) != r16:
        raise BundleError(
            f"meta.{name}.index_size {variant.index_size} incoherente con "
            f"INDEX_R16={'activo' if r16 else 'inactivo'} "
            "(index_size==2 si y solo si INDEX_R16)"
        )
    if not r16 and variant.index_size != 4:
        raise BundleError(
            f"meta.{name}.index_size {variant.index_size} != 4 "
            "(FAST sin INDEX_R16 exige índice R32)"
        )


def _align_up_256(v: int) -> int:
    return ((v + 255) // 256) * 256


def validate_variant_scratch_offsets(name: str, variant: MetaVariant) -> None:
    """Exige offsets fijos de scratch en variantes disponibles (ABI 11)."""
    if not (variant.flags & VARIANT_FLAG_AVAILABLE):
        return
    if variant.draw_args_offset != KDRAW_ARGS_OFFSET:
        raise BundleError(
            f"meta.{name}.draw_args_offset {variant.draw_args_offset} != "
            f"{KDRAW_ARGS_OFFSET}"
        )
    if variant.trash_offset != KTRASH_OFFSET:
        raise BundleError(
            f"meta.{name}.trash_offset {variant.trash_offset} != {KTRASH_OFFSET}"
        )


def validate_fast_scratch_layout(name: str, variant: MetaVariant) -> None:
    """Valida la fórmula exacta de scratch de la variante FAST disponible.

    Replica C++ ValidateVariantBasic/ValidateFastVariant:
    * COMPACTED: idx_bytes = max_prims*3*index_size; limit = 3264, o
      min(3264, 65536 // max_verts) si index_size == 2 (INDEX_R16).
      expected_groups = min(cap // idx_bytes, limit);
      expected_region = align256(expected_groups * idx_bytes).
    * Legacy non-compacted: idx_bytes = max_prims*12 (R32);
      expected_groups = cap // idx_bytes;
      expected_region = align256(expected_groups * idx_bytes).
    * Bucle while de ajuste para garantizar expected_region <= cap y
      comparación exacta de max_groups e idx_region.
    """
    if not (variant.flags & VARIANT_FLAG_AVAILABLE):
        return
    if variant.vertex_bytes != 0:
        raise BundleError(
            f"meta.{name}.vertex_bytes {variant.vertex_bytes} != 0 (FAST exige 0)"
        )
    if not (1 <= variant.max_verts <= 256):
        raise BundleError(
            f"meta.{name}.max_verts {variant.max_verts} fuera de [1,256]"
        )
    if not (1 <= variant.max_prims <= 256):
        raise BundleError(
            f"meta.{name}.max_prims {variant.max_prims} fuera de [1,256]"
        )
    if variant.index_size not in (2, 4):
        raise BundleError(
            f"meta.{name}.index_size {variant.index_size} fuera de {{2,4}}"
        )
    if (variant.flags & VARIANT_FLAG_COMPACTED) or (variant.flags & VARIANT_FLAG_INDEX_R16):
        idx_bytes = variant.max_prims * 3 * variant.index_size
        if idx_bytes <= 0:
            raise BundleError(f"meta.{name}.idx_bytes inválido: {idx_bytes}")
        limit = KMAX_FAST_GROUPS
        if variant.index_size == 2:
            if variant.max_verts == 0 or variant.max_verts > 65536:
                raise BundleError(
                    f"meta.{name}.max_verts {variant.max_verts} fuera de rango "
                    "uint16 para FAST R16"
                )
            limit = min(limit, 65536 // variant.max_verts)
        exp_groups = min(KSCRATCH_CAP // idx_bytes, limit)
    else:
        # Legacy non-compacted R32 (fórmula antigua con índice de 12 B/prims).
        idx_bytes = variant.max_prims * 12
        if idx_bytes <= 0:
            raise BundleError(f"meta.{name}.idx_bytes inválido: {idx_bytes}")
        exp_groups = KSCRATCH_CAP // idx_bytes
    if exp_groups == 0:
        raise BundleError(f"meta.{name}: max_groups esperado == 0")
    exp_region = _align_up_256(exp_groups * idx_bytes)
    while exp_groups > 0 and exp_region > KSCRATCH_CAP:
        exp_groups -= 1
        exp_region = _align_up_256(exp_groups * idx_bytes)
    if exp_groups == 0:
        raise BundleError(
            f"meta.{name}: max_groups cero tras ajustar layout de scratch"
        )
    if exp_region > KSCRATCH_CAP:
        raise BundleError(
            f"meta.{name}.idx_region esperado {exp_region} > cap {KSCRATCH_CAP}"
        )
    if variant.max_groups != exp_groups:
        raise BundleError(
            f"meta.{name}.max_groups {variant.max_groups} != esperado {exp_groups} "
            f"(idx_bytes={idx_bytes}, compacted="
            f"{bool(variant.flags & VARIANT_FLAG_COMPACTED)}, "
            f"index_size={variant.index_size})"
        )
    if variant.idx_region != exp_region:
        raise BundleError(
            f"meta.{name}.idx_region {variant.idx_region} != esperado "
            f"{exp_region} (max_groups={exp_groups}, idx_bytes={idx_bytes})"
        )


def parse_meta_file(data: bytes) -> MetaFile:
    """Parsea y valida estructuralmente un meta.bin (208 B LE)."""
    if len(data) != META_HEADER_SIZE:
        raise BundleError(
            f"meta.bin: tamaño {len(data)} != {META_HEADER_SIZE} bytes"
        )
    head = META_PREFIX_STRUCT.unpack_from(data, 0)
    meta = MetaFile(
        magic=head[0],
        version=head[1],
        header_size=head[2],
        convert_abi=head[3],
        reserved0=head[4],
        layout_hash=head[5],
        mesh_group_id=head[6],
        dxil_ms_hash=head[7],
        dxil_ps_hash=head[8],
        dxil_as_hash=head[9],
        root_sig_hash=head[10],
        fast=_unpack_variant(data, 64),
        fallback=_unpack_variant(data, 128),
        bundle_crc32=0,
        reserved=(0, 0, 0),
    )
    tail = META_TAIL_STRUCT.unpack_from(data, META_BUNDLE_CRC_OFFSET)
    meta.bundle_crc32 = tail[0]
    meta.reserved = (tail[1], tail[2], tail[3])
    if meta.magic != META_MAGIC:
        raise BundleError(f"meta.bin: magic inválido 0x{meta.magic:08x}")
    if meta.version != META_VERSION:
        raise BundleError(f"meta.bin: version no soportada {meta.version}")
    if meta.header_size != META_HEADER_SIZE:
        raise BundleError(
            f"meta.bin: header_size {meta.header_size} != {META_HEADER_SIZE}"
        )
    if meta.reserved0 != 0:
        raise BundleError("meta.bin: reserved0 != 0")
    if meta.dxil_as_hash == 0:
        if meta.reserved != (0, 0, 0):
            # Hito 8B (Tier-0): (tier0_vs_size, tier0_vs_crc32, 0)
            if meta.reserved[0] == 0 or meta.reserved[1] == 0 or meta.reserved[2] != 0:
                raise BundleError("meta.bin: reserved != 0")
    else:
        # Hito 7 (AS+MS): (as_cs_size, as_cs_crc32, as_payload_bytes)
        if (
            meta.reserved[0] == 0
            or meta.reserved[1] == 0
            or meta.reserved[2] == 0
            or meta.reserved[2] > KAS_MAX_PAYLOAD_BYTES
        ):
            raise BundleError("meta.bin: reserved AS inválido")
    if meta.fast.reserved != (0, 0) or meta.fallback.reserved != (0, 0):
        raise BundleError("meta.bin: VariantMeta.reserved != 0")
    validate_variant_flags("fast", meta.fast, True)
    validate_variant_flags("fallback", meta.fallback, False)
    validate_variant_index_size("fast", meta.fast, True)
    validate_variant_index_size("fallback", meta.fallback, False)
    validate_variant_scratch_offsets("fast", meta.fast)
    validate_variant_scratch_offsets("fallback", meta.fallback)
    validate_fast_scratch_layout("fast", meta.fast)
    return meta


def bundle_dir_for(cache_root: Path, layout_hash: int, convert_abi: int) -> Path:
    return Path(cache_root) / f"v{convert_abi}" / f"{layout_hash & rs.MASK64:016x}"


def load_bundle(
    cache_root: Path,
    layout_hash: int,
    convert_abi: int = rs.KCONVERT_ABI_CURRENT,
) -> Tuple[MetaFile, Dict[str, bytes], str]:
    """Carga y valida un bundle completo.

    Devuelve (meta, artefactos_por_nombre, bundle_crc32) o lanza
    BundleMissing/BundleError. Valida: magic/version/header_size/reserved,
    convert_abi, layout_hash, tamaños y CRC-32 individual de cada artefacto,
    CRC-32 concatenado del bundle y coherencia con bundle.crc32.
    """
    bdir = bundle_dir_for(cache_root, layout_hash, convert_abi)
    if not bdir.is_dir():
        raise BundleMissing(f"directorio de bundle ausente: {bdir}")
    meta_path = bdir / "meta.bin"
    if not meta_path.is_file():
        raise BundleMissing(f"falta meta.bin en {bdir}")
    try:
        meta_raw = meta_path.read_bytes()
    except OSError as exc:
        raise BundleError(f"no se pudo leer meta.bin: {exc}") from exc
    meta = parse_meta_file(meta_raw)
    if meta.convert_abi != convert_abi:
        raise BundleError(
            f"meta.bin.convert_abi {meta.convert_abi} != {convert_abi}"
        )
    if meta.convert_abi != rs.KCONVERT_ABI_CURRENT:
        raise BundleError(
            f"meta.bin.convert_abi {meta.convert_abi} != {rs.KCONVERT_ABI_CURRENT}"
        )
    if meta.layout_hash != (layout_hash & rs.MASK64):
        raise BundleError(
            f"meta.bin.layout_hash 0x{meta.layout_hash:016x} != "
            f"0x{layout_hash & rs.MASK64:016x}"
        )

    variant_specs = (
        (meta.fast, "cs", meta.fast.cs_size, meta.fast.cs_crc32),
        (meta.fast, "vs", meta.fast.vs_size, meta.fast.vs_crc32),
        (meta.fallback, "cs", meta.fallback.cs_size, meta.fallback.cs_crc32),
        (meta.fallback, "vs", meta.fallback.vs_size, meta.fallback.vs_crc32),
    )
    artifacts: Dict[str, bytes] = {}
    chunks: List[bytes] = []
    for fname, (_variant, _kind, size, crc) in zip(BUNDLE_ARTIFACT_NAMES, variant_specs):
        p = bdir / fname
        if size == 0:
            if p.exists():
                try:
                    extra = p.read_bytes()
                except OSError as exc:
                    raise BundleError(f"{fname}: no se pudo leer: {exc}") from exc
                if len(extra) != 0:
                    raise BundleError(
                        f"{fname}: tamaño declarado 0 pero fichero de {len(extra)} B"
                    )
            continue
        if not p.is_file():
            raise BundleError(f"falta artefacto {fname}")
        try:
            payload = p.read_bytes()
        except OSError as exc:
            raise BundleError(f"{fname}: no se pudo leer: {exc}") from exc
        if len(payload) != size:
            raise BundleError(
                f"{fname}: tamaño {len(payload)} != declarado {size}"
            )
        calc_crc = zlib.crc32(payload) & rs.MASK32
        if calc_crc != crc:
            raise BundleError(
                f"{fname}: crc32 0x{calc_crc:08x} != declarado 0x{crc:08x}"
            )
        artifacts[fname] = payload
        chunks.append(payload)

    # Hito 7 (as_cs.dxil) y Hito 8B (tier0_vs.dxil) incluidos en bundle_crc32
    extra_specs: List[Tuple[str, int, int]] = []
    if meta.dxil_as_hash != 0 and meta.reserved[0] > 0:
        extra_specs.append(("as_cs.dxil", meta.reserved[0], meta.reserved[1]))
    elif meta.dxil_as_hash == 0 and meta.reserved[0] > 0:
        extra_specs.append(("tier0_vs.dxil", meta.reserved[0], meta.reserved[1]))
    for fname, size, crc in extra_specs:
        p = bdir / fname
        if not p.is_file():
            raise BundleError(f"falta artefacto {fname}")
        try:
            payload = p.read_bytes()
        except OSError as exc:
            raise BundleError(f"{fname}: no se pudo leer: {exc}") from exc
        if len(payload) != size:
            raise BundleError(
                f"{fname}: tamaño {len(payload)} != declarado {size}"
            )
        calc_crc = zlib.crc32(payload) & rs.MASK32
        if calc_crc != crc:
            raise BundleError(
                f"{fname}: crc32 0x{calc_crc:08x} != declarado 0x{crc:08x}"
            )
        artifacts[fname] = payload
        chunks.append(payload)

    canon_meta = bytearray(meta_raw)
    canon_meta[META_BUNDLE_CRC_OFFSET : META_BUNDLE_CRC_OFFSET + 4] = b"\x00\x00\x00\x00"
    calc_bundle_crc = zlib.crc32(bytes(canon_meta) + b"".join(chunks)) & rs.MASK32
    if meta.bundle_crc32 == 0:
        raise BundleError("meta.bin.bundle_crc32 == 0")
    if calc_bundle_crc != meta.bundle_crc32:
        raise BundleError(
            f"bundle_crc32 0x{meta.bundle_crc32:08x} != calculado 0x{calc_bundle_crc:08x}"
        )

    crc_path = bdir / "bundle.crc32"
    if not crc_path.is_file():
        raise BundleError("falta bundle.crc32")
    try:
        crc_text = crc_path.read_text(encoding="ascii", errors="strict").strip()
    except (OSError, UnicodeDecodeError) as exc:
        raise BundleError(f"bundle.crc32 ilegible: {exc}") from exc
    if not re.fullmatch(r"[0-9a-fA-F]{8}", crc_text):
        raise BundleError(f"bundle.crc32 con formato inválido: {crc_text!r}")
    if int(crc_text, 16) != meta.bundle_crc32:
        raise BundleError(
            f"bundle.crc32 (0x{int(crc_text, 16):08x}) != "
            f"meta.bundle_crc32 (0x{meta.bundle_crc32:08x})"
        )
    return meta, artifacts, meta.bundle_crc32


def validate_meta_against_entry(meta: MetaFile, entry: rs.RegistryEntry) -> None:
    """Comprueba identidad y geometría/metadata del bundle contra la entrada."""
    ident = entry.identity
    geo = entry.geometry
    pairs = (
        ("layout_hash", meta.layout_hash, ident.layout_hash),
        ("dxil_ms_hash", meta.dxil_ms_hash, ident.dxil_ms_hash),
        ("dxil_ps_hash", meta.dxil_ps_hash, ident.dxil_ps_hash),
        ("dxil_as_hash", meta.dxil_as_hash, ident.dxil_as_hash),
        ("root_sig_hash", meta.root_sig_hash, ident.root_sig_hash),
        ("convert_abi", meta.convert_abi, rs.KCONVERT_ABI_CURRENT),
    )
    for name, got, exp in pairs:
        if got != exp:
            raise BundleError(
                f"meta.{name} 0x{got:x} != entrada 0x{exp:x}"
            )
    if entry.classify.convert_abi != rs.KCONVERT_ABI_CURRENT:
        raise BundleError(
            f"entrada.convert_abi {entry.classify.convert_abi} != "
            f"{rs.KCONVERT_ABI_CURRENT}"
        )
    if meta.mesh_group_id != 0 and meta.mesh_group_id != ident.mesh_group_id:
        raise BundleError(
            f"meta.mesh_group_id 0x{meta.mesh_group_id:016x} != "
            f"entrada 0x{ident.mesh_group_id:016x}"
        )
    for vname, v in (("fast", meta.fast), ("fallback", meta.fallback)):
        if not (v.flags & VARIANT_FLAG_AVAILABLE):
            continue
        if v.max_verts != geo.shader_max_verts:
            raise BundleError(
                f"meta.{vname}.max_verts {v.max_verts} != "
                f"shader_max_verts {geo.shader_max_verts}"
            )
        if v.max_prims != geo.shader_max_prims:
            raise BundleError(
                f"meta.{vname}.max_prims {v.max_prims} != "
                f"shader_max_prims {geo.shader_max_prims}"
            )
        if (v.numthreads_x, v.numthreads_y, v.numthreads_z) != (
            geo.numthreads_x,
            geo.numthreads_y,
            geo.numthreads_z,
        ):
            raise BundleError(
                f"meta.{vname}.numthreads ({v.numthreads_x},{v.numthreads_y},"
                f"{v.numthreads_z}) != entrada ({geo.numthreads_x},"
                f"{geo.numthreads_y},{geo.numthreads_z})"
            )
        # ABI 11: VariantMeta.index_size es el tamaño del índice de SALIDA en
        # scratch; no se compara con geo.index_size (índice de ENTRADA del
        # asset). fallback siempre 4; fast en {2,4} con coherencia INDEX_R16.
        if vname == "fallback":
            if v.index_size != 4:
                raise BundleError(
                    f"meta.{vname}.index_size {v.index_size} != 4 "
                    "(fallback siempre usa índice de salida de 4 bytes)"
                )
        else:
            if v.index_size not in (2, 4):
                raise BundleError(
                    f"meta.{vname}.index_size {v.index_size} fuera de {{2,4}}"
                )
            r16 = bool(v.flags & VARIANT_FLAG_INDEX_R16)
            if (v.index_size == 2) != r16:
                raise BundleError(
                    f"meta.{vname}.index_size {v.index_size} incoherente con "
                    f"INDEX_R16={'activo' if r16 else 'inactivo'}"
                )
    fast_available = bool(meta.fast.flags & VARIANT_FLAG_AVAILABLE)
    fast_index_only = fast_available and bool(
        meta.fast.flags & VARIANT_FLAG_INDEX_ONLY
    )
    fallback_available = bool(meta.fallback.flags & VARIANT_FLAG_AVAILABLE)
    # Contrato §1: la variante FAST (VS mode/index-only) exige vertex_bytes=0.
    if fast_available and meta.fast.vertex_bytes != 0:
        raise BundleError(
            f"meta.fast.vertex_bytes {meta.fast.vertex_bytes} != 0 "
            "(FAST es ruta VS mode/index-only)"
        )
    if fast_index_only:
        # Entrada provisional (0) y resultado aplicado (0) deben coincidir:
        # ValidateFastVariant exige entry.geometry.vertex_stride == 0 en FAST.
        if geo.vertex_stride != 0:
            raise BundleError(
                f"entry.geometry.vertex_stride {geo.vertex_stride} != 0 "
                "para variante FAST (VS mode/index-only)"
            )
    elif fallback_available:
        # FALLBACK-only: antes de aplicar se permite el 0 provisional; tras
        # aplicarlo debe ser exactamente meta.fallback.vertex_bytes.
        if geo.vertex_stride not in (0, meta.fallback.vertex_bytes):
            raise BundleError(
                f"entry.geometry.vertex_stride {geo.vertex_stride} incoherente "
                f"con meta.fallback.vertex_bytes {meta.fallback.vertex_bytes}"
            )
    elif geo.vertex_stride != 0:
        raise BundleError(
            f"entry.geometry.vertex_stride {geo.vertex_stride} != 0 "
            "sin variantes disponibles"
        )


def apply_bundle_to_entry(
    entry: rs.RegistryEntry, cache_root: Optional[Path]
) -> BundleApplyResult:
    """Enriquece una entrada con el bundle convertido si es válido.

    Fail-safe: ante cualquier duda/ausencia/error deja artifact_crc32 = 0 y
    devuelve status missing/invalid con el motivo. No muta la entrada salvo
    en caso de bundle totalmente válido.
    """
    if cache_root is None:
        return BundleApplyResult(ok=False, status="not_requested")
    lh = entry.identity.layout_hash
    abi = entry.classify.convert_abi
    bdir = bundle_dir_for(cache_root, lh, abi)
    try:
        meta, _artifacts, bundle_crc = load_bundle(cache_root, lh, abi)
        validate_meta_against_entry(meta, entry)
    except BundleMissing as exc:
        return BundleApplyResult(
            ok=False,
            status="missing",
            error=str(exc),
            bundle_dir=str(bdir),
        )
    except (BundleError, OSError) as exc:
        return BundleApplyResult(
            ok=False,
            status="invalid",
            error=str(exc),
            bundle_dir=str(bdir),
        )

    flags = entry.classify.flags
    fast_available = bool(meta.fast.flags & VARIANT_FLAG_AVAILABLE)
    fallback_available = bool(meta.fallback.flags & VARIANT_FLAG_AVAILABLE)
    fast_ok = fast_available and bool(meta.fast.flags & VARIANT_FLAG_INDEX_ONLY)
    if fast_ok and entry.classify.classification != rs.MregClassification.REJECTED:
        flags |= rs.MregFlags.INDEX_ONLY_FASTPATH
    for v in (meta.fast, meta.fallback):
        if not (v.flags & VARIANT_FLAG_AVAILABLE):
            continue
        if v.flags & VARIANT_FLAG_NAN_SANITIZED:
            flags |= rs.MregFlags.NAN_SANITIZED
        if v.flags & VARIANT_FLAG_NEEDS_LOWER16:
            flags |= rs.MregFlags.NEEDS_LOWER16
    # Sincronización de entry.geometry.vertex_stride con meta.bin:
    #   FAST realmente disponible (AVAILABLE|INDEX_ONLY) => 0 (VS mode)
    #   sin FAST pero con FALLBACK disponible          => fallback.vertex_bytes
    #   sin variantes disponibles                      => 0
    if fast_ok:
        applied_stride = 0
        stride_source = "fast_index_only_vs_mode"
    elif fallback_available:
        applied_stride = meta.fallback.vertex_bytes
        stride_source = "fallback_meta_vertex_bytes"
    else:
        applied_stride = 0
        stride_source = "provisional_zero"
    entry.geometry.vertex_stride = applied_stride
    entry.classify.flags = flags
    entry.classify.entry_crc32 = 0  # se recalcula al serializar el registro
    entry.name_artifact.artifact_crc32 = bundle_crc
    return BundleApplyResult(
        ok=True,
        status="valid",
        error=None,
        artifact_crc32=bundle_crc,
        bundle_dir=str(bdir),
        fast_available=fast_ok,
        vertex_stride=applied_stride,
        vertex_stride_source=stride_source,
    )


# ---------------------------------------------------------------------------
# Construcción de entradas de registro
# ---------------------------------------------------------------------------
def group_to_entry(g: Group) -> rs.RegistryEntry:
    fp = g.fingerprint
    # M-6 (§4.3): en Hito 2 no existen artefactos convertidos/meta.bin; el
    # contrato define vertex_stride como stride empaquetado del fallback
    # (vertex_bytes de meta.bin, 0 en VS mode). Hasta Hito 3 se exporta 0
    # provisional; el stride de entrada del asset solo vive en mesh_report.json.
    geometry = rs.MregGeometry(
        vertex_stride=g.registry_vertex_stride,
        vertex_count=g.vertex_count,
        index_count=g.index_count,
        meshlet_count=g.meshlet_count,
        unique_vertex_index_count=g.unique_vertex_index_count,
        primitive_index_count=g.primitive_index_count,
        meshlet_subset_count=g.meshlet_subset_count,
        index_subset_count=g.index_subset_count,
        last_meshlet_vert_count=g.last_meshlet_vert_count,
        last_meshlet_prim_count=g.last_meshlet_prim_count,
        vertex_attribute_mask=g.vertex_attribute_mask,
        index_size=g.index_size,
        unique_vertex_index_size=g.unique_vertex_index_size,
        shader_max_verts=fp.shader_max_verts,
        shader_max_prims=fp.shader_max_prims,
        numthreads_x=fp.numthreads_x,
        numthreads_y=fp.numthreads_y,
        numthreads_z=fp.numthreads_z,
        output_topology=fp.output_topology,
    )
    identity = rs.MregIdentity(
        mesh_group_id=g.mesh_group_id,
        layout_hash=g.layout_hash,
        dxil_ms_hash=fp.dxil_ms_hash,
        dxil_ps_hash=fp.dxil_ps_hash,
        dxil_as_hash=fp.dxil_as_hash,
        root_sig_hash=fp.root_sig_hash,
        asset_hash=g.asset_hash,
    )
    classify = rs.MregClassify(
        classification=g.classification,
        flags=g.flags,
        convert_abi=rs.KCONVERT_ABI_CURRENT,
        entry_crc32=0,
    )
    limits = rs.MregLimits(
        bbox_min=tuple(f32(x) for x in g.bbox_min),
        bbox_max=tuple(f32(x) for x in g.bbox_max),
        sphere_center=tuple(f32(x) for x in g.sphere_center),
        sphere_radius=f32(g.sphere_radius),
    )
    name_artifact = rs.MregNameArtifact(
        name_offset=rs.KREG_NO_NAME,
        name_length=0,
        artifact_crc32=0,
    )
    return rs.RegistryEntry(
        identity=identity,
        geometry=geometry,
        classify=classify,
        limits=limits,
        name_artifact=name_artifact,
        name=g.name,
    )


# ---------------------------------------------------------------------------
# Análisis principal
# ---------------------------------------------------------------------------
def _member_to_dict(m: Member) -> Dict[str, Any]:
    d = {
        "source": m.source,
        "label": m.label,
        "asset_path": m.asset_path,
        "mesh_index": m.mesh_index,
        "asset_hash": hash_hex(m.asset_hash) if m.asset_hash else None,
        "layout_hash": hash_hex(m.fingerprint.layout_hash),
        "classification": m.classification,
        "classification_name": rs.MregClassification.NAMES[m.classification],
        "flags": m.flags,
        "flags_names": rs.flags_to_names(m.flags),
        "canonical_layout": m.canonical_layout,
        "has_geometry": m.has_geometry,
        "vertex_count": m.vertex_count,
        "index_count": m.index_count,
        "meshlet_count": m.meshlet_count,
        "unique_vertex_index_count": m.unique_vertex_index_count,
        "primitive_index_count": m.primitive_index_count,
        "meshlet_subset_count": m.meshlet_subset_count,
        "index_subset_count": m.index_subset_count,
        "last_meshlet_vert_count": m.last_meshlet_vert_count,
        "last_meshlet_prim_count": m.last_meshlet_prim_count,
        "index_size": m.index_size,
        "unique_vertex_index_size": m.unique_vertex_index_size,
        "vertex_stride": m.vertex_stride,
        "input_vertex_stride": m.vertex_stride,
        "vertex_attribute_mask": m.vertex_attribute_mask,
        "bbox_min": list(m.bbox_min),
        "bbox_max": list(m.bbox_max),
        "sphere_center": list(m.sphere_center),
        "sphere_radius": m.sphere_radius,
        "max_meshlet_verts": m.max_meshlet_verts,
        "max_meshlet_prims": m.max_meshlet_prims,
        "layout_errors": list(m.layout_errors),
        "log_line": m.log_line,
    }
    return d


def _group_to_dict(g: Group, entry: rs.RegistryEntry) -> Dict[str, Any]:
    artifact_crc = entry.name_artifact.artifact_crc32
    artifact_note = None
    if artifact_crc == 0 and g.classification == rs.MregClassification.STATIC_FAST_PATH:
        artifact_note = (
            "artifact_crc32=0: sin bundle convertido aún; el runtime degrada "
            "STATIC_FAST_PATH a FULL_COMPUTE_FALLBACK hasta que exista artefacto"
        )
    if g.registry_vertex_stride_source == "fast_index_only_vs_mode":
        vertex_stride_note = (
            "entry.geometry.vertex_stride=0 por variante FAST index-only "
            "(VS mode, meta.bin.fast.vertex_bytes=0); input_vertex_stride es "
            "el stride de entrada del asset MSHL y solo se conserva en el reporte"
        )
    elif g.registry_vertex_stride_source == "fallback_meta_vertex_bytes":
        vertex_stride_note = (
            "entry.geometry.vertex_stride=%d = meta.bin.fallback.vertex_bytes "
            "aplicado desde el bundle convertido (sin FAST disponible); "
            "input_vertex_stride es el stride de entrada del asset MSHL y solo "
            "se conserva en el reporte" % g.registry_vertex_stride
        )
    else:
        vertex_stride_note = (
            "entry.geometry.vertex_stride=0 provisional (sin bundle/variante "
            "aplicable en --cache-root; stride empaquetado del fallback requiere "
            "meta.bin del bundle convertido, 0 en VS mode); input_vertex_stride "
            "es el stride de entrada del asset MSHL y solo se conserva en el "
            "reporte"
        )
    d: Dict[str, Any] = {
        "mesh_group_id": hash_hex(g.mesh_group_id),
        "layout_hash": hash_hex(g.layout_hash),
        "name": g.name,
        "entry_index": g.entry_index,
        "classification": g.classification,
        "classification_name": rs.MregClassification.NAMES[g.classification],
        "effective_decision": rs.effective_decision(entry),
        "effective_decision_name": rs.MregClassification.NAMES[
            rs.effective_decision(entry)
        ],
        "flags": entry.classify.flags,
        "flags_names": rs.flags_to_names(entry.classify.flags),
        "fallback_required": rs.is_fallback_required(entry.classify.flags),
        "convert_abi": rs.KCONVERT_ABI_CURRENT,
        "artifact_crc32": artifact_crc,
        "artifact_note": artifact_note,
        "has_geometry": g.has_geometry,
        "asset_hash": hash_hex(g.asset_hash) if g.asset_hash else None,
        "asset_hash_note": (
            None
            if g.asset_hash
            else "0 sin valor único: el grupo agrega varios assets/hashes distintos "
            "(ver asset_hash por miembro)"
        ),
        "shader": {
            "dxil_ms_hash": hash_hex(g.fingerprint.dxil_ms_hash),
            "dxil_ps_hash": hash_hex(g.fingerprint.dxil_ps_hash),
            "dxil_as_hash": hash_hex(g.fingerprint.dxil_as_hash),
            "root_sig_hash": hash_hex(g.fingerprint.root_sig_hash),
            "numthreads": [
                g.fingerprint.numthreads_x,
                g.fingerprint.numthreads_y,
                g.fingerprint.numthreads_z,
            ],
            "shader_max_verts": g.fingerprint.shader_max_verts,
            "shader_max_prims": g.fingerprint.shader_max_prims,
            "output_topology": g.fingerprint.output_topology,
            "needs_lower16": g.fingerprint.needs_lower16,
        },
        "input_vertex_stride": g.vertex_stride,
        "registry_vertex_stride": g.registry_vertex_stride,
        "registry_vertex_stride_source": g.registry_vertex_stride_source,
        "vertex_stride_source": g.registry_vertex_stride_source,
        "vertex_stride_note": vertex_stride_note,
        "maxima": {
            "vertex_stride": g.vertex_stride,
            "vertex_count": g.vertex_count,
            "index_count": g.index_count,
            "meshlet_count": g.meshlet_count,
            "unique_vertex_index_count": g.unique_vertex_index_count,
            "primitive_index_count": g.primitive_index_count,
            "meshlet_subset_count": g.meshlet_subset_count,
            "index_subset_count": g.index_subset_count,
            "last_meshlet_vert_count": g.last_meshlet_vert_count,
            "last_meshlet_prim_count": g.last_meshlet_prim_count,
            "vertex_attribute_mask": g.vertex_attribute_mask,
            "index_size": g.index_size,
            "unique_vertex_index_size": g.unique_vertex_index_size,
        },
        "bbox_min": list(g.bbox_min),
        "bbox_max": list(g.bbox_max),
        "sphere_center": list(g.sphere_center),
        "sphere_radius": g.sphere_radius,
        "collision_groups": g.collision_groups,
        "collision_resolution": g.collision_resolution,
        "warnings": list(g.warnings),
        "members": [_member_to_dict(m) for m in g.members],
    }
    if g.bundle_status is not None and g.bundle_status != "not_requested":
        d["bundle"] = {
            "status": g.bundle_status,
            "dir": g.bundle_dir,
            "error": g.bundle_error,
            "fast_available": g.bundle_fast_available,
            "artifact_crc32": artifact_crc,
            "artifact_crc32_hex": (
                f"0x{artifact_crc:08x}" if artifact_crc else None
            ),
            "vertex_stride": entry.geometry.vertex_stride,
            "vertex_stride_source": g.registry_vertex_stride_source,
        }
    return d


def analyze(
    assets_root: Path,
    logs_path: Path,
    out_dir: Path,
    cache_root: Optional[Path] = None,
) -> Tuple[bytes, Dict[str, Any]]:
    warnings: List[str] = []
    invalid_assets: List[Dict[str, Any]] = []
    assets_report: List[Dict[str, Any]] = []
    candidates: List[Tuple[Path, str]] = []

    scanned_files = 0
    ignored_non_mshl = 0
    if not assets_root.is_dir():
        warnings.append(f"--assets-root no es un directorio: {assets_root}")
        root_resolved = assets_root.resolve()
    else:
        root_resolved = assets_root.resolve()
        all_files = sorted(
            (p for p in root_resolved.rglob("*") if p.is_file()),
            key=lambda p: p.as_posix(),
        )
        for p in all_files:
            scanned_files += 1
            try:
                with p.open("rb") as f:
                    head = f.read(4)
            except OSError as exc:
                invalid_assets.append(
                    {
                        "path": p.relative_to(root_resolved).as_posix(),
                        "reason": f"no se pudo leer: {exc}",
                    }
                )
                continue
            if len(head) == 4 and struct.unpack("<I", head)[0] == MSHL_PROLOG:
                candidates.append((p, p.relative_to(root_resolved).as_posix()))
            else:
                ignored_non_mshl += 1

    # Metadatos base de shaders sintéticos
    synth = derive_synthetic_shader_info(assets_root)

    # Parsear logs antes de decidir fingerprints de assets
    base_meta = {
        "numthreads_x": synth["numthreads_x"],
        "numthreads_y": synth["numthreads_y"],
        "numthreads_z": synth["numthreads_z"],
        "shader_max_verts": synth["shader_max_verts"],
        "shader_max_prims": synth["shader_max_prims"],
        "output_topology": synth["output_topology"],
        "needs_lower16": synth["needs_lower16"],
    }
    logs = parse_logs(logs_path, base_meta)
    warnings.extend(logs.warnings)

    # PSOs capturados: clasificar y elegir fingerprint primario para assets
    captured_records: List[Tuple[PsoRecord, LayoutFingerprint, int, int]] = []
    for rec in logs.pso_events:
        cls, flags = classify_pso(rec)
        fp = make_fingerprint(
            {
                "dxil_ms_hash": rec.ms_hash or 0,
                "dxil_ps_hash": rec.ps_hash or 0,
                "dxil_as_hash": rec.as_hash or 0,
                "root_sig_hash": rec.root_sig_hash or 0,
            },
            rec.metadata,
        )
        captured_records.append((rec, fp, cls, flags))

    # Agrupar PSOs capturados por layout_hash para fusionarlos conservadoramente
    # (mismos hashes => mismo layout; no deben descartarse flags de deformación).
    captured_by_layout: Dict[
        int, List[Tuple[PsoRecord, LayoutFingerprint, int, int]]
    ] = {}
    for item in captured_records:
        captured_by_layout.setdefault(item[1].layout_hash, []).append(item)

    primary: Optional[Tuple[PsoRecord, LayoutFingerprint, int, int]] = None
    # Preferir un PSO estático utilizable; si no, el primero con ms_hash
    for item in captured_records:
        rec, fp, cls, flags = item
        if (
            cls == rs.MregClassification.STATIC_FAST_PATH
            and rec.ms_hash
            and rec.valid_root_sig
        ):
            primary = item
            break
    if primary is None:
        for item in captured_records:
            if item[0].ms_hash:
                primary = item
                break
    if primary is None and captured_records:
        primary = captured_records[0]

    hash_source = "captured" if primary is not None else "synthetic_offline"
    if primary is not None:
        p_fp = primary[1]
        asset_hashes = {
            "dxil_ms_hash": p_fp.dxil_ms_hash,
            "dxil_ps_hash": p_fp.dxil_ps_hash,
            "dxil_as_hash": p_fp.dxil_as_hash,
            "root_sig_hash": p_fp.root_sig_hash,
        }
        asset_meta = {
            "numthreads_x": p_fp.numthreads_x,
            "numthreads_y": p_fp.numthreads_y,
            "numthreads_z": p_fp.numthreads_z,
            "shader_max_verts": p_fp.shader_max_verts,
            "shader_max_prims": p_fp.shader_max_prims,
            "output_topology": p_fp.output_topology,
            "needs_lower16": p_fp.needs_lower16,
        }
    else:
        asset_hashes = {
            "dxil_ms_hash": synth["dxil_ms_hash"],
            "dxil_ps_hash": synth["dxil_ps_hash"],
            "dxil_as_hash": synth["dxil_as_hash"],
            "root_sig_hash": synth["root_sig_hash"],
        }
        asset_meta = base_meta
        p_fp = None

    # Parsear assets candidatos
    asset_members: List[Member] = []
    for path, rel in candidates:
        try:
            raw = path.read_bytes()
        except OSError as exc:
            invalid_assets.append({"path": rel, "reason": f"no se pudo leer: {exc}"})
            continue
        try:
            parsed = parse_mshl(raw, rel)
        except MshlError as exc:
            invalid_assets.append(
                {"path": rel, "size": len(raw), "reason": str(exc)}
            )
            continue
        fp = make_fingerprint(asset_hashes, asset_meta)
        asset_report = {
            "path": rel,
            "file_name": path.name,
            "size": parsed.size,
            "asset_hash": hash_hex(parsed.asset_hash),
            "header": {
                "prolog": f"0x{parsed.prolog:08x}",
                "version": parsed.version,
                "mesh_count": parsed.mesh_count,
                "accessor_count": parsed.accessor_count,
                "buffer_view_count": parsed.buffer_view_count,
                "buffer_size": parsed.buffer_size,
                "metadata_size": parsed.metadata_size,
            },
            "meshes": [],
        }
        for mesh in parsed.meshes:
            # Determinar flags/clasificación del asset fusionando de forma
            # conservadora TODOS los PSO capturados con el mismo layout_hash
            # (OR de flags y peor clasificación; nunca se pierde SKINNING/MORPH).
            matching_psos = captured_by_layout.get(fp.layout_hash, [])
            if matching_psos:
                base_cls, flags = merge_pso_records(matching_psos)
            else:
                base_cls = rs.MregClassification.STATIC_FAST_PATH
                flags = 0
                if not (asset_hashes["dxil_ms_hash"] and asset_hashes["root_sig_hash"]):
                    flags |= rs.MregFlags.UNKNOWN_LAYOUT
                    base_cls = rs.MregClassification.FULL_COMPUTE_FALLBACK
            if asset_meta.get("needs_lower16"):
                flags |= rs.MregFlags.NEEDS_LOWER16
            if mesh.canonical_layout:
                flags |= rs.MregFlags.ASSET_VERIFIED
            else:
                flags |= rs.MregFlags.UNKNOWN_LAYOUT
                flags |= rs.MregFlags.ASSET_VERIFIED
                if base_cls == rs.MregClassification.STATIC_FAST_PATH:
                    base_cls = rs.MregClassification.FULL_COMPUTE_FALLBACK
            if rs.MregFlags.AMPLIFICATION & flags:
                cls = rs.MregClassification.REJECTED
            elif base_cls == rs.MregClassification.REJECTED:
                cls = rs.MregClassification.REJECTED
            elif rs.is_fallback_required(flags) or base_cls != rs.MregClassification.STATIC_FAST_PATH:
                cls = (
                    rs.MregClassification.FULL_COMPUTE_FALLBACK
                    if base_cls != rs.MregClassification.REJECTED
                    else rs.MregClassification.REJECTED
                )
            else:
                cls = rs.MregClassification.STATIC_FAST_PATH

            member = Member(
                source="asset",
                label=f"{rel}#{mesh.mesh_index}",
                asset_path=rel,
                mesh_index=mesh.mesh_index,
                asset_hash=parsed.asset_hash,
                fingerprint=fp,
                classification=cls,
                flags=flags,
                has_geometry=True,
                vertex_stride=mesh.vertex_stride,
                vertex_attribute_mask=mesh.vertex_attribute_mask,
                attribute_offsets=tuple(
                    sorted((a["name"], a["offset"]) for a in mesh.attributes)
                ),
                attributes=mesh.attributes,
                vertex_count=mesh.vertex_count,
                index_count=mesh.index_count,
                meshlet_count=mesh.meshlet_count,
                unique_vertex_index_count=mesh.unique_vertex_index_count,
                primitive_index_count=mesh.primitive_index_count,
                meshlet_subset_count=mesh.meshlet_subset_count,
                index_subset_count=mesh.index_subset_count,
                last_meshlet_vert_count=mesh.last_meshlet_vert_count,
                last_meshlet_prim_count=mesh.last_meshlet_prim_count,
                index_size=mesh.index_size,
                unique_vertex_index_size=mesh.unique_vertex_index_size,
                bbox_min=mesh.bbox_min,
                bbox_max=mesh.bbox_max,
                sphere_center=mesh.sphere_center,
                sphere_radius=mesh.sphere_radius,
                canonical_layout=mesh.canonical_layout,
                layout_errors=list(mesh.layout_errors),
                max_meshlet_verts=mesh.max_meshlet_verts,
                max_meshlet_prims=mesh.max_meshlet_prims,
            )
            asset_members.append(member)
            asset_report["meshes"].append(
                {
                    "mesh_index": mesh.mesh_index,
                    "vertex_count": mesh.vertex_count,
                    "index_count": mesh.index_count,
                    "meshlet_count": mesh.meshlet_count,
                    "unique_vertex_index_count": mesh.unique_vertex_index_count,
                    "primitive_index_count": mesh.primitive_index_count,
                    "meshlet_subset_count": mesh.meshlet_subset_count,
                    "index_subset_count": mesh.index_subset_count,
                    "last_meshlet_vert_count": mesh.last_meshlet_vert_count,
                    "last_meshlet_prim_count": mesh.last_meshlet_prim_count,
                    "index_size": mesh.index_size,
                    "unique_vertex_index_size": mesh.unique_vertex_index_size,
                    "vertex_attribute_mask": mesh.vertex_attribute_mask,
                    "vertex_stride": mesh.vertex_stride,
                    "input_vertex_stride": mesh.vertex_stride,
                    "registry_vertex_stride": 0,
                    "attributes": mesh.attributes,
                    "bbox_min": list(mesh.bbox_min),
                    "bbox_max": list(mesh.bbox_max),
                    "sphere_center": list(mesh.sphere_center),
                    "sphere_radius": mesh.sphere_radius,
                    "max_meshlet_verts": mesh.max_meshlet_verts,
                    "max_meshlet_prims": mesh.max_meshlet_prims,
                    "canonical_layout": mesh.canonical_layout,
                    "layout_errors": mesh.layout_errors,
                }
            )
        assets_report.append(asset_report)

    # Miembros de PSOs capturados: los que comparten layout_hash con algún
    # grupo de assets ya se fusionaron conservadoramente en esos miembros
    # (OR de flags y peor clasificación); no se duplican como log-only. El
    # resto de layout_hash (o todos si no hay assets) crea grupos log-only.
    asset_layout_hashes = {m.fingerprint.layout_hash for m in asset_members}
    log_members: List[Member] = []
    for lh in sorted(captured_by_layout.keys()):
        items = captured_by_layout[lh]
        if lh in asset_layout_hashes:
            continue
        cls, flags = merge_pso_records(items)
        rec0, fp0 = items[0][0], items[0][1]
        # Sin asset verificado no es seguro declarar STATIC_FAST_PATH para el
        # fingerprint primario.
        if (
            not asset_members
            and primary is not None
            and lh == primary[1].layout_hash
            and cls == rs.MregClassification.STATIC_FAST_PATH
        ):
            cls = rs.MregClassification.FULL_COMPUTE_FALLBACK
            flags |= rs.MregFlags.UNKNOWN_GROUP
        log_members.append(
            Member(
                source="log_pso",
                label=f"pso@{rec0.line}",
                asset_path=None,
                mesh_index=None,
                asset_hash=0,
                fingerprint=fp0,
                classification=cls,
                flags=flags,
                has_geometry=False,
                vertex_stride=0,
                vertex_attribute_mask=0,
                attribute_offsets=(),
                log_line=rec0.line,
            )
        )

    # Agrupación inicial por clase de layout compatible
    all_members = asset_members + log_members
    buckets: Dict[Tuple[Any, ...], List[Member]] = {}
    for m in all_members:
        key = m.vertex_layout_sig if m.has_geometry else (
            m.fingerprint.layout_hash,
            "log_only",
            m.classification,
            m.flags,
        )
        buckets.setdefault(key, []).append(m)

    initial_groups = [aggregate_group(ms) for ms in buckets.values()]

    # Resolver colisiones de layout_hash (unicidad obligatoria)
    by_layout: Dict[int, List[Group]] = {}
    for g in initial_groups:
        by_layout.setdefault(g.layout_hash, []).append(g)

    final_groups: List[Group] = []
    for lh in sorted(by_layout.keys()):
        gs = by_layout[lh]
        if len(gs) == 1:
            final_groups.append(gs[0])
        else:
            merged = merge_collision_groups(gs)
            final_groups.append(merged)
            warnings.append(
                f"layout_hash {hash_hex(lh)} colisionó entre {len(gs)} grupos; "
                f"resolución={merged.collision_resolution}"
            )

    final_groups.sort(key=lambda g: (g.layout_hash, g.mesh_group_id))
    entries: List[rs.RegistryEntry] = []
    group_reports: List[Dict[str, Any]] = []
    bundles_valid = 0
    bundles_missing = 0
    bundles_invalid = 0
    for idx, g in enumerate(final_groups):
        g.entry_index = idx
        ent = group_to_entry(g)
        if cache_root is not None:
            res = apply_bundle_to_entry(ent, cache_root)
            g.artifact_crc32 = ent.name_artifact.artifact_crc32
            g.flags = ent.classify.flags
            g.bundle_status = res.status
            g.bundle_dir = res.bundle_dir
            g.bundle_error = res.error
            g.bundle_fast_available = res.fast_available
            g.registry_vertex_stride = ent.geometry.vertex_stride
            g.registry_vertex_stride_source = res.vertex_stride_source
            if res.ok:
                bundles_valid += 1
            else:
                if res.status == "missing":
                    bundles_missing += 1
                else:
                    bundles_invalid += 1
                msg = (
                    f"bundle {res.status} para layout_hash {hash_hex(g.layout_hash)} "
                    f"({res.error}); se mantiene artifact_crc32=0 (fallback)"
                )
                warnings.append(msg)
                g.warnings.append(msg)
        # Verificación defensiva de dominios antes de escribir
        errs = rs.validate_entry_domains(ent)
        if errs:
            raise MshlError(
                f"grupo {g.name} produjo entrada fuera de dominio: {'; '.join(errs)}"
            )
        entries.append(ent)
        group_reports.append(_group_to_dict(g, ent))

    registry_bytes = rs.build_registry_bytes(entries)
    # Validar el bin generado con el lector del schema
    rs.read_registry_bytes(registry_bytes)

    # Reporte de logs
    pso_events_report = []
    for rec, fp, cls, flags in captured_records:
        pso_events_report.append(
            {
                "line": rec.line,
                "pso_va": rec.raw.get("pso_va"),
                "ms_hash": hash_hex(rec.ms_hash) if rec.ms_hash else None,
                "ps_hash": hash_hex(rec.ps_hash) if rec.ps_hash else None,
                "as_hash": hash_hex(rec.as_hash) if rec.as_hash else None,
                "root_sig_hash": (
                    hash_hex(rec.root_sig_hash) if rec.root_sig_hash else None
                ),
                "root_sig_hash_source": rec.root_sig_source,
                "layout_hash": hash_hex(fp.layout_hash),
                "classification": cls,
                "classification_name": rs.MregClassification.NAMES[cls],
                "flags": flags,
                "flags_names": rs.flags_to_names(flags),
            }
        )
    log_report = {
        "path": str(logs_path),
        "exists": logs.exists,
        "lines_total": logs.lines_total,
        "blank_lines": logs.blank_lines,
        "invalid_lines_count": len(logs.invalid_lines),
        "invalid_lines": logs.invalid_lines,
        "event_counts": dict(sorted(logs.event_counts.items())),
        "pso_events": pso_events_report,
        "dispatch_mesh": {
            "count": logs.event_counts.get("dispatch_mesh", 0),
            "events": logs.dispatch_events,
            "truncated": logs.event_counts.get("dispatch_mesh", 0) > len(logs.dispatch_events),
        },
        "execute_indirect_mesh": {
            "count": logs.event_counts.get("execute_indirect_mesh", 0),
            "events": logs.indirect_events,
            "truncated": logs.event_counts.get("execute_indirect_mesh", 0)
            > len(logs.indirect_events),
        },
    }

    # Resumen de hashes/sintéticos
    hashes_report = {
        "source": hash_source,
        "synthetic": primary is None,
        "dxil_ms_hash": hash_hex(asset_hashes["dxil_ms_hash"]),
        "dxil_ps_hash": hash_hex(asset_hashes["dxil_ps_hash"]),
        "dxil_as_hash": hash_hex(asset_hashes["dxil_as_hash"]),
        "root_sig_hash": hash_hex(asset_hashes["root_sig_hash"]),
        "convert_abi": rs.KCONVERT_ABI_CURRENT,
        "layout_version": rs.KLAYOUT_VERSION,
        "numthreads": [
            asset_meta["numthreads_x"],
            asset_meta["numthreads_y"],
            asset_meta["numthreads_z"],
        ],
        "shader_max_verts": asset_meta["shader_max_verts"],
        "shader_max_prims": asset_meta["shader_max_prims"],
        "output_topology": asset_meta["output_topology"],
        "needs_lower16": asset_meta["needs_lower16"],
        "synthetic_sources": {
            "note": (
                "Los hashes sintéticos offline derivan de SHA-256 del contenido "
                "normalizado (UTF-8 sin BOM, CRLF->LF, rstrip+nueva línea final) "
                "de MeshletMS.hlsl/MeshletPS.hlsl del sample; root_sig_hash es "
                "SHA-256 del texto canónico documentado. NO son hashes DXIL "
                "compilados ni firmas COM."
            ),
            "normalization": (
                "decode utf-8-sig; replace CRLF/CR->LF; rstrip() por línea; "
                "eliminar líneas vacías finales; añadir un '\\n'; SHA-256[:8] LE"
            ),
            "ms_path": str(synth["ms_path"]) if synth["ms_path"] else None,
            "ps_path": str(synth["ps_path"]) if synth["ps_path"] else None,
            "ms_normalized_sha256": synth["ms_norm_sha256"],
            "ps_normalized_sha256": synth["ps_norm_sha256"],
            "root_sig_canonical_text": ROOT_SIG_CANONICAL_TEXT,
            "root_sig_canonical_sha256": hashlib.sha256(
                ROOT_SIG_CANONICAL_TEXT.encode("utf-8")
            ).hexdigest(),
        },
        "captured_hash_conversion": (
            "hex string -> primeros 16 hex chars (8 bytes del digest SHA-256) "
            "interpretados como uint64 little-endian"
        ),
    }

    summary = {
        "scanned_files": scanned_files,
        "mshl_candidates": len(candidates),
        "ignored_non_mshl_files": ignored_non_mshl,
        "parsed_assets": len(assets_report),
        "parsed_meshes": len(asset_members),
        "invalid_assets": len(invalid_assets),
        "groups": len(final_groups),
        "registry_entries": len(entries),
        "registry_total_size": len(registry_bytes),
        "registry_crc32": f"0x{struct.unpack_from('<I', registry_bytes, 44)[0]:08x}",
        "log_lines": logs.lines_total,
        "log_invalid_lines": len(logs.invalid_lines),
        "log_pso_events": len(logs.pso_events),
        "log_dispatch_mesh_events": logs.event_counts.get("dispatch_mesh", 0),
        "log_execute_indirect_mesh_events": logs.event_counts.get(
            "execute_indirect_mesh", 0
        ),
        "warnings": len(warnings),
    }
    if cache_root is not None:
        summary["bundles_valid"] = bundles_valid
        summary["bundles_missing"] = bundles_missing
        summary["bundles_invalid"] = bundles_invalid
        summary["fast_path_entries"] = sum(
            1
            for e in entries
            if rs.effective_decision(e) == rs.MregClassification.STATIC_FAST_PATH
        )

    arguments_report = {
        "assets_root": str(assets_root),
        "logs": str(logs_path),
        "out_dir": str(out_dir),
    }
    notes_extra: List[str] = []
    if cache_root is not None:
        arguments_report["cache_root"] = str(cache_root)
        notes_extra.extend(
            [
                "--cache-root activo: artifact_crc32 se rellena con el "
                "bundle_crc32 de <cache_root>/v<convert_abi>/<layout_hash_hex16>/"
                " (meta.bin + artefactos fast_cs/fast_vs/fallback_cs/fallback_vs); "
                "bundle ausente/corrupto/incoherente => artifact_crc32=0 y warning",
                "uso normal Hito 3/4: --assets-root <assets> --logs "
                "<logs/capture.jsonl> --cache-root <cache_root>; el Hito 4 "
                "(mesh_warmer) automatizará conversión + análisis para habilitar "
                "la ruta FAST (INDEX_ONLY_FASTPATH + artifact_crc32 != 0)",
            ]
        )

    report = {
        "schema": "mesh_report.v1",
        "environment": {
            "tool": "tools/analyze_meshes.py",
            "python_version": sys.version.split()[0],
            "registry_contract": {
                "magic": f"0x{rs.KREG_MAGIC:08x}",
                "version": rs.KREG_VERSION,
                "header_size": rs.KREG_HEADER_SIZE,
                "entry_size": rs.KREG_ENTRY_SIZE,
            },
            "arguments": arguments_report,
            "notes": [
                "classification enum: UNKNOWN=0, STATIC_FAST_PATH=1, "
                "FULL_COMPUTE_FALLBACK=2 (DYNAMIC_FALLBACK), REJECTED=3",
                "assets estáticos sin artefacto convertido: classification=1 "
                "con flags ASSET_VERIFIED y artifact_crc32=0; el runtime degrada "
                "a FULL_COMPUTE_FALLBACK hasta que exista bundle",
                "assets inválidos se registran en invalid_assets y no se escriben "
                "en mesh_registry.bin",
                "M-6: MregGeometry.vertex_stride se sincroniza con meta.bin al "
                "aplicar un bundle válido con --cache-root (0 si FAST "
                "AVAILABLE|INDEX_ONLY / VS mode; meta.fallback.vertex_bytes si "
                "solo hay FALLBACK disponible); sin bundle aplicable queda 0 "
                "provisional. El stride de entrada del asset solo se conserva "
                "en mesh_report.json (input_vertex_stride) y el origen del valor "
                "aplicado en registry_vertex_stride_source",
            ]
            + notes_extra,
        },
        "summary": summary,
        "hashes": hashes_report,
        "assets": sorted(assets_report, key=lambda a: a["path"]),
        "invalid_assets": sorted(invalid_assets, key=lambda a: a["path"]),
        "groups": group_reports,
        "log": log_report,
        "warnings": warnings,
    }
    report_bytes = (
        json.dumps(report, indent=2, sort_keys=True, ensure_ascii=False) + "\n"
    ).encode("utf-8")
    return registry_bytes, {"report_bytes": report_bytes, "report": report}


def write_atomic(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(
        prefix=path.name + ".", suffix=".tmp", dir=str(path.parent)
    )
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_name, path)
    except BaseException:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def main(argv: Optional[Sequence[str]] = None) -> int:
    default_assets = (
        REPO_ROOT
        / "refs"
        / "D3D12MeshShaders"
        / "Samples"
    )
    default_logs = REPO_ROOT / "logs" / "capture.jsonl"
    default_out = REPO_ROOT / "logs"
    ap = argparse.ArgumentParser(
        description="Analiza assets MSHL v0 y logs capture.jsonl; genera mesh_registry.bin"
    )
    ap.add_argument("--out-dir", default=str(default_out))
    ap.add_argument("--assets-root", default=str(default_assets))
    ap.add_argument("--logs", default=str(default_logs))
    ap.add_argument(
        "--cache-root",
        default="",
        help=(
            "directorio raíz de bundles convertidos "
            "<cache_root>/v<convert_abi>/<layout_hash_hex16>/ (vacío = no "
            "consultar bundles; artifact_crc32=0 y fallback). Con --assets-root "
            "y --logs permite habilitar STATIC_FAST_PATH cuando los bundles son "
            "válidos; el Hito 4 (mesh_warmer) lo automatizará"
        ),
    )
    args = ap.parse_args(argv)

    assets_root = Path(args.assets_root)
    logs_path = Path(args.logs)
    out_dir = Path(args.out_dir)
    cache_root = Path(args.cache_root) if args.cache_root else None

    try:
        registry_bytes, extra = analyze(
            assets_root, logs_path, out_dir, cache_root=cache_root
        )
    except (MshlError, rs.RegistryError, OSError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    bin_path = out_dir / "mesh_registry.bin"
    report_path = out_dir / "mesh_report.json"
    write_atomic(bin_path, registry_bytes)
    write_atomic(report_path, extra["report_bytes"])
    rep = extra["report"]
    print(
        f"OK: {rep['summary']['groups']} grupo(s), "
        f"{rep['summary']['registry_entries']} entrada(s), "
        f"{rep['summary']['parsed_assets']} asset(s), "
        f"{rep['summary']['invalid_assets']} inválido(s) -> {bin_path}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
