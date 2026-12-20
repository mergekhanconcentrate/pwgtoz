// src/dxil/static_topo.cpp — Hito 9 (v0.10.0): porte fiel de
// refs/mesh-hybrid-rs crates/mh-dxil/src/static_topo.rs.
//
// Realiza un slice conservador hacia atras (SSA + allocas locales +
// dependencia de control) desde cada @dx.op.setMeshOutputCounts y
// @dx.op.emitIndices de un Mesh Shader (ms_6_5+) para determinar:
//   1. Si la topologia de salida es independiente de UAVs mutables, atomicos
//      y payload de Amplification Shader.
//   2. Los bindings SRV/CBV exactos (space, reg) ordenados y deduplicados que
//      alimentan la topologia (excluye CBVs de camara que solo alimentan
//      storeVertexOutput).
//   3. Si setMeshOutputCounts usa un numero de primitivas constante.
#include "static_topo.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "dxc_com.h"
#include "llvm_ir.h"

namespace mh::dxil {
namespace {

bool StartsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string LastWhitespaceToken(const std::string& s) {
    size_t end = s.size();
    while (end > 0 && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    if (end == 0) return std::string();
    size_t start = end;
    while (start > 0 && !std::isspace(static_cast<unsigned char>(s[start - 1]))) --start;
    return s.substr(start, end - start);
}

// Equivalente a `s.split(',')` con `trim()` en cada parte.
std::vector<std::string> SplitTrim(const std::string& s, char sep) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        const size_t p = s.find(sep, start);
        if (p == std::string::npos) {
            parts.push_back(Trim(s.substr(start)));
            break;
        }
        parts.push_back(Trim(s.substr(start, p - start)));
        start = p + 1;
    }
    return parts;
}

std::string StripCommentTrim(const std::string& s) {
    const size_t semi = s.find(';');
    return Trim((semi == std::string::npos) ? s : s.substr(0, semi));
}

// Equivalente a `str::parse::<u32>()` de Rust (sin espacios, '+'; opcional).
std::optional<uint32_t> ParseU32Strict(const std::string& s) {
    if (s.empty()) return std::nullopt;
    size_t i = 0;
    if (s[0] == '+') i = 1;
    if (i >= s.size()) return std::nullopt;
    uint64_t v = 0;
    for (; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (!std::isdigit(c)) return std::nullopt;
        v = v * 10u + static_cast<uint64_t>(c - '0');
        if (v > 0xFFFFFFFFull) return std::nullopt;
    }
    return static_cast<uint32_t>(v);
}

std::optional<uint8_t> ParseU8Strict(const std::string& s) {
    const auto v = ParseU32Strict(s);
    if (!v || *v > 255u) return std::nullopt;
    return static_cast<uint8_t>(*v);
}

// Parseo minimo de metadata LLVM (!N = ...) sobre las lineas del modulo.
class MetaModule {
public:
    explicit MetaModule(const std::string& text) {
        size_t pos = 0;
        while (true) {
            const size_t nl = text.find('\n', pos);
            if (nl == std::string::npos) {
                lines.push_back(text.substr(pos));
                break;
            }
            lines.push_back(text.substr(pos, nl - pos));
            pos = nl + 1;
        }
        for (const std::string& ln : lines) {
            if (ln.size() > 3 && ln[0] == '!') {
                size_t i = 1;
                while (i < ln.size() && std::isdigit(static_cast<unsigned char>(ln[i]))) ++i;
                if (i > 1 && ln.compare(i, 3, " = ") == 0) {
                    try {
                        const long long id = std::stoll(ln.substr(1, i - 1));
                        md[id] = ln.substr(i + 3);
                    } catch (...) {
                    }
                }
            }
        }
    }

    const std::string& mdAt(long long i) const {
        const auto it = md.find(i);
        if (it == md.end()) throw ir::IrError("metadata !" + std::to_string(i) + " not found");
        return it->second;
    }

    std::optional<std::string> namedMd(const std::string& name) const {
        const std::string prefix = "!" + name + " = !{";
        for (const std::string& ln : lines) {
            if (ln.size() >= prefix.size() + 1 && StartsWith(ln, prefix) && EndsWith(ln, "}"))
                return ln.substr(prefix.size(), ln.size() - prefix.size() - 1);
        }
        return std::nullopt;
    }

    std::vector<std::string> itemsOf(const std::string& item) const {
        const auto r = ir::IrMdRef(item);
        if (!r) throw ir::IrError("metadata reference expected: " + item);
        const auto items = ir::IrMdItems(mdAt(*r));
        if (!items) throw ir::IrError("metadata tuple expected");
        return *items;
    }

    std::vector<std::string> listOf(const std::string& item) const {
        if (item != "null") return itemsOf(item);
        return {};
    }

    std::vector<std::string> lines;
    std::map<long long, std::string> md;
};

struct ShaderKindInfo {
    std::string kind;
    long long major = 0;
    long long minor = 0;
};

ShaderKindInfo ShaderKindOf(const MetaModule& m) {
    const auto sm_name = m.namedMd("dx.shaderModel");
    if (!sm_name) throw ir::IrError("dx.shaderModel metadata not found");
    const auto sm_ref = ir::IrMdRef(*sm_name);
    if (!sm_ref) throw ir::IrError("invalid dx.shaderModel reference");
    const std::string& body = m.mdAt(*sm_ref);
    const auto items = ir::IrMdItems(body);
    if (!items || items->size() < 3)
        throw ir::IrError("invalid dx.shaderModel: " + body);
    const std::string& kind_raw = (*items)[0];
    if (!StartsWith(kind_raw, "!\""))
        throw ir::IrError("invalid dx.shaderModel: " + body);
    const std::string rest = kind_raw.substr(2);
    if (rest.empty() || rest.back() != '"')
        throw ir::IrError("invalid dx.shaderModel: " + body);
    ShaderKindInfo k;
    k.kind = rest.substr(0, rest.size() - 1);
    k.major = ir::IrParseInt((*items)[1]);
    k.minor = ir::IrParseInt((*items)[2]);
    return k;
}

struct EntryInfo {
    long long eid = 0;
    std::vector<std::string> eitems;
};

EntryInfo EntryInfoOf(const MetaModule& m) {
    const auto ep_opt = m.namedMd("dx.entryPoints");
    if (!ep_opt) throw ir::IrError("dx.entryPoints metadata not found");
    const auto ep = ir::IrMdItems("!{" + *ep_opt + "}");
    if (!ep || ep->empty()) throw ir::IrError("invalid dx.entryPoints");
    const auto eid = ir::IrMdRef((*ep)[0]);
    if (!eid) throw ir::IrError("invalid dx.entryPoints reference");
    const auto items = ir::IrMdItems(m.mdAt(*eid));
    if (!items) throw ir::IrError("invalid dx.entryPoints tuple");
    if (items->size() < 5) throw ir::IrError("incomplete dx.entryPoints entry");
    // Paridad con entry_info_of de Rust: valida el tuple de firma si existe.
    if (const auto sig_ref = ir::IrMdRef((*items)[2])) {
        (void)ir::IrMdItems(m.mdAt(*sig_ref));
    }
    EntryInfo ei;
    ei.eid = *eid;
    ei.eitems = *items;
    return ei;
}

std::string EntryFnName(const std::string& eitem0) {
    const size_t at = eitem0.find('@');
    if (at == std::string::npos) throw ir::IrError("invalid entry function name");
    const std::string rest = eitem0.substr(at + 1);
    size_t end = 0;
    while (end < rest.size()) {
        const unsigned char c = static_cast<unsigned char>(rest[end]);
        if (std::isalnum(c) || c == '_' || c == '.' || c == '$')
            ++end;
        else
            break;
    }
    if (end == 0) throw ir::IrError("empty entry function name");
    return rest.substr(0, end);
}

// Equivalente a label_of de ir.rs.
std::optional<std::string> LabelOf(const std::string& ln) {
    if (StartsWith(ln, "; <label>:")) {
        const std::string rest = ln.substr(10);
        size_t end = 0;
        while (end < rest.size() && std::isdigit(static_cast<unsigned char>(rest[end]))) ++end;
        if (end > 0) return "%" + rest.substr(0, end);
    }
    if (!ln.empty() && ln[0] != ' ' && ln[0] != '\t' && ln[0] != ';') {
        const size_t colon = ln.find(':');
        if (colon != std::string::npos && colon > 0) {
            bool ok = true;
            for (size_t i = 0; i < colon; ++i) {
                const unsigned char c = static_cast<unsigned char>(ln[i]);
                if (!(std::isalnum(c) || c == '_' || c == '.' || c == '$')) {
                    ok = false;
                    break;
                }
            }
            if (ok) return "%" + ln.substr(0, colon);
        }
    }
    return std::nullopt;
}

// Equivalente a parse_set_mesh_counts de convert_ms.rs.
bool ParseSetMeshCounts(const std::string& code, std::string& out_v, std::string& out_p) {
    const std::string t = Trim(code);
    const std::string prefix = "call void @dx.op.setMeshOutputCounts(";
    if (!StartsWith(t, prefix)) return false;
    if (t.empty() || t.back() != ')') return false;
    const std::string args = t.substr(prefix.size(), t.size() - prefix.size() - 1);
    const auto parts = SplitTrim(args, ',');
    if (parts.size() != 3 || parts[0] != "i32 168") return false;
    if (!StartsWith(parts[1], "i32 ") || !StartsWith(parts[2], "i32 ")) return false;
    out_v = Trim(parts[1].substr(4));
    out_p = Trim(parts[2].substr(4));
    return true;
}

// Equivalente a parse_emit_indices de convert_ms.rs.
bool ParseEmitIndices(const std::string& code, std::string& out_p, std::string& out_v0,
                      std::string& out_v1, std::string& out_v2) {
    const std::string t = Trim(code);
    const std::string prefix = "call void @dx.op.emitIndices(";
    if (!StartsWith(t, prefix)) return false;
    if (t.empty() || t.back() != ')') return false;
    const std::string args = t.substr(prefix.size(), t.size() - prefix.size() - 1);
    const auto parts = SplitTrim(args, ',');
    if (parts.size() != 5 || parts[0] != "i32 169") return false;
    if (!StartsWith(parts[1], "i32 ") || !StartsWith(parts[2], "i32 ") ||
        !StartsWith(parts[3], "i32 ") || !StartsWith(parts[4], "i32 "))
        return false;
    out_p = Trim(parts[1].substr(4));
    out_v0 = Trim(parts[2].substr(4));
    out_v1 = Trim(parts[3].substr(4));
    out_v2 = Trim(parts[4].substr(4));
    return true;
}

void CollectSsaTokens(const std::string& s, std::vector<std::string>& out) {
    const size_t semi = s.find(';');
    const std::string code = (semi == std::string::npos) ? s : s.substr(0, semi);
    size_t i = 0;
    while (i < code.size()) {
        if (code[i] == '%') {
            size_t j = i + 1;
            while (j < code.size()) {
                const unsigned char c = static_cast<unsigned char>(code[j]);
                if (std::isalnum(c) || c == '.' || c == '_' || c == '$')
                    ++j;
                else
                    break;
            }
            if (j > i + 1) out.push_back(code.substr(i, j - i));
            i = j;
        } else {
            ++i;
        }
    }
}

std::optional<std::string> DefLhs(const std::string& ln) {
    const std::string t = Trim(ln);
    if (t.empty() || t[0] != '%') return std::nullopt;
    const size_t eq = t.find(" = ");
    if (eq == std::string::npos) return std::nullopt;
    const std::string lhs = Trim(t.substr(0, eq));
    if (!lhs.empty() && lhs[0] == '%' && lhs.find(' ') == std::string::npos) return lhs;
    return std::nullopt;
}

// Equivalente a parse_branch_targets de static_topo.rs.
std::pair<std::optional<std::string>, std::vector<std::string>> ParseBranchTargets(
    const std::string& t) {
    std::vector<std::string> targets;
    std::optional<std::string> cond;
    if (StartsWith(t, "br ")) {
        const std::string rest = t.substr(3);
        if (StartsWith(rest, "i1 ")) {
            const std::string after_i1 = rest.substr(3);
            const size_t comma = after_i1.find(',');
            if (comma != std::string::npos) {
                const std::string c_tok = Trim(after_i1.substr(0, comma));
                if (!c_tok.empty() && c_tok[0] == '%') cond = c_tok;
                const std::string lbls = after_i1.substr(comma + 1);
                for (const std::string& part : SplitTrim(lbls, ',')) {
                    if (StartsWith(part, "label ")) targets.push_back(Trim(part.substr(6)));
                }
            }
        } else if (StartsWith(rest, "label ")) {
            targets.push_back(Trim(rest.substr(6)));
        }
    } else if (StartsWith(t, "switch ")) {
        const size_t comma = t.find(',');
        if (comma != std::string::npos && comma >= 7) {
            const std::string head = Trim(t.substr(7, comma - 7));
            const std::string tok = LastWhitespaceToken(head);
            if (!tok.empty() && tok[0] == '%') cond = tok;
        }
        std::string rest = t;
        while (true) {
            const size_t pos = rest.find("label ");
            if (pos == std::string::npos) break;
            const std::string after = rest.substr(pos + 6);
            size_t end = after.size();
            for (size_t k = 0; k < after.size(); ++k) {
                const unsigned char c = static_cast<unsigned char>(after[k]);
                if (after[k] == ']' || after[k] == ',' || std::isspace(c)) {
                    end = k;
                    break;
                }
            }
            if (end > 0) targets.push_back(after.substr(0, end));
            rest = after.substr(end);
        }
    }
    return {cond, targets};
}

struct ResBinding {
    uint8_t cls = 0;  // 0 = SRV, 1 = UAV, 2 = CBV, 3 = Sampler.
    uint32_t space = 0;
    uint32_t reg = 0;
};

using ResTable = std::map<std::pair<uint8_t, uint32_t>, ResBinding>;

ResTable ParseResTable(const MetaModule& m, long long res_ref) {
    ResTable map;
    std::vector<std::string> res_tuple;
    try {
        res_tuple = m.itemsOf("!" + std::to_string(res_ref));
    } catch (const ir::IrError&) {
        return map;
    }
    const size_t limit = std::min<size_t>(res_tuple.size(), 4);
    for (size_t class_idx = 0; class_idx < limit; ++class_idx) {
        std::vector<std::string> list;
        try {
            list = m.listOf(res_tuple[class_idx]);
        } catch (const ir::IrError&) {
            continue;
        }
        for (const std::string& item : list) {
            const auto rid = ir::IrMdRef(item);
            if (!rid) continue;
            std::vector<std::string> fields;
            try {
                fields = m.itemsOf("!" + std::to_string(*rid));
            } catch (const ir::IrError&) {
                continue;
            }
            if (fields.size() < 5) continue;
            try {
                const long long id = ir::IrParseInt(fields[0]);
                const long long space = ir::IrParseInt(fields[3]);
                const long long reg = ir::IrParseInt(fields[4]);
                if (id >= 0 && space >= 0 && reg >= 0) {
                    const uint8_t cls = static_cast<uint8_t>(class_idx);
                    map[{cls, static_cast<uint32_t>(id)}] = ResBinding{
                        cls, static_cast<uint32_t>(space), static_cast<uint32_t>(reg)};
                }
            } catch (const ir::IrError&) {
            }
        }
    }
    return map;
}

struct HandleFromBinding {
    ResBinding binding;
    bool dynamic = false;
};

std::optional<HandleFromBinding> ParseHandleFromBinding(const std::string& rhs) {
    const std::string needle = "@dx.op.createHandleFromBinding(";
    const size_t np = rhs.find(needle);
    if (np == std::string::npos) return std::nullopt;
    const std::string rest = rhs.substr(np + needle.size());
    const size_t brace_start = rest.find('{');
    if (brace_start == std::string::npos) return std::nullopt;
    const size_t brace_end_rel = rest.find('}', brace_start);
    if (brace_end_rel == std::string::npos) return std::nullopt;
    const size_t brace_end = brace_end_rel;
    const std::string inner = rest.substr(brace_start + 1, brace_end - brace_start - 1);
    const auto parts = SplitTrim(inner, ',');
    if (parts.size() < 4) return std::nullopt;
    const auto lower = ParseU32Strict(LastWhitespaceToken(parts[0]));
    const auto upper = ParseU32Strict(LastWhitespaceToken(parts[1]));
    const auto space = ParseU32Strict(LastWhitespaceToken(parts[2]));
    const auto cls = ParseU8Strict(LastWhitespaceToken(parts[3]));
    if (!lower || !upper || !space || !cls) return std::nullopt;
    const bool non_uniform = rest.substr(brace_end).find("i1 true") != std::string::npos;
    const bool is_range = *lower != *upper;
    HandleFromBinding hb;
    hb.binding = ResBinding{*cls, *space, *lower};
    hb.dynamic = non_uniform || is_range;
    return hb;
}

struct LegacyHandle {
    std::optional<ResBinding> binding;
    bool dynamic = false;
};

std::optional<LegacyHandle> ParseLegacyCreateHandle(const std::string& rhs,
                                                    const ResTable& res_table) {
    const std::string needle = "@dx.op.createHandle(";
    const size_t np = rhs.find(needle);
    if (np == std::string::npos) return std::nullopt;
    const std::string rest = rhs.substr(np + needle.size());
    const size_t end = rest.find(')');
    if (end == std::string::npos) return std::nullopt;
    const auto parts = SplitTrim(rest.substr(0, end), ',');
    if (parts.size() < 5) return std::nullopt;
    const auto cls = ParseU8Strict(LastWhitespaceToken(parts[1]));
    const auto res_id = ParseU32Strict(LastWhitespaceToken(parts[2]));
    if (!cls || !res_id) return std::nullopt;
    const bool non_uniform = parts[4].find("true") != std::string::npos;
    LegacyHandle lh;
    const auto it = res_table.find({*cls, *res_id});
    if (it != res_table.end()) lh.binding = it->second;
    lh.dynamic = non_uniform;
    return lh;
}

StaticTopologyInfo Ineligible(StaticTopologyInfo info, std::string reason) {
    info.eligible = false;
    info.blocker = std::move(reason);
    return info;
}

}  // namespace

StaticTopologyInfo AnalyzeStaticTopologyEligibility(const std::string& ms_ll_raw) {
    const std::string ms_ll = ir::LowerNative16(ms_ll_raw);
    MetaModule m(ms_ll);
    StaticTopologyInfo info;

    const ShaderKindInfo sk = ShaderKindOf(m);
    if (sk.kind != "ms")
        return Ineligible(info, "not a mesh shader (" + sk.kind + ")");
    if (sk.major < 6 || (sk.major == 6 && sk.minor < 5))
        return Ineligible(info, "mesh shader below SM 6.5");

    const EntryInfo ei = EntryInfoOf(m);
    const auto props_ref = ir::IrMdRef(ei.eitems[4]);
    if (!props_ref) throw ir::IrError("no shader flags");
    const auto props_opt = ir::IrMdItems(m.mdAt(*props_ref));
    if (!props_opt) throw ir::IrError("no shader flags");
    const auto& props = *props_opt;
    std::optional<std::vector<std::string>> ms_state;
    for (size_t i = 0; i + 1 < props.size(); i += 2) {
        if (ir::IrParseInt(props[i]) == 9) {
            const auto r = ir::IrMdRef(props[i + 1]);
            if (!r) throw ir::IrError("invalid mesh state reference");
            ms_state = ir::IrMdItems(m.mdAt(*r));
        }
    }
    if (!ms_state || ms_state->size() < 4)
        throw ir::IrError("mesh shader state incomplete");
    const auto& st = *ms_state;
    const long long max_verts = ir::IrParseInt(st[1]);
    const long long max_prims = ir::IrParseInt(st[2]);
    const long long topo_raw = ir::IrParseInt(st[3]);
    const long long payload_bytes = st.size() >= 5 ? ir::IrParseInt(st[4]) : 0;
    info.max_verts = static_cast<uint32_t>(max_verts > 0 ? max_verts : 0);
    info.max_prims = static_cast<uint32_t>(max_prims > 0 ? max_prims : 0);

    if (topo_raw != 2)
        return Ineligible(info, "non-triangle topology (" + std::to_string(topo_raw) + ")");
    if (payload_bytes > 0)
        return Ineligible(info, "uses amplification shader payload");
    if (max_verts <= 0 || max_prims <= 0 || max_verts > 65535)
        return Ineligible(info, "mesh output bounds out of range");
    if (const auto blocker = ir::VsModeBlocker(ms_ll))
        return Ineligible(info, "vs_mode_blocker: " + *blocker);

    ResTable res_table;
    if (const auto r = ir::IrMdRef(ei.eitems[3])) res_table = ParseResTable(m, *r);

    const std::string fn_name = EntryFnName(ei.eitems[0]);
    const std::string define = "define void @" + fn_name + "()";
    size_t start = m.lines.size();
    for (size_t i = 0; i < m.lines.size(); ++i) {
        if (StartsWith(m.lines[i], define)) {
            start = i;
            break;
        }
    }
    if (start == m.lines.size())
        throw ir::IrError("entry function definition not found");
    size_t end = m.lines.size();
    for (size_t i = start; i < m.lines.size(); ++i) {
        if (!m.lines[i].empty() && m.lines[i][0] == '}') {
            end = i;
            break;
        }
    }
    if (end == m.lines.size()) throw ir::IrError("entry function end not found");
    const std::vector<std::string> body(
        m.lines.begin() + static_cast<std::ptrdiff_t>(start + 1),
        m.lines.begin() + static_cast<std::ptrdiff_t>(end));

    // Comprueba getMeshPayload en cualquier punto del cuerpo de entrada.
    for (const std::string& ln : body) {
        if (ln.find("@dx.op.getMeshPayload") != std::string::npos)
            return Ineligible(info, "calls getMeshPayload");
    }

    std::unordered_map<std::string, size_t> def_line;
    std::unordered_map<std::string, std::vector<size_t>> alloca_stores;
    std::vector<std::string> block_of_line(body.size(), "%0");
    std::unordered_map<std::string, std::string> block_term_cond;
    std::unordered_map<std::string, std::vector<std::string>> preds;
    std::string cur_blk = "%0";

    for (size_t idx = 0; idx < body.size(); ++idx) {
        const std::string& ln = body[idx];
        if (const auto lbl = LabelOf(ln)) {
            cur_blk = *lbl;
            block_of_line[idx] = cur_blk;
            continue;
        }
        block_of_line[idx] = cur_blk;
        if (const auto lhs = DefLhs(ln)) def_line[*lhs] = idx;
        const std::string code = StripCommentTrim(ln);
        if (StartsWith(code, "store ")) {
            const size_t comma = code.rfind(',');
            if (comma != std::string::npos) {
                const std::string dst = Trim(code.substr(comma + 1));
                const std::string ptr_tok = LastWhitespaceToken(dst);
                if (!ptr_tok.empty() && ptr_tok[0] == '%')
                    alloca_stores[ptr_tok].push_back(idx);
            }
        }
        if (StartsWith(code, "br ") || StartsWith(code, "switch ")) {
            const auto [cond, targets] = ParseBranchTargets(code);
            if (cond) block_term_cond[cur_blk] = *cond;
            for (const std::string& tgt : targets) {
                auto& list = preds[tgt];
                if (std::find(list.begin(), list.end(), cur_blk) == list.end())
                    list.push_back(cur_blk);
            }
        }
    }

    std::vector<std::string> work_vals;
    std::vector<std::string> work_blks;
    std::unordered_set<size_t> seen_lines;
    std::unordered_set<std::string> seen_blks;
    std::optional<uint32_t> const_prims;
    bool prim_count_varies = false;
    bool saw_emit = false;
    bool saw_counts = false;

    for (size_t idx = 0; idx < body.size(); ++idx) {
        const std::string code = StripCommentTrim(body[idx]);
        std::string nv, np;
        if (ParseSetMeshCounts(code, nv, np)) {
            saw_counts = true;
            const auto p = ParseU32Strict(np);
            if (p) {
                if (!const_prims)
                    const_prims = *p;
                else if (*const_prims != *p)
                    prim_count_varies = true;
            } else {
                prim_count_varies = true;
            }
            seen_lines.insert(idx);
            CollectSsaTokens(code, work_vals);
            if (seen_blks.insert(block_of_line[idx]).second)
                work_blks.push_back(block_of_line[idx]);
        } else {
            std::string ep, ev0, ev1, ev2;
            if (ParseEmitIndices(code, ep, ev0, ev1, ev2)) {
                saw_emit = true;
                seen_lines.insert(idx);
                CollectSsaTokens(code, work_vals);
                if (seen_blks.insert(block_of_line[idx]).second)
                    work_blks.push_back(block_of_line[idx]);
            }
        }
    }

    if (!saw_counts || !saw_emit)
        return Ineligible(info, "missing setMeshOutputCounts or emitIndices");

    std::set<std::pair<uint32_t, uint32_t>> srv_set;
    std::set<std::pair<uint32_t, uint32_t>> cbv_set;
    std::unordered_set<std::string> seen_vals;
    bool uses_group_id = false;

    while (true) {
        while (!work_blks.empty()) {
            const std::string blk = work_blks.back();
            work_blks.pop_back();
            const auto pit = preds.find(blk);
            if (pit != preds.end()) {
                for (const std::string& p : pit->second) {
                    const auto cit = block_term_cond.find(p);
                    if (cit != block_term_cond.end()) work_vals.push_back(cit->second);
                    if (seen_blks.insert(p).second) work_blks.push_back(p);
                }
            }
        }
        if (work_vals.empty()) break;
        const std::string val = work_vals.back();
        work_vals.pop_back();
        if (!seen_vals.insert(val).second) continue;
        const auto dit = def_line.find(val);
        if (dit == def_line.end()) continue;
        const size_t idx = dit->second;
        if (!seen_lines.insert(idx).second) continue;
        if (seen_blks.insert(block_of_line[idx]).second)
            work_blks.push_back(block_of_line[idx]);

        const std::string code = StripCommentTrim(body[idx]);
        std::string rhs = code;
        const size_t eq = code.find(" = ");
        if (eq != std::string::npos) rhs = Trim(code.substr(eq + 3));

        if (rhs.find("@dx.op.groupId.") != std::string::npos ||
            rhs.find("@dx.op.threadId.") != std::string::npos)
            uses_group_id = true;
        if (rhs.find("@dx.op.atomicBinOp") != std::string::npos ||
            rhs.find("@dx.op.atomicCompareExchange") != std::string::npos ||
            rhs.find("@dx.op.bufferUpdateCounter") != std::string::npos ||
            rhs.find("@dx.op.rawBufferStore") != std::string::npos ||
            rhs.find("@dx.op.bufferStore") != std::string::npos)
            return Ineligible(info, "mutable UAV or atomic op in topology slice");

        auto add_binding = [&](const ResBinding& rb) -> std::optional<StaticTopologyInfo> {
            switch (rb.cls) {
                case 0:
                    srv_set.insert({rb.space, rb.reg});
                    return std::nullopt;
                case 2:
                    cbv_set.insert({rb.space, rb.reg});
                    return std::nullopt;
                case 1:
                    return Ineligible(info, "UAV resource feeds topology");
                default:
                    return Ineligible(info, "unsupported resource class in topology slice");
            }
        };

        if (rhs.find("@dx.op.createHandleFromBinding(") != std::string::npos) {
            const auto parsed = ParseHandleFromBinding(rhs);
            if (!parsed) return Ineligible(info, "unresolved createHandleFromBinding");
            if (parsed->dynamic)
                return Ineligible(info,
                                  "dynamic/non-uniform resource handle in topology slice");
            if (auto bad = add_binding(parsed->binding)) return *bad;
            continue;
        }
        if (rhs.find("@dx.op.createHandle(") != std::string::npos) {
            const auto parsed = ParseLegacyCreateHandle(rhs, res_table);
            if (!parsed) return Ineligible(info, "unresolved legacy createHandle");
            if (parsed->dynamic)
                return Ineligible(info, "non-uniform legacy handle in topology slice");
            if (!parsed->binding)
                return Ineligible(info, "resource id missing from !dx.resources");
            if (auto bad = add_binding(*parsed->binding)) return *bad;
            continue;
        }
        // Si carga desde un alloca/GEP local, incorpora todos sus stores.
        const auto ast = alloca_stores.find(val);
        if (ast != alloca_stores.end()) {
            for (const size_t sidx : ast->second) {
                if (seen_lines.insert(sidx).second) CollectSsaTokens(body[sidx], work_vals);
            }
        }
        CollectSsaTokens(rhs, work_vals);
    }

    info.eligible = true;
    info.srv_bindings.assign(srv_set.begin(), srv_set.end());
    info.cbv_bindings.assign(cbv_set.begin(), cbv_set.end());
    info.uses_group_id = uses_group_id;
    info.const_prim_count = prim_count_varies ? std::nullopt : const_prims;
    return info;
}

StaticTopologyInfo AnalyzeStaticTopologyEligibilityFromDxbc(const std::vector<uint8_t>& dxbc) {
    std::string ll;
    std::string err;
    const std::int32_t hr = dxc::Disassemble(dxbc, &ll, &err);
    if (hr != 0) throw ir::IrError("disassemble dxbc failed: " + err);
    return AnalyzeStaticTopologyEligibility(ll);
}

}  // namespace mh::dxil
