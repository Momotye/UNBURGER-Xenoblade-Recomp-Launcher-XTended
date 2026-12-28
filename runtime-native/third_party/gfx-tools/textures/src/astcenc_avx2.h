// SPDX-License-Identifier: GPL-3.0-or-later
// AVX2 + F16C + POPCNT entry points of the astcenc 5.7.0 decoder object library (cmake/a2b_cpp.cmake). The same astcenc
// sources are compiled in a private namespace with the public names prefixed, so the baseline SSE2 copy keeps its own
// symbols. a2b.cpp selects one set by CPUID on the first decoder initialization.
#pragma once
#include "astcenc.h"

#ifdef A2B_ASTC_HAVE_AVX2
extern "C" {
astcenc_error nxrt_astcenc_avx2_config_init(enum astcenc_profile profile, unsigned int block_x, unsigned int block_y,
                                            unsigned int block_z, float quality, unsigned int flags,
                                            struct astcenc_config* config);
astcenc_error nxrt_astcenc_avx2_context_alloc(const struct astcenc_config* config, unsigned int thread_count,
                                              struct astcenc_context** context,
                                              const struct astcenc_context* parent_context);
astcenc_error nxrt_astcenc_avx2_decompress_image(struct astcenc_context* context, const uint8_t* data,
                                                 size_t data_len, struct astcenc_image* image_out,
                                                 const struct astcenc_swizzle* swizzle, unsigned int thread_index);
void nxrt_astcenc_avx2_context_free(struct astcenc_context* context);
const char* nxrt_astcenc_avx2_get_error_string(enum astcenc_error status);
}
#endif
