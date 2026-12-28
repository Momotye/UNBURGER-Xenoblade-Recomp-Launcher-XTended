# SPDX-License-Identifier: GPL-3.0-or-later
# astc2bc7 built from source without the ISPC compiler: src/a2b.cpp with bc7e translated to C++ (src/bc7e_cpp.cpp, from
# scripts/port_bc7e.py; compiled for baseline x86-64 and for AVX2 + FMA, picked by CPUID in src/bc7e_cpp_dispatch.cpp) and ARM astcenc's
# decoder compiled in (baseline SSE2 and, where the compiler supports the flags, an AVX2 + F16C + POPCNT copy picked by CPUID in
# src/a2b.cpp; no DLLs). Needs third_party/astc-encoder (scripts/fetch_third_party.ps1).
#   include(<tools/textures>/cmake/a2b_cpp.cmake)
#   a2b_add_cpp_library(<target>)     static library; links like astc2bc7.lib (include/astc2bc7.h)
set(A2B_TEXTURES_DIR "${CMAKE_CURRENT_LIST_DIR}/.." CACHE INTERNAL "")

include(CheckCXXCompilerFlag)

function(a2b_cpp_sources_present out)
    if(EXISTS "${A2B_TEXTURES_DIR}/third_party/astc-encoder/Source/astcenc.h" AND EXISTS "${A2B_TEXTURES_DIR}/src/bc7e_cpp.cpp")
        set(${out} TRUE PARENT_SCOPE)
    else()
        set(${out} FALSE PARENT_SCOPE)
    endif()
endfunction()

# The AVX2 astcenc copy uses the same source files compiled with AVX2, F16C and POPCNT. All of its C++ and C entry points live
# in a private namespace or carry an nxrt_astcenc_avx2_ prefix, so the baseline SSE2 copy keeps the original symbols.
set(A2B_ASTC_AVX2_AVAILABLE FALSE)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i[3-6]86)$")
    if(MSVC)
        check_cxx_compiler_flag("/arch:AVX2" A2B_CXX_HAS_ARCH_AVX2)
        if(A2B_CXX_HAS_ARCH_AVX2)
            set(A2B_ASTC_AVX2_AVAILABLE TRUE)
            set(A2B_ASTC_AVX2_OPTIONS /arch:AVX2)
        endif()
    else()
        check_cxx_compiler_flag("-mavx2" A2B_CXX_HAS_MAVX2)
        check_cxx_compiler_flag("-mf16c" A2B_CXX_HAS_MF16C)
        check_cxx_compiler_flag("-mpopcnt" A2B_CXX_HAS_MPOPCNT)
        if(A2B_CXX_HAS_MAVX2 AND A2B_CXX_HAS_MF16C AND A2B_CXX_HAS_MPOPCNT)
            set(A2B_ASTC_AVX2_AVAILABLE TRUE)
            set(A2B_ASTC_AVX2_OPTIONS -mavx2 -mf16c -mpopcnt)
        endif()
    endif()
endif()

function(a2b_add_cpp_library name)
    set(tex "${A2B_TEXTURES_DIR}")
    set(astc "${tex}/third_party/astc-encoder/Source")
    set(astc_files averages_and_directions block_sizes color_quantize color_unquantize compress_symbolic compute_variance decompress_symbolic
                   diagnostic_trace entry find_best_partitioning ideal_endpoints_and_weights image integer_sequence mathlib mathlib_softfloat
                   partition_tables percentile_tables pick_best_endpoint_format quantization symbolic_physical weight_align weight_quant_xfer_tables)
    set(astc_sources "")
    foreach(f ${astc_files})
        list(APPEND astc_sources "${astc}/astcenc_${f}.cpp")
    endforeach()
    # the AVX2 + FMA build of the encoder (bc7e_cpp::avx2); the baseline one (bc7e_cpp::scalar) is in the library itself
    add_library(${name}_bc7e_avx2 OBJECT "${tex}/src/bc7e_cpp.cpp")
    target_compile_definitions(${name}_bc7e_avx2 PRIVATE BC7E_CPP_VARIANT=avx2)
    if(MSVC)
        target_compile_options(${name}_bc7e_avx2 PRIVATE /arch:AVX2)
    else()
        target_compile_options(${name}_bc7e_avx2 PRIVATE -mavx2 -mfma)
    endif()
    set(a2b_astc_avx2_objects "")
    set(a2b_astc_avx2_define "")
    if(A2B_ASTC_AVX2_AVAILABLE)
        set(avx2_dir "${CMAKE_CURRENT_BINARY_DIR}/a2b_astcenc_avx2")
        file(MAKE_DIRECTORY "${avx2_dir}")
        set(avx2_sources "")
        foreach(f ${astc_files})
            set(wrapper "${avx2_dir}/astcenc_${f}_avx2.cpp")
            file(WRITE "${wrapper}"
                "#include <algorithm>\n#include <array>\n#include <atomic>\n#include <cassert>\n#include <cfloat>\n#include <cfenv>\n"
                "#include <cmath>\n#include <condition_variable>\n#include <cstdarg>\n#include <cstddef>\n#include <cstdint>\n"
                "#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n#include <fstream>\n#include <functional>\n"
                "#include <immintrin.h>\n#include <iostream>\n#include <limits>\n#include <mutex>\n#include <new>\n"
                "#include <string>\n#include <type_traits>\n#include <utility>\n#include <vector>\n"
                "#include \"${tex}/src/astcenc_avx2_prefix.h\"\n"
                "namespace nxrt_astcenc_avx2_impl {\n"
                "#include \"${astc}/astcenc_${f}.cpp\"\n"
                "}\n")
            list(APPEND avx2_sources "${wrapper}")
        endforeach()
        add_library(${name}_astcenc_avx2 OBJECT ${avx2_sources})
        target_include_directories(${name}_astcenc_avx2 PRIVATE "${astc}" "${tex}/src")
        target_compile_definitions(${name}_astcenc_avx2 PRIVATE
            ASTCENC_DECOMPRESS_ONLY ASTCENC_NEON=0 ASTCENC_SVE=0
            ASTCENC_SSE=41 ASTCENC_AVX=2 ASTCENC_POPCNT=1 ASTCENC_F16C=1 ASTCENC_X86_GATHERS=1)
        target_compile_options(${name}_astcenc_avx2 PRIVATE ${A2B_ASTC_AVX2_OPTIONS})
        set_source_files_properties(${avx2_sources} PROPERTIES COMPILE_OPTIONS "-w")
        if(MSVC)
            set_source_files_properties(${avx2_sources} PROPERTIES COMPILE_OPTIONS "/w")
        endif()
        set(a2b_astc_avx2_objects $<TARGET_OBJECTS:${name}_astcenc_avx2>)
        set(a2b_astc_avx2_define A2B_ASTC_HAVE_AVX2)
    endif()
    add_library(${name} STATIC "${tex}/src/a2b.cpp" "${tex}/src/bc7e_cpp.cpp" "${tex}/src/bc7e_cpp_dispatch.cpp" ${astc_sources}
                $<TARGET_OBJECTS:${name}_bc7e_avx2> ${a2b_astc_avx2_objects})
    target_include_directories(${name} PUBLIC "${tex}/include" PRIVATE "${tex}/src" "${astc}")
    target_compile_definitions(${name} PRIVATE A2B_BC7E_CPP A2B_ASTC_STATIC A2B_ASTC_STATIC_ISA="sse2" BC7E_CPP_HAVE_AVX2 ${a2b_astc_avx2_define} _CRT_SECURE_NO_WARNINGS
                               ASTCENC_DECOMPRESS_ONLY ASTCENC_NEON=0 ASTCENC_SVE=0 ASTCENC_SSE=20 ASTCENC_AVX=0 ASTCENC_POPCNT=0 ASTCENC_F16C=0
                               ASTCENC_X86_GATHERS=0)
    # third-party and generated code: built as it is, without the warnings of the code around it
    if(MSVC)
        set_source_files_properties(${astc_sources} "${tex}/src/bc7e_cpp.cpp" PROPERTIES COMPILE_OPTIONS "/w")
    else()
        set_source_files_properties(${astc_sources} "${tex}/src/bc7e_cpp.cpp" PROPERTIES COMPILE_OPTIONS "-w")
    endif()
endfunction()
