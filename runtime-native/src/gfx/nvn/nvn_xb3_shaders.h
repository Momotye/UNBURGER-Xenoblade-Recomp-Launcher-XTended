// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade 3 fragment shader rewrites for scaled occlusion grids and shadow edges.
//
// xb3_scale_ao_gather_size multiplies each load of c[3][5].xy, the native depth texture size Xenoblade 3 uses to
// build its four-depth gather weights, by support_buffer.render_scale[0] so the weights follow a scaled render
// target.
// xb3_read_shadow_in_place changes the coordinate of each implicit shadow sample from "fp_t_tcb_14" or
// "fp_t_tcb_16" to the coordinate passed to the fragment shader's "fp_t_tcb_E" depth sample, so the shadow is
// read at the pixel's own place.
//
// Both functions check the opcode shapes, names, image types, operands and control flow the rewrite relies on: one
// Fragment "main" entry point, unique named variables with the expected storage and types, all target instructions
// inside that entry function and reachable, dominating definitions, a complete instruction stream and enough ID
// bound room. These checks are not a general SPIR-V validator; the shader cache reflects every module first. The
// input and the output stay unchanged when a rewrite declines. The rewrites are idempotent: a module that already
// carries the rewritten shape is declined without another change.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "nvn_shaders.h"

namespace nxrt::nvn::be {

// Rewrites in (leaving in unchanged) and writes the complete rewritten module to out. Returns false and sets
// *why, when it declines.
bool xb3_scale_ao_gather_size(const std::vector<uint32_t>& in, std::vector<uint32_t>& out, std::string* why = nullptr);
bool xb3_read_shadow_in_place(const std::vector<uint32_t>& in, const char* shadow_texture, std::vector<uint32_t>& out,
                              std::string* why = nullptr);

// Applies the enabled [nvn] xb3_ao_grid_fix or [nvn] xb3_shadow_edge_fix rewrite to in-memory SPIR-V. The shader
// cache keeps the raw translation on disk and applies the rewrite when it publishes a ShaderInfo: normal load,
// load_stub/prewarm, preload and hot reload, and the on-demand install. Both keys default off. Fragment stage, hash
// and the exact Xenoblade 3 3.0.0 title (title id xc3ns2, version 3.0.0, program id 0x010074F013262000) are checked
// before the toggle keys are read, so unrelated shaders and titles never read the configuration. Returns true when
// the words changed; false leaves the words unchanged and sets *why when a guard or a configured rewrite declines.
// Call once after the cache's raw SPIR-V post-processing and before publishing the ShaderInfo. The effective
// toggles are frozen for the session (see xb3_shader_fix_session_begin) rather than read for each shader, so
// shaders loaded in one session cannot mix old and new rewrite decisions.
bool xb3_apply_shader_fixes(const std::string& hash, ShaderStage stage, std::vector<uint32_t>& words,
                            std::string* why = nullptr);

// Effective state of the two opt-in rewrites for one game session. The session captures both toggles once,
// before any shader can be loaded (preload, normal load, load_stub/prewarm or on-demand), and keeps them until
// reset. The outcome flags record only rewrites actually attempted in this session: applied means a matching
// hash was rewritten in memory; declined means a matching hash was left unchanged. They never claim that the
// changed words reached displayed pixels.
struct Xb3ShaderFixSession {
    bool active = false;
    bool ao_enabled = false;
    bool shadow_enabled = false;
    bool ao_applied = false;
    bool ao_declined = false;
    bool shadow_applied = false;
    bool shadow_declined = false;
};

// Captures the effective [nvn] toggles (environment over ini over off) when no session is active, clearing the
// outcome flags; returns immediately when a session is already active, so a later cache open or play start keeps
// the frozen values and outcomes. For other titles or builds the session stores both toggles off without reading
// the keys.
void xb3_shader_fix_session_begin();
// Clears the frozen toggles and outcome flags at a real session boundary. Waits for in-flight shader-fix
// applications to finish before clearing, so a late rewrite cannot record an outcome in the next session.
void xb3_shader_fix_session_reset();
// Returns one coherent copy of the session state.
Xb3ShaderFixSession xb3_shader_fix_session();
// True when the registered title is the exact Xenoblade 3 3.0.0 build the rewrites support.
bool xb3_shader_fix_title_supported();
// Maps a switch's frozen value and session outcomes to the F1 status: off, waiting for a matching shader,
// applied to matching shaders, no matching shader could be patched, or partly applied.
enum class Xb3ShaderFixOutcome : uint8_t { Off, Waiting, Patched, Declined, PatchedAndDeclined };
Xb3ShaderFixOutcome xb3_shader_fix_outcome(bool enabled, bool applied, bool declined);
// Effective saved [nvn] toggle value (environment wins over nxrt.ini) and whether the environment sets it.
bool xb3_shader_fix_saved_enabled(bool shadow);
bool xb3_shader_fix_saved_from_env(bool shadow);
// Writes the saved toggle value to [nvn] in nxrt.ini, preserving other keys; false with *err on failure.
bool xb3_shader_fix_save(bool shadow, bool enabled, std::string* err = nullptr);

}  // namespace nxrt::nvn::be
