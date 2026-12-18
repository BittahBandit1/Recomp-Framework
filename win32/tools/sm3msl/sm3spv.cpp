// sm3spv: D3D9 Shader Model 1-3 bytecode -> Vulkan SPIR-V, for the native Vulkan renderer (vk_render.c). The same
// front end as sm3msl (dxbc-spirv's sm3 converter, legacy built-ins lowered to constant buffers), stopping at SPIR-V.
//
// Binding model (vk_render.c builds its descriptor set layouts to match):
//   descriptor set = stage (0 vertex, 1 pixel)
//   binding s        sampled image of sampler register s
//   binding 16 + s   sampler of sampler register s
//   binding 32 + k   constant buffer k = SM3_CBV_* (sm3msl.h)
//   vertex input location r = input register v<r> (usage/index in the Sm3ShaderInfo row)
// Vertex shaders get a push constant block { float scale[16]; uint bgra; } (vk_render's VkAttrFix): every float input
// is multiplied by scale[location] and, if bit `location` of bgra is set, swizzled .zyxw. D3D9 hands integer vertex
// formats (UBYTE4, SHORT2/4) to shaders as unnormalized floats and D3DCOLOR is stored BGRA; Vulkan's USCALED/SSCALED and
// B8G8R8A8 vertex formats are optional, so the renderer binds the normalized RGBA formats every GPU has and fixes them up.
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <string>
#include <vector>
#include <functional>
#include <unordered_map>

#include "ir/ir.h"
#include "ir/ir_builder.h"
#include "ir/ir_legalize.h"
#include "ir/passes/ir_pass_lower_io.h"
#include "sm3/sm3_converter.h"
#include "spirv/spirv_builder.h"
#include "spirv/spirv_mapping.h"
#include "util/util_byte_stream.h"

#include "sm3msl.h"

using namespace dxbc_spv;

namespace {

struct VkMapping : spirv::ResourceMapping {
    uint32_t stage;
    explicit VkMapping(uint32_t s) : stage(s) {}
    spirv::DescriptorBinding mapDescriptor(ir::ScalarType type, uint32_t, uint32_t index) override {
        spirv::DescriptorBinding b;
        b.set = stage;
        b.binding = type == ir::ScalarType::eCbv ? 32 + index : type == ir::ScalarType::eSampler ? 16 + index : index;
        return b;
    }
    uint32_t mapPushData(ir::ShaderStageMask) override { return 0; }
};

struct Decl { uint32_t reg, usage, index; };

void scan_tokens(const std::vector<uint32_t> &t, Sm3ShaderInfo &info) {
    info.stage = (t[0] >> 16) == 0xFFFE ? SM3_STAGE_VERTEX : SM3_STAGE_PIXEL;
    info.major = (t[0] >> 8) & 0xFF;
    for (size_t i = 1; i < t.size() && t[i] != 0x0000FFFFu;) {
        uint32_t op = t[i] & 0xFFFF;
        size_t len = op == 0xFFFE ? (t[i] >> 16) : ((t[i] >> 24) & 0xF);
        if (op == 0x1F && i + 2 < t.size()) {
            uint32_t d = t[i + 1], r = t[i + 2];
            uint32_t type = ((r >> 28) & 7) | ((r >> 8) & 0x18), num = r & 0x7FF;
            if (type == 10) { if (num < 16) info.sampler_type[num] = (uint8_t)((d >> 27) & 0xF); }
            else if (type == 1 && info.ninputs < SM3_MAX_IO) info.inputs[info.ninputs++] = {(uint8_t)num, (uint8_t)(d & 0x1F), (uint8_t)((d >> 16) & 0xF)};
            else if (type == 6 && info.noutputs < SM3_MAX_IO) info.outputs[info.noutputs++] = {(uint8_t)num, (uint8_t)(d & 0x1F), (uint8_t)((d >> 16) & 0xF)};
        }
        i += 1 + len;
    }
}

// ---------------- a minimal SPIR-V editor ----------------
struct Inst { uint16_t op; std::vector<uint32_t> w; };   // w: operands (words after the opcode word)
struct Module {
    uint32_t header[5];
    std::vector<Inst> in;
    uint32_t bound() const { return header[3]; }
    uint32_t fresh() { return header[3]++; }
    bool parse(const std::vector<uint32_t> &s) {
        if (s.size() < 5 || s[0] != 0x07230203) return false;
        memcpy(header, s.data(), sizeof header);
        for (size_t i = 5; i < s.size();) {
            uint32_t n = s[i] >> 16; if (!n || i + n > s.size()) return false;
            in.push_back({(uint16_t)(s[i] & 0xFFFF), std::vector<uint32_t>(s.begin() + i + 1, s.begin() + i + n)});
            i += n;
        }
        return true;
    }
    std::vector<uint32_t> emit() const {
        std::vector<uint32_t> o(header, header + 5);
        for (auto &x : in) { o.push_back(((uint32_t)(x.w.size() + 1) << 16) | x.op); o.insert(o.end(), x.w.begin(), x.w.end()); }
        return o;
    }
};
enum : uint16_t {
    OpName = 5, OpExtension = 10, OpEntryPoint = 15, OpTypeVoid = 19, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22,
    OpTypeVector = 23, OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32, OpConstant = 43, OpFunction = 54,
    OpFunctionParameter = 55, OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65,
    OpInBoundsAccessChain = 66, OpDecorate = 71, OpMemberDecorate = 72, OpVectorShuffle = 79, OpCompositeConstruct = 80,
    OpFMul = 133, OpVectorTimesScalar = 142, OpBitwiseAnd = 199, OpINotEqual = 171, OpSelect = 169, OpLabel = 248,
};
enum { SC_Input = 1, SC_PushConstant = 9, SC_Private = 6, DecLocation = 30, DecBuiltIn = 11, DecBlock = 2, DecOffset = 35, DecArrayStride = 6 };

static uint32_t version_minor(const Module &m) { return (m.header[1] >> 8) & 0xFF; }

// the input-fixup rewrite described at the top
bool patch_vertex_inputs(std::vector<uint32_t> &spv) {
    Module m; if (!m.parse(spv)) return false;
    std::unordered_map<uint32_t, const Inst *> def;   // result id -> type-ish instruction
    std::unordered_map<uint32_t, uint32_t> location;
    std::unordered_map<uint32_t, bool> builtin;
    for (auto &x : m.in) {
        if (x.op == OpDecorate && x.w.size() >= 3 && x.w[1] == DecLocation) location[x.w[0]] = x.w[2];
        if (x.op == OpDecorate && x.w.size() >= 2 && x.w[1] == DecBuiltIn) builtin[x.w[0]] = true;
    }
    for (auto &x : m.in) {
        switch (x.op) {
        case OpTypeVoid: case OpTypeBool: case OpTypeInt: case OpTypeFloat: case OpTypeVector: case OpTypePointer:
        case OpTypeArray: case OpTypeStruct: def[x.w[0]] = &x; break;
        case OpConstant: case OpVariable: def[x.w[1]] = &x; break;
        default: break;
        }
    }
    auto is_float_type = [&](uint32_t t, uint32_t *comps) -> bool {
        auto it = def.find(t); if (it == def.end()) return false;
        if (it->second->op == OpTypeFloat && it->second->w[1] == 32) { *comps = 1; return true; }
        if (it->second->op == OpTypeVector) {
            auto e = def.find(it->second->w[1]);
            if (e != def.end() && e->second->op == OpTypeFloat && e->second->w[1] == 32) { *comps = it->second->w[2]; return true; }
        }
        return false;
    };
    struct Var { uint32_t id, ptype, vtype, comps, loc, priv; };
    std::vector<Var> vars;
    for (auto &x : m.in) {
        if (x.op != OpVariable || x.w[2] != SC_Input) continue;
        uint32_t id = x.w[1];
        if (builtin.count(id) || !location.count(id)) continue;
        auto p = def.find(x.w[0]); if (p == def.end() || p->second->op != OpTypePointer) continue;
        uint32_t vt = p->second->w[2], c = 0;
        if (!is_float_type(vt, &c) || location[id] >= 16) continue;
        vars.push_back({id, x.w[0], vt, c, location[id], 0});
    }
    if (getenv("SM3SPV_DEBUG")) fprintf(stderr, "inputs %zu locs %zu\n", vars.size(), location.size());
    if (vars.empty()) return true;

    // find or add the types and constants the fixup code needs; added at the end of the type/constant section
    size_t types_end = 0;
    for (size_t i = 0; i < m.in.size(); i++) if (m.in[i].op == OpFunction) { types_end = i; break; }
    std::vector<Inst> add;
    auto find_type = [&](uint16_t op, std::vector<uint32_t> ops) -> uint32_t {   // ops without the result id
        for (auto &x : m.in) if (x.op == op && x.w.size() == ops.size() + 1 && std::equal(ops.begin(), ops.end(), x.w.begin() + 1)) return x.w[0];
        for (auto &x : add) if (x.op == op && x.w.size() == ops.size() + 1 && std::equal(ops.begin(), ops.end(), x.w.begin() + 1)) return x.w[0];
        uint32_t id = m.fresh(); std::vector<uint32_t> w{id}; w.insert(w.end(), ops.begin(), ops.end()); add.push_back({op, w}); return id;
    };
    auto constant = [&](uint32_t type, uint32_t v) -> uint32_t {
        for (auto &x : m.in) if (x.op == OpConstant && x.w.size() == 3 && x.w[0] == type && x.w[2] == v) return x.w[1];
        for (auto &x : add) if (x.op == OpConstant && x.w.size() == 3 && x.w[0] == type && x.w[2] == v) return x.w[1];
        uint32_t id = m.fresh(); add.push_back({OpConstant, {type, id, v}}); return id;
    };
    uint32_t t_bool = find_type(OpTypeBool, {}), t_u32 = find_type(OpTypeInt, {32, 0}), t_f32 = find_type(OpTypeFloat, {32});
    uint32_t t_bvec4 = find_type(OpTypeVector, {t_bool, 4});
    uint32_t c16 = constant(t_u32, 16), c0 = constant(t_u32, 0), c1 = constant(t_u32, 1);
    uint32_t t_arr = m.fresh(); add.push_back({OpTypeArray, {t_arr, t_f32, c16}});   // fresh: it gets its own ArrayStride
    uint32_t t_pc = m.fresh(); add.push_back({OpTypeStruct, {t_pc, t_arr, t_u32}});
    uint32_t p_pc = find_type(OpTypePointer, {SC_PushConstant, t_pc});
    uint32_t p_pcf = find_type(OpTypePointer, {SC_PushConstant, t_f32}), p_pcu = find_type(OpTypePointer, {SC_PushConstant, t_u32});
    uint32_t pc = m.fresh(); add.push_back({OpVariable, {p_pc, pc, SC_PushConstant}});
    for (auto &v : vars) {
        uint32_t pp = find_type(OpTypePointer, {SC_Private, v.vtype});
        v.priv = m.fresh(); add.push_back({OpVariable, {pp, v.priv, SC_Private}});
    }
    std::vector<Inst> decos = {
        {OpDecorate, {t_arr, DecArrayStride, 4}}, {OpDecorate, {t_pc, DecBlock}},
        {OpMemberDecorate, {t_pc, 0, DecOffset, 0}}, {OpMemberDecorate, {t_pc, 1, DecOffset, 64}},
    };

    // uses of the inputs go to the private copies (everything after the declarations: loads and access chains)
    std::unordered_map<uint32_t, uint32_t> remap;
    for (auto &v : vars) remap[v.id] = v.priv;
    for (size_t i = types_end; i < m.in.size(); i++) {
        Inst &x = m.in[i];
        if (x.op == OpLoad && x.w.size() >= 3 && remap.count(x.w[2])) x.w[2] = remap[x.w[2]];
        if ((x.op == OpAccessChain || x.op == OpInBoundsAccessChain) && x.w.size() >= 3 && remap.count(x.w[2])) {
            x.w[2] = remap[x.w[2]];
            auto pt = def.find(x.w[0]);   // the result is a Private pointer now
            if (pt != def.end() && pt->second->op == OpTypePointer && pt->second->w[1] == SC_Input) x.w[0] = find_type(OpTypePointer, {SC_Private, pt->second->w[2]});
        }
    }
    // the entry point: its function, and (SPIR-V 1.4+) every global it uses in its interface
    uint32_t entry_fn = 0;
    for (auto &x : m.in) if (x.op == OpEntryPoint) {
        entry_fn = x.w[1];
        if (version_minor(m) >= 4) { x.w.push_back(pc); for (auto &v : vars) x.w.push_back(v.priv); }
        break;
    }
    // the fixup, at the top of the entry function's first block (after its OpVariables)
    std::vector<Inst> code;
    uint32_t pc_bgra_p = m.fresh(), bgra = m.fresh();
    code.push_back({OpAccessChain, {p_pcu, pc_bgra_p, pc, c1}});
    code.push_back({OpLoad, {t_u32, bgra, pc_bgra_p}});
    for (auto &v : vars) {
        uint32_t ld = m.fresh(), sp = m.fresh(), s = m.fresh(), mul = m.fresh();
        code.push_back({OpLoad, {v.vtype, ld, v.id}});
        code.push_back({OpAccessChain, {p_pcf, sp, pc, c0, constant(t_u32, v.loc)}});
        code.push_back({OpLoad, {t_f32, s, sp}});
        if (v.comps == 1) code.push_back({OpFMul, {v.vtype, mul, ld, s}});
        else code.push_back({OpVectorTimesScalar, {v.vtype, mul, ld, s}});
        uint32_t result = mul;
        if (v.comps == 4) {
            uint32_t bit = m.fresh(), on = m.fresh(), onv = m.fresh(), sw = m.fresh(), sel = m.fresh();
            code.push_back({OpBitwiseAnd, {t_u32, bit, bgra, constant(t_u32, 1u << v.loc)}});
            code.push_back({OpINotEqual, {t_bool, on, bit, c0}});
            code.push_back({OpCompositeConstruct, {t_bvec4, onv, on, on, on, on}});
            code.push_back({OpVectorShuffle, {v.vtype, sw, mul, mul, 2, 1, 0, 3}});
            code.push_back({OpSelect, {v.vtype, sel, onv, sw, mul}});
            result = sel;
        }
        code.push_back({OpStore, {v.priv, result}});
    }
    size_t at = 0;
    for (size_t i = types_end; i < m.in.size(); i++) {
        if (m.in[i].op == OpFunction && m.in[i].w[1] == entry_fn) {
            size_t j = i + 1;
            while (j < m.in.size() && m.in[j].op == OpFunctionParameter) j++;
            if (j < m.in.size() && m.in[j].op == OpLabel) j++;
            while (j < m.in.size() && m.in[j].op == OpVariable) j++;
            at = j; break;
        }
    }
    if (!at) return false;
    m.in.insert(m.in.begin() + at, code.begin(), code.end());
    m.in.insert(m.in.begin() + types_end, add.begin(), add.end());
    // decorations go before the first type declaration
    size_t deco_at = 0;
    for (size_t i = 0; i < m.in.size(); i++) if (m.in[i].op == OpDecorate || m.in[i].op == OpMemberDecorate) { deco_at = i; break; }
    if (!deco_at) for (size_t i = 0; i < m.in.size(); i++) if (m.in[i].op >= OpTypeVoid && m.in[i].op <= 39) { deco_at = i; break; }
    m.in.insert(m.in.begin() + deco_at, decos.begin(), decos.end());
    spv = m.emit();
    return true;
}

// Constant buffer layouts: dxbc-spirv lays its legacy blocks out tightly (Metal's rules: Sm3ClipPlanes has its float4
// planes at offset 4). Vulkan (with uniformBufferStandardLayout, core since 1.2) needs std430 alignment: vectors aligned
// to 8 (2 components) or 16 (3, 4). Top-level members of Uniform blocks are moved up to their alignment; vk_render.c
// fills those buffers with the same rule.
bool relayout_uniform_blocks(std::vector<uint32_t> &spv) {
    Module m; if (!m.parse(spv)) return false;
    std::unordered_map<uint32_t, Inst *> def;
    for (auto &x : m.in) {
        if (x.op >= OpTypeVoid && x.op <= 39 && !x.w.empty()) def[x.w[0]] = &x;
        if (x.op == OpVariable) def[x.w[1]] = &x;
    }
    std::unordered_map<uint32_t, uint32_t> stride;
    for (auto &x : m.in) if (x.op == OpDecorate && x.w.size() >= 3 && x.w[1] == DecArrayStride) stride[x.w[0]] = x.w[2];
    std::function<uint32_t(uint32_t)> align_of, size_of;
    align_of = [&](uint32_t t) -> uint32_t {
        Inst *d = def.count(t) ? def[t] : nullptr; if (!d) return 4;
        if (d->op == OpTypeVector) return d->w[2] == 2 ? 8 : 16;
        if (d->op == OpTypeArray) return align_of(d->w[1]);
        if (d->op == OpTypeStruct) { uint32_t a = 4; for (size_t i = 1; i < d->w.size(); i++) a = std::max(a, align_of(d->w[i])); return a; }
        return 4;
    };
    std::unordered_map<uint32_t, std::vector<uint32_t>> offsets;   // struct -> member offsets
    for (auto &x : m.in) if (x.op == OpMemberDecorate && x.w.size() >= 4 && x.w[2] == DecOffset) {
        auto &o = offsets[x.w[0]]; if (o.size() <= x.w[1]) o.resize(x.w[1] + 1); o[x.w[1]] = x.w[3];
    }
    size_of = [&](uint32_t t) -> uint32_t {
        Inst *d = def.count(t) ? def[t] : nullptr; if (!d) return 4;
        if (d->op == OpTypeVector) return 4 * d->w[2];
        if (d->op == OpTypeArray) { Inst *c = def.count(d->w[2]) ? def[d->w[2]] : nullptr; uint32_t n = 1;
            for (auto &x : m.in) if (x.op == OpConstant && x.w[1] == d->w[2]) n = x.w[2];
            (void)c; return n * (stride.count(t) ? stride[t] : size_of(d->w[1])); }
        if (d->op == OpTypeStruct) { auto &o = offsets[t]; uint32_t e = 0;
            for (size_t i = 1; i < d->w.size(); i++) e = std::max(e, (i - 1 < o.size() ? o[i - 1] : 0) + size_of(d->w[i]));
            uint32_t a = align_of(t); return (e + a - 1) / a * a; }
        return 4;
    };
    bool changed = false;
    for (auto &x : m.in) {
        if (x.op != OpVariable || x.w[2] != 2 /* Uniform */) continue;
        Inst *p = def[x.w[0]]; if (!p || p->op != OpTypePointer) continue;
        uint32_t st = p->w[2]; Inst *sd = def[st]; if (!sd || sd->op != OpTypeStruct) continue;
        auto &o = offsets[st]; uint32_t at = 0;
        for (size_t i = 1; i < sd->w.size() && i - 1 < o.size(); i++) {
            uint32_t a = align_of(sd->w[i]), want = std::max(o[i - 1], (at + a - 1) / a * a);
            if (want != o[i - 1]) { o[i - 1] = want; changed = true; }
            at = want + size_of(sd->w[i]);
        }
    }
    if (!changed) return true;
    for (auto &x : m.in) if (x.op == OpMemberDecorate && x.w.size() >= 4 && x.w[2] == DecOffset && offsets.count(x.w[0])) x.w[3] = offsets[x.w[0]][x.w[1]];
    spv = m.emit();
    return true;
}

// SPIR-V 1.4 for Vulkan 1.1 drivers (VK_KHR_spirv_1_4: most phones): dxbc-spirv writes 1.6, where the Vulkan memory
// model, physical storage buffers and demote are core; in 1.4 each needs its extension declared (the device enables the
// matching Vulkan extensions; vk_render.c)
bool downgrade_to_1_4(std::vector<uint32_t> &spv) {
    Module m; if (!m.parse(spv)) return false;
    if (((m.header[1] >> 8) & 0xFF) <= 4) return true;
    m.header[1] = 0x00010400;
    bool vmm = false, psb = false, demote = false;
    std::vector<std::string> have;
    for (auto &x : m.in) {
        if (x.op == 17 /* Capability */) {
            if (x.w[0] == 5345) vmm = true;          // VulkanMemoryModel
            if (x.w[0] == 5347) psb = true;          // PhysicalStorageBufferAddresses
            if (x.w[0] == 5379) demote = true;       // DemoteToHelperInvocation
        }
        if (x.op == OpExtension) have.push_back((const char *)x.w.data());
    }
    std::vector<Inst> ext;
    auto add = [&](const char *name) {
        for (auto &h : have) if (h == name) return;
        Inst x; x.op = OpExtension;
        size_t n = strlen(name) / 4 + 1; x.w.assign(n, 0); memcpy(x.w.data(), name, strlen(name));
        ext.push_back(x);
    };
    if (vmm) add("SPV_KHR_vulkan_memory_model");
    if (psb) add("SPV_KHR_physical_storage_buffer");
    if (demote) add("SPV_EXT_demote_to_helper_invocation");
    size_t at = 0;
    while (at < m.in.size() && m.in[at].op == 17) at++;   // after the capabilities
    m.in.insert(m.in.begin() + at, ext.begin(), ext.end());
    spv = m.emit();
    return true;
}

// uniform buffers the module declares: set/binding decorations on Uniform variables
uint32_t cbv_mask_of(const std::vector<uint32_t> &spv) {
    Module m; if (!m.parse(spv)) return 0;
    std::unordered_map<uint32_t, uint32_t> binding;
    for (auto &x : m.in) if (x.op == OpDecorate && x.w.size() >= 3 && x.w[1] == 33 /* Binding */) binding[x.w[0]] = x.w[2];
    uint32_t mask = 0;
    for (auto &x : m.in)
        if (x.op == OpVariable && x.w.size() >= 3 && x.w[2] == 2 /* Uniform */ && binding.count(x.w[1])) {
            uint32_t b = binding[x.w[1]];
            if (b >= 32 && b < 32 + SM3_CBV_COUNT) mask |= 1u << (b - 32);
        }
    return mask;
}

bool convert(const std::vector<uint32_t> &tokens, uint32_t stage, const char *name, std::vector<uint32_t> &spv, std::string &err) {
    ir::Builder builder;
    util::ByteReader reader(tokens.data(), tokens.size() * 4);
    sm3::Converter::Options o = {};
    o.name = name;
    o.includeDebugNames = false;
    sm3::Converter converter(reader, o);
    if (!converter.convertShader(builder)) { err = "sm3 conversion failed"; return false; }
    ir::CompileOptions co = {};
    co.cseOptions.relocateDescriptorLoad = true;
    co.descriptorIndexing.optimizeDescriptorIndexing = true;
    ir::legalizeIr(builder, co);
    {
        ir::LowerIoPass pass(builder);
        pass.lowerSampleCountToSpecConstant(0u);
        static const ir::BuiltIn order[SM3_CBV_COUNT] = {
            ir::BuiltIn::eLegacyConstFloat, ir::BuiltIn::eLegacyConstInt, ir::BuiltIn::eLegacyConstBool,
            ir::BuiltIn::eLegacyAlphaTest, ir::BuiltIn::eLegacyFog, ir::BuiltIn::eLegacyClipPlanes,
            ir::BuiltIn::eLegacyPointArgs, ir::BuiltIn::eLegacySamplerState, ir::BuiltIn::eLegacyTextureStage,
        };
        for (uint32_t k = 0; k < SM3_CBV_COUNT; k++) pass.lowerLegacyBuiltInToCbv(order[k], 0u, k);
    }
    VkMapping mapping(stage);
    spirv::SpirvBuilder::Options so = {};
    so.includeDebugNames = false;
    so.floatControls2 = false;
    spirv::SpirvBuilder sb(builder, mapping, so);
    sb.buildSpirvBinary();
    size_t size = 0;
    sb.getSpirvBinary(size, nullptr);
    spv.resize(size / 4);
    sb.getSpirvBinary(size, spv.data());
    if (!relayout_uniform_blocks(spv)) { err = "constant buffer layout failed"; return false; }
    if (stage == SM3_STAGE_VERTEX && !patch_vertex_inputs(spv)) { err = "vertex input fixup failed"; return false; }
    if (!downgrade_to_1_4(spv)) { err = "SPIR-V 1.4 failed"; return false; }
    return true;
}

}  // namespace

// tokens up to the end token -> SPIR-V (malloc'd, *nwords) and the table row (function = "main"); NULL on failure
extern "C" uint32_t *sm3spv_convert(const uint32_t *tokens, uint32_t ntokens, uint32_t *nwords, Sm3ShaderInfo *out, char *err, size_t errlen) {
    std::vector<uint32_t> t(tokens, tokens + ntokens);
    Sm3ShaderInfo info; memset(&info, 0, sizeof info);
    info.hash = sm3_hash(tokens, ntokens);
    scan_tokens(t, info);
    char nm[32]; snprintf(nm, sizeof nm, "%s_%08x", info.stage == SM3_STAGE_VERTEX ? "vs" : "ps", info.hash);
    std::vector<uint32_t> spv; std::string e;
    try {
        if (!convert(t, info.stage, nm, spv, e)) { if (err) snprintf(err, errlen, "%s", e.c_str()); return nullptr; }
    } catch (const std::exception &x) { if (err) snprintf(err, errlen, "%s", x.what()); return nullptr; }
    info.cbv_mask = cbv_mask_of(spv);
    info.function = "main";
    *out = info;
    uint32_t *r = (uint32_t *)malloc(spv.size() * 4);
    memcpy(r, spv.data(), spv.size() * 4);
    *nwords = (uint32_t)spv.size();
    return r;
}

#ifdef SM3SPV_MAIN
// test: sm3spv OUT_DIR SHADER.bin... -> OUT_DIR/<name>.spv
#include <fstream>
int main(int argc, char **argv) {
    int ok = 0, bad = 0;
    for (int a = 2; a < argc; a++) {
        std::ifstream f(argv[a], std::ios::binary);
        std::vector<char> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::vector<uint32_t> tok(b.size() / 4); memcpy(tok.data(), b.data(), tok.size() * 4);
        Sm3ShaderInfo info; char err[256]; uint32_t n = 0;
        uint32_t *s = sm3spv_convert(tok.data(), (uint32_t)tok.size(), &n, &info, err, sizeof err);
        if (!s) { fprintf(stderr, "%s: %s\n", argv[a], err); bad++; continue; }
        char p[1024]; snprintf(p, sizeof p, "%s/%s_%08x.spv", argv[1], info.stage ? "ps" : "vs", info.hash);
        std::ofstream(p, std::ios::binary).write((const char *)s, n * 4);
        free(s); ok++;
    }
    fprintf(stderr, "sm3spv: %d converted, %d failed\n", ok, bad);
    return bad != 0;
}
#endif
