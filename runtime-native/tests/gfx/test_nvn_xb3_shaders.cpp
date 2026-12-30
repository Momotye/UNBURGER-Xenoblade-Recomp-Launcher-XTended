// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade 3 fragment shader rewrites (src/gfx/nvn/nvn_xb3_shaders.{h,cpp}) and their shader cache integration.
// Every positive case builds a small synthetic SPIR-V module. Setting NXRT_XB3_SPIRV_EXPORT_DIR to a fresh, empty,
// non-symlink directory exports the synthetic positive inputs and outputs for an external validation run with
// /usr/bin/spirv-val --target-env vulkan1.3. This test never launches a validator and never claims validation
// succeeded. No retail shader or game asset is used.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include "nxrt/win_compat.h"
#endif

#include "nvn_shaders.h"
#include "nvn_xb3_shaders.h"
#include "nxrt/config.h"
#include "nxrt/game.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_nvn_xb3_shaders)

using namespace nxrt::nvn::be;
namespace fs = std::filesystem;

namespace {

constexpr uint32_t kOpName = 5;
constexpr uint32_t kOpEntryPoint = 15;
constexpr uint32_t kOpExecutionMode = 16;
constexpr uint32_t kOpCapability = 17;
constexpr uint32_t kOpTypeBool = 20;
constexpr uint32_t kOpTypeInt = 21;
constexpr uint32_t kOpTypeFloat = 22;
constexpr uint32_t kOpTypeVector = 23;
constexpr uint32_t kOpTypeImage = 25;
constexpr uint32_t kOpTypeSampler = 26;
constexpr uint32_t kOpTypeSampledImage = 27;
constexpr uint32_t kOpTypeArray = 28;
constexpr uint32_t kOpTypeStruct = 30;
constexpr uint32_t kOpTypePointer = 32;
constexpr uint32_t kOpConstant = 43;
constexpr uint32_t kOpConstantComposite = 44;
constexpr uint32_t kOpConstantTrue = 41;
constexpr uint32_t kOpFunction = 54;
constexpr uint32_t kOpFunctionEnd = 56;
constexpr uint32_t kOpVariable = 59;
constexpr uint32_t kOpLoad = 61;
constexpr uint32_t kOpStore = 62;
constexpr uint32_t kOpAccessChain = 65;
constexpr uint32_t kOpDecorate = 71;
constexpr uint32_t kOpMemberDecorate = 72;
constexpr uint32_t kOpCompositeConstruct = 80;
constexpr uint32_t kOpSampledImage = 86;
constexpr uint32_t kOpImageSampleImplicitLod = 87;
constexpr uint32_t kOpFAdd = 129;
constexpr uint32_t kOpFMul = 133;
constexpr uint32_t kOpAtomicStore = 228;
constexpr uint32_t kOpLabel = 248;
constexpr uint32_t kOpBranch = 249;
constexpr uint32_t kOpBranchConditional = 250;
constexpr uint32_t kOpReturn = 253;
constexpr uint32_t kDecorationBlock = 2;
constexpr uint32_t kDecorationArrayStride = 6;
constexpr uint32_t kDecorationLocation = 30;
constexpr uint32_t kDecorationBinding = 33;
constexpr uint32_t kDecorationDescriptorSet = 34;
constexpr uint32_t kDecorationOffset = 35;

void append_string(std::vector<uint32_t>& out, const char* s) {
    const size_t n = std::strlen(s) + 1;
    const size_t words = (n + 3) / 4;
    const size_t start = out.size();
    out.resize(start + words, 0u);
    std::memcpy(out.data() + start, s, n);
}

struct SpvBuilder {
    std::vector<uint32_t> w = {0x07230203u, 0x00010000u, 0u, 0u, 0u};
    uint32_t next_id = 1;

    uint32_t id() { return next_id++; }
    void emit_vec(uint32_t op, const std::vector<uint32_t>& operands) {
        w.push_back((static_cast<uint32_t>(operands.size() + 1) << 16) | op);
        w.insert(w.end(), operands.begin(), operands.end());
    }
    void emit(uint32_t op) { emit_vec(op, {}); }
    void emit(uint32_t op, std::initializer_list<uint32_t> operands) {
        emit_vec(op, std::vector<uint32_t>(operands));
    }
    void name(uint32_t target, const char* s) {
        std::vector<uint32_t> operands = {target};
        append_string(operands, s);
        emit_vec(kOpName, operands);
    }
    void entry_vec(uint32_t model, uint32_t func, const char* s, const std::vector<uint32_t>& iface) {
        std::vector<uint32_t> operands = {model, func};
        append_string(operands, s);
        operands.insert(operands.end(), iface.begin(), iface.end());
        emit_vec(kOpEntryPoint, operands);
    }
    void entry(uint32_t model, uint32_t func, const char* s, std::initializer_list<uint32_t> iface) {
        entry_vec(model, func, s, std::vector<uint32_t>(iface));
    }
    void decorate(uint32_t target, uint32_t decoration) { emit(kOpDecorate, {target, decoration}); }
    void decorate(uint32_t target, uint32_t decoration, uint32_t value) {
        emit(kOpDecorate, {target, decoration, value});
    }
    void member_decorate(uint32_t type, uint32_t member, uint32_t decoration, uint32_t value) {
        emit(kOpMemberDecorate, {type, member, decoration, value});
    }
    void finish(uint32_t bound_override = 0) { w[3] = bound_override ? bound_override : next_id; }
};

bool load_words(const fs::path& p, std::vector<uint32_t>& out) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const std::streamsize n = f.tellg();
    if (n <= 0 || n % 4) return false;
    f.seekg(0);
    out.resize(static_cast<size_t>(n) / 4);
    return bool(f.read(reinterpret_cast<char*>(out.data()), n));
}

bool write_words(const fs::path& p, const std::vector<uint32_t>& w) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
    return bool(f);
}

constexpr const char* kExportDirEnv = "NXRT_XB3_SPIRV_EXPORT_DIR";

bool safe_spirv_tag(const char* tag, std::string* out) {
    if (!tag || !*tag || !out) return false;
    const size_t n = std::strlen(tag);
    if (n > 32) return false;
    std::string s;
    s.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(tag[i]);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
        s.push_back(static_cast<char>(c));
    }
    if (s == "." || s == "..") return false;
    *out = std::move(s);
    return true;
}

bool synthetic_export_tag(const std::string& tag) {
    return tag == "ao_input" || tag == "ao_output" || tag == "shadow_input" || tag == "shadow_output" ||
           tag == "shadow_sep_input" || tag == "shadow_sep_output";
}

bool path_has_dot_components(const fs::path& p) {
    for (const fs::path& part : p) {
        if (part == fs::path(".") || part == fs::path("..")) return true;
    }
    return false;
}

struct ExportState {
    bool enabled = false;
    bool ok = false;
    fs::path dir;
    std::string error;
};

ExportState init_export_state() {
    ExportState st;
    const char* env = std::getenv(kExportDirEnv);
    if (!env || !*env) {
        st.enabled = false;
        st.ok = true;
        return st;
    }
    st.enabled = true;
    const fs::path raw(env);
    if (!raw.is_absolute()) {
        st.error = "export directory must be an absolute path";
        return st;
    }
    if (path_has_dot_components(raw)) {
        st.error = "export directory must not contain . or .. components";
        return st;
    }
    std::error_code ec;
    const fs::file_status sst = fs::symlink_status(raw, ec);
    if (!ec && fs::is_symlink(sst)) {
        st.error = "export directory must not be a symlink";
        return st;
    }
    if (!ec && fs::exists(sst)) {
        if (!fs::is_directory(sst)) {
            st.error = "export path is not a directory";
            return st;
        }
        fs::directory_iterator it(raw, ec);
        if (ec) {
            st.error = "cannot inspect export directory";
            return st;
        }
        if (it != fs::directory_iterator()) {
            st.error = "export directory must be fresh and empty";
            return st;
        }
    } else {
        if (ec && ec != std::errc::no_such_file_or_directory) {
            st.error = "cannot inspect export directory";
            return st;
        }
        if (!fs::create_directory(raw, ec) || ec) {
            st.error = "cannot create export directory";
            return st;
        }
    }
    st.dir = raw;
    st.ok = true;
    return st;
}

const ExportState& export_state() {
    static const ExportState st = init_export_state();
    return st;
}

const std::string& export_error() { return export_state().error; }

bool write_new_words(const fs::path& p, const std::vector<uint32_t>& w) {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(p, ec);
    if (!ec) {
        if (fs::exists(st) || fs::is_symlink(st)) return false;
    } else if (ec != std::errc::no_such_file_or_directory) {
        return false;
    }
    std::ofstream f(p, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
    f.flush();
    if (!f) {
        std::error_code rm;
        fs::remove(p, rm);
        return false;
    }
    return true;
}

bool export_spirv(const std::vector<uint32_t>& w, const char* tag) {
    const ExportState& st = export_state();
    if (!st.enabled) return true;
    if (!st.ok) return false;
    std::string safe;
    if (!safe_spirv_tag(tag, &safe) || !synthetic_export_tag(safe)) return false;
    return write_new_words(st.dir / (safe + ".spv"), w);
}

struct ScopedTitle {
    const nxrt::game::Info* prev = nxrt::game::current();
    nxrt::game::Info info;
    ScopedTitle(const char* id, const char* version, uint64_t program_id) {
        info.id = id;
        info.version = version;
        info.program_id = program_id;
        nxrt::game::set_current(&info);
    }
    ~ScopedTitle() { nxrt::game::set_current(prev); }
};

void set_fix_config(bool ao, bool shadow) {
    nxrt::config_set("nvn", "xb3_ao_grid_fix", ao ? "1" : "0");
    nxrt::config_set("nvn", "xb3_shadow_edge_fix", shadow ? "1" : "0");
}

struct FixConfigGuard {
    std::string ao, shadow;
    FixConfigGuard()
        : ao(nxrt::config_get_str("nvn", "xb3_ao_grid_fix", "0")),
          shadow(nxrt::config_get_str("nvn", "xb3_shadow_edge_fix", "0")) {
        xb3_shader_fix_session_reset();
    }
    ~FixConfigGuard() {
        xb3_shader_fix_session_reset();
        nxrt::config_set("nvn", "xb3_ao_grid_fix", ao.c_str());
        nxrt::config_set("nvn", "xb3_shadow_edge_fix", shadow.c_str());
    }
};

// Sets both saved switches and starts a fresh shader-fix session that captures them.
void set_fix_config_session(bool ao, bool shadow) {
    set_fix_config(ao, shadow);
    xb3_shader_fix_session_reset();
    xb3_shader_fix_session_begin();
}

// Sets one environment variable for a test and restores the previous state on scope exit.
struct EnvVarGuard {
    std::string name;
    std::string previous;
    bool had_previous = false;
    EnvVarGuard(const char* n, const char* value) : name(n) {
        const char* old = std::getenv(n);
        if (old) {
            had_previous = true;
            previous = old;
        }
        _putenv_s(name.c_str(), value);
    }
    void clear() { _putenv_s(name.c_str(), ""); }
    ~EnvVarGuard() { _putenv_s(name.c_str(), had_previous ? previous.c_str() : ""); }
};

bool same_reflection(const ShaderReflection& a, const ShaderReflection& b) {
    if (a.stage != b.stage || a.entry != b.entry || a.bindings.size() != b.bindings.size()) return false;
    for (size_t i = 0; i < a.bindings.size(); ++i) {
        const DescriptorBinding& x = a.bindings[i];
        const DescriptorBinding& y = b.bindings[i];
        if (x.set != y.set || x.binding != y.binding || x.type != y.type || x.name != y.name) return false;
    }
    return true;
}

// ---- AO gather module -----------------------------------------------------------------------------------------------

enum class AoMode {
    Normal,
    WrongStage,
    MissingSupportName,
    DuplicateSupportName,
    MissingC3Name,
    MissingConstant,
    WrongC3Member,
    IntSizeType,
    MismatchedTypes,
    SizeBeforeScale,
    SplitDominance,
    HelperSizeLoad,
    AtomicStore,
};

struct AoBuilt {
    std::vector<uint32_t> words;
    uint32_t fp_c3 = 0, support = 0, out = 0;
    uint32_t scale_ptr = 0, scale = 0, size_ptr = 0, size = 0;
};

AoBuilt build_ao(AoMode mode = AoMode::Normal, uint32_t bound_override = 0, bool truncate = false) {
    SpvBuilder b;
    const uint32_t ty_void = b.id(), ty_fn = b.id(), ty_float = b.id(), ty_v4 = b.id(), ty_int = b.id(), ty_uint = b.id();
    const uint32_t c0 = b.id(), c1 = b.id(), c5 = b.id(), c4u = b.id();
    const uint32_t arr_v4 = b.id(), st_c3 = b.id(), arr_f = b.id(), st_sup = b.id();
    const uint32_t p_u_float = b.id(), p_u_c3 = b.id(), p_u_sup = b.id(), p_out_v4 = b.id();
    const uint32_t p_u_int = (mode == AoMode::IntSizeType || mode == AoMode::MismatchedTypes) ? b.id() : 0;
    const uint32_t p_u_v4 = (mode == AoMode::MismatchedTypes) ? b.id() : 0;
    const uint32_t ty_bool = (mode == AoMode::SplitDominance) ? b.id() : 0;
    const uint32_t c_true = (mode == AoMode::SplitDominance) ? b.id() : 0;
    const uint32_t fp_c3 = b.id(), support = b.id(), out = b.id();
    const uint32_t fn_main = b.id(), lbl_main = b.id();
    const uint32_t scale_ptr = b.id(), scale = b.id(), size_ptr = b.id(), size = b.id(), comp = b.id();
    const uint32_t fn_helper = (mode == AoMode::HelperSizeLoad) ? b.id() : 0;
    const uint32_t lbl_helper = (mode == AoMode::HelperSizeLoad) ? b.id() : 0;
    const uint32_t h_size_ptr = (mode == AoMode::HelperSizeLoad) ? b.id() : 0;
    const uint32_t h_size = (mode == AoMode::HelperSizeLoad) ? b.id() : 0;
    const uint32_t lbl_then = (mode == AoMode::SplitDominance) ? b.id() : 0;
    const uint32_t lbl_else = (mode == AoMode::SplitDominance) ? b.id() : 0;
    const uint32_t lbl_merge = (mode == AoMode::SplitDominance) ? b.id() : 0;

    b.emit(kOpCapability, {1u});
    b.emit(14u, {0u, 1u});   // OpMemoryModel Logical GLSL450
    const uint32_t entry_model = mode == AoMode::WrongStage ? 0u : 4u;
    b.entry(entry_model, fn_main, "main", {out});
    b.emit(kOpExecutionMode, {fn_main, 7u});   // OriginUpperLeft
    if (mode != AoMode::MissingSupportName) b.name(support, "support_buffer");
    if (mode == AoMode::DuplicateSupportName) b.name(support, "support_buffer");
    if (mode != AoMode::MissingC3Name) b.name(fp_c3, "fp_c3");
    b.decorate(arr_v4, kDecorationArrayStride, 16u);
    b.decorate(arr_f, kDecorationArrayStride, 16u);
    b.decorate(st_c3, kDecorationBlock);
    b.decorate(st_sup, kDecorationBlock);
    b.member_decorate(st_c3, 0u, kDecorationOffset, 0u);
    b.member_decorate(st_sup, 0u, kDecorationOffset, 0u);
    b.member_decorate(st_sup, 1u, kDecorationOffset, 4u);
    b.member_decorate(st_sup, 2u, kDecorationOffset, 8u);
    b.member_decorate(st_sup, 3u, kDecorationOffset, 12u);
    b.member_decorate(st_sup, 4u, kDecorationOffset, 16u);
    b.member_decorate(st_sup, 5u, kDecorationOffset, 32u);
    b.decorate(fp_c3, kDecorationDescriptorSet, 0u);
    b.decorate(fp_c3, kDecorationBinding, 22u);
    b.decorate(support, kDecorationDescriptorSet, 0u);
    b.decorate(support, kDecorationBinding, 0u);
    b.decorate(out, kDecorationLocation, 0u);

    b.emit(19u, {ty_void});             // OpTypeVoid
    b.emit(33u, {ty_fn, ty_void});      // OpTypeFunction
    b.emit(kOpTypeFloat, {ty_float, 32u});
    b.emit(kOpTypeVector, {ty_v4, ty_float, 4u});
    b.emit(kOpTypeInt, {ty_int, 32u, 1u});
    b.emit(kOpTypeInt, {ty_uint, 32u, 0u});
    if (mode == AoMode::SplitDominance) {
        b.emit(kOpTypeBool, {ty_bool});
        b.emit(kOpConstantTrue, {ty_bool, c_true});
    }
    b.emit(kOpConstant, {ty_int, c0, 0u});
    b.emit(kOpConstant, {ty_int, c1, 1u});
    b.emit(kOpConstant, {ty_int, c5, 5u});
    b.emit(kOpConstant, {ty_uint, c4u, 16u});
    b.emit(kOpTypeArray, {arr_v4, ty_v4, c4u});
    b.emit(kOpTypeStruct, {st_c3, arr_v4});
    b.emit(kOpTypeArray, {arr_f, ty_float, c4u});
    b.emit(kOpTypeStruct, {st_sup, ty_float, ty_float, ty_float, ty_float, ty_float, arr_f});
    b.emit(kOpTypePointer, {p_u_float, 2u, ty_float});
    b.emit(kOpTypePointer, {p_u_c3, 2u, st_c3});
    b.emit(kOpTypePointer, {p_u_sup, 2u, st_sup});
    b.emit(kOpTypePointer, {p_out_v4, 3u, ty_v4});
    if (p_u_int) b.emit(kOpTypePointer, {p_u_int, 2u, ty_int});
    if (p_u_v4) b.emit(kOpTypePointer, {p_u_v4, 2u, ty_v4});
    b.emit(kOpVariable, {p_u_c3, fp_c3, 2u});
    b.emit(kOpVariable, {p_u_sup, support, 2u});
    b.emit(kOpVariable, {p_out_v4, out, 3u});

    const uint32_t size_ptr_ty = mode == AoMode::IntSizeType ? p_u_int : p_u_float;
    const uint32_t size_ty = mode == AoMode::IntSizeType ? ty_int : ty_float;
    const uint32_t scale_ptr_ty = mode == AoMode::MismatchedTypes ? p_u_v4 : p_u_float;
    const uint32_t scale_ty = mode == AoMode::MismatchedTypes ? ty_v4 : ty_float;

    b.emit(kOpFunction, {ty_void, fn_main, 0u, ty_fn});

    if (mode == AoMode::SplitDominance) {
        b.emit(kOpLabel, {lbl_main});
        b.emit(247u, {lbl_merge, 0u});   // OpSelectionMerge
        b.emit(kOpBranchConditional, {c_true, lbl_then, lbl_else});
        b.emit(kOpLabel, {lbl_then});
        b.emit_vec(kOpAccessChain, std::vector<uint32_t>{scale_ptr_ty, scale_ptr, support, c5, c0});
        b.emit_vec(kOpLoad, std::vector<uint32_t>{scale_ty, scale, scale_ptr});
        b.emit(kOpBranch, {lbl_merge});
        b.emit(kOpLabel, {lbl_else});
        b.emit_vec(kOpAccessChain, std::vector<uint32_t>{size_ptr_ty, size_ptr, fp_c3, c0, c5, c0});
        b.emit_vec(kOpLoad, std::vector<uint32_t>{size_ty, size, size_ptr});
        b.emit(kOpBranch, {lbl_merge});
        b.emit(kOpLabel, {lbl_merge});
        b.emit(kOpReturn);
    } else if (mode == AoMode::HelperSizeLoad) {
        b.emit(kOpLabel, {lbl_main});
        b.emit_vec(kOpAccessChain, std::vector<uint32_t>{scale_ptr_ty, scale_ptr, support, c5, c0});
        b.emit_vec(kOpLoad, std::vector<uint32_t>{scale_ty, scale, scale_ptr});
        b.emit(kOpReturn);
        b.emit(kOpFunctionEnd);
        b.emit(kOpFunction, {ty_void, fn_helper, 0u, ty_fn});
        b.emit(kOpLabel, {lbl_helper});
        b.emit_vec(kOpAccessChain, std::vector<uint32_t>{size_ptr_ty, h_size_ptr, fp_c3, c0, c5, c0});
        b.emit_vec(kOpLoad, std::vector<uint32_t>{size_ty, h_size, h_size_ptr});
        b.emit(kOpReturn);
        b.emit(kOpFunctionEnd);
    } else {
        b.emit(kOpLabel, {lbl_main});
        const uint32_t c3_member = mode == AoMode::WrongC3Member ? c1 : c0;
        if (mode == AoMode::SizeBeforeScale) {
            b.emit_vec(kOpAccessChain, std::vector<uint32_t>{size_ptr_ty, size_ptr, fp_c3, c3_member, c5, c0});
            b.emit_vec(kOpLoad, std::vector<uint32_t>{size_ty, size, size_ptr});
            b.emit_vec(kOpAccessChain, std::vector<uint32_t>{scale_ptr_ty, scale_ptr, support, c5, c0});
            b.emit_vec(kOpLoad, std::vector<uint32_t>{scale_ty, scale, scale_ptr});
        } else {
            b.emit_vec(kOpAccessChain, std::vector<uint32_t>{scale_ptr_ty, scale_ptr, support, c5, c0});
            b.emit_vec(kOpLoad, std::vector<uint32_t>{scale_ty, scale, scale_ptr});
            b.emit_vec(kOpAccessChain, std::vector<uint32_t>{size_ptr_ty, size_ptr, fp_c3, c3_member, c5, c0});
            b.emit_vec(kOpLoad, std::vector<uint32_t>{size_ty, size, size_ptr});
        }
        if (mode == AoMode::Normal || mode == AoMode::WrongStage || mode == AoMode::MissingSupportName ||
            mode == AoMode::DuplicateSupportName || mode == AoMode::MissingC3Name || mode == AoMode::MissingConstant ||
            mode == AoMode::WrongC3Member || mode == AoMode::SizeBeforeScale || mode == AoMode::IntSizeType ||
            mode == AoMode::MismatchedTypes || mode == AoMode::AtomicStore) {
            b.emit(kOpCompositeConstruct, {ty_v4, comp, size, scale, size, scale});
            b.emit(kOpStore, {out, comp});
        }
        if (mode == AoMode::AtomicStore) b.emit(kOpAtomicStore, {c0, c0, c0, c0});
        b.emit(kOpReturn);
    }
    if (mode != AoMode::HelperSizeLoad) b.emit(kOpFunctionEnd);
    if (mode == AoMode::MissingConstant) {
        // Remove the OpConstant c0 instruction so the access chains refer to an id with no constant value.
        for (size_t i = 5; i < b.w.size();) {
            const uint32_t len = b.w[i] >> 16, op = b.w[i] & 0xffffu;
            if (!len || i + len > b.w.size()) break;
            if (op == kOpConstant && b.w[i + 2] == c0) {
                b.w.erase(b.w.begin() + static_cast<std::ptrdiff_t>(i), b.w.begin() + static_cast<std::ptrdiff_t>(i + len));
                break;
            }
            i += len;
        }
    }
    b.finish(bound_override);
    if (truncate) b.w.pop_back();
    return {std::move(b.w), fp_c3, support, out, scale_ptr, scale, size_ptr, size};
}

// ---- shadow module --------------------------------------------------------------------------------------------------

enum class ShadowMode {
    Normal,
    SeparateImageSampler,
    WrongStage,
    MissingDepthName,
    MissingShadowName,
    DuplicateShadowName,
    IntShadowCoordinate,
    ShadowBeforeDepth,
    HelperShadowSample,
    MissingShadowSample,
    ShortShadowLoad,
    PartialAlready,
};

struct ShadowBuilt {
    std::vector<uint32_t> words;
    uint32_t depth_var = 0, shadow_var = 0, out = 0;
    uint32_t place = 0, other = 0;
    uint32_t depth_sample = 0, shadow_sample = 0;
};

ShadowBuilt build_shadow(ShadowMode mode = ShadowMode::Normal, const char* shadow_name = "fp_t_tcb_14", bool truncate = false,
                         uint32_t bound_override = 0) {
    SpvBuilder b;
    const bool separate = mode == ShadowMode::SeparateImageSampler;
    const uint32_t ty_void = b.id(), ty_fn = b.id(), ty_float = b.id(), ty_v2 = b.id(), ty_v4 = b.id();
    const uint32_t ty_image = b.id(), ty_sampled = b.id(), ty_sampler = separate ? b.id() : 0;
    const uint32_t ty_int = mode == ShadowMode::IntShadowCoordinate ? b.id() : 0;
    const uint32_t ty_ivec2 = mode == ShadowMode::IntShadowCoordinate ? b.id() : 0;
    const uint32_t c_f0 = b.id(), c_f1 = b.id(), c_i0 = ty_int ? b.id() : 0;
    const uint32_t coord_place = b.id(), coord_other = b.id(), coord_int = ty_ivec2 ? b.id() : 0;
    const uint32_t ptr_sampled = separate ? 0 : b.id();
    const uint32_t ptr_image = separate ? b.id() : 0;
    const uint32_t ptr_sampler = separate ? b.id() : 0;
    const uint32_t ptr_out = b.id();
    const uint32_t depth_var = b.id(), shadow_var = b.id(), sampler_var = separate ? b.id() : 0, out = b.id();
    const uint32_t fn_main = b.id(), lbl_main = b.id();
    const uint32_t depth_load = b.id(), depth_sample = b.id();
    const uint32_t shadow_load = b.id(), shadow_sample = b.id();
    const uint32_t shadow_load2 = (mode == ShadowMode::PartialAlready) ? b.id() : 0;
    const uint32_t shadow_sample2 = (mode == ShadowMode::PartialAlready) ? b.id() : 0;
    const uint32_t sampler_load = separate ? b.id() : 0;
    const uint32_t depth_sampled_value = separate ? b.id() : 0;
    const uint32_t shadow_sampled_value = separate ? b.id() : 0;
    const uint32_t shadow_sampled_value2 = separate ? b.id() : 0;
    const uint32_t sum = b.id();
    const uint32_t fn_helper = mode == ShadowMode::HelperShadowSample ? b.id() : 0;
    const uint32_t lbl_helper = mode == ShadowMode::HelperShadowSample ? b.id() : 0;

    b.emit(kOpCapability, {1u});
    b.emit(14u, {0u, 1u});
    std::vector<uint32_t> iface = {out};
    b.entry_vec(mode == ShadowMode::WrongStage ? 0u : 4u, fn_main, "main", iface);
    b.emit(kOpExecutionMode, {fn_main, 7u});
    if (mode != ShadowMode::MissingDepthName) b.name(depth_var, "fp_t_tcb_E");
    if (mode != ShadowMode::MissingShadowName) b.name(shadow_var, shadow_name);
    if (mode == ShadowMode::DuplicateShadowName) b.name(shadow_var, shadow_name);
    b.decorate(depth_var, kDecorationDescriptorSet, 0u);
    b.decorate(depth_var, kDecorationBinding, 8u);
    b.decorate(shadow_var, kDecorationDescriptorSet, 0u);
    b.decorate(shadow_var, kDecorationBinding, 9u);
    if (separate) {
        b.decorate(sampler_var, kDecorationDescriptorSet, 0u);
        b.decorate(sampler_var, kDecorationBinding, 10u);
    }
    b.decorate(out, kDecorationLocation, 0u);

    b.emit(19u, {ty_void});
    b.emit(33u, {ty_fn, ty_void});
    b.emit(kOpTypeFloat, {ty_float, 32u});
    b.emit(kOpTypeVector, {ty_v2, ty_float, 2u});
    b.emit(kOpTypeVector, {ty_v4, ty_float, 4u});
    b.emit(kOpTypeImage, {ty_image, ty_float, 1u, 0u, 0u, 0u, 1u, 0u});
    b.emit(kOpTypeSampledImage, {ty_sampled, ty_image});
    if (separate) b.emit(kOpTypeSampler, {ty_sampler});
    if (ty_int) {
        b.emit(kOpTypeInt, {ty_int, 32u, 1u});
        b.emit(kOpTypeVector, {ty_ivec2, ty_int, 2u});
    }
    b.emit(kOpTypePointer, {ptr_sampled ? ptr_sampled : ptr_image, 0u, separate ? ty_image : ty_sampled});
    if (separate) b.emit(kOpTypePointer, {ptr_sampler, 0u, ty_sampler});
    b.emit(kOpTypePointer, {ptr_out, 3u, ty_v4});
    b.emit(kOpConstant, {ty_float, c_f0, 0u});
    b.emit(kOpConstant, {ty_float, c_f1, 0x3f800000u});
    if (ty_int) b.emit(kOpConstant, {ty_int, c_i0, 0u});
    b.emit(kOpConstantComposite, {ty_v2, coord_place, c_f0, c_f0});
    b.emit(kOpConstantComposite, {ty_v2, coord_other, c_f1, c_f0});
    if (ty_ivec2) b.emit(kOpConstantComposite, {ty_ivec2, coord_int, c_i0, c_i0});
    b.emit(kOpVariable, {separate ? ptr_image : ptr_sampled, depth_var, 0u});
    b.emit(kOpVariable, {separate ? ptr_image : ptr_sampled, shadow_var, 0u});
    if (separate) b.emit(kOpVariable, {ptr_sampler, sampler_var, 0u});
    b.emit(kOpVariable, {ptr_out, out, 3u});

    const uint32_t shadow_coord = mode == ShadowMode::IntShadowCoordinate ? coord_int : coord_other;
    const uint32_t first_shadow_coord = mode == ShadowMode::PartialAlready ? coord_place : shadow_coord;

    if (mode == ShadowMode::HelperShadowSample) {
        b.emit(kOpFunction, {ty_void, fn_main, 0u, ty_fn});
        b.emit(kOpLabel, {lbl_main});
        b.emit(kOpLoad, {ty_sampled, depth_load, depth_var});
        b.emit(kOpImageSampleImplicitLod, {ty_v4, depth_sample, depth_load, coord_place});
        b.emit(kOpReturn);
        b.emit(kOpFunctionEnd);
        b.emit(kOpFunction, {ty_void, fn_helper, 0u, ty_fn});
        b.emit(kOpLabel, {lbl_helper});
        if (mode == ShadowMode::ShortShadowLoad) {
            b.emit(kOpLoad, {ty_sampled, shadow_load});
        } else {
            b.emit(kOpLoad, {ty_sampled, shadow_load, shadow_var});
        }
        b.emit(kOpImageSampleImplicitLod, {ty_v4, shadow_sample, shadow_load, shadow_coord});
        b.emit(kOpReturn);
        b.emit(kOpFunctionEnd);
    } else {
        b.emit(kOpFunction, {ty_void, fn_main, 0u, ty_fn});
        b.emit(kOpLabel, {lbl_main});
        auto emit_depth = [&]() {
            if (separate) {
                b.emit(kOpLoad, {ty_image, depth_load, depth_var});
                b.emit(kOpLoad, {ty_sampler, sampler_load, sampler_var});
                b.emit(kOpSampledImage, {ty_sampled, depth_sampled_value, depth_load, sampler_load});
                b.emit(kOpImageSampleImplicitLod, {ty_v4, depth_sample, depth_sampled_value, coord_place});
            } else {
                b.emit(kOpLoad, {ty_sampled, depth_load, depth_var});
                b.emit(kOpImageSampleImplicitLod, {ty_v4, depth_sample, depth_load, coord_place});
            }
        };
        auto emit_shadow = [&](uint32_t load_id, uint32_t sample_id, uint32_t sampled_value, uint32_t coord) {
            if (mode == ShadowMode::ShortShadowLoad) {
                b.emit(kOpLoad, {ty_sampled, load_id});
            } else if (separate) {
                b.emit(kOpLoad, {ty_image, load_id, shadow_var});
                b.emit(kOpSampledImage, {ty_sampled, sampled_value, load_id, sampler_load});
            } else {
                b.emit(kOpLoad, {ty_sampled, load_id, shadow_var});
            }
            if (mode != ShadowMode::MissingShadowSample) {
                const uint32_t sampled = separate ? sampled_value : load_id;
                b.emit(kOpImageSampleImplicitLod, {ty_v4, sample_id, sampled, coord});
            }
        };
        if (mode == ShadowMode::ShadowBeforeDepth) {
            if (separate) {
                b.emit(kOpLoad, {ty_image, shadow_load, shadow_var});
                b.emit(kOpLoad, {ty_sampler, sampler_load, sampler_var});
                b.emit(kOpSampledImage, {ty_sampled, shadow_sampled_value, shadow_load, sampler_load});
                b.emit(kOpImageSampleImplicitLod, {ty_v4, shadow_sample, shadow_sampled_value, shadow_coord});
                b.emit(kOpLoad, {ty_image, depth_load, depth_var});
                b.emit(kOpSampledImage, {ty_sampled, depth_sampled_value, depth_load, sampler_load});
                b.emit(kOpImageSampleImplicitLod, {ty_v4, depth_sample, depth_sampled_value, coord_place});
            } else {
                b.emit(kOpLoad, {ty_sampled, shadow_load, shadow_var});
                b.emit(kOpImageSampleImplicitLod, {ty_v4, shadow_sample, shadow_load, shadow_coord});
                b.emit(kOpLoad, {ty_sampled, depth_load, depth_var});
                b.emit(kOpImageSampleImplicitLod, {ty_v4, depth_sample, depth_load, coord_place});
            }
        } else {
            emit_depth();
            emit_shadow(shadow_load, shadow_sample, shadow_sampled_value, first_shadow_coord);
            if (mode == ShadowMode::PartialAlready) {
                emit_shadow(shadow_load2, shadow_sample2, shadow_sampled_value2, shadow_coord);
            }
        }
        if (mode != ShadowMode::MissingShadowSample && mode != ShadowMode::PartialAlready) {
            const uint32_t a = shadow_sample, b_id = mode == ShadowMode::ShadowBeforeDepth ? shadow_sample : depth_sample;
            // Keep the output connected to the samples with a valid FAdd of their result types.
            b.emit(kOpFAdd, {ty_v4, sum, a, b_id});
            b.emit(kOpStore, {out, sum});
        }
        b.emit(kOpReturn);
        b.emit(kOpFunctionEnd);
    }
    b.finish(bound_override);
    if (truncate) b.w.pop_back();
    return {std::move(b.w), depth_var, shadow_var, out, coord_place, coord_other, depth_sample, shadow_sample};
}

bool patch_image_field(std::vector<uint32_t>& words, uint32_t field, uint32_t value) {
    for (size_t i = 5; i < words.size();) {
        const uint32_t len = words[i] >> 16, op = words[i] & 0xffffu;
        if (!len || i + len > words.size()) return false;
        if (op == kOpTypeImage && len >= 9) {
            words[i + field] = value;
            return true;
        }
        i += len;
    }
    return false;
}

bool shorten_instruction(std::vector<uint32_t>& words, uint32_t wanted_op, uint32_t new_len) {
    for (size_t i = 5; i < words.size();) {
        const uint32_t len = words[i] >> 16, op = words[i] & 0xffffu;
        if (!len || i + len > words.size()) return false;
        if (op == wanted_op && new_len < len) {
            words.erase(words.begin() + static_cast<std::ptrdiff_t>(i + new_len),
                        words.begin() + static_cast<std::ptrdiff_t>(i + len));
            words[i] = (new_len << 16) | op;
            return true;
        }
        i += len;
    }
    return false;
}

// ---- cache test helpers ---------------------------------------------------------------------------------------------

void make_controls(uint8_t* ctrl, uint32_t code_size) {
    std::memset(ctrl, 0, 0x880);
    auto put = [&](size_t off, uint32_t v) { std::memcpy(ctrl + off, &v, 4); };
    put(0, kShaderControlMagic);
    put(0x6f8, 0x100);
    put(0x704, code_size);
    put(0x708, 0x30);
    put(0x748, 1);
    put(0x74c, 1);
    put(0x750, 1);
}

struct TempCache {
    fs::path root, dir;
    bool ok = false;
    TempCache() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() / ("nxrt_xb3_cache_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
        dir = root / "spirv";
        std::error_code ec;
        const fs::file_status st = fs::symlink_status(root, ec);
        if (!ec && (fs::exists(st) || fs::is_symlink(st))) return;
        if (ec && ec != std::errc::no_such_file_or_directory) return;
        fs::create_directories(dir, ec);
        ok = !ec;
    }
    ~TempCache() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    bool write_cache(const std::string& hash, const std::vector<uint32_t>& spv, const std::string& row_extra = "") {
        if (!write_words(dir / (hash + ".spv"), spv)) return false;
        std::error_code ec;
        const fs::path tsv_path = dir / "results.tsv";
        const bool fresh = !fs::exists(tsv_path, ec);
        std::ofstream tsv(tsv_path, std::ios::binary | std::ios::app);
        if (!tsv) return false;
        if (fresh)
            tsv << "hash\tgroup\tstage\tstages_using\tstatus\tms\tspv_bytes\tresources\ttranslator_messages\terror\tdraw_time_queries\tglslc_reflection\n";
        tsv << hash << "\t\tfragment\t\tok\t0\t" << spv.size() * 4 << "\t\t\t\t\t" << row_extra << "\n";
        return bool(tsv);
    }
};

struct CacheConfigGuard {
    std::string order, pack, ondemand, harness, hot;
    CacheConfigGuard()
        : order(nxrt::config_get_str("nvn", "shader_order", "shader_order.txt")),
          pack(nxrt::config_get_str("nvn", "shader_pack", "1")),
          ondemand(nxrt::config_get_str("nvn", "ondemand", "1")),
          harness(nxrt::config_get_str("nvn", "ondemand_harness", "")),
          hot(nxrt::config_get_str("nvn", "spv_hot", "")) {}
    ~CacheConfigGuard() {
        nxrt::config_set("nvn", "shader_order", order.c_str());
        nxrt::config_set("nvn", "shader_pack", pack.c_str());
        nxrt::config_set("nvn", "ondemand", ondemand.c_str());
        nxrt::config_set("nvn", "ondemand_harness", harness.c_str());
        nxrt::config_set("nvn", "spv_hot", hot.c_str());
    }
};

void set_cache_config(const char* hot = "") {
    nxrt::config_set("nvn", "shader_order", "");
    nxrt::config_set("nvn", "shader_pack", "0");
    nxrt::config_set("nvn", "ondemand", "0");
    nxrt::config_set("nvn", "ondemand_harness", "");
    nxrt::config_set("nvn", "spv_hot", hot);
}

struct TempIni {
    fs::path root, path;
    bool ok = false;
    TempIni() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() / ("nxrt_xb3_ini_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
        path = root / "nxrt.ini";
        std::error_code ec;
        fs::create_directories(root, ec);
        ok = !ec;
    }
    ~TempIni() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

}  // namespace

// The occlusion gather rewrite multiplies the c[3][5].xy load by support_buffer.render_scale[0], leaves the module
// interface unchanged, optionally exports synthetic inputs and outputs for external validation, and declines
// malformed or ambiguous modules.
NXTEST(ao_gather_rewrite_and_declines) {
    const AoBuilt good = build_ao();
    std::vector<uint32_t> out;
    REQUIRE(xb3_scale_ao_gather_size(good.words, out));
    CHECK_EQ(out.size(), good.words.size() + 5);
    CHECK_EQ(out[3], good.words[3] + 1);
    CHECK_MSG(export_spirv(good.words, "ao_input"), export_error());
    CHECK_MSG(export_spirv(out, "ao_output"), export_error());
    ShaderReflection r_in, r_out;
    std::string err;
    REQUIRE(reflect_spirv(good.words.data(), good.words.size(), r_in, &err));
    REQUIRE(reflect_spirv(out.data(), out.size(), r_out, &err));
    CHECK(same_reflection(r_in, r_out));
    CHECK(r_in.stage == ShaderStage::Fragment);
    // Second run sees the complete rewritten shape and declines without another change.
    std::vector<uint32_t> again;
    CHECK(!xb3_scale_ao_gather_size(out, again));
    CHECK(again.empty());

    struct Case {
        const char* name;
        AoMode mode;
        uint32_t bound_override;
        bool truncate;
    };
    const Case cases[] = {
        {"wrong stage", AoMode::WrongStage, 0, false},
        {"missing support_buffer name", AoMode::MissingSupportName, 0, false},
        {"duplicate support_buffer name", AoMode::DuplicateSupportName, 0, false},
        {"missing fp_c3 name", AoMode::MissingC3Name, 0, false},
        {"missing access chain constant", AoMode::MissingConstant, 0, false},
        {"fp_c3 member is not zero", AoMode::WrongC3Member, 0, false},
        {"integer gather size type", AoMode::IntSizeType, 0, false},
        {"incompatible scale and size types", AoMode::MismatchedTypes, 0, false},
        {"gather size load before render scale load", AoMode::SizeBeforeScale, 0, false},
        {"render scale load does not dominate", AoMode::SplitDominance, 0, false},
        {"gather size load in a helper function", AoMode::HelperSizeLoad, 0, false},
        {"ID bound has no room", AoMode::Normal, 0x3FFFFFu, false},
        {"truncated instruction tail", AoMode::Normal, 0, true},
    };
    for (const Case& c : cases) {
        const AoBuilt bad = build_ao(c.mode, c.bound_override, c.truncate);
        std::vector<uint32_t> sentinel = {0xdeadbeefu};
        const std::vector<uint32_t> before = bad.words;
        const bool changed = xb3_scale_ao_gather_size(bad.words, sentinel);
        CHECK_MSG(!changed, c.name);
        CHECK_MSG(sentinel.size() == 1 && sentinel[0] == 0xdeadbeefu, std::string("output touched: ") + c.name);
        CHECK_MSG(bad.words == before, std::string("input modified: ") + c.name);
    }
    std::vector<uint32_t> none = {0xdeadbeefu};
    CHECK(!xb3_scale_ao_gather_size(std::vector<uint32_t>{}, none));
    CHECK(!xb3_scale_ao_gather_size(std::vector<uint32_t>{0x07230203u, 0x00010000u, 0u, 10u, 0u}, none));
    std::vector<uint32_t> bad_bound = good.words;
    bad_bound[3] = 5u;
    CHECK(!xb3_scale_ao_gather_size(bad_bound, none));
    CHECK(none.size() == 1 && none[0] == 0xdeadbeefu);
}

// OpAtomicStore has no result id and must not be classified as a typed-result instruction.
NXTEST(ao_atomic_store_has_no_result) {
    const AoBuilt built = build_ao(AoMode::AtomicStore);
    std::vector<uint32_t> out;
    REQUIRE(xb3_scale_ao_gather_size(built.words, out));
    CHECK_EQ(out.size(), built.words.size() + 5);
    CHECK_EQ(out[3], built.words[3] + 1);
}

// Image shape fields (Dim, Arrayed, MS, Depth, Sampled) and short operands are checked before any rewrite.
NXTEST(shadow_image_shape_guards) {
    struct Case {
        const char* name;
        uint32_t field;
        uint32_t value;
    };
    const Case cases[] = {
        {"3D image", 3, 2},
        {"arrayed image", 5, 1},
        {"multisampled image", 6, 1},
        {"invalid depth operand", 4, 3},
        {"storage image", 7, 2},
    };
    for (const Case& c : cases) {
        std::vector<uint32_t> words = build_shadow(ShadowMode::Normal).words;
        REQUIRE(patch_image_field(words, c.field, c.value));
        std::vector<uint32_t> sentinel = {0xdeadbeefu};
        const std::vector<uint32_t> before = words;
        const bool changed = xb3_read_shadow_in_place(words, "fp_t_tcb_14", sentinel);
        CHECK_MSG(!changed, c.name);
        CHECK_MSG(sentinel.size() == 1 && sentinel[0] == 0xdeadbeefu, std::string("output touched: ") + c.name);
        CHECK_MSG(words == before, std::string("input modified: ") + c.name);
    }
}

// Short operands in types, access chains and samples are rejected before the parser indexes them.
NXTEST(malformed_short_operands_are_declined) {
    struct Case {
        const char* name;
        bool ao;
        uint32_t op;
        uint32_t new_len;
    };
    const Case cases[] = {
        {"short OpTypeImage", false, kOpTypeImage, 7},
        {"short OpImageSampleImplicitLod", false, kOpImageSampleImplicitLod, 4},
        {"short OpAccessChain", true, kOpAccessChain, 3},
    };
    for (const Case& c : cases) {
        std::vector<uint32_t> words = c.ao ? build_ao().words : build_shadow().words;
        REQUIRE(shorten_instruction(words, c.op, c.new_len));
        std::vector<uint32_t> sentinel = {0xdeadbeefu};
        const std::vector<uint32_t> before = words;
        const bool changed = c.ao ? xb3_scale_ao_gather_size(words, sentinel)
                                  : xb3_read_shadow_in_place(words, "fp_t_tcb_14", sentinel);
        CHECK_MSG(!changed, c.name);
        CHECK_MSG(sentinel.size() == 1 && sentinel[0] == 0xdeadbeefu, std::string("output touched: ") + c.name);
        CHECK_MSG(words == before, std::string("input modified: ") + c.name);
    }
}

// Export tags are restricted to fixed synthetic names and safe filename characters; no validator is launched here.
NXTEST(export_guard_names) {
    std::string tag;
    CHECK(safe_spirv_tag("ao_input", &tag));
    CHECK_EQ(tag, std::string("ao_input"));
    CHECK(safe_spirv_tag("shadow_sep_output", &tag));
    CHECK(!safe_spirv_tag("", &tag));
    CHECK(!safe_spirv_tag("../ao_input", &tag));
    CHECK(!safe_spirv_tag("ao/input", &tag));
    CHECK(!safe_spirv_tag("ao\\input", &tag));
    CHECK(!safe_spirv_tag("AO_INPUT", &tag));
    CHECK(!safe_spirv_tag("ao_input.spv", &tag));
    CHECK(!safe_spirv_tag("ao input", &tag));
    CHECK(synthetic_export_tag("ao_input"));
    CHECK(synthetic_export_tag("shadow_sep_output"));
    CHECK(!synthetic_export_tag("retail"));
    CHECK(path_has_dot_components(fs::path("/tmp/../x")));
    CHECK(path_has_dot_components(fs::path("./x")));
    CHECK(!path_has_dot_components(fs::path("/tmp/fresh")));
}

// The shadow rewrite moves the shadow sample to the depth sample's coordinate, supports separate image and sampler
// bindings too, leaves the interface unchanged, optionally exports synthetic inputs and outputs for external
// validation, and declines bad modules.
NXTEST(shadow_edge_rewrite_and_declines) {
    for (ShadowMode mode : {ShadowMode::Normal, ShadowMode::SeparateImageSampler}) {
        const ShadowBuilt good = build_shadow(mode);
        std::vector<uint32_t> out;
        REQUIRE(xb3_read_shadow_in_place(good.words, "fp_t_tcb_14", out));
        CHECK_EQ(out.size(), good.words.size());
        CHECK_MSG(export_spirv(good.words, mode == ShadowMode::Normal ? "shadow_input" : "shadow_sep_input"), export_error());
        CHECK_MSG(export_spirv(out, mode == ShadowMode::Normal ? "shadow_output" : "shadow_sep_output"), export_error());
        ShaderReflection r_in, r_out;
        std::string err;
        REQUIRE(reflect_spirv(good.words.data(), good.words.size(), r_in, &err));
        REQUIRE(reflect_spirv(out.data(), out.size(), r_out, &err));
        CHECK(same_reflection(r_in, r_out));
        bool found_changed = false;
        bool found_depth = false;
        for (size_t i = 5; i < out.size();) {
            const uint32_t len = out[i] >> 16, op = out[i] & 0xffffu;
            if (!len || i + len > out.size()) break;
            if (op == kOpImageSampleImplicitLod && len >= 5) {
                if (out[i + 2] == good.shadow_sample) {
                    CHECK_EQ(out[i + 4], good.place);
                    found_changed = true;
                }
                if (out[i + 2] == good.depth_sample) {
                    CHECK_EQ(out[i + 4], good.place);
                    found_depth = true;
                }
            }
            i += len;
        }
        CHECK(found_changed);
        CHECK(found_depth);
        std::vector<uint32_t> again;
        CHECK(!xb3_read_shadow_in_place(out, "fp_t_tcb_14", again));
        CHECK(again.empty());
    }

    struct Case {
        const char* name;
        ShadowMode mode;
        const char* shadow_name;
        const char* expected_name;
        bool truncate;
    };
    const Case cases[] = {
        {"wrong stage", ShadowMode::WrongStage, "fp_t_tcb_14", "fp_t_tcb_14", false},
        {"missing depth name", ShadowMode::MissingDepthName, "fp_t_tcb_14", "fp_t_tcb_14", false},
        {"missing shadow name", ShadowMode::MissingShadowName, "fp_t_tcb_14", "fp_t_tcb_14", false},
        {"duplicate shadow name", ShadowMode::DuplicateShadowName, "fp_t_tcb_14", "fp_t_tcb_14", false},
        {"wrong shadow texture for the expected name", ShadowMode::Normal, "fp_t_tcb_16", "fp_t_tcb_14", false},
        {"integer shadow coordinate", ShadowMode::IntShadowCoordinate, "fp_t_tcb_14", "fp_t_tcb_14", false},
        {"shadow sample before depth sample", ShadowMode::ShadowBeforeDepth, "fp_t_tcb_14", "fp_t_tcb_14", false},
        {"shadow sample in a helper function", ShadowMode::HelperShadowSample, "fp_t_tcb_14", "fp_t_tcb_14", false},
        {"missing shadow sample", ShadowMode::MissingShadowSample, "fp_t_tcb_14", "fp_t_tcb_14", false},
        {"short OpLoad", ShadowMode::ShortShadowLoad, "fp_t_tcb_14", "fp_t_tcb_14", false},
        {"partially transformed shadow samples", ShadowMode::PartialAlready, "fp_t_tcb_14", "fp_t_tcb_14", false},
        {"truncated instruction tail", ShadowMode::Normal, "fp_t_tcb_14", "fp_t_tcb_14", true},
    };
    for (const Case& c : cases) {
        const ShadowBuilt bad = build_shadow(c.mode, c.shadow_name, c.truncate);
        std::vector<uint32_t> sentinel = {0xdeadbeefu};
        const std::vector<uint32_t> before = bad.words;
        const bool changed = xb3_read_shadow_in_place(bad.words, c.expected_name, sentinel);
        CHECK_MSG(!changed, c.name);
        CHECK_MSG(sentinel.size() == 1 && sentinel[0] == 0xdeadbeefu, std::string("output touched: ") + c.name);
        CHECK_MSG(bad.words == before, std::string("input modified: ") + c.name);
    }
    std::vector<uint32_t> none = {0xdeadbeefu};
    CHECK(!xb3_read_shadow_in_place(build_shadow().words, "", none));
    CHECK(none.size() == 1 && none[0] == 0xdeadbeefu);
}

// The title, stage, toggle and hash gate applies only to matching fragment shaders of Xenoblade 3 3.0.0 and never
// changes the words when a toggle is off or a guard fails.
NXTEST(apply_fixes_title_stage_toggle_and_hash_gate) {
    FixConfigGuard fix_cfg;
    const std::string ao_hash = "c43c06613749c77f";
    const std::string shadow_hash = "0512459d31875858";
    const std::string other_hash = "0011223344556677";
    const AoBuilt ao = build_ao();
    const ShadowBuilt shadow = build_shadow();

    {
        ScopedTitle title("xc3ns2", "3.0.0", 0x010074F013262000ull);
        set_fix_config_session(false, false);
        std::vector<uint32_t> w = ao.words;
        std::string why = "x";
        CHECK(!xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, w, &why));
        CHECK(w == ao.words);
        CHECK(why.empty());

        set_fix_config_session(true, false);
        why = "x";
        REQUIRE(xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, w, &why));
        CHECK(w.size() == ao.words.size() + 5);
        CHECK(why.empty());

        set_fix_config_session(true, true);
        std::vector<uint32_t> w2 = ao.words;
        CHECK(!xb3_apply_shader_fixes(other_hash, ShaderStage::Fragment, w2));
        CHECK(w2 == ao.words);
        CHECK(!xb3_apply_shader_fixes(shadow_hash, ShaderStage::Fragment, w2));   // an AO module under the shadow hash
        CHECK(w2 == ao.words);

        std::vector<uint32_t> s = shadow.words;
        set_fix_config_session(false, true);
        REQUIRE(xb3_apply_shader_fixes(shadow_hash, ShaderStage::Fragment, s));
        CHECK_EQ(s.size(), shadow.words.size());
        // The sixteen-hash table maps this hash to the 16-bit shadow texture name.
        const ShadowBuilt shadow16 = build_shadow(ShadowMode::Normal, "fp_t_tcb_16");
        std::vector<uint32_t> s16 = shadow16.words;
        REQUIRE(xb3_apply_shader_fixes("5b319d63c3c8f4a5", ShaderStage::Fragment, s16));
        // A module whose shadow texture does not match the hash table's name is declined.
        std::vector<uint32_t> s_wrong = build_shadow(ShadowMode::Normal, "fp_t_tcb_14").words;
        CHECK(!xb3_apply_shader_fixes("5b319d63c3c8f4a5", ShaderStage::Fragment, s_wrong));
        CHECK(s_wrong == build_shadow(ShadowMode::Normal, "fp_t_tcb_14").words);

        std::vector<uint32_t> stage_wrong = ao.words;
        set_fix_config_session(true, false);
        CHECK(!xb3_apply_shader_fixes(ao_hash, ShaderStage::Vertex, stage_wrong));
        CHECK(stage_wrong == ao.words);

        nxrt::config_set("nvn", "xb3_ao_grid_fix", "not-a-toggle");
        xb3_shader_fix_session_reset();
        xb3_shader_fix_session_begin();
        std::vector<uint32_t> invalid_toggle = ao.words;
        CHECK(!xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, invalid_toggle));
        CHECK(invalid_toggle == ao.words);
    }

    {
        ScopedTitle title("xc3ns2", "3.0.1", 0x010074F013262000ull);
        set_fix_config_session(true, true);
        std::vector<uint32_t> w = ao.words;
        std::string why;
        CHECK(!xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, w, &why));
        CHECK(w == ao.words);
        CHECK(!why.empty());
        // The title guard runs before the toggle keys are read, so a matching hash on another title reports the guard
        // even while both toggles are off.
        set_fix_config_session(false, false);
        why = "x";
        CHECK(!xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, w, &why));
        CHECK(w == ao.words);
        CHECK(!why.empty());
    }
    {
        ScopedTitle title("xc3ns2", "3.0.0", 0x010074F013262001ull);
        set_fix_config_session(true, true);
        std::vector<uint32_t> w = shadow.words;
        CHECK(!xb3_apply_shader_fixes(shadow_hash, ShaderStage::Fragment, w));
        CHECK(w == shadow.words);
    }
    {
        ScopedTitle title("xc2ns2", "3.0.0", 0x010074F013262000ull);
        set_fix_config_session(true, true);
        std::vector<uint32_t> w = ao.words;
        CHECK(!xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, w));
        CHECK(w == ao.words);
    }
    set_fix_config_session(false, false);
}

// The stub/prewarm path applies the enabled rewrite in memory and leaves the .spv file on disk raw. A cache with a
// synthetic block whose hash is not in the rewrite tables stays raw through normal load and hot reload, and its
// identity (hash, stage, generation) is preserved.
NXTEST(cache_stub_raw_disk_and_identity) {
    FixConfigGuard fix_cfg;
    TempCache tc;
    REQUIRE(tc.ok);
    const std::string ao_hash = "c43c06613749c77f";
    const std::string shadow_hash = "0512459d31875858";
    const AoBuilt ao = build_ao();
    const ShadowBuilt shadow = build_shadow();
    REQUIRE(tc.write_cache(ao_hash, ao.words));
    REQUIRE(tc.write_cache(shadow_hash, shadow.words));
    REQUIRE(write_words(tc.dir / (ao_hash + ".spv"), ao.words));
    REQUIRE(write_words(tc.dir / (shadow_hash + ".spv"), shadow.words));
    std::vector<uint32_t> ao_disk_before, shadow_disk_before;
    REQUIRE(load_words(tc.dir / (ao_hash + ".spv"), ao_disk_before));
    REQUIRE(load_words(tc.dir / (shadow_hash + ".spv"), shadow_disk_before));

    CacheConfigGuard cache_cfg;
    set_cache_config();
    {
        ScopedTitle title("xc3ns2", "3.0.0", 0x010074F013262000ull);
        set_fix_config(true, true);
        ShaderCache c;
        REQUIRE(c.open(tc.dir.generic_string()));
        const ShaderInfo* a = c.load_stub(ao_hash);
        REQUIRE(a != nullptr);
        CHECK_EQ(a->hash, ao_hash);
        CHECK(a->stage == ShaderStage::Fragment);
        CHECK_EQ(a->spirv.size(), ao.words.size() + 5);
        const ShaderInfo* s = c.load_stub(shadow_hash);
        REQUIRE(s != nullptr);
        CHECK_EQ(s->hash, shadow_hash);
        CHECK_EQ(s->spirv.size(), shadow.words.size());
        std::vector<uint32_t> ao_disk_after, shadow_disk_after;
        REQUIRE(load_words(tc.dir / (ao_hash + ".spv"), ao_disk_after));
        REQUIRE(load_words(tc.dir / (shadow_hash + ".spv"), shadow_disk_after));
        CHECK(ao_disk_after == ao_disk_before);
        CHECK(shadow_disk_after == shadow_disk_before);
        // Releasing the stub words and loading them again re-applies exactly the same in-memory rewrite.
        std::vector<uint32_t> ao_words = a->spirv;
        c.release_stub_spirv(a);
        CHECK(a->spirv.empty());
        const ShaderInfo* a2 = c.load_stub(ao_hash);
        REQUIRE(a2 == a);
        CHECK(a->spirv == ao_words);
        CHECK(load_words(tc.dir / (ao_hash + ".spv"), ao_disk_after));
        CHECK(ao_disk_after == ao_disk_before);

        // After a reset with both toggles off, the same stub cache returns the raw translation.
        ShaderCache c_off;
        {
            set_fix_config(false, false);
            xb3_shader_fix_session_reset();
            REQUIRE(c_off.open(tc.dir.generic_string()));
            const ShaderInfo* raw = c_off.load_stub(ao_hash);
            REQUIRE(raw != nullptr);
            CHECK(raw->spirv == ao.words);
        }
    }
    set_fix_config(false, false);
}

// Normal loading and hot reload of a synthetic block with a hash outside the rewrite tables keep the raw SPIR-V on
// disk and in memory; the ShaderInfo hash and stage stay the same and a hot reload bumps the generation.
NXTEST(cache_load_and_hot_raw_identity) {
    FixConfigGuard fix_cfg;
    TempCache tc;
    REQUIRE(tc.ok);
    std::vector<uint8_t> code(0x100);
    for (size_t i = 0; i < code.size(); ++i) code[i] = static_cast<uint8_t>(i * 13 + 7);
    uint8_t ctrl[0x880];
    make_controls(ctrl, static_cast<uint32_t>(code.size()));
    const std::string hash = shader_hash(code.data(), static_cast<uint32_t>(code.size()));
    const ShadowBuilt raw = build_shadow();
    REQUIRE(tc.write_cache(hash, raw.words));
    std::vector<uint32_t> on_disk;
    REQUIRE(load_words(tc.dir / (hash + ".spv"), on_disk));
    CHECK(on_disk == raw.words);

    CacheConfigGuard cache_cfg;
    set_cache_config(hash.c_str());
    ScopedTitle title("xc3ns2", "3.0.0", 0x010074F013262000ull);
    set_fix_config(true, true);
    ShaderCache c;
    REQUIRE(c.open(tc.dir.generic_string()));
    const ShaderInfo* info = c.find(code.data(), ctrl);
    REQUIRE(info != nullptr);
    CHECK_EQ(info->hash, hash);
    CHECK(info->stage == ShaderStage::Fragment);
    CHECK(info->spirv == raw.words);
    CHECK_EQ(info->gen, uint64_t(0));
    CHECK(c.find(code.data(), ctrl) == info);
    CHECK(c.find_by_hash(hash) == info);
    CHECK(load_words(tc.dir / (hash + ".spv"), on_disk));
    CHECK(on_disk == raw.words);

    std::vector<const ShaderInfo*> changed;
    c.hot_poll(&changed);
    CHECK_EQ(changed.size(), size_t(1));
    CHECK(changed.size() == 1 && changed[0] == info);
    CHECK_EQ(info->gen, uint64_t(1));
    CHECK(info->spirv == raw.words);
    CHECK(load_words(tc.dir / (hash + ".spv"), on_disk));
    CHECK(on_disk == raw.words);
    set_fix_config(false, false);
}

// The effective toggles are frozen when a session starts: changing the saved keys mid-session does not
// change later shaders in that session. Outcomes record only attempted rewrites, and reset starts a
// fresh session that reads the new effective values.
NXTEST(session_freezes_values_tracks_outcomes_and_resets) {
    FixConfigGuard fix_cfg;
    const std::string ao_hash = "c43c06613749c77f";
    const std::string shadow_hash = "0512459d31875858";
    const AoBuilt ao = build_ao();
    const ShadowBuilt shadow = build_shadow();
    const AoBuilt ao_bad = build_ao(AoMode::MissingSupportName);
    const ShadowBuilt shadow_bad = build_shadow(ShadowMode::MissingDepthName);

    {
        ScopedTitle title("xc3ns2", "3.0.0", 0x010074F013262000ull);
        CHECK(xb3_shader_fix_title_supported());
        set_fix_config_session(true, false);
        Xb3ShaderFixSession s = xb3_shader_fix_session();
        CHECK(s.active);
        CHECK(s.ao_enabled);
        CHECK(!s.shadow_enabled);
        CHECK(!s.ao_applied && !s.ao_declined && !s.shadow_applied && !s.shadow_declined);
        CHECK(xb3_shader_fix_outcome(s.ao_enabled, s.ao_applied, s.ao_declined) == Xb3ShaderFixOutcome::Waiting);

        std::vector<uint32_t> w = ao.words;
        REQUIRE(xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, w));
        CHECK(w.size() == ao.words.size() + 5);
        s = xb3_shader_fix_session();
        CHECK(s.ao_applied);
        CHECK(!s.ao_declined);
        CHECK(xb3_shader_fix_outcome(s.ao_enabled, s.ao_applied, s.ao_declined) == Xb3ShaderFixOutcome::Patched);

        // Saved keys change after the session started; the frozen values still apply to every later shader.
        set_fix_config(false, true);
        std::vector<uint32_t> w_later = ao.words;
        REQUIRE(xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, w_later));
        CHECK(w_later.size() == ao.words.size() + 5);
        std::vector<uint32_t> s_later = shadow.words;
        CHECK(!xb3_apply_shader_fixes(shadow_hash, ShaderStage::Fragment, s_later));
        CHECK(s_later == shadow.words);
        s = xb3_shader_fix_session();
        CHECK(s.active);
        CHECK(s.ao_enabled);
        CHECK(!s.shadow_enabled);

        // A matching shader that declines is recorded separately from one that was patched.
        std::vector<uint32_t> bad_ao = ao_bad.words;
        CHECK(!xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, bad_ao));
        CHECK(bad_ao == ao_bad.words);
        s = xb3_shader_fix_session();
        CHECK(s.ao_applied && s.ao_declined);
        CHECK(xb3_shader_fix_outcome(s.ao_enabled, s.ao_applied, s.ao_declined) == Xb3ShaderFixOutcome::PatchedAndDeclined);

        xb3_shader_fix_session_reset();
        s = xb3_shader_fix_session();
        CHECK(!s.active);
        CHECK(!s.ao_enabled && !s.shadow_enabled);
        CHECK(!s.ao_applied && !s.ao_declined && !s.shadow_applied && !s.shadow_declined);
        CHECK(xb3_shader_fix_outcome(false, false, false) == Xb3ShaderFixOutcome::Off);

        // After reset, begin captures the currently saved values again.
        xb3_shader_fix_session_begin();
        s = xb3_shader_fix_session();
        CHECK(s.active);
        CHECK(!s.ao_enabled);
        CHECK(s.shadow_enabled);
        CHECK(!s.ao_applied && !s.ao_declined && !s.shadow_applied && !s.shadow_declined);
        std::vector<uint32_t> w_new = ao.words;
        CHECK(!xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, w_new));
        CHECK(w_new == ao.words);
        std::vector<uint32_t> s_new = shadow.words;
        std::vector<uint32_t> s_expected;
        REQUIRE(xb3_read_shadow_in_place(shadow.words, "fp_t_tcb_14", s_expected));
        REQUIRE(xb3_apply_shader_fixes(shadow_hash, ShaderStage::Fragment, s_new));
        CHECK(s_new == s_expected);
        s = xb3_shader_fix_session();
        CHECK(s.shadow_applied && !s.shadow_declined);
        CHECK(xb3_shader_fix_outcome(s.shadow_enabled, s.shadow_applied, s.shadow_declined) == Xb3ShaderFixOutcome::Patched);

        // A declined shadow match is tracked independently too.
        std::vector<uint32_t> bad_shadow = shadow_bad.words;
        CHECK(!xb3_apply_shader_fixes(shadow_hash, ShaderStage::Fragment, bad_shadow));
        s = xb3_shader_fix_session();
        CHECK(s.shadow_applied && s.shadow_declined);
        CHECK(xb3_shader_fix_outcome(s.shadow_enabled, s.shadow_applied, s.shadow_declined) ==
              Xb3ShaderFixOutcome::PatchedAndDeclined);
    }
    {
        ScopedTitle other("xc2ns2", "3.0.0", 0x010074F013262000ull);
        CHECK(!xb3_shader_fix_title_supported());
        set_fix_config_session(true, true);
        const Xb3ShaderFixSession s = xb3_shader_fix_session();
        CHECK(s.active);
        CHECK(!s.ao_enabled && !s.shadow_enabled);
        std::vector<uint32_t> w = ao.words;
        CHECK(!xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, w));
        CHECK(w == ao.words);
    }
}

// Environment variables override the ini value both for the saved F1 helper and for the frozen session.
NXTEST(session_reads_environment_override) {
    FixConfigGuard fix_cfg;
    EnvVarGuard env_ao("NXRT_NVN_XB3_AO_GRID_FIX", "1");
    EnvVarGuard env_shadow("NXRT_NVN_XB3_SHADOW_EDGE_FIX", "");
    ScopedTitle title("xc3ns2", "3.0.0", 0x010074F013262000ull);
    const std::string ao_hash = "c43c06613749c77f";
    const AoBuilt ao = build_ao();

    set_fix_config(false, false);
    xb3_shader_fix_session_reset();
    xb3_shader_fix_session_begin();
    CHECK(xb3_shader_fix_saved_enabled(false));
    CHECK(xb3_shader_fix_saved_from_env(false));
    CHECK(!xb3_shader_fix_saved_enabled(true));
    CHECK(!xb3_shader_fix_saved_from_env(true));
    Xb3ShaderFixSession s = xb3_shader_fix_session();
    CHECK(s.active && s.ao_enabled && !s.shadow_enabled);
    std::vector<uint32_t> w = ao.words;
    REQUIRE(xb3_apply_shader_fixes(ao_hash, ShaderStage::Fragment, w));
    CHECK(w.size() == ao.words.size() + 5);

    env_ao.clear();
    CHECK(!xb3_shader_fix_saved_enabled(false));
    CHECK(!xb3_shader_fix_saved_from_env(false));
    // The active session keeps the value frozen when the environment changes after it began.
    s = xb3_shader_fix_session();
    CHECK(s.active && s.ao_enabled && !s.shadow_enabled);
    xb3_shader_fix_session_reset();
    xb3_shader_fix_session_begin();
    s = xb3_shader_fix_session();
    CHECK(s.active && !s.ao_enabled && !s.shadow_enabled);

    // An environment off beats an ini on, and the session stores the effective off value.
    nxrt::config_set("nvn", "xb3_ao_grid_fix", "1");
    nxrt::config_set("nvn", "xb3_shadow_edge_fix", "1");
    _putenv_s("NXRT_NVN_XB3_AO_GRID_FIX", "0");
    _putenv_s("NXRT_NVN_XB3_SHADOW_EDGE_FIX", "1");
    CHECK(!xb3_shader_fix_saved_enabled(false));
    CHECK(xb3_shader_fix_saved_from_env(false));
    CHECK(xb3_shader_fix_saved_enabled(true));
    CHECK(xb3_shader_fix_saved_from_env(true));
    xb3_shader_fix_session_reset();
    xb3_shader_fix_session_begin();
    s = xb3_shader_fix_session();
    CHECK(s.active && !s.ao_enabled && s.shadow_enabled);
}

// Saving the two switches writes only [nvn] keys into an existing nxrt.ini, preserving comments and
// unrelated keys, and a failed write leaves the file and loaded configuration unchanged.
NXTEST(config_keys_persist_and_failed_write_keeps_config) {
    FixConfigGuard fix_cfg;
    TempIni ti;
    REQUIRE(ti.ok);
    const std::string original =
        "; keep this comment\n[nvn]\nother_key = 7\nxb3_ao_grid_fix = 0\nxb3_shadow_edge_fix = 0\n";
    {
        std::ofstream out(ti.path, std::ios::binary | std::ios::trunc);
        REQUIRE(out.good());
        out << original;
    }
    REQUIRE(nxrt::config_load_file(ti.path.string().c_str()));
    std::string err;
    CHECK(xb3_shader_fix_save(false, true, &err));
    CHECK(err.empty());
    CHECK(xb3_shader_fix_save(true, true, &err));
    CHECK(err.empty());
    CHECK(xb3_shader_fix_saved_enabled(false));
    CHECK(xb3_shader_fix_saved_enabled(true));
    CHECK(!xb3_shader_fix_saved_from_env(false));
    {
        std::ifstream in(ti.path, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(text.find("; keep this comment") != std::string::npos);
        CHECK(text.find("other_key = 7") != std::string::npos);
        CHECK(text.find("xb3_ao_grid_fix = 1") != std::string::npos);
        CHECK(text.find("xb3_shadow_edge_fix = 1") != std::string::npos);
        CHECK(text.find("xb3_ao_grid_fix = 0") == std::string::npos);
    }
    nxrt::config_clear();
    REQUIRE(nxrt::config_load_file(ti.path.string().c_str()));
    CHECK(xb3_shader_fix_saved_enabled(false));
    CHECK(xb3_shader_fix_saved_enabled(true));
    CHECK(xb3_shader_fix_save(false, false, &err));
    nxrt::config_clear();
    REQUIRE(nxrt::config_load_file(ti.path.string().c_str()));
    CHECK(!xb3_shader_fix_saved_enabled(false));
    CHECK(xb3_shader_fix_saved_enabled(true));

    // A path under a missing directory cannot be written; the error is reported and no file is created.
    const fs::path missing = ti.root / "missing" / "nxrt.ini";
    CHECK(!nxrt::config_load_file(missing.string().c_str()));
    err.clear();
    CHECK(!xb3_shader_fix_save(false, true, &err));
    CHECK(!err.empty());
    CHECK(!fs::exists(missing));
    nxrt::config_load_file("");
}

// Opening a shader cache freezes the effective toggles before preload or normal loading; later changes
// do not mix with shaders loaded in that session, and a reset starts a new session with the new values.
NXTEST(cache_open_freezes_values_for_later_changes) {
    FixConfigGuard fix_cfg;
    TempCache tc;
    REQUIRE(tc.ok);
    const std::string ao_hash = "c43c06613749c77f";
    const std::string shadow_hash = "0512459d31875858";
    const AoBuilt ao = build_ao();
    const ShadowBuilt shadow = build_shadow();
    REQUIRE(tc.write_cache(ao_hash, ao.words));
    REQUIRE(tc.write_cache(shadow_hash, shadow.words));
    CacheConfigGuard cache_cfg;
    set_cache_config();
    ScopedTitle title("xc3ns2", "3.0.0", 0x010074F013262000ull);

    set_fix_config(true, false);
    ShaderCache c;
    REQUIRE(c.open(tc.dir.generic_string()));
    set_fix_config(false, true);   // a saved change after the session started must not affect it
    const ShaderInfo* a = c.load_stub(ao_hash);
    REQUIRE(a != nullptr);
    CHECK(a->spirv.size() == ao.words.size() + 5);
    const ShaderInfo* s = c.load_stub(shadow_hash);
    REQUIRE(s != nullptr);
    CHECK(s->spirv == shadow.words);
    {
        const Xb3ShaderFixSession state = xb3_shader_fix_session();
        CHECK(state.active && state.ao_enabled && !state.shadow_enabled);
        CHECK(state.ao_applied && !state.shadow_applied);
    }

    xb3_shader_fix_session_reset();
    ShaderCache c2;
    REQUIRE(c2.open(tc.dir.generic_string()));
    const ShaderInfo* a2 = c2.load_stub(ao_hash);
    REQUIRE(a2 != nullptr);
    CHECK(a2->spirv == ao.words);
    const ShaderInfo* s2 = c2.load_stub(shadow_hash);
    REQUIRE(s2 != nullptr);
    CHECK(s2->spirv != shadow.words);
    {
        const Xb3ShaderFixSession state = xb3_shader_fix_session();
        CHECK(state.active && !state.ao_enabled && state.shadow_enabled);
        CHECK(!state.ao_applied && state.shadow_applied);
    }
}

// A session begun before the shader cache opens keeps its frozen values when the cache opens later,
// and opening additional caches in that session keeps the same values and outcomes. Reset starts a new session.
NXTEST(session_begin_is_idempotent_before_cache_open_and_across_caches) {
    FixConfigGuard fix_cfg;
    TempCache tc;
    REQUIRE(tc.ok);
    const std::string ao_hash = "c43c06613749c77f";
    const std::string shadow_hash = "0512459d31875858";
    const AoBuilt ao = build_ao();
    const ShadowBuilt shadow = build_shadow();
    std::vector<uint32_t> shadow_rewritten;
    REQUIRE(xb3_read_shadow_in_place(shadow.words, "fp_t_tcb_14", shadow_rewritten));
    REQUIRE(tc.write_cache(ao_hash, ao.words));
    REQUIRE(tc.write_cache(shadow_hash, shadow.words));
    CacheConfigGuard cache_cfg;
    set_cache_config();
    ScopedTitle title("xc3ns2", "3.0.0", 0x010074F013262000ull);

    // The session starts with the defaults off before the first cache access; a saved toggle
    // afterwards stays pending for the next session.
    set_fix_config(false, false);
    xb3_shader_fix_session_reset();
    xb3_shader_fix_session_begin();
    set_fix_config(true, true);
    {
        ShaderCache c;
        REQUIRE(c.open(tc.dir.generic_string()));
        Xb3ShaderFixSession s = xb3_shader_fix_session();
        CHECK(s.active && !s.ao_enabled && !s.shadow_enabled);
        const ShaderInfo* a = c.load_stub(ao_hash);
        REQUIRE(a != nullptr);
        CHECK(a->spirv == ao.words);
        const ShaderInfo* sh = c.load_stub(shadow_hash);
        REQUIRE(sh != nullptr);
        CHECK(sh->spirv == shadow.words);
        s = xb3_shader_fix_session();
        CHECK(!s.ao_applied && !s.ao_declined && !s.shadow_applied && !s.shadow_declined);
    }

    // A new session captures the saved values. Another cache opened in that session, even after
    // another saved change, keeps the same frozen values and outcomes.
    xb3_shader_fix_session_reset();
    xb3_shader_fix_session_begin();
    {
        ShaderCache c1;
        REQUIRE(c1.open(tc.dir.generic_string()));
        const ShaderInfo* a1 = c1.load_stub(ao_hash);
        REQUIRE(a1 != nullptr);
        CHECK(a1->spirv.size() == ao.words.size() + 5);
        const ShaderInfo* sh1 = c1.load_stub(shadow_hash);
        REQUIRE(sh1 != nullptr);
        CHECK(sh1->spirv == shadow_rewritten);
        Xb3ShaderFixSession s = xb3_shader_fix_session();
        CHECK(s.active && s.ao_enabled && s.shadow_enabled && s.ao_applied && s.shadow_applied);
        set_fix_config(false, false);
        ShaderCache c2;
        REQUIRE(c2.open(tc.dir.generic_string()));
        s = xb3_shader_fix_session();
        CHECK(s.active && s.ao_enabled && s.shadow_enabled && s.ao_applied && s.shadow_applied);
        const ShaderInfo* a2 = c2.load_stub(ao_hash);
        REQUIRE(a2 != nullptr);
        CHECK(a2->spirv.size() == ao.words.size() + 5);
        const ShaderInfo* sh2 = c2.load_stub(shadow_hash);
        REQUIRE(sh2 != nullptr);
        CHECK(sh2->spirv == shadow_rewritten);
        s = xb3_shader_fix_session();
        CHECK(s.active && s.ao_enabled && s.shadow_enabled && s.ao_applied && s.shadow_applied);
    }

    // Reset starts a new session that captures the current off values and clears stale outcomes.
    xb3_shader_fix_session_reset();
    xb3_shader_fix_session_begin();
    {
        ShaderCache c3;
        REQUIRE(c3.open(tc.dir.generic_string()));
        Xb3ShaderFixSession s = xb3_shader_fix_session();
        CHECK(s.active && !s.ao_enabled && !s.shadow_enabled);
        CHECK(!s.ao_applied && !s.ao_declined && !s.shadow_applied && !s.shadow_declined);
        const ShaderInfo* a3 = c3.load_stub(ao_hash);
        REQUIRE(a3 != nullptr);
        CHECK(a3->spirv == ao.words);
        const ShaderInfo* sh3 = c3.load_stub(shadow_hash);
        REQUIRE(sh3 != nullptr);
        CHECK(sh3->spirv == shadow.words);
    }
}
