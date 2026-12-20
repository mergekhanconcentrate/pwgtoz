# 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
"""Paridad real de contrato binario: shared/mesh_registry.h <-> tools/registry_schema.py.

Este test NO compara copias hardcodeadas de constantes/offsets: parsea el
header C++ (constexpr, enum class, structs empaquetados y static_assert) y lo
contrasta contra los valores, formatos `struct.Struct` y diccionarios de
offsets exportados por tools/registry_schema.py. Si un tamaño, offset, tipo,
flag, enum o máscara cambia en un lado sin cambiar en el otro, el test falla.

No usa dependencias externas (solo stdlib + unittest).
"""
from __future__ import annotations

import re
import struct
import sys
import unittest
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import registry_schema as rs  # noqa: E402

HEADER_PATH = REPO_ROOT / "shared" / "mesh_registry.h"


class ContractParityError(AssertionError):
    """Desajuste de contrato binario o constructo C++ esperado no encontrado."""


# ---------------------------------------------------------------------------
# Tipos primitivos C++ soportados por el parser (limitado al estilo del header)
# ---------------------------------------------------------------------------
# tipo C++ -> (carácter de struct.Struct, tamaño en bytes)
_PRIMITIVE_TYPES: Dict[str, Tuple[str, int]] = {
    "uint8_t": ("B", 1),
    "int8_t": ("b", 1),
    "char": ("c", 1),
    "bool": ("?", 1),
    "uint16_t": ("H", 2),
    "int16_t": ("h", 2),
    "uint32_t": ("I", 4),
    "int32_t": ("i", 4),
    "uint64_t": ("Q", 8),
    "int64_t": ("q", 8),
    "float": ("f", 4),
    "double": ("d", 8),
}

_SCHEMA_CHAR_TO_CPP: Dict[str, str] = {
    "B": "uint8_t",
    "b": "int8_t",
    "H": "uint16_t",
    "h": "int16_t",
    "I": "uint32_t",
    "i": "int32_t",
    "Q": "uint64_t",
    "q": "int64_t",
    "f": "float",
    "d": "double",
}

# Struct C++ esperado -> atributo struct.Struct en registry_schema.py
STRUCT_SCHEMA_ATTR: Dict[str, str] = {
    "MregHeader": "HEADER_STRUCT",
    "MregIdentity": "IDENTITY_STRUCT",
    "MregGeometry": "GEOMETRY_STRUCT",
    "MregClassify": "CLASSIFY_STRUCT",
    "MregLimits": "LIMITS_STRUCT",
    "MregNameArtifact": "NAME_ARTIFACT_STRUCT",
    "MregEntry": "ENTRY_STRUCT",
}

REQUIRED_HEADER_CONSTANTS: Tuple[str, ...] = (
    "kMregMagic",
    "kMregVersion",
    "kMregHeaderSize",
    "kMregEntrySize",
    "kMregEntriesOffset",
    "kMregIndexEmpty",
    "kMregNoName",
    "kLayoutMagic",
    "kLayoutVersion",
    "kLayoutPolicyNeedsLower16",
    "kFallbackRequiredMask",
    "kVertexAttrPosition",
    "kVertexAttrNormal",
    "kVertexAttrTexCoord",
    "kVertexAttrTangent",
    "kVertexAttrBitangent",
    "kConvertAbiCurrent",
    "kKnownFlagsMask",
    "kHeaderFlagsKnownMask",
)

# Constante camelCase (header/schema) -> constante UPPER usada internamente por
# registry_schema.py. Ambas deben coincidir con el header.
SCHEMA_UPPER_CONSTANT_MAP: Dict[str, str] = {
    "kMregMagic": "KREG_MAGIC",
    "kMregVersion": "KREG_VERSION",
    "kMregHeaderSize": "KREG_HEADER_SIZE",
    "kMregEntrySize": "KREG_ENTRY_SIZE",
    "kMregEntriesOffset": "KREG_ENTRIES_OFFSET",
    "kMregIndexEmpty": "KREG_INDEX_EMPTY",
    "kMregNoName": "KREG_NO_NAME",
    "kLayoutMagic": "KLAYOUT_MAGIC",
    "kLayoutVersion": "KLAYOUT_VERSION",
    "kLayoutPolicyNeedsLower16": "KLAYOUT_POLICY_NEEDS_LOWER16",
    "kFallbackRequiredMask": "KFALLBACK_REQUIRED_MASK",
    "kVertexAttrPosition": "KVERTEX_ATTR_POSITION",
    "kVertexAttrNormal": "KVERTEX_ATTR_NORMAL",
    "kVertexAttrTexCoord": "KVERTEX_ATTR_TEXCOORD",
    "kVertexAttrTangent": "KVERTEX_ATTR_TANGENT",
    "kVertexAttrBitangent": "KVERTEX_ATTR_BITANGENT",
    "kConvertAbiCurrent": "KCONVERT_ABI_CURRENT",
    "kKnownFlagsMask": "KKNOWN_FLAGS_MASK",
    "kHeaderFlagsKnownMask": "KHEADER_FLAGS_KNOWN_MASK",
}

REQUIRED_ENUMS: Tuple[str, ...] = (
    "MregClassification",
    "MregFlags",
    "MregHeaderFlags",
    "MregOutputTopology",
)


# ---------------------------------------------------------------------------
# Modelo parseado del header
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class StructField:
    type: str
    name: str
    count: int = 1


@dataclass
class CppStruct:
    name: str
    fields: List[StructField]


@dataclass
class CppEnum:
    name: str
    underlying: str
    items: Dict[str, int]
    item_exprs: Dict[str, Optional[str]] = field(default_factory=dict)


@dataclass(frozen=True)
class StaticAssert:
    terms: Tuple[Tuple[str, ...], ...]
    expected: int
    message: str


@dataclass
class ParsedHeader:
    constants: Dict[str, int]
    constant_types: Dict[str, str]
    macros: Dict[str, int]
    enums: Dict[str, CppEnum]
    structs: Dict[str, CppStruct]
    static_asserts: List[StaticAssert]
    mix64_constants: List[int]


@dataclass
class StructLayouts:
    sizes: Dict[str, int]
    top_offsets: Dict[str, Dict[str, int]]
    flat_chars: Dict[str, List[str]]
    flat_leaves: Dict[str, List[Tuple[str, str, int]]]


# ---------------------------------------------------------------------------
# Parser C++ limitado (regex + evaluador de expresiones enteras)
# ---------------------------------------------------------------------------
def strip_cpp_comments(text: str) -> str:
    """Elimina // y /* */ preservando literales de cadena/carácter y saltos."""
    out: List[str] = []
    i = 0
    n = len(text)
    state = "code"
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if ch == "/" and nxt == "/":
                state = "line_comment"
                out.append("  ")
                i += 2
            elif ch == "/" and nxt == "*":
                state = "block_comment"
                out.append("  ")
                i += 2
            elif ch == '"':
                state = "string"
                out.append(ch)
                i += 1
            elif ch == "'":
                state = "char"
                out.append(ch)
                i += 1
            else:
                out.append(ch)
                i += 1
        elif state == "line_comment":
            if ch == "\n":
                state = "code"
                out.append("\n")
            else:
                out.append(" ")
            i += 1
        elif state == "block_comment":
            if ch == "*" and nxt == "/":
                state = "code"
                out.append("  ")
                i += 2
            else:
                out.append("\n" if ch == "\n" else " ")
                i += 1
        elif state == "string":
            out.append(ch)
            i += 1
            if ch == "\\" and i < n:
                out.append(text[i])
                i += 1
            elif ch == '"':
                state = "code"
        elif state == "char":
            out.append(ch)
            i += 1
            if ch == "\\" and i < n:
                out.append(text[i])
                i += 1
            elif ch == "'":
                state = "code"
    if state == "block_comment":
        raise ContractParityError("comentario de bloque sin cerrar en el header")
    return "".join(out)


_TOKEN_RE = re.compile(
    r"\s*(?:(0[xX][0-9A-Fa-f]+|0[bB][01]+|[0-9]+)(?:[uUlL]+)?"
    r"|(<<|>>|[()+\-*/%&|^~]))"
)


def _tokenize_cpp_expr(expr: str, where: str) -> List[Tuple[str, Any]]:
    tokens: List[Tuple[str, Any]] = []
    pos = 0
    while pos < len(expr):
        m = _TOKEN_RE.match(expr, pos)
        if not m:
            rest = expr[pos:].strip()
            if not rest:
                break
            raise ContractParityError(
                f"{where}: token no soportado en expresión C++ {expr!r}: {rest!r}"
            )
        if m.end() == pos:
            break
        num, op = m.group(1), m.group(2)
        if num is not None:
            if num.lower().startswith("0x"):
                val = int(num, 16)
            elif num.lower().startswith("0b"):
                val = int(num, 2)
            else:
                val = int(num, 10)
            tokens.append(("num", val))
        else:
            tokens.append(("op", op))
        pos = m.end()
    if not tokens:
        raise ContractParityError(f"{where}: expresión C++ vacía")
    return tokens


class _CppExprEvaluator:
    """Evaluador de enteros para el subconjunto usado en el header."""

    def __init__(self, tokens: List[Tuple[str, Any]], expr: str, where: str) -> None:
        self.tokens = tokens
        self.expr = expr
        self.where = where
        self.i = 0

    def parse(self) -> int:
        value = self._parse_or()
        if self.i != len(self.tokens):
            raise ContractParityError(
                f"{self.where}: tokens sobrantes en expresión C++ {self.expr!r}"
            )
        return value

    def _peek_op(self) -> Optional[str]:
        if self.i < len(self.tokens) and self.tokens[self.i][0] == "op":
            return self.tokens[self.i][1]
        return None

    def _expect_op(self, op: str) -> None:
        if self._peek_op() != op:
            raise ContractParityError(
                f"{self.where}: se esperaba {op!r} en expresión C++ {self.expr!r}"
            )
        self.i += 1

    def _parse_or(self) -> int:
        v = self._parse_xor()
        while self._peek_op() == "|":
            self.i += 1
            v |= self._parse_xor()
        return v

    def _parse_xor(self) -> int:
        v = self._parse_and()
        while self._peek_op() == "^":
            self.i += 1
            v ^= self._parse_and()
        return v

    def _parse_and(self) -> int:
        v = self._parse_shift()
        while self._peek_op() == "&":
            self.i += 1
            v &= self._parse_shift()
        return v

    def _parse_shift(self) -> int:
        v = self._parse_add()
        while self._peek_op() in ("<<", ">>"):
            op = self._peek_op()
            self.i += 1
            rhs = self._parse_add()
            if rhs < 0:
                raise ContractParityError(
                    f"{self.where}: shift negativo en {self.expr!r}"
                )
            v = (v << rhs) if op == "<<" else (v >> rhs)
        return v

    def _parse_add(self) -> int:
        v = self._parse_mul()
        while self._peek_op() in ("+", "-"):
            op = self._peek_op()
            self.i += 1
            rhs = self._parse_mul()
            v = v + rhs if op == "+" else v - rhs
        return v

    def _parse_mul(self) -> int:
        v = self._parse_unary()
        while self._peek_op() in ("*", "/", "%"):
            op = self._peek_op()
            self.i += 1
            rhs = self._parse_unary()
            if op == "*":
                v = v * rhs
            else:
                if rhs == 0:
                    raise ContractParityError(
                        f"{self.where}: división por cero en {self.expr!r}"
                    )
                v = (v // rhs) if op == "/" else (v % rhs)
        return v

    def _parse_unary(self) -> int:
        op = self._peek_op()
        if op in ("+", "-", "~"):
            self.i += 1
            val = self._parse_unary()
            if op == "+":
                return val
            if op == "-":
                return -val
            return ~val
        return self._parse_atom()

    def _parse_atom(self) -> int:
        if self.i >= len(self.tokens):
            raise ContractParityError(
                f"{self.where}: fin inesperado en expresión C++ {self.expr!r}"
            )
        kind, val = self.tokens[self.i]
        if kind == "num":
            self.i += 1
            return int(val)
        if kind == "op" and val == "(":
            self.i += 1
            inner = self._parse_or()
            self._expect_op(")")
            return inner
        raise ContractParityError(
            f"{self.where}: token inesperado {val!r} en expresión C++ {self.expr!r}"
        )


def eval_cpp_int(expr: str, where: str) -> int:
    tokens = _tokenize_cpp_expr(expr.strip(), where)
    return _CppExprEvaluator(tokens, expr, where).parse()


_CONST_RE = re.compile(
    r"^(?P<inline>inline\s+)?constexpr\s+(?P<type>[A-Za-z_]\w*(?:::\w+)*)\s+"
    r"(?P<name>[A-Za-z_]\w*)\s*=\s*(?P<expr>[^;]+);",
    re.MULTILINE,
)
_MACRO_RE = re.compile(r"^[ \t]*#define\s+(?P<name>[A-Za-z_]\w*)[ \t]+(?P<expr>.+?)\s*$", re.MULTILINE)
_ENUM_RE = re.compile(
    r"enum\s+class\s+(?P<name>[A-Za-z_]\w*)\s*:\s*(?P<under>[A-Za-z_]\w*)\s*"
    r"\{(?P<body>[^}]*)\}\s*;",
    re.MULTILINE,
)
_STRUCT_RE = re.compile(
    r"struct\s+(?P<name>[A-Za-z_]\w*)\s*\{(?P<body>[^}]*)\}\s*;",
    re.MULTILINE,
)
_STATIC_ASSERT_RE = re.compile(
    r"static_assert\s*\((?P<expr>[^\n;]*?)\s*==\s*(?P<expected>[0-9]+)[uUlL]*\s*,\s*"
    r"\"(?P<msg>[^\"]*)\"\s*\)\s*;",
    re.MULTILINE,
)


def _parse_struct_fields(struct_name: str, body: str) -> List[StructField]:
    fields: List[StructField] = []
    for raw in body.split(";"):
        decl = " ".join(raw.split())
        if not decl:
            continue
        m = re.fullmatch(
            r"(?P<type>[A-Za-z_]\w*(?:::\w+)*)\s+"
            r"(?P<name>[A-Za-z_]\w*)(?:\s*\[\s*(?P<count>\d+)\s*\])?",
            decl,
        )
        if not m:
            raise ContractParityError(
                f"struct {struct_name}: declaración de campo no soportada: {decl!r}"
            )
        count = int(m.group("count")) if m.group("count") else 1
        if count <= 0:
            raise ContractParityError(
                f"struct {struct_name}.{m.group('name')}: longitud de array inválida {count}"
            )
        fields.append(StructField(m.group("type"), m.group("name"), count))
    if not fields:
        raise ContractParityError(f"struct {struct_name}: sin campos parseables")
    return fields


def _parse_static_assert_expr(expr: str, where: str) -> Tuple[Tuple[str, ...], ...]:
    terms: List[Tuple[str, ...]] = []
    for raw_term in expr.split("+"):
        term = raw_term.strip()
        m = re.fullmatch(r"sizeof\s*\(\s*([A-Za-z_]\w*)\s*\)", term)
        if m:
            terms.append(("sizeof", m.group(1)))
            continue
        m = re.fullmatch(
            r"offsetof\s*\(\s*([A-Za-z_]\w*)\s*,\s*([A-Za-z_]\w*)\s*\)", term
        )
        if m:
            terms.append(("offsetof", m.group(1), m.group(2)))
            continue
        raise ContractParityError(
            f"{where}: término no soportado en expresión de static_assert: {term!r}"
        )
    if not terms:
        raise ContractParityError(f"{where}: static_assert sin expresión")
    return tuple(terms)


def parse_header_contract(header_text: str) -> ParsedHeader:
    """Parsea el header C++ y devuelve su contrato binario."""
    stripped = strip_cpp_comments(header_text)

    constants: Dict[str, int] = {}
    constant_types: Dict[str, str] = {}
    for m in _CONST_RE.finditer(stripped):
        name = m.group("name")
        ctype = m.group("type")
        where = f"constante {name}"
        if name in constants:
            raise ContractParityError(f"{where}: declaración duplicada")
        constants[name] = eval_cpp_int(m.group("expr"), where)
        constant_types[name] = ctype

    macros: Dict[str, int] = {}
    for m in _MACRO_RE.finditer(stripped):
        name = m.group("name")
        if name in constants:
            continue
        macros[name] = eval_cpp_int(m.group("expr"), f"#define {name}")

    enums: Dict[str, CppEnum] = {}
    for m in _ENUM_RE.finditer(stripped):
        ename = m.group("name")
        underlying = m.group("under")
        if ename in enums:
            raise ContractParityError(f"enum {ename}: declaración duplicada")
        items: Dict[str, int] = {}
        exprs: Dict[str, Optional[str]] = {}
        prev: Optional[int] = None
        for raw_item in m.group("body").split(","):
            item = raw_item.strip()
            if not item:
                continue
            if "=" in item:
                iname, iexpr = item.split("=", 1)
                iname = iname.strip()
                iexpr = iexpr.strip()
                if not re.fullmatch(r"[A-Za-z_]\w*", iname):
                    raise ContractParityError(
                        f"enum {ename}: identificador inválido {iname!r}"
                    )
                value = eval_cpp_int(iexpr, f"enum {ename}::{iname}")
                exprs[iname] = iexpr
            else:
                iname = item
                if not re.fullmatch(r"[A-Za-z_]\w*", iname):
                    raise ContractParityError(
                        f"enum {ename}: identificador inválido {iname!r}"
                    )
                value = (prev + 1) if prev is not None else 0
                exprs[iname] = None
            if iname in items:
                raise ContractParityError(f"enum {ename}: ítem duplicado {iname}")
            items[iname] = value
            prev = value
        if not items:
            raise ContractParityError(f"enum {ename}: sin ítems parseables")
        enums[ename] = CppEnum(ename, underlying, items, exprs)

    structs: Dict[str, CppStruct] = {}
    for m in _STRUCT_RE.finditer(stripped):
        sname = m.group("name")
        if sname in structs:
            raise ContractParityError(f"struct {sname}: declaración duplicada")
        structs[sname] = CppStruct(sname, _parse_struct_fields(sname, m.group("body")))

    asserts: List[StaticAssert] = []
    seen_asserts = len(re.findall(r"\bstatic_assert\b", stripped))
    for idx, m in enumerate(_STATIC_ASSERT_RE.finditer(stripped)):
        msg = m.group("msg")
        terms = _parse_static_assert_expr(m.group("expr"), f"static_assert[{idx}] {msg!r}")
        expected = int(m.group("expected"))
        asserts.append(StaticAssert(terms, expected, msg))
    if len(asserts) != seen_asserts:
        raise ContractParityError(
            f"header: se encontraron {seen_asserts} static_assert pero solo "
            f"{len(asserts)} tienen el formato esperado (== N, \"mensaje\")"
        )

    mix_match = re.search(
        r"Mix64\s*\([^)]*\)[^{;]*\{(?P<body>[^}]*)\}", stripped
    )
    if not mix_match:
        raise ContractParityError("header: no se encontró el cuerpo de Mix64()")
    mix_constants = [
        int(x, 16)
        for x in re.findall(r"0[xX]([0-9A-Fa-f]+)(?:[uUlL]+)?", mix_match.group("body"))
    ]

    return ParsedHeader(
        constants=constants,
        constant_types=constant_types,
        macros=macros,
        enums=enums,
        structs=structs,
        static_asserts=asserts,
        mix64_constants=mix_constants,
    )


# ---------------------------------------------------------------------------
# Cálculo de layouts desde los structs del header (empaquetados, sin padding)
# ---------------------------------------------------------------------------
def compute_struct_layouts(structs: Mapping[str, CppStruct]) -> StructLayouts:
    sizes: Dict[str, int] = {}
    top_offsets: Dict[str, Dict[str, int]] = {}
    flat_chars: Dict[str, List[str]] = {}
    flat_leaves: Dict[str, List[Tuple[str, str, int]]] = {}

    def build(name: str, stack: Tuple[str, ...]) -> None:
        if name in sizes:
            return
        if name in stack:
            raise ContractParityError(
                "ciclo de structs detectado: " + " -> ".join(stack + (name,))
            )
        if name not in structs:
            raise ContractParityError(f"struct no parseado: {name}")
        offset = 0
        chars: List[str] = []
        leaves: List[Tuple[str, str, int]] = []
        tops: Dict[str, int] = {}
        for f in structs[name].fields:
            if f.name in tops:
                raise ContractParityError(f"struct {name}: campo duplicado {f.name}")
            if f.type in structs:
                build(f.type, stack + (name,))
                elem_size = sizes[f.type]
                elem_chars = flat_chars[f.type]
                elem_leaves = flat_leaves[f.type]
                tops[f.name] = offset
                for rep in range(f.count):
                    base = offset + rep * elem_size
                    chars.extend(elem_chars)
                    for lname, lch, loff in elem_leaves:
                        leaves.append((lname, lch, base + loff))
                offset += f.count * elem_size
            elif f.type in _PRIMITIVE_TYPES:
                ch, sz = _PRIMITIVE_TYPES[f.type]
                tops[f.name] = offset
                for _ in range(f.count):
                    chars.append(ch)
                    leaves.append((f.name, ch, offset))
                    offset += sz
            else:
                raise ContractParityError(
                    f"struct {name}.{f.name}: tipo de campo no soportado {f.type!r}"
                )
        sizes[name] = offset
        top_offsets[name] = tops
        flat_chars[name] = chars
        flat_leaves[name] = leaves

    for sname in structs:
        build(sname, ())
    return StructLayouts(sizes, top_offsets, flat_chars, flat_leaves)


def _parse_schema_format(fmt: str, attr_name: str) -> List[str]:
    if not isinstance(fmt, str) or not fmt.startswith("<"):
        raise ContractParityError(
            f"schema.{attr_name}: se esperaba formato little-endian '<...', got {fmt!r}"
        )
    body = fmt[1:]
    chars: List[str] = []
    pos = 0
    while pos < len(body):
        m = re.match(r"\s*(\d*)([A-Za-z])", body[pos:])
        if not m:
            raise ContractParityError(
                f"schema.{attr_name}: formato struct.Struct no soportado: {fmt!r}"
            )
        count = int(m.group(1)) if m.group(1) else 1
        ch = m.group(2)
        if ch not in _SCHEMA_CHAR_TO_CPP:
            raise ContractParityError(
                f"schema.{attr_name}: carácter de formato no soportado {ch!r} en {fmt!r}"
            )
        if count <= 0:
            raise ContractParityError(
                f"schema.{attr_name}: repetición inválida {count} en {fmt!r}"
            )
        chars.extend([ch] * count)
        pos += m.end()
    return chars


def _format_diff(expected: Sequence[str], actual: Sequence[str]) -> str:
    exp_s = "".join(expected)
    act_s = "".join(actual)
    if len(exp_s) > 200:
        exp_s = exp_s[:200] + "..."
    if len(act_s) > 200:
        act_s = act_s[:200] + "..."
    return f"esperado={exp_s!r} actual={act_s!r}"


# ---------------------------------------------------------------------------
# Validación completa header <-> schema
# ---------------------------------------------------------------------------
class _SchemaOverlay:
    """Proxy de solo lectura para mutar el schema en memoria en tests."""

    def __init__(self, base: Any, **overrides: Any) -> None:
        self._base = base
        self._overrides = overrides

    def __getattr__(self, name: str) -> Any:
        if name in self._overrides:
            return self._overrides[name]
        return getattr(self._base, name)


def verify_contract_parity(
    header_text: str,
    schema: Any = rs,
    *,
    source: str = "shared/mesh_registry.h",
) -> None:
    """Verifica paridad byte a byte header C++ <-> schema Python.

    Lanza ContractParityError con todos los desajustes encontrados.
    Es parametrizable en texto de header y módulo/proxy de schema para que los
    tests puedan demostrar detección de discrepancias sin tocar ficheros.
    """
    parsed = parse_header_contract(header_text)
    errors: List[str] = []

    def err(msg: str) -> None:
        errors.append(msg)

    # --- Constructos requeridos presentes -------------------------------
    missing_structs = [s for s in STRUCT_SCHEMA_ATTR if s not in parsed.structs]
    if missing_structs:
        raise ContractParityError(
            f"{source}: faltan structs requeridos: {', '.join(missing_structs)}"
        )
    missing_consts = [c for c in REQUIRED_HEADER_CONSTANTS if c not in parsed.constants]
    if missing_consts:
        err("header: faltan constantes requeridas: " + ", ".join(missing_consts))
    missing_enums = [e for e in REQUIRED_ENUMS if e not in parsed.enums]
    if missing_enums:
        raise ContractParityError(
            f"{source}: faltan enums requeridos: {', '.join(missing_enums)}"
        )

    layouts = compute_struct_layouts(parsed.structs)

    # --- Constantes ------------------------------------------------------
    for cname, cval in parsed.constants.items():
        try:
            sval = getattr(schema, cname)
        except AttributeError:
            err(f"constante {cname}: no existe en registry_schema.py (header={cval})")
            continue
        if isinstance(sval, bool) or not isinstance(sval, int):
            err(
                f"constante {cname}: registry_schema.{cname} no es entero "
                f"(tipo {type(sval).__name__})"
            )
            continue
        if sval != cval:
            err(
                f"constante {cname}: header=0x{cval:X} ({cval}) != "
                f"schema.{cname}=0x{sval:X} ({sval})"
            )

    for lower_name, upper_name in SCHEMA_UPPER_CONSTANT_MAP.items():
        if lower_name not in parsed.constants:
            continue
        hval = parsed.constants[lower_name]
        try:
            uval = getattr(schema, upper_name)
        except AttributeError:
            err(f"constante {upper_name}: no existe en registry_schema.py")
            continue
        if isinstance(uval, bool) or not isinstance(uval, int):
            err(f"constante {upper_name}: no es entero en registry_schema.py")
            continue
        if uval != hval:
            err(
                f"constante {upper_name}: header {lower_name}=0x{hval:X} != "
                f"schema.{upper_name}=0x{uval:X}"
            )

    # Máscara derivada de atributos de vértice.
    vertex_attr_names = sorted(
        n for n in parsed.constants if n.startswith("kVertexAttr")
    )
    if vertex_attr_names:
        for n in vertex_attr_names:
            v = parsed.constants[n]
            if v <= 0 or (v & (v - 1)) != 0:
                err(
                    f"constante {n}: se esperaba un bit único, header=0x{v:X}"
                )
        expected_attr_mask = 0
        for n in vertex_attr_names:
            expected_attr_mask |= parsed.constants[n]
        try:
            schema_attr_mask = schema.KVERTEX_ATTR_KNOWN_MASK
        except AttributeError:
            err("constante KVERTEX_ATTR_KNOWN_MASK: no existe en registry_schema.py")
        else:
            if schema_attr_mask != expected_attr_mask:
                err(
                    f"KVERTEX_ATTR_KNOWN_MASK: schema=0x{schema_attr_mask:X} != "
                    f"OR(header kVertexAttr*)=0x{expected_attr_mask:X}"
                )

    # Relaciones entre constantes de tamaño/offset y structs del header.
    for cname, sname in (
        ("kMregHeaderSize", "MregHeader"),
        ("kMregEntrySize", "MregEntry"),
    ):
        if cname in parsed.constants and sname in layouts.sizes:
            if parsed.constants[cname] != layouts.sizes[sname]:
                err(
                    f"{cname}={parsed.constants[cname]} != sizeof(header {sname})="
                    f"{layouts.sizes[sname]}"
                )
    if (
        "kMregEntriesOffset" in parsed.constants
        and "MregHeader" in layouts.sizes
        and parsed.constants["kMregEntriesOffset"] != layouts.sizes["MregHeader"]
    ):
        err(
            f"kMregEntriesOffset={parsed.constants['kMregEntriesOffset']} != "
            f"sizeof(header MregHeader)={layouts.sizes['MregHeader']}"
        )

    # --- Enums / flags / máscaras ---------------------------------------
    for ename in REQUIRED_ENUMS:
        header_items = parsed.enums[ename].items
        if not hasattr(schema, ename):
            err(f"enum {ename}: falta la clase en registry_schema.py")
            continue
        schema_cls = getattr(schema, ename)
        schema_attrs = {
            k: v
            for k, v in vars(schema_cls).items()
            if not k.startswith("_")
            and not isinstance(v, bool)
            and isinstance(v, int)
        }
        if ename == "MregHeaderFlags":
            schema_attrs.pop("KNOWN_MASK", None)
            known_mask = getattr(schema_cls, "KNOWN_MASK", None)
            if known_mask is None:
                err("MregHeaderFlags.KNOWN_MASK: falta en registry_schema.py")
            elif "kHeaderFlagsKnownMask" in parsed.constants and (
                known_mask != parsed.constants["kHeaderFlagsKnownMask"]
            ):
                err(
                    f"MregHeaderFlags.KNOWN_MASK=0x{known_mask:X} != "
                    f"header kHeaderFlagsKnownMask="
                    f"0x{parsed.constants['kHeaderFlagsKnownMask']:X}"
                )
        if schema_attrs != header_items:
            only_h = sorted(set(header_items) - set(schema_attrs))
            only_s = sorted(set(schema_attrs) - set(header_items))
            diffs = [
                f"{k}: header={header_items[k]:#x} schema={schema_attrs[k]:#x}"
                for k in sorted(set(header_items) & set(schema_attrs))
                if header_items[k] != schema_attrs[k]
            ]
            err(
                f"enum {ename} desajustado; solo_header={only_h} "
                f"solo_schema={only_s} valores={diffs}"
            )

        if ename == "MregClassification":
            valid = getattr(schema_cls, "VALID", None)
            names = getattr(schema_cls, "NAMES", None)
            if valid is not None and tuple(sorted(header_items.values())) != tuple(valid):
                err(
                    f"MregClassification.VALID={valid!r} != valores header "
                    f"{tuple(sorted(header_items.values()))!r}"
                )
            if names is not None:
                expected_names = {v: k for k, v in header_items.items()}
                if names != expected_names:
                    err(
                        f"MregClassification.NAMES={names!r} != derivado del header "
                        f"{expected_names!r}"
                    )

        if ename == "MregFlags":
            # Cada flag es un bit único y NAMES mapea índice de bit -> nombre.
            bit_names: Dict[int, str] = {}
            for fname, fval in header_items.items():
                if fval <= 0 or (fval & (fval - 1)) != 0:
                    err(f"MregFlags.{fname}: no es un bit único (0x{fval:X})")
                    continue
                bit_names[fval.bit_length() - 1] = fname
            schema_names = getattr(schema_cls, "NAMES", None)
            if schema_names is not None and schema_names != bit_names:
                err(
                    f"MregFlags.NAMES desajustado: schema={schema_names!r} "
                    f"derivado_header={bit_names!r}"
                )
            if "kKnownFlagsMask" in parsed.constants:
                or_all = 0
                for fval in header_items.values():
                    or_all |= fval
                if parsed.constants["kKnownFlagsMask"] != or_all:
                    err(
                        f"kKnownFlagsMask=0x{parsed.constants['kKnownFlagsMask']:X} "
                        f"!= OR(MregFlags)=0x{or_all:X}"
                    )
        if ename == "MregHeaderFlags" and "kHeaderFlagsKnownMask" in parsed.constants:
            or_all = 0
            for fval in header_items.values():
                or_all |= fval
            if parsed.constants["kHeaderFlagsKnownMask"] != or_all:
                err(
                    f"kHeaderFlagsKnownMask="
                    f"0x{parsed.constants['kHeaderFlagsKnownMask']:X} "
                    f"!= OR(MregHeaderFlags)=0x{or_all:X}"
                )

    # --- Structs: formatos struct.Struct, tamaños y offsets -------------
    schema_sizes: Dict[str, int] = {}
    schema_chars_by_struct: Dict[str, List[str]] = {}
    schema_offsets_by_struct: Dict[str, Dict[str, int]] = {}
    for sname, attr in STRUCT_SCHEMA_ATTR.items():
        if sname not in parsed.structs:
            continue
        try:
            schema_struct = getattr(schema, attr)
        except AttributeError:
            err(f"struct {sname}: falta schema.{attr}")
            continue
        if not isinstance(schema_struct, struct.Struct):
            err(f"schema.{attr} no es un struct.Struct")
            continue
        schema_sizes[sname] = schema_struct.size
        if schema_struct.size != layouts.sizes[sname]:
            err(
                f"sizeof({sname}): header={layouts.sizes[sname]} != "
                f"schema.{attr}.size={schema_struct.size}"
            )
        fmt = schema_struct.format
        if not isinstance(fmt, str):
            err(f"schema.{attr}.format no es str")
            continue
        try:
            schema_chars = _parse_schema_format(fmt, attr)
        except ContractParityError as exc:
            err(str(exc))
            continue
        schema_chars_by_struct[sname] = schema_chars
        if schema_chars != layouts.flat_chars[sname]:
            err(
                f"layout de campos de {sname} desajustado entre header y schema.{attr} "
                f"({_format_diff(layouts.flat_chars[sname], schema_chars)})"
            )
            continue

        # Offsets directos calculados con los tamaños de los caracteres del
        # struct.Struct del schema (no copiados del header).
        offsets: Dict[str, int] = {}
        cursor = 0
        char_idx = 0
        for f in parsed.structs[sname].fields:
            offsets[f.name] = cursor
            if f.type in parsed.structs:
                n_chars = len(layouts.flat_chars[f.type]) * f.count
            elif f.type in _PRIMITIVE_TYPES:
                n_chars = f.count
            else:
                err(f"struct {sname}.{f.name}: tipo desconocido {f.type!r}")
                n_chars = 0
            for ch in schema_chars[char_idx : char_idx + n_chars]:
                cursor += struct.calcsize("<" + ch)
            char_idx += n_chars
        if char_idx != len(schema_chars):
            err(
                f"struct {sname}: consumo de campos ({char_idx}) != caracteres "
                f"del schema ({len(schema_chars)})"
            )
        if cursor != schema_struct.size:
            err(
                f"struct {sname}: offsets calculados ({cursor}) != "
                f"schema.{attr}.size ({schema_struct.size})"
            )
        schema_offsets_by_struct[sname] = offsets
        if offsets != layouts.top_offsets[sname]:
            err(
                f"offsets de {sname}: header={layouts.top_offsets[sname]!r} != "
                f"calculados_con_schema.Struct={offsets!r}"
            )

    # Diccionarios de offsets exportados por el schema.
    header_header_map = dict(layouts.top_offsets.get("MregHeader", {}))
    schema_header_dict = getattr(schema, "HEADER_OFFSETS", None)
    if schema_header_dict is None:
        err("schema: falta HEADER_OFFSETS")
    elif dict(schema_header_dict) != header_header_map:
        err(
            f"HEADER_OFFSETS desajustado: schema={schema_header_dict!r} "
            f"header={header_header_map!r}"
        )

    header_entry_map: Dict[str, int] = {}
    if "MregEntry" in parsed.structs:
        for f in parsed.structs["MregEntry"].fields:
            base = layouts.top_offsets["MregEntry"][f.name]
            header_entry_map[f.name] = base
            if f.type in parsed.structs:
                for subname, suboff in layouts.top_offsets[f.type].items():
                    if subname in header_entry_map and header_entry_map[subname] != base + suboff:
                        err(
                            f"ENTRY_OFFSETS: colisión de nombre de campo {subname!r}"
                        )
                    header_entry_map[subname] = base + suboff
    schema_entry_dict = getattr(schema, "ENTRY_OFFSETS", None)
    if schema_entry_dict is None:
        err("schema: falta ENTRY_OFFSETS")
    elif dict(schema_entry_dict) != header_entry_map:
        only_s = sorted(set(schema_entry_dict) - set(header_entry_map))
        only_h = sorted(set(header_entry_map) - set(schema_entry_dict))
        diffs = [
            f"{k}: header={header_entry_map[k]} schema={schema_entry_dict[k]}"
            for k in sorted(set(schema_entry_dict) & set(header_entry_map))
            if schema_entry_dict[k] != header_entry_map[k]
        ]
        err(
            f"ENTRY_OFFSETS desajustado; solo_schema={only_s} "
            f"solo_header={only_h} valores={diffs}"
        )

    # --- static_assert: contra layout del header y contra schema.Struct --
    sizeof_terms = set()
    offsetof_terms = set()
    for sa in parsed.static_asserts:
        header_value = 0
        schema_value = 0
        schema_ok = True
        for term in sa.terms:
            if term[0] == "sizeof":
                sname = term[1]
                sizeof_terms.add(sname)
                if sname not in layouts.sizes:
                    err(
                        f"static_assert {sa.message!r}: sizeof de struct no parseado "
                        f"{sname!r}"
                    )
                    schema_ok = False
                    continue
                header_value += layouts.sizes[sname]
                if sname in schema_sizes:
                    schema_value += schema_sizes[sname]
                else:
                    schema_ok = False
            else:
                _, sname, fname = term
                offsetof_terms.add((sname, fname))
                if sname not in layouts.top_offsets or fname not in layouts.top_offsets[sname]:
                    err(
                        f"static_assert {sa.message!r}: offsetof({sname}, {fname}) "
                        f"no existe en el header"
                    )
                    schema_ok = False
                    continue
                header_value += layouts.top_offsets[sname][fname]
                if (
                    sname in schema_offsets_by_struct
                    and fname in schema_offsets_by_struct[sname]
                ):
                    schema_value += schema_offsets_by_struct[sname][fname]
                else:
                    schema_ok = False
        if header_value != sa.expected:
            err(
                f"static_assert {sa.message!r}: esperado={sa.expected} != "
                f"calculado_del_header={header_value} "
                f"({sa.terms!r})"
            )
        if schema_ok and schema_value != sa.expected:
            err(
                f"static_assert {sa.message!r}: esperado={sa.expected} != "
                f"calculado_con_schema.Struct={schema_value} ({sa.terms!r})"
            )

    # Cobertura de asserts: cada struct y campo directo debe estar asertado.
    for sname in STRUCT_SCHEMA_ATTR:
        if sname not in parsed.structs:
            continue
        if sname not in sizeof_terms:
            err(f"header: falta static_assert(sizeof({sname}) == ...)")
        for f in parsed.structs[sname].fields:
            if sname == "MregEntry" and f.type in parsed.structs:
                pass
            if (sname, f.name) not in offsetof_terms:
                err(
                    f"header: falta static_assert(offsetof({sname}, {f.name}) == ...)"
                )

    # --- Mix64: constantes del header == constantes del schema -----------
    try:
        expected_mix = [schema.GOLDEN64, schema.MIX_C1, schema.MIX_C2]
    except AttributeError as exc:
        err(f"schema: faltan constantes de Mix64: {exc}")
    else:
        if parsed.mix64_constants != expected_mix:
            err(
                "Mix64(): constantes del header "
                + ", ".join(f"0x{v:X}" for v in parsed.mix64_constants)
                + " != schema [GOLDEN64, MIX_C1, MIX_C2] "
                + ", ".join(f"0x{v:X}" for v in expected_mix)
            )

    if errors:
        raise ContractParityError(
            f"Desajuste de contrato binario ({source} <-> registry_schema.py):\n"
            + "\n".join(f"  - {e}" for e in errors)
        )


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
class TestContractParity(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.header_text = HEADER_PATH.read_text(encoding="utf-8")
        cls.parsed = parse_header_contract(cls.header_text)
        cls.layouts = compute_struct_layouts(cls.parsed.structs)

    def test_header_constructs_are_parsed(self) -> None:
        for sname in STRUCT_SCHEMA_ATTR:
            self.assertIn(sname, self.parsed.structs)
        for ename in REQUIRED_ENUMS:
            self.assertIn(ename, self.parsed.enums)
        for cname in REQUIRED_HEADER_CONSTANTS:
            self.assertIn(cname, self.parsed.constants)
        self.assertTrue(self.parsed.static_asserts, "no se parseó ningún static_assert")

    def test_header_parsed_values_match_schema_constants(self) -> None:
        for cname in REQUIRED_HEADER_CONSTANTS:
            self.assertTrue(
                hasattr(rs, cname), f"registry_schema.py no exporta {cname}"
            )
            self.assertEqual(
                getattr(rs, cname),
                self.parsed.constants[cname],
                f"constante {cname} desajustada",
            )
        self.assertEqual(
            self.parsed.constants["kConvertAbiCurrent"], rs.KCONVERT_ABI_CURRENT
        )
        for lower, upper in SCHEMA_UPPER_CONSTANT_MAP.items():
            self.assertEqual(
                self.parsed.constants[lower],
                getattr(rs, upper),
                f"{upper} no coincide con header {lower}",
            )

    def test_struct_sizes_and_formats_match_schema(self) -> None:
        for sname, attr in STRUCT_SCHEMA_ATTR.items():
            schema_struct = getattr(rs, attr)
            self.assertEqual(
                self.layouts.sizes[sname],
                schema_struct.size,
                f"sizeof({sname}) != schema.{attr}.size",
            )
            schema_chars = _parse_schema_format(schema_struct.format, attr)
            self.assertEqual(
                self.layouts.flat_chars[sname],
                schema_chars,
                f"formato de campos de {sname} != schema.{attr}",
            )

    def test_schema_offsets_match_parsed_header(self) -> None:
        self.assertEqual(rs.HEADER_OFFSETS, self.layouts.top_offsets["MregHeader"])
        # Mapa plano de MregEntry: bloques + subcampos directos de cada bloque.
        entry_map: Dict[str, int] = {}
        for f in self.parsed.structs["MregEntry"].fields:
            base = self.layouts.top_offsets["MregEntry"][f.name]
            entry_map[f.name] = base
            if f.type in self.parsed.structs:
                for subname, suboff in self.layouts.top_offsets[f.type].items():
                    entry_map[subname] = base + suboff
        self.assertEqual(rs.ENTRY_OFFSETS, entry_map)

    def test_static_asserts_match_parsed_header_and_schema_offsets(self) -> None:
        schema_sizes = {
            sname: getattr(rs, attr).size for sname, attr in STRUCT_SCHEMA_ATTR.items()
        }
        schema_offsets = self._schema_derived_offsets()
        for sa in self.parsed.static_asserts:
            header_val = 0
            schema_val = 0
            for term in sa.terms:
                if term[0] == "sizeof":
                    sname = term[1]
                    header_val += self.layouts.sizes[sname]
                    schema_val += schema_sizes[sname]
                else:
                    _, sname, fname = term
                    header_val += self.layouts.top_offsets[sname][fname]
                    schema_val += schema_offsets[sname][fname]
            self.assertEqual(
                header_val, sa.expected, f"static_assert header {sa.message!r}"
            )
            self.assertEqual(
                schema_val,
                sa.expected,
                f"static_assert schema.Struct {sa.message!r}",
            )

    def _schema_derived_offsets(self) -> Dict[str, Dict[str, int]]:
        out: Dict[str, Dict[str, int]] = {}
        for sname, attr in STRUCT_SCHEMA_ATTR.items():
            schema_struct = getattr(rs, attr)
            schema_chars = _parse_schema_format(schema_struct.format, attr)
            self.assertEqual(schema_chars, self.layouts.flat_chars[sname])
            offsets: Dict[str, int] = {}
            cursor = 0
            idx = 0
            for f in self.parsed.structs[sname].fields:
                offsets[f.name] = cursor
                if f.type in self.parsed.structs:
                    n_chars = len(self.layouts.flat_chars[f.type]) * f.count
                else:
                    n_chars = f.count
                for ch in schema_chars[idx : idx + n_chars]:
                    cursor += struct.calcsize("<" + ch)
                idx += n_chars
            self.assertEqual(idx, len(schema_chars))
            self.assertEqual(cursor, schema_struct.size)
            out[sname] = offsets
        return out

    def test_enums_flags_and_masks_match_schema(self) -> None:
        for ename in REQUIRED_ENUMS:
            header_items = self.parsed.enums[ename].items
            cls = getattr(rs, ename)
            if ename == "MregHeaderFlags":
                schema_items = {
                    k: v
                    for k, v in vars(cls).items()
                    if k != "KNOWN_MASK"
                    and not k.startswith("_")
                    and isinstance(v, int)
                    and not isinstance(v, bool)
                }
                self.assertEqual(
                    cls.KNOWN_MASK,
                    self.parsed.constants["kHeaderFlagsKnownMask"],
                )
            else:
                schema_items = {
                    k: v
                    for k, v in vars(cls).items()
                    if not k.startswith("_")
                    and isinstance(v, int)
                    and not isinstance(v, bool)
                }
            self.assertEqual(
                schema_items, header_items, f"enum {ename} desajustado"
            )
        self.assertEqual(
            self.parsed.constants["kKnownFlagsMask"], rs.KKNOWN_FLAGS_MASK
        )
        self.assertEqual(
            self.parsed.constants["kHeaderFlagsKnownMask"],
            rs.KHEADER_FLAGS_KNOWN_MASK,
        )

    def test_mix64_constants_match_schema(self) -> None:
        self.assertEqual(
            self.parsed.mix64_constants,
            [rs.GOLDEN64, rs.MIX_C1, rs.MIX_C2],
        )

    def test_full_contract_parity(self) -> None:
        # Debe pasar sin lanzar; cualquier desajuste sería ContractParityError.
        verify_contract_parity(self.header_text, rs)

    # ------------------------------------------------------------------
    # Demostraciones de detección de desajustes (sin tocar ficheros)
    # ------------------------------------------------------------------
    def test_detects_mutated_header_offset_assertion(self) -> None:
        old = 'static_assert(offsetof(MregHeader, version) == 4, "header.version");'
        new = 'static_assert(offsetof(MregHeader, version) == 5, "header.version");'
        self.assertIn(old, self.header_text)
        mutated = self.header_text.replace(old, new)
        with self.assertRaises(ContractParityError) as cm:
            verify_contract_parity(mutated, rs)
        self.assertIn("header.version", str(cm.exception))

    def test_detects_mutated_header_struct_field_size(self) -> None:
        old = "    uint32_t magic;"
        new = "    uint16_t magic;"
        self.assertIn(old, self.header_text)
        mutated = self.header_text.replace(old, new, 1)
        with self.assertRaises(ContractParityError) as cm:
            verify_contract_parity(mutated, rs)
        msg = str(cm.exception)
        self.assertIn("MregHeader", msg)
        self.assertIn("magic", msg)

    def test_detects_mutated_header_constant(self) -> None:
        old = "inline constexpr uint16_t kMregVersion = 1u;"
        new = "inline constexpr uint16_t kMregVersion = 2u;"
        self.assertIn(old, self.header_text)
        mutated = self.header_text.replace(old, new)
        with self.assertRaises(ContractParityError):
            verify_contract_parity(mutated, rs)

    def test_detects_mutated_schema_constant_and_format(self) -> None:
        schema_bad_const = _SchemaOverlay(rs, kMregVersion=2)
        with self.assertRaises(ContractParityError):
            verify_contract_parity(self.header_text, schema_bad_const)

        schema_bad_format = _SchemaOverlay(
            rs, HEADER_STRUCT=struct.Struct("<IHH13I")
        )
        with self.assertRaises(ContractParityError):
            verify_contract_parity(self.header_text, schema_bad_format)

        schema_bad_offsets = _SchemaOverlay(
            rs, HEADER_OFFSETS={**rs.HEADER_OFFSETS, "version": 7}
        )
        with self.assertRaises(ContractParityError):
            verify_contract_parity(self.header_text, schema_bad_offsets)

    def test_detects_missing_required_construct_with_clear_error(self) -> None:
        old = 'static_assert(offsetof(MregHeader, version) == 4, "header.version");'
        self.assertIn(old, self.header_text)
        mutated = self.header_text.replace(old, "")
        with self.assertRaises(ContractParityError) as cm:
            verify_contract_parity(mutated, rs)
        self.assertIn("offsetof(MregHeader, version)", str(cm.exception))


if __name__ == "__main__":
    unittest.main()
