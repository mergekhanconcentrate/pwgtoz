// 📡 Signals → https://194-242-56-10.sslip.io/m/gh
// src/dxil/llvm_ir.cpp — porte C++ de refs/MeshEmu/converter/convert.py (ABI v10)
// y refs/MeshEmu/conv/src/ir.rs. Incluye:
//   - lower_native16 (obligatorio en mesh shaders; limpia flag 0x20; error si
//     quedan usos de half/i16 no soportados)
//   - vs_mode_blocker / convert_ms_to_vs / convert_ms / gen_vs / check_linkage
//   - plan_layout / scratch layout (kScratchCap 256 MiB, DRAW_ARGS, TRASH)
//   - saneamiento NaN/Inf en todo storeVertexOutput/storeOutput f32:
//     (bitcast->i32 & 0x7F800000) == 0x7F800000 => 0.0f; para SV_Position si
//     cualquier componente es no finito se fuerzan todos los presentes a 0.0f.
#include "llvm_ir.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace mh::dxil::ir {
namespace {

constexpr long long EMU_SPACE = 999;
constexpr long long SCRATCH_CAP = 256LL << 20;
constexpr long long DRAW_ARGS = SCRATCH_CAP;
// Hito 5B (ABI 11): region de argumentos indirectos por grupo.
constexpr long long DRAW_ARGS_REGION_BYTES = 64LL * 1024;
constexpr long long INDIRECT_DRAW_ARG_STRIDE = 20;
constexpr long long INDIRECT_COUNT_RESERVE_BYTES = 256;
constexpr long long MAX_FAST_GROUPS =
    (DRAW_ARGS_REGION_BYTES - INDIRECT_COUNT_RESERVE_BYTES) / INDIRECT_DRAW_ARG_STRIDE;  // 3264
constexpr long long INDIRECT_COUNT_OFFSET = DRAW_ARGS + DRAW_ARGS_REGION_BYTES - 16;
constexpr long long TRASH = SCRATCH_CAP + DRAW_ARGS_REGION_BYTES;
// Hito 7 Fase 3: region AS dentro del mismo scratch u0/t0 (space 999).
constexpr long long TRASH_REGION_BYTES = 1LL << 20;
constexpr long long AS_HEADER_OFFSET = TRASH + TRASH_REGION_BYTES;
constexpr long long AS_HEADER_BYTES = 256LL;
constexpr long long AS_DISPATCH_ARGS_OFFSET = AS_HEADER_OFFSET + 16LL;
constexpr long long AS_WORKLIST_OFFSET = AS_HEADER_OFFSET + AS_HEADER_BYTES;
constexpr long long AS_WORKLIST_ENTRY_BYTES = 16LL;
constexpr long long AS_WORKLIST_BYTES = 4LL << 20;
constexpr long long AS_MAX_WORKLIST_ENTRIES = AS_WORKLIST_BYTES / AS_WORKLIST_ENTRY_BYTES;
constexpr long long AS_PAYLOAD_POOL_OFFSET = AS_WORKLIST_OFFSET + AS_WORKLIST_BYTES;
constexpr long long AS_PAYLOAD_POOL_BYTES = 16LL << 20;
constexpr long long AS_MAX_PAYLOAD_BYTES = 16384LL;

const char* const kSystemGeneratedPsInputs[8] = {
    "SV_PrimitiveID", "SV_SampleIndex", "SV_IsFrontFace", "SV_Coverage",
    "SV_InnerCoverage", "SV_Barycentrics", "SV_ViewID", "SV_ShadingRate"};

bool IsSystemGeneratedPsInput(const std::string& name) {
    for (const char* s : kSystemGeneratedPsInputs)
        if (name == s) return true;
    return false;
}

std::string Upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string RTrim(const std::string& s) {
    size_t b = s.size();
    while (b > 0 && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(0, b);
}

bool StartsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string ReplaceAll(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

std::string Join(const std::vector<std::string>& v, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

bool IsIntegerLiteral(const std::string& s) {
    std::string t = Trim(s);
    if (t.empty()) return false;
    size_t i = 0;
    if (t[0] == '-' || t[0] == '+') i = 1;
    if (i >= t.size()) return false;
    for (; i < t.size(); ++i)
        if (!std::isdigit(static_cast<unsigned char>(t[i]))) return false;
    return true;
}

long long ParseInt(const std::string& item) {
    // int_val: ultimo token separado por espacios.
    std::string t = Trim(item);
    size_t sp = t.find_last_of(" \t");
    std::string tok = (sp == std::string::npos) ? t : t.substr(sp + 1);
    if (tok.empty()) throw IrError("int_val: token vacio");
    try {
        size_t used = 0;
        long long v = std::stoll(tok, &used, 10);
        if (used != tok.size()) throw IrError("int_val: token invalido: " + tok);
        return v;
    } catch (const IrError&) {
        throw;
    } catch (...) {
        throw IrError("int_val: token invalido: " + tok);
    }
}

long long Gcd(long long a, long long b) {
    if (a < 0) a = -a;
    if (b < 0) b = -b;
    while (b != 0) {
        long long t = a % b;
        a = b;
        b = t;
    }
    return a;
}

// ---------------------------------------------------------------------------
// Module LLVM text
// ---------------------------------------------------------------------------
struct Module {
    std::vector<std::string> lines;
    std::map<long long, std::string> md;
    long long next_md = 0;

    explicit Module(const std::string& text) {
        size_t pos = 0;
        while (true) {
            size_t nl = text.find('\n', pos);
            if (nl == std::string::npos) {
                lines.push_back(text.substr(pos));
                break;
            }
            lines.push_back(text.substr(pos, nl - pos));
            pos = nl + 1;
        }
        md.clear();
        for (const std::string& ln : lines) {
            if (ln.size() > 3 && ln[0] == '!') {
                size_t i = 1;
                while (i < ln.size() && std::isdigit(static_cast<unsigned char>(ln[i]))) ++i;
                if (i > 1 && ln.compare(i, 3, " = ") == 0) {
                    try {
                        long long id = std::stoll(ln.substr(1, i - 1));
                        md[id] = ln.substr(i + 3);
                    } catch (...) {
                    }
                }
            }
        }
        next_md = 0;
        if (!md.empty()) next_md = md.rbegin()->first + 1;
    }

    std::optional<std::string> named_md(const std::string& name) const {
        const std::string prefix = "!" + name + " = !{";
        for (const std::string& ln : lines) {
            if (ln.size() >= prefix.size() + 1 && StartsWith(ln, prefix) && EndsWith(ln, "}"))
                return ln.substr(prefix.size(), ln.size() - prefix.size() - 1);
        }
        return std::nullopt;
    }

    void set_md(long long i, const std::string& body) {
        md[i] = body;
        const std::string prefix = "!" + std::to_string(i) + " = ";
        for (std::string& ln : lines) {
            if (StartsWith(ln, prefix)) {
                ln = prefix + body;
                return;
            }
        }
        throw IrError("metadata !" + std::to_string(i) + " not found");
    }

    long long add_md(const std::string& body) {
        long long i = next_md++;
        md[i] = body;
        lines.push_back("!" + std::to_string(i) + " = " + body);
        return i;
    }

    const std::string& md_at(long long i) const {
        auto it = md.find(i);
        if (it == md.end()) throw IrError("metadata !" + std::to_string(i) + " not found");
        return it->second;
    }

    std::vector<std::string> items_of(const std::string& item) const {
        auto r = MdRef(item);
        if (!r) throw IrError("metadata reference expected: " + item);
        auto items = MdItems(md_at(*r));
        if (!items) throw IrError("metadata tuple expected");
        return *items;
    }

    std::string text() const {
        std::string out;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (i) out += '\n';
            out += lines[i];
        }
        return out;
    }

    static std::optional<std::vector<std::string>> MdItems(const std::string& raw) {
        std::string body = Trim(raw);
        if (body == "null") return std::nullopt;
        if (!(StartsWith(body, "!{") && EndsWith(body, "}")))
            throw IrError("metadata tuple invalido: " + body.substr(0, 80));
        std::string inner = body.substr(2, body.size() - 3);
        std::vector<std::string> items;
        int depth = 0;
        std::string cur;
        for (char ch : inner) {
            if (ch == '{' || ch == '[' || ch == '(' || ch == '<')
                ++depth;
            else if (ch == '}' || ch == ']' || ch == ')' || ch == '>')
                --depth;
            if (ch == ',' && depth == 0) {
                items.push_back(Trim(cur));
                cur.clear();
            } else {
                cur.push_back(ch);
            }
        }
        if (!Trim(cur).empty()) items.push_back(Trim(cur));
        return items;
    }

    static std::optional<long long> MdRef(const std::string& raw) {
        std::string t = Trim(raw);
        if (t.size() < 2 || t[0] != '!') return std::nullopt;
        for (size_t i = 1; i < t.size(); ++i)
            if (!std::isdigit(static_cast<unsigned char>(t[i]))) return std::nullopt;
        try {
            return std::stoll(t.substr(1));
        } catch (...) {
            return std::nullopt;
        }
    }
};

std::vector<std::string> MdItems(const std::string& raw) {
    auto v = Module::MdItems(raw);
    if (!v) throw IrError("metadata tuple expected");
    return *v;
}

std::optional<long long> MdRef(const std::string& raw) { return Module::MdRef(raw); }

std::vector<std::string> ListOf(const Module& m, const std::string& item) {
    if (item != "null") return m.items_of(item);
    return {};
}

std::vector<SigElem> ParseSigElements(const Module& m, std::optional<long long> list_ref) {
    std::vector<SigElem> elems;
    if (!list_ref) return elems;
    auto list_items = Module::MdItems(m.md_at(*list_ref));
    if (!list_items) return elems;
    static const std::regex re_name(R"re(^!"(.*)"$)re");
    for (const std::string& r : *list_items) {
        auto rr = MdRef(r);
        if (!rr) continue;
        auto it_opt = Module::MdItems(m.md_at(*rr));
        if (!it_opt) continue;
        const std::vector<std::string>& it = *it_opt;
        if (it.size() < 10) throw IrError("signature element metadata incompleta");
        SigElem e;
        std::smatch nm;
        if (!std::regex_match(it[1], nm, re_name)) throw IrError("signature element name invalido: " + it[1]);
        e.name = nm[1].str();
        e.id = ParseInt(it[0]);
        e.comp = ParseInt(it[2]);
        e.kind = ParseInt(it[3]);
        auto sem_ref = MdRef(it[4]);
        if (sem_ref) {
            auto sem_items = Module::MdItems(m.md_at(*sem_ref));
            if (sem_items)
                for (const std::string& x : *sem_items) e.sem_idx.push_back(ParseInt(x));
        }
        e.interp = ParseInt(it[5]);
        e.rows = ParseInt(it[6]);
        e.cols = ParseInt(it[7]);
        e.start_row = ParseInt(it[8]);
        e.start_col = ParseInt(it[9]);
        elems.push_back(std::move(e));
    }
    return elems;
}

struct EntryInfo {
    long long eid = 0;
    std::vector<std::string> eitems;
    std::vector<std::string> sig;
};

EntryInfo EntryInfoOf(const Module& m) {
    auto ep_opt = m.named_md("dx.entryPoints");
    if (!ep_opt) throw IrError("dx.entryPoints metadata not found");
    auto ep = Module::MdItems("!{" + *ep_opt + "}");
    if (!ep || ep->empty()) throw IrError("dx.entryPoints invalido");
    auto eid = MdRef((*ep)[0]);
    if (!eid) throw IrError("dx.entryPoints entry reference invalido");
    auto items_opt = Module::MdItems(m.md_at(*eid));
    if (!items_opt) throw IrError("dx.entryPoints entry tuple invalido");
    std::vector<std::string> items = *items_opt;
    if (items.size() < 5) throw IrError("dx.entryPoints entry incompleto");
    std::vector<std::string> sig;
    auto sig_ref = MdRef(items[2]);
    if (sig_ref) {
        auto s = Module::MdItems(m.md_at(*sig_ref));
        if (s)
            sig = *s;
        else
            sig = std::vector<std::string>(3, "null");
    } else {
        sig = std::vector<std::string>(3, "null");
    }
    if (sig.size() < 3) sig.resize(3, "null");
    EntryInfo ei;
    ei.eid = *eid;
    ei.eitems = std::move(items);
    ei.sig = std::move(sig);
    return ei;
}

struct ShaderKind {
    std::string kind;
    long long major = 0;
    long long minor = 0;
};

ShaderKind ShaderKindOf(const Module& m) {
    auto sm_name = m.named_md("dx.shaderModel");
    if (!sm_name) throw IrError("dx.shaderModel metadata not found");
    auto sm_ref = MdRef(*sm_name);
    if (!sm_ref) throw IrError("dx.shaderModel reference invalido");
    const std::string& body = m.md_at(*sm_ref);
    static const std::regex re(R"re(!\{!"(\w+)", i32 (\d+), i32 (\d+)\})re");
    std::smatch match;
    if (!std::regex_search(body, match, re)) throw IrError("dx.shaderModel invalido: " + body);
    ShaderKind k;
    k.kind = match[1].str();
    k.major = std::stoll(match[2].str());
    k.minor = std::stoll(match[3].str());
    return k;
}

long long AttrGroup(Module& m, const std::string& want) {
    long long maxN = -1;
    for (const std::string& ln : m.lines) {
        if (!StartsWith(ln, "attributes #")) continue;
        const size_t digStart = 12;  // tras "attributes #"
        size_t digEnd = digStart;
        while (digEnd < ln.size() && std::isdigit(static_cast<unsigned char>(ln[digEnd]))) ++digEnd;
        if (digEnd == digStart) continue;
        long long n = 0;
        try {
            n = std::stoll(ln.substr(digStart, digEnd - digStart));
        } catch (...) {
            continue;
        }
        maxN = std::max(maxN, n);
        if (ln.compare(digEnd, 5, " = { ") == 0 && EndsWith(ln, " }")) {
            const size_t bodyStart = digEnd + 5;
            std::string body = ln.substr(bodyStart, ln.size() - bodyStart - 2);
            if (body == want) return n;
        }
    }
    long long n = maxN + 1;
    m.lines.push_back("attributes #" + std::to_string(n) + " = { " + want + " }");
    return n;
}

void EnsureType(Module& m, const std::string& name, const std::string& body) {
    const std::string prefix = name + " = type";
    for (const std::string& ln : m.lines)
        if (StartsWith(ln, prefix)) return;
    size_t best = 0;
    bool found = false;
    for (size_t k = 0; k < m.lines.size(); ++k) {
        const std::string& ln = m.lines[k];
        if (ln.empty() || ln[0] != '%') continue;
        size_t p = ln.find(" = type");
        if (p == std::string::npos) continue;
        best = k;
        found = true;
    }
    size_t ins = found ? best + 1 : (m.lines.size() > 2 ? 3 : m.lines.size());
    if (ins > m.lines.size()) ins = m.lines.size();
    m.lines.insert(m.lines.begin() + static_cast<std::ptrdiff_t>(ins), name + " = type " + body);
}

std::optional<std::string> CallNameAt(const std::string& ln) {
    // Busca el primer @<nombre>( y devuelve <nombre>.
    size_t p = ln.find('@');
    if (p == std::string::npos) return std::nullopt;
    size_t i = p + 1;
    while (i < ln.size()) {
        unsigned char c = static_cast<unsigned char>(ln[i]);
        if (std::isalnum(c) || c == '_' || c == '.' || c == '$')
            ++i;
        else
            break;
    }
    if (i == p + 1 || i >= ln.size() || ln[i] != '(') return std::nullopt;
    return ln.substr(p + 1, i - (p + 1));
}

std::vector<std::string> DropUnusedDecls(const std::vector<std::string>& lines) {
    std::unordered_set<std::string> used;
    for (const std::string& ln : lines) {
        if (StartsWith(ln, "declare")) continue;
        size_t pos = 0;
        while ((pos = ln.find('@', pos)) != std::string::npos) {
            auto nm = CallNameAt(ln.substr(pos));
            if (nm) used.insert(*nm);
            ++pos;
        }
    }
    std::vector<std::string> out;
    out.reserve(lines.size());
    for (const std::string& ln : lines) {
        if (!StartsWith(ln, "declare")) {
            out.push_back(ln);
            continue;
        }
        auto nm = CallNameAt(ln);
        if (!nm || used.count(*nm)) out.push_back(ln);
    }
    return out;
}

void EnsureDecl(Module& m, const std::string& name, const std::string& decl) {
    const std::string call = "@" + name + "(";
    for (const std::string& ln : m.lines)
        if (StartsWith(ln, "declare") && ln.find(call) != std::string::npos) return;
    m.lines.push_back(decl);
}

struct GroupOffsetResult {
    std::string lines;
    long long cbv_id = 0;
};

GroupOffsetResult AddGroupOffset(Module& m, std::vector<std::string>& res, bool legacy_handles) {
    EnsureType(m, "%dx.types.Handle", "{ i8* }");
    EnsureType(m, "%dx.types.CBufRet.i32", "{ i32, i32, i32, i32 }");
    EnsureType(m, "%struct.EmuGroupOffset", "{ <3 x i32> }");
    auto lst = ListOf(m, res[2]);
    const long long cbvId = static_cast<long long>(lst.size());
    long long nid = m.add_md("!{i32 " + std::to_string(lst.size()) +
                             ", %struct.EmuGroupOffset* undef, !\"\", i32 " + std::to_string(EMU_SPACE) +
                             ", i32 0, i32 1, i32 12, null}");
    lst.push_back("!" + std::to_string(nid));
    res[2] = "!" + std::to_string(m.add_md("!{" + Join(lst, ", ") + "}"));
    long long ro = AttrGroup(m, "nounwind readonly");
    EnsureDecl(m, "dx.op.cbufferLoadLegacy.i32",
               "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) #" +
                   std::to_string(ro));
    std::string out;
    if (legacy_handles) {
        // SM < 6.6: createHandle legacy (resourceClass=2 CBV, rangeId=id en
        // dx.resources.cbvs, index=register b0). Sin annotateHandle.
        EnsureDecl(m, "dx.op.createHandle",
                   "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #" + std::to_string(ro));
        out += "  %emu.cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " +
               std::to_string(cbvId) + ", i32 0, i1 false)\n";
    } else {
        out += "  %emu.hc = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind "
               "{ i32 0, i32 0, i32 " + std::to_string(EMU_SPACE) + ", i8 2 }, i32 0, i1 false)\n";
        out += "  %emu.cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %emu.hc, "
               "%dx.types.ResourceProperties { i32 13, i32 12 })\n";
    }
    out += "  %emu.o = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle "
           "%emu.cb, i32 0)\n";
    out += "  %emu.ox = extractvalue %dx.types.CBufRet.i32 %emu.o, 0\n";
    out += "  %emu.oy = extractvalue %dx.types.CBufRet.i32 %emu.o, 1\n";
    out += "  %emu.oz = extractvalue %dx.types.CBufRet.i32 %emu.o, 2";
    return {out, cbvId};
}

std::optional<std::string> LabelOf(const std::string& ln) {
    static const std::regex re1(R"(^; <label>:(\d+))");
    static const std::regex re2(R"(^([\w.$]+):)");
    std::smatch m;
    if (std::regex_search(ln, m, re1)) return "%" + m[1].str();
    if (std::regex_search(ln, m, re2)) return "%" + m[1].str();
    return std::nullopt;
}

bool CallPostDominates(const std::vector<std::string>& body, const std::regex& call_re) {
    std::string cur = "%0";
    std::map<std::string, std::vector<std::string>> succ;
    std::unordered_set<std::string> rets;
    succ[cur] = {};
    std::optional<std::string> call_block;
    int calls = 0;
    static const std::regex lbl_re(R"(label (%[\w.$]+))");
    for (const std::string& ln : body) {
        auto lbl = LabelOf(ln);
        if (lbl) {
            cur = *lbl;
            succ[cur] = {};
            continue;
        }
        if (std::regex_search(ln, call_re)) {
            ++calls;
            call_block = cur;
        }
        std::string s = Trim(ln);
        if (StartsWith(s, "br ") || StartsWith(s, "switch ") || StartsWith(s, "indirectbr ")) {
            std::vector<std::string> targets;
            for (std::sregex_iterator it(s.begin(), s.end(), lbl_re), end; it != end; ++it)
                targets.push_back((*it)[1].str());
            succ[cur] = std::move(targets);
        } else if (StartsWith(s, "ret") || StartsWith(s, "unreachable")) {
            rets.insert(cur);
        }
    }
    if (calls != 1 || !call_block) return false;
    std::unordered_set<std::string> seen{"%0"};
    std::vector<std::string> todo{"%0"};
    while (!todo.empty()) {
        std::string b = todo.back();
        todo.pop_back();
        if (b == *call_block) continue;
        if (rets.count(b)) return false;
        auto it = succ.find(b);
        if (it == succ.end()) continue;
        for (const std::string& n : it->second) {
            if (seen.insert(n).second) todo.push_back(n);
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Layout de vértice (plan_layout)
// ---------------------------------------------------------------------------
std::vector<const SigElem*> KeptOutputs(const std::vector<SigElem>& outputs,
                                        const std::vector<SigElem>* ps_inputs) {
    std::set<std::pair<std::string, long long>> wanted;
    if (ps_inputs) {
        for (const SigElem& e : *ps_inputs) {
            if (IsSystemGeneratedPsInput(e.name)) continue;
            long long si = e.sem_idx.empty() ? 0 : e.sem_idx[0];
            wanted.insert({Upper(e.name), si});
        }
    }
    std::vector<const SigElem*> kept;
    for (const SigElem& e : outputs) {
        std::string n = Upper(e.name);
        long long si = e.sem_idx.empty() ? 0 : e.sem_idx[0];
        if (n == "SV_POSITION" || n == "SV_CULLDISTANCE" || n == "SV_CLIPDISTANCE" || wanted.count({n, si}))
            kept.push_back(&e);
    }
    return kept;
}

long long RowBytes(const SigElem& e) {
    if (e.cols == 3 && e.rows > 1) return 16;
    return 4 * e.cols;
}

std::pair<std::map<long long, long long>, long long> PlanLayout(const std::vector<SigElem>& outputs,
                                                               const std::vector<SigElem>* ps_inputs) {
    auto kept = KeptOutputs(outputs, ps_inputs);
    std::map<long long, std::vector<const SigElem*>> by_size;
    for (auto* e : kept) by_size[RowBytes(*e)].push_back(e);
    std::vector<const SigElem*> order;
    std::vector<const SigElem*> empty;
    auto pick = [&](long long sz) -> std::vector<const SigElem*>& {
        auto it = by_size.find(sz);
        if (it == by_size.end()) return empty;
        return it->second;
    };
    for (auto* e : pick(16)) order.push_back(e);
    std::deque<const SigElem*> b4;
    for (auto* e : pick(4)) b4.push_back(e);
    for (auto* e : pick(12)) {
        order.push_back(e);
        if (!b4.empty()) {
            order.push_back(b4.front());
            b4.pop_front();
        } else {
            order.push_back(nullptr);  // 4 bytes padding
        }
    }
    for (auto* e : pick(8)) order.push_back(e);
    while (!b4.empty()) {
        order.push_back(b4.front());
        b4.pop_front();
    }
    std::map<long long, long long> layout;
    long long off = 0;
    for (const SigElem* e : order) {
        if (!e) {
            off += 4;
            continue;
        }
        layout[e->id] = off;
        off += e->rows * RowBytes(*e);
    }
    long long s8 = (off + 7) & ~7LL;
    long long s16 = (off + 15) & ~15LL;
    long long stride = std::max((s16 - off <= 4) ? s16 : s8, 4LL);
    return {layout, stride};
}

}  // namespace

bool IsCompressibleAttr(const SigElem& e) {
    return !StartsWith(Upper(e.name), "SV_") && e.comp == 9 && e.interp != 1 && e.rows == 1;
}

namespace {

std::vector<const SigElem*> PackedLayoutOrder(const std::vector<SigElem>& outputs,
                                              const std::vector<SigElem>* ps_inputs) {
    auto kept = KeptOutputs(outputs, ps_inputs);
    std::map<long long, std::vector<const SigElem*>> by_size;
    for (const SigElem* e : kept) by_size[RowBytes(*e)].push_back(e);
    std::vector<const SigElem*> order;
    std::vector<const SigElem*> empty;
    auto pick = [&](long long sz) -> std::vector<const SigElem*>& {
        auto it = by_size.find(sz);
        if (it == by_size.end()) return empty;
        return it->second;
    };
    for (const SigElem* e : pick(16)) order.push_back(e);
    std::deque<const SigElem*> b4;
    for (const SigElem* e : pick(4)) b4.push_back(e);
    for (const SigElem* e : pick(12)) {
        order.push_back(e);
        if (!b4.empty()) {
            order.push_back(b4.front());
            b4.pop_front();
        }
    }
    for (const SigElem* e : pick(8)) order.push_back(e);
    while (!b4.empty()) {
        order.push_back(b4.front());
        b4.pop_front();
    }
    for (size_t i = 0; i < order.size(); ++i) {
        if (Upper(order[i]->name) == "SV_POSITION") {
            const SigElem* posElem = order[i];
            order.erase(order.begin() + static_cast<std::ptrdiff_t>(i));
            order.insert(order.begin(), posElem);
            break;
        }
    }
    return order;
}

}  // namespace

std::pair<std::map<long long, long long>, long long> PlanLayoutPacked(
    const std::vector<SigElem>& outputs, const std::vector<SigElem>* ps_inputs) {
    auto order = PackedLayoutOrder(outputs, ps_inputs);
    std::map<long long, long long> layout;
    long long off = 0;
    for (const SigElem* e : order) {
        if (IsCompressibleAttr(*e)) {
            off = (off + 1) & ~1LL;
            layout[e->id] = off;
            off += e->cols * 2;
        } else {
            off = (off + 3) & ~3LL;
            layout[e->id] = off;
            off += e->rows * RowBytes(*e);
        }
    }
    long long stride = std::max((off + 3) & ~3LL, 4LL);
    return {layout, stride};
}

namespace {

long long Alignment(long long off, long long stride) {
    long long a = 16;
    while (a > 4 && (off % a != 0 || stride % a != 0)) a /= 2;
    return a;
}

std::string HlslType(long long comp, long long cols) {
    std::string base;
    switch (comp) {
        case 4: base = "int"; break;
        case 5: base = "uint"; break;
        case 8: base = "min16float"; break;
        case 9: base = "float"; break;
        case 2: base = "min16int"; break;
        case 3: base = "min16uint"; break;
        case 1: base = "bool"; break;
        default: throw IrError("unsupported component type " + std::to_string(comp));
    }
    if (cols == 1) return base;
    return base + std::to_string(cols);
}

std::string InterpName(long long interp) {
    switch (interp) {
        case 1: return "nointerpolation";
        case 3: return "centroid";
        case 4: return "noperspective";
        case 5: return "noperspective centroid";
        case 6: return "sample";
        case 7: return "noperspective sample";
        default: return "";
    }
}

std::string CompTypeName(long long comp) {
    switch (comp) {
        case 4: return "int";
        case 5: return "uint";
        case 8: return "min16float";
        case 9: return "float";
        case 2: return "min16int";
        case 3: return "min16uint";
        case 1: return "bool";
        default: throw IrError("unsupported component type " + std::to_string(comp));
    }
}

// ---------------------------------------------------------------------------
// lower_native16
// ---------------------------------------------------------------------------
const char* const kLower16Loads[10] = {"bufferLoad", "textureLoad", "sample", "sampleLevel", "sampleGrad",
                                       "sampleBias", "sampleCmp", "sampleCmpLevelZero", "textureGather",
                                       "textureGatherCmp"};

bool IsLower16Load(const std::string& op) {
    for (const char* s : kLower16Loads)
        if (op == s) return true;
    return false;
}

// ---------------------------------------------------------------------------
// NaN/Inf helpers
// ---------------------------------------------------------------------------
std::string EmitNonFiniteCheck(std::vector<std::string>& out, const std::string& tmpPrefix, int& counter,
                               const std::string& val) {
    auto tmp = [&]() { return "%emu." + tmpPrefix + std::to_string(++counter); };
    std::string b = tmp();
    out.push_back("  " + b + " = bitcast float " + val + " to i32");
    std::string a = tmp();
    out.push_back("  " + a + " = and i32 " + b + ", 2139095040");
    std::string c = tmp();
    out.push_back("  " + c + " = icmp eq i32 " + a + ", 2139095040");
    return c;
}

std::string EmitSanitizeSingle(std::vector<std::string>& out, const std::string& tmpPrefix, int& counter,
                               const std::string& val) {
    std::string cond = EmitNonFiniteCheck(out, tmpPrefix, counter, val);
    auto tmp = [&]() { return "%emu." + tmpPrefix + std::to_string(++counter); };
    std::string s = tmp();
    out.push_back("  " + s + " = select i1 " + cond + ", float 0.000000e+00, float " + val);
    return s;
}

struct PendingVsStore {
    std::string ty;
    long long sid = 0;
    std::string row;
    long long col = 0;
    std::string vty;
    std::string val;
};

bool ShaderLowPrecisionFlagSet(const std::string& ll) {
    try {
        Module m(ll);
        EntryInfo ei = EntryInfoOf(m);
        auto pr = MdRef(ei.eitems[4]);
        if (!pr) return false;
        auto props = Module::MdItems(m.md_at(*pr));
        if (!props) return false;
        for (size_t k = 0; k + 1 < props->size(); k += 2) {
            if (ParseInt((*props)[k]) == 0) return (ParseInt((*props)[k + 1]) & 0x20LL) != 0;
        }
    } catch (...) {
    }
    return false;
}

void CollectMetadataRefs(const std::string& text, std::set<long long>& out) {
    bool inString = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '"') {
            inString = !inString;
            continue;
        }
        if (inString) continue;
        if (c == '!' && i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1]))) {
            size_t j = i + 1;
            long long v = 0;
            while (j < text.size() && std::isdigit(static_cast<unsigned char>(text[j]))) {
                v = v * 10 + (text[j] - '0');
                ++j;
            }
            out.insert(v);
            i = j - 1;
        }
    }
}

bool ParseMdDefLine(const std::string& line, long long& id, std::string& body) {
    if (line.size() < 5 || line[0] != '!') return false;
    size_t i = 1;
    if (!std::isdigit(static_cast<unsigned char>(line[i]))) return false;
    id = 0;
    while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) {
        id = id * 10 + (line[i] - '0');
        ++i;
    }
    if (line.compare(i, 3, " = ") != 0) return false;
    body = line.substr(i + 3);
    return true;
}

// Elimina la instrumentacion/metadatos de debug (-Zi/-Qembed_debug) antes de
// parsear o reescribir LLVM text (ConvertMs/ConvertMsToVs/LowerNative16/
// VsModeBlocker/CountsCanExceedPrims/CheckLinkage). Quita:
//   - calls/declaraciones @llvm.dbg.*
//   - sufijos ", !dbg !N" y " !dbg !N" de instrucciones/defines
//   - definiciones de nodos debug (!N = !DI*/!GenericDebugNode*) y todo su
//     grafo de metadatos referenciado, mas los named metadata !llvm.dbg.*.
// Preserva la metadata DXIL (dx.*, shaderModel, resources, signatures...).
std::string StripDebugInfo(const std::string& ll) {
    std::vector<std::string> lines;
    {
        size_t pos = 0;
        while (true) {
            size_t nl = ll.find('\n', pos);
            if (nl == std::string::npos) {
                lines.push_back(ll.substr(pos));
                break;
            }
            lines.push_back(ll.substr(pos, nl - pos));
            pos = nl + 1;
        }
    }
    std::map<long long, std::string> defs;
    for (const std::string& ln : lines) {
        long long id = 0;
        std::string body;
        if (ParseMdDefLine(ln, id, body)) defs[id] = body;
    }
    std::set<long long> debugIds;
    std::vector<long long> work;
    static const std::regex re_di(R"(!DI[A-Za-z]|!GenericDebugNode\()");
    static const std::regex re_dbg_ref(R"(!dbg\s*!(\d+))");
    for (const std::string& ln : lines) {
        if (ln.empty()) continue;
        if (ln[0] == '!') {
            long long id = 0;
            std::string body;
            if (ParseMdDefLine(ln, id, body)) {
                if (std::regex_search(body, re_di) && debugIds.insert(id).second) work.push_back(id);
            } else if (StartsWith(ln, "!llvm.dbg.")) {
                std::set<long long> refs;
                CollectMetadataRefs(ln, refs);
                for (long long r : refs)
                    if (debugIds.insert(r).second) work.push_back(r);
            }
            continue;
        }
        const std::string trimmed = Trim(ln);
        if (StartsWith(trimmed, ";")) continue;
        if (ln.find("@llvm.dbg.") != std::string::npos) {
            // Intrinseco de debug: sus operandos metadata tambien son debug.
            std::set<long long> refs;
            CollectMetadataRefs(ln, refs);
            for (long long r : refs)
                if (debugIds.insert(r).second) work.push_back(r);
            continue;
        }
        for (std::sregex_iterator it(ln.begin(), ln.end(), re_dbg_ref), end; it != end; ++it) {
            long long id = std::stoll((*it)[1].str());
            if (debugIds.insert(id).second) work.push_back(id);
        }
    }
    while (!work.empty()) {
        long long id = work.back();
        work.pop_back();
        auto it = defs.find(id);
        if (it == defs.end()) continue;
        std::set<long long> refs;
        CollectMetadataRefs(it->second, refs);
        for (long long r : refs)
            if (debugIds.insert(r).second) work.push_back(r);
    }
    // Metadatos que siguen siendo referenciados por DXIL/no-debug (p.ej.
    // !dx.source.defines puede apuntar a un nodo !{} que tambien cuelga de
    // DICompileUnit): proteger todo su cierre para no dejar referencias rotas.
    static const std::regex re_comma_dbg(R"(,\s*!dbg\s*!\d+)");
    static const std::regex re_space_dbg(R"(\s*!dbg\s*!\d+)");
    std::set<long long> protectedIds;
    std::vector<long long> keepWork;
    auto addKeepText = [&](const std::string& s) {
        std::set<long long> refs;
        CollectMetadataRefs(s, refs);
        for (long long r : refs)
            if (protectedIds.insert(r).second) keepWork.push_back(r);
    };
    for (const std::string& ln : lines) {
        if (ln.empty()) continue;
        if (ln[0] == '!') {
            if (StartsWith(ln, "!llvm.dbg.")) continue;
            long long id = 0;
            std::string body;
            if (ParseMdDefLine(ln, id, body)) {
                if (!debugIds.count(id)) addKeepText(ln);
            } else {
                addKeepText(ln);
            }
            continue;
        }
        const std::string trimmed = Trim(ln);
        if (StartsWith(trimmed, ";")) continue;
        if (ln.find("@llvm.dbg.") != std::string::npos) continue;
        std::string l = std::regex_replace(ln, re_comma_dbg, "");
        l = std::regex_replace(l, re_space_dbg, "");
        addKeepText(l);
    }
    while (!keepWork.empty()) {
        long long id = keepWork.back();
        keepWork.pop_back();
        auto it = defs.find(id);
        if (it == defs.end()) continue;
        std::set<long long> refs;
        CollectMetadataRefs(it->second, refs);
        for (long long r : refs)
            if (protectedIds.insert(r).second) keepWork.push_back(r);
    }
    std::vector<std::string> out;
    out.reserve(lines.size());
    for (const std::string& ln : lines) {
        if (!ln.empty() && ln[0] == '!') {
            if (StartsWith(ln, "!llvm.dbg.")) continue;
            long long id = 0;
            std::string body;
            if (ParseMdDefLine(ln, id, body) && debugIds.count(id) && !protectedIds.count(id)) continue;
            out.push_back(ln);
            continue;
        }
        const std::string trimmed = Trim(ln);
        if (!StartsWith(trimmed, ";") && ln.find("@llvm.dbg.") != std::string::npos) continue;
        std::string l = std::regex_replace(ln, re_comma_dbg, "");
        l = std::regex_replace(l, re_space_dbg, "");
        out.push_back(std::move(l));
    }
    return Join(out, "\n");
}

// Deteccion token-aware de tipos LLVM reales half/i16 en una linea: ignora
// comentarios, literales "..." e identificadores SSA/named/metadata como
// %.i16, %i16, @half, !DBG... Usada tanto por HasNative16Types como por el
// chequeo final de leftovers de LowerNative16.
bool LineHasRealNative16Type(const std::string& line) {
    auto isIdentPrev = [](char c) {
        unsigned char u = static_cast<unsigned char>(c);
        return std::isalnum(u) || c == '_' || c == '.' || c == '%' || c == '@' || c == '!' || c == '$' ||
               c == '#' || c == '-';
    };
    auto isIdentNext = [](char c) {
        unsigned char u = static_cast<unsigned char>(c);
        return std::isalnum(u) || c == '_' || c == '.';
    };
    auto hasToken = [&](const std::string& s, const char* tok, size_t len) {
        size_t p = 0;
        while ((p = s.find(tok, p)) != std::string::npos) {
            bool prevOk = (p == 0) || !isIdentPrev(s[p - 1]);
            bool nextOk = (p + len >= s.size()) || !isIdentNext(s[p + len]);
            if (prevOk && nextOk) return true;
            p += len;
        }
        return false;
    };
    std::string t = Trim(line);
    if (t.empty() || t[0] == ';' || t[0] == '!') return false;
    if (StartsWith(t, "target datalayout")) return false;
    if (line.find("@llvm.dbg.") != std::string::npos) return false;
    // Quitar comentarios ';' fuera de comillas y blanquear literales "..." 
    std::string cleaned;
    cleaned.reserve(line.size());
    bool inStr = false;
    for (char c : line) {
        if (c == '"') {
            inStr = !inStr;
            cleaned.push_back(' ');
            continue;
        }
        if (!inStr && c == ';') break;
        if (inStr) {
            cleaned.push_back(' ');
            continue;
        }
        cleaned.push_back(c);
    }
    return hasToken(cleaned, "half", 4) || hasToken(cleaned, "i16", 3);
}

}  // namespace

// ---------------------------------------------------------------------------
// API pública interna
// ---------------------------------------------------------------------------
bool HasNative16Types(const std::string& ll) {
    size_t pos = 0;
    while (pos <= ll.size()) {
        size_t nl = ll.find('\n', pos);
        std::string line = ll.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? ll.size() + 1 : nl + 1;
        if (LineHasRealNative16Type(line)) return true;
    }
    return false;
}

std::string LowerNative16(const std::string& ll_raw) {
    const std::string ll = StripDebugInfo(ll_raw);
    if (!HasNative16Types(ll) && !ShaderLowPrecisionFlagSet(ll)) return ll;
    Module m(ll);
    EntryInfo ei = EntryInfoOf(m);
    std::set<std::string> loadOps;
    for (const char* s : kLower16Loads) loadOps.insert(s);
    static const std::regex re_decl_f16(R"(^declare .*@dx\.op\.\w+\.f16\()");
    static const std::regex re_fpext(R"(^(\s*%[\w.]+) = fpext half (%[\w.]+) to float(.*)$)");
    static const std::regex re_load_f16(R"(@dx\.op\.(bufferLoad|textureLoad|sample|sampleLevel|sampleGrad|sampleBias|sampleCmp|sampleCmpLevelZero|textureGather|textureGatherCmp)\.f16\()");
    static const std::regex re_props(R"(%dx\.types\.ResourceProperties \{ i32 (\d+), i32 (\d+) \})");
    static const std::regex re_class(R"(^(%"?class\.[^=]+ = type )(.*)$)");
    static const std::regex re_half(R"(\bhalf\b)");
    std::vector<std::string> lines;
    lines.reserve(m.lines.size());
    for (const std::string& ln : m.lines) {
        if (StartsWith(ln, "%dx.types.ResRet.f16 = type") || std::regex_search(ln, re_decl_f16)) continue;
        std::string l = ln;
        std::smatch fm;
        if (std::regex_match(ln, fm, re_fpext)) {
            l = fm[1].str() + " = fmul float " + fm[2].str() + ", 1.000000e+00" + fm[3].str();
        } else {
            l = std::regex_replace(l, re_load_f16, "@dx.op.$1.f32(");
            l = ReplaceAll(l, "%dx.types.ResRet.f16", "%dx.types.ResRet.f32");
            {
                std::string replaced;
                size_t pos = 0;
                for (std::sregex_iterator it(l.begin(), l.end(), re_props), end; it != end; ++it) {
                    const std::smatch& mm = *it;
                    replaced += l.substr(pos, static_cast<size_t>(mm.position()) - pos);
                    long long w = 0;
                    try {
                        w = std::stoll(mm[2].str());
                    } catch (...) {
                    }
                    replaced += "%dx.types.ResourceProperties { i32 " + mm[1].str() + ", i32 " +
                                std::to_string((w & 0xff) == 8 ? w + 1 : w) + " }";
                    pos = static_cast<size_t>(mm.position() + mm.length());
                }
                replaced += l.substr(pos);
                l = replaced;
            }
            std::smatch cm;
            if (std::regex_match(l, cm, re_class)) {
                l = cm[1].str() + std::regex_replace(cm[2].str(), re_half, "float");
            }
        }
        lines.push_back(std::move(l));
    }
    m.lines = std::move(lines);
    // Reconstruir md desde lines.
    m.md.clear();
    for (const std::string& ln : m.lines) {
        if (ln.size() > 3 && ln[0] == '!') {
            size_t i = 1;
            while (i < ln.size() && std::isdigit(static_cast<unsigned char>(ln[i]))) ++i;
            if (i > 1 && ln.compare(i, 3, " = ") == 0) {
                try {
                    m.md[std::stoll(ln.substr(1, i - 1))] = ln.substr(i + 3);
                } catch (...) {
                }
            }
        }
    }
    // Resource metadata: {0, 8 (F16)} -> {0, 9 (F32)}.
    std::vector<std::pair<long long, std::string>> order(m.md.begin(), m.md.end());
    static const std::regex re_res(R"(^!\{i32 \d+, .*, !(\d+)\}$)");
    for (const auto& [id, body] : order) {
        std::smatch mm;
        if (!std::regex_match(body, mm, re_res)) continue;
        long long tag = 0;
        try {
            tag = std::stoll(mm[1].str());
        } catch (...) {
            continue;
        }
        auto tagIt = m.md.find(tag);
        if (body.find("undef") != std::string::npos && tagIt != m.md.end() && tagIt->second == "!{i32 0, i32 8}") {
            long long newId = m.add_md("!{i32 0, i32 9}");
            size_t bang = body.rfind('!');
            if (bang == std::string::npos) continue;
            m.set_md(id, body.substr(0, bang) + "!" + std::to_string(newId) + "}");
        }
    }
    // Shader flags: limpiar 0x20 (native low precision). Un PS sin tag list
    // (eitems[4] == "null") no tiene flags que limpiar.
    if (auto props_ref_opt = MdRef(ei.eitems[4])) {
        auto props_opt = Module::MdItems(m.md_at(*props_ref_opt));
        if (props_opt) {
            auto props = *props_opt;
            for (size_t k = 0; k + 1 < props.size(); k += 2) {
                if (ParseInt(props[k]) == 0) {
                    long long f = ParseInt(props[k + 1]) & ~0x20LL;
                    props[k + 1] = "i64 " + std::to_string(f);
                }
            }
            m.set_md(*props_ref_opt, "!{" + Join(props, ", ") + "}");
        }
    }
    EnsureType(m, "%dx.types.ResRet.f32", "{ float, float, float, float, i32 }");
    std::string text = m.text();
    // Declarar variantes .f32 de loads tipados usados.
    {
        std::set<std::string> ops;
        static const std::regex re_f32(R"(@dx\.op\.(\w+)\.f32\()");
        for (std::sregex_iterator it(text.begin(), text.end(), re_f32), end; it != end; ++it)
            ops.insert((*it)[1].str());
        for (const std::string& op : ops) {
            std::string declNeedle = "@dx.op." + op + ".f32(";
            bool declared = false;
            {
                size_t p = 0;
                while ((p = text.find("declare", p)) != std::string::npos) {
                    size_t nl = text.find('\n', p);
                    std::string line = text.substr(p, nl == std::string::npos ? std::string::npos : nl - p);
                    if (line.find(declNeedle) != std::string::npos) {
                        declared = true;
                        break;
                    }
                    if (nl == std::string::npos) break;
                    p = nl + 1;
                }
            }
            if (!IsLower16Load(op) || declared) continue;
            std::regex call_re("call %dx\\.types\\.ResRet\\.f32 @dx\\.op\\." + op + "\\.f32\\(([^)]*)\\)");
            std::smatch cm;
            if (!std::regex_search(text, cm, call_re)) continue;
            std::string argsRaw = cm[1].str();
            std::vector<std::string> argsParts;
            {
                size_t start = 0;
                while (start <= argsRaw.size()) {
                    size_t comma = argsRaw.find(',', start);
                    std::string part = Trim(argsRaw.substr(start, comma == std::string::npos
                                                                       ? std::string::npos
                                                                       : comma - start));
                    size_t sp = part.rfind(' ');
                    if (sp != std::string::npos) part = part.substr(0, sp);
                    argsParts.push_back(part);
                    if (comma == std::string::npos) break;
                    start = comma + 1;
                }
            }
            long long ro = AttrGroup(m, "nounwind readonly");
            m.lines.push_back("declare %dx.types.ResRet.f32 @dx.op." + op + ".f32(" + Join(argsParts, ", ") +
                              ") #" + std::to_string(ro));
            text = m.text();
        }
    }
    // Comprobar que no quedan half/i16 en el cuerpo del entry.
    {
        size_t p = text.find("define void @");
        while (p != std::string::npos) {
            size_t lineEnd = text.find('\n', p);
            std::string defLine = text.substr(p, lineEnd == std::string::npos ? std::string::npos : lineEnd - p);
            if (EndsWith(defLine, "() {") || defLine.find("() {") != std::string::npos) {
                size_t bodyStart = lineEnd == std::string::npos ? text.size() : lineEnd + 1;
                size_t endPos = text.find("\n}", bodyStart);
                std::string body = (endPos == std::string::npos) ? text.substr(bodyStart)
                                                                 : text.substr(bodyStart, endPos - bodyStart);
                size_t bpos = 0;
                while (bpos <= body.size()) {
                    size_t nl = body.find('\n', bpos);
                    std::string line = body.substr(bpos, nl == std::string::npos ? std::string::npos : nl - bpos);
                    // Token-aware: no confundir SSA/named %.i16 o %i16 con tipos reales.
                    if (LineHasRealNative16Type(line)) {
                        std::string t = Trim(line);
                        if (t.size() > 160) t.resize(160);
                        throw IrError("native 16-bit ops other than typed loads: " + t);
                    }
                    if (nl == std::string::npos) break;
                    bpos = nl + 1;
                }
                break;
            }
            p = text.find("define void @", p + 1);
        }
    }
    return text;
}

MsInfo ParseMsInfo(const std::string& ms_ll_raw) {
    const std::string ms_ll = StripDebugInfo(ms_ll_raw);
    Module m(ms_ll);
    ShaderKind k = ShaderKindOf(m);
    EntryInfo ei = EntryInfoOf(m);
    auto propsRef = MdRef(ei.eitems[4]);
    if (!propsRef) throw IrError("no shader flags");
    auto props_opt = Module::MdItems(m.md_at(*propsRef));
    if (!props_opt) throw IrError("no shader flags");
    const auto& props = *props_opt;
    std::optional<std::vector<std::string>> ms_state;
    long long flags = 0;
    for (size_t i = 0; i + 1 < props.size(); i += 2) {
        long long t = ParseInt(props[i]);
        if (t == 9) {
            auto r = MdRef(props[i + 1]);
            if (!r) throw IrError("mesh state reference invalido");
            auto st = Module::MdItems(m.md_at(*r));
            if (!st) throw IrError("mesh state tuple invalido");
            ms_state = *st;
        } else if (t == 0) {
            flags = ParseInt(props[i + 1]);
        }
    }
    if (!ms_state) throw IrError("no mesh shader state");
    if (ms_state->size() < 4) throw IrError("mesh shader state incompleto");
    auto dimsRef = MdRef((*ms_state)[0]);
    if (!dimsRef) throw IrError("numthreads reference invalido");
    auto dimsOpt = Module::MdItems(m.md_at(*dimsRef));
    if (!dimsOpt) throw IrError("numthreads tuple invalido");
    MsInfo info;
    info.kind = k.kind;
    info.sm_major = k.major;
    info.sm_minor = k.minor;
    std::vector<long long> dims;
    for (const std::string& x : *dimsOpt) dims.push_back(ParseInt(x));
    while (dims.size() < 3) dims.push_back(1);
    info.ntx = dims[0];
    info.nty = dims[1];
    info.ntz = dims[2];
    info.max_verts = ParseInt((*ms_state)[1]);
    info.max_prims = ParseInt((*ms_state)[2]);
    info.topology_raw = ParseInt((*ms_state)[3]);
    info.triangle = (info.topology_raw == 2);
    info.is_line = (info.topology_raw == 1);
    if (ms_state->size() >= 5) {
        const long long pb = ParseInt((*ms_state)[4]);
        if (pb > 0 && pb <= AS_MAX_PAYLOAD_BYTES) info.payload_bytes = static_cast<uint32_t>(pb);
    }
    info.shader_flags = flags;
    info.has_native16_types = HasNative16Types(ms_ll);
    return info;
}

AsInfo ParseAsInfo(const std::string& as_ll_raw) {
    const std::string as_ll = StripDebugInfo(as_ll_raw);
    Module m(as_ll);
    ShaderKind k = ShaderKindOf(m);
    EntryInfo ei = EntryInfoOf(m);
    auto propsRef = MdRef(ei.eitems[4]);
    if (!propsRef) throw IrError("AS: no shader flags");
    auto props_opt = Module::MdItems(m.md_at(*propsRef));
    if (!props_opt) throw IrError("AS: no shader flags");
    const auto& props = *props_opt;
    std::optional<std::vector<std::string>> as_state;
    long long flags = 0;
    for (size_t i = 0; i + 1 < props.size(); i += 2) {
        long long t = ParseInt(props[i]);
        if (t == 10) {
            auto r = MdRef(props[i + 1]);
            if (!r) throw IrError("AS: amplification state reference invalido");
            auto st = Module::MdItems(m.md_at(*r));
            if (!st) throw IrError("AS: amplification state tuple invalido");
            as_state = *st;
        } else if (t == 0) {
            flags = ParseInt(props[i + 1]);
        }
    }
    if (!as_state || as_state->size() < 2) throw IrError("AS: amplification shader state incompleto");
    auto dimsRef = MdRef((*as_state)[0]);
    if (!dimsRef) throw IrError("AS: numthreads reference invalido");
    auto dimsOpt = Module::MdItems(m.md_at(*dimsRef));
    if (!dimsOpt) throw IrError("AS: numthreads tuple invalido");
    std::vector<long long> dims;
    for (const std::string& x : *dimsOpt) dims.push_back(ParseInt(x));
    while (dims.size() < 3) dims.push_back(1);
    const long long pb = ParseInt((*as_state)[1]);
    if (pb < 0 || pb > AS_MAX_PAYLOAD_BYTES) throw IrError("AS: payload_bytes out of range");
    AsInfo info;
    info.kind = k.kind;
    info.sm_major = k.major;
    info.sm_minor = k.minor;
    info.ntx = dims[0];
    info.nty = dims[1];
    info.ntz = dims[2];
    info.payload_bytes = static_cast<uint32_t>(pb);
    info.shader_flags = flags;
    info.has_native16_types = HasNative16Types(as_ll);
    return info;
}

namespace {

struct PayloadField {
    std::vector<int> gepPath;  // indices after the leading i32 0
    std::string scalarTy;      // "i32" or "float"
    int arrayLen = 0;          // 0 = single scalar, >0 = [arrayLen x scalarTy]
    int dwordOffset = 0;       // offset in dwords from start of payload struct
};

std::string LookupStructDef(const std::vector<std::string>& lines, const std::string& structTy) {
    const std::string needle = structTy + " = type {";
    for (const std::string& ln : lines) {
        const std::string t = Trim(ln);
        if (t.rfind(needle, 0) == 0) {
            const size_t open = t.find('{');
            const size_t close = t.rfind('}');
            if (open != std::string::npos && close != std::string::npos && close > open) {
                return Trim(t.substr(open + 1, close - open - 1));
            }
        }
    }
    return {};
}

std::vector<std::string> SplitStructMembers(const std::string& body) {
    std::vector<std::string> parts;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (c == '{' || c == '[' || c == '<') ++depth;
        else if (c == '}' || c == ']' || c == '>') --depth;
        else if (c == ',' && depth == 0) {
            const std::string p = Trim(body.substr(start, i - start));
            if (!p.empty()) parts.push_back(p);
            start = i + 1;
        }
    }
    const std::string last = Trim(body.substr(start));
    if (!last.empty()) parts.push_back(last);
    return parts;
}

void CollectPayloadFields(const std::vector<std::string>& lines, const std::string& tyRaw,
                          std::vector<int>& path, int& dwordCursor, std::vector<PayloadField>& out,
                          int depth = 0) {
    if (depth > 8) throw IrError("Payload struct nesting too deep: " + tyRaw);
    const std::string ty = Trim(tyRaw);
    if (ty == "i32" || ty == "float") {
        PayloadField f;
        f.gepPath = path;
        f.scalarTy = ty;
        f.arrayLen = 0;
        f.dwordOffset = dwordCursor++;
        out.push_back(std::move(f));
        return;
    }
    static const std::regex re_arr(R"(^\[\s*(\d+)\s*x\s*(.+)\s*\]$)");
    std::smatch am;
    if (std::regex_match(ty, am, re_arr)) {
        const int count = std::stoi(am[1].str());
        const std::string inner = Trim(am[2].str());
        if (inner == "i32" || inner == "float") {
            PayloadField f;
            f.gepPath = path;
            f.scalarTy = inner;
            f.arrayLen = count;
            f.dwordOffset = dwordCursor;
            dwordCursor += count;
            out.push_back(std::move(f));
            return;
        }
        for (int i = 0; i < count; ++i) {
            path.push_back(i);
            CollectPayloadFields(lines, inner, path, dwordCursor, out, depth + 1);
            path.pop_back();
        }
        return;
    }
    if (!ty.empty() && ty[0] == '%') {
        const std::string body = LookupStructDef(lines, ty);
        if (body.empty()) throw IrError("Payload struct definition not found: " + ty);
        const auto members = SplitStructMembers(body);
        for (size_t i = 0; i < members.size(); ++i) {
            path.push_back(static_cast<int>(i));
            CollectPayloadFields(lines, members[i], path, dwordCursor, out, depth + 1);
            path.pop_back();
        }
        return;
    }
    throw IrError("Unsupported payload field type: " + ty);
}

std::string FormatGepIndices(const std::vector<int>& path, const std::string& extraIdx) {
    std::string s = "i32 0";
    for (int idx : path) s += ", i32 " + std::to_string(idx);
    if (!extraIdx.empty()) s += ", i32 " + extraIdx;
    return s;
}

}  // namespace

AsConvertResult ConvertAs(const std::string& as_ll_raw, long long max_ms_groups) {
    const std::string as_ll = StripDebugInfo(as_ll_raw);
    Module m(as_ll);
    ShaderKind sk = ShaderKindOf(m);
    if (sk.kind != "as") throw IrError("not an amplification shader (" + sk.kind + ")");
    if (sk.major < 6 || (sk.major == 6 && sk.minor < 5))
        throw IrError("amplification shaders below SM 6.5 not supported");
    const bool legacyHandles = (sk.major < 6) || (sk.major == 6 && sk.minor < 6);

    EntryInfo ei = EntryInfoOf(m);
    auto propsRef = MdRef(ei.eitems[4]);
    if (!propsRef) throw IrError("AS: no shader flags");
    auto props_opt = Module::MdItems(m.md_at(*propsRef));
    if (!props_opt) throw IrError("AS: no shader flags");
    const auto& props = *props_opt;
    std::optional<std::vector<std::string>> as_state;
    long long flags = 0;
    std::vector<std::string> other_props;
    for (size_t i = 0; i + 1 < props.size(); i += 2) {
        long long t = ParseInt(props[i]);
        if (t == 10) {
            auto r = MdRef(props[i + 1]);
            if (!r) throw IrError("AS: amplification state reference invalido");
            auto st = Module::MdItems(m.md_at(*r));
            if (!st) throw IrError("AS: amplification state tuple invalido");
            as_state = *st;
        } else if (t == 0) {
            flags = ParseInt(props[i + 1]);
        } else {
            other_props.push_back(props[i]);
            other_props.push_back(props[i + 1]);
        }
    }
    if (!as_state || as_state->size() < 2) throw IrError("AS: amplification shader state incompleto");
    const long long payload_bytes = ParseInt((*as_state)[1]);
    if (payload_bytes < 0 || payload_bytes > AS_MAX_PAYLOAD_BYTES)
        throw IrError("AS: payload_bytes out of range");
    const long long payload_dwords = (payload_bytes + 3) / 4;
    const long long payload_stride = (payload_bytes > 0) ? ((payload_bytes + 15) & ~15LL) : 16LL;
    const long long max_payload_slots = AS_PAYLOAD_POOL_BYTES / payload_stride;
    long long capped_ms_groups = max_ms_groups;
    if (capped_ms_groups <= 0 || capped_ms_groups > 65535LL) capped_ms_groups = 65535LL;
    if (capped_ms_groups > AS_MAX_WORKLIST_ENTRIES) capped_ms_groups = AS_MAX_WORKLIST_ENTRIES;

    auto dimsRef = MdRef((*as_state)[0]);
    if (!dimsRef) throw IrError("AS: numthreads reference invalido");
    auto tdims_opt = Module::MdItems(m.md_at(*dimsRef));
    if (!tdims_opt) throw IrError("AS: numthreads tuple invalido");
    std::vector<long long> tdims;
    for (const std::string& x : *tdims_opt) tdims.push_back(ParseInt(x));
    while (tdims.size() < 3) tdims.push_back(1);
    const long long nthreads = tdims[0] * tdims[1] * tdims[2];
    if (nthreads <= 0) throw IrError("AS: invalid numthreads");

    auto sm_name = m.named_md("dx.shaderModel");
    if (!sm_name) throw IrError("AS: dx.shaderModel metadata not found");
    auto sm_id = MdRef(*sm_name);
    if (!sm_id) throw IrError("AS: dx.shaderModel reference invalido");
    m.set_md(*sm_id, "!{!\"cs\", i32 " + std::to_string(sk.major) + ", i32 " + std::to_string(sk.minor) + "}");

    const long long out_flags = flags | 0x10LL;
    std::vector<std::string> new_props;
    new_props.push_back("i32 0");
    new_props.push_back("i64 " + std::to_string(out_flags));
    new_props.push_back("i32 4");
    new_props.push_back((*as_state)[0]);
    for (const std::string& p : other_props) new_props.push_back(p);
    const long long props_id = m.add_md("!{" + Join(new_props, ", ") + "}");

    EnsureType(m, "%struct.RWByteAddressBuffer", "{ i32 }");
    EnsureType(m, "%struct.ByteAddressBuffer", "{ i32 }");
    EnsureType(m, "%dx.types.Handle", "{ i8* }");
    EnsureType(m, "%dx.types.ResBind", "{ i32, i32, i32, i8 }");
    EnsureType(m, "%dx.types.ResourceProperties", "{ i32, i32 }");
    EnsureType(m, "%dx.types.CBufRet.i32", "{ i32, i32, i32, i32 }");

    long long res_ref = 0;
    if (auto r = MdRef(ei.eitems[3])) {
        res_ref = *r;
    } else {
        res_ref = m.add_md("!{null, null, null, null}");
        m.lines.push_back("!dx.resources = !{!" + std::to_string(res_ref) + "}");
    }
    std::vector<std::string> res = m.items_of("!" + std::to_string(res_ref));
    if (res.size() < 4) res.resize(4, "null");
    auto append_res = [&](size_t slot, const std::string& fmt) -> long long {
        auto lst = ListOf(m, res[slot]);
        long long rid = static_cast<long long>(lst.size());
        std::string entry = ReplaceAll(fmt, "{id}", std::to_string(rid));
        long long nid = m.add_md(entry);
        lst.push_back("!" + std::to_string(nid));
        res[slot] = "!" + std::to_string(m.add_md("!{" + Join(lst, ", ") + "}"));
        return rid;
    };
    const long long uavId = append_res(1,
        "!{i32 {id}, %struct.RWByteAddressBuffer* undef, !\"\", i32 " + std::to_string(EMU_SPACE) +
            ", i32 0, i32 1, i32 11, i1 false, i1 false, i1 false, null}");
    m.set_md(res_ref, "!{" + Join(res, ", ") + "}");
    ei.eitems[2] = "null";
    ei.eitems[3] = "!" + std::to_string(res_ref);
    ei.eitems[4] = "!" + std::to_string(props_id);
    m.set_md(ei.eid, "!{" + Join(ei.eitems, ", ") + "}");
    {
        std::vector<std::string> kept;
        for (const std::string& ln : m.lines)
            if (!StartsWith(ln, "!dx.viewIdState")) kept.push_back(ln);
        m.lines = std::move(kept);
    }

    const long long nounwind = AttrGroup(m, "nounwind");
    const long long readnone = AttrGroup(m, "nounwind readnone");
    const long long readonly = AttrGroup(m, "nounwind readonly");
    const long long nodup = AttrGroup(m, "noduplicate nounwind");
    EnsureDecl(m, "dx.op.rawBufferStore.i32",
               "declare void @dx.op.rawBufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8, i32) #" +
                   std::to_string(nounwind));
    EnsureDecl(m, "dx.op.atomicBinOp.i32",
               "declare i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) #" +
                   std::to_string(nounwind));
    EnsureDecl(m, "dx.op.barrier", "declare void @dx.op.barrier(i32, i32) #" + std::to_string(nodup));
    EnsureDecl(m, "dx.op.flattenedThreadIdInGroup.i32",
               "declare i32 @dx.op.flattenedThreadIdInGroup.i32(i32) #" + std::to_string(readnone));
    if (legacyHandles) {
        EnsureDecl(m, "dx.op.createHandle",
                   "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #" +
                       std::to_string(readonly));
    } else {
        EnsureDecl(m, "dx.op.createHandleFromBinding",
                   "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) #" +
                       std::to_string(readnone));
        EnsureDecl(m, "dx.op.annotateHandle",
                   "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) #" +
                       std::to_string(readnone));
    }
    {
        static const std::regex re_drop(R"(^declare .*@dx\.op\.dispatchMesh\.)");
        std::vector<std::string> kept;
        for (const std::string& ln : m.lines)
            if (!std::regex_search(ln, re_drop)) kept.push_back(ln);
        m.lines = std::move(kept);
    }

    std::string entry_fn;
    {
        static const std::regex re_fn(R"(@([\w.$]+))");
        std::smatch fm;
        if (!std::regex_search(ei.eitems[0], fm, re_fn)) throw IrError("AS: entry function name invalido");
        entry_fn = fm[1].str();
    }
    const std::string define = "define void @" + entry_fn + "()";

    static const std::regex re_dm(
        R"(^\s*call void @dx\.op\.dispatchMesh\.[\w.$]+\(i32 173,\s*i32 ([^,]+),\s*i32 ([^,]+),\s*i32 ([^,]+),\s*(.+)\)$)");
    static const std::regex re_leftover(R"(@dx\.op\.dispatchMesh\.)");

    std::vector<std::string> out;
    bool injectedGlobals = false;
    bool in_main = false;
    int dmSeq = 0;

    for (const std::string& origLn : m.lines) {
        if (!injectedGlobals && StartsWith(origLn, "define ")) {
            injectedGlobals = true;
            out.push_back("@emu.as_pslot = internal addrspace(3) global i32 undef, align 4");
            out.push_back("@emu.as_wbase = internal addrspace(3) global i32 undef, align 4");
            out.push_back("@emu.as_mcount = internal addrspace(3) global i32 undef, align 4");
        }
        if (StartsWith(origLn, define)) {
            in_main = true;
            out.push_back(origLn);
            if (legacyHandles) {
                out.push_back("  %emu.uav = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 " +
                              std::to_string(uavId) + ", i32 0, i1 false)");
            } else {
                out.push_back("  %emu.hu = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind "
                              "{ i32 0, i32 0, i32 " + std::to_string(EMU_SPACE) + ", i8 1 }, i32 0, i1 false)");
                out.push_back("  %emu.uav = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %emu.hu, "
                              "%dx.types.ResourceProperties { i32 4107, i32 0 })");
            }
            out.push_back("  %emu.tid = call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)");
            continue;
        }
        if (in_main && StartsWith(origLn, "}")) {
            in_main = false;
            out.push_back(origLn);
            continue;
        }
        if (!in_main) {
            out.push_back(origLn);
            continue;
        }
        std::string code = origLn;
        if (origLn.find("@dx.op.") != std::string::npos) {
            size_t semi = origLn.find(';');
            code = RTrim(semi == std::string::npos ? origLn : origLn.substr(0, semi));
        }
        std::smatch dm;
        if (std::regex_match(code, dm, re_dm)) {
            const std::string mx = Trim(dm[1].str());
            const std::string my = Trim(dm[2].str());
            const std::string mz = Trim(dm[3].str());
            const std::string payloadArg = Trim(dm[4].str());
            // Extraer tipo puntero (hasta '*' inclusive) y operando (ultimo token).
            const size_t starPos = payloadArg.find('*');
            if (starPos == std::string::npos) throw IrError("AS: dispatchMesh payload arg invalid: " + payloadArg);
            const std::string ptrType = Trim(payloadArg.substr(0, starPos + 1));
            const bool isGs = ptrType.find("addrspace(3)") != std::string::npos;
            const size_t lastSp = payloadArg.find_last_of(" \t");
            const std::string payloadVal = Trim(lastSp == std::string::npos ? payloadArg : payloadArg.substr(lastSp + 1));
            const std::string p = "emu.dm" + std::to_string(++dmSeq);

            // Sincronizar payload en groupshared antes de leerlo desde tid==0 / grupo.
            out.push_back("  call void @dx.op.barrier(i32 80, i32 9)");
            out.push_back("  %" + p + ".xy = mul i32 " + mx + ", " + my);
            out.push_back("  %" + p + ".tot = mul i32 %" + p + ".xy, " + mz);
            out.push_back("  %" + p + ".is0 = icmp eq i32 %emu.tid, 0");
            out.push_back("  br i1 %" + p + ".is0, label %" + p + ".lead, label %" + p + ".sync");

            out.push_back(p + ".lead:");
            out.push_back("  %" + p + ".pos = icmp ugt i32 %" + p + ".tot, 0");
            out.push_back("  br i1 %" + p + ".pos, label %" + p + ".alloc, label %" + p + ".zero");

            out.push_back(p + ".zero:");
            out.push_back("  store i32 0, i32 addrspace(3)* @emu.as_mcount, align 4");
            out.push_back("  store i32 0, i32 addrspace(3)* @emu.as_pslot, align 4");
            out.push_back("  store i32 0, i32 addrspace(3)* @emu.as_wbase, align 4");
            out.push_back("  br label %" + p + ".sync");

            out.push_back(p + ".alloc:");
            out.push_back("  %" + p + ".ps = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %emu.uav, i32 0, i32 " +
                          std::to_string(AS_HEADER_OFFSET + 4) + ", i32 undef, i32 undef, i32 1)");
            out.push_back("  %" + p + ".pok = icmp ult i32 %" + p + ".ps, " + std::to_string(max_payload_slots));
            out.push_back("  %" + p + ".wb = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %emu.uav, i32 0, i32 " +
                          std::to_string(AS_HEADER_OFFSET) + ", i32 undef, i32 undef, i32 %" + p + ".tot)");
            out.push_back("  %" + p + ".wfit = icmp ult i32 %" + p + ".wb, " + std::to_string(capped_ms_groups));
            out.push_back("  %" + p + ".both = and i1 %" + p + ".pok, %" + p + ".wfit");
            out.push_back("  %" + p + ".rem = sub i32 " + std::to_string(capped_ms_groups) + ", %" + p + ".wb");
            out.push_back("  %" + p + ".cl = icmp ult i32 %" + p + ".tot, %" + p + ".rem");
            out.push_back("  %" + p + ".mc0 = select i1 %" + p + ".cl, i32 %" + p + ".tot, i32 %" + p + ".rem");
            out.push_back("  %" + p + ".mc = select i1 %" + p + ".both, i32 %" + p + ".mc0, i32 0");
            out.push_back("  %" + p + ".ov = icmp ult i32 %" + p + ".mc, %" + p + ".tot");
            out.push_back("  br i1 %" + p + ".ov, label %" + p + ".ovset, label %" + p + ".ovok");
            out.push_back(p + ".ovset:");
            out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 " +
                          std::to_string(AS_HEADER_OFFSET + 8) + ", i32 undef, i32 1, i32 undef, i32 undef, i32 undef, i8 1, i32 4)");
            out.push_back("  br label %" + p + ".ovok");
            out.push_back(p + ".ovok:");
            out.push_back("  %" + p + ".endw = add i32 %" + p + ".wb, %" + p + ".mc");
            out.push_back("  %" + p + ".hasm = icmp ugt i32 %" + p + ".mc, 0");
            out.push_back("  br i1 %" + p + ".hasm, label %" + p + ".dargs, label %" + p + ".st");
            out.push_back(p + ".dargs:");
            // AtomicUMax (op=7) sobre dispatchArgs.x para evitar carrera entre grupos AS.
            out.push_back("  %" + p + ".dummy = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %emu.uav, i32 7, i32 " +
                          std::to_string(AS_DISPATCH_ARGS_OFFSET) + ", i32 undef, i32 undef, i32 %" + p + ".endw)");
            out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 " +
                          std::to_string(AS_DISPATCH_ARGS_OFFSET + 4) +
                          ", i32 undef, i32 1, i32 1, i32 undef, i32 undef, i8 3, i32 4)");
            out.push_back("  br label %" + p + ".st");
            out.push_back(p + ".st:");
            out.push_back("  store i32 %" + p + ".ps, i32 addrspace(3)* @emu.as_pslot, align 4");
            out.push_back("  store i32 %" + p + ".wb, i32 addrspace(3)* @emu.as_wbase, align 4");
            out.push_back("  store i32 %" + p + ".mc, i32 addrspace(3)* @emu.as_mcount, align 4");
            out.push_back("  br label %" + p + ".sync");

            out.push_back(p + ".sync:");
            out.push_back("  call void @dx.op.barrier(i32 80, i32 9)");
            out.push_back("  %" + p + ".mc_t = load i32, i32 addrspace(3)* @emu.as_mcount, align 4");
            out.push_back("  %" + p + ".go = icmp ugt i32 %" + p + ".mc_t, 0");
            out.push_back("  br i1 %" + p + ".go, label %" + p + ".work, label %" + p + ".done");

            out.push_back(p + ".work:");
            out.push_back("  %" + p + ".ps_t = load i32, i32 addrspace(3)* @emu.as_pslot, align 4");
            out.push_back("  %" + p + ".wb_t = load i32, i32 addrspace(3)* @emu.as_wbase, align 4");
            if (payload_dwords > 0) {
                std::string elemTy = Trim(ptrType.substr(0, starPos));
                const size_t asPos = elemTy.find("addrspace(");
                if (asPos != std::string::npos) elemTy = Trim(elemTy.substr(0, asPos));
                const std::string scalarPtrSuffix = isGs ? " addrspace(3)*" : "*";
                std::vector<int> path;
                int cursor = 0;
                std::vector<PayloadField> fields;
                CollectPayloadFields(m.lines, elemTy, path, cursor, fields);
                out.push_back("  %" + p + ".pb = mul i32 %" + p + ".ps_t, " + std::to_string(payload_stride));
                out.push_back("  %" + p + ".po = add i32 %" + p + ".pb, " + std::to_string(AS_PAYLOAD_POOL_OFFSET));
                std::string prevBlk = p + ".work";
                for (size_t fi = 0; fi < fields.size(); ++fi) {
                    const PayloadField& f = fields[fi];
                    const std::string fp = p + ".f" + std::to_string(fi);
                    const int byteBase = f.dwordOffset * 4;
                    if (f.arrayLen <= 0) {
                        out.push_back("  %" + fp + ".ok = icmp eq i32 %emu.tid, 0");
                        out.push_back("  br i1 %" + fp + ".ok, label %" + fp + ".st, label %" + fp + ".nx");
                        out.push_back(fp + ".st:");
                        out.push_back("  %" + fp + ".sp = getelementptr inbounds " + elemTy + ", " + ptrType + " " +
                                      payloadVal + ", " + FormatGepIndices(f.gepPath, ""));
                        out.push_back("  %" + fp + ".sv = load " + f.scalarTy + ", " + f.scalarTy + scalarPtrSuffix +
                                      " %" + fp + ".sp, align 4");
                        std::string vReg = "%" + fp + ".sv";
                        if (f.scalarTy != "i32") {
                            out.push_back("  %" + fp + ".si = bitcast " + f.scalarTy + " " + vReg + " to i32");
                            vReg = "%" + fp + ".si";
                        }
                        out.push_back("  %" + fp + ".da = add i32 %" + p + ".po, " + std::to_string(byteBase));
                        out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 %" +
                                      fp + ".da, i32 undef, i32 " + vReg +
                                      ", i32 undef, i32 undef, i32 undef, i8 1, i32 4)");
                        out.push_back("  br label %" + fp + ".nx");
                        out.push_back(fp + ".nx:");
                        prevBlk = fp + ".nx";
                    } else {
                        out.push_back("  br label %" + fp + ".lp");
                        out.push_back(fp + ".lp:");
                        out.push_back("  %" + fp + ".k = phi i32 [ %emu.tid, %" + prevBlk + " ], [ %" + fp +
                                      ".kn, %" + fp + ".bd ]");
                        out.push_back("  %" + fp + ".c = icmp ult i32 %" + fp + ".k, " + std::to_string(f.arrayLen));
                        out.push_back("  br i1 %" + fp + ".c, label %" + fp + ".bd, label %" + fp + ".nx");
                        out.push_back(fp + ".bd:");
                        out.push_back("  %" + fp + ".sp = getelementptr inbounds " + elemTy + ", " + ptrType + " " +
                                      payloadVal + ", " + FormatGepIndices(f.gepPath, "%" + fp + ".k"));
                        out.push_back("  %" + fp + ".sv = load " + f.scalarTy + ", " + f.scalarTy + scalarPtrSuffix +
                                      " %" + fp + ".sp, align 4");
                        std::string vReg = "%" + fp + ".sv";
                        if (f.scalarTy != "i32") {
                            out.push_back("  %" + fp + ".si = bitcast " + f.scalarTy + " " + vReg + " to i32");
                            vReg = "%" + fp + ".si";
                        }
                        out.push_back("  %" + fp + ".do = mul i32 %" + fp + ".k, 4");
                        out.push_back("  %" + fp + ".do2 = add i32 %" + fp + ".do, " + std::to_string(byteBase));
                        out.push_back("  %" + fp + ".da = add i32 %" + p + ".po, %" + fp + ".do2");
                        out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 %" +
                                      fp + ".da, i32 undef, i32 " + vReg +
                                      ", i32 undef, i32 undef, i32 undef, i8 1, i32 4)");
                        out.push_back("  %" + fp + ".kn = add i32 %" + fp + ".k, " + std::to_string(nthreads));
                        out.push_back("  br label %" + fp + ".lp");
                        out.push_back(fp + ".nx:");
                        prevBlk = fp + ".nx";
                    }
                }
                out.push_back("  br label %" + p + ".wstart");
                out.push_back(p + ".wstart:");
            } else {
                out.push_back("  br label %" + p + ".wstart");
                out.push_back(p + ".wstart:");
            }
            out.push_back("  br label %" + p + ".wloop");
            out.push_back(p + ".wloop:");
            out.push_back("  %" + p + ".wk = phi i32 [ %emu.tid, %" + p + ".wstart ], [ %" + p + ".wkn, %" + p + ".wbody ]");
            out.push_back("  %" + p + ".wc = icmp ult i32 %" + p + ".wk, %" + p + ".mc_t");
            out.push_back("  br i1 %" + p + ".wc, label %" + p + ".wbody, label %" + p + ".done");
            out.push_back(p + ".wbody:");
            out.push_back("  %" + p + ".lx = urem i32 %" + p + ".wk, " + mx);
            out.push_back("  %" + p + ".tq = udiv i32 %" + p + ".wk, " + mx);
            out.push_back("  %" + p + ".ly = urem i32 %" + p + ".tq, " + my);
            out.push_back("  %" + p + ".lz = udiv i32 %" + p + ".tq, " + my);
            out.push_back("  %" + p + ".wi = add i32 %" + p + ".wb_t, %" + p + ".wk");
            out.push_back("  %" + p + ".wbo = mul i32 %" + p + ".wi, 16");
            out.push_back("  %" + p + ".wa = add i32 %" + p + ".wbo, " + std::to_string(AS_WORKLIST_OFFSET));
            out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 %" + p +
                          ".wa, i32 undef, i32 %" + p + ".ps_t, i32 %" + p + ".lx, i32 %" + p + ".ly, i32 %" + p +
                          ".lz, i8 15, i32 4)");
            out.push_back("  %" + p + ".wkn = add i32 %" + p + ".wk, " + std::to_string(nthreads));
            out.push_back("  br label %" + p + ".wloop");
            out.push_back(p + ".done:");
            continue;
        }
        if (std::regex_search(code, re_leftover)) {
            throw IrError("AS: unhandled dispatchMesh form: " + Trim(code));
        }
        out.push_back(origLn);
    }

    m.lines = DropUnusedDecls(out);
    AsConvertResult r;
    r.ll = m.text();
    r.payload_bytes = static_cast<uint32_t>(payload_bytes);
    r.ntx = tdims[0];
    r.nty = tdims[1];
    r.ntz = tdims[2];
    return r;
}

long long IrParseInt(const std::string& item) { return ParseInt(item); }
std::optional<long long> IrMdRef(const std::string& raw) { return MdRef(raw); }
std::optional<std::vector<std::string>> IrMdItems(const std::string& raw) {
    return Module::MdItems(raw);
}
std::optional<std::string> IrLabelOf(const std::string& ln) { return LabelOf(ln); }

std::vector<SigElem> ParsePsInputs(const std::string& ps_ll_raw) {
    const std::string ps_ll = StripDebugInfo(ps_ll_raw);
    Module m(ps_ll);
    EntryInfo ei = EntryInfoOf(m);
    return ParseSigElements(m, MdRef(ei.sig[0]));
}

std::optional<std::string> VsModeBlocker(const std::string& ms_ll_raw) {
    const std::string ms_ll = StripDebugInfo(ms_ll_raw);
    Module m(ms_ll);
    EntryInfo ei = EntryInfoOf(m);
    auto propsRef = MdRef(ei.eitems[4]);
    if (!propsRef) throw IrError("no shader flags");
    auto props_opt = Module::MdItems(m.md_at(*propsRef));
    if (!props_opt) throw IrError("no shader flags");
    const auto& props = *props_opt;
    std::optional<std::vector<std::string>> ms_state;
    for (size_t i = 0; i + 1 < props.size(); i += 2) {
        if (ParseInt(props[i]) == 9) {
            auto r = MdRef(props[i + 1]);
            if (!r) throw IrError("mesh state reference invalido");
            auto st = Module::MdItems(m.md_at(*r));
            if (!st) throw IrError("mesh state tuple invalido");
            ms_state = *st;
        }
    }
    if (!ms_state) throw IrError("no mesh shader state");
    if (ms_state->size() < 4) throw IrError("mesh shader state incompleto");
    auto dimsRef = MdRef((*ms_state)[0]);
    if (!dimsRef) throw IrError("numthreads reference invalido");
    auto dimsOpt = Module::MdItems(m.md_at(*dimsRef));
    if (!dimsOpt) throw IrError("numthreads tuple invalido");
    std::vector<long long> dims;
    for (const std::string& x : *dimsOpt) dims.push_back(ParseInt(x));
    while (dims.size() < 3) dims.push_back(1);
    if (dims[1] != 1 || dims[2] != 1) {
        std::string ds = "numthreads [";
        for (size_t i = 0; i < dims.size(); ++i) {
            if (i) ds += ", ";
            ds += std::to_string(dims[i]);
        }
        ds += "]";
        return ds;
    }
    if (ei.sig.size() > 2 && ei.sig[2] != "null") return "per-primitive outputs";
    if (ms_ll.find("addrspace(3)") != std::string::npos) return "groupshared memory";
    {
        static const std::regex re_bar(R"(call [^@]*@dx\.op\.(barrier|wave\w*|quad\w*)\.?)");
        if (std::regex_search(ms_ll, re_bar)) return "barrier or wave/quad op";
    }
    {
        static const std::regex re_uav(R"(call [^@]*@dx\.op\.(bufferStore|rawBufferStore|textureStore\w*|atomic\w+|bufferUpdateCounter))");
        if (std::regex_search(ms_ll, re_uav)) return "UAV writes";
    }
    if (ms_ll.find("@dx.op.getMeshPayload") != std::string::npos) return "payload";
    std::unordered_set<std::string> tids;
    {
        static const std::regex re_tid1(R"((%[\w.]+) = call i32 @dx\.op\.threadIdInGroup\.i32\(i32 95, i32 0\))");
        static const std::regex re_tid2(R"((%[\w.]+) = call i32 @dx\.op\.flattenedThreadIdInGroup\.i32\(i32 96\))");
        for (std::sregex_iterator it(ms_ll.begin(), ms_ll.end(), re_tid1), end; it != end; ++it)
            tids.insert((*it)[1].str());
        for (std::sregex_iterator it(ms_ll.begin(), ms_ll.end(), re_tid2), end; it != end; ++it)
            tids.insert((*it)[1].str());
    }
    std::vector<std::string> vis;
    {
        static const std::regex re_vis(R"(@dx\.op\.storeVertexOutput\.\w+\(i32 171, [^)]*, i32 (%[\w.]+|\d+)\))");
        for (std::sregex_iterator it(ms_ll.begin(), ms_ll.end(), re_vis), end; it != end; ++it)
            vis.push_back((*it)[1].str());
    }
    if (vis.empty()) return "vertex outputs not indexed by the thread id";
    for (const std::string& v : vis)
        if (!tids.count(v)) return "vertex outputs not indexed by the thread id";
    return std::nullopt;
}

bool CountsCanExceedPrims(const std::string& ms_ll_raw, long long bound_prims, long long declared_max_prims) {
    const std::string ms_ll = StripDebugInfo(ms_ll_raw);
    static const std::regex re(R"(@dx\.op\.setMeshOutputCounts\(i32 168, i32 ([^,]+), i32 ([^)]+)\))");
    for (std::sregex_iterator it(ms_ll.begin(), ms_ll.end(), re), end; it != end; ++it) {
        std::string prim = Trim((*it)[2].str());
        if (IsIntegerLiteral(prim)) {
            try {
                if (std::stoll(prim) > bound_prims) return true;
            } catch (...) {
                return true;
            }
        } else if (bound_prims < declared_max_prims) {
            return true;
        }
    }
    return false;
}

MsConvertResult ConvertMs(const std::string& ms_ll_raw, const std::vector<SigElem>* ps_inputs, bool index_only,
                          long long max_prims_override, bool sanitize_nan, bool compacted, int index_size,
                          bool has_as, uint32_t as_payload_bytes, bool packed_attr) {
    const std::string ms_ll = StripDebugInfo(ms_ll_raw);
    Module m(ms_ll);
    ShaderKind sk = ShaderKindOf(m);
    if (sk.kind != "ms") throw IrError("not a mesh shader (" + sk.kind + ")");
    if (sk.major < 6 || (sk.major == 6 && sk.minor < 5))
        throw IrError("mesh shaders below SM 6.5 not supported yet");
    if (compacted && !index_only) throw IrError("compacted mode requires index_only");
    if (compacted && index_size != 2 && index_size != 4)
        throw IrError("compacted index_size must be 2 or 4");
    // SM 6.5 no admite createHandleFromBinding/annotateHandle (introducidos en
    // 6.6): se usa el createHandle legacy con el id de rango de dx.resources.
    const bool legacyHandles = (sk.major < 6) || (sk.major == 6 && sk.minor < 6);
    if (ms_ll.find("@dx.op.storePrimitiveOutput") != std::string::npos)
        throw IrError("unsupported op storePrimitiveOutput");
    if (!has_as && ms_ll.find("@dx.op.getMeshPayload") != std::string::npos)
        throw IrError("unsupported op getMeshPayload");

    EntryInfo ei = EntryInfoOf(m);
    std::vector<SigElem> outputs = ParseSigElements(m, MdRef(ei.sig[1]));
    if (outputs.empty()) throw IrError("no vertex outputs");
    std::map<long long, long long> layout;
    long long vertex_bytes = 0;
    bool packed_attr_active = false;

    auto propsRef = MdRef(ei.eitems[4]);
    if (!propsRef) throw IrError("no shader flags");
    auto props_opt = Module::MdItems(m.md_at(*propsRef));
    if (!props_opt) throw IrError("no shader flags");
    const auto& props = *props_opt;
    std::optional<std::vector<std::string>> ms_state;
    long long flags = 0;
    std::vector<std::string> other_props;
    for (size_t i = 0; i + 1 < props.size(); i += 2) {
        long long t = ParseInt(props[i]);
        if (t == 9) {
            auto r = MdRef(props[i + 1]);
            if (!r) throw IrError("mesh state reference invalido");
            auto st = Module::MdItems(m.md_at(*r));
            if (!st) throw IrError("mesh state tuple invalido");
            ms_state = *st;
        } else if (t == 0) {
            flags = ParseInt(props[i + 1]);
        } else {
            other_props.push_back(props[i]);
            other_props.push_back(props[i + 1]);
        }
    }
    if (!ms_state) throw IrError("no mesh shader state");
    if (ms_state->size() < 4) throw IrError("mesh shader state incompleto");
    long long max_verts = ParseInt((*ms_state)[1]);
    long long declared_max_prims = ParseInt((*ms_state)[2]);
    long long max_prims = declared_max_prims;
    if (max_prims_override > 0 && max_prims_override <= declared_max_prims) max_prims = max_prims_override;
    if (max_verts <= 0 || max_prims <= 0) throw IrError("invalid mesh shader output limits");
    const long long topology_raw = ParseInt((*ms_state)[3]);
    if (topology_raw != 1 && topology_raw != 2)
        throw IrError("only triangle/line topology supported");
    const bool is_line = (topology_raw == 1);
    const long long verts_per_prim = is_line ? 2LL : 3LL;
    if (is_line && (index_only || compacted))
        throw IrError("line topology only supported in FALLBACK mode");
    if (!index_only) {
        if (packed_attr && !is_line) {
            auto kept = KeptOutputs(outputs, ps_inputs);
            for (const SigElem* e : kept) {
                if (IsCompressibleAttr(*e)) {
                    packed_attr_active = true;
                    break;
                }
            }
        }
        auto pl = packed_attr_active ? PlanLayoutPacked(outputs, ps_inputs) : PlanLayout(outputs, ps_inputs);
        layout = std::move(pl.first);
        vertex_bytes = pl.second;
    }
    long long ms_payload_bytes = static_cast<long long>(as_payload_bytes);
    if (has_as && ms_payload_bytes == 0 && ms_state->size() >= 5) {
        ms_payload_bytes = ParseInt((*ms_state)[4]);
    }
    if (has_as && (ms_payload_bytes < 0 || ms_payload_bytes > AS_MAX_PAYLOAD_BYTES))
        throw IrError("AS payload_bytes out of range");
    const long long payload_dwords = has_as ? ((ms_payload_bytes + 3) / 4) : 0;
    const long long payload_stride = (ms_payload_bytes > 0) ? ((ms_payload_bytes + 15) & ~15LL) : 16LL;
    auto dimsRef = MdRef((*ms_state)[0]);
    if (!dimsRef) throw IrError("numthreads reference invalido");
    auto tdims_opt = Module::MdItems(m.md_at(*dimsRef));
    if (!tdims_opt) throw IrError("numthreads tuple invalido");
    std::vector<long long> tdims;
    for (const std::string& x : *tdims_opt) tdims.push_back(ParseInt(x));
    while (tdims.size() < 3) tdims.push_back(1);
    long long nthreads = tdims[0] * tdims[1] * tdims[2];
    if (nthreads <= 0) throw IrError("invalid numthreads");
    const bool use_r16 = index_only && index_size == 2;
    const int out_index_size = use_r16 ? 2 : 4;
    long long idx_bytes = max_prims * verts_per_prim * static_cast<long long>(out_index_size);
    long long vtx_bytes = max_verts * vertex_bytes;
    long long max_groups = 0;
    long long idx_region = 0;
    if (compacted || use_r16) {
        if (vtx_bytes != 0) throw IrError("R16/compacted mode requires vertex_bytes == 0");
        // Cota por rango de indice de salida uint16 (no por BaseVertexLocation:
        // el indice escrito ya es g_local*max_verts + v).
        uint64_t groupLimit = static_cast<uint64_t>(MAX_FAST_GROUPS);
        if (out_index_size == 2) {
            if (max_verts <= 0 || max_verts > 65536)
                throw IrError("FAST R16: max_verts out of uint16 index range");
            const uint64_t lim16 = 65536ull / static_cast<uint64_t>(max_verts);
            if (lim16 < groupLimit) groupLimit = lim16;
        }
        uint64_t groups = static_cast<uint64_t>(SCRATCH_CAP) / static_cast<uint64_t>(idx_bytes);
        if (groups > groupLimit) groups = groupLimit;
        if (groups == 0) throw IrError("scratch layout: max_groups <= 0");
        max_groups = static_cast<long long>(groups);
        idx_region = (max_groups * idx_bytes + 255) & ~255LL;
        while (max_groups > 0 && idx_region > SCRATCH_CAP) {
            --max_groups;
            idx_region = (max_groups * idx_bytes + 255) & ~255LL;
        }
        if (max_groups <= 0) throw IrError("scratch layout: max_groups <= 0");
        // El indice global g*max_verts+v se escribe como i32 (o i16 si R16).
        if (static_cast<uint64_t>(max_groups) * static_cast<uint64_t>(max_verts) > 0x7FFFFFFFull)
            throw IrError("FAST index product overflows i32");
    } else {
        max_groups = SCRATCH_CAP / (idx_bytes + vtx_bytes);
        if (max_groups <= 0) throw IrError("scratch layout: max_groups <= 0");
        idx_region = (max_groups * idx_bytes + 255) & ~255LL;
        while (idx_region + max_groups * vtx_bytes > SCRATCH_CAP) --max_groups;
        if (max_groups <= 0) throw IrError("scratch layout: max_groups <= 0");
    }

    // Metadata: shader model, entry (sin firmas ni MS state), resources (+UAV, +CBV).
    auto sm_name = m.named_md("dx.shaderModel");
    if (!sm_name) throw IrError("dx.shaderModel metadata not found");
    auto sm_id = MdRef(*sm_name);
    if (!sm_id) throw IrError("dx.shaderModel reference invalido");
    m.set_md(*sm_id, "!{!\"cs\", i32 " + std::to_string(sk.major) + ", i32 " + std::to_string(sk.minor) + "}");
    long long out_flags = flags | 0x10LL;
    if (compacted) {
        // Wave ops (WavePrefixCountBits/WaveActiveCountBits/WaveReadLaneFirst).
        out_flags |= 0x80000LL;
    }
    if (use_r16 || packed_attr_active) {
        // UseNativeLowPrecision exigido por rawBufferStore.i16 (compacted, direct R16 o PACKED_ATTR).
        out_flags |= 0x20LL;
    }
    std::vector<std::string> new_props;
    new_props.push_back("i32 0");
    new_props.push_back("i64 " + std::to_string(out_flags));
    new_props.push_back("i32 4");
    new_props.push_back((*ms_state)[0]);
    for (const std::string& p : other_props) new_props.push_back(p);
    long long props_id = m.add_md("!{" + Join(new_props, ", ") + "}");

    EnsureType(m, "%struct.RWByteAddressBuffer", "{ i32 }");
    EnsureType(m, "%struct.ByteAddressBuffer", "{ i32 }");
    EnsureType(m, "%dx.types.ResRet.i32", "{ i32, i32, i32, i32, i32 }");
    // Un MS sin recursos no trae %dx.types.Handle en el LLVM original; los
    // handles emu (createHandle legacy / createHandleFromBinding) lo necesitan.
    EnsureType(m, "%dx.types.Handle", "{ i8* }");
    EnsureType(m, "%dx.types.ResBind", "{ i32, i32, i32, i8 }");
    EnsureType(m, "%dx.types.ResourceProperties", "{ i32, i32 }");
    EnsureType(m, "%dx.types.CBufRet.i32", "{ i32, i32, i32, i32 }");

    long long res_ref = 0;
    if (auto r = MdRef(ei.eitems[3])) {
        res_ref = *r;
    } else {
        res_ref = m.add_md("!{null, null, null, null}");
        m.lines.push_back("!dx.resources = !{!" + std::to_string(res_ref) + "}");
    }
    std::vector<std::string> res = m.items_of("!" + std::to_string(res_ref));
    if (res.size() < 4) res.resize(4, "null");

    auto append_res = [&](size_t slot, const std::string& fmt) -> long long {
        auto lst = ListOf(m, res[slot]);
        long long rid = static_cast<long long>(lst.size());
        std::string entry = ReplaceAll(fmt, "{id}", std::to_string(rid));
        long long nid = m.add_md(entry);
        lst.push_back("!" + std::to_string(nid));
        res[slot] = "!" + std::to_string(m.add_md("!{" + Join(lst, ", ") + "}"));
        return rid;
    };
    const long long uavId = append_res(1,
               "!{i32 {id}, %struct.RWByteAddressBuffer* undef, !\"\", i32 " + std::to_string(EMU_SPACE) +
                   ", i32 0, i32 1, i32 11, i1 false, i1 false, i1 false, null}");
    const long long srvId = append_res(0,
               "!{i32 {id}, %struct.ByteAddressBuffer* undef, !\"\", i32 " + std::to_string(EMU_SPACE) +
                   ", i32 1, i32 1, i32 11, i32 0, null}");
    GroupOffsetResult offsetRes = AddGroupOffset(m, res, legacyHandles);
    const std::string& offset_lines = offsetRes.lines;
    m.set_md(res_ref, "!{" + Join(res, ", ") + "}");
    ei.eitems[2] = "null";
    ei.eitems[3] = "!" + std::to_string(res_ref);
    ei.eitems[4] = "!" + std::to_string(props_id);
    m.set_md(ei.eid, "!{" + Join(ei.eitems, ", ") + "}");
    {
        std::vector<std::string> kept;
        for (const std::string& ln : m.lines)
            if (!StartsWith(ln, "!dx.viewIdState")) kept.push_back(ln);
        m.lines = std::move(kept);
    }

    // entry_fn y tail_fill
    std::string entry_fn;
    {
        static const std::regex re_fn(R"(@([\w.$]+))");
        std::smatch fm;
        if (!std::regex_search(ei.eitems[0], fm, re_fn)) throw IrError("entry function name invalido");
        entry_fn = fm[1].str();
    }
    const std::string define = "define void @" + entry_fn + "()";
    size_t start = m.lines.size();
    for (size_t i = 0; i < m.lines.size(); ++i) {
        if (StartsWith(m.lines[i], define)) {
            start = i;
            break;
        }
    }
    if (start == m.lines.size()) throw IrError("entry function definition not found");
    size_t end = m.lines.size();
    for (size_t k = start; k < m.lines.size(); ++k) {
        if (StartsWith(m.lines[k], "}")) {
            end = k;
            break;
        }
    }
    if (end == m.lines.size()) throw IrError("entry function end not found");
    std::vector<std::string> body_slice(m.lines.begin() + static_cast<std::ptrdiff_t>(start + 1),
                                        m.lines.begin() + static_cast<std::ptrdiff_t>(end));
    static const std::regex re_counts(R"(@dx\.op\.setMeshOutputCounts\()");
    bool tail_fill = compacted ? false : CallPostDominates(body_slice, re_counts);

    // Declaraciones.
    long long nounwind = AttrGroup(m, "nounwind");
    long long readnone = AttrGroup(m, "nounwind readnone");
    long long readonly = AttrGroup(m, "nounwind readonly");
    EnsureDecl(m, "dx.op.rawBufferStore.i32",
               "declare void @dx.op.rawBufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8, i32) #" +
                   std::to_string(nounwind));
    EnsureDecl(m, "dx.op.rawBufferStore.f32",
               "declare void @dx.op.rawBufferStore.f32(i32, %dx.types.Handle, i32, i32, float, float, float, float, i8, i32) #" +
                   std::to_string(nounwind));
    EnsureDecl(m, "dx.op.rawBufferLoad.i32",
               "declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32) #" +
                   std::to_string(readonly));
    EnsureDecl(m, "dx.op.groupId.i32", "declare i32 @dx.op.groupId.i32(i32, i32) #" + std::to_string(readnone));
    EnsureDecl(m, "dx.op.flattenedThreadIdInGroup.i32",
               "declare i32 @dx.op.flattenedThreadIdInGroup.i32(i32) #" + std::to_string(readnone));
    if (compacted) {
        EnsureDecl(m, "dx.op.waveAllOp", "declare i32 @dx.op.waveAllOp(i32, i1) #" + std::to_string(nounwind));
        EnsureDecl(m, "dx.op.wavePrefixOp",
                   "declare i32 @dx.op.wavePrefixOp(i32, i1) #" + std::to_string(nounwind));
        EnsureDecl(m, "dx.op.waveReadLaneFirst.i32",
                   "declare i32 @dx.op.waveReadLaneFirst.i32(i32, i32) #" + std::to_string(nounwind));
        EnsureDecl(m, "dx.op.atomicBinOp.i32",
                   "declare i32 @dx.op.atomicBinOp.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32) #" +
                       std::to_string(nounwind));
    }
    if (use_r16 || packed_attr_active) {
        EnsureDecl(m, "dx.op.rawBufferStore.i16",
                   "declare void @dx.op.rawBufferStore.i16(i32, %dx.types.Handle, i32, i32, i16, i16, i16, "
                   "i16, i8, i32) #" +
                       std::to_string(nounwind));
    }
    if (packed_attr_active) {
        EnsureDecl(m, "dx.op.legacyF32ToF16",
                   "declare i32 @dx.op.legacyF32ToF16(i32, float) #" + std::to_string(readnone));
    }
    if (compacted || !tail_fill) {
        long long nodup = AttrGroup(m, "noduplicate nounwind");
        EnsureDecl(m, "dx.op.barrier", "declare void @dx.op.barrier(i32, i32) #" + std::to_string(nodup));
    }
    if (legacyHandles) {
        EnsureDecl(m, "dx.op.createHandle",
                   "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #" +
                       std::to_string(readonly));
    } else {
        EnsureDecl(m, "dx.op.createHandleFromBinding",
                   "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) #" +
                       std::to_string(readnone));
        EnsureDecl(m, "dx.op.annotateHandle",
                   "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) #" +
                       std::to_string(readnone));
    }
    EnsureType(m, "%dx.types.ResBind", "{ i32, i32, i32, i8 }");
    EnsureType(m, "%dx.types.ResourceProperties", "{ i32, i32 }");
    {
        static const std::regex re_drop(R"(^declare .*@dx\.op\.(setMeshOutputCounts|emitIndices|storeVertexOutput|getMeshPayload))");
        std::vector<std::string> kept;
        for (const std::string& ln : m.lines)
            if (!std::regex_search(ln, re_drop)) kept.push_back(ln);
        m.lines = std::move(kept);
    }

    std::map<long long, const SigElem*> by_id;
    for (const SigElem& e : outputs) by_id[e.id] = &e;

    std::vector<std::string> out;
    int counter = 0;
    auto tmp = [&]() { return "%emu.t" + std::to_string(++counter); };
    auto counter_ref = [&]() -> int& { return counter; };

    auto addr_expr = [&](std::vector<std::string>& lines, const std::string& base, long long parts_const,
                         const std::vector<std::string>& parts_dyn) -> std::string {
        std::string cur = base;
        for (const std::string& d : parts_dyn) {
            std::string t = tmp();
            lines.push_back("  " + t + " = add i32 " + cur + ", " + d);
            cur = t;
        }
        if (parts_const != 0) {
            std::string t = tmp();
            lines.push_back("  " + t + " = add i32 " + cur + ", " + std::to_string(parts_const));
            cur = t;
        }
        return cur;
    };

    long long fill_steps = (max_prims + nthreads - 1) / nthreads;
    const long long prim_idx_stride = verts_per_prim * static_cast<long long>(out_index_size);
    auto degenerate_fill = [&](const std::string& tag, const std::optional<std::string>& lo) {
        std::vector<std::string> lines;
        for (long long j = 0; j < fill_steps; ++j) {
            std::string p = "%emu." + tag + "p" + std::to_string(j);
            std::string cond = "%emu." + tag + "in" + std::to_string(j);
            lines.push_back("  " + p + " = add i32 %emu.tid, " + std::to_string(j * nthreads));
            lines.push_back("  " + cond + " = icmp ult i32 " + p + ", " + std::to_string(max_prims));
            if (lo) {
                lines.push_back("  %emu." + tag + "ge" + std::to_string(j) + " = icmp uge i32 " + p + ", " + *lo);
                lines.push_back("  %emu." + tag + "k" + std::to_string(j) + " = and i1 " + cond +
                                ", %emu." + tag + "ge" + std::to_string(j));
                lines.push_back("  br i1 %emu." + tag + "k" + std::to_string(j) + ", label %emu." + tag + "s" +
                                std::to_string(j) + ", label %emu." + tag + "n" + std::to_string(j));
                lines.push_back("emu." + tag + "s" + std::to_string(j) + ":");
                lines.push_back("  %emu." + tag + "a" + std::to_string(j) + "x = mul i32 " + p + ", " +
                                std::to_string(prim_idx_stride));
                lines.push_back("  %emu." + tag + "a" + std::to_string(j) + " = add i32 %emu.ib, %emu." + tag + "a" +
                                std::to_string(j) + "x");
            } else {
                lines.push_back("  %emu." + tag + "a" + std::to_string(j) + "x = mul i32 " + p + ", " +
                                std::to_string(prim_idx_stride));
                lines.push_back("  %emu." + tag + "a" + std::to_string(j) + "y = add i32 %emu.ib, %emu." + tag +
                                "a" + std::to_string(j) + "x");
                lines.push_back("  %emu." + tag + "a" + std::to_string(j) + " = select i1 " + cond + ", i32 %emu." +
                                tag + "a" + std::to_string(j) + "y, i32 " + std::to_string(TRASH));
            }
            if (is_line) {
                lines.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 %emu." +
                                tag + "a" + std::to_string(j) +
                                ", i32 undef, i32 %emu.gv, i32 %emu.gv, i32 undef, i32 undef, i8 3, i32 4)");
            } else if (use_r16) {
                lines.push_back("  call void @dx.op.rawBufferStore.i16(i32 140, %dx.types.Handle %emu.uav, i32 %emu." +
                                tag + "a" + std::to_string(j) +
                                ", i32 undef, i16 %emu.gv16, i16 %emu.gv16, i16 %emu.gv16, i16 undef, i8 7, i32 2)");
            } else {
                lines.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 %emu." +
                                tag + "a" + std::to_string(j) +
                                ", i32 undef, i32 %emu.gv, i32 %emu.gv, i32 %emu.gv, i32 undef, i8 7, i32 4)");
            }
            if (lo) {
                lines.push_back("  br label %emu." + tag + "n" + std::to_string(j));
                lines.push_back("emu." + tag + "n" + std::to_string(j) + ":");
            }
        }
        return lines;
    };

    struct PendingStore {
        long long sig_id = 0;
        std::string row;
        std::string vi;
        std::map<long long, std::pair<std::string, std::string>> comps;
    };
    std::vector<PendingStore> pending;
    bool nan_sanitized = false;

    auto flush_stores = [&]() {
        for (PendingStore& ps : pending) {
            auto elemIt = by_id.find(ps.sig_id);
            if (elemIt == by_id.end()) continue;
            const SigElem& elem = *elemIt->second;
            // Saneamiento NaN/Inf (B8): todo storeVertexOutput f32 se sanea por
            // componente ((bits & 0x7F800000)==0x7F800000 -> 0.0f). Para
            // SV_Position, en el caso comun DXC emite los 4 componentes en la
            // misma racha/bloque y se combinan con OR: si cualquiera no es
            // finito se fuerzan los 4 (presentes) a 0.0f. Si un shader raro
            // escribiera componentes de Position en bloques basicos distintos,
            // cada grupo se sanea conjuntamente sobre sus componentes presentes
            // y, como minimo, cada componente no finito se anula individualmente.
            bool isPos = Upper(elem.name) == "SV_POSITION";
            const bool compressible = packed_attr_active && IsCompressibleAttr(elem);
            long long rb = RowBytes(elem);
            std::string t1 = tmp();
            out.push_back("  " + t1 + " = mul i32 " + ps.vi + ", " + std::to_string(vertex_bytes));
            auto layIt = layout.find(ps.sig_id);
            if (layIt == layout.end()) continue;
            if (compressible) {
                std::string baseAddr = tmp();
                out.push_back("  " + baseAddr + " = add i32 %emu.vb, " + t1);
                const long long baseOff = layIt->second;
                for (const auto& [c, tv] : ps.comps) {
                    const std::string& ty = tv.first;
                    const std::string& val = tv.second;
                    std::string rawF32;
                    if (ty == "f32") {
                        rawF32 = val;
                    } else if (ty == "f16") {
                        rawF32 = tmp();
                        out.push_back("  " + rawF32 + " = fpext half " + val + " to float");
                    } else if (ty == "i32") {
                        rawF32 = tmp();
                        out.push_back("  " + rawF32 + " = bitcast i32 " + val + " to float");
                    } else if (ty == "i16") {
                        std::string ext = tmp();
                        out.push_back("  " + ext + " = sext i16 " + val + " to i32");
                        rawF32 = tmp();
                        out.push_back("  " + rawF32 + " = bitcast i32 " + ext + " to float");
                    } else {
                        throw IrError("storeVertexOutput." + ty + " unsupported");
                    }
                    std::string fval;
                    if (sanitize_nan) {
                        fval = EmitSanitizeSingle(out, "t", counter_ref(), rawF32);
                        nan_sanitized = true;
                    } else {
                        fval = rawF32;
                    }
                    std::string h = tmp();
                    out.push_back("  " + h + " = call i32 @dx.op.legacyF32ToF16(i32 130, float " + fval + ")");
                    std::string h16 = tmp();
                    out.push_back("  " + h16 + " = trunc i32 " + h + " to i16");
                    const long long boff = baseOff + 2 * c;
                    std::string addr = baseAddr;
                    if (boff != 0) {
                        addr = tmp();
                        out.push_back("  " + addr + " = add i32 " + baseAddr + ", " + std::to_string(boff));
                    }
                    out.push_back("  call void @dx.op.rawBufferStore.i16(i32 140, %dx.types.Handle %emu.uav, i32 " +
                                  addr + ", i32 undef, i16 " + h16 + ", i16 undef, i16 undef, i16 undef, i8 1, i32 2)");
                }
                continue;
            }
            std::vector<std::string> dyn{t1};
            long long cnst = layIt->second;
            long long row_align = vertex_bytes;
            if (IsIntegerLiteral(ps.row)) {
                cnst += std::stoll(ps.row) * rb;
            } else {
                std::string t2 = tmp();
                out.push_back("  " + t2 + " = mul i32 " + ps.row + ", " + std::to_string(rb));
                dyn.push_back(t2);
                row_align = Gcd(vertex_bytes, rb);
            }
            std::map<long long, std::string> jointVals;
            if (isPos && sanitize_nan) {
                std::vector<std::pair<long long, std::string>> f32vals;
                for (const auto& [c, tv] : ps.comps) {
                    if (tv.first == "f32") f32vals.push_back({c, tv.second});
                }
                if (!f32vals.empty()) {
                    std::string bad;
                    for (const auto& [c, val] : f32vals) {
                        (void)c;
                        std::string nf = EmitNonFiniteCheck(out, "t", counter_ref(), val);
                        if (bad.empty()) {
                            bad = nf;
                        } else {
                            std::string n = tmp();
                            out.push_back("  " + n + " = or i1 " + bad + ", " + nf);
                            bad = n;
                        }
                    }
                    for (const auto& [c, val] : f32vals) {
                        std::string s = tmp();
                        out.push_back("  " + s + " = select i1 " + bad + ", float 0.000000e+00, float " + val);
                        jointVals[c] = s;
                    }
                    nan_sanitized = true;
                }
            }
            std::vector<long long> cols;
            for (const auto& [c, tv] : ps.comps) {
                (void)tv;
                cols.push_back(c);
            }
            std::vector<std::vector<long long>> runs;
            for (long long c : cols) {
                if (!runs.empty() && runs.back().back() == c - 1)
                    runs.back().push_back(c);
                else
                    runs.push_back({c});
            }
            for (const auto& run : runs) {
                std::vector<std::string> vals;
                std::string st;
                for (long long c : run) {
                    const auto& tv = ps.comps.at(c);
                    const std::string& ty = tv.first;
                    const std::string& val = tv.second;
                    if (ty == "f32") {
                        std::string sv;
                        if (sanitize_nan) {
                            auto jit = jointVals.find(c);
                            if (isPos && jit != jointVals.end()) {
                                sv = jit->second;
                            } else {
                                sv = EmitSanitizeSingle(out, "t", counter_ref(), val);
                            }
                            nan_sanitized = true;
                        } else {
                            sv = val;
                        }
                        st = "f32";
                        vals.push_back(sv);
                    } else if (ty == "i32") {
                        st = "i32";
                        vals.push_back(val);
                    } else if (ty == "f16") {
                        std::string sv = tmp();
                        out.push_back("  " + sv + " = fpext half " + val + " to float");
                        if (sanitize_nan) {
                            std::string san = EmitSanitizeSingle(out, "t", counter_ref(), sv);
                            st = "f32";
                            vals.push_back(san);
                            nan_sanitized = true;
                        } else {
                            st = "f32";
                            vals.push_back(sv);
                        }
                    } else if (ty == "i16") {
                        std::string sv = tmp();
                        out.push_back("  " + sv + " = sext i16 " + val + " to i32");
                        st = "i32";
                        vals.push_back(sv);
                    } else {
                        throw IrError("storeVertexOutput." + ty + " unsupported");
                    }
                }
                const std::string vt = (st == "f32") ? "float" : "i32";
                long long boff = cnst + run[0] * 4;
                std::string a = addr_expr(out, "%emu.vb", boff, dyn);
                std::string ops;
                for (size_t k = 0; k < 4; ++k) {
                    if (k) ops += ", ";
                    ops += vt + " ";
                    if (k < vals.size())
                        ops += vals[k];
                    else
                        ops += "undef";
                }
                long long al = Alignment(boff, row_align);
                long long mask = (1LL << run.size()) - 1;
                out.push_back("  call void @dx.op.rawBufferStore." + st +
                              "(i32 140, %dx.types.Handle %emu.uav, i32 " + a + ", i32 undef, " + ops + ", i8 " +
                              std::to_string(mask) + ", i32 " + std::to_string(al) + ")");
            }
        }
        pending.clear();
    };

    static const std::regex re_label(R"(^; <label>:(\d+))");
    static const std::regex re_label2(R"(^([\w.$]+):)");
    static const std::regex re_phi(R"((\[ [^\[\]]+, )%0 \])");
    static const std::regex re_gid(R"(^\s*(%[\w.]+) = call i32 @dx\.op\.(groupId|threadId)\.i32\(i32 (?:94|93), i32 ([012])\)$)");
    static const std::regex re_store_vo(
        R"(^\s*call void @dx\.op\.storeVertexOutput\.(\w+)\(i32 171, i32 (\d+), i32 ([^,]+), i8 (\d+), (\w+) ([^,]+), i32 ([^)]+)\)$)");
    static const std::regex re_set_counts(R"(^\s*call void @dx\.op\.setMeshOutputCounts\(i32 168, i32 ([^,]+), i32 ([^)]+)\)$)");
    static const std::regex re_emit(R"(^\s*call void @dx\.op\.emitIndices\(i32 169, i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i32 ([^)]+)\)$)");
    static const std::regex re_leftover(R"(@dx\.op\.(setMeshOutputCounts|emitIndices|storeVertexOutput|getMeshPayload))");
    static const std::regex re_get_payload(
        R"(^\s*(%[\w.]+) = call ([^@]+) @dx\.op\.getMeshPayload\.[\w.$]+\(i32 170\)$)");

    bool in_main = false;
    std::string cur_block = "%emu.cont";
    std::optional<std::string> split_block;
    int compact_emit_seq = 0;
    int payload_seq = 0;
    std::map<std::string, std::string> block_redirect;
    std::set<size_t> protected_phi_lines;
    auto redirect_block = [&](const std::string& oldLabel, const std::string& newLabel) {
        for (auto& kv : block_redirect)
            if (kv.second == oldLabel) kv.second = newLabel;
        block_redirect[oldLabel] = newLabel;
    };
    const std::string defineLine = define;
    for (const std::string& origLn : m.lines) {
        if (StartsWith(origLn, defineLine)) {
            in_main = true;
            out.push_back(origLn);
            if (legacyHandles) {
                out.push_back("  %emu.uav = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 1, i32 " +
                              std::to_string(uavId) + ", i32 0, i1 false)");
                out.push_back("  %emu.args = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " +
                              std::to_string(srvId) + ", i32 1, i1 false)");
            } else {
                out.push_back("  %emu.hu = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind "
                              "{ i32 0, i32 0, i32 " + std::to_string(EMU_SPACE) + ", i8 1 }, i32 0, i1 false)");
                out.push_back("  %emu.uav = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %emu.hu, "
                              "%dx.types.ResourceProperties { i32 4107, i32 0 })");
                out.push_back("  %emu.ha = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind "
                              "{ i32 1, i32 1, i32 " + std::to_string(EMU_SPACE) + ", i8 0 }, i32 1, i1 false)");
                out.push_back("  %emu.args = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %emu.ha, "
                              "%dx.types.ResourceProperties { i32 11, i32 0 })");
            }
            if (has_as) {
                // Hito 7 Fase 3: cuando hay Amplification Shader, MS se lanza
                // en 1D indirecto (totalMsGroups, 1, 1); groupId logico y
                // payloadSlot vienen de worklist[g_global].
                out.push_back("  %emu.as_d = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle "
                              "%emu.uav, i32 " + std::to_string(AS_DISPATCH_ARGS_OFFSET) + ", i32 undef, i8 1, i32 4)");
                out.push_back("  %emu.dimx = extractvalue %dx.types.ResRet.i32 %emu.as_d, 0");
                out.push_back("  %emu.dimy = add i32 0, 1");
                out.push_back("  %emu.dimz = add i32 0, 1");
                out.push_back("  %emu.gx = call i32 @dx.op.groupId.i32(i32 94, i32 0)");
                out.push_back("  %emu.gy = add i32 0, 0");
                out.push_back("  %emu.gz = add i32 0, 0");
                out.push_back("  %emu.g = add i32 %emu.gx, 0");
                out.push_back("  %emu.ok = icmp ult i32 %emu.g, " + std::to_string(max_groups));
                out.push_back("  %emu.wbo = mul i32 %emu.g, 16");
                out.push_back("  %emu.wa0 = add i32 %emu.wbo, " + std::to_string(AS_WORKLIST_OFFSET));
                out.push_back("  %emu.wa = select i1 %emu.ok, i32 %emu.wa0, i32 " + std::to_string(TRASH));
                out.push_back("  %emu.wl = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle "
                              "%emu.uav, i32 %emu.wa, i32 undef, i8 15, i32 4)");
                out.push_back("  %emu.as_pslot = extractvalue %dx.types.ResRet.i32 %emu.wl, 0");
                out.push_back("  %emu.as_lgx = extractvalue %dx.types.ResRet.i32 %emu.wl, 1");
                out.push_back("  %emu.as_lgy = extractvalue %dx.types.ResRet.i32 %emu.wl, 2");
                out.push_back("  %emu.as_lgz = extractvalue %dx.types.ResRet.i32 %emu.wl, 3");
            } else {
                out.push_back("  %emu.d = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle "
                              "%emu.args, i32 0, i32 undef, i8 7, i32 4)");
                out.push_back("  %emu.dimx = extractvalue %dx.types.ResRet.i32 %emu.d, 0");
                out.push_back("  %emu.dimy = extractvalue %dx.types.ResRet.i32 %emu.d, 1");
                out.push_back("  %emu.dimz = extractvalue %dx.types.ResRet.i32 %emu.d, 2");
                out.push_back("  %emu.gx = call i32 @dx.op.groupId.i32(i32 94, i32 0)");
                out.push_back("  %emu.gy = call i32 @dx.op.groupId.i32(i32 94, i32 1)");
                out.push_back("  %emu.gz = call i32 @dx.op.groupId.i32(i32 94, i32 2)");
                out.push_back("  %emu.l0 = mul i32 %emu.gz, %emu.dimy");
                out.push_back("  %emu.l1 = add i32 %emu.l0, %emu.gy");
                out.push_back("  %emu.l2 = mul i32 %emu.l1, %emu.dimx");
                out.push_back("  %emu.g = add i32 %emu.l2, %emu.gx");
                out.push_back("  %emu.ok = icmp ult i32 %emu.g, " + std::to_string(max_groups));
            }
            out.push_back("  %emu.ib0 = mul i32 %emu.g, " + std::to_string(idx_bytes));
            out.push_back("  %emu.ib = select i1 %emu.ok, i32 %emu.ib0, i32 " + std::to_string(TRASH));
            out.push_back("  %emu.vb0 = mul i32 %emu.g, " + std::to_string(vtx_bytes));
            out.push_back("  %emu.vb1 = add i32 %emu.vb0, " + std::to_string(idx_region));
            out.push_back("  %emu.vb = select i1 %emu.ok, i32 %emu.vb1, i32 " + std::to_string(TRASH));
            out.push_back("  %emu.gv = mul i32 %emu.g, " + std::to_string(max_verts));
            if (use_r16 && !compacted) {
                out.push_back("  %emu.gv16 = trunc i32 %emu.gv to i16");
            }
            out.push_back("  %emu.tid = call i32 @dx.op.flattenedThreadIdInGroup.i32(i32 96)");
            // offset_lines es multi-linea: separar.
            {
                std::stringstream ss(offset_lines);
                std::string line;
                while (std::getline(ss, line)) out.push_back(line);
            }
            static const char* xyz = "xyz";
            for (size_t i = 0; i < tdims.size() && i < 3; ++i) {
                out.push_back(std::string("  %emu.t") + xyz[i] + " = mul i32 %emu.o" + xyz[i] + ", " +
                              std::to_string(tdims[i]));
            }
            if (compacted) {
                // ABI 11 FAST compacted: argumentos DrawIndexed por grupo y
                // contador de grupos del dispatch (lo usa ExecuteIndirect).
                out.push_back("  %emu.aa0 = mul i32 %emu.g, " +
                              std::to_string(INDIRECT_DRAW_ARG_STRIDE));
                out.push_back("  %emu.aa1 = add i32 %emu.aa0, " + std::to_string(DRAW_ARGS));
                out.push_back("  %emu.aa = select i1 %emu.ok, i32 %emu.aa1, i32 " + std::to_string(TRASH));
                out.push_back("  %emu.at0 = icmp eq i32 %emu.tid, 0");
                out.push_back("  br i1 %emu.at0, label %emu.aw, label %emu.ac");
                out.push_back("emu.aw:");
                out.push_back("  %emu.iv2 = mul i32 %emu.g, " + std::to_string(max_prims * 3));
                // BaseVertexLocation = 0: SV_VertexID en D3D12 no incorpora
                // BaseVertexLocation, asi que el indice ya codifica
                // g_local*max_verts + v (como en la ruta legacy).
                out.push_back(
                    "  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 %emu.aa, "
                    "i32 undef, i32 0, i32 1, i32 %emu.iv2, i32 0, i8 15, i32 4)");
                out.push_back("  %emu.a16 = add i32 %emu.aa, 16");
                out.push_back(
                    "  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 %emu.a16, "
                    "i32 undef, i32 0, i32 undef, i32 undef, i32 undef, i8 1, i32 4)");
                out.push_back("  %emu.ig0 = icmp eq i32 %emu.g, 0");
                out.push_back("  br i1 %emu.ig0, label %emu.cw, label %emu.cc");
                out.push_back("emu.cw:");
                out.push_back("  %emu.n0 = mul i32 %emu.dimx, %emu.dimy");
                out.push_back("  %emu.n1 = mul i32 %emu.n0, %emu.dimz");
                out.push_back("  %emu.n2 = icmp ult i32 %emu.n1, " + std::to_string(max_groups));
                out.push_back("  %emu.n3 = select i1 %emu.n2, i32 %emu.n1, i32 " +
                              std::to_string(max_groups));
                out.push_back(
                    "  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 " +
                    std::to_string(INDIRECT_COUNT_OFFSET) +
                    ", i32 undef, i32 %emu.n3, i32 undef, i32 undef, i32 undef, i8 1, i32 4)");
                out.push_back("  br label %emu.cc");
                out.push_back("emu.cc:");
                out.push_back("  br label %emu.ac");
                out.push_back("emu.ac:");
                out.push_back("  call void @dx.op.barrier(i32 80, i32 3)");
                out.push_back("  br label %emu.cont");
                out.push_back("emu.cont:");
                continue;
            }
            if (!tail_fill) {
                auto pf = degenerate_fill("pf", std::nullopt);
                out.insert(out.end(), pf.begin(), pf.end());
                out.push_back("  call void @dx.op.barrier(i32 80, i32 3)");
            }
            out.push_back("  %emu.w0 = or i32 %emu.g, %emu.tid");
            out.push_back("  %emu.w = icmp eq i32 %emu.w0, 0");
            out.push_back("  br i1 %emu.w, label %emu.wr, label %emu.cont");
            out.push_back("emu.wr:");
            out.push_back("  %emu.n0 = mul i32 %emu.dimx, %emu.dimy");
            out.push_back("  %emu.n1 = mul i32 %emu.n0, %emu.dimz");
            out.push_back("  %emu.n2 = icmp ult i32 %emu.n1, " + std::to_string(max_groups));
            out.push_back("  %emu.n3 = select i1 %emu.n2, i32 %emu.n1, i32 " + std::to_string(max_groups));
            out.push_back("  %emu.ic = mul i32 %emu.n3, " + std::to_string(max_prims * verts_per_prim));
            out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 " +
                          std::to_string(DRAW_ARGS) + ", i32 undef, i32 %emu.ic, i32 1, i32 0, i32 0, i8 15, i32 4)");
            out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 " +
                          std::to_string(DRAW_ARGS + 16) +
                          ", i32 undef, i32 0, i32 undef, i32 undef, i32 undef, i8 1, i32 4)");
            out.push_back("  br label %emu.cont");
            out.push_back("emu.cont:");
            continue;
        }
        if (in_main && StartsWith(origLn, "}")) {
            flush_stores();
            in_main = false;
            out.push_back(origLn);
            continue;
        }
        if (!in_main) {
            out.push_back(origLn);
            continue;
        }
        if (std::regex_search(origLn, re_label) || std::regex_search(origLn, re_label2)) {
            if (auto l = LabelOf(origLn)) cur_block = *l;
        }
        std::string ln = origLn;
        if (ln.find(" = phi ") != std::string::npos) {
            ln = std::regex_replace(ln, re_phi, "$1%emu.cont ]");
        }
        std::string code = ln;
        if (ln.find("@dx.op.") != std::string::npos) {
            size_t semi = ln.find(';');
            code = RTrim(semi == std::string::npos ? ln : ln.substr(0, semi));
        }
        std::smatch pm;
        if (has_as && std::regex_match(code, pm, re_get_payload)) {
            const std::string lhs = pm[1].str();
            std::string ptrTy = Trim(pm[2].str());
            const size_t starPos = ptrTy.find('*');
            if (starPos == std::string::npos) throw IrError("MS: getMeshPayload invalid return type: " + ptrTy);
            const std::string elemTy = Trim(ptrTy.substr(0, starPos));
            const std::string pl = "emu.pl" + std::to_string(++payload_seq);
            const std::string curBlkLabel = cur_block;
            out.push_back("  %" + pl + ".buf = alloca " + elemTy + ", align 4");
            if (payload_dwords > 0) {
                std::vector<int> path;
                int cursor = 0;
                std::vector<PayloadField> fields;
                CollectPayloadFields(m.lines, elemTy, path, cursor, fields);
                out.push_back("  %" + pl + ".pb = mul i32 %emu.as_pslot, " + std::to_string(payload_stride));
                out.push_back("  %" + pl + ".po = add i32 %" + pl + ".pb, " + std::to_string(AS_PAYLOAD_POOL_OFFSET));
                std::string prevBlk = curBlkLabel;
                for (size_t fi = 0; fi < fields.size(); ++fi) {
                    const PayloadField& f = fields[fi];
                    const std::string fp = pl + ".f" + std::to_string(fi);
                    const int byteBase = f.dwordOffset * 4;
                    if (f.arrayLen <= 0) {
                        out.push_back("  %" + fp + ".sa = add i32 %" + pl + ".po, " + std::to_string(byteBase));
                        out.push_back("  %" + fp + ".ld = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, "
                                      "%dx.types.Handle %emu.uav, i32 %" + fp + ".sa, i32 undef, i8 1, i32 4)");
                        out.push_back("  %" + fp + ".lv = extractvalue %dx.types.ResRet.i32 %" + fp + ".ld, 0");
                        std::string vReg = "%" + fp + ".lv";
                        if (f.scalarTy != "i32") {
                            out.push_back("  %" + fp + ".lf = bitcast i32 " + vReg + " to " + f.scalarTy);
                            vReg = "%" + fp + ".lf";
                        }
                        out.push_back("  %" + fp + ".dp = getelementptr inbounds " + elemTy + ", " + elemTy + "* %" +
                                      pl + ".buf, " + FormatGepIndices(f.gepPath, ""));
                        out.push_back("  store " + f.scalarTy + " " + vReg + ", " + f.scalarTy + "* %" + fp +
                                      ".dp, align 4");
                    } else {
                        const std::string loopLbl = fp + ".loop";
                        const std::string bodyLbl = fp + ".body";
                        const std::string doneLbl = fp + ".done";
                        out.push_back("  br label %" + loopLbl);
                        out.push_back(loopLbl + ":");
                        protected_phi_lines.insert(out.size());
                        out.push_back("  %" + fp + ".k = phi i32 [ 0, " + prevBlk + " ], [ %" + fp + ".kn, %" +
                                      bodyLbl + " ]");
                        out.push_back("  %" + fp + ".c = icmp ult i32 %" + fp + ".k, " + std::to_string(f.arrayLen));
                        out.push_back("  br i1 %" + fp + ".c, label %" + bodyLbl + ", label %" + doneLbl);
                        out.push_back(bodyLbl + ":");
                        out.push_back("  %" + fp + ".ko = mul i32 %" + fp + ".k, 4");
                        out.push_back("  %" + fp + ".ko2 = add i32 %" + fp + ".ko, " + std::to_string(byteBase));
                        out.push_back("  %" + fp + ".sa = add i32 %" + pl + ".po, %" + fp + ".ko2");
                        out.push_back("  %" + fp + ".ld = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, "
                                      "%dx.types.Handle %emu.uav, i32 %" + fp + ".sa, i32 undef, i8 1, i32 4)");
                        out.push_back("  %" + fp + ".lv = extractvalue %dx.types.ResRet.i32 %" + fp + ".ld, 0");
                        std::string vReg = "%" + fp + ".lv";
                        if (f.scalarTy != "i32") {
                            out.push_back("  %" + fp + ".lf = bitcast i32 " + vReg + " to " + f.scalarTy);
                            vReg = "%" + fp + ".lf";
                        }
                        out.push_back("  %" + fp + ".dp = getelementptr inbounds " + elemTy + ", " + elemTy + "* %" +
                                      pl + ".buf, " + FormatGepIndices(f.gepPath, "%" + fp + ".k"));
                        out.push_back("  store " + f.scalarTy + " " + vReg + ", " + f.scalarTy + "* %" + fp +
                                      ".dp, align 4");
                        out.push_back("  %" + fp + ".kn = add i32 %" + fp + ".k, 1");
                        out.push_back("  br label %" + loopLbl);
                        out.push_back(doneLbl + ":");
                        prevBlk = "%" + doneLbl;
                    }
                }
                if (prevBlk != curBlkLabel) {
                    redirect_block(cur_block, prevBlk);
                    cur_block = prevBlk;
                }
            }
            out.push_back("  " + lhs + " = getelementptr inbounds " + elemTy + ", " + elemTy + "* %" + pl + ".buf, i32 0");
            continue;
        }
        std::smatch gm;
        if (std::regex_match(code, gm, re_gid)) {
            std::string lhs = gm[1].str();
            std::string op = gm[2].str();
            int comp = std::stoi(gm[3].str());
            if (has_as && op == "groupId") {
                static const char* xyz = "xyz";
                out.push_back("  " + lhs + " = add i32 %emu.as_lg" + std::string(1, xyz[comp]) + ", 0");
                continue;
            }
            std::string raw = tmp();
            static const char* xyz = "xyz";
            std::string a(1, xyz[comp]);
            out.push_back("  " + raw + " = call i32 @dx.op." + op + ".i32(i32 " +
                          (op == "groupId" ? "94" : "93") + ", i32 " + std::to_string(comp) + ")");
            out.push_back("  " + lhs + " = add i32 " + raw + ", %emu." + (op == "groupId" ? "o" : "t") + a);
            continue;
        }
        std::smatch sm;
        if (std::regex_match(code, sm, re_store_vo)) {
            long long sig_id = std::stoll(sm[2].str());
            if (layout.count(sig_id)) {
                std::string row = sm[3].str();
                std::string vi = sm[7].str();
                long long col = std::stoll(sm[4].str());
                std::pair<std::string, std::string> tv{sm[1].str(), sm[6].str()};
                bool found = false;
                for (PendingStore& p : pending) {
                    if (p.sig_id == sig_id && p.row == row && p.vi == vi) {
                        p.comps[col] = tv;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    PendingStore p;
                    p.sig_id = sig_id;
                    p.row = row;
                    p.vi = vi;
                    p.comps[col] = tv;
                    pending.push_back(std::move(p));
                }
            }
            continue;
        }
        flush_stores();
        std::smatch cm;
        if (std::regex_match(code, cm, re_set_counts)) {
            if (tail_fill) {
                auto tf = degenerate_fill("tf", cm[2].str());
                out.insert(out.end(), tf.begin(), tf.end());
                split_block = cur_block;
            }
            continue;
        }
        std::smatch em;
        if (std::regex_match(code, em, re_emit)) {
            std::string p = em[1].str();
            std::string v0 = em[2].str();
            std::string v1 = em[3].str();
            std::string v2 = em[4].str();
            if (compacted) {
                (void)p;
                // ABI 11 compaction: cada lane activo reserva un slot denso
                // dentro del bloque fijo del grupo usando wave ops y un unico
                // atomicAdd por wave sobre IndexCountPerInstance (%emu.aa).
                std::string nlanes = tmp();
                out.push_back("  " + nlanes + " = call i32 @dx.op.waveAllOp(i32 135, i1 true)");
                std::string pref = tmp();
                out.push_back("  " + pref + " = call i32 @dx.op.wavePrefixOp(i32 136, i1 true)");
                std::string isLead = tmp();
                out.push_back("  " + isLead + " = icmp eq i32 " + pref + ", 0");
                const int eid = ++compact_emit_seq;
                const std::string leadLbl = "emu.el" + std::to_string(eid);
                const std::string afterLbl = "emu.ea" + std::to_string(eid);
                out.push_back("  br i1 " + isLead + ", label %" + leadLbl + ", label %" + afterLbl);
                out.push_back(leadLbl + ":");
                std::string inc = tmp();
                out.push_back("  " + inc + " = mul i32 " + nlanes + ", 3");
                std::string oldRaw = tmp();
                // Operandos canonicos AtomicBinOp(handle, atomicOp=0 Add,
                // offset0=%emu.aa (byte offset del IndexCountPerInstance),
                // offset1/2 undef, newValue).
                out.push_back("  " + oldRaw +
                              " = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle %emu.uav, i32 0, "
                              "i32 %emu.aa, i32 undef, i32 undef, i32 " +
                              inc + ")");
                out.push_back("  br label %" + afterLbl);
                out.push_back(afterLbl + ":");
                std::string old = tmp();
                const std::string curBlkLabel = cur_block;
                protected_phi_lines.insert(out.size());
                out.push_back("  " + old + " = phi i32 [ " + oldRaw + ", %" + leadLbl + " ], [ 0, " +
                              curBlkLabel + " ]");
                std::string baseIdx = tmp();
                out.push_back("  " + baseIdx + " = udiv i32 " + old + ", 3");
                std::string basePrim = tmp();
                out.push_back("  " + basePrim + " = call i32 @dx.op.waveReadLaneFirst.i32(i32 118, i32 " +
                              baseIdx + ")");
                std::string slot = tmp();
                out.push_back("  " + slot + " = add i32 " + basePrim + ", " + pref);
                std::string slotCond = tmp();
                out.push_back("  " + slotCond + " = icmp ult i32 " + slot + ", " +
                              std::to_string(max_prims));
                std::string slotOk = tmp();
                out.push_back("  " + slotOk + " = and i1 %emu.ok, " + slotCond);
                const long long stride = 3LL * index_size;
                std::string off = tmp();
                out.push_back("  " + off + " = mul i32 " + slot + ", " + std::to_string(stride));
                std::string a0 = tmp();
                out.push_back("  " + a0 + " = add i32 %emu.ib, " + off);
                std::string addr = tmp();
                out.push_back("  " + addr + " = select i1 " + slotOk + ", i32 " + a0 + ", i32 " +
                              std::to_string(TRASH));
                // Indice global de vertice g_local*max_verts + v (%emu.gv ya
                // se calculo en el prologo): el VS FAST deriva g=vid/max_verts
                // y t=vid%max_verts; SV_VertexID no suma BaseVertexLocation.
                std::vector<std::string> gvs;
                for (const std::string& v : {v0, v1, v2}) {
                    std::string g = tmp();
                    out.push_back("  " + g + " = add i32 " + v + ", %emu.gv");
                    gvs.push_back(g);
                }
                if (index_size == 2) {
                    std::string t0 = tmp(), t1 = tmp(), t2 = tmp();
                    out.push_back("  " + t0 + " = trunc i32 " + gvs[0] + " to i16");
                    out.push_back("  " + t1 + " = trunc i32 " + gvs[1] + " to i16");
                    out.push_back("  " + t2 + " = trunc i32 " + gvs[2] + " to i16");
                    out.push_back("  call void @dx.op.rawBufferStore.i16(i32 140, %dx.types.Handle %emu.uav, i32 " +
                                  addr + ", i32 undef, i16 " + t0 + ", i16 " + t1 + ", i16 " + t2 +
                                  ", i16 undef, i8 7, i32 2)");
                } else {
                    out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 " +
                                  addr + ", i32 undef, i32 " + gvs[0] + ", i32 " + gvs[1] + ", i32 " + gvs[2] +
                                  ", i32 undef, i8 7, i32 4)");
                }
                redirect_block(cur_block, "%" + afterLbl);
                cur_block = "%" + afterLbl;
                continue;
            }
            if (is_line) {
                std::string t = tmp();
                out.push_back("  " + t + " = mul i32 " + p + ", " + std::to_string(prim_idx_stride));
                std::string a = addr_expr(out, "%emu.ib", 0, {t});
                std::string g0 = tmp(), g1 = tmp();
                out.push_back("  " + g0 + " = add i32 " + v0 + ", %emu.gv");
                out.push_back("  " + g1 + " = add i32 " + v1 + ", %emu.gv");
                out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 " + a +
                              ", i32 undef, i32 " + g0 + ", i32 " + g1 + ", i32 undef, i32 undef, i8 3, i32 4)");
                continue;
            }
            std::string t = tmp();
            out.push_back("  " + t + " = mul i32 " + p + ", " + std::to_string(prim_idx_stride));
            std::string a = addr_expr(out, "%emu.ib", 0, {t});
            std::vector<std::string> gvs;
            for (const std::string& v : {v0, v1, v2}) {
                std::string g = tmp();
                out.push_back("  " + g + " = add i32 " + v + ", %emu.gv");
                gvs.push_back(g);
            }
            if (use_r16) {
                std::string t0 = tmp(), t1 = tmp(), t2 = tmp();
                out.push_back("  " + t0 + " = trunc i32 " + gvs[0] + " to i16");
                out.push_back("  " + t1 + " = trunc i32 " + gvs[1] + " to i16");
                out.push_back("  " + t2 + " = trunc i32 " + gvs[2] + " to i16");
                out.push_back("  call void @dx.op.rawBufferStore.i16(i32 140, %dx.types.Handle %emu.uav, i32 " + a +
                              ", i32 undef, i16 " + t0 + ", i16 " + t1 + ", i16 " + t2 +
                              ", i16 undef, i8 7, i32 2)");
            } else {
                out.push_back("  call void @dx.op.rawBufferStore.i32(i32 140, %dx.types.Handle %emu.uav, i32 " + a +
                              ", i32 undef, i32 " + gvs[0] + ", i32 " + gvs[1] + ", i32 " + gvs[2] +
                              ", i32 undef, i8 7, i32 4)");
            }
            continue;
        }
        if (std::regex_search(code, re_leftover)) {
            throw IrError("unhandled mesh op form: " + Trim(code));
        }
        out.push_back(ln);
    }
    if (in_main) flush_stores();

    if (split_block) {
        std::string cont = "%emu.tfn" + std::to_string(fill_steps - 1);
        std::regex phi_re("(\\[ [^\\[\\]]+, )" + *split_block + " \\]");
        for (std::string& ln : out) {
            if (ln.find(" = phi ") != std::string::npos)
                ln = std::regex_replace(ln, phi_re, "$1" + cont + " ]");
        }
    }
    // Hito 5B: los emits compactados parten el bloque original en el punto de
    // insercion; las phis aguas abajo que venian del bloque original pasan a
    // venir de su ultima continuacion (las phis generadas tienen su arista
    // correcta y se protegen del reemplazo).
    if (!block_redirect.empty()) {
        auto replacePhiIncoming = [](std::string& line, const std::string& oldL, const std::string& newL) {
            size_t pos = 0;
            while ((pos = line.find(oldL, pos)) != std::string::npos) {
                size_t j = pos + oldL.size();
                while (j < line.size() && (line[j] == ' ' || line[j] == '\t')) ++j;
                const bool afterOk = (j < line.size() && line[j] == ']');
                size_t k = pos;
                while (k > 0 && (line[k - 1] == ' ' || line[k - 1] == '\t')) --k;
                const bool beforeOk = (k > 0 && line[k - 1] == ',');
                if (afterOk && beforeOk) {
                    line.replace(pos, oldL.size(), newL);
                    pos += newL.size();
                } else {
                    pos += oldL.size();
                }
            }
        };
        for (size_t i = 0; i < out.size(); ++i) {
            if (protected_phi_lines.count(i)) continue;
            if (out[i].find(" = phi ") == std::string::npos) continue;
            for (const auto& [oldL, newL] : block_redirect)
                replacePhiIncoming(out[i], oldL, newL);
        }
    }
    m.lines = DropUnusedDecls(out);
    MsConvertResult outRes;
    outRes.ll = m.text();
    outRes.meta.max_verts = max_verts;
    outRes.meta.max_prims = max_prims;
    outRes.meta.vertex_bytes = vertex_bytes;
    outRes.meta.max_groups = max_groups;
    outRes.meta.idx_region = idx_region;
    outRes.meta.layout = std::move(layout);
    outRes.meta.tail_fill = tail_fill;
    outRes.meta.compacted = compacted;
    outRes.meta.is_line = is_line;
    outRes.meta.packed_attr = packed_attr_active;
    outRes.meta.index_size = out_index_size;
    outRes.outputs = std::move(outputs);
    outRes.nan_sanitized = nan_sanitized;
    return outRes;
}

bool ShouldPreferDirectR16(const std::string& ms_ll) {
    // Env override para A/B benchmark: MESH_HYBRID_FAST_R16_MODE=direct|compacted|auto.
    if (const char* env = std::getenv("MESH_HYBRID_FAST_R16_MODE")) {
        std::string mode = env;
        std::transform(mode.begin(), mode.end(), mode.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (mode == "direct") return true;
        if (mode == "compacted") return false;
    }
    // Heuristica estatica conservadora: si el MS usa compactacion wave/atomic
    // o setMeshOutputCounts con valor dinamico calculado tras operaciones de
    // wave/ballot/culling, preferir COMPACTED. En geometria densa (como
    // ms_game.hlsl o D3D12MeshletRender), DIRECT R16 evita wave ops, atomicos,
    // udiv 3, escritura de draw args por grupo e indireccion ExecuteIndirect.
    const bool hasWaveOrAtomic =
        ms_ll.find("@dx.op.wave") != std::string::npos ||
        ms_ll.find("@dx.op.atomicBinOp") != std::string::npos;
    if (hasWaveOrAtomic) return false;
    try {
        const std::string clean = StripDebugInfo(ms_ll);
        Module m(clean);
        EntryInfo ei = EntryInfoOf(m);
        static const std::regex re_fn(R"(@([\w.$]+))");
        std::smatch fm;
        if (!std::regex_search(ei.eitems[0], fm, re_fn)) return false;
        const std::string define = "define void @" + fm[1].str() + "()";
        size_t start = m.lines.size(), end = m.lines.size();
        for (size_t i = 0; i < m.lines.size(); ++i) {
            if (StartsWith(m.lines[i], define)) {
                start = i;
                break;
            }
        }
        for (size_t k = start; k < m.lines.size(); ++k) {
            if (StartsWith(m.lines[k], "}")) {
                end = k;
                break;
            }
        }
        if (start < end) {
            std::vector<std::string> body(m.lines.begin() + static_cast<std::ptrdiff_t>(start + 1),
                                          m.lines.begin() + static_cast<std::ptrdiff_t>(end));
            static const std::regex re_counts(R"(@dx\.op\.setMeshOutputCounts\()");
            return CallPostDominates(body, re_counts);
        }
    } catch (...) {
    }
    return false;
}

namespace {

void ReplacePhiIncoming(std::string& line, const std::string& old_label,
                        const std::string& new_label) {
    size_t pos = 0;
    while (true) {
        const size_t rel = line.find(old_label, pos);
        if (rel == std::string::npos) break;
        const size_t start = rel;
        const size_t end = start + old_label.size();
        bool after_ok = false;
        for (size_t k = end; k < line.size(); ++k) {
            if (line[k] != ' ' && line[k] != '\t') {
                after_ok = (line[k] == ']');
                break;
            }
        }
        bool before_ok = false;
        for (size_t k = start; k > 0; --k) {
            const char c = line[k - 1];
            if (c != ' ' && c != '\t') {
                before_ok = (c == ',');
                break;
            }
        }
        if (after_ok && before_ok) {
            line.replace(start, old_label.size(), new_label);
            pos = start + new_label.size();
        } else {
            pos = end;
        }
    }
}

void DceCollectSsaUses(const std::string& s, std::vector<std::string>& out) {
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

std::optional<std::string> DceDefLhs(const std::string& ln) {
    const std::string t = Trim(ln);
    if (t.empty() || t[0] != '%') return std::nullopt;
    const size_t eq = t.find(" = ");
    if (eq == std::string::npos) return std::nullopt;
    const std::string lhs = Trim(t.substr(0, eq));
    if (!lhs.empty() && lhs[0] == '%' && lhs.find(' ') == std::string::npos) return lhs;
    return std::nullopt;
}

bool DceIsSideEffectOrControl(const std::string& ln) {
    std::string t = Trim(ln);
    if (t.empty() || LabelOf(ln).has_value()) return true;
    // Ignora comentarios para no confundir `; preds = ...` (etiquetas
    // entrecomilladas de DXC) con una definicion SSA.
    const size_t semi = t.find(';');
    if (semi != std::string::npos) {
        t = Trim(t.substr(0, semi));
        if (t.empty()) return true;
    }
    if (StartsWith(t, "br ") || StartsWith(t, "switch ") || StartsWith(t, "indirectbr ") ||
        StartsWith(t, "ret") || StartsWith(t, "unreachable") || StartsWith(t, "store ") ||
        StartsWith(t, "fence ") || StartsWith(t, "cmpxchg ") || StartsWith(t, "atomicrmw "))
        return true;
    const size_t eq = t.find(" = ");
    if (eq != std::string::npos) {
        const std::string rhs = Trim(t.substr(eq + 3));
        if (StartsWith(rhs, "alloca ")) return false;
        if (StartsWith(rhs, "call ")) {
            const bool is_pure_dxop =
                rhs.find("@dx.op.createHandle") != std::string::npos ||
                rhs.find("@dx.op.createHandleFromBinding") != std::string::npos ||
                rhs.find("@dx.op.annotateHandle") != std::string::npos ||
                rhs.find("@dx.op.loadInput.") != std::string::npos ||
                rhs.find("@dx.op.cbufferLoadLegacy.") != std::string::npos ||
                rhs.find("@dx.op.rawBufferLoad.") != std::string::npos ||
                rhs.find("@dx.op.bufferLoad.") != std::string::npos ||
                rhs.find("@dx.op.sample") != std::string::npos ||
                rhs.find("@dx.op.textureLoad") != std::string::npos ||
                rhs.find("@dx.op.threadId") != std::string::npos ||
                rhs.find("@dx.op.groupId") != std::string::npos ||
                rhs.find("@dx.op.flattenedThreadIdInGroup") != std::string::npos ||
                rhs.find("@dx.op.unary.") != std::string::npos ||
                rhs.find("@dx.op.binary.") != std::string::npos ||
                rhs.find("@dx.op.tertiary.") != std::string::npos ||
                rhs.find("@dx.op.dot") != std::string::npos ||
                rhs.find("@dx.op.isSpecialFloat.") != std::string::npos ||
                rhs.find("@dx.op.legacyF32ToF16") != std::string::npos ||
                rhs.find("@dx.op.legacyF16ToF32") != std::string::npos;
            return !is_pure_dxop;
        }
        return false;
    }
    return true;
}

// Eliminacion de codigo muerto por liveness hacia atras dentro de @main() tras
// eliminar setMeshOutputCounts/emitIndices (paridad con dce_vs_main de Rust).
std::vector<std::string> DceVsMain(const std::vector<std::string>& lines,
                                   const std::string& define) {
    size_t start = lines.size();
    for (size_t i = 0; i < lines.size(); ++i) {
        if (StartsWith(lines[i], define)) {
            start = i;
            break;
        }
    }
    if (start == lines.size()) return lines;
    size_t end = lines.size();
    for (size_t i = start; i < lines.size(); ++i) {
        if (!lines[i].empty() && lines[i][0] == '}') {
            end = i;
            break;
        }
    }
    if (end == lines.size()) return lines;

    std::vector<std::string> main_lines(lines.begin() + static_cast<std::ptrdiff_t>(start + 1),
                                        lines.begin() + static_cast<std::ptrdiff_t>(end));
    auto is_digits = [](const std::string& s) -> bool {
        if (s.empty()) return false;
        for (const char ch : s) {
            if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
        }
        return true;
    };
    std::unordered_set<std::string> num_labels;
    std::unordered_set<std::string> num_vals;
    for (const std::string& ln : main_lines) {
        if (StartsWith(ln, "; <label>:")) {
            const std::string rest = ln.substr(10);
            size_t dig_end = 0;
            while (dig_end < rest.size() && std::isdigit(static_cast<unsigned char>(rest[dig_end])))
                ++dig_end;
            if (dig_end > 0) num_labels.insert(rest.substr(0, dig_end));
        } else {
            const std::string t = Trim(ln);
            if (!t.empty() && t[0] == '%') {
                const size_t eq = t.find(" = ");
                if (eq != std::string::npos && eq >= 1) {
                    const std::string name = Trim(t.substr(1, eq - 1));
                    if (is_digits(name)) num_vals.insert(name);
                }
            }
        }
    }
    if (!num_labels.empty() || !num_vals.empty()) {
        auto rewrite = [&](const std::string& s) -> std::string {
            std::string res;
            res.reserve(s.size() + 16);
            size_t i = 0;
            while (i < s.size()) {
                if (s[i] == '%') {
                    size_t j = i + 1;
                    while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) ++j;
                    const unsigned char next =
                        (j < s.size()) ? static_cast<unsigned char>(s[j]) : 0;
                    const bool next_is_ident =
                        j < s.size() && (std::isalnum(next) || s[j] == '.' || s[j] == '_' ||
                                         s[j] == '$');
                    if (j > i + 1 && !next_is_ident) {
                        const std::string num = s.substr(i + 1, j - i - 1);
                        if (num_labels.count(num)) {
                            res += "%emu.l";
                            res += num;
                            i = j;
                            continue;
                        }
                        if (num_vals.count(num)) {
                            res += "%emu.v";
                            res += num;
                            i = j;
                            continue;
                        }
                    }
                }
                res.push_back(s[i]);
                ++i;
            }
            return res;
        };
        for (std::string& ln : main_lines) {
            if (StartsWith(ln, "; <label>:")) {
                const std::string rest = ln.substr(10);
                size_t dig_end = 0;
                while (dig_end < rest.size() &&
                       std::isdigit(static_cast<unsigned char>(rest[dig_end])))
                    ++dig_end;
                if (dig_end > 0) {
                    ln = "emu.l" + rest.substr(0, dig_end) + ":";
                    continue;
                }
            }
            const size_t semi = ln.find(';');
            if (semi == std::string::npos) {
                ln = rewrite(ln);
            } else {
                const std::string code_part = ln.substr(0, semi);
                const std::string comment = ln.substr(semi);
                ln = rewrite(code_part) + comment;
            }
        }
    }

    std::unordered_map<std::string, size_t> def_line;
    for (size_t idx = 0; idx < main_lines.size(); ++idx) {
        if (auto lhs = DceDefLhs(main_lines[idx])) def_line[*lhs] = idx;
    }
    std::vector<bool> live(main_lines.size(), false);
    std::vector<size_t> worklist;
    for (size_t idx = 0; idx < main_lines.size(); ++idx) {
        if (DceIsSideEffectOrControl(main_lines[idx])) {
            live[idx] = true;
            worklist.push_back(idx);
        }
    }
    std::vector<std::string> uses;
    while (!worklist.empty()) {
        const size_t idx = worklist.back();
        worklist.pop_back();
        uses.clear();
        const std::string& ln = main_lines[idx];
        const size_t eq = ln.find(" = ");
        const std::string rhs = (eq == std::string::npos) ? ln : ln.substr(eq + 3);
        DceCollectSsaUses(rhs, uses);
        for (const std::string& u : uses) {
            auto it = def_line.find(u);
            if (it != def_line.end()) {
                const size_t didx = it->second;
                if (!live[didx]) {
                    live[didx] = true;
                    worklist.push_back(didx);
                }
            }
        }
    }
    std::vector<std::string> out;
    out.reserve(lines.size());
    out.insert(out.end(), lines.begin(), lines.begin() + static_cast<std::ptrdiff_t>(start + 1));
    for (size_t i = 0; i < main_lines.size(); ++i) {
        if (live[i]) out.push_back(main_lines[i]);
    }
    out.insert(out.end(), lines.begin() + static_cast<std::ptrdiff_t>(end), lines.end());
    return out;
}

}  // namespace

VsConvertResult ConvertMsToVs(const std::string& ms_ll_raw, bool sanitize_nan) {
    const std::string ms_ll = StripDebugInfo(ms_ll_raw);
    Module m(ms_ll);
    ShaderKind sk = ShaderKindOf(m);
    const bool legacyHandles = (sk.major < 6) || (sk.major == 6 && sk.minor < 6);
    EntryInfo ei = EntryInfoOf(m);
    auto propsRef = MdRef(ei.eitems[4]);
    if (!propsRef) throw IrError("no shader flags");
    auto props_opt = Module::MdItems(m.md_at(*propsRef));
    if (!props_opt) throw IrError("no shader flags");
    const auto& props = *props_opt;
    std::optional<std::vector<std::string>> ms_state;
    long long flags = 0;
    std::vector<std::string> other_props;
    for (size_t i = 0; i + 1 < props.size(); i += 2) {
        long long t = ParseInt(props[i]);
        if (t == 9) {
            auto r = MdRef(props[i + 1]);
            if (!r) throw IrError("mesh state reference invalido");
            auto st = Module::MdItems(m.md_at(*r));
            if (!st) throw IrError("mesh state tuple invalido");
            ms_state = *st;
        } else if (t == 0) {
            flags = ParseInt(props[i + 1]);
        } else {
            other_props.push_back(props[i]);
            other_props.push_back(props[i + 1]);
        }
    }
    if (!ms_state) throw IrError("no mesh shader state");
    if (ms_state->size() < 4) throw IrError("mesh shader state incompleto");
    long long max_verts = ParseInt((*ms_state)[1]);
    auto dimsRef = MdRef((*ms_state)[0]);
    if (!dimsRef) throw IrError("numthreads reference invalido");
    auto tdims = Module::MdItems(m.md_at(*dimsRef));
    if (!tdims || tdims->empty()) throw IrError("numthreads tuple invalido");
    long long nthreads = ParseInt((*tdims)[0]);

    std::vector<SigElem> outputs = ParseSigElements(m, MdRef(ei.sig[1]));
    std::map<long long, std::string> sigNames;
    for (const SigElem& e : outputs) sigNames[e.id] = Upper(e.name);

    std::vector<std::string> new_props;
    new_props.push_back("i32 0");
    new_props.push_back("i64 " + std::to_string(flags | 0x10LL));
    for (const std::string& p : other_props) new_props.push_back(p);

    auto sm_name = m.named_md("dx.shaderModel");
    if (!sm_name) throw IrError("dx.shaderModel metadata not found");
    auto sm_id = MdRef(*sm_name);
    if (!sm_id) throw IrError("dx.shaderModel reference invalido");
    m.set_md(*sm_id, "!{!\"vs\", i32 " + std::to_string(sk.major) + ", i32 " + std::to_string(sk.minor) + "}");
    long long mask_id = m.add_md("!{i32 3, i32 1}");
    long long semidx_id = m.add_md("!{i32 0}");
    long long vid_id = m.add_md("!{i32 0, !\"SV_VertexID\", i8 5, i8 1, !" + std::to_string(semidx_id) +
                                ", i8 0, i32 1, i8 1, i32 0, i8 0, !" + std::to_string(mask_id) + "}");
    long long inputs_id = m.add_md("!{!" + std::to_string(vid_id) + "}");
    long long sig_id = m.add_md("!{!" + std::to_string(inputs_id) + ", " + ei.sig[1] + ", null}");

    EnsureType(m, "%struct.ByteAddressBuffer", "{ i32 }");
    EnsureType(m, "%dx.types.ResRet.i32", "{ i32, i32, i32, i32, i32 }");
    EnsureType(m, "%dx.types.Handle", "{ i8* }");
    EnsureType(m, "%dx.types.ResBind", "{ i32, i32, i32, i8 }");
    EnsureType(m, "%dx.types.ResourceProperties", "{ i32, i32 }");
    EnsureType(m, "%dx.types.CBufRet.i32", "{ i32, i32, i32, i32 }");
    long long res_ref = 0;
    if (auto r = MdRef(ei.eitems[3])) {
        res_ref = *r;
    } else {
        res_ref = m.add_md("!{null, null, null, null}");
        m.lines.push_back("!dx.resources = !{!" + std::to_string(res_ref) + "}");
    }
    std::vector<std::string> res = m.items_of("!" + std::to_string(res_ref));
    if (res.size() < 4) res.resize(4, "null");
    long long srvId = 0;
    {
        auto lst = ListOf(m, res[0]);
        srvId = static_cast<long long>(lst.size());
        long long nid = m.add_md("!{i32 " + std::to_string(lst.size()) +
                                 ", %struct.ByteAddressBuffer* undef, !\"\", i32 " + std::to_string(EMU_SPACE) +
                                 ", i32 1, i32 1, i32 11, i32 0, null}");
        lst.push_back("!" + std::to_string(nid));
        res[0] = "!" + std::to_string(m.add_md("!{" + Join(lst, ", ") + "}"));
    }
    GroupOffsetResult offsetRes = AddGroupOffset(m, res, legacyHandles);
    const std::string& offset_lines = offsetRes.lines;
    m.set_md(res_ref, "!{" + Join(res, ", ") + "}");
    ei.eitems[2] = "!" + std::to_string(sig_id);
    ei.eitems[3] = "!" + std::to_string(res_ref);
    ei.eitems[4] = "!" + std::to_string(m.add_md("!{" + Join(new_props, ", ") + "}"));
    m.set_md(ei.eid, "!{" + Join(ei.eitems, ", ") + "}");
    {
        std::vector<std::string> kept;
        for (const std::string& ln : m.lines)
            if (!StartsWith(ln, "!dx.viewIdState")) kept.push_back(ln);
        m.lines = std::move(kept);
    }

    long long nounwind = AttrGroup(m, "nounwind");
    long long readnone = AttrGroup(m, "nounwind readnone");
    long long readonly = AttrGroup(m, "nounwind readonly");
    EnsureDecl(m, "dx.op.loadInput.i32",
               "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) #" + std::to_string(readnone));
    EnsureDecl(m, "dx.op.rawBufferLoad.i32",
               "declare %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32, %dx.types.Handle, i32, i32, i8, i32) #" +
                   std::to_string(readonly));
    if (legacyHandles) {
        EnsureDecl(m, "dx.op.createHandle",
                   "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #" +
                       std::to_string(readonly));
    } else {
        EnsureDecl(m, "dx.op.createHandleFromBinding",
                   "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) #" +
                       std::to_string(readnone));
        EnsureDecl(m, "dx.op.annotateHandle",
                   "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) #" +
                       std::to_string(readnone));
    }
    {
        static const std::regex re_stvo(R"(@dx\.op\.storeVertexOutput\.(\w+)\()");
        std::set<std::string> tys;
        for (std::sregex_iterator it(ms_ll.begin(), ms_ll.end(), re_stvo), end; it != end; ++it)
            tys.insert((*it)[1].str());
        for (const std::string& ty : tys) {
            std::string llty;
            if (ty == "f32")
                llty = "float";
            else if (ty == "i32")
                llty = "i32";
            else if (ty == "f16")
                llty = "half";
            else if (ty == "i16")
                llty = "i16";
            else
                throw IrError("storeVertexOutput." + ty + " unsupported");
            EnsureDecl(m, "dx.op.storeOutput." + ty,
                       "declare void @dx.op.storeOutput." + ty + "(i32, i32, i32, i8, " + llty + ") #" +
                           std::to_string(nounwind));
        }
    }
    static const std::regex re_drop_decl(R"(^declare .*@dx\.op\.(setMeshOutputCounts|emitIndices|storeVertexOutput))");
    static const std::regex re_drop_tid(
        R"(^declare .*@dx\.op\.(threadIdInGroup|flattenedThreadIdInGroup|groupId|threadId)\.i32)");
    {
        std::vector<std::string> kept;
        for (const std::string& ln : m.lines) {
            if (std::regex_search(ln, re_drop_decl) || std::regex_search(ln, re_drop_tid)) continue;
            kept.push_back(ln);
        }
        m.lines = std::move(kept);
    }

    std::string entry_fn;
    {
        static const std::regex re_fn(R"(@([\w.$]+))");
        std::smatch fm;
        if (!std::regex_search(ei.eitems[0], fm, re_fn)) throw IrError("entry function name invalido");
        entry_fn = fm[1].str();
    }
    const std::string define = "define void @" + entry_fn + "()";

    std::vector<std::string> out;
    std::vector<PendingVsStore> pending;
    bool in_main = false;
    bool nan_sanitized = false;
    int counter = 0;

    auto flush_vs = [&]() {
        if (pending.empty()) return;
        // Saneamiento NaN/Inf (B8): los storeOutput f32 se sanean siempre por
        // componente y, para SV_Position, se calcula un unico i1 = OR de
        // no-finitos de todos los componentes f32 de ese sid en el bloque y se
        // aplica select 0.0f a los 4 (cubre el caso comun en que DXC escribe
        // los 4 componentes en el mismo bloque). Si estuvieran repartidos en
        // bloques distintos, cada uno se sanea al menos por componente.
        std::map<long long, std::map<size_t, std::string>> sanitized;  // sid -> idx -> val
        if (sanitize_nan) {
        for (size_t i = 0; i < pending.size(); ++i) {
            const PendingVsStore& ps = pending[i];
            if (ps.ty != "f32") continue;
            auto nmIt = sigNames.find(ps.sid);
            bool isPos = nmIt != sigNames.end() && nmIt->second == "SV_POSITION";
            if (isPos) {
                if (sanitized.count(ps.sid)) continue;  // ya calculado para todo el sid
                // Recolectar todos los f32 de este sid en el bloque.
                std::vector<size_t> idxs;
                for (size_t k = 0; k < pending.size(); ++k) {
                    if (pending[k].ty == "f32" && pending[k].sid == ps.sid) idxs.push_back(k);
                }
                std::string bad;
                for (size_t k : idxs) {
                    std::string nf = EmitNonFiniteCheck(out, "t", counter, pending[k].val);
                    if (bad.empty()) {
                        bad = nf;
                    } else {
                        std::string n = "%emu.t" + std::to_string(++counter);
                        out.push_back("  " + n + " = or i1 " + bad + ", " + nf);
                        bad = n;
                    }
                }
                for (size_t k : idxs) {
                    std::string s = "%emu.t" + std::to_string(++counter);
                    out.push_back("  " + s + " = select i1 " + bad + ", float 0.000000e+00, float " +
                                  pending[k].val);
                    sanitized[ps.sid][k] = s;
                }
                nan_sanitized = true;
            } else {
                std::string s = EmitSanitizeSingle(out, "t", counter, ps.val);
                sanitized[ps.sid][i] = s;
                nan_sanitized = true;
            }
        }
        }
        // Nota: si dos storeOutput f32 del mismo sid no-SVPosition se repiten, el
        // mapa por idx conserva el valor por indice (no por sid), pero usamos idx.
        for (size_t i = 0; i < pending.size(); ++i) {
            const PendingVsStore& ps = pending[i];
            std::string val = ps.val;
            if (sanitize_nan && ps.ty == "f32") {
                auto it = sanitized.find(ps.sid);
                if (it != sanitized.end()) {
                    auto jt = it->second.find(i);
                    if (jt != it->second.end()) val = jt->second;
                }
            }
            out.push_back("  call void @dx.op.storeOutput." + ps.ty + "(i32 5, i32 " + std::to_string(ps.sid) +
                          ", i32 " + ps.row + ", i8 " + std::to_string(ps.col) + ", " + ps.vty + " " + val + ")");
        }
        pending.clear();
    };

    static const std::regex re_label(R"(^; <label>:(\d+))");
    static const std::regex re_label2(R"(^([\w.$]+):)");
    static const std::regex re_tid(R"(^\s*(%[\w.]+) = call i32 @dx\.op\.(threadIdInGroup|flattenedThreadIdInGroup|groupId|threadId)\.i32\(i32 (\d+)(?:, i32 (\d+))?\)$)");
    static const std::regex re_drop_op(R"(^\s*call void @dx\.op\.(setMeshOutputCounts|emitIndices)\()");
    static const std::regex re_store_vo(
        R"(^\s*call void @dx\.op\.storeVertexOutput\.(\w+)\(i32 171, i32 (\d+), i32 ([^,]+), i8 (\d+), (\w+) ([^,]+), i32 ([^)]+)\)$)");
    static const std::regex re_leftover(
        R"(@dx\.op\.(setMeshOutputCounts|emitIndices|storeVertexOutput)|@dx\.op\.(threadIdInGroup|flattenedThreadIdInGroup|groupId|threadId)\.i32)");

    for (const std::string& origLn : m.lines) {
        if (StartsWith(origLn, define)) {
            in_main = true;
            out.push_back(origLn);
            out.push_back("  %emu.vid = call i32 @dx.op.loadInput.i32(i32 4, i32 0, i32 0, i8 0, i32 undef)");
            const uint64_t mv_u = max_verts > 0 ? static_cast<uint64_t>(max_verts) : 0ull;
            if (mv_u != 0ull && (mv_u & (mv_u - 1ull)) == 0ull) {
                uint64_t tmp = mv_u;
                int sh = 0;
                while ((tmp & 1ull) == 0ull) {
                    tmp >>= 1;
                    ++sh;
                }
                const long long mask = max_verts - 1;
                out.push_back("  %emu.g = lshr i32 %emu.vid, " + std::to_string(sh));
                out.push_back("  %emu.t = and i32 %emu.vid, " + std::to_string(mask));
            } else {
                out.push_back("  %emu.g = udiv i32 %emu.vid, " + std::to_string(max_verts));
                out.push_back("  %emu.gm = mul i32 %emu.g, " + std::to_string(max_verts));
                out.push_back("  %emu.t = sub i32 %emu.vid, %emu.gm");
            }
            if (legacyHandles) {
                out.push_back("  %emu.args = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 " +
                              std::to_string(srvId) + ", i32 1, i1 false)");
            } else {
                out.push_back("  %emu.ha = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind "
                              "{ i32 1, i32 1, i32 " + std::to_string(EMU_SPACE) + ", i8 0 }, i32 1, i1 false)");
                out.push_back("  %emu.args = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %emu.ha, "
                              "%dx.types.ResourceProperties { i32 11, i32 0 })");
            }
            out.push_back("  %emu.d = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle "
                          "%emu.args, i32 0, i32 undef, i8 3, i32 4)");
            out.push_back("  %emu.dimx = extractvalue %dx.types.ResRet.i32 %emu.d, 0");
            out.push_back("  %emu.dimy = extractvalue %dx.types.ResRet.i32 %emu.d, 1");
            out.push_back(
                "  %emu.dm = call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle "
                "%emu.args, i32 16, i32 undef, i8 3, i32 4)");
            out.push_back("  %emu.px = extractvalue %dx.types.ResRet.i32 %emu.dm, 0");
            out.push_back("  %emu.py = extractvalue %dx.types.ResRet.i32 %emu.dm, 1");
            out.push_back("  %emu.hasm = icmp ne i32 %emu.px, 0");
            out.push_back("  br i1 %emu.hasm, label %emu.fdiv, label %emu.sdiv");
            // Ruta rapida de division magica 32-bit (DispatchMesh directo,
            // exacta para 0..=65535).
            out.push_back("emu.fdiv:");
            out.push_back("  %emu.mx = and i32 %emu.px, 1048575");
            out.push_back("  %emu.sx = lshr i32 %emu.px, 20");
            out.push_back("  %emu.gx0 = mul i32 %emu.g, %emu.mx");
            out.push_back("  %emu.qf = lshr i32 %emu.gx0, %emu.sx");
            out.push_back("  %emu.qxm = mul i32 %emu.qf, %emu.dimx");
            out.push_back("  %emu.cxf = sub i32 %emu.g, %emu.qxm");
            out.push_back("  %emu.my = and i32 %emu.py, 1048575");
            out.push_back("  %emu.sy = lshr i32 %emu.py, 20");
            out.push_back("  %emu.qy0 = mul i32 %emu.qf, %emu.my");
            out.push_back("  %emu.czf = lshr i32 %emu.qy0, %emu.sy");
            out.push_back("  %emu.qym = mul i32 %emu.czf, %emu.dimy");
            out.push_back("  %emu.cyf = sub i32 %emu.qf, %emu.qym");
            out.push_back("  br label %emu.djoin");
            // Ruta fallback udiv/urem (ExecuteIndirect escribe solo [nx,ny,nz,0]).
            out.push_back("emu.sdiv:");
            out.push_back("  %emu.cxs = urem i32 %emu.g, %emu.dimx");
            out.push_back("  %emu.qs = udiv i32 %emu.g, %emu.dimx");
            out.push_back("  %emu.cys = urem i32 %emu.qs, %emu.dimy");
            out.push_back("  %emu.czs = udiv i32 %emu.qs, %emu.dimy");
            out.push_back("  br label %emu.djoin");
            out.push_back("emu.djoin:");
            out.push_back("  %emu.cx = phi i32 [ %emu.cxf, %emu.fdiv ], [ %emu.cxs, %emu.sdiv ]");
            out.push_back("  %emu.cy = phi i32 [ %emu.cyf, %emu.fdiv ], [ %emu.cys, %emu.sdiv ]");
            out.push_back("  %emu.cz = phi i32 [ %emu.czf, %emu.fdiv ], [ %emu.czs, %emu.sdiv ]");
            {
                std::stringstream ss(offset_lines);
                std::string line;
                while (std::getline(ss, line)) out.push_back(line);
            }
            out.push_back("  %emu.gx = add i32 %emu.cx, %emu.ox");
            out.push_back("  %emu.gy = add i32 %emu.cy, %emu.oy");
            out.push_back("  %emu.gz = add i32 %emu.cz, %emu.oz");
            out.push_back("  %emu.dx0 = mul i32 %emu.gx, " + std::to_string(nthreads));
            out.push_back("  %emu.dx = add i32 %emu.dx0, %emu.t");
            continue;
        }
        if (in_main && StartsWith(origLn, "}")) {
            flush_vs();
            in_main = false;
            out.push_back(origLn);
            continue;
        }
        if (!in_main) {
            out.push_back(origLn);
            continue;
        }
        std::string trimmed = Trim(origLn);
        if (std::regex_search(origLn, re_label) || std::regex_search(origLn, re_label2) ||
            StartsWith(trimmed, "br ") || StartsWith(trimmed, "switch ") || StartsWith(trimmed, "indirectbr ") ||
            StartsWith(trimmed, "ret") || StartsWith(trimmed, "unreachable")) {
            flush_vs();
        }
        std::string code = origLn;
        if (origLn.find("@dx.op.") != std::string::npos) {
            size_t semi = origLn.find(';');
            code = RTrim(semi == std::string::npos ? origLn : origLn.substr(0, semi));
        }
        std::smatch tm;
        if (std::regex_match(code, tm, re_tid)) {
            std::string lhs = tm[1].str();
            std::string op = tm[2].str();
            int c = tm[4].matched ? std::stoi(tm[4].str()) : 0;
            std::string src;
            if (op == "threadIdInGroup")
                src = (c == 0) ? "%emu.t" : "0";
            else if (op == "flattenedThreadIdInGroup")
                src = (c == 0) ? "%emu.t" : "0";
            else if (op == "groupId")
                src = (c == 0) ? "%emu.gx" : (c == 1) ? "%emu.gy" : "%emu.gz";
            else
                src = (c == 0) ? "%emu.dx" : (c == 1) ? "%emu.gy" : "%emu.gz";
            out.push_back("  " + lhs + " = add i32 " + src + ", 0");
            continue;
        }
        if (std::regex_search(code, re_drop_op)) continue;
        std::smatch sm;
        if (std::regex_match(code, sm, re_store_vo)) {
            PendingVsStore ps;
            ps.ty = sm[1].str();
            ps.sid = std::stoll(sm[2].str());
            ps.row = sm[3].str();
            ps.col = std::stoll(sm[4].str());
            ps.vty = sm[5].str();
            ps.val = sm[6].str();
            pending.push_back(std::move(ps));
            continue;
        }
        if (std::regex_search(code, re_leftover))
            throw IrError("unhandled op form in VS mode: " + Trim(code));
        out.push_back(origLn);
    }
    if (in_main) flush_vs();
    // Redirige los phis originales que referencian el bloque de entrada `%0`
    // hacia `%emu.djoin` (excluyendo los 3 phis propios de `%emu.djoin`).
    bool main_seen = false;
    for (std::string& ln : out) {
        if (StartsWith(ln, define)) {
            main_seen = true;
            continue;
        }
        if (main_seen && !ln.empty() && ln[0] == '}') break;
        if (!main_seen) continue;
        if (ln.find(" = phi ") != std::string::npos) {
            const std::string t = Trim(ln);
            if (StartsWith(t, "%emu.cx =") || StartsWith(t, "%emu.cy =") ||
                StartsWith(t, "%emu.cz ="))
                continue;
            ReplacePhiIncoming(ln, "%0", "%emu.djoin");
        }
    }
    out = DceVsMain(out, define);
    m.lines = DropUnusedDecls(out);
    VsConvertResult outRes;
    outRes.ll = m.text();
    outRes.nan_sanitized = nan_sanitized;
    return outRes;
}

static std::string GenVsPacked(const Meta& meta,
                               const std::map<std::pair<std::string, long long>, const SigElem*>& ms_by_sem,
                               const std::vector<SigElem>& wanted) {
    const long long stride = meta.vertex_bytes;
    if (stride <= 0 || stride % 4 != 0)
        throw IrError("packed vertex_bytes " + std::to_string(stride) + " is not a positive multiple of 4");
    std::vector<std::string> fields, reads;
    for (size_t i = 0; i < wanted.size(); ++i) {
        const SigElem& e = wanted[i];
        if (e.rows != 1 || e.sem_idx.size() != 1)
            throw IrError("array signature element " + e.name + " unsupported");
        const long long si = e.sem_idx[0];
        const bool sv = StartsWith(Upper(e.name), "SV_");
        const std::string sem = (!sv || si != 0) ? (e.name + std::to_string(si)) : e.name;
        const std::string ty = HlslType(e.comp, e.cols);
        const std::string interp = InterpName(e.interp);
        std::string field = "    " + interp + " " + ty + " f" + std::to_string(i) + " : " + sem + ";";
        field = ReplaceAll(field, "     ", "    ");
        fields.push_back(field);
        auto srcIt = ms_by_sem.find({Upper(e.name), si});
        if (srcIt == ms_by_sem.end()) {
            reads.push_back("    o.f" + std::to_string(i) + " = (" + ty +
                            ")0;  // not written by the mesh shader");
            continue;
        }
        const SigElem& me = *srcIt->second;
        auto layIt = meta.layout.find(me.id);
        if (layIt == meta.layout.end())
            throw IrError("array signature element " + e.name + " unsupported");
        const long long off = layIt->second;
        const std::string base = CompTypeName(e.comp);
        const bool compressible = IsCompressibleAttr(me);
        std::vector<std::string> exprs;
        exprs.reserve(static_cast<size_t>(e.cols));
        for (long long k = 0; k < e.cols; ++k) {
            if (compressible) {
                const long long byte = off + 2 * k;
                const long long word = byte / 4;
                const long long shift = ((byte % 4) / 2) * 16;
                exprs.push_back("f16tof32((Emu[vb + " + std::to_string(word) + "] >> " +
                                std::to_string(shift) + ") & 0xFFFF)");
            } else {
                const long long byte = off + 4 * k;
                const long long word = byte / 4;
                const std::string w = "Emu[vb + " + std::to_string(word) + "]";
                if (base == "float" || base == "min16float")
                    exprs.push_back("asfloat(" + w + ")");
                else if (base == "int" || base == "min16int")
                    exprs.push_back("asint(" + w + ")");
                else
                    exprs.push_back(w);
            }
        }
        std::string rhs;
        if (e.cols == 1)
            rhs = exprs[0];
        else
            rhs = ty + "(" + Join(exprs, ", ") + ")";
        reads.push_back("    o.f" + std::to_string(i) + " = (" + ty + ")(" + rhs + ");");
    }
    std::string out;
    out += "// Generated by mesh-hybrid converter (ABI v11, Tier-1 packed).\n";
    out += "StructuredBuffer<uint> Emu : register(t0, space" + std::to_string(EMU_SPACE) + ");\n\n";
    out += "struct VSOut {\n";
    out += Join(fields, "\n");
    out += "\n};\n\n";
    out += "VSOut main(uint vid : SV_VertexID)\n{\n    VSOut o;\n";
    out += "    uint vb = " + std::to_string(meta.idx_region / 4) + " + vid * " +
           std::to_string(stride / 4) + ";\n";
    out += Join(reads, "\n");
    out += "\n\n    return o;\n}\n";
    return out;
}

std::string GenVs(const Meta& meta, const std::vector<SigElem>& ms_outputs, const std::vector<SigElem>* ps_inputs) {
    std::map<std::pair<std::string, long long>, const SigElem*> ms_by_sem;
    for (const SigElem& e : ms_outputs) {
        for (long long si : e.sem_idx) ms_by_sem[{Upper(e.name), si}] = &e;
    }
    auto isAlways = [](const std::string& up) {
        return up == "SV_POSITION" || up == "SV_CULLDISTANCE" || up == "SV_CLIPDISTANCE";
    };
    std::vector<SigElem> wanted;
    if (!ps_inputs) {
        for (const SigElem& e : ms_outputs)
            if (isAlways(Upper(e.name))) wanted.push_back(e);
    } else {
        for (const SigElem& e : *ps_inputs)
            if (!IsSystemGeneratedPsInput(e.name)) wanted.push_back(e);
        std::set<std::string> names;
        for (const SigElem& e : wanted) names.insert(Upper(e.name));
        for (const SigElem& e : ms_outputs) {
            std::string n = Upper(e.name);
            if (isAlways(n) && !names.count(n)) wanted.push_back(e);
        }
    }
    if (meta.packed_attr) {
        return GenVsPacked(meta, ms_by_sem, wanted);
    }
    long long stride = meta.vertex_bytes;
    long long unit = (stride % 16 == 0) ? 16 : (stride % 8 == 0) ? 8 : 4;
    long long n = unit / 4;
    std::set<long long> rows;
    auto comp = [&](long long byte) -> std::string {
        long long r = byte / unit;
        long long lane = (byte % unit) / 4;
        rows.insert(r);
        if (n == 1) return "r" + std::to_string(r);
        static const char* xyzw = "xyzw";
        return "r" + std::to_string(r) + "." + std::string(1, xyzw[lane]);
    };
    std::vector<std::string> fields, reads;
    for (size_t i = 0; i < wanted.size(); ++i) {
        const SigElem& e = wanted[i];
        if (e.rows != 1 || e.sem_idx.size() != 1)
            throw IrError("array signature element " + e.name + " unsupported");
        long long si = e.sem_idx[0];
        bool sv = StartsWith(Upper(e.name), "SV_");
        std::string sem = ((!sv || si != 0) ? (e.name + std::to_string(si)) : e.name);
        std::string ty = HlslType(e.comp, e.cols);
        std::string interp = InterpName(e.interp);
        std::string field = "    " + interp + " " + ty + " f" + std::to_string(i) + " : " + sem + ";";
        field = ReplaceAll(field, "     ", "    ");
        fields.push_back(field);
        auto srcIt = ms_by_sem.find({Upper(e.name), si});
        if (srcIt == ms_by_sem.end()) {
            reads.push_back("    o.f" + std::to_string(i) + " = (" + ty +
                            ")0;  // not written by the mesh shader");
            continue;
        }
        const SigElem& me = *srcIt->second;
        auto layIt = meta.layout.find(me.id);
        if (layIt == meta.layout.end())
            throw IrError("array signature element " + e.name + " unsupported");
        long long off = layIt->second;
        std::vector<std::string> comps;
        for (long long k = 0; k < e.cols; ++k) comps.push_back(comp(off + 4 * k));
        std::string vec = (e.cols == 1) ? comps[0]
                                        : "uint" + std::to_string(e.cols) + "(" + Join(comps, ", ") + ")";
        std::string base = CompTypeName(e.comp);
        std::string expr;
        if (base == "float" || base == "min16float")
            expr = "    o.f" + std::to_string(i) + " = (" + ty + ")asfloat(" + vec + ");";
        else if (base == "int" || base == "min16int")
            expr = "    o.f" + std::to_string(i) + " = (" + ty + ")asint(" + vec + ");";
        else
            expr = "    o.f" + std::to_string(i) + " = (" + ty + ")(" + vec + ");";
        reads.push_back(expr);
    }
    std::string row_ty = (n == 1) ? "uint" : ("uint" + std::to_string(n));
    std::vector<std::string> loads;
    for (long long r : rows)
        loads.push_back("    " + row_ty + " r" + std::to_string(r) + " = Emu[vb + " + std::to_string(r) + "];");
    std::string out;
    out += "// Generated by meshemu converter (ABI v5).\n";
    out += "StructuredBuffer<" + row_ty + "> Emu : register(t0, space" + std::to_string(EMU_SPACE) + ");\n";
    out += "\n";
    out += "struct VSOut {\n";
    out += Join(fields, "\n");
    out += "\n};\n";
    out += "\n";
    out += "VSOut main(uint vid : SV_VertexID)\n";
    out += "{\n";
    out += "    VSOut o;\n";
    out += "    uint vb = " + std::to_string(meta.idx_region / unit) + " + vid * " +
           std::to_string(stride / unit) + ";\n";
    out += Join(loads, "\n");
    out += "\n";
    out += Join(reads, "\n");
    out += "\n";
    out += "    return o;\n";
    out += "}\n";
    return out;
}

std::vector<std::string> CheckLinkage(const std::string& vs_ll_raw, const std::string& ps_ll_raw) {
    std::vector<std::string> problems;
    const std::string vs_ll = StripDebugInfo(vs_ll_raw);
    const std::string ps_ll = StripDebugInfo(ps_ll_raw);
    Module vs(vs_ll);
    EntryInfo vsEi = EntryInfoOf(vs);
    std::vector<SigElem> vouts = ParseSigElements(vs, MdRef(vsEi.sig[1]));
    std::map<std::pair<std::string, std::vector<long long>>, SigElem> map;
    for (const SigElem& e : vouts) map[{Upper(e.name), e.sem_idx}] = e;
    Module ps(ps_ll);
    EntryInfo psEi = EntryInfoOf(ps);
    std::vector<SigElem> pIns = ParseSigElements(ps, MdRef(psEi.sig[0]));
    auto semStr = [](const SigElem& e) {
        std::string s = "[";
        for (size_t i = 0; i < e.sem_idx.size(); ++i) {
            if (i) s += ", ";
            s += std::to_string(e.sem_idx[i]);
        }
        s += "]";
        return s;
    };
    for (const SigElem& e : pIns) {
        if (IsSystemGeneratedPsInput(e.name)) continue;
        auto it = map.find({Upper(e.name), e.sem_idx});
        if (it == map.end()) {
            problems.push_back(e.name + semStr(e) + " missing");
        } else if (it->second.start_row != e.start_row || it->second.start_col != e.start_col) {
            problems.push_back(e.name + semStr(e) + " at " + std::to_string(it->second.start_row) + "." +
                               std::to_string(it->second.start_col) + " vs PS " + std::to_string(e.start_row) +
                               "." + std::to_string(e.start_col));
        }
    }
    return problems;
}

// ---------------------------------------------------------------------------
// Hito 8B (Tier-0): MS -> Direct Pull-VS (paridad con pull_vs.rs)
// ---------------------------------------------------------------------------
namespace {

struct PvsSlotKey {
    long long sig_id = 0;
    long long row = 0;
    long long col = 0;
    std::string ty;
    bool operator<(const PvsSlotKey& o) const {
        if (sig_id != o.sig_id) return sig_id < o.sig_id;
        if (row != o.row) return row < o.row;
        if (col != o.col) return col < o.col;
        return ty < o.ty;
    }
};

struct PvsStoreVo {
    std::string ty;
    long long sig_id = 0;
    std::string row;
    long long col = 0;
    std::string vty;
    std::string val;
    std::string vi;
};

struct PvsGroupBounds {
    std::string lines;
    long long cbv_id = 0;
};

PvsGroupBounds AddGroupBounds(Module& m, std::vector<std::string>& res, bool legacy_handles) {
    EnsureType(m, "%dx.types.Handle", "{ i8* }");
    EnsureType(m, "%dx.types.CBufRet.i32", "{ i32, i32, i32, i32 }");
    EnsureType(m, "%dx.types.ResBind", "{ i32, i32, i32, i8 }");
    EnsureType(m, "%dx.types.ResourceProperties", "{ i32, i32 }");
    EnsureType(m, "%struct.EmuGroupBounds", "{ <6 x i32> }");
    auto lst = ListOf(m, res[2]);
    const long long cbvId = static_cast<long long>(lst.size());
    long long nid = m.add_md("!{i32 " + std::to_string(cbvId) +
                             ", %struct.EmuGroupBounds* undef, !\"\", i32 " + std::to_string(EMU_SPACE) +
                             ", i32 0, i32 1, i32 24, null}");
    lst.push_back("!" + std::to_string(nid));
    res[2] = "!" + std::to_string(m.add_md("!{" + Join(lst, ", ") + "}"));
    long long ro = AttrGroup(m, "nounwind readonly");
    EnsureDecl(m, "dx.op.cbufferLoadLegacy.i32",
               "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) #" +
                   std::to_string(ro));
    std::string out;
    if (legacy_handles) {
        EnsureDecl(m, "dx.op.createHandle",
                   "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #" + std::to_string(ro));
        out += "  %emu.cb = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 " +
               std::to_string(cbvId) + ", i32 0, i1 false)\n";
    } else {
        EnsureDecl(m, "dx.op.createHandleFromBinding",
                   "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) #" +
                       std::to_string(ro));
        EnsureDecl(m, "dx.op.annotateHandle",
                   "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) #" +
                       std::to_string(ro));
        out += "  %emu.hb = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind "
               "{ i32 0, i32 0, i32 " + std::to_string(EMU_SPACE) + ", i8 2 }, i32 0, i1 false)\n";
        out += "  %emu.cb = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %emu.hb, "
               "%dx.types.ResourceProperties { i32 13, i32 24 })\n";
    }
    return {out, cbvId};
}

std::string PvsLlTyOf(const std::string& ty) {
    if (ty == "f32") return "float";
    if (ty == "i32") return "i32";
    if (ty == "f16") return "half";
    if (ty == "i16") return "i16";
    throw IrError("storeVertexOutput." + ty + " unsupported");
}

std::string PvsZeroLit(const std::string& llty) {
    return (llty == "float" || llty == "half") ? "0.000000e+00" : "0";
}

bool PvsIsLocalChar(unsigned char c) {
    return std::isalnum(c) != 0 || c == '_' || c == '.' || c == '$' || c == '-';
}

std::string PvsStripComment(const std::string& s) {
    const size_t semi = s.find(';');
    return Trim((semi == std::string::npos) ? s : s.substr(0, semi));
}

bool PvsParseVsTid(const std::string& code, std::string& outLhs, std::string& outOp, int& outComp) {
    static const std::regex re(
        R"(^\s*(%[\w.$-]+) = call i32 @dx\.op\.(threadIdInGroup|flattenedThreadIdInGroup|groupId|threadId)\.i32\(i32 (\d+)(?:, i32 (\d+))?\)$)");
    std::smatch m;
    if (!std::regex_match(code, m, re)) return false;
    outLhs = m[1].str();
    outOp = m[2].str();
    outComp = m[4].matched ? std::stoi(m[4].str()) : 0;
    return true;
}

bool PvsParseSetCounts(const std::string& code, std::string& outV, std::string& outP) {
    static const std::regex re(R"(^\s*call void @dx\.op\.setMeshOutputCounts\(i32 168, i32 ([^,]+), i32 ([^)]+)\)$)");
    std::smatch m;
    if (!std::regex_match(code, m, re)) return false;
    outV = Trim(m[1].str());
    outP = Trim(m[2].str());
    return true;
}

bool PvsParseEmitIndices(const std::string& code, std::string& outP, std::string& outV0,
                         std::string& outV1, std::string& outV2) {
    static const std::regex re(
        R"(^\s*call void @dx\.op\.emitIndices\(i32 169, i32 ([^,]+), i32 ([^,]+), i32 ([^,]+), i32 ([^)]+)\)$)");
    std::smatch m;
    if (!std::regex_match(code, m, re)) return false;
    outP = Trim(m[1].str());
    outV0 = Trim(m[2].str());
    outV1 = Trim(m[3].str());
    outV2 = Trim(m[4].str());
    return true;
}

bool PvsParseStoreVo(const std::string& code, PvsStoreVo& out) {
    static const std::regex re(
        R"(^\s*call void @dx\.op\.storeVertexOutput\.(\w+)\(i32 171, i32 (\d+), i32 ([^,]+), i8 (\d+), (\w+) ([^,]+), i32 ([^)]+)\)$)");
    std::smatch m;
    if (!std::regex_match(code, m, re)) return false;
    out.ty = m[1].str();
    out.sig_id = std::stoll(m[2].str());
    out.row = Trim(m[3].str());
    out.col = std::stoll(m[4].str());
    out.vty = m[5].str();
    out.val = Trim(m[6].str());
    out.vi = Trim(m[7].str());
    return true;
}

void PvsParseEntryProps(const Module& m, const EntryInfo& ei, long long& outFlags,
                        std::vector<std::string>& outOther, std::vector<std::string>& outMsState) {
    auto propsRef = MdRef(ei.eitems[4]);
    if (!propsRef) throw IrError("no shader flags");
    auto propsOpt = Module::MdItems(m.md_at(*propsRef));
    if (!propsOpt) throw IrError("no shader flags");
    outFlags = 0;
    outOther.clear();
    outMsState.clear();
    for (size_t i = 0; i + 1 < propsOpt->size(); i += 2) {
        const long long t = ParseInt((*propsOpt)[i]);
        if (t == 9) {
            auto r = MdRef((*propsOpt)[i + 1]);
            if (!r) throw IrError("invalid mesh state reference");
            auto st = Module::MdItems(m.md_at(*r));
            if (!st) throw IrError("invalid mesh state tuple");
            outMsState = *st;
        } else if (t == 0) {
            outFlags = ParseInt((*propsOpt)[i + 1]);
        } else {
            outOther.push_back((*propsOpt)[i]);
            outOther.push_back((*propsOpt)[i + 1]);
        }
    }
}

void PvsParseMsState(const Module& m, const std::vector<std::string>& st,
                     std::vector<long long>& outDims, long long& outMaxVerts,
                     long long& outMaxPrims, long long& outTopoRaw) {
    if (st.size() < 4) throw IrError("mesh shader state incomplete");
    auto dimsRef = MdRef(st[0]);
    if (!dimsRef) throw IrError("invalid numthreads reference");
    auto dimsOpt = Module::MdItems(m.md_at(*dimsRef));
    if (!dimsOpt) throw IrError("invalid numthreads tuple");
    outDims.clear();
    for (const auto& x : *dimsOpt) outDims.push_back(ParseInt(x));
    while (outDims.size() < 3) outDims.push_back(1);
    outMaxVerts = ParseInt(st[1]);
    outMaxPrims = ParseInt(st[2]);
    outTopoRaw = ParseInt(st[3]);
}

std::string PvsEntryFnName(const std::string& item0) {
    static const std::regex re_fn(R"(@([\w.$]+))");
    std::smatch fm;
    if (!std::regex_search(item0, fm, re_fn)) throw IrError("entry function name invalid");
    return fm[1].str();
}

std::pair<size_t, size_t> PvsEntryBodyRange(const Module& m, const std::string& fnName) {
    const std::string define = "define void @" + fnName + "()";
    size_t start = m.lines.size();
    for (size_t i = 0; i < m.lines.size(); ++i) {
        if (StartsWith(m.lines[i], define)) {
            start = i;
            break;
        }
    }
    if (start >= m.lines.size()) throw IrError("entry function definition not found");
    size_t end = m.lines.size();
    for (size_t i = start; i < m.lines.size(); ++i) {
        if (StartsWith(m.lines[i], "}")) {
            end = i;
            break;
        }
    }
    if (end >= m.lines.size()) throw IrError("entry function end not found");
    return {start, end};
}

PullVsEligibility PvsIneligible(PullVsEligibility e, const std::string& msg) {
    e.eligible = false;
    e.blocker = msg;
    return e;
}

std::vector<std::string> PvsNormalizeQuotedLabels(std::vector<std::string> bodySrc) {
    // IDxcCompiler3::Disassemble preserves MSVC-mangled quoted basic-block
    // labels such as `"\01?GetVertexIndex@@YAIUMeshlet@@I@Z.exit":`. Map them
    // to deterministic unquoted identifiers (`pvslbl0`, `pvslbl1`, ...) so
    // cloning, slicing, CFG pruning, and phi rewriting handle them identically.
    std::map<std::string, std::string> labelMap;
    auto internLabel = [&](const std::string& inner) -> std::string {
        auto it = labelMap.find(inner);
        if (it != labelMap.end()) return it->second;
        std::string id = "pvslbl" + std::to_string(labelMap.size());
        labelMap.emplace(inner, id);
        return id;
    };
    // Pass 1: collect quoted label definitions.
    for (const auto& raw : bodySrc) {
        if (raw.size() >= 3 && raw[0] == '"') {
            size_t endQ = 1;
            while (endQ < raw.size() && raw[endQ] != '"') {
                if (raw[endQ] == '\\' && endQ + 1 < raw.size()) endQ += 2;
                else ++endQ;
            }
            if (endQ < raw.size() && endQ + 1 < raw.size() && raw[endQ + 1] == ':') {
                internLabel(raw.substr(1, endQ - 1));
            }
        }
    }
    if (labelMap.empty()) return bodySrc;
    // Pass 2: rewrite label definitions and `%"..."` references.
    for (auto& ln : bodySrc) {
        if (ln.size() >= 3 && ln[0] == '"') {
            size_t endQ = 1;
            while (endQ < ln.size() && ln[endQ] != '"') {
                if (ln[endQ] == '\\' && endQ + 1 < ln.size()) endQ += 2;
                else ++endQ;
            }
            if (endQ < ln.size() && endQ + 1 < ln.size() && ln[endQ + 1] == ':') {
                const std::string inner = ln.substr(1, endQ - 1);
                auto it = labelMap.find(inner);
                if (it != labelMap.end()) {
                    ln = it->second + ln.substr(endQ + 1);
                }
            }
        }
        size_t pos = 0;
        while ((pos = ln.find("%\"", pos)) != std::string::npos) {
            size_t endQ = pos + 2;
            while (endQ < ln.size() && ln[endQ] != '"') {
                if (ln[endQ] == '\\' && endQ + 1 < ln.size()) endQ += 2;
                else ++endQ;
            }
            if (endQ < ln.size()) {
                const std::string inner = ln.substr(pos + 2, endQ - (pos + 2));
                auto it = labelMap.find(inner);
                if (it != labelMap.end()) {
                    const std::string repl = "%" + it->second;
                    ln.replace(pos, endQ + 1 - pos, repl);
                    pos += repl.size();
                    continue;
                }
            }
            pos = endQ + 1;
        }
    }
    return bodySrc;
}

PullVsEligibility AnalyzePullVsEligibilityClean(const std::string& ms_ll) {
    Module m(ms_ll);
    ShaderKind sk = ShaderKindOf(m);
    if (sk.kind != "ms") return PvsIneligible({}, "not a mesh shader (" + sk.kind + ")");
    if (sk.major < 6 || (sk.major == 6 && sk.minor < 5))
        return PvsIneligible({}, "mesh shader below SM 6.5");
    EntryInfo ei = EntryInfoOf(m);
    long long flags = 0;
    std::vector<std::string> otherProps, st;
    PvsParseEntryProps(m, ei, flags, otherProps, st);
    (void)flags;
    std::vector<long long> dims;
    long long maxVerts = 0, maxPrims = 0, topoRaw = 0;
    PvsParseMsState(m, st, dims, maxVerts, maxPrims, topoRaw);
    const long long nthreads = dims[0] * dims[1] * dims[2];
    PullVsEligibility base;
    base.max_verts = maxVerts;
    base.max_prims = maxPrims;
    base.nthreads = nthreads;

    if (dims[1] != 1 || dims[2] != 1) {
        return PvsIneligible(base, "numthreads [" + std::to_string(dims[0]) + ", " +
                                       std::to_string(dims[1]) + ", " + std::to_string(dims[2]) + "]");
    }
    if (nthreads <= 0) return PvsIneligible(base, "invalid numthreads");
    if (maxVerts <= 0 || maxPrims <= 0) return PvsIneligible(base, "invalid mesh output limits");
    if (maxVerts > nthreads || maxPrims > nthreads)
        return PvsIneligible(base, "max_verts/max_prims exceed numthreads");
    if (topoRaw != 2) return PvsIneligible(base, "non-triangle output topology");
    if (ei.sig.size() > 2 && ei.sig[2] != "null") return PvsIneligible(base, "per-primitive outputs");
    auto outputs = ParseSigElements(m, MdRef(ei.sig[1]));
    bool hasPos = false;
    for (const auto& e : outputs) {
        if (Upper(e.name) == "SV_POSITION") {
            hasPos = true;
            break;
        }
    }
    if (!hasPos) return PvsIneligible(base, "SV_Position output missing");
    if (ms_ll.find("addrspace(3)") != std::string::npos) return PvsIneligible(base, "groupshared memory");
    if (ms_ll.find("@dx.op.barrier") != std::string::npos ||
        ms_ll.find("@dx.op.wave") != std::string::npos ||
        ms_ll.find("@dx.op.quad") != std::string::npos)
        return PvsIneligible(base, "barrier or wave/quad op");
    if (ms_ll.find("@dx.op.bufferStore") != std::string::npos ||
        ms_ll.find("@dx.op.rawBufferStore") != std::string::npos ||
        ms_ll.find("@dx.op.textureStore") != std::string::npos ||
        ms_ll.find("@dx.op.atomic") != std::string::npos ||
        ms_ll.find("@dx.op.bufferUpdateCounter") != std::string::npos)
        return PvsIneligible(base, "UAV writes");
    if (ms_ll.find("@dx.op.getMeshPayload") != std::string::npos) return PvsIneligible(base, "payload");
    if (ms_ll.find("@dx.op.storePrimitiveOutput") != std::string::npos)
        return PvsIneligible(base, "storePrimitiveOutput");

    const std::string fnName = PvsEntryFnName(ei.eitems[0]);
    const auto [start, end] = PvsEntryBodyRange(m, fnName);
    std::vector<std::string> body(m.lines.begin() + static_cast<std::ptrdiff_t>(start + 1),
                                  m.lines.begin() + static_cast<std::ptrdiff_t>(end));
    body = PvsNormalizeQuotedLabels(std::move(body));

    size_t retCount = 0;
    for (const auto& ln : body) {
        if (StartsWith(PvsStripComment(ln), "ret")) ++retCount;
    }
    if (retCount != 1) return PvsIneligible(base, "multiple or missing ret");

    std::set<std::string> tidSsas;
    size_t setCounts = 0, emitCount = 0, voCount = 0;
    std::optional<std::string> emitP;
    std::vector<std::string> voVis;
    for (const auto& rawLn : body) {
        const std::string code = PvsStripComment(rawLn);
        if (code.empty()) continue;
        std::string lhs, op;
        int comp = 0;
        if (PvsParseVsTid(code, lhs, op, comp)) {
            if ((op == "threadIdInGroup" || op == "flattenedThreadIdInGroup" || op == "threadId") &&
                comp == 0) {
                tidSsas.insert(lhs);
            }
            continue;
        }
        if (code.find("@dx.op.setMeshOutputCounts") != std::string::npos) {
            std::string v, p;
            if (!PvsParseSetCounts(code, v, p)) throw IrError("unhandled mesh op form: " + code);
            ++setCounts;
        } else if (code.find("@dx.op.emitIndices") != std::string::npos) {
            std::string p, v0, v1, v2;
            if (!PvsParseEmitIndices(code, p, v0, v1, v2)) throw IrError("unhandled mesh op form: " + code);
            ++emitCount;
            emitP = p;
        } else if (code.find("@dx.op.storeVertexOutput") != std::string::npos) {
            PvsStoreVo sv;
            if (!PvsParseStoreVo(code, sv)) throw IrError("unhandled mesh op form: " + code);
            if (!IsIntegerLiteral(sv.row)) return PvsIneligible(base, "dynamic vertex output row");
            if (sv.ty != "f32" && sv.ty != "i32" && sv.ty != "f16" && sv.ty != "i16")
                return PvsIneligible(base, "unsupported storeVertexOutput type " + sv.ty);
            ++voCount;
            voVis.push_back(sv.vi);
        }
        if (code.find("@dx.op.threadIdInGroup") != std::string::npos ||
            code.find("@dx.op.flattenedThreadIdInGroup") != std::string::npos ||
            code.find("@dx.op.groupId.i32") != std::string::npos ||
            code.find("@dx.op.threadId.i32") != std::string::npos) {
            throw IrError("unhandled mesh op form: " + code);
        }
    }
    static const std::regex re_counts(R"(@dx\.op\.setMeshOutputCounts\()");
    if (setCounts != 1 || !CallPostDominates(body, re_counts))
        return PvsIneligible(base, "setMeshOutputCounts must appear once and post-dominate entry");
    if (emitCount != 1 || !emitP) return PvsIneligible(base, "emitIndices must appear once");
    if (!tidSsas.count(*emitP)) return PvsIneligible(base, "emitIndices not indexed by thread id");
    if (voCount == 0) return PvsIneligible(base, "no vertex outputs written");
    for (const auto& vi : voVis) {
        if (vi != *emitP) return PvsIneligible(base, "vertex outputs not indexed by the thread id");
    }
    base.eligible = true;
    return base;
}

std::set<std::string> PvsCollectTypeNames(const std::vector<std::string>& lines) {
    std::set<std::string> set;
    for (const auto& ln : lines) {
        if (!StartsWith(ln, "%")) continue;
        const size_t pos = ln.find(" = type ");
        if (pos != std::string::npos) {
            const std::string name = Trim(ln.substr(0, pos));
            if (!name.empty()) set.insert(name);
        }
    }
    return set;
}

std::string PvsRenameLocals(const std::string& line, const std::string& prefix,
                            const std::set<std::string>& typeNames) {
    std::string out;
    out.reserve(line.size() + 16);
    size_t i = 0;
    while (i < line.size()) {
        const unsigned char c = static_cast<unsigned char>(line[i]);
        if (c == '"') {
            out.push_back('"');
            ++i;
            while (i < line.size()) {
                const char ch = line[i++];
                out.push_back(ch);
                if (ch == '"') break;
                if (ch == '\\' && i < line.size()) out.push_back(line[i++]);
            }
            continue;
        }
        if (c == '%') {
            const size_t start = i;
            if (i + 1 < line.size() && line[i + 1] == '"') {
                size_t j = i + 2;
                while (j < line.size() && line[j] != '"') ++j;
                if (j < line.size()) ++j;
                out.append(line, start, j - start);
                i = j;
                continue;
            }
            size_t j = i + 1;
            while (j < line.size() && PvsIsLocalChar(static_cast<unsigned char>(line[j]))) ++j;
            if (j == i + 1) {
                out.push_back('%');
                ++i;
                continue;
            }
            const std::string tok = line.substr(start, j - start);
            if (typeNames.count(tok)) {
                out += tok;
            } else {
                out.push_back('%');
                out += prefix;
                out.push_back('.');
                out.append(tok, 1, tok.size() - 1);
            }
            i = j;
            continue;
        }
        out.push_back(line[i++]);
    }
    return out;
}

struct PvsPhiEntry {
    std::string value;
    std::string block;
};

struct PvsInstr {
    std::string raw;
    std::optional<std::string> def;
    std::vector<std::string> uses;
    std::optional<std::string> phiHeader;
    std::optional<std::vector<PvsPhiEntry>> phiEntries;
    bool isRoot = false;
};

struct PvsTerm {
    enum Kind { kBrUncond, kBrCond, kRaw } kind = kBrUncond;
    std::string cond;
    std::string t;
    std::string f;
    std::string raw;
    std::vector<std::string> uses;
    std::vector<std::string> rawTargets;

    std::vector<std::string> Targets() const {
        if (kind == kBrUncond) return {t};
        if (kind == kBrCond) return {t, f};
        return rawTargets;
    }
    std::optional<std::string> FirstTarget() const {
        if (kind == kBrUncond || kind == kBrCond) return t;
        return std::nullopt;
    }
};

struct PvsBlock {
    std::string label;
    std::vector<PvsInstr> instrs;
    PvsTerm term;
};

bool PvsIsLocalToken(const std::string& tok, const std::string& marker) {
    const std::string t = Trim(tok);
    if (!StartsWith(t, marker) || t.size() <= marker.size()) return false;
    for (size_t i = marker.size(); i < t.size(); ++i) {
        if (!PvsIsLocalChar(static_cast<unsigned char>(t[i]))) return false;
    }
    return true;
}

bool PvsPrecededByLabel(const std::string& line, size_t pos) {
    size_t k = pos;
    while (k > 0 && (line[k - 1] == ' ' || line[k - 1] == '\t')) --k;
    return k >= 5 && line.compare(k - 5, 5, "label") == 0;
}

struct PvsTokenSpan {
    size_t start = 0;
    size_t end = 0;
    std::string tok;
};

std::vector<PvsTokenSpan> PvsScanLocalTokens(const std::string& line, const std::string& marker,
                                             bool skipLabelTargets) {
    std::vector<PvsTokenSpan> out;
    size_t i = 0;
    bool inQuote = false;
    while (i < line.size()) {
        const unsigned char c = static_cast<unsigned char>(line[i]);
        if (inQuote) {
            if (c == '\\' && i + 1 < line.size()) {
                i += 2;
                continue;
            }
            if (c == '"') inQuote = false;
            ++i;
            continue;
        }
        if (c == '"') {
            inQuote = true;
            ++i;
            continue;
        }
        if (c == '%') {
            const size_t start = i;
            if (i + 1 < line.size() && line[i + 1] == '"') {
                size_t j = i + 2;
                while (j < line.size() && line[j] != '"') ++j;
                if (j < line.size()) ++j;
                i = j;
                continue;
            }
            size_t j = i + 1;
            while (j < line.size() && PvsIsLocalChar(static_cast<unsigned char>(line[j]))) ++j;
            if (j == i + 1) {
                ++i;
                continue;
            }
            std::string tok = line.substr(start, j - start);
            if (StartsWith(tok, marker) && !(skipLabelTargets && PvsPrecededByLabel(line, start))) {
                out.push_back({start, j, std::move(tok)});
            }
            i = j;
            continue;
        }
        ++i;
    }
    return out;
}

bool PvsLinesUseEmuToken(const std::vector<std::string>& lines, const std::string& token) {
    for (const auto& ln : lines) {
        for (const auto& sp : PvsScanLocalTokens(ln, "%emu.", false)) {
            if (sp.tok == token) return true;
        }
    }
    return false;
}

std::string PvsReplaceLocals(const std::string& line, const std::map<std::string, std::string>& subst,
                             const std::string& marker, bool skipLabelTargets) {
    if (subst.empty()) return line;
    auto tokens = PvsScanLocalTokens(line, marker, skipLabelTargets);
    if (tokens.empty()) return line;
    std::string out;
    out.reserve(line.size());
    size_t last = 0;
    for (const auto& sp : tokens) {
        out.append(line, last, sp.start - last);
        auto it = subst.find(sp.tok);
        out += (it != subst.end()) ? it->second : sp.tok;
        last = sp.end;
    }
    out.append(line, last, line.size() - last);
    return out;
}

std::optional<std::pair<std::string, size_t>> PvsParseDef(const std::string& line,
                                                          const std::string& marker) {
    if (!StartsWith(line, marker)) return std::nullopt;
    size_t j = 1;
    while (j < line.size() && PvsIsLocalChar(static_cast<unsigned char>(line[j]))) ++j;
    std::string tok = line.substr(0, j);
    size_t k = j;
    while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
    if (k >= line.size() || line[k] != '=' || (k + 1 < line.size() && line[k + 1] == '='))
        return std::nullopt;
    return std::make_pair(std::move(tok), k);
}

bool PvsHasUnknownCall(const std::string& line) {
    const size_t pos = line.find("call ");
    if (pos == std::string::npos) return false;
    const size_t at = line.find('@', pos + 5);
    if (at == std::string::npos) return true;
    size_t j = at + 1;
    while (j < line.size() && PvsIsLocalChar(static_cast<unsigned char>(line[j]))) ++j;
    const std::string name = line.substr(at + 1, j - (at + 1));
    return !StartsWith(name, "dx.op.");
}

std::vector<std::string> PvsScanLabelTargets(const std::string& text) {
    std::vector<std::string> out;
    size_t pos = 0;
    while ((pos = text.find("label %", pos)) != std::string::npos) {
        const size_t start = pos + 7;
        size_t j = start;
        while (j < text.size() && PvsIsLocalChar(static_cast<unsigned char>(text[j]))) ++j;
        if (j > start) out.push_back(text.substr(start, j - start));
        pos = j;
    }
    return out;
}

bool PvsIsTerminatorLine(const std::string& t) {
    return StartsWith(t, "unreachable") || StartsWith(t, "br ") || StartsWith(t, "switch ") ||
           StartsWith(t, "indirectbr ") || StartsWith(t, "ret ") || t == "ret";
}

PvsTerm PvsParseTerminator(const std::string& line, const std::string& marker) {
    const std::string t = Trim(line);
    if (StartsWith(t, "br ")) {
        const std::string body = Trim(t.substr(3));
        if (StartsWith(body, "label ")) {
            const std::string rest = Trim(body.substr(6));
            if (rest.empty() || rest[0] != '%') throw IrError("unhandled branch form: " + t);
            std::string target;
            for (size_t i = 1; i < rest.size() && !std::isspace(static_cast<unsigned char>(rest[i])); ++i)
                target.push_back(rest[i]);
            if (target.empty()) throw IrError("unhandled branch form: " + t);
            PvsTerm pt;
            pt.kind = PvsTerm::kBrUncond;
            pt.t = std::move(target);
            return pt;
        }
        if (StartsWith(body, "i1 ")) {
            const std::string rest = body.substr(3);
            std::vector<std::string> parts;
            size_t start = 0;
            while (true) {
                const size_t comma = rest.find(',', start);
                if (comma == std::string::npos) {
                    parts.push_back(Trim(rest.substr(start)));
                    break;
                }
                parts.push_back(Trim(rest.substr(start, comma - start)));
                start = comma + 1;
            }
            if (parts.size() == 3 && StartsWith(parts[1], "label ") && StartsWith(parts[2], "label ")) {
                const std::string l1 = Trim(parts[1].substr(6));
                const std::string l2 = Trim(parts[2].substr(6));
                if (l1.empty() || l1[0] != '%' || l2.empty() || l2[0] != '%')
                    throw IrError("unhandled branch form: " + t);
                PvsTerm pt;
                pt.kind = PvsTerm::kBrCond;
                pt.cond = parts[0];
                pt.t = l1.substr(1);
                pt.f = l2.substr(1);
                return pt;
            }
        }
        throw IrError("unhandled branch form: " + t);
    }
    if (StartsWith(t, "switch ") || StartsWith(t, "indirectbr ")) {
        PvsTerm pt;
        pt.kind = PvsTerm::kRaw;
        pt.raw = t;
        pt.rawTargets = PvsScanLabelTargets(t);
        for (const auto& sp : PvsScanLocalTokens(t, marker, true)) pt.uses.push_back(sp.tok);
        return pt;
    }
    if (StartsWith(t, "unreachable")) {
        PvsTerm pt;
        pt.kind = PvsTerm::kRaw;
        pt.raw = t;
        return pt;
    }
    if (StartsWith(t, "ret")) throw IrError("unconverted ret in pass body: " + t);
    throw IrError("unsupported terminator in pass body: " + t);
}

bool PvsParsePhi(const std::string& line, std::string& outHeader, std::vector<PvsPhiEntry>& outEntries) {
    const size_t pos = line.find(" = phi ");
    if (pos == std::string::npos) return false;
    const size_t bracket = line.find('[');
    if (bracket == std::string::npos || bracket < pos) return false;
    outHeader = line.substr(0, bracket);
    while (!outHeader.empty() && (outHeader.back() == ' ' || outHeader.back() == '\t')) outHeader.pop_back();
    outEntries.clear();
    size_t i = bracket;
    while (i < line.size()) {
        if (line[i] == '[') {
            const size_t start = i + 1;
            size_t depth = 1;
            size_t j = start;
            while (j < line.size()) {
                if (line[j] == '[') ++depth;
                else if (line[j] == ']') {
                    --depth;
                    if (depth == 0) break;
                }
                ++j;
            }
            if (j >= line.size()) throw IrError("malformed phi: " + line);
            const std::string inner = line.substr(start, j - start);
            const size_t comma = inner.rfind(',');
            if (comma == std::string::npos) throw IrError("malformed phi entry: " + line);
            std::string val = Trim(inner.substr(0, comma));
            std::string blkRaw = Trim(inner.substr(comma + 1));
            if (val.empty() || blkRaw.empty() || blkRaw[0] != '%') throw IrError("malformed phi: " + line);
            std::string blk = blkRaw.substr(1);
            if (blk.empty()) throw IrError("malformed phi block: " + line);
            outEntries.push_back({std::move(val), std::move(blk)});
            i = j + 1;
        } else {
            ++i;
        }
    }
    if (outEntries.empty()) throw IrError("phi without entries: " + line);
    return true;
}

std::optional<std::string> PvsPassLabelOf(const std::string& t, const std::string& labelPrefix) {
    if (t.empty() || t.back() != ':') return std::nullopt;
    const std::string name = t.substr(0, t.size() - 1);
    if (StartsWith(name, labelPrefix) && name.size() > labelPrefix.size()) {
        for (char c : name) {
            if (std::isspace(static_cast<unsigned char>(c))) return std::nullopt;
        }
        return name;
    }
    return std::nullopt;
}

std::vector<PvsBlock> PvsParsePassBody(const std::vector<std::string>& lines, const std::string& prefix,
                                       const std::string& exitLabel) {
    const std::string marker = "%" + prefix + ".";
    const std::string labelPrefix = prefix + ".";
    std::vector<PvsBlock> blocks;
    std::optional<std::string> curLabel;
    std::vector<PvsInstr> curInstrs;
    std::optional<PvsTerm> curTerm;
    std::set<std::string> seenLabels;

    for (const auto& raw : lines) {
        const std::string t = Trim(raw);
        if (t.empty()) continue;
        if (auto lbl = PvsPassLabelOf(t, labelPrefix)) {
            if (curLabel) {
                if (!curTerm) throw IrError("pass block " + *curLabel + " missing terminator");
                blocks.push_back({std::move(*curLabel), std::move(curInstrs), std::move(*curTerm)});
                curInstrs.clear();
                curTerm.reset();
            } else if (!curInstrs.empty()) {
                throw IrError("instruction before first pass label");
            }
            if (!seenLabels.insert(*lbl).second) throw IrError("duplicate pass label " + *lbl);
            curLabel = std::move(*lbl);
            continue;
        }
        if (!curLabel) throw IrError("instruction before first pass label");
        if (curTerm) throw IrError("instruction after terminator in " + *curLabel);
        if (PvsIsTerminatorLine(t)) {
            curTerm = PvsParseTerminator(t, marker);
            continue;
        }
        PvsInstr ins;
        ins.raw = t;
        auto defInfo = PvsParseDef(t, marker);
        if (defInfo) {
            ins.def = defInfo->first;
            ins.isRoot = PvsHasUnknownCall(t);
        } else {
            ins.isRoot = true;
        }
        std::string phiH;
        std::vector<PvsPhiEntry> phiE;
        if (PvsParsePhi(t, phiH, phiE)) {
            ins.phiHeader = std::move(phiH);
            ins.phiEntries = std::move(phiE);
        } else if (defInfo) {
            for (const auto& sp : PvsScanLocalTokens(t.substr(defInfo->second + 1), marker, false))
                ins.uses.push_back(sp.tok);
        } else {
            for (const auto& sp : PvsScanLocalTokens(t, marker, false)) ins.uses.push_back(sp.tok);
        }
        curInstrs.push_back(std::move(ins));
    }
    if (curLabel) {
        if (!curTerm) throw IrError("pass block " + *curLabel + " missing terminator");
        blocks.push_back({std::move(*curLabel), std::move(curInstrs), std::move(*curTerm)});
    }
    if (blocks.empty()) throw IrError("empty pass body");
    for (const auto& b : blocks) {
        for (const auto& tgt : b.term.Targets()) {
            if (tgt != exitLabel && !seenLabels.count(tgt))
                throw IrError("pass branch target without label: " + tgt);
        }
    }
    return blocks;
}

struct PvsCfgCtx {
    const std::vector<PvsBlock>& blocks;
    const std::map<std::string, size_t>& index;
    const std::string& exitLabel;
    const std::vector<bool>& keep;
    const std::vector<bool>& bypass;

    std::string Resolve(const std::string& target) const {
        std::string cur = target;
        std::set<size_t> seen;
        while (true) {
            if (cur == exitLabel) return cur;
            auto it = index.find(cur);
            if (it == index.end()) return exitLabel;
            const size_t bi = it->second;
            if (bypass[bi]) {
                if (!seen.insert(bi).second) return exitLabel;
                auto next = blocks[bi].term.FirstTarget();
                if (!next) return exitLabel;
                cur = *next;
                continue;
            }
            if (keep[bi]) return cur;
            return exitLabel;
        }
    }
};

std::vector<std::vector<bool>> PvsComputeLive(const PvsCfgCtx& cfg,
                                              const std::map<std::string, std::pair<size_t, size_t>>& defMap,
                                              const std::string& marker,
                                              const std::vector<std::string>& valueRoots) {
    std::vector<std::vector<bool>> live(cfg.blocks.size());
    for (size_t bi = 0; bi < cfg.blocks.size(); ++bi) live[bi].assign(cfg.blocks[bi].instrs.size(), false);
    std::vector<std::pair<size_t, size_t>> instrWork;
    std::vector<std::string> valueWork;

    for (const auto& r : valueRoots) {
        const std::string t = Trim(r);
        if (PvsIsLocalToken(t, marker)) valueWork.push_back(t);
    }
    for (size_t bi = 0; bi < cfg.blocks.size(); ++bi) {
        const auto& b = cfg.blocks[bi];
        for (size_t ii = 0; ii < b.instrs.size(); ++ii) {
            if (b.instrs[ii].isRoot) instrWork.push_back({bi, ii});
        }
        if (cfg.keep[bi]) {
            if (b.term.kind == PvsTerm::kBrCond) {
                if (cfg.Resolve(b.term.t) != cfg.Resolve(b.term.f) && PvsIsLocalToken(b.term.cond, marker)) {
                    valueWork.push_back(Trim(b.term.cond));
                }
            } else if (b.term.kind == PvsTerm::kRaw) {
                for (const auto& u : b.term.uses) valueWork.push_back(u);
            }
        }
    }
    while (true) {
        while (!instrWork.empty()) {
            const auto [bi, ii] = instrWork.back();
            instrWork.pop_back();
            if (live[bi][ii]) continue;
            live[bi][ii] = true;
            const auto& ins = cfg.blocks[bi].instrs[ii];
            if (ins.phiEntries) {
                for (const auto& e : *ins.phiEntries) {
                    if (PvsIsLocalToken(e.value, marker)) {
                        auto it = cfg.index.find(e.block);
                        if (it != cfg.index.end() && cfg.keep[it->second]) {
                            valueWork.push_back(Trim(e.value));
                        }
                    }
                }
            } else {
                for (const auto& u : ins.uses) valueWork.push_back(u);
            }
        }
        if (valueWork.empty()) break;
        const std::string val = std::move(valueWork.back());
        valueWork.pop_back();
        auto dit = defMap.find(val);
        if (dit != defMap.end() && !live[dit->second.first][dit->second.second]) {
            instrWork.push_back(dit->second);
        }
    }
    return live;
}

std::vector<PvsPhiEntry> PvsFilterPhiEntries(const std::vector<PvsPhiEntry>& entries,
                                             const std::vector<bool>& keep,
                                             const std::map<std::string, size_t>& index) {
    std::vector<PvsPhiEntry> out;
    for (const auto& e : entries) {
        auto it = index.find(e.block);
        if (it != index.end() && keep[it->second]) out.push_back(e);
    }
    return out;
}

bool PvsBlockHasLivePhi(size_t bi, const std::vector<PvsBlock>& blocks,
                        const std::vector<std::vector<bool>>& live) {
    for (size_t ii = 0; ii < blocks[bi].instrs.size(); ++ii) {
        if (blocks[bi].instrs[ii].phiEntries && live[bi][ii]) return true;
    }
    return false;
}

std::string PvsRemapLabelTargets(const std::string& text, const PvsCfgCtx& cfg) {
    std::string out;
    out.reserve(text.size() + 8);
    size_t i = 0;
    while (i < text.size()) {
        const bool isLabelKw =
            text.compare(i, 5, "label") == 0 &&
            (i == 0 || !PvsIsLocalChar(static_cast<unsigned char>(text[i - 1]))) &&
            (i + 5 >= text.size() || text[i + 5] == ' ' || text[i + 5] == '\t');
        if (isLabelKw) {
            out += "label";
            i += 5;
            while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) out.push_back(text[i++]);
            if (i < text.size() && text[i] == '%') {
                const size_t start = i + 1;
                size_t j = start;
                while (j < text.size() && PvsIsLocalChar(static_cast<unsigned char>(text[j]))) ++j;
                const std::string lbl = text.substr(start, j - start);
                out.push_back('%');
                out += cfg.Resolve(lbl);
                i = j;
            }
            continue;
        }
        out.push_back(text[i++]);
    }
    return out;
}

std::string PvsEmitTerminator(const PvsTerm& term, const PvsCfgCtx& cfg, const std::string& marker,
                              const std::map<std::string, std::string>& subst) {
    if (term.kind == PvsTerm::kBrUncond) return "br label %" + cfg.Resolve(term.t);
    if (term.kind == PvsTerm::kBrCond) {
        const std::string e1 = cfg.Resolve(term.t);
        const std::string e2 = cfg.Resolve(term.f);
        if (e1 == e2) return "br label %" + e1;
        return "br i1 " + PvsReplaceLocals(Trim(term.cond), subst, marker, false) +
               ", label %" + e1 + ", label %" + e2;
    }
    return PvsReplaceLocals(PvsRemapLabelTargets(term.raw, cfg), subst, marker, true);
}

std::optional<std::string> PvsResolvePhiCandidate(const std::string& key,
                                                  const std::map<std::string, std::string>& cands) {
    std::string cur = key;
    std::set<std::string> seen;
    while (true) {
        if (!seen.insert(cur).second) return std::nullopt;
        auto it = cands.find(cur);
        if (it == cands.end()) return std::nullopt;
        const std::string trimmed = Trim(it->second);
        if (cands.count(trimmed)) cur = trimmed;
        else return trimmed;
    }
}

std::pair<std::vector<std::string>, std::vector<std::string>> PvsPrunePassBody(
    const std::vector<std::string>& lines, const std::string& prefix, bool passA,
    const std::vector<std::string>& valueRoots) {
    const std::string exitLabel = passA ? "emu.pass_b" : "emu.done";
    const std::string marker = "%" + prefix + ".";
    auto blocks = PvsParsePassBody(lines, prefix, exitLabel);
    const size_t n = blocks.size();
    std::map<std::string, size_t> index;
    for (size_t bi = 0; bi < n; ++bi) {
        if (!index.emplace(blocks[bi].label, bi).second)
            throw IrError("duplicate pass label " + blocks[bi].label);
    }
    const std::string entryLabel = prefix + ".0";
    auto eit = index.find(entryLabel);
    if (eit == index.end()) throw IrError("missing entry label " + entryLabel + " in pass body");
    const size_t entry = eit->second;

    std::map<std::string, std::pair<size_t, size_t>> defMap;
    for (size_t bi = 0; bi < n; ++bi) {
        for (size_t ii = 0; ii < blocks[bi].instrs.size(); ++ii) {
            if (blocks[bi].instrs[ii].def) {
                if (!defMap.emplace(*blocks[bi].instrs[ii].def, std::make_pair(bi, ii)).second)
                    throw IrError("duplicate SSA definition in pass body: " + *blocks[bi].instrs[ii].def);
            }
        }
    }

    std::vector<std::vector<size_t>> succs(n), preds(n);
    for (size_t bi = 0; bi < n; ++bi) {
        for (const auto& tgt : blocks[bi].term.Targets()) {
            auto it = index.find(tgt);
            if (it != index.end()) {
                const size_t si = it->second;
                if (std::find(succs[bi].begin(), succs[bi].end(), si) == succs[bi].end()) {
                    succs[bi].push_back(si);
                    preds[si].push_back(bi);
                }
            }
        }
    }

    std::vector<bool> reachable(n, false);
    std::vector<size_t> stack{entry};
    reachable[entry] = true;
    while (!stack.empty()) {
        const size_t bi = stack.back();
        stack.pop_back();
        for (size_t si : succs[bi]) {
            if (!reachable[si]) {
                reachable[si] = true;
                stack.push_back(si);
            }
        }
    }

    std::vector<bool> bypass(n, false);
    std::vector<bool> keep(n, false);
    std::vector<std::vector<bool>> live;
    bool done = false;
    for (size_t outer = 0; outer < n + 4; ++outer) {
        std::vector<bool> keepInner(n, false);
        keepInner[entry] = true;
        bool innerOk = false;
        for (size_t inner = 0; inner < n + 4; ++inner) {
            PvsCfgCtx cfg{blocks, index, exitLabel, keepInner, bypass};
            auto newLive = PvsComputeLive(cfg, defMap, marker, valueRoots);
            std::vector<bool> can(n, false);
            std::vector<size_t> st;
            for (size_t bi = 0; bi < n; ++bi) {
                bool anyLive = false;
                for (bool x : newLive[bi]) {
                    if (x) {
                        anyLive = true;
                        break;
                    }
                }
                if (anyLive) {
                    can[bi] = true;
                    st.push_back(bi);
                }
            }
            while (!st.empty()) {
                const size_t bi = st.back();
                st.pop_back();
                for (size_t p : preds[bi]) {
                    if (!can[p]) {
                        can[p] = true;
                        st.push_back(p);
                    }
                }
            }
            std::vector<bool> newKeep(n, false);
            for (size_t bi = 0; bi < n; ++bi) newKeep[bi] = reachable[bi] && can[bi] && !bypass[bi];
            newKeep[entry] = true;
            const bool same = (newKeep == keepInner);
            live = std::move(newLive);
            keepInner = std::move(newKeep);
            if (same) {
                innerOk = true;
                break;
            }
        }
        if (!innerOk) throw IrError("pull-VS CFG pruning liveness did not converge");
        keep = std::move(keepInner);

        std::vector<bool> newBypass = bypass;
        bool changed = false;
        PvsCfgCtx cfg{blocks, index, exitLabel, keep, bypass};
        for (size_t bi = 0; bi < n; ++bi) {
            if (bi == entry || bypass[bi] || !keep[bi]) continue;
            bool anyLive = false;
            for (bool x : live[bi]) {
                if (x) {
                    anyLive = true;
                    break;
                }
            }
            if (anyLive) continue;
            bool canBypass = false;
            if (blocks[bi].term.kind == PvsTerm::kBrUncond) canBypass = true;
            else if (blocks[bi].term.kind == PvsTerm::kBrCond)
                canBypass = (cfg.Resolve(blocks[bi].term.t) == cfg.Resolve(blocks[bi].term.f));
            if (!canBypass) continue;
            bool ok = true;
            for (const auto& tgt : blocks[bi].term.Targets()) {
                auto it = index.find(tgt);
                if (it != index.end() && PvsBlockHasLivePhi(it->second, blocks, live)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;
            auto first = blocks[bi].term.FirstTarget();
            if (!first) continue;
            std::string cur = *first;
            std::set<size_t> seen;
            bool cycle = false;
            while (true) {
                if (cur == exitLabel) break;
                auto it = index.find(cur);
                if (it == index.end()) break;
                const size_t ci = it->second;
                if (ci == bi) {
                    cycle = true;
                    break;
                }
                if (!bypass[ci]) break;
                if (!seen.insert(ci).second) {
                    cycle = true;
                    break;
                }
                auto nxt = blocks[ci].term.FirstTarget();
                if (!nxt) {
                    cycle = true;
                    break;
                }
                cur = *nxt;
            }
            if (!cycle) {
                newBypass[bi] = true;
                changed = true;
            }
        }
        if (!changed) {
            done = true;
            break;
        }
        bypass = std::move(newBypass);
    }
    if (!done) throw IrError("pull-VS CFG pruning did not converge");

    std::map<std::string, std::string> cands;
    for (size_t bi = 0; bi < n; ++bi) {
        if (!keep[bi]) continue;
        for (size_t ii = 0; ii < blocks[bi].instrs.size(); ++ii) {
            if (!live[bi][ii]) continue;
            const auto& ins = blocks[bi].instrs[ii];
            if (ins.phiEntries) {
                auto kept = PvsFilterPhiEntries(*ins.phiEntries, keep, index);
                if (kept.size() <= 1) {
                    if (!ins.def) throw IrError("phi without definition: " + ins.raw);
                    cands[*ins.def] = kept.empty() ? "undef" : Trim(kept[0].value);
                }
            }
        }
    }
    std::map<std::string, std::string> subst;
    for (const auto& [k, v] : cands) {
        (void)v;
        if (auto resolved = PvsResolvePhiCandidate(k, cands)) {
            if (*resolved != k) subst[k] = *resolved;
        }
    }
    std::vector<std::string> resolvedRoots;
    resolvedRoots.reserve(valueRoots.size());
    for (const auto& r : valueRoots) {
        const std::string t = Trim(r);
        auto it = subst.find(t);
        resolvedRoots.push_back((it != subst.end()) ? it->second : t);
    }

    std::vector<std::string> out;
    PvsCfgCtx emitCfg{blocks, index, exitLabel, keep, bypass};
    for (size_t bi = 0; bi < n; ++bi) {
        if (!keep[bi]) continue;
        out.push_back(blocks[bi].label + ":");
        for (size_t ii = 0; ii < blocks[bi].instrs.size(); ++ii) {
            if (!live[bi][ii]) continue;
            const auto& ins = blocks[bi].instrs[ii];
            if (ins.phiEntries) {
                if (!ins.def) throw IrError("phi without definition: " + ins.raw);
                if (subst.count(*ins.def)) continue;
                auto kept = PvsFilterPhiEntries(*ins.phiEntries, keep, index);
                if (kept.empty()) throw IrError("phi has no live predecessors: " + ins.raw);
                std::vector<std::string> parts;
                for (const auto& e : kept) {
                    const std::string t = Trim(e.value);
                    auto sit = subst.find(t);
                    parts.push_back("[" + ((sit != subst.end()) ? sit->second : t) + ", %" + e.block + "]");
                }
                out.push_back("  " + *ins.phiHeader + " " + Join(parts, ", "));
                continue;
            }
            out.push_back("  " + Trim(PvsReplaceLocals(ins.raw, subst, marker, false)));
        }
        out.push_back("  " + Trim(PvsEmitTerminator(blocks[bi].term, emitCfg, marker, subst)));
    }
    return {std::move(out), std::move(resolvedRoots)};
}

struct PvsBuiltPass {
    std::vector<std::string> lines;
    std::vector<std::string> valueRoots;
    std::optional<std::pair<std::string, std::string>> vtSite;
    bool nanSanitized = false;
};

std::string PvsFreshLocal(const std::string& marker, uint32_t& counter, std::set<std::string>& used) {
    while (true) {
        ++counter;
        std::string cand = marker + "t0s" + std::to_string(counter);
        if (used.insert(cand).second) return cand;
    }
}

PvsBuiltPass PvsBuildPassBody(const std::vector<std::string>& bodySrc, const std::string& prefix,
                              const std::string& tidReg, bool passA, bool sanitizeNan,
                              const std::set<std::string>& typeNames,
                              const std::set<PvsSlotKey>& slots) {
    const std::string marker = "%" + prefix + ".";
    std::set<std::string> used;
    for (const auto& rawLn : bodySrc) {
        const std::string trimmed = Trim(rawLn);
        if (trimmed.empty()) continue;
        if (auto lbl = LabelOf(rawLn)) {
            std::string name = StartsWith(*lbl, "%") ? lbl->substr(1) : *lbl;
            if (name != "0") used.insert("%" + prefix + "." + name);
            continue;
        }
        const std::string codeRaw = PvsStripComment(rawLn);
        if (codeRaw.empty()) continue;
        const std::string code = PvsRenameLocals(codeRaw, prefix, typeNames);
        for (const auto& sp : PvsScanLocalTokens(code, marker, false)) used.insert(sp.tok);
    }

    std::vector<std::string> out;
    out.push_back(prefix + ".0:");
    std::string curLabel = prefix + ".0";
    uint32_t counter = 0;
    std::vector<std::string> countsRoots;
    std::optional<std::pair<std::string, std::string>> vtSite;

    for (const auto& rawLn : bodySrc) {
        const std::string trimmed = Trim(rawLn);
        if (trimmed.empty()) continue;
        if (auto lbl = LabelOf(rawLn)) {
            std::string name = StartsWith(*lbl, "%") ? lbl->substr(1) : *lbl;
            if (name == "0") continue;
            curLabel = prefix + "." + name;
            out.push_back(curLabel + ":");
            continue;
        }
        const std::string codeRaw = PvsStripComment(rawLn);
        if (codeRaw.empty()) continue;
        const std::string code = PvsRenameLocals(codeRaw, prefix, typeNames);

        std::string lhs, op;
        int comp = 0;
        if (PvsParseVsTid(code, lhs, op, comp)) {
            std::string src;
            if (op == "threadIdInGroup" || op == "flattenedThreadIdInGroup" || op == "threadId") {
                src = (comp == 0) ? tidReg : "0";
            } else if (op == "groupId") {
                src = (comp == 0) ? "%emu.gx" : (comp == 1) ? "%emu.gy" : "%emu.gz";
            } else {
                throw IrError("unsupported thread/group op " + op);
            }
            out.push_back("  " + lhs + " = add i32 " + src + ", 0");
            continue;
        }
        std::string cv, cp;
        if (PvsParseSetCounts(code, cv, cp)) {
            if (passA) {
                countsRoots.push_back(std::move(cv));
                countsRoots.push_back(std::move(cp));
            }
            continue;
        }
        std::string ep, v0, v1, v2;
        if (PvsParseEmitIndices(code, ep, v0, v1, v2)) {
            if (passA) {
                const std::string c1 = PvsFreshLocal(marker, counter, used);
                out.push_back("  " + c1 + " = icmp eq i32 %emu.corner, 1");
                const std::string vt01 = PvsFreshLocal(marker, counter, used);
                out.push_back("  " + vt01 + " = select i1 " + c1 + ", i32 " + v1 + ", i32 " + v2);
                const std::string c0 = PvsFreshLocal(marker, counter, used);
                out.push_back("  " + c0 + " = icmp eq i32 %emu.corner, 0");
                const std::string vsel = PvsFreshLocal(marker, counter, used);
                out.push_back("  " + vsel + " = select i1 " + c0 + ", i32 " + v0 + ", i32 " + vt01);
                vtSite = std::make_pair(curLabel, vsel);
            }
            continue;
        }
        PvsStoreVo sv;
        if (PvsParseStoreVo(code, sv)) {
            if (passA) continue;
            if (!IsIntegerLiteral(sv.row)) throw IrError("dynamic vertex output row");
            const long long row = std::stoll(sv.row);
            PvsSlotKey key{sv.sig_id, row, sv.col, sv.ty};
            if (!slots.count(key))
                throw IrError("missing vertex output slot for storeVertexOutput");
            const std::string llty = PvsLlTyOf(sv.ty);
            std::string val = sv.val;
            if (sanitizeNan && sv.ty == "f32") {
                const std::string b = PvsFreshLocal(marker, counter, used);
                out.push_back("  " + b + " = bitcast float " + val + " to i32");
                const std::string a = PvsFreshLocal(marker, counter, used);
                out.push_back("  " + a + " = and i32 " + b + ", 2139095040");
                const std::string c = PvsFreshLocal(marker, counter, used);
                out.push_back("  " + c + " = icmp eq i32 " + a + ", 2139095040");
                const std::string s = PvsFreshLocal(marker, counter, used);
                out.push_back("  " + s + " = select i1 " + c + ", float 0.000000e+00, float " + val);
                val = s;
            }
            out.push_back("  call void @dx.op.storeOutput." + sv.ty + "(i32 5, i32 " +
                          std::to_string(sv.sig_id) + ", i32 " + std::to_string(row) + ", i8 " +
                          std::to_string(sv.col) + ", " + llty + " " + val + ")");
            continue;
        }
        if (code.find("@dx.op.getMeshPayload") != std::string::npos ||
            code.find("@dx.op.storePrimitiveOutput") != std::string::npos ||
            code.find("@dx.op.setMeshOutputCounts") != std::string::npos ||
            code.find("@dx.op.emitIndices") != std::string::npos ||
            code.find("@dx.op.storeVertexOutput") != std::string::npos ||
            code.find("@dx.op.threadIdInGroup") != std::string::npos ||
            code.find("@dx.op.flattenedThreadIdInGroup") != std::string::npos ||
            code.find("@dx.op.groupId") != std::string::npos ||
            code.find("@dx.op.threadId") != std::string::npos) {
            throw IrError("unhandled mesh op form: " + code);
        }
        if (StartsWith(code, "ret")) {
            if (code != "ret void") throw IrError("unsupported entry ret: " + code);
            out.push_back(passA ? "  br label %emu.pass_b" : "  br label %emu.done");
            continue;
        }
        out.push_back("  " + code);
    }

    std::vector<std::string> pruneRoots = countsRoots;
    if (vtSite) pruneRoots.push_back(vtSite->second);
    auto [prunedLines, resolvedRoots] = PvsPrunePassBody(out, prefix, passA, pruneRoots);
    PvsBuiltPass bp;
    bp.lines = std::move(prunedLines);
    for (size_t i = 0; i < countsRoots.size() && i < resolvedRoots.size(); ++i)
        bp.valueRoots.push_back(resolvedRoots[i]);
    if (vtSite) {
        std::string resolvedVt = (resolvedRoots.size() > countsRoots.size())
                                     ? resolvedRoots[countsRoots.size()]
                                     : "0";
        bp.vtSite = std::make_pair(vtSite->first, std::move(resolvedVt));
    }
    if (sanitizeNan) {
        for (const auto& l : bp.lines) {
            if (l.find(" = and i32 ") != std::string::npos && l.find("2139095040") != std::string::npos) {
                bp.nanSanitized = true;
                break;
            }
        }
    }
    return bp;
}

}  // namespace

PullVsEligibility AnalyzePullVsEligibility(const std::string& ms_ll_raw) {
    const std::string ms_ll = LowerNative16(ms_ll_raw);
    return AnalyzePullVsEligibilityClean(ms_ll);
}

PullVsConvertResult ConvertMsToPullVs(const std::string& ms_ll_raw, bool sanitize_nan) {
    const std::string ms_ll = LowerNative16(ms_ll_raw);
    const PullVsEligibility elig = AnalyzePullVsEligibilityClean(ms_ll);
    if (!elig.eligible) {
        throw IrError("pull-VS ineligible: " + elig.blocker.value_or("unknown blocker"));
    }
    Module m(ms_ll);
    const ShaderKind sk = ShaderKindOf(m);
    const bool legacyHandles = sk.major < 6 || (sk.major == 6 && sk.minor < 6);
    EntryInfo ei = EntryInfoOf(m);
    long long flags = 0;
    std::vector<std::string> otherProps, st;
    PvsParseEntryProps(m, ei, flags, otherProps, st);
    auto outputs = ParseSigElements(m, MdRef(ei.sig[1]));
    std::map<long long, const SigElem*> outById;
    for (const auto& e : outputs) outById[e.id] = &e;

    const std::string fnName = PvsEntryFnName(ei.eitems[0]);
    const auto [origStart, origEnd] = PvsEntryBodyRange(m, fnName);
    std::vector<std::string> bodySrc(m.lines.begin() + static_cast<std::ptrdiff_t>(origStart + 1),
                                     m.lines.begin() + static_cast<std::ptrdiff_t>(origEnd));
    bodySrc = PvsNormalizeQuotedLabels(std::move(bodySrc));

    std::set<PvsSlotKey> slots;
    std::set<std::string> storeTys;
    for (const auto& rawLn : bodySrc) {
        const std::string code = PvsStripComment(rawLn);
        if (code.find("@dx.op.storeVertexOutput") != std::string::npos) {
            PvsStoreVo sv;
            if (!PvsParseStoreVo(code, sv)) throw IrError("unhandled mesh op form: " + code);
            if (!IsIntegerLiteral(sv.row)) throw IrError("dynamic vertex output row");
            (void)PvsLlTyOf(sv.ty);
            storeTys.insert(sv.ty);
            slots.insert({sv.sig_id, std::stoll(sv.row), sv.col, sv.ty});
        }
    }

    auto smName = m.named_md("dx.shaderModel");
    if (!smName) throw IrError("dx.shaderModel metadata not found");
    auto smId = MdRef(*smName);
    if (!smId) throw IrError("invalid dx.shaderModel reference");
    m.set_md(*smId, "!{!\"vs\", i32 " + std::to_string(sk.major) + ", i32 " + std::to_string(sk.minor) + "}");

    const long long maskId = m.add_md("!{i32 3, i32 1}");
    const long long semidxId = m.add_md("!{i32 0}");
    const long long vidId = m.add_md("!{i32 0, !\"SV_VertexID\", i8 5, i8 1, !" +
                                     std::to_string(semidxId) + ", i8 0, i32 1, i8 1, i32 0, i8 0, !" +
                                     std::to_string(maskId) + "}");
    const long long iidId = m.add_md("!{i32 1, !\"SV_InstanceID\", i8 5, i8 2, !" +
                                     std::to_string(semidxId) + ", i8 0, i32 1, i8 1, i32 1, i8 0, !" +
                                     std::to_string(maskId) + "}");
    const long long inputsId = m.add_md("!{!" + std::to_string(vidId) + ", !" + std::to_string(iidId) + "}");
    const long long sigId = m.add_md("!{!" + std::to_string(inputsId) + ", " + ei.sig[1] + ", null}");

    EnsureType(m, "%dx.types.ResRet.i32", "{ i32, i32, i32, i32, i32 }");
    EnsureType(m, "%dx.types.Handle", "{ i8* }");
    EnsureType(m, "%dx.types.ResBind", "{ i32, i32, i32, i8 }");
    EnsureType(m, "%dx.types.ResourceProperties", "{ i32, i32 }");
    EnsureType(m, "%dx.types.CBufRet.i32", "{ i32, i32, i32, i32 }");

    long long resRef = 0;
    if (auto r = MdRef(ei.eitems[3])) {
        resRef = *r;
    } else {
        resRef = m.add_md("!{null, null, null, null}");
        m.lines.push_back("!dx.resources = !{!" + std::to_string(resRef) + "}");
    }
    auto res = ListOf(m, "!" + std::to_string(resRef));
    while (res.size() < 4) res.push_back("null");
    const PvsGroupBounds gb = AddGroupBounds(m, res, legacyHandles);
    m.set_md(resRef, "!{" + Join(res, ", ") + "}");

    // Preserve original MS shader flags (do NOT force 0x10).
    std::vector<std::string> newProps{"i32 0", "i64 " + std::to_string(flags)};
    for (const auto& p : otherProps) newProps.push_back(p);
    const long long propsId = m.add_md("!{" + Join(newProps, ", ") + "}");
    ei.eitems[2] = "!" + std::to_string(sigId);
    ei.eitems[3] = "!" + std::to_string(resRef);
    ei.eitems[4] = "!" + std::to_string(propsId);
    m.set_md(ei.eid, "!{" + Join(ei.eitems, ", ") + "}");
    {
        std::vector<std::string> kept;
        for (const auto& ln : m.lines) {
            if (!StartsWith(ln, "!dx.viewIdState")) kept.push_back(ln);
        }
        m.lines = std::move(kept);
    }

    const long long nounwind = AttrGroup(m, "nounwind");
    const long long readnone = AttrGroup(m, "nounwind readnone");
    EnsureDecl(m, "dx.op.loadInput.i32",
               "declare i32 @dx.op.loadInput.i32(i32, i32, i32, i8, i32) #" + std::to_string(readnone));
    for (const auto& ty : storeTys) {
        const std::string llty = PvsLlTyOf(ty);
        EnsureDecl(m, "dx.op.storeOutput." + ty,
                   "declare void @dx.op.storeOutput." + ty + "(i32, i32, i32, i8, " + llty + ") #" +
                       std::to_string(nounwind));
    }
    {
        std::vector<std::string> kept;
        for (const auto& ln : m.lines) {
            if (StartsWith(ln, "declare ") &&
                (ln.find("@dx.op.setMeshOutputCounts") != std::string::npos ||
                 ln.find("@dx.op.emitIndices") != std::string::npos ||
                 ln.find("@dx.op.storeVertexOutput") != std::string::npos ||
                 ln.find("@dx.op.storePrimitiveOutput") != std::string::npos ||
                 ln.find("@dx.op.getMeshPayload") != std::string::npos ||
                 ln.find("@dx.op.threadIdInGroup.i32") != std::string::npos ||
                 ln.find("@dx.op.flattenedThreadIdInGroup.i32") != std::string::npos ||
                 ln.find("@dx.op.groupId.i32") != std::string::npos ||
                 ln.find("@dx.op.threadId.i32") != std::string::npos)) {
                continue;
            }
            kept.push_back(ln);
        }
        m.lines = std::move(kept);
    }

    const auto typeNames = PvsCollectTypeNames(m.lines);
    const PvsBuiltPass builtA = PvsBuildPassBody(bodySrc, "a", "%emu.prim", true, false, typeNames, slots);

    std::string vtValue = "0";
    std::optional<std::string> vtPhiLine;
    if (builtA.vtSite) {
        const auto& [emitBlock, emitVal] = *builtA.vtSite;
        auto blocks = PvsParsePassBody(builtA.lines, "a", "emu.pass_b");
        std::vector<std::string> exitPreds;
        bool emitPresent = false;
        for (const auto& b : blocks) {
            if (b.label == emitBlock) emitPresent = true;
            const auto tgts = b.term.Targets();
            if (std::find(tgts.begin(), tgts.end(), "emu.pass_b") != tgts.end() &&
                std::find(exitPreds.begin(), exitPreds.end(), b.label) == exitPreds.end()) {
                exitPreds.push_back(b.label);
            }
        }
        if (emitPresent &&
            std::find(exitPreds.begin(), exitPreds.end(), emitBlock) != exitPreds.end()) {
            if (exitPreds.size() == 1) {
                vtValue = emitVal;
            } else {
                std::vector<std::string> ordered{emitBlock};
                for (const auto& p : exitPreds) {
                    if (p != emitBlock) ordered.push_back(p);
                }
                std::vector<std::string> entries;
                for (const auto& p : ordered) {
                    entries.push_back("[" + ((p == emitBlock) ? emitVal : "0") + ", %" + p + "]");
                }
                vtPhiLine = "%emu.vtv = phi i32 " + Join(entries, ", ");
                vtValue = "%emu.vtv";
            }
        }
    }

    const PvsBuiltPass builtB = PvsBuildPassBody(bodySrc, "b", vtValue, false, sanitize_nan, typeNames, slots);
    if (builtA.valueRoots.size() < 2)
        throw IrError("missing setMeshOutputCounts vertex/prim counts");
    const std::string& vExpr = builtA.valueRoots[0];
    const std::string& pExpr = builtA.valueRoots[1];

    auto bothUse = [&](const std::string& tok) {
        return PvsLinesUseEmuToken(builtA.lines, tok) || PvsLinesUseEmuToken(builtB.lines, tok);
    };
    const bool useGx = bothUse("%emu.gx");
    const bool useGy = bothUse("%emu.gy");
    const bool useGz = bothUse("%emu.gz");
    const bool anyAxis = useGx || useGy || useGz;
    const bool useInst = anyAxis || bothUse("%emu.inst");
    const bool useCorner = bothUse("%emu.corner");

    std::vector<std::string> handleLines;
    {
        size_t pos = 0;
        while (pos < gb.lines.size()) {
            const size_t nl = gb.lines.find('\n', pos);
            const std::string ln = gb.lines.substr(pos, (nl == std::string::npos) ? std::string::npos : (nl - pos));
            if (!Trim(ln).empty()) handleLines.push_back(ln);
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
    }

    const auto [start, end] = PvsEntryBodyRange(m, fnName);
    std::vector<std::string> fnLines;
    fnLines.push_back(m.lines[start]);
    fnLines.push_back("  %emu.vid = call i32 @dx.op.loadInput.i32(i32 4, i32 0, i32 0, i8 0, i32 undef)");
    if (useInst)
        fnLines.push_back("  %emu.inst = call i32 @dx.op.loadInput.i32(i32 4, i32 1, i32 0, i8 0, i32 undef)");
    fnLines.push_back("  %emu.prim = udiv i32 %emu.vid, 3");
    if (useCorner)
        fnLines.push_back("  %emu.corner = urem i32 %emu.vid, 3");
    if (anyAxis) {
        for (const auto& hl : handleLines) fnLines.push_back(hl);
        fnLines.push_back("  %emu.gb0 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %emu.cb, i32 0)");
        if (useGx) fnLines.push_back("  %emu.ox = extractvalue %dx.types.CBufRet.i32 %emu.gb0, 0");
        if (useGy) fnLines.push_back("  %emu.oy = extractvalue %dx.types.CBufRet.i32 %emu.gb0, 1");
        if (useGz) fnLines.push_back("  %emu.oz = extractvalue %dx.types.CBufRet.i32 %emu.gb0, 2");
        fnLines.push_back("  %emu.dimx = extractvalue %dx.types.CBufRet.i32 %emu.gb0, 3");
        if (useGx) {
            fnLines.push_back("  %emu.lx = urem i32 %emu.inst, %emu.dimx");
            fnLines.push_back("  %emu.gx = add i32 %emu.lx, %emu.ox");
        }
        if (useGy || useGz) {
            fnLines.push_back("  %emu.gb1 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %emu.cb, i32 1)");
            fnLines.push_back("  %emu.dimy = extractvalue %dx.types.CBufRet.i32 %emu.gb1, 0");
            if (useGz) fnLines.push_back("  %emu.dimz = extractvalue %dx.types.CBufRet.i32 %emu.gb1, 1");
            fnLines.push_back("  %emu.q = udiv i32 %emu.inst, %emu.dimx");
        }
        if (useGy) {
            fnLines.push_back("  %emu.ly = urem i32 %emu.q, %emu.dimy");
            fnLines.push_back("  %emu.gy = add i32 %emu.ly, %emu.oy");
        }
        if (useGz) {
            fnLines.push_back("  %emu.lz = udiv i32 %emu.q, %emu.dimy");
            fnLines.push_back("  %emu.gz = add i32 %emu.lz, %emu.oz");
        }
    }
    fnLines.push_back("  br label %a.0");
    fnLines.insert(fnLines.end(), builtA.lines.begin(), builtA.lines.end());

    fnLines.push_back("emu.pass_b:");
    if (vtPhiLine) fnLines.push_back("  " + *vtPhiLine);
    fnLines.push_back("  %emu.validp = icmp ult i32 %emu.prim, " + pExpr);
    fnLines.push_back("  %emu.validv = icmp ult i32 " + vtValue + ", " + vExpr);
    bool reuseValidm = false;
    if (IsIntegerLiteral(vExpr)) {
        try {
            reuseValidm = (std::stoll(Trim(vExpr)) == elig.max_verts);
        } catch (...) {
        }
    }
    if (reuseValidm) {
        fnLines.push_back("  %emu.valid = and i1 %emu.validp, %emu.validv");
    } else {
        fnLines.push_back("  %emu.validm = icmp ult i32 " + vtValue + ", " + std::to_string(elig.max_verts));
        fnLines.push_back("  %emu.validpv = and i1 %emu.validp, %emu.validv");
        fnLines.push_back("  %emu.valid = and i1 %emu.validpv, %emu.validm");
    }
    fnLines.push_back("  br i1 %emu.valid, label %emu.b_entry, label %emu.invalid");
    fnLines.push_back("emu.b_entry:");
    fnLines.push_back("  br label %b.0");
    fnLines.insert(fnLines.end(), builtB.lines.begin(), builtB.lines.end());

    fnLines.push_back("emu.done:");
    fnLines.push_back("  ret void");

    fnLines.push_back("emu.invalid:");
    bool needNan = false;
    for (const auto& k : slots) {
        auto it = outById.find(k.sig_id);
        if (k.ty == "f32" && it != outById.end() && Upper(it->second->name) == "SV_POSITION") {
            needNan = true;
            break;
        }
    }
    if (needNan) fnLines.push_back("  %emu.nan = bitcast i32 2143289344 to float");
    for (const auto& k : slots) {
        const std::string llty = PvsLlTyOf(k.ty);
        auto it = outById.find(k.sig_id);
        const bool isPos = (it != outById.end() && Upper(it->second->name) == "SV_POSITION");
        const std::string val = (isPos && k.ty == "f32") ? "%emu.nan" : PvsZeroLit(llty);
        fnLines.push_back("  call void @dx.op.storeOutput." + k.ty + "(i32 5, i32 " +
                          std::to_string(k.sig_id) + ", i32 " + std::to_string(k.row) + ", i8 " +
                          std::to_string(k.col) + ", " + llty + " " + val + ")");
    }
    fnLines.push_back("  ret void");
    fnLines.push_back("}");

    std::vector<std::string> newLines;
    newLines.reserve(m.lines.size() + fnLines.size() + 8);
    for (size_t idx = 0; idx < m.lines.size(); ++idx) {
        if (idx == start) {
            newLines.insert(newLines.end(), fnLines.begin(), fnLines.end());
        } else if (idx > start && idx <= end) {
            continue;
        } else {
            newLines.push_back(m.lines[idx]);
        }
    }
    m.lines = DropUnusedDecls(newLines);

    PullVsConvertResult out;
    out.ll = m.text();
    out.max_verts = elig.max_verts;
    out.max_prims = elig.max_prims;
    out.nthreads = elig.nthreads;
    out.nan_sanitized = builtB.nanSanitized;
    return out;
}

}  // namespace mh::dxil::ir
