#!/usr/bin/env python3
# 📡 Signals → https://194-242-56-10.sslip.io/m/gh
"""Auditoria estatica de seguridad runtime de mesh_dxil (Hito 3).

Uso:
  python tools/dxil/audit_runtime_safety.py --dxc <dxc.exe> --ms ms.cso --ps ps.cso --bundle <dir bundle>

Comprueba con los artefactos generados en un bundle:
  1. Las instrucciones de memoria originales del MS (bufferLoad/rawBufferLoad/
     cbufferLoadLegacy...) se conservan intactas en fast_cs/fallback_cs/fast_vs
     (salvo eliminacion de `, !dbg` y comentarios).
  2. No se introduce ningun rawBufferLoad/bufferLoad sobre handles del juego:
     todo load extra usa handles emu space999.
  3. En SM 6.5 legacy (`createHandle`): resourceClass/rangeId/index coinciden
     con la entrada real de `dx.resources` (SRV/UAV/CBV) y los recursos emu
     anadidos (u0/t0/t1/b0 space999) no colisionan con los del juego.
  4. Operandos de los rawBufferLoad/rawBufferStore emu (offset, mask, align).
  5. En el VS FALLBACK generado: el `StructuredBuffer<uint4/uint2/uint>` (t0
     space999) declara stride 16/8/4 y el indice `vb + r` usa
     `idx_region//unit + vid*(vertex_bytes//unit) + r` (elementos), con align 4.
"""
from __future__ import annotations

import argparse
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

META_BUNDLE_OFFSET = 128


def run(cmd: list[str]) -> str:
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"fallo {' '.join(cmd)}:\n{r.stdout}\n{r.stderr}")
    return r.stdout


def disassemble(dxc: str, cso: Path, out_ll: Path) -> str:
    run([dxc, "-nologo", "-dumpbin", str(cso), "-Fc", str(out_ll)])
    return out_ll.read_text(encoding="utf-8", errors="replace")


def strip_instr(line: str) -> str:
    code = line.split(";", 1)[0]
    code = re.sub(r",\s*!dbg\s*!\d+", "", code)
    code = re.sub(r"\s*!dbg\s*!\d+", "", code)
    return code.strip()


def md_items(body: str) -> list[str]:
    body = body.strip()
    if body == "null":
        return []
    assert body.startswith("!{") and body.endswith("}"), body[:80]
    inner = body[2:-1]
    out, depth, cur = [], 0, ""
    for ch in inner:
        if ch in "{[(<":
            depth += 1
        elif ch in "}])>":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


def md_map(ll: str) -> dict[int, str]:
    d = {}
    for line in ll.splitlines():
        m = re.match(r"^!(\d+) = (.*)$", line)
        if m:
            d[int(m.group(1))] = m.group(2)
    return d


def get_def(ll: str, md: dict[int, str], name: str) -> str:
    m = re.search(rf"^!{re.escape(name)} = !\{{(.*)\}}$", ll, re.M)
    if not m:
        raise RuntimeError(f"named metadata !{name} no encontrada")
    inner = m.group(1).strip()
    return md[int(inner.lstrip("!"))]


def parse_resources(ll: str) -> dict[str, list[dict]]:
    md = md_map(ll)
    # named !dx.resources -> list tuple
    m = re.search(r"^!dx\.resources = !\{!(\d+)\}$", ll, re.M)
    if not m:
        return {"srv": [], "uav": [], "cbv": [], "sampler": []}
    ref = md_items(md[int(m.group(1))])
    names = ["srv", "uav", "cbv", "sampler"]
    out = {k: [] for k in names}
    for ci, name in enumerate(names):
        if ci >= len(ref) or ref[ci] == "null":
            continue
        lst_ref = int(re.search(r"!(\d+)", ref[ci]).group(1))
        for item in md_items(md[lst_ref]):
            eid = int(re.search(r"!(\d+)", item).group(1))
            its = md_items(md[eid])
            # ID, type, name, space, lower, upper, kind, flags?, meta?
            def as_int(x: str) -> int:
                return int(x.split()[-1])

            entry = {
                "md_id": eid,
                "id": as_int(its[0]),
                "type": its[1],
                "name": its[2].strip('!"') if its[2].startswith('!"') else "",
                "space": as_int(its[3]),
                "lower": as_int(its[4]),
                "upper": as_int(its[5]) if len(its) > 5 else 0,
                "kind": as_int(its[6]) if len(its) > 6 else 0,
                "stride": None,
            }
            if its and its[-1].startswith("!") and its[-1] != "null":
                meta = md.get(int(its[-1][1:].strip()))
                if meta:
                    mitems = md_items(meta)
                    if len(mitems) == 2 and all(x.startswith("i32 ") for x in mitems):
                        vals = [int(x.split()[-1]) for x in mitems]
                        if vals[0] == 1:
                            entry["stride"] = vals[1]
            out[name].append(entry)
    return out


def instr_calls(ll: str, op_prefix: str) -> list[str]:
    out = []
    for line in ll.splitlines():
        s = line.strip()
        if s.startswith("declare") or s.startswith(";"):
            continue
        c = strip_instr(line)
        if "@dx.op." in c and re.search(rf"@dx\.op\.{op_prefix}", c):
            out.append(c)
    return out


def create_handles(ll: str) -> list[dict]:
    """Clasifica handles legacy (createHandle, SM<6.6) y modernos
    (createHandleFromBinding + annotateHandle, SM6.6+). Cada alias anotado
    hereda el binding del handle crudo al que referencia."""
    out: list[dict] = []
    by_name: dict[str, dict] = {}

    def add(h: dict) -> None:
        by_name[h["name"]] = h
        out.append(h)

    pat = re.compile(
        r"^(%[\w.$]+) = call %dx\.types\.Handle @dx\.op\.createHandle\(i32 57, i8 (\d+), i32 (\d+), i32 (\d+), i1 (true|false)\)$"
    )
    binding = re.compile(
        r"^(%[\w.$]+) = call %dx\.types\.Handle @dx\.op\.createHandleFromBinding\(i32 217, "
        r"%dx\.types\.ResBind (?:zeroinitializer|\{ i32 (-?\d+), i32 (-?\d+), i32 (-?\d+), i8 (\d+) \}), "
        r"i32 (-?\d+), i1 (?:true|false)\)$"
    )
    annot = re.compile(
        r"^(%[\w.$]+) = call %dx\.types\.Handle @dx\.op\.annotateHandle\(i32 216, "
        r"%dx\.types\.Handle (%[\w.$]+), %dx\.types\.ResourceProperties \{ i32 (\d+), i32 (\d+) \}\)$"
    )
    annot_lines = []
    for line in ll.splitlines():
        c = strip_instr(line)
        m = pat.match(c)
        if m:
            add({"name": m.group(1), "legacy": True, "cls": int(m.group(2)), "range": int(m.group(3)),
                 "index": int(m.group(4)), "annotated": False})
            continue
        m = binding.match(c)
        if m:
            if "zeroinitializer" in c:
                lower = upper = space = 0
                rtype = 0
                index_arg = int(re.search(r"zeroinitializer,?\s*i32 (-?\d+), i1", c).group(1))
            else:
                lower, upper, space, rtype = int(m.group(2)), int(m.group(3)), int(m.group(4)), int(m.group(5))
                index_arg = int(m.group(6))
            add({"name": m.group(1), "legacy": False, "lower": lower, "upper": upper, "space": space,
                 "rangeType": rtype, "index": index_arg, "annotated": False})
            continue
        m = annot.match(c)
        if m:
            annot_lines.append(m)
    for m in annot_lines:
        alias, src, pk, pv = m.group(1), m.group(2), int(m.group(3)), int(m.group(4))
        base = by_name.get(src)
        if base is None:
            continue
        h = dict(base)
        h["name"] = alias
        h["annotated"] = True
        h["raw_name"] = src
        h["props_kind"] = pk
        h["props_value"] = pv
        add(h)
    return out


def handle_map(ll: str) -> dict[str, dict]:
    return {h["name"]: h for h in create_handles(ll)}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dxc", required=True)
    ap.add_argument("--ms", required=True)
    ap.add_argument("--ps", required=True)
    ap.add_argument("--bundle", required=True)
    args = ap.parse_args()
    ms_cso, ps_cso, bundle = Path(args.ms), Path(args.ps), Path(args.bundle)
    errors: list[str] = []

    def check(cond: bool, msg: str) -> None:
        if not cond:
            errors.append(msg)

    with tempfile.TemporaryDirectory(prefix="mh_audit_") as td:
        t = Path(td)
        orig_ms = disassemble(args.dxc, ms_cso, t / "orig_ms.ll")
        files = {}
        for name in ("fast_cs.dxil", "fast_vs.dxil", "fallback_cs.dxil", "fallback_vs.dxil"):
            p = bundle / name
            if p.exists():
                files[name] = disassemble(args.dxc, p, t / f"{name}.ll")

        # --- 1) Preservacion de operaciones originales del juego ---
        mem_ops = ("rawBufferLoad", "rawBufferStore", "bufferLoad", "bufferStore", "cbufferLoadLegacy",
                   "textureLoad", "sample", "createHandle", "annotateHandle")
        orig_mem = []
        for op in mem_ops:
            orig_mem += instr_calls(orig_ms, rf"{op}[.\w]*\(")
        orig_set = set(orig_mem)
        print(f"[orig] instrucciones memoria/createHandle: {len(orig_mem)}")

        orig_handles = {h["name"]: h for h in create_handles(orig_ms)}
        game_handles = set(orig_handles)
        print(f"[orig] handles del juego ({'SM6.6+' if any(not h['legacy'] for h in orig_handles.values()) else 'legacy'}): "
              f"{sorted(game_handles)}")

        for fname in ("fast_cs.dxil", "fallback_cs.dxil", "fast_vs.dxil"):
            ll = files.get(fname)
            if ll is None:
                continue
            gen_mem = []
            for op in mem_ops:
                gen_mem += instr_calls(ll, rf"{op}[.\w]*\(")
            missing = [x for x in orig_mem if x not in set(gen_mem)]
            check(not missing, f"{fname}: faltan {len(missing)} ops originales, p.ej. {missing[:2]}")
            hmap = handle_map(ll)
            res_ll = parse_resources(ll)
            # Ningun load/store nuevo puede ir sobre un handle del juego: solo
            # sobre handles emu space999 (u0/t0/t1/b0). Los originales se
            # conservan exactamente (mismas lineas, mismos handles).
            for line in gen_mem:
                if not re.search(r"@dx\.op\.(rawBufferLoad|rawBufferStore|bufferLoad|bufferStore)", line):
                    continue
                if line in orig_set:
                    continue
                hm = re.search(r"%dx\.types\.Handle (%[\w.$]+)", line)
                handle = hm.group(1) if hm else "?"
                info = hmap.get(handle)
                check(info is not None, f"{fname}: load/store sobre handle no declarado {handle}: {line}")
                if info is None:
                    continue
                if info["legacy"]:
                    cname = {0: "srv", 1: "uav", 2: "cbv"}.get(info.get("cls"))
                    ok = False
                    if cname and info["name"].startswith("%emu.") and 0 <= info["range"] < len(res_ll[cname]):
                        e = res_ll[cname][info["range"]]
                        ok = e["space"] == 999 and e["lower"] == info["index"] and e["id"] == len(res_ll[cname]) - 1
                    check(ok, f"{fname}: load/store NUEVO sobre handle legacy {handle} no emu space999: {info}: {line}")
                else:
                    check(info.get("space") == 999,
                          f"{fname}: load/store NUEVO sobre handle no space999 {handle} {info}: {line}")
                    cname = {0: "srv", 1: "uav", 2: "cbv"}[info["rangeType"]]
                    check(any(e["space"] == 999 and e["lower"] == info["lower"] for e in res_ll[cname]),
                          f"{fname}: binding nuevo {handle} {info} no corresponde a recurso emu space999")
            # Los handles del juego (legacy o binding+annotate) conservan su
            # llamada original exacta.
            for h in create_handles(ll):
                if h["name"] in orig_handles:
                    o = orig_handles[h["name"]]
                    if h["legacy"] and o["legacy"]:
                        check((h["cls"], h["range"], h["index"]) == (o["cls"], o["range"], o["index"]),
                              f"{fname}: handle juego legacy {h['name']} cambio: {h} vs {o}")
                    elif not h["legacy"] and not o["legacy"]:
                        check((h["space"], h["lower"], h["upper"], h["rangeType"], h["index"]) ==
                              (o["space"], o["lower"], o["upper"], o["rangeType"], o["index"]),
                              f"{fname}: binding juego {h['name']} cambio: {h} vs {o}")
            print(f"[{fname}] ops originales preservadas, handles juego intactos")

        # --- 2) Recursos y handles legacy (SM 6.5) / binding+annotate (SM 6.6) ---
        for fname in ("fast_cs.dxil", "fallback_cs.dxil", "fast_vs.dxil"):
            ll = files.get(fname)
            if ll is None:
                continue
            res = parse_resources(ll)
            handles = create_handles(ll)
            print(f"[{fname}] recursos: srv={[(e['id'], e['space'], e['lower'], e['name'], e['stride']) for e in res['srv']]}")
            print(f"[{fname}]           uav={[(e['id'], e['space'], e['lower'], e['name']) for e in res['uav']]}")
            print(f"[{fname}]           cbv={[(e['id'], e['space'], e['lower'], e['name']) for e in res['cbv']]}")
            # integridad de IDs/posicion: id == posicion en la lista de su clase
            for cname in ("srv", "uav", "cbv"):
                ids = [e["id"] for e in res[cname]]
                check(ids == list(range(len(ids))), f"{fname}: IDs no consecutivos en {cname}: {ids}")
            for h in handles:
                if h["name"] in orig_handles:
                    continue  # ya contrastado como handle del juego en el paso 1
                if h["annotated"]:
                    # alias anotado: el binding se valida a traves de su crudo
                    continue
                is_emu_name = h["name"].startswith("%emu.")
                if h["legacy"]:
                    cname = {0: "srv", 1: "uav", 2: "cbv"}.get(h["cls"])
                    check(cname is not None, f"{fname}: clase rara para {h['name']}")
                    if cname:
                        entries = res[cname]
                        check(0 <= h["range"] < len(entries),
                              f"{fname}: rangeId {h['range']} fuera de {cname} para {h['name']}")
                        if 0 <= h["range"] < len(entries):
                            e = entries[h["range"]]
                            check(e["space"] == 999, f"{fname}: {h['name']} no apunta a space999: {e}")
                            check(e["lower"] == h["index"],
                                  f"{fname}: {h['name']} index {h['index']} != lowerBound {e['lower']}")
                            check(e["id"] == len(entries) - 1,
                                  f"{fname}: {h['name']} no es el recurso emu anadido al final: {e}")
                    print(f"[{fname}] handle emu legacy {h['name']}: cls={h['cls']} rangeId={h['range']} index={h['index']}")
                elif is_emu_name:
                    # SM 6.6: createHandleFromBinding {lower, upper, space, rangeType}
                    cname = {0: "srv", 1: "uav", 2: "cbv"}.get(h["rangeType"])
                    check(cname is not None, f"{fname}: rangeType raro para {h['name']}")
                    if cname:
                        matches = [e for e in res[cname] if e["space"] == h["space"] and e["lower"] == h["lower"]]
                        check(len(matches) == 1,
                              f"{fname}: binding {h} no casa con una unica entrada {cname} space999: {matches}")
                        check(h["space"] == 999, f"{fname}: {h['name']} binding no space999: {h}")
                        if matches:
                            e = matches[0]
                            check(e["id"] == len(res[cname]) - 1,
                                  f"{fname}: {h['name']} no es el recurso emu anadido al final: {e}")
                    print(f"[{fname}] handle emu binding {h['name']}: rangeType={h['rangeType']} "
                          f"space={h['space']} lower={h['lower']} index={h['index']}")
                else:
                    # handle generado por binding en un shader traducido sin nombre
                    # %emu (p.ej. %1 del fallback VS): debe resolver a space999.
                    cname = {0: "srv", 1: "uav", 2: "cbv"}.get(h["rangeType"])
                    check(cname is not None and h["space"] == 999,
                          f"{fname}: handle binding inesperado {h}")
                    if cname:
                        matches = [e for e in res[cname] if e["space"] == 999 and e["lower"] == h["lower"]]
                        check(len(matches) == 1,
                              f"{fname}: handle binding {h} sin recurso emu space999 correspondiente")
                    print(f"[{fname}] handle binding {h['name']}: rangeType={h['rangeType']} "
                          f"space={h['space']} lower={h['lower']} index={h['index']}")

            # rawBufferLoad emu args: index 0, elementOffset undef, align 4, mask 7/3
            for line in instr_calls(ll, "rawBufferLoad"):
                hm = re.search(r"%dx\.types\.Handle (%[\w.$]+)", line)
                if hm and hm.group(1) == "%emu.args":
                    check("i32 0, i32 undef, i8 7, i32 4" in line or "i32 0, i32 undef, i8 3, i32 4" in line,
                          f"{fname}: operandos rawBufferLoad emu args inesperados: {line}")

        # --- 3) VS FALLBACK generado: stride/elementos/align ---
        fvs = files.get("fallback_vs.dxil")
        if fvs:
            res = parse_resources(fvs)
            check(len(res["srv"]) == 1, f"fallback_vs: se esperaba 1 SRV emu: {res['srv']}")
            if res["srv"]:
                e = res["srv"][0]
                check(e["space"] == 999 and e["lower"] == 0, f"fallback_vs: Emu no es t0 space999: {e}")
                stride = e["stride"]
                check(stride in (16, 8, 4), f"fallback_vs: stride de StructuredBuffer={stride}")
                meta_path = bundle / "meta.bin"
                meta = meta_path.read_bytes()
                max_verts, max_prims, vertex_bytes, max_groups, idx_region = struct.unpack_from("<IIIII", meta, META_BUNDLE_OFFSET)
                unit = 16 if vertex_bytes % 16 == 0 else (8 if vertex_bytes % 8 == 0 else 4)
                check(stride == unit, f"fallback_vs: stride {stride} != unit ({unit})")
                idx_region_elems = idx_region // unit
                step_elems = vertex_bytes // unit
                check(vertex_bytes % unit == 0 and idx_region % unit == 0,
                      "fallback_vs: vertex_bytes/idx_region no divisibles por unit")
                # DXC suele plegar `vid*step + idx_region/unit` en mul/add
                mul_m = re.search(r"mul i32 (%\d+), (\d+)", fvs)
                add_m = re.search(r"add i32 (%\d+), (\d+)", fvs)
                print(f"[fallback_vs] unit={unit} stride_meta={stride} vertex_bytes={vertex_bytes} "
                      f"idx_region={idx_region} elems_const={idx_region_elems} elems_step={step_elems}")
                if mul_m:
                    check(int(mul_m.group(2)) == step_elems,
                          f"fallback_vs: multiplicador {mul_m.group(2)} != {step_elems}")
                if add_m:
                    check(int(add_m.group(2)) == idx_region_elems,
                          f"fallback_vs: constante {add_m.group(2)} != {idx_region_elems}")
                # cargas Emu: elementOffset 0, align 4, mask acorde a unit (unit/4 words)
                loads = [l for l in instr_calls(fvs, "rawBufferLoad")]
                mask = (1 << (unit // 4)) - 1
                check(len(loads) > 0, "fallback_vs: sin rawBufferLoad de Emu")
                hmap = handle_map(fvs)
                emu_handles = [h for h in hmap.values()
                               if (h["legacy"] and h["cls"] == 0 and h["range"] == 0 and h["index"] == 0)
                               or (not h["legacy"] and h["rangeType"] == 0 and h["space"] == 999 and h["lower"] == 0)]
                check(len(emu_handles) > 0, f"fallback_vs: sin handle Emu t0 space999: {list(hmap.values())}")
                # elegir el handle (alias anotado si existe) usado por las cargas
                used_names = set()
                for l in loads:
                    hm = re.search(r"%dx\.types\.Handle (%[\w.$]+)", l)
                    check(hm is not None, f"fallback_vs: load sin handle: {l}")
                    if hm:
                        used_names.add(hm.group(1))
                        info = hmap.get(hm.group(1))
                        check(info is not None, f"fallback_vs: load con handle desconocido {hm.group(1)}")
                        if info:
                            check((info["legacy"] and info["cls"] == 0 and info["range"] == 0 and info["index"] == 0) or
                                  (not info["legacy"] and info["rangeType"] == 0 and info["space"] == 999 and
                                   info["lower"] == 0),
                                  f"fallback_vs: load no usa el handle Emu t0 space999: {info}")
                            check(info.get("props_value") in (None, stride),
                                  f"fallback_vs: annotateHandle props stride {info.get('props_value')} != {stride}")
                for l in loads:
                    check(", i32 0, i8 " in l and f"i8 {mask}, i32 4" in l,
                          f"fallback_vs: load Emu con elementOffset/mask/align inesperado: {l}")
                print(f"[fallback_vs] loads Emu={len(loads)} mask={mask} align=4 elementOffset=0 "
                      f"handles={sorted(used_names)}")

        if errors:
            print("ERRORES:")
            for e in errors:
                print(" -", e)
            return 1
        print("AUDIT_OK")
        return 0


def create_handles_text(ll: str) -> list[str]:
    out = []
    for line in ll.splitlines():
        c = strip_instr(line)
        if "@dx.op.createHandle(" in c:
            out.append(c)
    return out


if __name__ == "__main__":
    raise SystemExit(main())
