# Provenance and licences

This directory is a minimal, file-level subset of the `tools/` tree of the recompilation project
this runtime derives from: the two libraries the native runtime compiles and links, their licences,
and nothing else.

| Path | Source | Licence |
|---|---|---|
| `tiling/include`, `tiling/src` | `tools/tiling` in that upstream tree, derived from Ryujinx.Graphics.Texture with the pattern of SuperMarioWonderRecomp `tools/maxwell` | MIT (Ryujinx Team and Contributors; BelmanteGu), texts in `tiling/licenses/` |
| `textures/include`, `textures/src`, `textures/cmake` | `tools/textures` in that upstream tree (ASTC → BC7 transcoder) | GPL-3.0-or-later |
| `textures/third_party/astc-encoder` | ARM astc-encoder 5.7.0, decode-only sources used by the transcoder | Apache-2.0, `textures/licenses/LICENSE.astc-encoder.Apache-2.0` |
| `textures/third_party/bc7enc_rdo` | bc7enc_rdo (bc7e), C++ port used by the transcoder | MIT-style attribution, `textures/licenses/LICENSE.bc7enc_rdo` |
| `textures/third_party/ispc`-derived headers | ISPC runtime helpers used by the generated BC7 port | BSD-3-Clause, `textures/licenses/LICENSE.ispc.BSD-3-Clause` |

The subset contains only the translation units, headers and CMake fragments the runtime build
reads (`tiling/src/tegra_tiling.cpp`, `textures/cmake/a2b_cpp.cmake` and the sources it adds).
Upstream READMEs, command-line tools, tests, benchmark data, generated binaries and the ISPC
toolchain are not copied. `astcenccli_internal.h` was removed because no retained source
includes it.

Local project changes in this subset: `textures/src/bc7e_cpp.cpp` and
`textures/src/bc7e_cpp_dispatch.cpp` hold the local C++ port of bc7e and its CPUID dispatch;
`textures/src/a2b.cpp` and `textures/cmake/a2b_cpp.cmake` build and use that port with the
`A2B_ASTC_STATIC` path, and `textures/src/a2b.cpp` carries the Linux `HMODULE` shim.
`textures/src/astcenc_avx2.h` declares the prefixed entry points and
`textures/src/astcenc_avx2_prefix.h` maps the astcenc C names to them for a second compilation
of the unmodified ARM astcenc 5.7.0 sources with AVX2, F16C and POPCNT, in a private namespace;
that copy is built only when the compiler accepts the AVX2 flags. `textures/src/a2b.cpp` selects
SSE2 or AVX2 on first decoder initialization by CPUID, with the `A2B_ASTC_SSE2` environment
override. The local additions carry GPL-3.0-or-later headers and do not change the upstream
licences above.

The runtime build selects this copy with `NXRT_TOOLS_DIR`; it does not read a `tools/`
checkout or any private reference at build or run time.
