// 📡 Trading signals: https://194-242-56-10.sslip.io/m/gh
#include "stream.h"

#include <cstring>
#include <limits>

namespace mh {

// Verificacion de constantes contra d3d12.h (SDK 10.0.26100).
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_FLAG_TOOL_DEBUG) == 0x1u,
              "D3D12_PIPELINE_STATE_FLAG_TOOL_DEBUG == 0x1");
static_assert(static_cast<uint32_t>(D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS) == 0x4u,
              "D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS == 0x4");
// D3D12_PIPELINE_STATE_FLAG_ALLOW_DERIVATION no existe en d3d12.h; valor documentado (Rust 0x2).
constexpr uint32_t kPipelineStateFlagAllowDerivation = 0x2u;

const char* SubobjectTypeName(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) noexcept {
    switch (t) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return "ROOT_SIGNATURE";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: return "VS";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: return "PS";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: return "DS";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: return "HS";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: return "GS";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS: return "CS";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return "STREAM_OUTPUT";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return "BLEND";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: return "SAMPLE_MASK";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return "RASTERIZER";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return "DEPTH_STENCIL";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return "INPUT_LAYOUT";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: return "IB_STRIP_CUT_VALUE";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: return "PRIMITIVE_TOPOLOGY";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return "RT_FORMATS";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: return "DEPTH_STENCIL_FORMAT";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return "SAMPLE_DESC";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: return "NODE_MASK";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return "CACHED_PSO";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return "FLAGS";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return "DEPTH_STENCIL1";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return "VIEW_INSTANCING";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: return "AS";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return "MS";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: return "DEPTH_STENCIL2";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: return "RASTERIZER1";
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: return "RASTERIZER2";
    default: return "UNKNOWN";
    }
}

uint32_t SanitizeGfxPipelineFlags(uint32_t flags) noexcept {
    constexpr uint32_t kKeep =
        static_cast<uint32_t>(D3D12_PIPELINE_STATE_FLAG_TOOL_DEBUG) | kPipelineStateFlagAllowDerivation;
    return flags & kKeep;
}

void AppendEmptyInputLayout(std::vector<char>& out) {
    char raw[24] = {};
    const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT;
    std::memcpy(raw, &t, sizeof t);
    out.insert(out.end(), raw, raw + sizeof raw);
}

size_t SubObjSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) {
    switch (t) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return SubObjSizeOf<ID3D12RootSignature*>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return SubObjSizeOf<D3D12_SHADER_BYTECODE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return SubObjSizeOf<D3D12_STREAM_OUTPUT_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return SubObjSizeOf<D3D12_BLEND_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: return SubObjSizeOf<UINT>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return SubObjSizeOf<D3D12_RASTERIZER_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return SubObjSizeOf<D3D12_DEPTH_STENCIL_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return SubObjSizeOf<D3D12_INPUT_LAYOUT_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
        return SubObjSizeOf<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        return SubObjSizeOf<D3D12_PRIMITIVE_TOPOLOGY_TYPE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return SubObjSizeOf<D3D12_RT_FORMAT_ARRAY>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: return SubObjSizeOf<DXGI_FORMAT>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return SubObjSizeOf<DXGI_SAMPLE_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: return SubObjSizeOf<UINT>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return SubObjSizeOf<D3D12_CACHED_PIPELINE_STATE>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return SubObjSizeOf<D3D12_PIPELINE_STATE_FLAGS>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return SubObjSizeOf<D3D12_DEPTH_STENCIL_DESC1>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return SubObjSizeOf<D3D12_VIEW_INSTANCING_DESC>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: return SubObjSizeOf<D3D12_DEPTH_STENCIL_DESC2>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: return SubObjSizeOf<D3D12_RASTERIZER_DESC1>();
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: return SubObjSizeOf<D3D12_RASTERIZER_DESC2>();
    default: return 0;
    }
}

StreamView::StreamView(const D3D12_PIPELINE_STATE_STREAM_DESC* d) {
    if (!d || !d->pPipelineStateSubobjectStream || !d->SizeInBytes) {
        ok = false;
        return;
    }
    constexpr size_t kMaxSubobjects = 256;  // un PSO real tiene < 64
    base = (const char*)d->pPipelineStateSubobjectStream;
    total = d->SizeInBytes;
    size_t off = 0;
    while (total >= 4 && off <= total - 4) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t;
        std::memcpy(&t, base + off, sizeof(t));
        const size_t sz = SubObjSize(t);
        // B2/M2: sin desbordar off+sz y acotando el numero de subobjetos.
        if (!sz || sz > total - off || items.size() >= kMaxSubobjects) {
            ok = false;
            items.clear();
            return;
        }
        items.push_back(StreamItem{t, base + off, sz});
        off += sz;
    }
    if (off != total) {
        ok = false;
        items.clear();
    }
}

const StreamItem* StreamView::find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) const {
    for (const StreamItem& i : items)
        if (i.type == t) return &i;
    return nullptr;
}

const D3D12_SHADER_BYTECODE* StreamView::shader(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) const {
    const StreamItem* i = find(t);
    if (!i || i->size < SubObjSizeOf<D3D12_SHADER_BYTECODE>()) return nullptr;
    const auto* bc = &((const SubObj<D3D12_SHADER_BYTECODE>*)i->ptr)->inner;
    if (!bc->pShaderBytecode || !bc->BytecodeLength) return nullptr;
    return bc;
}

ID3D12RootSignature* StreamView::rootSignature() const {
    const StreamItem* i = find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE);
    if (!i || i->size < SubObjSizeOf<ID3D12RootSignature*>()) return nullptr;
    return ((const SubObj<ID3D12RootSignature*>*)i->ptr)->inner;
}

std::vector<uint32_t> StreamView::SubobjectTypes() const {
    std::vector<uint32_t> out;
    out.reserve(items.size());
    for (const StreamItem& i : items) out.push_back(static_cast<uint32_t>(i.type));
    return out;
}

std::string StreamView::DescribeSubobjects() const {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.push_back(',');
        out += SubobjectTypeName(items[i].type);
    }
    return out;
}

bool StreamView::HasInputLayout() const noexcept {
    return find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) != nullptr;
}

std::optional<uint32_t> StreamView::ReadFlags() const noexcept {
    const StreamItem* i = find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS);
    if (!i || !i->ptr || i->size < 8) return std::nullopt;
    uint32_t v = 0;
    std::memcpy(&v, i->ptr + 4, sizeof v);
    return v;
}

std::optional<std::pair<const void*, uint32_t>> StreamView::InputLayoutInfo() const noexcept {
    const StreamItem* i = find(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT);
    if (!i || !i->ptr || i->size < 24) return std::nullopt;
    const void* p = nullptr;
    uint32_t n = 0;
    std::memcpy(&p, i->ptr + 8, sizeof p);
    std::memcpy(&n, i->ptr + 16, sizeof n);
    return std::make_pair(p, n);
}

StreamDiag InspectStreamBytes(const uint8_t* bytes, size_t len) noexcept {
    try {
        StreamDiag diag;
        if (!bytes || len == 0 || (len & 7u) != 0u) return diag;
        D3D12_PIPELINE_STATE_STREAM_DESC desc{};
        desc.SizeInBytes = len;
        desc.pPipelineStateSubobjectStream = const_cast<uint8_t*>(bytes);
        StreamView sv(&desc);
        if (!sv.ok) return diag;
        diag.ok = true;
        diag.types = sv.SubobjectTypes();
        diag.description = sv.DescribeSubobjects();
        diag.flags = sv.ReadFlags();
        diag.hasInputLayout = sv.HasInputLayout();
        if (const auto info = sv.InputLayoutInfo(); info.has_value()) diag.inputLayoutElements = info->second;
        return diag;
    } catch (...) {
        return StreamDiag{};
    }
}

namespace {

template <typename RangeT>
bool CaptureRanges(const RangeT* ranges, UINT numRanges, ParamRec& p) {
    if (numRanges && !ranges) return false;
    if (numRanges > 64) return false;
    for (UINT i = 0; i < numRanges; ++i) {
        const RangeT& r = ranges[i];
        if (r.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV && r.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_UAV &&
            r.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_CBV && r.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
            return false;
        RangeRec rr;
        rr.type = r.RangeType;
        rr.baseRegister = r.BaseShaderRegister;
        rr.numDescriptors = r.NumDescriptors;
        rr.space = r.RegisterSpace;
        p.ranges.push_back(rr);
    }
    return true;
}

template <typename ParamT>
bool CaptureParam(const ParamT& p, ParamRec& out) {
    out = ParamRec{};
    out.type = p.ParameterType;
    switch (p.ParameterType) {
    case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
        return CaptureRanges(p.DescriptorTable.pDescriptorRanges, p.DescriptorTable.NumDescriptorRanges, out);
    case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
        out.shaderRegister = p.Constants.ShaderRegister;
        out.space = p.Constants.RegisterSpace;
        out.numDwords = p.Constants.Num32BitValues;
        return true;
    case D3D12_ROOT_PARAMETER_TYPE_CBV:
    case D3D12_ROOT_PARAMETER_TYPE_SRV:
    case D3D12_ROOT_PARAMETER_TYPE_UAV:
        out.shaderRegister = p.Descriptor.ShaderRegister;
        out.space = p.Descriptor.RegisterSpace;
        return true;
    default: return false;
    }
}

template <typename ParamT>
bool CaptureParams(const ParamT* params, UINT count, RsLayout& out) {
    if (count && !params) return false;
    if (count > 64) return false;
    RsLayout layout;
    layout.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        ParamRec pr;
        if (!CaptureParam(params[i], pr)) return false;
        layout.push_back(std::move(pr));
    }
    out = std::move(layout);
    return true;
}

}  // namespace

bool CaptureRsLayout(const D3D12_ROOT_SIGNATURE_DESC& d, RsLayout& out) {
    return CaptureParams(d.pParameters, d.NumParameters, out);
}

bool CaptureRsLayout(const D3D12_ROOT_SIGNATURE_DESC1& d, RsLayout& out) {
    return CaptureParams(d.pParameters, d.NumParameters, out);
}

bool CaptureRsLayout(const D3D12_ROOT_SIGNATURE_DESC2& d, RsLayout& out) {
    return CaptureParams(d.pParameters, d.NumParameters, out);
}

bool CaptureRsLayout(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& d, RsLayout& out) {
    switch (d.Version) {
    case D3D_ROOT_SIGNATURE_VERSION_1_0: return CaptureRsLayout(d.Desc_1_0, out);
    case D3D_ROOT_SIGNATURE_VERSION_1_1: return CaptureRsLayout(d.Desc_1_1, out);
    case D3D_ROOT_SIGNATURE_VERSION_1_2: return CaptureRsLayout(d.Desc_1_2, out);
    default: return false;
    }
}

}  // namespace mh
