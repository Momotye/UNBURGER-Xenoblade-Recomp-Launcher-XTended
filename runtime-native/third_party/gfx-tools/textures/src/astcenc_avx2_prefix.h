// SPDX-License-Identifier: GPL-3.0-or-later
// Renames the C entry points of the AVX2 astcenc decoder object library (cmake/a2b_cpp.cmake) so the baseline SSE2
// copy keeps the original astcenc_* symbols. Internal C++ symbols are inside namespace nxrt_astcenc_avx2_impl.
#pragma once
#define astcenc_config_init nxrt_astcenc_avx2_config_init
#define astcenc_context_alloc nxrt_astcenc_avx2_context_alloc
#define astcenc_context_free nxrt_astcenc_avx2_context_free
#define astcenc_compress_image nxrt_astcenc_avx2_compress_image
#define astcenc_compress_reset nxrt_astcenc_avx2_compress_reset
#define astcenc_compress_cancel nxrt_astcenc_avx2_compress_cancel
#define astcenc_decompress_image nxrt_astcenc_avx2_decompress_image
#define astcenc_decompress_reset nxrt_astcenc_avx2_decompress_reset
#define astcenc_get_block_info nxrt_astcenc_avx2_get_block_info
#define astcenc_get_error_string nxrt_astcenc_avx2_get_error_string
