// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade 3 fragment shader rewrites (declarations in nvn_xb3_shaders.h).
#include "nvn_xb3_shaders.h"

#include <algorithm>
#include <cstddef>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nxrt/config.h>
#include <nxrt/game.h>
#include <nxrt/log.h>

namespace nxrt::nvn::be {
namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;
constexpr uint32_t kMaxIdBound = 0x3FFFFFu;
constexpr size_t kMaxSpirvWords = (64u << 20) / 4;
constexpr size_t kMaxInstructions = 1u << 18;
constexpr size_t kMaxDefinedIds = 1u << 18;
constexpr size_t kMaxNames = 4096;
constexpr size_t kMaxEntryPoints = 8;
constexpr size_t kMaxFunctions = 256;
constexpr size_t kMaxBlocks = 8192;
constexpr size_t kMaxCfgEdges = 65536;
constexpr size_t kMaxStructMembers = 1024;
constexpr size_t kMaxStringBytes = 1024;
constexpr size_t kMaxTargets = 512;
constexpr size_t kMaxTaintValues = 4096;

enum : uint32_t {
    OpName = 5,
    OpExtInst = 12,
    OpEntryPoint = 15,
    OpTypeBool = 20,
    OpTypeInt = 21,
    OpTypeFloat = 22,
    OpTypeVector = 23,
    OpTypeImage = 25,
    OpTypeSampler = 26,
    OpTypeSampledImage = 27,
    OpTypeArray = 28,
    OpTypeStruct = 30,
    OpTypePointer = 32,
    OpConstant = 43,
    OpConstantComposite = 44,
    OpConstantNull = 46,
    OpFunction = 54,
    OpFunctionParameter = 55,
    OpFunctionEnd = 56,
    OpVariable = 59,
    OpLoad = 61,
    OpAccessChain = 65,
    OpInBoundsAccessChain = 66,
    OpPtrAccessChain = 67,
    OpVectorShuffle = 79,
    OpCompositeConstruct = 80,
    OpCompositeExtract = 81,
    OpCompositeInsert = 82,
    OpCopyObject = 83,
    OpSampledImage = 86,
    OpImageSampleImplicitLod = 87,
    OpImage = 100,
    OpImageQueryFormat = 101,
    OpImageQueryOrder = 102,
    OpImageQuerySizeLod = 103,
    OpImageQuerySize = 104,
    OpImageQueryLod = 105,
    OpImageQueryLevels = 106,
    OpImageQuerySamples = 107,
    OpFMul = 133,
    OpAtomicLoad = 227,
    OpAtomicStore = 228,
    OpPhi = 245,
    OpLabel = 248,
    OpBranch = 249,
    OpBranchConditional = 250,
    OpSwitch = 251,
    OpKill = 252,
    OpReturn = 253,
    OpReturnValue = 254,
    OpUnreachable = 255,
    OpTerminateInvocation = 4416,
    StorageUniformConstant = 0,
    StorageUniform = 2,
    ExecutionModelFragment = 4,
};

struct InstRec {
    size_t at = 0;
    uint32_t op = 0;
    uint32_t len = 0;
};

struct NameRec {
    uint32_t id = 0;
    std::string name;
};

struct EntryRec {
    uint32_t model = 0;
    uint32_t func = 0;
    std::string name;
};

struct ImageRec {
    uint32_t component_type = 0;
    uint32_t dim = 0;
    uint32_t depth = 0;
    uint32_t arrayed = 0;
    uint32_t ms = 0;
    uint32_t sampled = 0;
    uint32_t format = 0;
};

struct VarRec {
    uint32_t type = 0;
    uint32_t storage = 0;
};

struct DefRec {
    uint32_t type = 0;
    uint32_t op = 0;
    size_t inst = 0;
};

struct ConstRec {
    uint32_t value = 0;
};

struct BlockRec {
    uint32_t label = 0;
    size_t label_inst = 0;
    size_t begin = 0;
    size_t end = 0;
    size_t term = 0;
    std::vector<uint32_t> succ_labels;
};

struct FuncRec {
    uint32_t id = 0;
    size_t begin = 0;
    size_t end = 0;
    std::vector<BlockRec> blocks;
    std::unordered_map<uint32_t, size_t> label_index;
    std::vector<char> reachable;
    std::vector<size_t> idom;
    std::vector<size_t> rpo_pos;
    std::vector<size_t> dom_tin;
    std::vector<size_t> dom_tout;
};

bool decode_string(const uint32_t* words, size_t nwords, std::string* out, size_t max_bytes) {
    if (!out) return false;
    out->clear();
    for (size_t i = 0; i < nwords; ++i) {
        for (int b = 0; b < 4; ++b) {
            const char c = static_cast<char>((words[i] >> (8 * b)) & 0xffu);
            if (c == 0) return true;
            if (out->size() >= max_bytes) return false;
            out->push_back(c);
        }
    }
    return false;
}

bool has_typed_result(uint32_t op) {
    if (op == OpExtInst || op == OpLoad || op == OpAccessChain || op == OpInBoundsAccessChain || op == OpPtrAccessChain ||
        (op >= 41 && op <= 52) || (op >= 79 && op <= 83) || (op >= 86 && op <= 98) || (op >= 100 && op <= 107) ||
        (op >= 109 && op <= 115) || op == 124 || (op >= 126 && op <= 191) || (op >= 194 && op <= 205) ||
        (op >= 207 && op <= 216) || op == OpAtomicLoad || (op >= 229 && op <= 242) || op == OpPhi)
        return true;
    return false;
}

// Structural checks used by the rewrites below. This is not a full SPIR-V validator: the shader cache reflects every
// module first, and these checks only prove the opcode shapes, names, types and control flow the rewrites rely on.
struct Xb3Module {
    const std::vector<uint32_t>& w;
    std::vector<InstRec> insts;
    uint32_t bound = 0;
    uint32_t max_id = 0;
    std::unordered_set<uint32_t> defined_ids;
    std::unordered_set<uint32_t> type_ids;
    std::unordered_map<uint32_t, uint32_t> type_int_width;
    std::unordered_map<uint32_t, uint32_t> type_float_width;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> type_vector;        // component type, count
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> type_pointer;      // storage class, pointee
    std::unordered_map<uint32_t, ImageRec> type_image;
    std::unordered_map<uint32_t, uint32_t> type_sampled_image;                      // sampled image -> image type
    std::unordered_set<uint32_t> type_sampler;
    std::unordered_map<uint32_t, ConstRec> int_consts;
    std::unordered_map<uint32_t, VarRec> vars;
    std::unordered_map<uint32_t, DefRec> defs;
    std::vector<NameRec> names;
    std::vector<EntryRec> entries;
    std::vector<FuncRec> funcs;
    std::unordered_map<uint32_t, size_t> func_index;
    std::vector<size_t> inst_func;   // instruction index -> function index, SIZE_MAX outside functions
    std::string error;

    explicit Xb3Module(const std::vector<uint32_t>& words) : w(words) {}

    bool fail(const char* msg) {
        error = msg;
        return false;
    }
    bool fail(const std::string& msg) {
        error = msg;
        return false;
    }

    bool add_defined(uint32_t id, const char* what) {
        if (id == 0) return fail(std::string("zero id in ") + what);
        if (defined_ids.size() >= kMaxDefinedIds) return fail("too many defined IDs");
        if (!defined_ids.insert(id).second) return fail(std::string("duplicate definition of id ") + std::to_string(id) + " in " + what);
        if (id > max_id) max_id = id;
        return true;
    }

    bool int_const(uint32_t id, uint32_t* value) const {
        auto it = int_consts.find(id);
        if (it == int_consts.end()) return false;
        if (value) *value = it->second.value;
        return true;
    }

    bool parse();
    bool parse_functions();
    bool validate_functions();
    bool compute_dominators(FuncRec& f);
    bool dominates_block(const FuncRec& f, size_t a, size_t b) const;
    bool instruction_dominates(size_t def_inst, size_t use_inst) const;
    bool def_dominates(const DefRec& def, size_t use_inst) const;
    size_t block_index_of(const FuncRec& f, size_t inst_idx) const;
    bool in_entry(size_t inst_idx, size_t entry_func, size_t* block_index, std::string* why) const;
    bool unique_name(const char* name, uint32_t* id, std::string* why) const;
    bool float32_scalar(uint32_t type) const;
    bool float32_scalar_or_vector(uint32_t type) const;
    bool float32_vec2(uint32_t type) const;
    bool entry_function(size_t* func_index_out, std::string* why) const;
    bool type_valid(uint32_t id) const { return type_ids.count(id) != 0; }
};

bool Xb3Module::parse() {
    if (w.size() < 5) return fail("not a SPIR-V module");
    if (w[0] != kSpirvMagic) return fail("not a SPIR-V module");
    const uint32_t ver = w[1];
    if (((ver >> 16) & 0xffu) != 1 || ((ver >> 8) & 0xffu) > 6) return fail("unsupported SPIR-V version");
    if (w.size() > kMaxSpirvWords) return fail("SPIR-V module is too large");
    bound = w[3];
    if (bound == 0 || bound > kMaxIdBound) return fail("invalid SPIR-V ID bound");

    for (size_t i = 5; i < w.size();) {
        const uint32_t len = w[i] >> 16;
        const uint32_t op = w[i] & 0xffffu;
        if (len == 0 || i + len > w.size()) return fail("truncated instruction");
        if (insts.size() >= kMaxInstructions) return fail("too many instructions");
        insts.push_back({i, op, len});
        i += len;
    }
    if (insts.empty() || insts.back().op != OpFunctionEnd) return fail("module does not end with OpFunctionEnd");

    struct RawConst {
        uint32_t type;
        uint32_t value;
    };
    std::unordered_map<uint32_t, RawConst> raw_consts;

    for (size_t idx = 0; idx < insts.size(); ++idx) {
        const InstRec& rec = insts[idx];
        const uint32_t* d = &w[rec.at];
        const uint32_t len = rec.len;
        const uint32_t op = rec.op;

        if (op == OpName) {
            if (len < 3) return fail("short OpName instruction");
            if (names.size() >= kMaxNames) return fail("too many OpName instructions");
            std::string name;
            if (!decode_string(d + 2, len - 2, &name, kMaxStringBytes)) return fail("unterminated or oversized OpName string");
            names.push_back({d[1], std::move(name)});
        } else if (op == OpEntryPoint) {
            if (len < 4) return fail("short OpEntryPoint instruction");
            if (entries.size() >= kMaxEntryPoints) return fail("too many OpEntryPoint instructions");
            std::string name;
            if (!decode_string(d + 3, len - 3, &name, kMaxStringBytes)) return fail("unterminated or oversized OpEntryPoint string");
            entries.push_back({d[1], d[2], std::move(name)});
        } else if (op >= 19 && op <= 38) {
            if (len < 2) return fail("short type instruction");
            if (!add_defined(d[1], "type")) return false;
            type_ids.insert(d[1]);
            if (op == OpTypeInt) {
                if (len != 4) return fail("malformed OpTypeInt");
                type_int_width[d[1]] = d[2];
            } else if (op == OpTypeFloat) {
                if (len < 3) return fail("malformed OpTypeFloat");
                type_float_width[d[1]] = d[2];
            } else if (op == OpTypeVector) {
                if (len != 4) return fail("malformed OpTypeVector");
                type_vector[d[1]] = {d[2], d[3]};
            } else if (op == OpTypeImage) {
                if (len != 9 && len != 10) return fail("malformed OpTypeImage");
                type_image[d[1]] = {d[2], d[3], d[4], d[5], d[6], d[7], d[8]};
            } else if (op == OpTypeSampler) {
                if (len != 2) return fail("malformed OpTypeSampler");
                type_sampler.insert(d[1]);
            } else if (op == OpTypeSampledImage) {
                if (len != 3) return fail("malformed OpTypeSampledImage");
                type_sampled_image[d[1]] = d[2];
            } else if (op == OpTypeArray) {
                if (len != 4) return fail("malformed OpTypeArray");
            } else if (op == 29) {
                if (len != 3) return fail("malformed OpTypeRuntimeArray");
            } else if (op == OpTypeStruct) {
                if (len - 2 > kMaxStructMembers) return fail("too many struct members");
            } else if (op == OpTypePointer) {
                if (len != 4) return fail("malformed OpTypePointer");
                type_pointer[d[1]] = {d[2], d[3]};
            } else if (op == OpTypeBool) {
                if (len != 2) return fail("malformed OpTypeBool");
            }
        } else if (op == OpConstant) {
            if (len < 4 || len > 5) return fail("malformed OpConstant");
            if (!add_defined(d[2], "constant")) return false;
            defs[d[2]] = {d[1], op, idx};
            if (len == 4) raw_consts[d[2]] = {d[1], d[3]};
        } else if (op == OpConstantComposite) {
            if (len < 3) return fail("malformed OpConstantComposite");
            if (!add_defined(d[2], "constant composite")) return false;
            defs[d[2]] = {d[1], op, idx};
        } else if (op == OpConstantNull) {
            if (len != 3) return fail("malformed OpConstantNull");
            if (!add_defined(d[2], "null constant")) return false;
            defs[d[2]] = {d[1], op, idx};
            raw_consts[d[2]] = {d[1], 0};
        } else if (op == OpVariable) {
            if (len < 4) return fail("short OpVariable instruction");
            if (!add_defined(d[2], "variable")) return false;
            vars[d[2]] = {d[1], d[3]};
            defs[d[2]] = {d[1], op, idx};
        } else if (op == OpFunction) {
            if (len < 5) return fail("short OpFunction instruction");
            if (!add_defined(d[2], "function")) return false;
        } else if (op == OpFunctionParameter) {
            if (len < 3) return fail("short OpFunctionParameter instruction");
            if (!add_defined(d[2], "function parameter")) return false;
            defs[d[2]] = {d[1], op, idx};
        } else if (op == OpFunctionEnd) {
            if (len != 1) return fail("malformed OpFunctionEnd");
        } else if (op == OpLabel) {
            if (len != 2) return fail("malformed OpLabel");
            if (!add_defined(d[1], "label")) return false;
        } else if (op == OpLoad) {
            if (len < 4) return fail("short OpLoad instruction");
            if (!add_defined(d[2], "load")) return false;
            defs[d[2]] = {d[1], op, idx};
        } else if (op == OpAccessChain || op == OpInBoundsAccessChain || op == OpPtrAccessChain) {
            if (len < 4) return fail("short access chain instruction");
            if (!add_defined(d[2], "access chain")) return false;
            defs[d[2]] = {d[1], op, idx};
        } else if (op == OpSampledImage) {
            if (len != 5) return fail("malformed OpSampledImage instruction");
            if (!add_defined(d[2], "sampled image")) return false;
            defs[d[2]] = {d[1], op, idx};
        } else if (op == OpImageSampleImplicitLod) {
            if (len < 5) return fail("short OpImageSampleImplicitLod instruction");
            if (!add_defined(d[2], "sample instruction")) return false;
            defs[d[2]] = {d[1], op, idx};
        } else if (op == OpFMul) {
            if (len != 5) return fail("malformed OpFMul instruction");
            if (!add_defined(d[2], "multiply")) return false;
            defs[d[2]] = {d[1], op, idx};
        } else if (has_typed_result(op)) {
            if (len < 3) return fail("short typed instruction");
            if (op == OpCopyObject && len != 4) return fail("malformed OpCopyObject instruction");
            if (op == OpImage && len != 4) return fail("malformed OpImage instruction");
            if (op >= OpImageQueryFormat && op <= OpImageQuerySamples && len < 4) return fail("short image query instruction");
            if (!add_defined(d[2], "value")) return false;
            defs[d[2]] = {d[1], op, idx};
        }
    }

    for (const auto& [id, c] : raw_consts) {
        auto it = type_int_width.find(c.type);
        if (it != type_int_width.end() && it->second == 32) int_consts[id] = {c.value};
    }

    if (max_id >= bound) return fail("ID bound does not exceed the defined IDs");
    return true;
}

bool Xb3Module::parse_functions() {
    inst_func.assign(insts.size(), SIZE_MAX);
    bool in_func = false;
    size_t cur_func = SIZE_MAX;
    size_t cur_block = SIZE_MAX;
    size_t total_blocks = 0;
    for (size_t idx = 0; idx < insts.size(); ++idx) {
        const InstRec& rec = insts[idx];
        const uint32_t* d = &w[rec.at];
        const uint32_t op = rec.op;
        if (op == OpFunction) {
            if (in_func) return fail("nested OpFunction");
            if (funcs.size() >= kMaxFunctions) return fail("too many functions");
            FuncRec f;
            f.id = d[2];
            f.begin = idx;
            if (func_index.count(f.id)) return fail("duplicate function id");
            func_index[f.id] = funcs.size();
            funcs.push_back(std::move(f));
            in_func = true;
            cur_func = funcs.size() - 1;
            cur_block = SIZE_MAX;
        } else if (op == OpFunctionEnd) {
            if (!in_func) return fail("OpFunctionEnd outside a function");
            if (cur_block == SIZE_MAX) return fail("function has no basic block");
            FuncRec& f = funcs[cur_func];
            f.blocks[cur_block].end = idx;
            f.end = idx + 1;
            in_func = false;
            cur_func = SIZE_MAX;
            cur_block = SIZE_MAX;
        } else if (!in_func) {
            if (op == OpLabel) return fail("OpLabel outside a function");
        } else {
            FuncRec& f = funcs[cur_func];
            if (op == OpFunctionParameter) {
                if (cur_block != SIZE_MAX) return fail("OpFunctionParameter after the first block");
            } else if (op == OpLabel) {
                if (total_blocks >= kMaxBlocks) return fail("too many basic blocks");
                ++total_blocks;
                if (cur_block != SIZE_MAX) f.blocks[cur_block].end = idx;
                BlockRec b;
                b.label = d[1];
                b.label_inst = idx;
                b.begin = idx + 1;
                if (f.label_index.count(b.label)) return fail("duplicate block label");
                f.label_index[b.label] = f.blocks.size();
                f.blocks.push_back(std::move(b));
                cur_block = f.blocks.size() - 1;
            } else if (cur_block == SIZE_MAX) {
                if (op == 8 || op == 317) continue;   // OpLine / OpNoLine between the function header and its first block
                return fail("function code before the first block");
            }
        }
    }
    if (in_func) return fail("unterminated function");
    if (funcs.empty()) return fail("module has no function");
    for (size_t fi = 0; fi < funcs.size(); ++fi) {
        FuncRec& f = funcs[fi];
        if (f.end == 0) return fail("unterminated function");
        for (size_t i = f.begin; i < f.end; ++i) inst_func[i] = fi;
    }
    return true;
}

size_t Xb3Module::block_index_of(const FuncRec& f, size_t inst_idx) const {
    size_t lo = 0, hi = f.blocks.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const BlockRec& b = f.blocks[mid];
        if (inst_idx < b.begin) hi = mid;
        else if (inst_idx >= b.end) lo = mid + 1;
        else return mid;
    }
    return SIZE_MAX;
}

bool Xb3Module::validate_functions() {
    size_t edge_total = 0;
    for (FuncRec& f : funcs) {
        if (f.blocks.empty()) return fail("function has no basic block");
        if (f.blocks.size() > kMaxBlocks) return fail("too many basic blocks");
        for (size_t bi = 0; bi < f.blocks.size(); ++bi) {
            BlockRec& b = f.blocks[bi];
            if (b.begin >= b.end) return fail("empty basic block");
            b.term = b.end - 1;
            const InstRec& tr = insts[b.term];
            const uint32_t* d = &w[tr.at];
            auto add_target = [&](uint32_t label) -> bool {
                if (!f.label_index.count(label)) return fail("control-flow target is not a label in this function");
                if (edge_total >= kMaxCfgEdges) return fail("too many control-flow edges");
                ++edge_total;
                b.succ_labels.push_back(label);
                return true;
            };
            switch (tr.op) {
            case OpBranch:
                if (tr.len != 2) return fail("malformed OpBranch");
                if (!add_target(d[1])) return false;
                break;
            case OpBranchConditional:
                if (tr.len < 4) return fail("malformed OpBranchConditional");
                if (!add_target(d[2])) return false;
                if (!add_target(d[3])) return false;
                break;
            case OpSwitch:
                if (tr.len < 3 || ((tr.len - 3) & 1u) != 0) return fail("malformed OpSwitch");
                if (!add_target(d[2])) return false;
                for (size_t k = 4; k < tr.len; k += 2)
                    if (!add_target(d[k])) return false;
                break;
            case OpKill:
            case OpReturn:
            case OpUnreachable:
            case OpTerminateInvocation:
                if (tr.len != 1) return fail("malformed terminator instruction");
                break;
            case OpReturnValue:
                if (tr.len != 2) return fail("malformed OpReturnValue instruction");
                break;
            default:
                return fail("basic block does not end with a control-flow instruction");
            }
        }
    }
    return true;
}

bool Xb3Module::entry_function(size_t* func_index_out, std::string* why) const {
    if (entries.size() != 1) {
        if (why) *why = "module must have exactly one OpEntryPoint";
        return false;
    }
    const EntryRec& e = entries[0];
    if (e.model != ExecutionModelFragment) {
        if (why) *why = "module entry point is not the Fragment stage";
        return false;
    }
    if (e.name != "main") {
        if (why) *why = "module entry point is not named main";
        return false;
    }
    auto it = func_index.find(e.func);
    if (it == func_index.end()) {
        if (why) *why = "module entry point function is not defined";
        return false;
    }
    *func_index_out = it->second;
    return true;
}

bool Xb3Module::compute_dominators(FuncRec& f) {
    constexpr size_t kMaxDominatorWork = 4'000'000;
    const size_t n = f.blocks.size();
    if (n == 0) return fail("function has no blocks");
    std::vector<std::vector<size_t>> succ(n), pred(n);
    size_t work = 0;
    auto spend = [&](size_t amount) -> bool {
        if (amount > kMaxDominatorWork - work) return false;
        work += amount;
        return true;
    };
    size_t edge_count = 0;
    for (size_t i = 0; i < n; ++i) {
        for (uint32_t label : f.blocks[i].succ_labels) {
            if (++edge_count > kMaxCfgEdges) return fail("too many control-flow edges");
            auto it = f.label_index.find(label);
            if (it == f.label_index.end()) return fail("control-flow target is not a label in this function");
            succ[i].push_back(it->second);
            pred[it->second].push_back(i);
        }
    }
    f.reachable.assign(n, 0);
    f.rpo_pos.assign(n, SIZE_MAX);
    std::vector<size_t> post;
    std::vector<std::pair<size_t, size_t>> stack;
    f.reachable[0] = 1;
    stack.push_back({0, 0});
    while (!stack.empty()) {
        if (!spend(1)) return fail("dominator computation exceeded work budget");
        auto& top = stack.back();
        const size_t u = top.first;
        if (top.second < succ[u].size()) {
            const size_t v = succ[u][top.second++];
            if (!f.reachable[v]) {
                f.reachable[v] = 1;
                stack.push_back({v, 0});
            }
        } else {
            post.push_back(u);
            stack.pop_back();
        }
    }
    size_t r = 0;
    for (auto it = post.rbegin(); it != post.rend(); ++it, ++r) f.rpo_pos[*it] = r;
    f.idom.assign(n, SIZE_MAX);
    f.idom[0] = 0;
    bool over_budget = false;
    auto intersect = [&](size_t a, size_t b) {
        while (a != b) {
            while (f.rpo_pos[a] > f.rpo_pos[b]) {
                if (!spend(1)) {
                    over_budget = true;
                    return SIZE_MAX;
                }
                if (f.idom[a] == SIZE_MAX) return SIZE_MAX;
                a = f.idom[a];
            }
            while (f.rpo_pos[b] > f.rpo_pos[a]) {
                if (!spend(1)) {
                    over_budget = true;
                    return SIZE_MAX;
                }
                if (f.idom[b] == SIZE_MAX) return SIZE_MAX;
                b = f.idom[b];
            }
        }
        return a;
    };
    for (size_t round = 0; round <= n; ++round) {
        bool changed = false;
        for (size_t b = 1; b < n; ++b) {
            if (!spend(1)) return fail("dominator computation exceeded work budget");
            if (!f.reachable[b]) continue;
            size_t new_idom = SIZE_MAX;
            for (size_t p : pred[b]) {
                if (!spend(1)) return fail("dominator computation exceeded work budget");
                if (f.idom[p] == SIZE_MAX) continue;
                if (new_idom == SIZE_MAX) new_idom = p;
                else new_idom = intersect(p, new_idom);
                if (over_budget) return fail("dominator computation exceeded work budget");
                if (new_idom == SIZE_MAX) break;
            }
            if (new_idom != f.idom[b]) {
                f.idom[b] = new_idom;
                changed = true;
            }
        }
        if (!changed) break;
        if (round == n) return fail("dominator computation did not converge");
    }
    // Build the dominator tree and its Euler intervals so dominance queries take constant time.
    std::vector<std::vector<size_t>> children(n);
    for (size_t b = 1; b < n; ++b) {
        if (!f.reachable[b]) continue;
        if (f.idom[b] == SIZE_MAX || f.idom[b] >= n || f.idom[b] == b) return fail("dominator tree is malformed");
        children[f.idom[b]].push_back(b);
    }
    f.dom_tin.assign(n, SIZE_MAX);
    f.dom_tout.assign(n, SIZE_MAX);
    std::vector<std::pair<size_t, size_t>> dfs;
    std::vector<char> seen(n, 0);
    size_t timer = 0;
    f.dom_tin[0] = timer++;
    seen[0] = 1;
    dfs.push_back({0, 0});
    while (!dfs.empty()) {
        if (!spend(1)) return fail("dominator computation exceeded work budget");
        auto& top = dfs.back();
        const size_t u = top.first;
        if (top.second < children[u].size()) {
            const size_t v = children[u][top.second++];
            if (seen[v]) return fail("dominator tree contains a cycle");
            seen[v] = 1;
            f.dom_tin[v] = timer++;
            dfs.push_back({v, 0});
        } else {
            f.dom_tout[u] = timer++;
            dfs.pop_back();
        }
    }
    for (size_t b = 0; b < n; ++b) {
        if (f.reachable[b] && !seen[b]) return fail("dominator tree does not cover the reachable blocks");
    }
    return true;
}

bool Xb3Module::dominates_block(const FuncRec& f, size_t a, size_t b) const {
    if (a >= f.blocks.size() || b >= f.blocks.size()) return false;
    if (!f.reachable[a] || !f.reachable[b]) return false;
    if (f.dom_tin.size() != f.blocks.size() || f.dom_tout.size() != f.blocks.size()) return false;
    const size_t ta = f.dom_tin[a], tb = f.dom_tin[b];
    if (ta == SIZE_MAX || tb == SIZE_MAX) return false;
    return ta <= tb && f.dom_tout[b] <= f.dom_tout[a];
}

bool Xb3Module::instruction_dominates(size_t def_inst, size_t use_inst) const {
    if (def_inst >= insts.size() || use_inst >= insts.size()) return false;
    if (inst_func[def_inst] == SIZE_MAX || inst_func[use_inst] == SIZE_MAX) return false;
    if (inst_func[def_inst] != inst_func[use_inst]) return false;
    if (def_inst >= use_inst) return false;
    const FuncRec& f = funcs[inst_func[use_inst]];
    const size_t db = block_index_of(f, def_inst);
    const size_t ub = block_index_of(f, use_inst);
    if (db == SIZE_MAX || ub == SIZE_MAX) return false;
    if (db == ub) return def_inst < use_inst;
    return dominates_block(f, db, ub);
}

bool Xb3Module::def_dominates(const DefRec& def, size_t use_inst) const {
    if (use_inst >= insts.size() || inst_func[use_inst] == SIZE_MAX) return false;
    if (def.inst >= use_inst) return false;
    const size_t df = inst_func[def.inst];
    const size_t uf = inst_func[use_inst];
    if (df == SIZE_MAX) return true;   // a global declaration, constant or type
    if (df != uf) return false;
    if (def.op == OpFunctionParameter) return true;
    const FuncRec& f = funcs[uf];
    const size_t db = block_index_of(f, def.inst);
    const size_t ub = block_index_of(f, use_inst);
    if (db == SIZE_MAX || ub == SIZE_MAX) return false;
    if (db == ub) return def.inst < use_inst;
    return dominates_block(f, db, ub);
}

bool Xb3Module::in_entry(size_t inst_idx, size_t entry_func, size_t* block_index, std::string* why) const {
    if (inst_idx >= insts.size() || inst_func[inst_idx] != entry_func) {
        if (why) *why = "target instruction is outside the entry point function";
        return false;
    }
    const FuncRec& f = funcs[entry_func];
    const size_t bi = block_index_of(f, inst_idx);
    if (bi == SIZE_MAX) {
        if (why) *why = "target instruction is not inside a basic block";
        return false;
    }
    if (!f.reachable[bi]) {
        if (why) *why = "target instruction is in an unreachable basic block";
        return false;
    }
    if (block_index) *block_index = bi;
    return true;
}

bool Xb3Module::unique_name(const char* name, uint32_t* id, std::string* why) const {
    uint32_t found = 0;
    size_t count = 0;
    for (const NameRec& n : names) {
        if (n.name == name) {
            ++count;
            if (count == 1) found = n.id;
        }
    }
    if (count == 0) {
        if (why) *why = std::string("missing OpName ") + name;
        return false;
    }
    if (count > 1) {
        if (why) *why = std::string("multiple OpName instructions for ") + name;
        return false;
    }
    if (found == 0) {
        if (why) *why = std::string("OpName ") + name + " names id 0";
        return false;
    }
    *id = found;
    return true;
}

bool Xb3Module::float32_scalar(uint32_t type) const {
    auto f = type_float_width.find(type);
    return f != type_float_width.end() && f->second == 32;
}

bool Xb3Module::float32_scalar_or_vector(uint32_t type) const {
    auto v = type_vector.find(type);
    if (v != type_vector.end()) {
        if (v->second.second < 2 || v->second.second > 4) return false;
        auto f = type_float_width.find(v->second.first);
        return f != type_float_width.end() && f->second == 32;
    }
    return float32_scalar(type);
}

bool Xb3Module::float32_vec2(uint32_t type) const {
    auto v = type_vector.find(type);
    if (v == type_vector.end() || v->second.second != 2) return false;
    auto f = type_float_width.find(v->second.first);
    return f != type_float_width.end() && f->second == 32;
}

struct TexInfo {
    bool sampled_image_variable = false;   // variable type is a pointer to an OpTypeSampledImage
    uint32_t image_type = 0;
};

bool variable_info(const Xb3Module& m, uint32_t var_id, uint32_t storage, uint32_t* pointee, std::string* why,
                   const char* what) {
    auto vt = m.vars.find(var_id);
    if (vt == m.vars.end()) {
        if (why) *why = std::string(what) + " is not an OpVariable";
        return false;
    }
    if (vt->second.storage != storage) {
        if (why) *why = std::string(what) + " has an unexpected storage class";
        return false;
    }
    auto pt = m.type_pointer.find(vt->second.type);
    if (pt == m.type_pointer.end() || pt->second.first != storage || !m.type_valid(pt->second.second)) {
        if (why) *why = std::string(what) + " does not have a valid pointer type";
        return false;
    }
    if (pointee) *pointee = pt->second.second;
    return true;
}

bool check_image_shape(const Xb3Module& m, const ImageRec& im, bool combined_sampled, std::string* why,
                       const char* what) {
    if (im.dim != 1) {
        if (why) *why = std::string(what) + " is not a 2D texture";
        return false;
    }
    if (im.arrayed != 0) {
        if (why) *why = std::string(what) + " is an array texture";
        return false;
    }
    if (im.ms != 0) {
        if (why) *why = std::string(what) + " is a multisampled texture";
        return false;
    }
    if (im.depth > 2) {
        if (why) *why = std::string(what) + " has an invalid depth operand";
        return false;
    }
    if (combined_sampled ? im.sampled != 1 : im.sampled > 1) {
        if (why) *why = std::string(what) + " is not a sampled texture";
        return false;
    }
    if (!m.float32_scalar(im.component_type)) {
        if (why) *why = std::string(what) + " does not sample 32-bit floating-point texels";
        return false;
    }
    return true;
}

bool texture_info(const Xb3Module& m, uint32_t var_id, TexInfo* info, std::string* why, const char* what) {
    uint32_t pointee = 0;
    if (!variable_info(m, var_id, StorageUniformConstant, &pointee, why, what)) return false;
    if (auto si = m.type_sampled_image.find(pointee); si != m.type_sampled_image.end()) {
        auto im = m.type_image.find(si->second);
        if (im == m.type_image.end()) {
            if (why) *why = std::string(what) + " has no defined image type";
            return false;
        }
        if (!check_image_shape(m, im->second, true, why, what)) return false;
        info->sampled_image_variable = true;
        info->image_type = si->second;
        return true;
    }
    if (auto im = m.type_image.find(pointee); im != m.type_image.end()) {
        if (!check_image_shape(m, im->second, false, why, what)) return false;
        info->sampled_image_variable = false;
        info->image_type = pointee;
        return true;
    }
    if (why) *why = std::string(what) + " is not an image or sampled image variable";
    return false;
}

struct SampleRec {
    size_t inst = 0;
    uint32_t result_type = 0;
    uint32_t result_id = 0;
    uint32_t sampled_image = 0;
    uint32_t coord = 0;
    int kind = 0;   // 1 depth, 2 shadow
};

bool validate_coordinate(const Xb3Module& m, uint32_t coord, uint32_t* type, std::string* why) {
    auto df = m.defs.find(coord);
    if (coord == 0 || df == m.defs.end() || !m.type_valid(df->second.type)) {
        if (why) *why = "sample coordinate has no definition";
        return false;
    }
    const uint32_t ty = df->second.type;
    if (!m.float32_vec2(ty)) {
        if (why) *why = "sample coordinate is not a float32 vec2";
        return false;
    }
    if (type) *type = ty;
    return true;
}

}  // namespace

bool xb3_scale_ao_gather_size(const std::vector<uint32_t>& in, std::vector<uint32_t>& out, std::string* why) {
    if (why) why->clear();
    Xb3Module m(in);
    if (!m.parse() || !m.parse_functions() || !m.validate_functions()) {
        if (why) *why = m.error;
        return false;
    }
    size_t entry = 0;
    std::string reason;
    if (!m.entry_function(&entry, &reason)) {
        if (why) *why = reason;
        return false;
    }
    if (!m.compute_dominators(m.funcs[entry])) {
        if (why) *why = m.error;
        return false;
    }

    uint32_t support_var = 0, c3_var = 0;
    if (!m.unique_name("support_buffer", &support_var, &reason)) {
        if (why) *why = reason;
        return false;
    }
    if (!m.unique_name("fp_c3", &c3_var, &reason)) {
        if (why) *why = reason;
        return false;
    }
    if (support_var == c3_var) {
        if (why) *why = "support_buffer and fp_c3 name the same variable";
        return false;
    }
    if (!variable_info(m, support_var, StorageUniform, nullptr, &reason, "support_buffer")) {
        if (why) *why = reason;
        return false;
    }
    if (!variable_info(m, c3_var, StorageUniform, nullptr, &reason, "fp_c3")) {
        if (why) *why = reason;
        return false;
    }

    auto chain_pointer_ok = [&](uint32_t result_id) -> bool {
        auto df = m.defs.find(result_id);
        if (df == m.defs.end()) return false;
        auto pt = m.type_pointer.find(df->second.type);
        return pt != m.type_pointer.end() && pt->second.first == StorageUniform && m.float32_scalar(pt->second.second);
    };
    auto add_chain = [&](std::unordered_set<uint32_t>& set, uint32_t id, const char* what) -> bool {
        if (set.count(id)) return true;
        if (set.size() >= kMaxTargets) {
            if (why) *why = std::string("too many ") + what + " access chains";
            return false;
        }
        if (!chain_pointer_ok(id)) {
            if (why) *why = std::string(what) + " access chain is not a Uniform pointer to a 32-bit float";
            return false;
        }
        set.insert(id);
        return true;
    };
    std::unordered_set<uint32_t> scale_ptrs, size_ptrs;
    for (size_t idx = 0; idx < m.insts.size(); ++idx) {
        const InstRec& rec = m.insts[idx];
        const uint32_t* d = &in[rec.at];
        if (rec.op != OpAccessChain && rec.op != OpInBoundsAccessChain) continue;
        if (rec.len == 6 && d[3] == support_var) {
            uint32_t first = 0, second = 0;
            if (!m.int_const(d[4], &first) || !m.int_const(d[5], &second)) continue;
            if (first == 5 && second == 0 && !add_chain(scale_ptrs, d[2], "support_buffer.render_scale[0]")) return false;
        } else if (rec.len == 7 && d[3] == c3_var) {
            uint32_t member = 0, element = 0, component = 0;
            if (!m.int_const(d[4], &member) || !m.int_const(d[5], &element) || !m.int_const(d[6], &component)) continue;
            if (member == 0 && element == 5 && component < 2 && !add_chain(size_ptrs, d[2], "fp_c3[5]")) return false;
        }
    }
    if (scale_ptrs.empty()) {
        if (why) *why = "no support_buffer.render_scale[0] access chain";
        return false;
    }
    if (size_ptrs.empty()) {
        if (why) *why = "no fp_c3[5].xy access chain";
        return false;
    }

    struct LoadRec {
        size_t inst = 0;
        uint32_t type = 0;
        uint32_t result_id = 0;
    };
    std::vector<LoadRec> scale_loads, size_loads;
    for (size_t idx = 0; idx < m.insts.size(); ++idx) {
        const InstRec& rec = m.insts[idx];
        if (rec.op != OpLoad) continue;
        const uint32_t* d = &in[rec.at];
        const uint32_t ptr = d[3];
        const bool is_scale = scale_ptrs.count(ptr) != 0;
        const bool is_size = size_ptrs.count(ptr) != 0;
        if (!is_scale && !is_size) continue;
        auto pd = m.defs.find(ptr);
        if (pd == m.defs.end()) {
            if (why) *why = "access chain result has no definition";
            return false;
        }
        auto pt = m.type_pointer.find(pd->second.type);
        if (pt == m.type_pointer.end() || pt->second.second != d[1]) {
            if (why) *why = "load type does not match its access chain pointer";
            return false;
        }
        if (!m.float32_scalar_or_vector(d[1])) {
            if (why) *why = "gather size or render scale is not a 32-bit floating-point value";
            return false;
        }
        if (is_scale) {
            if (scale_loads.size() >= kMaxTargets) {
                if (why) *why = "too many render scale loads";
                return false;
            }
            scale_loads.push_back({idx, d[1], d[2]});
        } else {
            if (size_loads.size() >= kMaxTargets) {
                if (why) *why = "too many gather size loads";
                return false;
            }
            size_loads.push_back({idx, d[1], d[2]});
        }
    }
    if (scale_loads.empty()) {
        if (why) *why = "no load of support_buffer.render_scale[0]";
        return false;
    }
    if (size_loads.empty()) {
        if (why) *why = "no load of fp_c3[5].xy";
        return false;
    }

    for (const LoadRec& s : size_loads) {
        std::string why2;
        if (!m.in_entry(s.inst, entry, nullptr, &why2)) {
            if (why) *why = why2;
            return false;
        }
    }
    LoadRec scale{};
    bool found_scale = false;
    for (const LoadRec& sl : scale_loads) {
        if (!m.in_entry(sl.inst, entry, nullptr, &reason)) continue;
        bool dominates_all = true;
        for (const LoadRec& s : size_loads) {
            if (!m.instruction_dominates(sl.inst, s.inst)) {
                dominates_all = false;
                break;
            }
        }
        if (dominates_all) {
            scale = sl;
            found_scale = true;
            break;
        }
    }
    if (!found_scale) {
        if (why) *why = "render scale load does not dominate every gather size load in the entry function";
        return false;
    }
    for (const LoadRec& s : size_loads) {
        if (s.type != scale.type) {
            if (why) *why = "gather size and render scale have incompatible types";
            return false;
        }
    }

    size_t already = 0;
    for (const LoadRec& s : size_loads) {
        if (s.inst + 1 < m.insts.size()) {
            const InstRec& nx = m.insts[s.inst + 1];
            const uint32_t* nd = &in[nx.at];
            if (nx.op == OpFMul && nx.len == 5 && nd[1] == s.type && nd[3] == s.result_id && nd[4] == scale.result_id &&
                nd[2] != s.result_id)
                ++already;
        }
    }
    if (already == size_loads.size()) {
        if (why) *why = "already transformed";
        return false;
    }
    if (already != 0) {
        if (why) *why = "gather size loads are partially transformed";
        return false;
    }

    const uint32_t first_new = m.bound;
    if (size_loads.size() > static_cast<size_t>(kMaxIdBound - first_new)) {
        if (why) *why = "SPIR-V ID bound has no room for the rewrite";
        return false;
    }
    if (in.size() > kMaxSpirvWords || size_loads.size() > (kMaxSpirvWords - in.size()) / 5) {
        if (why) *why = "rewritten module would be too large";
        return false;
    }
    std::vector<uint32_t> res;
    res.reserve(in.size() + size_loads.size() * 5);
    res.insert(res.end(), in.begin(), in.begin() + 5);
    size_t site = 0;
    uint32_t next_id = first_new;
    for (size_t idx = 0; idx < m.insts.size(); ++idx) {
        const InstRec& rec = m.insts[idx];
        const uint32_t* d = &in[rec.at];
        res.insert(res.end(), d, d + rec.len);
        if (site < size_loads.size() && size_loads[site].inst == idx) {
            const uint32_t fresh = next_id++;
            const size_t load_pos = res.size() - rec.len;
            res[load_pos + 2] = fresh;
            res.push_back((5u << 16) | OpFMul);
            res.push_back(size_loads[site].type);
            res.push_back(size_loads[site].result_id);
            res.push_back(fresh);
            res.push_back(scale.result_id);
            ++site;
        }
    }
    if (site != size_loads.size()) {
        if (why) *why = "incomplete gather size rewrite";
        return false;
    }
    res[3] = next_id;
    out = std::move(res);
    return true;
}

bool xb3_read_shadow_in_place(const std::vector<uint32_t>& in, const char* shadow_texture, std::vector<uint32_t>& out,
                              std::string* why) {
    if (why) why->clear();
    if (!shadow_texture || !*shadow_texture) {
        if (why) *why = "shadow texture name is empty";
        return false;
    }
    Xb3Module m(in);
    if (!m.parse() || !m.parse_functions() || !m.validate_functions()) {
        if (why) *why = m.error;
        return false;
    }
    size_t entry = 0;
    std::string reason;
    if (!m.entry_function(&entry, &reason)) {
        if (why) *why = reason;
        return false;
    }
    if (!m.compute_dominators(m.funcs[entry])) {
        if (why) *why = m.error;
        return false;
    }

    uint32_t depth_var = 0, shadow_var = 0;
    if (!m.unique_name("fp_t_tcb_E", &depth_var, &reason)) {
        if (why) *why = reason;
        return false;
    }
    if (!m.unique_name(shadow_texture, &shadow_var, &reason)) {
        if (why) *why = reason;
        return false;
    }
    if (depth_var == shadow_var) {
        if (why) *why = "depth and shadow names refer to the same variable";
        return false;
    }
    TexInfo depth_info, shadow_info;
    if (!texture_info(m, depth_var, &depth_info, &reason, "fp_t_tcb_E")) {
        if (why) *why = reason;
        return false;
    }
    if (!texture_info(m, shadow_var, &shadow_info, &reason, shadow_texture)) {
        if (why) *why = reason;
        return false;
    }

    std::unordered_map<uint32_t, int> taint;   // value id -> 1 depth, 2 shadow
    std::vector<SampleRec> depth_samples, shadow_samples;
    for (size_t idx = 0; idx < m.insts.size(); ++idx) {
        const InstRec& rec = m.insts[idx];
        const uint32_t* d = &in[rec.at];
        const uint32_t op = rec.op;
        if (op == OpLoad) {
            const uint32_t ptr = d[3];
            if (taint.count(ptr)) {
                if (why) *why = "texture value used as an OpLoad pointer";
                return false;
            }
            int kind = 0;
            if (ptr == depth_var) kind = 1;
            else if (ptr == shadow_var) kind = 2;
            if (kind) {
                const TexInfo& ti = kind == 1 ? depth_info : shadow_info;
                auto df = m.defs.find(d[2]);
                if (df == m.defs.end() || !m.type_valid(d[1])) {
                    if (why) *why = "texture load has no type";
                    return false;
                }
                const uint32_t loaded_pointee = m.vars.at(ptr).type;
                auto pt = m.type_pointer.find(loaded_pointee);
                if (pt == m.type_pointer.end() || pt->second.second != d[1]) {
                    if (why) *why = "texture load type does not match its variable";
                    return false;
                }
                if (ti.sampled_image_variable && d[1] == pt->second.second) {
                    // direct combined image sampler variable
                } else if (!ti.sampled_image_variable && d[1] == ti.image_type) {
                    // image variable: the sampled image is built by OpSampledImage
                } else {
                    if (why) *why = "texture load has an unexpected image type";
                    return false;
                }
                if (taint.size() >= kMaxTaintValues && !taint.count(d[2])) {
                    if (why) *why = "too many tracked texture values";
                    return false;
                }
                taint[d[2]] = kind;
            }
            continue;
        }
        if (op == OpSampledImage && rec.len == 5) {
            const bool image_tainted = taint.count(d[3]) != 0;
            const bool sampler_tainted = taint.count(d[4]) != 0;
            if (sampler_tainted) {
                if (why) *why = "texture value used as a sampler";
                return false;
            }
            if (image_tainted) {
                const int kind = taint[d[3]];
                const TexInfo& ti = kind == 1 ? depth_info : shadow_info;
                auto idf = m.defs.find(d[3]);
                auto rdf = m.defs.find(d[2]);
                auto sit = m.type_sampled_image.find(d[1]);
                auto sdf = m.defs.find(d[4]);
                if (idf == m.defs.end() || rdf == m.defs.end() || sdf == m.defs.end() || idf->second.type != ti.image_type ||
                    sit == m.type_sampled_image.end() || sit->second != ti.image_type || !m.type_sampler.count(sdf->second.type)) {
                    if (why) *why = "malformed OpSampledImage for a shadow or depth texture";
                    return false;
                }
                if (taint.size() >= kMaxTaintValues && !taint.count(d[2])) {
                    if (why) *why = "too many tracked texture values";
                    return false;
                }
                taint[d[2]] = kind;
            }
            continue;
        }
        if (op == OpImage && rec.len == 4) {
            if (taint.count(d[3])) {
                const int kind = taint[d[3]];
                const TexInfo& ti = kind == 1 ? depth_info : shadow_info;
                auto df = m.defs.find(d[3]);
                auto sit = m.type_sampled_image.find(df == m.defs.end() ? 0u : df->second.type);
                auto rdf = m.defs.find(d[2]);
                if (df == m.defs.end() || rdf == m.defs.end() || sit == m.type_sampled_image.end() || sit->second != ti.image_type ||
                    !m.type_valid(d[1]) || m.type_image.find(d[1]) == m.type_image.end()) {
                    if (why) *why = "malformed OpImage for a shadow or depth texture";
                    return false;
                }
                if (taint.size() >= kMaxTaintValues && !taint.count(d[2])) {
                    if (why) *why = "too many tracked texture values";
                    return false;
                }
                taint[d[2]] = kind;
            }
            continue;
        }
        if (op == OpCopyObject && rec.len == 4) {
            if (taint.count(d[3])) {
                auto rdf = m.defs.find(d[2]);
                auto df = m.defs.find(d[3]);
                if (rdf == m.defs.end() || df == m.defs.end() || rdf->second.type != df->second.type) {
                    if (why) *why = "malformed OpCopyObject of a texture value";
                    return false;
                }
                if (taint.size() >= kMaxTaintValues && !taint.count(d[2])) {
                    if (why) *why = "too many tracked texture values";
                    return false;
                }
                taint[d[2]] = taint[d[3]];
            }
            continue;
        }
        if (op == OpImageSampleImplicitLod) {
            if (rec.len < 5) {
                if (why) *why = "short OpImageSampleImplicitLod instruction";
                return false;
            }
            bool any_extra_tainted = taint.count(d[4]) != 0;
            for (size_t k = 5; k < rec.len; ++k)
                if (taint.count(d[k])) any_extra_tainted = true;
            if (any_extra_tainted) {
                if (why) *why = "texture value used as a sample coordinate or image operand";
                return false;
            }
            auto si = taint.find(d[3]);
            if (si == taint.end()) continue;
            const int kind = si->second;
            const TexInfo& ti = kind == 1 ? depth_info : shadow_info;
            auto idf = m.defs.find(d[3]);
            auto rdf = m.defs.find(d[2]);
            auto sit = m.type_sampled_image.find(idf == m.defs.end() ? 0u : idf->second.type);
            if (idf == m.defs.end() || rdf == m.defs.end() || !m.type_valid(d[1]) || !m.float32_scalar_or_vector(d[1]) ||
                sit == m.type_sampled_image.end() || sit->second != ti.image_type) {
                if (why) *why = "malformed implicit sample of a shadow or depth texture";
                return false;
            }
            if (!validate_coordinate(m, d[4], nullptr, &reason)) {
                if (why) *why = reason;
                return false;
            }
            SampleRec s{idx, d[1], d[2], d[3], d[4], kind};
            if (kind == 1) {
                if (depth_samples.size() >= kMaxTargets) {
                    if (why) *why = "too many depth samples";
                    return false;
                }
                depth_samples.push_back(s);
            } else {
                if (shadow_samples.size() >= kMaxTargets) {
                    if (why) *why = "too many shadow samples";
                    return false;
                }
                shadow_samples.push_back(s);
            }
            continue;
        }
        if (op >= OpImageQueryFormat && op <= OpImageQuerySamples) {
            bool bad = false;
            for (size_t k = 4; k < rec.len; ++k)
                if (taint.count(d[k])) bad = true;
            if (bad) {
                if (why) *why = "texture value used as an image query operand";
                return false;
            }
            continue;
        }
        if (m.inst_func[idx] != SIZE_MAX) {
            for (size_t k = 1; k < rec.len; ++k) {
                if (taint.count(d[k])) {
                    if (why) *why = "texture value used by an unsupported instruction";
                    return false;
                }
            }
        }
    }
    if (depth_samples.empty()) {
        if (why) *why = "no implicit sample of fp_t_tcb_E";
        return false;
    }
    if (shadow_samples.empty()) {
        if (why) *why = "no implicit sample of the shadow texture";
        return false;
    }

    for (const SampleRec& s : depth_samples) {
        std::string why2;
        if (!m.in_entry(s.inst, entry, nullptr, &why2)) {
            if (why) *why = why2;
            return false;
        }
        if (!validate_coordinate(m, s.coord, nullptr, &reason)) {
            if (why) *why = reason;
            return false;
        }
    }
    for (const SampleRec& s : shadow_samples) {
        std::string why2;
        if (!m.in_entry(s.inst, entry, nullptr, &why2)) {
            if (why) *why = why2;
            return false;
        }
        uint32_t coord_type = 0;
        if (!validate_coordinate(m, s.coord, &coord_type, &reason)) {
            if (why) *why = reason;
            return false;
        }
    }

    SampleRec depth{};
    uint32_t place_type = 0;
    bool found_depth = false;
    for (const SampleRec& ds : depth_samples) {
        if (!validate_coordinate(m, ds.coord, &place_type, &reason)) continue;
        bool dominates_all = true;
        for (const SampleRec& ss : shadow_samples) {
            if (!m.instruction_dominates(ds.inst, ss.inst)) {
                dominates_all = false;
                break;
            }
        }
        if (dominates_all) {
            depth = ds;
            found_depth = true;
            break;
        }
    }
    if (!found_depth) {
        if (why) *why = "depth sample does not dominate every shadow sample in the entry function";
        return false;
    }
    auto pdef = m.defs.find(depth.coord);
    if (pdef == m.defs.end() || pdef->second.type != place_type) {
        if (why) *why = "depth sample coordinate has no usable definition";
        return false;
    }
    if (!m.def_dominates(pdef->second, depth.inst)) {
        if (why) *why = "depth sample coordinate does not dominate the depth sample";
        return false;
    }
    for (const SampleRec& ss : shadow_samples) {
        auto sdef = m.defs.find(ss.coord);
        if (sdef == m.defs.end() || sdef->second.type != place_type) {
            if (why) *why = "shadow sample coordinate has a different type from the depth coordinate";
            return false;
        }
        if (!m.def_dominates(pdef->second, ss.inst)) {
            if (why) *why = "depth sample coordinate does not dominate every shadow sample";
            return false;
        }
        if (!m.def_dominates(sdef->second, ss.inst)) {
            if (why) *why = "shadow sample coordinate does not dominate its sample";
            return false;
        }
    }

    size_t already = 0;
    for (const SampleRec& ss : shadow_samples) {
        const InstRec& rec = m.insts[ss.inst];
        if (in[rec.at + 4] == depth.coord) ++already;
    }
    if (already == shadow_samples.size()) {
        if (why) *why = "already transformed";
        return false;
    }
    if (already != 0) {
        if (why) *why = "shadow samples are partially transformed";
        return false;
    }
    std::vector<uint32_t> res = in;
    for (const SampleRec& ss : shadow_samples) {
        const InstRec& rec = m.insts[ss.inst];
        if (rec.at + 4 >= res.size()) {
            if (why) *why = "truncated shadow sample";
            return false;
        }
        res[rec.at + 4] = depth.coord;
    }
    out = std::move(res);
    return true;
}

namespace {

const std::unordered_set<std::string>& ao_gather_hashes() {
    static const std::unordered_set<std::string> hashes = {
        "c43c06613749c77f", "d77f59343dd6a5c0", "0697f02762b19a22", "efc13140a9a6bf1a",
        "a115b587bd1cd043", "9abc894863075890", "048453f95517a726", "4e487c8d1a2eb3c3"};
    return hashes;
}

const std::unordered_map<std::string, const char*>& shadow_texture_hashes() {
    static const std::unordered_map<std::string, const char*> hashes = {
        {"0512459d31875858", "fp_t_tcb_14"}, {"0f14fe7dbbcf04ba", "fp_t_tcb_14"}, {"22ac328faed36153", "fp_t_tcb_14"},
        {"43bf41d69da2e2d5", "fp_t_tcb_14"}, {"6953df8313816f70", "fp_t_tcb_14"}, {"6e37b35e0bae6da9", "fp_t_tcb_14"},
        {"72941c4ed52536c2", "fp_t_tcb_14"}, {"7e9e896bd387b117", "fp_t_tcb_14"}, {"d81bf63c6e1f7eed", "fp_t_tcb_14"},
        {"e13ba44f71db3c8c", "fp_t_tcb_14"}, {"f92d353161ef5fa3", "fp_t_tcb_14"}, {"f95d880e82fd41c4", "fp_t_tcb_14"},
        {"5b319d63c3c8f4a5", "fp_t_tcb_16"}, {"89b9f178e6a13ed2", "fp_t_tcb_16"}, {"93f278afe19f7d59", "fp_t_tcb_16"},
        {"ccf346eb8430f9f3", "fp_t_tcb_16"}};
    return hashes;
}

bool xb3_title_ok(std::string* why) {
    const nxrt::game::Info& g = nxrt::game::info();
    if (!g.id || std::strcmp(g.id, "xc3ns2") != 0) {
        if (why) *why = "the registered title id is not xc3ns2";
        return false;
    }
    if (!g.version || std::strcmp(g.version, "3.0.0") != 0) {
        if (why) *why = "the registered title version is not 3.0.0";
        return false;
    }
    if (g.program_id != 0x010074F013262000ull) {
        if (why) *why = "the registered title program id is not 0x010074F013262000";
        return false;
    }
    return true;
}

void log_once(const std::string& key, bool warning, const std::string& msg) {
    static std::mutex mu;
    static std::unordered_set<std::string> seen;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (!seen.insert(key).second) return;
    }
    if (warning) NXLOG_W("nvn", "xb3 shader fix: %s", msg.c_str());
    else NXLOG_I("nvn", "xb3 shader fix: %s", msg.c_str());
}

struct ShaderFixSessionState {
    std::mutex mu;
    std::condition_variable cv;
    bool active = false;
    bool resetting = false;
    int in_flight = 0;
    bool ao_enabled = false;
    bool shadow_enabled = false;
    bool ao_applied = false;
    bool ao_declined = false;
    bool shadow_applied = false;
    bool shadow_declined = false;
};

ShaderFixSessionState& session_state() {
    static ShaderFixSessionState state;
    return state;
}

const char* const kAoKey = "xb3_ao_grid_fix";
const char* const kShadowKey = "xb3_shadow_edge_fix";

// Caller holds mu; captures the session once, before any shader can use it.
void capture_session_locked(ShaderFixSessionState& s) {
    const bool supported = xb3_title_ok(nullptr);
    s.ao_enabled = supported && nxrt::config_get_bool("nvn", kAoKey, false);
    s.shadow_enabled = supported && nxrt::config_get_bool("nvn", kShadowKey, false);
    s.ao_applied = false;
    s.ao_declined = false;
    s.shadow_applied = false;
    s.shadow_declined = false;
    s.active = true;
}

void note_outcome(bool shadow, bool changed) {
    ShaderFixSessionState& s = session_state();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.active) return;
    if (shadow) (changed ? s.shadow_applied : s.shadow_declined) = true;
    else (changed ? s.ao_applied : s.ao_declined) = true;
}

}  // namespace

bool xb3_shader_fix_title_supported() { return xb3_title_ok(nullptr); }

void xb3_shader_fix_session_reset() {
    ShaderFixSessionState& s = session_state();
    std::unique_lock<std::mutex> lk(s.mu);
    s.cv.wait(lk, [&] { return !s.resetting; });
    s.resetting = true;
    s.cv.wait(lk, [&] { return s.in_flight == 0; });
    s.active = false;
    s.ao_enabled = false;
    s.shadow_enabled = false;
    s.ao_applied = false;
    s.ao_declined = false;
    s.shadow_applied = false;
    s.shadow_declined = false;
    s.resetting = false;
    s.cv.notify_all();
}

void xb3_shader_fix_session_begin() {
    ShaderFixSessionState& s = session_state();
    std::unique_lock<std::mutex> lk(s.mu);
    s.cv.wait(lk, [&] { return !s.resetting; });
    if (s.active) return;
    capture_session_locked(s);
}

Xb3ShaderFixSession xb3_shader_fix_session() {
    ShaderFixSessionState& s = session_state();
    std::unique_lock<std::mutex> lk(s.mu);
    s.cv.wait(lk, [&] { return !s.resetting; });
    Xb3ShaderFixSession out;
    out.active = s.active;
    out.ao_enabled = s.ao_enabled;
    out.shadow_enabled = s.shadow_enabled;
    out.ao_applied = s.ao_applied;
    out.ao_declined = s.ao_declined;
    out.shadow_applied = s.shadow_applied;
    out.shadow_declined = s.shadow_declined;
    return out;
}

Xb3ShaderFixOutcome xb3_shader_fix_outcome(bool enabled, bool applied, bool declined) {
    if (!enabled) return Xb3ShaderFixOutcome::Off;
    if (applied && declined) return Xb3ShaderFixOutcome::PatchedAndDeclined;
    if (applied) return Xb3ShaderFixOutcome::Patched;
    if (declined) return Xb3ShaderFixOutcome::Declined;
    return Xb3ShaderFixOutcome::Waiting;
}

bool xb3_shader_fix_saved_enabled(bool shadow) {
    return nxrt::config_get_bool("nvn", shadow ? kShadowKey : kAoKey, false);
}

bool xb3_shader_fix_saved_from_env(bool shadow) {
    return std::strcmp(nxrt::config_source("nvn", shadow ? kShadowKey : kAoKey), "env") == 0;
}

bool xb3_shader_fix_save(bool shadow, bool enabled, std::string* err) {
    return nxrt::config_write("nvn", shadow ? kShadowKey : kAoKey, enabled ? "1" : "0", err);
}

bool xb3_apply_shader_fixes(const std::string& hash, ShaderStage stage, std::vector<uint32_t>& words, std::string* why) {
    if (why) why->clear();
    if (stage != ShaderStage::Fragment) {
        if (why) *why = "shader " + hash + " is not a fragment stage; skipped";
        return false;
    }
    const bool ao_hash = ao_gather_hashes().count(hash) != 0;
    const auto sit = shadow_texture_hashes().find(hash);
    const bool shadow_hash = sit != shadow_texture_hashes().end();
    if (!ao_hash && !shadow_hash) return false;

    std::string reason;
    if (!xb3_title_ok(&reason)) {
        if (why) *why = reason;
        return false;
    }

    ShaderFixSessionState& session = session_state();
    bool ao_on = false, shadow_on = false;
    {
        std::unique_lock<std::mutex> lk(session.mu);
        session.cv.wait(lk, [&] { return !session.resetting; });
        if (!session.active) capture_session_locked(session);
        ao_on = session.ao_enabled;
        shadow_on = session.shadow_enabled;
        if ((!ao_on || !ao_hash) && (!shadow_on || !shadow_hash)) return false;
        ++session.in_flight;
    }
    struct InFlight {
        ShaderFixSessionState& s;
        ~InFlight() {
            std::lock_guard<std::mutex> lk(s.mu);
            if (--s.in_flight == 0) s.cv.notify_all();
        }
    } in_flight{session};
    const bool ao_match = ao_on && ao_hash;
    const bool shadow_match = shadow_on && shadow_hash;

    bool changed = false;
    if (ao_match) {
        std::vector<uint32_t> patched;
        std::string r;
        if (xb3_scale_ao_gather_size(words, patched, &r)) {
            words = std::move(patched);
            changed = true;
            note_outcome(false, true);
            log_once("ao:" + hash, false, "shader " + hash + ": occlusion gather grid fix applied (" + std::to_string(words.size()) +
                                              " SPIR-V words)");
        } else {
            if (why) *why = r;
            note_outcome(false, false);
            log_once("ao-declined:" + hash, true, "shader " + hash + ": occlusion gather grid fix declined: " + r);
        }
    }
    if (shadow_match) {
        std::vector<uint32_t> patched;
        std::string r;
        if (xb3_read_shadow_in_place(words, sit->second, patched, &r)) {
            words = std::move(patched);
            changed = true;
            note_outcome(true, true);
            log_once("shadow:" + hash, false, "shader " + hash + ": shadow edge fix applied");
        } else {
            if (why) *why = r;
            note_outcome(true, false);
            log_once("shadow-declined:" + hash, true, "shader " + hash + ": shadow edge fix declined: " + r);
        }
    }
    return changed;
}

}  // namespace nxrt::nvn::be
