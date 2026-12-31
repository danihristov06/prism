#ifndef PRISM_GPU_HPP
#define PRISM_GPU_HPP

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace prism {
namespace gpu {

enum class ComputeDevice : uint8_t {
    Cpu = 0,
    Gpu = 1,
    Auto = 2,
};

enum class KernelKind : uint8_t {
    ComputeHeavy = 0,
    LinearLight = 1,
};

inline ComputeDevice g_compute_device = ComputeDevice::Cpu;

struct GpuInfo {
    bool available = false;
    std::string name;
    std::string vendor;
    uint32_t vendor_id = 0;
    uint64_t vram_mb = 0;
    uint32_t compute_units = 0;
    uint32_t clock_mhz = 0;
    bool unified = false;
    bool discrete = false;
    uint64_t max_alloc_mb = 0;
    std::string opencl_version;
};

#ifdef _WIN32

// Minimal OpenCL 1.2 C ABI (zero external SDK dependency)
using cl_int = int32_t;
using cl_uint = uint32_t;
using cl_ulong = uint64_t;
using cl_bool = uint32_t;
using cl_bitfield = uint64_t;
using cl_device_type = cl_bitfield;
using cl_mem_flags = cl_bitfield;
using cl_map_flags = cl_bitfield;
using cl_command_queue_properties = cl_bitfield;
using cl_platform_info = cl_uint;
using cl_device_info = cl_uint;
using cl_program_build_info = cl_uint;

struct _cl_platform_id;
struct _cl_device_id;
struct _cl_context;
struct _cl_command_queue;
struct _cl_mem;
struct _cl_program;
struct _cl_kernel;
struct _cl_event;

using cl_platform_id = _cl_platform_id*;
using cl_device_id = _cl_device_id*;
using cl_context = _cl_context*;
using cl_command_queue = _cl_command_queue*;
using cl_mem = _cl_mem*;
using cl_program = _cl_program*;
using cl_kernel = _cl_kernel*;
using cl_event = _cl_event*;

constexpr cl_int PRISM_CL_SUCCESS = 0;
constexpr cl_int PRISM_CL_INVALID_WORK_GROUP_SIZE = -54;
constexpr cl_device_type PRISM_CL_DEVICE_TYPE_GPU = (1ULL << 2);
constexpr cl_platform_info PRISM_CL_PLATFORM_NAME = 0x0902;
constexpr cl_device_info PRISM_CL_DEVICE_VENDOR_ID = 0x1001;
constexpr cl_device_info PRISM_CL_DEVICE_MAX_COMPUTE_UNITS = 0x1002;
constexpr cl_device_info PRISM_CL_DEVICE_MAX_WORK_GROUP_SIZE = 0x1004;
constexpr cl_device_info PRISM_CL_DEVICE_MAX_CLOCK_FREQUENCY = 0x100C;
constexpr cl_device_info PRISM_CL_DEVICE_MAX_MEM_ALLOC_SIZE = 0x1010;
constexpr cl_device_info PRISM_CL_DEVICE_GLOBAL_MEM_SIZE = 0x101F;
constexpr cl_device_info PRISM_CL_DEVICE_AVAILABLE = 0x1027;
constexpr cl_device_info PRISM_CL_DEVICE_COMPILER_AVAILABLE = 0x1028;
constexpr cl_device_info PRISM_CL_DEVICE_NAME = 0x102B;
constexpr cl_device_info PRISM_CL_DEVICE_VENDOR = 0x102C;
constexpr cl_device_info PRISM_CL_DRIVER_VERSION = 0x102D;
constexpr cl_device_info PRISM_CL_DEVICE_VERSION = 0x102F;
constexpr cl_device_info PRISM_CL_DEVICE_HOST_UNIFIED_MEMORY = 0x1035;
constexpr cl_uint PRISM_CL_PROGRAM_BINARY_SIZES = 0x1165;
constexpr cl_uint PRISM_CL_PROGRAM_BINARIES = 0x1166;
constexpr cl_mem_flags PRISM_CL_MEM_READ_WRITE = (1ULL << 0);
constexpr cl_mem_flags PRISM_CL_MEM_WRITE_ONLY = (1ULL << 1);
constexpr cl_mem_flags PRISM_CL_MEM_READ_ONLY = (1ULL << 2);
constexpr cl_mem_flags PRISM_CL_MEM_USE_HOST_PTR = (1ULL << 3);
constexpr cl_mem_flags PRISM_CL_MEM_ALLOC_HOST_PTR = (1ULL << 4);
constexpr cl_mem_flags PRISM_CL_MEM_COPY_HOST_PTR = (1ULL << 5);
constexpr cl_map_flags PRISM_CL_MAP_READ = (1ULL << 0);
constexpr cl_map_flags PRISM_CL_MAP_WRITE = (1ULL << 1);

using fn_clGetPlatformIDs = cl_int (__stdcall*)(cl_uint, cl_platform_id*, cl_uint*);
using fn_clGetPlatformInfo = cl_int (__stdcall*)(cl_platform_id, cl_platform_info, size_t, void*, size_t*);
using fn_clGetDeviceIDs = cl_int (__stdcall*)(cl_platform_id, cl_device_type, cl_uint, cl_device_id*, cl_uint*);
using fn_clGetDeviceInfo = cl_int (__stdcall*)(cl_device_id, cl_device_info, size_t, void*, size_t*);
using fn_clCreateContext = cl_context (__stdcall*)(const intptr_t*, cl_uint, const cl_device_id*, void*, void*, cl_int*);
using fn_clCreateCommandQueue = cl_command_queue (__stdcall*)(cl_context, cl_device_id, cl_command_queue_properties, cl_int*);
using fn_clCreateProgramWithSource = cl_program (__stdcall*)(cl_context, cl_uint, const char**, const size_t*, cl_int*);
using fn_clCreateProgramWithBinary = cl_program (__stdcall*)(cl_context, cl_uint, const cl_device_id*, const size_t*, const unsigned char**, cl_int*, cl_int*);
using fn_clGetProgramInfo = cl_int (__stdcall*)(cl_program, cl_uint, size_t, void*, size_t*);
using fn_clBuildProgram = cl_int (__stdcall*)(cl_program, cl_uint, const cl_device_id*, const char*, void*, void*);
using fn_clCreateKernel = cl_kernel (__stdcall*)(cl_program, const char*, cl_int*);
using fn_clCreateBuffer = cl_mem (__stdcall*)(cl_context, cl_mem_flags, size_t, void*, cl_int*);
using fn_clEnqueueReadBuffer = cl_int (__stdcall*)(cl_command_queue, cl_mem, cl_bool, size_t, size_t, void*, cl_uint, const cl_event*, cl_event*);
using fn_clEnqueueWriteBuffer = cl_int (__stdcall*)(cl_command_queue, cl_mem, cl_bool, size_t, size_t, const void*, cl_uint, const cl_event*, cl_event*);
using fn_clEnqueueCopyBuffer = cl_int (__stdcall*)(cl_command_queue, cl_mem, cl_mem, size_t, size_t, size_t, cl_uint, const cl_event*, cl_event*);
using fn_clEnqueueMapBuffer = void* (__stdcall*)(cl_command_queue, cl_mem, cl_bool, cl_map_flags, size_t, size_t, cl_uint, const cl_event*, cl_event*, cl_int*);
using fn_clEnqueueUnmapMemObject = cl_int (__stdcall*)(cl_command_queue, cl_mem, void*, cl_uint, const cl_event*, cl_event*);
using fn_clSetKernelArg = cl_int (__stdcall*)(cl_kernel, cl_uint, size_t, const void*);
using fn_clEnqueueNDRangeKernel = cl_int (__stdcall*)(cl_command_queue, cl_kernel, cl_uint, const size_t*, const size_t*, const size_t*, cl_uint, const cl_event*, cl_event*);
using fn_clFinish = cl_int (__stdcall*)(cl_command_queue);
using fn_clReleaseMemObject = cl_int (__stdcall*)(cl_mem);
using fn_clReleaseKernel = cl_int (__stdcall*)(cl_kernel);
using fn_clReleaseProgram = cl_int (__stdcall*)(cl_program);
using fn_clReleaseCommandQueue = cl_int (__stdcall*)(cl_command_queue);
using fn_clReleaseContext = cl_int (__stdcall*)(cl_context);
using fn_clReleaseEvent = cl_int (__stdcall*)(cl_event);

inline const char* kPrismOpenCLSource = R"CL(
inline ulong rd64(__global const uchar* p) {
    return ((ulong)p[0])       | ((ulong)p[1] << 8)  | ((ulong)p[2] << 16) | ((ulong)p[3] << 24) |
           ((ulong)p[4] << 32) | ((ulong)p[5] << 40) | ((ulong)p[6] << 48) | ((ulong)p[7] << 56);
}
inline uint rd32(__global const uchar* p) {
    return ((uint)p[0]) | ((uint)p[1] << 8) | ((uint)p[2] << 16) | ((uint)p[3] << 24);
}
inline ulong rd64_local(__local const uchar* p) {
    return ((ulong)p[0])       | ((ulong)p[1] << 8)  | ((ulong)p[2] << 16) | ((ulong)p[3] << 24) |
           ((ulong)p[4] << 32) | ((ulong)p[5] << 40) | ((ulong)p[6] << 48) | ((ulong)p[7] << 56);
}
inline uint rd32_local(__local const uchar* p) {
    return ((uint)p[0]) | ((uint)p[1] << 8) | ((uint)p[2] << 16) | ((uint)p[3] << 24);
}

__kernel void k_stride_enc(
    __global const uchar* data,
    __global uchar* out_base,
    ulong records,
    ulong total_len,
    uint S,
    uint qword_mask,
    uint dword_mask,
    ulong byte_mask)
{
    ulong gid = (ulong)get_global_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong group_start = gid - (ulong)lid;

    if (gid == 0UL) {
        ulong head_copy = (2UL * (ulong)S < total_len) ? (2UL * (ulong)S) : total_len;
        for (ulong h = 0UL; h < head_copy; ++h) {
            out_base[h] = data[h];
        }
        ulong encoded_end = (ulong)S + records * (ulong)S;
        for (ulong t = encoded_end; t < total_len; ++t) {
            out_base[t] = data[t];
        }
    }

    // Uniform check: all threads in the workgroup evaluate identical condition.
    bool fast_tile = (lsz <= 256u) && (S <= 64u) &&
                     ((group_start + (ulong)lsz) < records) &&
                     ((group_start / 4096UL) == ((group_start + (ulong)lsz - 1UL) / 4096UL));

    if (fast_tile) {
        __local uchar tile[(256 + 1) * 64];
        ulong bi = group_start / 4096UL;
        ulong r_in_block = gid - bi * 4096UL;
        ulong r_start = 1UL + bi * 4096UL;
        ulong rem = records - r_start;
        ulong r_count = (rem < 4096UL) ? rem : 4096UL;

        // Contiguous slice covering prev_src of lid=0 through src of lid=lsz-1.
        __global const uchar* in_base = data + (ulong)S + group_start * (ulong)S;
        ulong total_in = (ulong)(lsz + 1u) * (ulong)S;
        for (ulong idx = (ulong)lid; idx < total_in; idx += (ulong)lsz) {
            tile[idx] = in_base[idx];
        }
        barrier(CLK_LOCAL_MEM_FENCE);

        __local const uchar* prev_l = tile + (ulong)lid * (ulong)S;
        __local const uchar* src_l = prev_l + (ulong)S;

        uchar tmp[64];
        for (uint c = 0u; c < S; ++c) tmp[c] = src_l[c];

        uint n_qwords = S / 8u;
        for (uint q = 0u; q < n_qwords && q < 8u; ++q) {
            if ((qword_mask >> q) & 1u) {
                ulong diff = rd64_local(src_l + q * 8u) - rd64_local(prev_l + q * 8u);
                for (uint k = 0u; k < 8u; ++k) tmp[q * 8u + k] = (uchar)((diff >> (k * 8u)) & 0xFFUL);
            }
        }
        uint n_dwords = S / 4u;
        for (uint d = 2u; d < n_dwords && d < 16u; ++d) {
            if ((dword_mask >> d) & 1u) {
                uint diff32 = rd32_local(src_l + d * 4u) - rd32_local(prev_l + d * 4u);
                for (uint k = 0u; k < 4u; ++k) tmp[d * 4u + k] = (uchar)((diff32 >> (k * 8u)) & 0xFFu);
            }
        }
        if (byte_mask != 0UL) {
            for (uint b = 0u; b < S && b < 64u; ++b) {
                if ((byte_mask >> b) & 1UL) {
                    tmp[b] = (uchar)(src_l[b] - prev_l[b]);
                }
            }
        }

        __global uchar* block_out = out_base + (ulong)S + r_start * (ulong)S;
        for (uint col = 0u; col < S; ++col) {
            block_out[(ulong)col * r_count + r_in_block] = tmp[col];
        }
        return;
    }

    if (gid + 1UL >= records) return;
    ulong r_global = gid + 1UL;
    ulong bi = gid / 4096UL;
    ulong r_in_block = gid - bi * 4096UL;
    ulong r_start = 1UL + bi * 4096UL;
    ulong rem = records - r_start;
    ulong r_count = (rem < 4096UL) ? rem : 4096UL;

    ulong rec_off = (ulong)S + r_global * (ulong)S;
    __global const uchar* src = data + rec_off;
    __global const uchar* prev_src = src - S;

    uchar tmp[64];
    for (uint c = 0u; c < S; ++c) tmp[c] = src[c];

    uint n_qwords = S / 8u;
    for (uint q = 0u; q < n_qwords && q < 8u; ++q) {
        if ((qword_mask >> q) & 1u) {
            ulong diff = rd64(src + q * 8u) - rd64(prev_src + q * 8u);
            for (uint k = 0u; k < 8u; ++k) tmp[q * 8u + k] = (uchar)((diff >> (k * 8u)) & 0xFFUL);
        }
    }
    uint n_dwords = S / 4u;
    for (uint d = 2u; d < n_dwords && d < 16u; ++d) {
        if ((dword_mask >> d) & 1u) {
            uint diff32 = rd32(src + d * 4u) - rd32(prev_src + d * 4u);
            for (uint k = 0u; k < 4u; ++k) tmp[d * 4u + k] = (uchar)((diff32 >> (k * 8u)) & 0xFFu);
        }
    }
    if (byte_mask != 0UL) {
        for (uint b = 0u; b < S && b < 64u; ++b) {
            if ((byte_mask >> b) & 1UL) {
                tmp[b] = (uchar)(src[b] - prev_src[b]);
            }
        }
    }

    __global uchar* block_out = out_base + (ulong)S + r_start * (ulong)S;
    for (uint col = 0u; col < S; ++col) {
        block_out[(ulong)col * r_count + r_in_block] = tmp[col];
    }
}

__kernel void k_stride_dec(
    __global const uchar* p_in,
    __global uchar* out,
    ulong records,
    ulong total_len,
    uint S)
{
    ulong gid = (ulong)get_global_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong group_start = gid - (ulong)lid;

    if (gid == 0UL) {
        ulong head_copy = (2UL * (ulong)S < total_len) ? (2UL * (ulong)S) : total_len;
        for (ulong h = 0UL; h < head_copy; ++h) {
            out[h] = p_in[h];
        }
        ulong encoded_end = (ulong)S + records * (ulong)S;
        for (ulong t = encoded_end; t < total_len; ++t) {
            out[t] = p_in[t];
        }
    }

    // Uniform check: all threads in the workgroup evaluate identical condition.
    bool fast_tile = (lsz <= 256u) && (S <= 64u) &&
                     ((group_start + (ulong)lsz) < records) &&
                     ((group_start / 4096UL) == ((group_start + (ulong)lsz - 1UL) / 4096UL));

    if (fast_tile) {
        __local uchar tile[256 * 64];
        ulong bi = group_start / 4096UL;
        ulong r_in_block = gid - bi * 4096UL;
        ulong r_start = 1UL + bi * 4096UL;
        ulong rem = records - r_start;
        ulong r_count = (rem < 4096UL) ? rem : 4096UL;

        __global const uchar* block_in = p_in + (ulong)S + r_start * (ulong)S;
        uint row_off = lid * S;
        for (uint col = 0u; col < S; ++col) {
            tile[row_off + col] = block_in[(ulong)col * r_count + r_in_block];
        }
        barrier(CLK_LOCAL_MEM_FENCE);

        ulong total_out = (ulong)lsz * (ulong)S;
        __global uchar* dst_base = out + (ulong)S + (1UL + group_start) * (ulong)S;
        for (ulong idx = (ulong)lid; idx < total_out; idx += (ulong)lsz) {
            dst_base[idx] = tile[idx];
        }
        return;
    }

    if (gid + 1UL >= records) return;
    ulong bi = gid / 4096UL;
    ulong r_in_block = gid - bi * 4096UL;
    ulong r_start = 1UL + bi * 4096UL;
    ulong rem = records - r_start;
    ulong r_count = (rem < 4096UL) ? rem : 4096UL;

    __global const uchar* block_in = p_in + (ulong)S + r_start * (ulong)S;
    __global uchar* block_out = out + (ulong)S + r_start * (ulong)S;
    for (uint col = 0u; col < S; ++col) {
        block_out[r_in_block * (ulong)S + (ulong)col] = block_in[(ulong)col * r_count + r_in_block];
    }
}

__kernel void k_rgba_delta_enc(
    __global const uchar* data,
    __global uchar* planes,
    ulong pixels,
    uint ch,
    uint use_subgreen)
{
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong group_start = (ulong)get_group_id(0) * (ulong)lsz;
    ulong i = group_start + (ulong)lid;
    if (lsz <= 256u && (ch == 3u || ch == 4u) && (group_start + (ulong)lsz) <= pixels) {
        __local uchar tile[(256u + 1u) * 4u];
        ulong has_prev = (group_start > 0UL) ? 1UL : 0UL;
        ulong load_start = (group_start - has_prev) * (ulong)ch;
        uint total_bytes = (uint)(((ulong)lsz + has_prev) * (ulong)ch);
        for (uint t = lid; t < total_bytes; t += lsz) {
            tile[t] = data[load_start + (ulong)t];
        }
        barrier(CLK_LOCAL_MEM_FENCE);
        uint cur_off = (lid + (uint)has_prev) * ch;
        int has_prv_px = (i > 0UL) ? 1 : 0;
        uint prv_off = has_prv_px ? (cur_off - ch) : 0u;
        uchar g_cur = tile[cur_off + 1u];
        uchar g_prv = has_prv_px ? tile[prv_off + 1u] : (uchar)0;
        for (uint c = 0u; c < ch; ++c) {
            uchar cur_v = tile[cur_off + c];
            uchar prv_v = has_prv_px ? tile[prv_off + c] : (uchar)0;
            if (use_subgreen != 0u && (c == 0u || c == 2u)) {
                cur_v = (uchar)(cur_v - g_cur);
                prv_v = has_prv_px ? (uchar)(prv_v - g_prv) : (uchar)0;
            }
            planes[(ulong)c * pixels + i] = (uchar)(cur_v - prv_v);
        }
        return;
    }
    if (i >= pixels) return;
    ulong base = i * (ulong)ch;
    uchar g_cur = data[base + 1UL];
    uchar g_prv = (i == 0UL) ? (uchar)0 : data[base - (ulong)ch + 1UL];
    for (uint c = 0u; c < ch; ++c) {
        uchar cur_v = data[base + (ulong)c];
        uchar prv_v = (i == 0UL) ? (uchar)0 : data[base - (ulong)ch + (ulong)c];
        if (use_subgreen != 0u && (c == 0u || c == 2u)) {
            cur_v = (uchar)(cur_v - g_cur);
            prv_v = (i == 0UL) ? (uchar)0 : (uchar)(prv_v - g_prv);
        }
        planes[(ulong)c * pixels + i] = (uchar)(cur_v - prv_v);
    }
}

// Pass 1: per-block modular uint8 sum for each channel plane (coalesced reads).
__kernel void k_rgba_delta_dec_sum(
    __global const uchar* planes,
    __global uchar* block_sums,
    ulong pixels,
    uint ch,
    uint num_blocks,
    uint block_pixels)
{
    uint wg = (uint)get_group_id(0);
    uint c = wg / num_blocks;
    uint b = wg - c * num_blocks;
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    if (c >= ch) return;

    ulong start = (ulong)b * (ulong)block_pixels;
    ulong end = start + (ulong)block_pixels;
    if (end > pixels) end = pixels;

    __global const uchar* p = planes + (ulong)c * pixels;
    uchar acc = 0;
    for (ulong i = start + (ulong)lid; i < end; i += (ulong)lsz) {
        acc = (uchar)(acc + p[i]);
    }

    __local uchar l_sum[256];
    l_sum[lid] = acc;
    barrier(CLK_LOCAL_MEM_FENCE);

    for (uint stride = 1u; stride < lsz; stride <<= 1u) {
        uint idx = (lid + 1u) * (stride * 2u) - 1u;
        if (idx < lsz) {
            l_sum[idx] = (uchar)(l_sum[idx] + l_sum[idx - stride]);
        }
        barrier(CLK_LOCAL_MEM_FENCE);
    }
    if (lid == 0u) {
        block_sums[(ulong)c * (ulong)num_blocks + (ulong)b] = l_sum[lsz - 1u];
    }
}

// Pass 2: block prefix scan + interleave + optional inverse SubGreen (fused, single write of out).
__kernel void k_rgba_delta_dec_apply(
    __global const uchar* planes,
    __global const uchar* block_offsets,
    __global uchar* out,
    ulong pixels,
    uint ch,
    uint use_subgreen,
    uint num_blocks,
    uint block_pixels)
{
    uint b = (uint)get_group_id(0);
    if (b >= num_blocks) return;
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    if (lsz > 256u) return;

    ulong start = (ulong)b * (ulong)block_pixels;
    uint count = (pixels > start) ? (uint)((pixels - start < (ulong)block_pixels) ? (pixels - start) : (ulong)block_pixels) : 0u;
    uint base_k = lid * 16u;

    __local uchar l_in[256 * 16];
    __local uchar l_scan[256];

    uchar g_vals[16];
    // Process green (c==1) first so SubGreen inverse can fuse directly in registers.
    uint order[4] = { 1u, 0u, 2u, 3u };
    for (uint oi = 0u; oi < ch; ++oi) {
        uint c = order[oi];
        __global const uchar* p = planes + (ulong)c * pixels + start;
        for (uint idx = lid; idx < count; idx += lsz) {
            l_in[idx] = p[idx];
        }
        barrier(CLK_LOCAL_MEM_FENCE);

        uchar t_sum = 0;
        uchar vals[16];
        for (uint k = 0u; k < 16u; ++k) {
            uint idx = base_k + k;
            uchar v = (idx < count) ? l_in[idx] : (uchar)0;
            t_sum = (uchar)(t_sum + v);
            vals[k] = t_sum;
        }
        l_scan[lid] = t_sum;
        barrier(CLK_LOCAL_MEM_FENCE);

        for (uint off = 1u; off < lsz; off <<= 1u) {
            uchar add_v = (lid >= off) ? l_scan[lid - off] : (uchar)0;
            barrier(CLK_LOCAL_MEM_FENCE);
            l_scan[lid] = (uchar)(l_scan[lid] + add_v);
            barrier(CLK_LOCAL_MEM_FENCE);
        }

        uchar excl = (lid > 0u) ? l_scan[lid - 1u] : (uchar)0;
        uchar prefix = (uchar)(block_offsets[(ulong)c * (ulong)num_blocks + (ulong)b] + excl);
        barrier(CLK_LOCAL_MEM_FENCE);

        for (uint k = 0u; k < 16u; ++k) {
            uint idx = base_k + k;
            if (idx < count) {
                uchar dec = (uchar)(vals[k] + prefix);
                if (c == 1u) {
                    g_vals[k] = dec;
                } else if (use_subgreen != 0u && (c == 0u || c == 2u)) {
                    dec = (uchar)(dec + g_vals[k]);
                }
                out[(start + (ulong)idx) * (ulong)ch + (ulong)c] = dec;
            }
        }
    }
}

// PCM16 planar delta encode: src interleaved LE int16 -> planes [lo: n_samples][hi: n_samples].
__kernel void k_pcm16_delta_enc(
    __global const uchar* src,
    __global uchar* planes,
    ulong n_samples,
    uint ch)
{
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong group_start = (ulong)get_group_id(0) * (ulong)lsz;
    if (lsz <= 256u && (ch == 1u || ch == 2u) && (group_start + (ulong)lsz) <= n_samples) {
        __local uchar tile[(256u + 2u) * 2u];
        uint has_prev = (group_start >= (ulong)ch) ? ch : (uint)group_start;
        uint total_bytes = (has_prev + lsz) * 2u;
        ulong base_byte = (group_start - (ulong)has_prev) * 2UL;
        for (uint k = lid; k < total_bytes; k += lsz) {
            tile[k] = src[base_byte + (ulong)k];
        }
        barrier(CLK_LOCAL_MEM_FENCE);
        uint cur_off = (has_prev + lid) * 2u;
        ushort cur_s = (ushort)tile[cur_off] | ((ushort)tile[cur_off + 1u] << 8);
        ushort prv_s = 0;
        if (group_start + (ulong)lid >= (ulong)ch) {
            uint prv_off = (has_prev + lid - ch) * 2u;
            prv_s = (ushort)tile[prv_off] | ((ushort)tile[prv_off + 1u] << 8);
        }
        ushort d = (ushort)(cur_s - prv_s);
        ulong i = group_start + (ulong)lid;
        planes[i] = (uchar)(d & 0xFFu);
        planes[n_samples + i] = (uchar)((d >> 8) & 0xFFu);
        return;
    }
    ulong i = (ulong)get_global_id(0);
    if (i >= n_samples) return;
    ulong s_off = i * 2UL;
    ushort cur_s = (ushort)src[s_off] | ((ushort)src[s_off + 1UL] << 8);
    ushort prv_s = 0;
    if (i >= (ulong)ch) {
        ulong p_off = (i - (ulong)ch) * 2UL;
        prv_s = (ushort)src[p_off] | ((ushort)src[p_off + 1UL] << 8);
    }
    ushort d = (ushort)(cur_s - prv_s);
    planes[i] = (uchar)(d & 0xFFu);
    planes[n_samples + i] = (uchar)((d >> 8) & 0xFFu);
}

// Pass 1: per-block modular uint16 sum per channel.
__kernel void k_pcm16_delta_dec_sum(
    __global const uchar* planes,
    __global ushort* block_sums,
    ulong n_frames,
    ulong n_samples,
    uint ch,
    uint num_blocks,
    uint block_frames)
{
    uint wg = (uint)get_group_id(0);
    uint c = wg / num_blocks;
    uint b = wg - c * num_blocks;
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    if (c >= ch) return;

    ulong start = (ulong)b * (ulong)block_frames;
    ulong end = start + (ulong)block_frames;
    if (end > n_frames) end = n_frames;

    __global const uchar* lo = planes;
    __global const uchar* hi = planes + n_samples;
    ushort acc = 0;
    for (ulong f = start + (ulong)lid; f < end; f += (ulong)lsz) {
        ulong idx = f * (ulong)ch + (ulong)c;
        ushort d = (ushort)lo[idx] | ((ushort)hi[idx] << 8);
        acc = (ushort)(acc + d);
    }

    __local ushort l_sum[256];
    l_sum[lid] = acc;
    barrier(CLK_LOCAL_MEM_FENCE);

    for (uint stride = 1u; stride < lsz; stride <<= 1u) {
        uint idx = (lid + 1u) * (stride * 2u) - 1u;
        if (idx < lsz) {
            l_sum[idx] = (ushort)(l_sum[idx] + l_sum[idx - stride]);
        }
        barrier(CLK_LOCAL_MEM_FENCE);
    }
    if (lid == 0u) {
        block_sums[(ulong)c * (ulong)num_blocks + (ulong)b] = l_sum[lsz - 1u];
    }
}

// Pass 2: block prefix scan + write interleaved LE int16 samples.
__kernel void k_pcm16_delta_dec_apply(
    __global const uchar* planes,
    __global const ushort* block_offsets,
    __global uchar* dst,
    ulong n_frames,
    ulong n_samples,
    uint ch,
    uint num_blocks,
    uint block_frames)
{
    uint wg = (uint)get_group_id(0);
    uint c = wg / num_blocks;
    uint b = wg - c * num_blocks;
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    if (c >= ch || lsz > 256u) return;

    ulong start = (ulong)b * (ulong)block_frames;
    uint count = (n_frames > start) ? (uint)((n_frames - start < (ulong)block_frames) ? (n_frames - start) : (ulong)block_frames) : 0u;
    uint base_k = lid * 8u;

    __local ushort l_in[256 * 8];
    __local ushort l_scan[256];

    __global const uchar* lo = planes;
    __global const uchar* hi = planes + n_samples;
    for (uint idx = lid; idx < count; idx += lsz) {
        ulong s_idx = (start + (ulong)idx) * (ulong)ch + (ulong)c;
        l_in[idx] = (ushort)lo[s_idx] | ((ushort)hi[s_idx] << 8);
    }
    barrier(CLK_LOCAL_MEM_FENCE);

    ushort t_sum = 0;
    ushort vals[8];
    for (uint k = 0u; k < 8u; ++k) {
        uint idx = base_k + k;
        ushort v = (idx < count) ? l_in[idx] : (ushort)0;
        t_sum = (ushort)(t_sum + v);
        vals[k] = t_sum;
    }
    l_scan[lid] = t_sum;
    barrier(CLK_LOCAL_MEM_FENCE);

    for (uint off = 1u; off < lsz; off <<= 1u) {
        ushort add_v = (lid >= off) ? l_scan[lid - off] : (ushort)0;
        barrier(CLK_LOCAL_MEM_FENCE);
        l_scan[lid] = (ushort)(l_scan[lid] + add_v);
        barrier(CLK_LOCAL_MEM_FENCE);
    }

    ushort excl = (lid > 0u) ? l_scan[lid - 1u] : (ushort)0;
    ushort prefix = (ushort)(block_offsets[(ulong)c * (ulong)num_blocks + (ulong)b] + excl);

    for (uint k = 0u; k < 8u; ++k) {
        uint idx = base_k + k;
        if (idx < count) {
            ushort dec = (ushort)(vals[k] + prefix);
            ulong d_off = ((start + (ulong)idx) * (ulong)ch + (ulong)c) * 2UL;
            dst[d_off] = (uchar)(dec & 0xFFu);
            dst[d_off + 1UL] = (uchar)((dec >> 8) & 0xFFu);
        }
    }
}

__kernel void k_float_bp_enc(
    __global const uchar* pay,
    __global uchar* planes,
    ulong n_elems,
    uint elem_sz,
    uint xor_mode)
{
    ulong i = (ulong)get_global_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong group_start = i - (ulong)lid;

    bool fast_tile = (lsz <= 256u) && (elem_sz == 4u || elem_sz == 8u) &&
                     ((group_start + (ulong)lsz) <= n_elems);
    if (fast_tile) {
        __local uchar tile[(256 + 1) * 8];
        ulong prev_off = (group_start > 0UL) ? (ulong)elem_sz : 0UL;
        __global const uchar* in_base = pay + group_start * (ulong)elem_sz - prev_off;
        ulong total_in = (ulong)lsz * (ulong)elem_sz + prev_off;
        for (ulong idx = (ulong)lid; idx < total_in; idx += (ulong)lsz) {
            tile[idx] = in_base[idx];
        }
        barrier(CLK_LOCAL_MEM_FENCE);

        __local const uchar* cur_l = tile + prev_off + (ulong)lid * (ulong)elem_sz;
        for (uint b = 0u; b < elem_sz; ++b) {
            uchar cur_b = cur_l[b];
            if (xor_mode != 0u && i > 0UL) {
                cur_b ^= cur_l[(int)b - (int)elem_sz];
            }
            planes[(ulong)b * n_elems + i] = cur_b;
        }
        return;
    }

    if (i >= n_elems) return;
    ulong base = i * (ulong)elem_sz;
    for (uint b = 0u; b < elem_sz; ++b) {
        uchar cur_b = pay[base + (ulong)b];
        if (xor_mode != 0u && i > 0UL) {
            cur_b ^= pay[base - (ulong)elem_sz + (ulong)b];
        }
        planes[(ulong)b * n_elems + i] = cur_b;
    }
}

__kernel void k_float_bp_dec(
    __global const uchar* planes,
    __global uchar* dst,
    ulong n_elems,
    uint elem_sz)
{
    ulong i = (ulong)get_global_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong group_start = i - (ulong)lid;

    bool fast_tile = (lsz <= 256u) && (elem_sz == 4u || elem_sz == 8u) &&
                     ((group_start + (ulong)lsz) <= n_elems);
    if (fast_tile) {
        __local uchar tile[256 * 8];
        uint row_off = lid * elem_sz;
        for (uint b = 0u; b < elem_sz; ++b) {
            tile[row_off + b] = planes[(ulong)b * n_elems + i];
        }
        barrier(CLK_LOCAL_MEM_FENCE);

        ulong total_out = (ulong)lsz * (ulong)elem_sz;
        __global uchar* dst_base = dst + group_start * (ulong)elem_sz;
        for (ulong idx = (ulong)lid; idx < total_out; idx += (ulong)lsz) {
            dst_base[idx] = tile[idx];
        }
        return;
    }

    if (i >= n_elems) return;
    ulong base = i * (ulong)elem_sz;
    for (uint b = 0u; b < elem_sz; ++b) {
        dst[base + (ulong)b] = planes[(ulong)b * n_elems + i];
    }
}

__kernel void k_dds_bcn_enc(
    __global const uchar* src,
    __global uchar* dst,
    ulong n_blocks,
    uint mode)
{
    ulong b = (ulong)get_global_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong group_start = b - (ulong)lid;

    bool fast_tile7 = (mode == 7u) && (lsz <= 256u) && ((group_start + (ulong)lsz) <= n_blocks);
    if (fast_tile7) {
        __local uchar tile[256 * 16];
        ulong total_bytes = (ulong)lsz * 16UL;
        __global const uchar* src_base = src + group_start * 16UL;
        for (ulong idx = (ulong)lid; idx < total_bytes; idx += (ulong)lsz) {
            tile[idx] = src_base[idx];
        }
        barrier(CLK_LOCAL_MEM_FENCE);

        uint row_off = lid * 16u;
        for (uint p = 0u; p < 16u; ++p) {
            dst[(ulong)p * n_blocks + b] = tile[row_off + p];
        }
        return;
    }

    if (b >= n_blocks) return;
    if (mode == 1u) {
        ulong s = b * 8UL;
        for (uint k = 0u; k < 4u; ++k) dst[b * 4UL + k] = src[s + k];
        for (uint k = 0u; k < 4u; ++k) dst[n_blocks * 4UL + b * 4UL + k] = src[s + 4UL + k];
    } else if (mode == 3u) {
        ulong s = b * 16UL;
        for (uint k = 0u; k < 2u; ++k) dst[b * 2UL + k] = src[s + k];
        for (uint k = 0u; k < 6u; ++k) dst[n_blocks * 2UL + b * 6UL + k] = src[s + 2UL + k];
        for (uint k = 0u; k < 4u; ++k) dst[n_blocks * 8UL + b * 4UL + k] = src[s + 8UL + k];
        for (uint k = 0u; k < 4u; ++k) dst[n_blocks * 12UL + b * 4UL + k] = src[s + 12UL + k];
    } else {
        ulong s = b * 16UL;
        for (uint p = 0u; p < 16u; ++p) dst[(ulong)p * n_blocks + b] = src[s + p];
    }
}

__kernel void k_dds_bcn_dec(
    __global const uchar* src,
    __global uchar* dst,
    ulong n_blocks,
    uint mode)
{
    ulong b = (ulong)get_global_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong group_start = b - (ulong)lid;

    bool fast_tile7 = (mode == 7u) && (lsz <= 256u) && ((group_start + (ulong)lsz) <= n_blocks);
    if (fast_tile7) {
        __local uchar tile[256 * 16];
        uint row_off = lid * 16u;
        for (uint p = 0u; p < 16u; ++p) {
            tile[row_off + p] = src[(ulong)p * n_blocks + b];
        }
        barrier(CLK_LOCAL_MEM_FENCE);

        ulong total_bytes = (ulong)lsz * 16UL;
        __global uchar* dst_base = dst + group_start * 16UL;
        for (ulong idx = (ulong)lid; idx < total_bytes; idx += (ulong)lsz) {
            dst_base[idx] = tile[idx];
        }
        return;
    }

    if (b >= n_blocks) return;
    if (mode == 1u) {
        ulong d = b * 8UL;
        for (uint k = 0u; k < 4u; ++k) dst[d + k] = src[b * 4UL + k];
        for (uint k = 0u; k < 4u; ++k) dst[d + 4UL + k] = src[n_blocks * 4UL + b * 4UL + k];
    } else if (mode == 3u) {
        ulong d = b * 16UL;
        for (uint k = 0u; k < 2u; ++k) dst[d + k] = src[b * 2UL + k];
        for (uint k = 0u; k < 6u; ++k) dst[d + 2UL + k] = src[n_blocks * 2UL + b * 6UL + k];
        for (uint k = 0u; k < 4u; ++k) dst[d + 8UL + k] = src[n_blocks * 8UL + b * 4UL + k];
        for (uint k = 0u; k < 4u; ++k) dst[d + 12UL + k] = src[n_blocks * 12UL + b * 4UL + k];
    } else {
        ulong d = b * 16UL;
        for (uint p = 0u; p < 16u; ++p) dst[d + p] = src[(ulong)p * n_blocks + b];
    }
}

__kernel void k_stl_enc(
    __global const uchar* tris,
    __global uchar* planes,
    ulong tc)
{
    ulong t = (ulong)get_global_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong group_start = t - (ulong)lid;
    if (lsz <= 256u && (group_start + (ulong)lsz) <= tc) {
        __local uchar tile[256 * 50];
        ulong total_bytes = (ulong)lsz * 50UL;
        __global const uchar* src_base = tris + group_start * 50UL;
        for (ulong idx = (ulong)lid; idx < total_bytes; idx += (ulong)lsz) {
            tile[idx] = src_base[idx];
        }
        barrier(CLK_LOCAL_MEM_FENCE);
        uint row_off = lid * 50u;
        for (uint p = 0u; p < 48u; ++p) planes[(ulong)p * tc + t] = tile[row_off + p];
        ulong a = tc * 48UL + t * 2UL;
        planes[a] = tile[row_off + 48u];
        planes[a + 1UL] = tile[row_off + 49u];
        return;
    }
    if (t >= tc) return;
    ulong s = t * 50UL;
    for (uint p = 0u; p < 48u; ++p) planes[(ulong)p * tc + t] = tris[s + p];
    ulong a = tc * 48UL + t * 2UL;
    planes[a] = tris[s + 48UL];
    planes[a + 1UL] = tris[s + 49UL];
}

__kernel void k_stl_dec(
    __global const uchar* planes,
    __global uchar* tris,
    ulong tc)
{
    ulong t = (ulong)get_global_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong group_start = t - (ulong)lid;
    if (lsz <= 256u && (group_start + (ulong)lsz) <= tc) {
        __local uchar tile[256 * 50];
        uint row_off = lid * 50u;
        for (uint p = 0u; p < 48u; ++p) tile[row_off + p] = planes[(ulong)p * tc + t];
        ulong a = tc * 48UL + t * 2UL;
        tile[row_off + 48u] = planes[a];
        tile[row_off + 49u] = planes[a + 1UL];
        barrier(CLK_LOCAL_MEM_FENCE);
        ulong total_bytes = (ulong)lsz * 50UL;
        __global uchar* dst_base = tris + group_start * 50UL;
        for (ulong idx = (ulong)lid; idx < total_bytes; idx += (ulong)lsz) {
            dst_base[idx] = tile[idx];
        }
        return;
    }
    if (t >= tc) return;
    ulong d = t * 50UL;
    for (uint p = 0u; p < 48u; ++p) tris[d + p] = planes[(ulong)p * tc + t];
    ulong a = tc * 48UL + t * 2UL;
    tris[d + 48UL] = planes[a];
    tris[d + 49UL] = planes[a + 1UL];
}

// Single-workgroup-per-channel exclusive prefix scan mod 256 (handles arbitrary num_blocks on GPU).
__kernel void k_scan_u8_blocks(
    __global uchar* block_sums,
    uint ch,
    uint num_blocks)
{
    uint c = (uint)get_group_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    if (c >= ch || lsz > 256u) return;

    __global uchar* row = block_sums + (ulong)c * (ulong)num_blocks;
    __local uchar l_scan[256];
    __local uchar l_carry;
    if (lid == 0u) l_carry = (uchar)0;
    barrier(CLK_LOCAL_MEM_FENCE);

    for (uint base = 0u; base < num_blocks; base += lsz) {
        uint idx = base + lid;
        l_scan[lid] = (idx < num_blocks) ? row[idx] : (uchar)0;
        barrier(CLK_LOCAL_MEM_FENCE);

        for (uint off = 1u; off < lsz; off <<= 1u) {
            uchar add_v = (lid >= off) ? l_scan[lid - off] : (uchar)0;
            barrier(CLK_LOCAL_MEM_FENCE);
            l_scan[lid] = (uchar)(l_scan[lid] + add_v);
            barrier(CLK_LOCAL_MEM_FENCE);
        }

        uchar carry = l_carry;
        uchar excl = (lid > 0u) ? l_scan[lid - 1u] : (uchar)0;
        if (idx < num_blocks) {
            row[idx] = (uchar)(carry + excl);
        }
        barrier(CLK_LOCAL_MEM_FENCE);
        if (lid == lsz - 1u) {
            l_carry = (uchar)(carry + l_scan[lid]);
        }
        barrier(CLK_LOCAL_MEM_FENCE);
    }
}

// Single-workgroup-per-channel exclusive prefix scan mod 65536 (handles arbitrary num_blocks on GPU).
__kernel void k_scan_u16_blocks(
    __global ushort* block_sums,
    uint ch,
    uint num_blocks)
{
    uint c = (uint)get_group_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    if (c >= ch || lsz > 256u) return;

    __global ushort* row = block_sums + (ulong)c * (ulong)num_blocks;
    __local ushort l_scan[256];
    __local ushort l_carry;
    if (lid == 0u) l_carry = (ushort)0;
    barrier(CLK_LOCAL_MEM_FENCE);

    for (uint base = 0u; base < num_blocks; base += lsz) {
        uint idx = base + lid;
        l_scan[lid] = (idx < num_blocks) ? row[idx] : (ushort)0;
        barrier(CLK_LOCAL_MEM_FENCE);

        for (uint off = 1u; off < lsz; off <<= 1u) {
            ushort add_v = (lid >= off) ? l_scan[lid - off] : (ushort)0;
            barrier(CLK_LOCAL_MEM_FENCE);
            l_scan[lid] = (ushort)(l_scan[lid] + add_v);
            barrier(CLK_LOCAL_MEM_FENCE);
        }

        ushort carry = l_carry;
        ushort excl = (lid > 0u) ? l_scan[lid - 1u] : (ushort)0;
        if (idx < num_blocks) {
            row[idx] = (ushort)(carry + excl);
        }
        barrier(CLK_LOCAL_MEM_FENCE);
        if (lid == lsz - 1u) {
            l_carry = (ushort)(carry + l_scan[lid]);
        }
        barrier(CLK_LOCAL_MEM_FENCE);
    }
}

// Bit-exact parallel ARM64 BCJ (matches z7_BranchConv_ARM64_Enc in LZMA Bra.c)
__kernel void k_arm64_bcj_enc(
    __global uchar* data,
    ulong n_instr,
    uint ip)
{
    ulong i = (ulong)get_global_id(0);
    if (i >= n_instr) return;
    ulong pos = i * 4UL;
    uint v = (uint)data[pos]
           | ((uint)data[pos + 1UL] << 8)
           | ((uint)data[pos + 2UL] << 16)
           | ((uint)data[pos + 3UL] << 24);
    uint cur_pc = ip + (uint)pos;

    if (((v - 0x94000000u) & 0xfc000000u) == 0u) {
        v += (cur_pc >> 2);
        v &= 0x03ffffffu;
        v |= 0x94000000u;
        data[pos]       = (uchar)(v & 0xFFu);
        data[pos + 1UL] = (uchar)((v >> 8) & 0xFFu);
        data[pos + 2UL] = (uchar)((v >> 16) & 0xFFu);
        data[pos + 3UL] = (uchar)((v >> 24) & 0xFFu);
        return;
    }

    uint w = v - 0x90000000u;
    if ((w & 0x9f000000u) == 0u) {
        const uint flag = 1u << 20;
        const uint mask = (1u << 24) - (flag << 1);
        w += flag;
        if ((w & mask) == 0u) {
            uint z = (w & 0xffffffe0u) | (w >> 26);
            uint c = (cur_pc >> 9) & ~(uint)7u;
            z += c;
            w &= 0x1fu;
            w |= 0x90000000u;
            w |= z << 26;
            w |= 0x00ffffe0u & ((z & ((flag << 1) - 1u)) - flag);
            data[pos]       = (uchar)(w & 0xFFu);
            data[pos + 1UL] = (uchar)((w >> 8) & 0xFFu);
            data[pos + 2UL] = (uchar)((w >> 16) & 0xFFu);
            data[pos + 3UL] = (uchar)((w >> 24) & 0xFFu);
        }
    }
}

// Bit-exact parallel ARM64 BCJ decode (matches z7_BranchConv_ARM64_Dec in LZMA Bra.c)
__kernel void k_arm64_bcj_dec(
    __global uchar* data,
    ulong n_instr,
    uint ip)
{
    ulong i = (ulong)get_global_id(0);
    if (i >= n_instr) return;
    ulong pos = i * 4UL;
    uint v = (uint)data[pos]
           | ((uint)data[pos + 1UL] << 8)
           | ((uint)data[pos + 2UL] << 16)
           | ((uint)data[pos + 3UL] << 24);
    uint cur_pc = ip + (uint)pos;

    if (((v - 0x94000000u) & 0xfc000000u) == 0u) {
        v -= (cur_pc >> 2);
        v &= 0x03ffffffu;
        v |= 0x94000000u;
        data[pos]       = (uchar)(v & 0xFFu);
        data[pos + 1UL] = (uchar)((v >> 8) & 0xFFu);
        data[pos + 2UL] = (uchar)((v >> 16) & 0xFFu);
        data[pos + 3UL] = (uchar)((v >> 24) & 0xFFu);
        return;
    }

    uint w = v - 0x90000000u;
    if ((w & 0x9f000000u) == 0u) {
        const uint flag = 1u << 20;
        const uint mask = (1u << 24) - (flag << 1);
        w += flag;
        if ((w & mask) == 0u) {
            uint z = (w & 0xffffffe0u) | (w >> 26);
            uint c = (cur_pc >> 9) & ~(uint)7u;
            z -= c;
            w &= 0x1fu;
            w |= 0x90000000u;
            w |= z << 26;
            w |= 0x00ffffe0u & ((z & ((flag << 1) - 1u)) - flag);
            data[pos]       = (uchar)(w & 0xFFu);
            data[pos + 1UL] = (uchar)((w >> 8) & 0xFFu);
            data[pos + 2UL] = (uchar)((w >> 16) & 0xFFu);
            data[pos + 3UL] = (uchar)((w >> 24) & 0xFFu);
        }
    }
}

// Bit-exact parallel SPARC BCJ (matches z7_BranchConv_SPARC_Enc in LZMA Bra.c)
__kernel void k_sparc_bcj_enc(
    __global uchar* data,
    ulong n_instr,
    uint ip)
{
    ulong i = (ulong)get_global_id(0);
    if (i >= n_instr) return;
    ulong pos = i * 4UL;
    uint v = ((uint)data[pos] << 24)
           | ((uint)data[pos + 1UL] << 16)
           | ((uint)data[pos + 2UL] << 8)
           | (uint)data[pos + 3UL];
    const uint flag = 1u << 22;
    v += (5u << 29);
    v ^= (7u << 29);
    v += flag;
    if ((v & (0u - (flag << 1))) == 0u) {
        uint cur_pc = ip + (uint)pos;
        v <<= 2;
        v += cur_pc;
        v &= (flag << 3) - 1u;
        v -= (flag << 2);
        v >>= 2;
        v |= (1u << 30);
        data[pos]       = (uchar)((v >> 24) & 0xFFu);
        data[pos + 1UL] = (uchar)((v >> 16) & 0xFFu);
        data[pos + 2UL] = (uchar)((v >> 8) & 0xFFu);
        data[pos + 3UL] = (uchar)(v & 0xFFu);
    }
}

// Bit-exact parallel SPARC BCJ decode (matches z7_BranchConv_SPARC_Dec in LZMA Bra.c)
__kernel void k_sparc_bcj_dec(
    __global uchar* data,
    ulong n_instr,
    uint ip)
{
    ulong i = (ulong)get_global_id(0);
    if (i >= n_instr) return;
    ulong pos = i * 4UL;
    uint v = ((uint)data[pos] << 24)
           | ((uint)data[pos + 1UL] << 16)
           | ((uint)data[pos + 2UL] << 8)
           | (uint)data[pos + 3UL];
    const uint flag = 1u << 22;
    v += (5u << 29);
    v ^= (7u << 29);
    v += flag;
    if ((v & (0u - (flag << 1))) == 0u) {
        uint cur_pc = ip + (uint)pos;
        v <<= 2;
        v -= cur_pc;
        v &= (flag << 3) - 1u;
        v -= (flag << 2);
        v >>= 2;
        v |= (1u << 30);
        data[pos]       = (uchar)((v >> 24) & 0xFFu);
        data[pos + 1UL] = (uchar)((v >> 16) & 0xFFu);
        data[pos + 2UL] = (uchar)((v >> 8) & 0xFFu);
        data[pos + 3UL] = (uchar)(v & 0xFFu);
    }
}

__kernel void k_gear_mask_scan(
    __global const uchar* data,
    ulong len,
    __constant const ulong* gear,
    ulong mask,
    __global uint* out_words,
    ulong num_words)
{
    __local uchar tile[256 * 32 + 64];
    ulong gid = (ulong)get_global_id(0);
    uint lid = (uint)get_local_id(0);
    uint lsz = (uint)get_local_size(0);
    ulong grp_start = ((gid - (ulong)lid) << 5);
    ulong grp_end = grp_start + ((ulong)lsz << 5);
    if (grp_end > len) grp_end = len;
    ulong base_off = (grp_start >= 64ul) ? (grp_start - 64ul) : 0ul;
    uint tile_len = (grp_end > base_off) ? (uint)(grp_end - base_off) : 0u;
    for (uint t = lid; t < tile_len; t += lsz) {
        tile[t] = data[base_off + (ulong)t];
    }
    barrier(CLK_LOCAL_MEM_FENCE);
    if (gid >= num_words) return;
    ulong start = gid << 5;
    ulong w0 = (start >= 64ul) ? (start - 64ul) : 0ul;
    ulong h = 0ul;
    uint t0 = (uint)(w0 - base_off);
    uint t_start = (uint)(start - base_off);
    for (uint p = t0; p < t_start; ++p) {
        h = (h << 1) + gear[(uint)tile[p]];
    }
    ulong end = start + 32ul;
    if (end > len) end = len;
    uint word = 0u;
    uint n = (uint)(end - start);
    for (uint k = 0u; k < n; ++k) {
        h = (h << 1) + gear[(uint)tile[t_start + k]];
        if ((h & mask) == 0ul) {
            word |= (1u << k);
        }
    }
    out_words[gid] = word;
}

__kernel void k_lrm_tile_hits(
    __global const uchar* data,
    ulong len,
    __constant const ulong* gear,
    ulong sample_mask,
    ulong ht_mask,
    __global ulong* out_hits,
    __global uchar* out_counts,
    ulong num_tiles)
{
    ulong tid = (ulong)get_global_id(0);
    if (tid >= num_tiles) return;
    ulong s = tid << 8;
    ulong end = s + 256ul;
    if (end > len) end = len;
    ulong limit = (len >= 32ul) ? (len - 32ul + 1ul) : 0ul;
    if (s >= limit) { out_counts[tid] = (uchar)0; return; }
    ulong w0 = (s >= 64ul) ? (s - 64ul) : 0ul;
    ulong h = 0ul;
    for (ulong p = w0; p < s; ++p) {
        h = (h << 1) + gear[(uint)data[p]];
    }
    ulong scan_end = (end < limit) ? end : limit;
    uint n = (uint)(scan_end - s);
    uint cnt = 0u;
    ulong base_out = tid * 20ul;
    for (uint k = 0u; k < n; ++k) {
        ulong pos = s + (ulong)k;
        h = (h << 1) + gear[(uint)data[pos]];
        if (pos < 32ul) continue;
        if ((h & sample_mask) == 0ul) {
            if (cnt >= 20u) {
                out_counts[tid] = (uchar)255;
                return;
            }
            ulong w8 = ((ulong)data[pos])
                     | ((ulong)data[pos + 1ul] << 8)
                     | ((ulong)data[pos + 2ul] << 16)
                     | ((ulong)data[pos + 3ul] << 24)
                     | ((ulong)data[pos + 4ul] << 32)
                     | ((ulong)data[pos + 5ul] << 40)
                     | ((ulong)data[pos + 6ul] << 48)
                     | ((ulong)data[pos + 7ul] << 56);
            uint fp = (uint)((w8 * 0x9e3779b97f4a7c15ul) >> 32);
            uint slot_idx = (uint)((h >> 5) & ht_mask);
            out_hits[base_out + (ulong)cnt] = ((ulong)fp << 32) | ((ulong)slot_idx << 8) | (ulong)k;
            ++cnt;
        }
    }
    out_counts[tid] = (uchar)cnt;
}

__kernel void k_crc32_chunk(
    __global const uchar* data,
    ulong len,
    ulong block_size,
    __constant const uint* crc_tbl,
    __global uint* out_crcs,
    ulong num_blocks)
{
    ulong gid = (ulong)get_global_id(0);
    if (gid >= num_blocks) return;
    ulong start = gid * block_size;
    ulong end = start + block_size;
    if (end > len) end = len;
    uint c = 0xFFFFFFFFu;
    for (ulong i = start; i < end; ++i) {
        c = crc_tbl[(c ^ (uint)data[i]) & 0xFFu] ^ (c >> 8);
    }
    out_crcs[gid] = c ^ 0xFFFFFFFFu;
}
)CL";

class PrismGpu {
public:
    static PrismGpu& instance() {
        static PrismGpu inst;
        return inst;
    }

    const GpuInfo& info() {
        ensure_init(false);
        return info_;
    }

    bool available() {
        ensure_init(true);
        return kernels_ready_;
    }

    bool should_offload(size_t n_bytes) {
        return should_offload_kind(n_bytes, KernelKind::ComputeHeavy);
    }

    bool should_offload_kind(size_t n_bytes, KernelKind kind) {
        if (g_compute_device == ComputeDevice::Cpu) return false;
        // Strictly lazy: never touch OpenCL.dll / ICD init unless buffer is >= 4 MiB.
        constexpr size_t MIN_GPU_BYTES = (4ULL << 20);
        if (n_bytes < MIN_GPU_BYTES) return false;

        // Fast lock-free exit if already probed as unified iGPU in Auto mode.
        if (g_compute_device == ComputeDevice::Auto && probed_ && info_.unified && !force_discrete_) {
            return false;
        }

        // Probe metadata only (no context/queue/kernel build) so unified iGPUs
        // pay zero init cost and zero TDP/DDR4 contention in Auto mode.
        const GpuInfo& gi = info();
        if (!gi.available) return false;
        if (max_alloc_bytes_ > 0 && n_bytes > max_alloc_bytes_) return false;
        if (global_mem_bytes_ > 0 && n_bytes > (global_mem_bytes_ * 3ULL / 8ULL)) return false;

        if (!gi.unified || force_discrete_) {
            // Discrete GPU (or PRISM_GPU_FORCE_DISCRETE=1): build kernels & offload >= 4 MiB.
            if (!available()) return false;
            return true;
        }

        // Unified iGPU in Auto mode: stay on CPU to avoid shared TDP/DDR4 contention
        // with all-core CPU LZMA2/BSC and wasted OpenCL kernel-build overhead.
        if (g_compute_device == ComputeDevice::Auto) return false;

        // Explicit --device gpu on unified iGPU: calibrated per-kernel crossover thresholds.
        if (!available()) return false;
        if (kind == KernelKind::ComputeHeavy) {
            return n_bytes >= (16ULL << 20);
        }
        return n_bytes >= (64ULL << 20);
    }

    struct GpuFuture {
        int slot_idx = -1;
        std::unique_lock<std::mutex> slot_lock;
        cl_mem b_in = nullptr;
        cl_mem b_out = nullptr;
        bool release_io = false;
        bool zero_copy = false;
        cl_event ev_in = nullptr;
        cl_event ev_k = nullptr;
        uint8_t* out_ptr = nullptr;
        size_t out_bytes = 0;
        bool valid() const { return slot_idx >= 0; }
    };

    GpuFuture submit_stride_enc_async(const uint8_t* data, size_t len, uint8_t* out_base, size_t records,
                                      uint32_t S, uint8_t qword_mask, uint16_t dword_mask, uint64_t byte_mask) {
        GpuFuture fut;
        if (!should_offload_kind(len, KernelKind::ComputeHeavy) || S < 16 || S > 64 || records < 2) return fut;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return fut;
        GpuSlot& slot = slots_[slot_idx];
        const bool zero_copy = can_use_zero_copy(data, len, out_base, len);
        const bool chain_ev = (!zero_copy && p_clReleaseEvent_ != nullptr);
        cl_mem b_in = nullptr;
        cl_mem b_out = nullptr;
        bool release_io = false;
        cl_event ev_in = nullptr;
        if (!acquire_io_buffers(slot, data, len, out_base, len, zero_copy, b_in, b_out, release_io, chain_ev ? &ev_in : nullptr)) {
            release_event(ev_in);
            return fut;
        }
        cl_kernel k = slot.k_stride_enc;
        cl_ulong rec64 = static_cast<cl_ulong>(records);
        cl_ulong len64 = static_cast<cl_ulong>(len);
        cl_uint s32 = S;
        cl_uint qm32 = qword_mask;
        cl_uint dm32 = dword_mask;
        cl_ulong bm64 = byte_mask;
        const bool args_ok = k &&
            p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
            p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
            p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &rec64) == PRISM_CL_SUCCESS &&
            p_clSetKernelArg_(k, 3, sizeof(cl_ulong), &len64) == PRISM_CL_SUCCESS &&
            p_clSetKernelArg_(k, 4, sizeof(cl_uint), &s32) == PRISM_CL_SUCCESS &&
            p_clSetKernelArg_(k, 5, sizeof(cl_uint), &qm32) == PRISM_CL_SUCCESS &&
            p_clSetKernelArg_(k, 6, sizeof(cl_uint), &dm32) == PRISM_CL_SUCCESS &&
            p_clSetKernelArg_(k, 7, sizeof(cl_ulong), &bm64) == PRISM_CL_SUCCESS;
        cl_event ev_k = nullptr;
        if (args_ok) {
            const size_t work_items = records - 1;
            const size_t local_sz = clamped_local_sz();
            const size_t global_sz = ((work_items + local_sz - 1) / local_sz) * local_sz;
            cl_int kerr = p_clEnqueueNDRangeKernel_(slot.queue, k, 1, nullptr, &global_sz, &local_sz,
                                                    ev_in ? 1u : 0u, ev_in ? &ev_in : nullptr, chain_ev ? &ev_k : nullptr);
            if (kerr == PRISM_CL_INVALID_WORK_GROUP_SIZE) {
                release_event(ev_k);
                kerr = p_clEnqueueNDRangeKernel_(slot.queue, k, 1, nullptr, &work_items, nullptr,
                                                 ev_in ? 1u : 0u, ev_in ? &ev_in : nullptr, chain_ev ? &ev_k : nullptr);
            }
            if (kerr == PRISM_CL_SUCCESS) {
                fut.slot_idx = slot_idx;
                fut.slot_lock = std::move(lk);
                fut.b_in = b_in;
                fut.b_out = b_out;
                fut.release_io = release_io;
                fut.zero_copy = zero_copy;
                fut.ev_in = ev_in;
                fut.ev_k = ev_k;
                fut.out_ptr = out_base;
                fut.out_bytes = len;
                return fut;
            }
        }
        release_event(ev_k);
        release_event(ev_in);
        if (release_io) {
            p_clReleaseMemObject_(b_in);
            p_clReleaseMemObject_(b_out);
        }
        return fut;
    }

    bool await_job(GpuFuture& fut) {
        if (!fut.valid()) return false;
        GpuSlot& slot = slots_[fut.slot_idx];
        const bool ok = readback_output(slot, fut.b_out, fut.out_ptr, fut.out_bytes, fut.zero_copy, fut.ev_k);
        release_event(fut.ev_k);
        release_event(fut.ev_in);
        if (fut.release_io) {
            if (fut.b_in) p_clReleaseMemObject_(fut.b_in);
            if (fut.b_out) p_clReleaseMemObject_(fut.b_out);
        }
        fut = GpuFuture{};
        return ok;
    }

    bool stride_enc(const uint8_t* data, size_t len, uint8_t* out_base, size_t records,
                    uint32_t S, uint8_t qword_mask, uint16_t dword_mask, uint64_t byte_mask) {
        if (!should_offload_kind(len, KernelKind::ComputeHeavy) || S < 16 || S > 64 || records < 2) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        return run_1in_1out(slot, slot.k_stride_enc, data, len, out_base, len, records - 1, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong rec64 = static_cast<cl_ulong>(records);
            cl_ulong len64 = static_cast<cl_ulong>(len);
            cl_uint s32 = S;
            cl_uint qm32 = qword_mask;
            cl_uint dm32 = dword_mask;
            cl_ulong bm64 = byte_mask;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &rec64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 3, sizeof(cl_ulong), &len64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 4, sizeof(cl_uint), &s32) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 5, sizeof(cl_uint), &qm32) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 6, sizeof(cl_uint), &dm32) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 7, sizeof(cl_ulong), &bm64) == PRISM_CL_SUCCESS;
        });
    }

    bool stride_dec(const uint8_t* p_in, size_t len, uint8_t* out, size_t records, uint32_t S) {
        if (!should_offload_kind(len, KernelKind::ComputeHeavy) || S < 16 || S > 64 || records < 2) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        return run_1in_1out(slot, slot.k_stride_dec, p_in, len, out, len, records - 1, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong rec64 = static_cast<cl_ulong>(records);
            cl_ulong len64 = static_cast<cl_ulong>(len);
            cl_uint s32 = S;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &rec64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 3, sizeof(cl_ulong), &len64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 4, sizeof(cl_uint), &s32) == PRISM_CL_SUCCESS;
        });
    }

    bool rgba_delta_enc(const uint8_t* data, uint8_t* planes, size_t pixels, uint8_t ch, bool use_subgreen) {
        size_t n_bytes = pixels * static_cast<size_t>(ch);
        if (!should_offload_kind(n_bytes, KernelKind::ComputeHeavy) || (ch != 3 && ch != 4) || pixels == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        return run_1in_1out(slot, slot.k_rgba_delta_enc, data, n_bytes, planes, n_bytes, pixels, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong px64 = static_cast<cl_ulong>(pixels);
            cl_uint ch32 = ch;
            cl_uint sg32 = use_subgreen ? 1u : 0u;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &px64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 3, sizeof(cl_uint), &ch32) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 4, sizeof(cl_uint), &sg32) == PRISM_CL_SUCCESS;
        });
    }

    bool rgba_delta_dec(const uint8_t* planes, uint8_t* out, size_t pixels, uint8_t ch, bool use_subgreen) {
        size_t n_bytes = pixels * static_cast<size_t>(ch);
        if (!should_offload_kind(n_bytes, KernelKind::ComputeHeavy) || (ch != 3 && ch != 4) || pixels == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        if (!slot.k_rgba_delta_dec_sum || !slot.k_scan_u8_blocks || !slot.k_rgba_delta_dec_apply) return false;

        const size_t local_sz = clamped_local_sz();
        const uint32_t block_pixels = static_cast<uint32_t>(local_sz * 16ULL);
        const uint32_t num_blocks = static_cast<uint32_t>((pixels + block_pixels - 1ULL) / block_pixels);
        const size_t sums_bytes = static_cast<size_t>(ch) * static_cast<size_t>(num_blocks);
        if (num_blocks == 0 || sums_bytes == 0 || (max_alloc_bytes_ > 0 && sums_bytes > max_alloc_bytes_)) return false;

        const bool zero_copy = can_use_zero_copy(planes, n_bytes, out, n_bytes);
        cl_mem b_in = nullptr;
        cl_mem b_out = nullptr;
        bool release_io = false;
        if (!acquire_io_buffers(slot, planes, n_bytes, out, n_bytes, zero_copy, b_in, b_out, release_io)) {
            return false;
        }

        cl_int err_s = 0;
        cl_mem b_sums = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_READ_WRITE, sums_bytes, nullptr, &err_s);
        if (!b_sums || err_s != PRISM_CL_SUCCESS) {
            if (b_sums) p_clReleaseMemObject_(b_sums);
            if (release_io) {
                p_clReleaseMemObject_(b_in);
                p_clReleaseMemObject_(b_out);
            }
            return false;
        }

        bool ok = false;
        cl_ulong px64 = static_cast<cl_ulong>(pixels);
        cl_uint ch32 = ch;
        cl_uint sg32 = use_subgreen ? 1u : 0u;
        cl_uint nb32 = num_blocks;
        cl_uint bp32 = block_pixels;

        bool args1 = p_clSetKernelArg_(slot.k_rgba_delta_dec_sum, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_rgba_delta_dec_sum, 1, sizeof(cl_mem), &b_sums) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_rgba_delta_dec_sum, 2, sizeof(cl_ulong), &px64) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_rgba_delta_dec_sum, 3, sizeof(cl_uint), &ch32) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_rgba_delta_dec_sum, 4, sizeof(cl_uint), &nb32) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_rgba_delta_dec_sum, 5, sizeof(cl_uint), &bp32) == PRISM_CL_SUCCESS;

        if (args1) {
            const size_t global_sum = static_cast<size_t>(num_blocks) * static_cast<size_t>(ch) * local_sz;
            if (p_clEnqueueNDRangeKernel_(slot.queue, slot.k_rgba_delta_dec_sum, 1, nullptr, &global_sum, &local_sz, 0, nullptr, nullptr) == PRISM_CL_SUCCESS) {
                // On-GPU exclusive prefix scan mod 256 per channel (zero CPU bounce).
                bool args_scan = p_clSetKernelArg_(slot.k_scan_u8_blocks, 0, sizeof(cl_mem), &b_sums) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_scan_u8_blocks, 1, sizeof(cl_uint), &ch32) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_scan_u8_blocks, 2, sizeof(cl_uint), &nb32) == PRISM_CL_SUCCESS;
                const size_t global_scan = static_cast<size_t>(ch) * local_sz;
                if (args_scan &&
                    p_clEnqueueNDRangeKernel_(slot.queue, slot.k_scan_u8_blocks, 1, nullptr, &global_scan, &local_sz, 0, nullptr, nullptr) == PRISM_CL_SUCCESS) {
                    bool args2 = p_clSetKernelArg_(slot.k_rgba_delta_dec_apply, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_rgba_delta_dec_apply, 1, sizeof(cl_mem), &b_sums) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_rgba_delta_dec_apply, 2, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_rgba_delta_dec_apply, 3, sizeof(cl_ulong), &px64) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_rgba_delta_dec_apply, 4, sizeof(cl_uint), &ch32) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_rgba_delta_dec_apply, 5, sizeof(cl_uint), &sg32) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_rgba_delta_dec_apply, 6, sizeof(cl_uint), &nb32) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_rgba_delta_dec_apply, 7, sizeof(cl_uint), &bp32) == PRISM_CL_SUCCESS;
                    if (args2) {
                        const size_t global_apply = static_cast<size_t>(num_blocks) * local_sz;
                        if (p_clEnqueueNDRangeKernel_(slot.queue, slot.k_rgba_delta_dec_apply, 1, nullptr, &global_apply, &local_sz, 0, nullptr, nullptr) == PRISM_CL_SUCCESS) {
                            ok = readback_output(slot, b_out, out, n_bytes, zero_copy);
                        }
                    }
                }
            }
        }

        p_clReleaseMemObject_(b_sums);
        if (release_io) {
            p_clReleaseMemObject_(b_in);
            p_clReleaseMemObject_(b_out);
        }
        return ok;
    }

    bool pcm16_delta_enc(const uint8_t* src, uint8_t* planes, size_t n_samples, uint32_t ch) {
        size_t n_bytes = n_samples * 2ULL;
        if (!should_offload_kind(n_bytes, KernelKind::LinearLight) || (ch != 1 && ch != 2) || n_samples == 0 || (n_samples % ch) != 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        if (!slot.k_pcm16_delta_enc) return false;
        return run_1in_1out(slot, slot.k_pcm16_delta_enc, src, n_bytes, planes, n_bytes, n_samples, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong ns64 = static_cast<cl_ulong>(n_samples);
            cl_uint ch32 = ch;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &ns64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 3, sizeof(cl_uint), &ch32) == PRISM_CL_SUCCESS;
        });
    }

    bool pcm16_delta_dec(const uint8_t* planes, uint8_t* dst, size_t n_samples, uint32_t ch) {
        size_t n_bytes = n_samples * 2ULL;
        if (!should_offload_kind(n_bytes, KernelKind::LinearLight) || (ch != 1 && ch != 2) || n_samples == 0 || (n_samples % ch) != 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        if (!slot.k_pcm16_delta_dec_sum || !slot.k_scan_u16_blocks || !slot.k_pcm16_delta_dec_apply) return false;

        const size_t n_frames = n_samples / ch;
        const size_t local_sz = clamped_local_sz();
        const uint32_t block_frames = static_cast<uint32_t>(local_sz * 8ULL);
        const uint32_t num_blocks = static_cast<uint32_t>((n_frames + block_frames - 1ULL) / block_frames);
        const size_t sums_bytes = static_cast<size_t>(ch) * static_cast<size_t>(num_blocks) * sizeof(uint16_t);
        if (num_blocks == 0 || sums_bytes == 0 || (max_alloc_bytes_ > 0 && sums_bytes > max_alloc_bytes_)) return false;

        const bool zero_copy = can_use_zero_copy(planes, n_bytes, dst, n_bytes);
        cl_mem b_in = nullptr;
        cl_mem b_out = nullptr;
        bool release_io = false;
        if (!acquire_io_buffers(slot, planes, n_bytes, dst, n_bytes, zero_copy, b_in, b_out, release_io)) {
            return false;
        }

        cl_int err_s = 0;
        cl_mem b_sums = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_READ_WRITE, sums_bytes, nullptr, &err_s);
        if (!b_sums || err_s != PRISM_CL_SUCCESS) {
            if (b_sums) p_clReleaseMemObject_(b_sums);
            if (release_io) {
                p_clReleaseMemObject_(b_in);
                p_clReleaseMemObject_(b_out);
            }
            return false;
        }

        bool ok = false;
        cl_ulong nf64 = static_cast<cl_ulong>(n_frames);
        cl_ulong ns64 = static_cast<cl_ulong>(n_samples);
        cl_uint ch32 = ch;
        cl_uint nb32 = num_blocks;
        cl_uint bf32 = block_frames;

        bool args1 = p_clSetKernelArg_(slot.k_pcm16_delta_dec_sum, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_pcm16_delta_dec_sum, 1, sizeof(cl_mem), &b_sums) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_pcm16_delta_dec_sum, 2, sizeof(cl_ulong), &nf64) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_pcm16_delta_dec_sum, 3, sizeof(cl_ulong), &ns64) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_pcm16_delta_dec_sum, 4, sizeof(cl_uint), &ch32) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_pcm16_delta_dec_sum, 5, sizeof(cl_uint), &nb32) == PRISM_CL_SUCCESS &&
                     p_clSetKernelArg_(slot.k_pcm16_delta_dec_sum, 6, sizeof(cl_uint), &bf32) == PRISM_CL_SUCCESS;

        if (args1) {
            const size_t global_sz = static_cast<size_t>(num_blocks) * static_cast<size_t>(ch) * local_sz;
            if (p_clEnqueueNDRangeKernel_(slot.queue, slot.k_pcm16_delta_dec_sum, 1, nullptr, &global_sz, &local_sz, 0, nullptr, nullptr) == PRISM_CL_SUCCESS) {
                // On-GPU exclusive prefix scan mod 65536 per channel (zero CPU bounce).
                bool args_scan = p_clSetKernelArg_(slot.k_scan_u16_blocks, 0, sizeof(cl_mem), &b_sums) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_scan_u16_blocks, 1, sizeof(cl_uint), &ch32) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_scan_u16_blocks, 2, sizeof(cl_uint), &nb32) == PRISM_CL_SUCCESS;
                const size_t global_scan = static_cast<size_t>(ch) * local_sz;
                if (args_scan &&
                    p_clEnqueueNDRangeKernel_(slot.queue, slot.k_scan_u16_blocks, 1, nullptr, &global_scan, &local_sz, 0, nullptr, nullptr) == PRISM_CL_SUCCESS) {
                    bool args2 = p_clSetKernelArg_(slot.k_pcm16_delta_dec_apply, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_pcm16_delta_dec_apply, 1, sizeof(cl_mem), &b_sums) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_pcm16_delta_dec_apply, 2, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_pcm16_delta_dec_apply, 3, sizeof(cl_ulong), &nf64) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_pcm16_delta_dec_apply, 4, sizeof(cl_ulong), &ns64) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_pcm16_delta_dec_apply, 5, sizeof(cl_uint), &ch32) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_pcm16_delta_dec_apply, 6, sizeof(cl_uint), &nb32) == PRISM_CL_SUCCESS &&
                                 p_clSetKernelArg_(slot.k_pcm16_delta_dec_apply, 7, sizeof(cl_uint), &bf32) == PRISM_CL_SUCCESS;
                    if (args2) {
                        if (p_clEnqueueNDRangeKernel_(slot.queue, slot.k_pcm16_delta_dec_apply, 1, nullptr, &global_sz, &local_sz, 0, nullptr, nullptr) == PRISM_CL_SUCCESS) {
                            ok = readback_output(slot, b_out, dst, n_bytes, zero_copy);
                        }
                    }
                }
            }
        }

        p_clReleaseMemObject_(b_sums);
        if (release_io) {
            p_clReleaseMemObject_(b_in);
            p_clReleaseMemObject_(b_out);
        }
        return ok;
    }

    bool float_bp_enc(const uint8_t* pay, uint8_t* planes, size_t n_elems, uint8_t elem_sz, uint8_t xor_mode) {
        size_t n_bytes = n_elems * static_cast<size_t>(elem_sz);
        if (!should_offload_kind(n_bytes, KernelKind::ComputeHeavy) || (elem_sz != 4 && elem_sz != 8) || n_elems == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        return run_1in_1out(slot, slot.k_float_bp_enc, pay, n_bytes, planes, n_bytes, n_elems, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong ne64 = static_cast<cl_ulong>(n_elems);
            cl_uint es32 = elem_sz;
            cl_uint xm32 = xor_mode;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &ne64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 3, sizeof(cl_uint), &es32) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 4, sizeof(cl_uint), &xm32) == PRISM_CL_SUCCESS;
        });
    }

    bool float_bp_dec(const uint8_t* planes, uint8_t* dst, size_t n_elems, uint8_t elem_sz) {
        size_t n_bytes = n_elems * static_cast<size_t>(elem_sz);
        if (!should_offload_kind(n_bytes, KernelKind::ComputeHeavy) || (elem_sz != 4 && elem_sz != 8) || n_elems == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        return run_1in_1out(slot, slot.k_float_bp_dec, planes, n_bytes, dst, n_bytes, n_elems, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong ne64 = static_cast<cl_ulong>(n_elems);
            cl_uint es32 = elem_sz;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &ne64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 3, sizeof(cl_uint), &es32) == PRISM_CL_SUCCESS;
        });
    }

    bool dds_bcn_enc(const uint8_t* src, uint8_t* dst, size_t n_blocks, uint8_t mode) {
        size_t block_sz = (mode == 1) ? 8 : 16;
        size_t n_bytes = n_blocks * block_sz;
        if (!should_offload_kind(n_bytes, KernelKind::ComputeHeavy) || (mode != 1 && mode != 3 && mode != 7) || n_blocks == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        return run_1in_1out(slot, slot.k_dds_bcn_enc, src, n_bytes, dst, n_bytes, n_blocks, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong nb64 = static_cast<cl_ulong>(n_blocks);
            cl_uint m32 = mode;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &nb64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 3, sizeof(cl_uint), &m32) == PRISM_CL_SUCCESS;
        });
    }

    bool dds_bcn_dec(const uint8_t* src, uint8_t* dst, size_t n_blocks, uint8_t mode) {
        size_t block_sz = (mode == 1) ? 8 : 16;
        size_t n_bytes = n_blocks * block_sz;
        if (!should_offload_kind(n_bytes, KernelKind::ComputeHeavy) || (mode != 1 && mode != 3 && mode != 7) || n_blocks == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        return run_1in_1out(slot, slot.k_dds_bcn_dec, src, n_bytes, dst, n_bytes, n_blocks, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong nb64 = static_cast<cl_ulong>(n_blocks);
            cl_uint m32 = mode;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &nb64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 3, sizeof(cl_uint), &m32) == PRISM_CL_SUCCESS;
        });
    }

    bool stl_enc(const uint8_t* tris, uint8_t* planes, size_t tc) {
        size_t n_bytes = tc * 50ULL;
        if (!should_offload_kind(n_bytes, KernelKind::ComputeHeavy) || tc == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        return run_1in_1out(slot, slot.k_stl_enc, tris, n_bytes, planes, n_bytes, tc, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong tc64 = static_cast<cl_ulong>(tc);
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &tc64) == PRISM_CL_SUCCESS;
        });
    }

    bool stl_dec(const uint8_t* planes, uint8_t* tris, size_t tc) {
        size_t n_bytes = tc * 50ULL;
        if (!should_offload_kind(n_bytes, KernelKind::ComputeHeavy) || tc == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        return run_1in_1out(slot, slot.k_stl_dec, planes, n_bytes, tris, n_bytes, tc, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong tc64 = static_cast<cl_ulong>(tc);
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &tc64) == PRISM_CL_SUCCESS;
        });
    }

    bool arm64_bcj_enc(uint8_t* data, size_t len, uint32_t ip) {
        size_t n_instr = len >> 2;
        size_t aligned_bytes = n_instr * 4ULL;
        if (!should_offload_kind(aligned_bytes, KernelKind::LinearLight) || n_instr == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        if (!slot.k_arm64_bcj_enc) return false;
        return run_inplace(slot, slot.k_arm64_bcj_enc, data, aligned_bytes, n_instr, [&](cl_kernel k, cl_mem b_rw) {
            cl_ulong ni64 = static_cast<cl_ulong>(n_instr);
            cl_uint ip32 = ip;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_rw) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_ulong), &ni64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_uint), &ip32) == PRISM_CL_SUCCESS;
        });
    }

    bool arm64_bcj_dec(uint8_t* data, size_t len, uint32_t ip) {
        size_t n_instr = len >> 2;
        size_t aligned_bytes = n_instr * 4ULL;
        if (!should_offload_kind(aligned_bytes, KernelKind::LinearLight) || n_instr == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        if (!slot.k_arm64_bcj_dec) return false;
        return run_inplace(slot, slot.k_arm64_bcj_dec, data, aligned_bytes, n_instr, [&](cl_kernel k, cl_mem b_rw) {
            cl_ulong ni64 = static_cast<cl_ulong>(n_instr);
            cl_uint ip32 = ip;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_rw) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_ulong), &ni64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_uint), &ip32) == PRISM_CL_SUCCESS;
        });
    }

    bool sparc_bcj_enc(uint8_t* data, size_t len, uint32_t ip) {
        size_t n_instr = len >> 2;
        size_t aligned_bytes = n_instr * 4ULL;
        if (!should_offload_kind(aligned_bytes, KernelKind::LinearLight) || n_instr == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        if (!slot.k_sparc_bcj_enc) return false;
        return run_inplace(slot, slot.k_sparc_bcj_enc, data, aligned_bytes, n_instr, [&](cl_kernel k, cl_mem b_rw) {
            cl_ulong ni64 = static_cast<cl_ulong>(n_instr);
            cl_uint ip32 = ip;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_rw) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_ulong), &ni64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_uint), &ip32) == PRISM_CL_SUCCESS;
        });
    }

    bool sparc_bcj_dec(uint8_t* data, size_t len, uint32_t ip) {
        size_t n_instr = len >> 2;
        size_t aligned_bytes = n_instr * 4ULL;
        if (!should_offload_kind(aligned_bytes, KernelKind::LinearLight) || n_instr == 0) return false;
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        if (!slot.k_sparc_bcj_dec) return false;
        return run_inplace(slot, slot.k_sparc_bcj_dec, data, aligned_bytes, n_instr, [&](cl_kernel k, cl_mem b_rw) {
            cl_ulong ni64 = static_cast<cl_ulong>(n_instr);
            cl_uint ip32 = ip;
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_rw) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_ulong), &ni64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_uint), &ip32) == PRISM_CL_SUCCESS;
        });
    }

    bool gear_mask_scan(const uint8_t* data, size_t len, const uint64_t* gear_tbl, uint64_t mask, uint32_t* out_words) {
        if (!data || !gear_tbl || !out_words || len == 0) return false;
        if (!should_offload_kind(len, KernelKind::ComputeHeavy)) return false;
        // Stricter iGPU floor: 16 MiB on unified iGPU; discrete/eGPU keeps 4 MiB floor.
        if (info_.unified && !force_discrete_ && len < (16ULL << 20)) return false;
        const size_t num_words = (len + 31ULL) / 32ULL;
        const size_t out_bytes = num_words * sizeof(uint32_t);
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        if (!slot.k_gear_mask_scan) return false;
        if (!ensure_gear_tbl_locked(slot, gear_tbl)) return false;
        cl_mem b_gear = slot.gear_buf;
        return run_1in_1out(slot, slot.k_gear_mask_scan, data, len,
                            reinterpret_cast<uint8_t*>(out_words), out_bytes,
                            num_words, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong len64 = static_cast<cl_ulong>(len);
            cl_ulong mask64 = static_cast<cl_ulong>(mask);
            cl_ulong nw64 = static_cast<cl_ulong>(num_words);
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_ulong), &len64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_mem), &b_gear) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 3, sizeof(cl_ulong), &mask64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 4, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 5, sizeof(cl_ulong), &nw64) == PRISM_CL_SUCCESS;
        });
    }

    bool will_offload_lrm_tile_hits(size_t len) {
        if (len < 64) return false;
        if (!should_offload_kind(len, KernelKind::ComputeHeavy)) return false;
        if (info_.unified && !force_discrete_ && len < (16ULL << 20)) return false;
        return true;
    }

    bool lrm_tile_hits(const uint8_t* data, size_t len, const uint64_t* gear_tbl,
                       uint64_t sample_mask, uint64_t ht_mask,
                       uint64_t* out_hits, uint8_t* out_counts) {
        if (!data || !gear_tbl || !out_hits || !out_counts || len < 64) return false;
        if (!should_offload_kind(len, KernelKind::ComputeHeavy)) return false;
        if (info_.unified && !force_discrete_ && len < (16ULL << 20)) return false;
        const size_t num_tiles = (len + 255ULL) / 256ULL;
        const size_t hits_bytes = num_tiles * 20ULL * sizeof(uint64_t);
        const size_t cnts_bytes = num_tiles * sizeof(uint8_t);
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        if (!slot.k_lrm_tile_hits) return false;
        if (!ensure_gear_tbl_locked(slot, gear_tbl)) return false;
        const bool zero_copy = can_use_zero_copy(data, len, reinterpret_cast<uint8_t*>(out_hits), hits_bytes) &&
                               can_use_zero_copy(data, len, out_counts, cnts_bytes);
        const bool chain_ev = (!zero_copy && p_clReleaseEvent_ != nullptr);
        cl_mem b_in = nullptr, b_hits = nullptr, b_cnts = nullptr;
        bool release_io = false;
        cl_event ev_in = nullptr;
        if (!acquire_io_buffers(slot, data, len, reinterpret_cast<uint8_t*>(out_hits), hits_bytes, zero_copy, b_in, b_hits, release_io, chain_ev ? &ev_in : nullptr)) {
            release_event(ev_in);
            return false;
        }
        cl_int err_c = 0;
        b_cnts = zero_copy
            ? p_clCreateBuffer_(ctx_, PRISM_CL_MEM_WRITE_ONLY | PRISM_CL_MEM_USE_HOST_PTR, cnts_bytes, out_counts, &err_c)
            : p_clCreateBuffer_(ctx_, PRISM_CL_MEM_WRITE_ONLY, cnts_bytes, nullptr, &err_c);
        bool ok = false;
        cl_event ev_k = nullptr;
        if (b_cnts && err_c == PRISM_CL_SUCCESS) {
            cl_mem b_gear = slot.gear_buf;
            cl_ulong len64 = static_cast<cl_ulong>(len);
            cl_ulong sm64 = static_cast<cl_ulong>(sample_mask);
            cl_ulong hm64 = static_cast<cl_ulong>(ht_mask);
            cl_ulong nt64 = static_cast<cl_ulong>(num_tiles);
            cl_kernel k = slot.k_lrm_tile_hits;
            if (p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                p_clSetKernelArg_(k, 1, sizeof(cl_ulong), &len64) == PRISM_CL_SUCCESS &&
                p_clSetKernelArg_(k, 2, sizeof(cl_mem), &b_gear) == PRISM_CL_SUCCESS &&
                p_clSetKernelArg_(k, 3, sizeof(cl_ulong), &sm64) == PRISM_CL_SUCCESS &&
                p_clSetKernelArg_(k, 4, sizeof(cl_ulong), &hm64) == PRISM_CL_SUCCESS &&
                p_clSetKernelArg_(k, 5, sizeof(cl_mem), &b_hits) == PRISM_CL_SUCCESS &&
                p_clSetKernelArg_(k, 6, sizeof(cl_mem), &b_cnts) == PRISM_CL_SUCCESS &&
                p_clSetKernelArg_(k, 7, sizeof(cl_ulong), &nt64) == PRISM_CL_SUCCESS) {
                const size_t local_sz = clamped_local_sz();
                const size_t global_sz = ((num_tiles + local_sz - 1) / local_sz) * local_sz;
                cl_int kerr = p_clEnqueueNDRangeKernel_(slot.queue, k, 1, nullptr, &global_sz, &local_sz,
                                                        ev_in ? 1u : 0u, ev_in ? &ev_in : nullptr, chain_ev ? &ev_k : nullptr);
                if (kerr == PRISM_CL_INVALID_WORK_GROUP_SIZE) {
                    release_event(ev_k);
                    kerr = p_clEnqueueNDRangeKernel_(slot.queue, k, 1, nullptr, &num_tiles, nullptr,
                                                     ev_in ? 1u : 0u, ev_in ? &ev_in : nullptr, chain_ev ? &ev_k : nullptr);
                }
                if (kerr == PRISM_CL_SUCCESS) {
                    bool ok1 = readback_output(slot, b_hits, reinterpret_cast<uint8_t*>(out_hits), hits_bytes, zero_copy, ev_k);
                    bool ok2 = readback_output(slot, b_cnts, out_counts, cnts_bytes, zero_copy, ev_k);
                    ok = ok1 && ok2;
                }
            }
        }
        release_event(ev_k);
        release_event(ev_in);
        if (b_cnts && p_clReleaseMemObject_) p_clReleaseMemObject_(b_cnts);
        if (release_io) {
            p_clReleaseMemObject_(b_in);
            p_clReleaseMemObject_(b_hits);
        }
        return ok;
    }

    bool crc32_chunks(const uint8_t* data, size_t len, uint32_t* out_crcs, size_t block_size = 65536) {
        if (!data || !out_crcs || len == 0 || block_size == 0) return false;
        if (!should_offload_kind(len, KernelKind::ComputeHeavy)) return false;
        if (info_.unified && !force_discrete_ && len < (16ULL << 20)) return false;
        const size_t num_blocks = (len + block_size - 1ULL) / block_size;
        const size_t out_bytes = num_blocks * sizeof(uint32_t);
        std::unique_lock<std::mutex> lk;
        const int slot_idx = try_acquire_slot(lk);
        if (slot_idx < 0) return false;
        GpuSlot& slot = slots_[slot_idx];
        if (!slot.k_crc32_chunk) return false;
        if (!ensure_crc_tbl_locked(slot)) return false;
        cl_mem b_crc = slot.crc_tbl_buf;
        return run_1in_1out(slot, slot.k_crc32_chunk, data, len,
                            reinterpret_cast<uint8_t*>(out_crcs), out_bytes,
                            num_blocks, [&](cl_kernel k, cl_mem b_in, cl_mem b_out) {
            cl_ulong len64 = static_cast<cl_ulong>(len);
            cl_ulong bs64 = static_cast<cl_ulong>(block_size);
            cl_ulong nb64 = static_cast<cl_ulong>(num_blocks);
            return p_clSetKernelArg_(k, 0, sizeof(cl_mem), &b_in) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 1, sizeof(cl_ulong), &len64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 2, sizeof(cl_ulong), &bs64) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 3, sizeof(cl_mem), &b_crc) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 4, sizeof(cl_mem), &b_out) == PRISM_CL_SUCCESS &&
                   p_clSetKernelArg_(k, 5, sizeof(cl_ulong), &nb64) == PRISM_CL_SUCCESS;
        });
    }

    ~PrismGpu() {
        release_slot(slots_[0]);
        release_slot(slots_[1]);
        if (prog_ && p_clReleaseProgram_) p_clReleaseProgram_(prog_);
        if (ctx_ && p_clReleaseContext_) p_clReleaseContext_(ctx_);
        if (dll_) FreeLibrary(dll_);
    }

private:
    PrismGpu() = default;

    static std::string to_lower_copy(const std::string& s) {
        std::string out = s;
        for (char& c : out) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return out;
    }

    static std::string trim_copy(const char* buf) {
        std::string s = buf ? buf : "";
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
            s.pop_back();
        }
        size_t p = 0;
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
        if (p > 0) s.erase(0, p);
        return s;
    }

    static bool is_emulated_adapter(const std::string& plat_name, const std::string& dev_name, const std::string& vendor) {
        const std::string combined = to_lower_copy(plat_name + " " + dev_name + " " + vendor);
        static const char* const kEmulated[] = {
            "microsoft", "openclon12", "opencl on 12", "d3d12",
            "basic render", "warp", "llvmpipe", "swiftshader", "pocl"
        };
        for (const char* pat : kEmulated) {
            if (combined.find(pat) != std::string::npos) return true;
        }
        return false;
    }

    template <typename Fn>
    static Fn load_sym(HMODULE mod, const char* name) {
        FARPROC fp = GetProcAddress(mod, name);
        Fn out = nullptr;
        static_assert(sizeof(out) == sizeof(fp), "FARPROC size mismatch");
        std::memcpy(&out, &fp, sizeof(out));
        return out;
    }

    size_t clamped_local_sz() const {
        size_t limit = std::min<size_t>(256ULL, max_work_group_size_ > 0 ? max_work_group_size_ : 256ULL);
        size_t p = 1ULL;
        while ((p << 1) <= limit) p <<= 1;
        return p;
    }

    bool can_use_zero_copy(const uint8_t* in, size_t in_bytes, const uint8_t* out, size_t out_bytes) const {
        if (!info_.unified || force_discrete_) return false;
        // Intel OpenCL drivers require 4K-aligned host ptrs and 64B-multiple sizes for true zero-copy.
        if (info_.vendor_id == 0x8086u) {
            return ((reinterpret_cast<uintptr_t>(in) & 4095ULL) == 0ULL) &&
                   ((reinterpret_cast<uintptr_t>(out) & 4095ULL) == 0ULL) &&
                   ((in_bytes & 63ULL) == 0ULL) &&
                   ((out_bytes & 63ULL) == 0ULL);
        }
        return true;
    }

    struct GpuSlot {
        std::mutex mtx;
        cl_command_queue queue = nullptr;
        // Persistent reusable discrete GPU buffer pool (zero per-call clCreateBuffer churn).
        cl_mem pool_in = nullptr;
        size_t pool_in_cap = 0;
        cl_mem pool_out = nullptr;
        size_t pool_out_cap = 0;
        // Pinned host staging buffers (CL_MEM_ALLOC_HOST_PTR) for >= 16 MiB discrete transfers (up to 64 MiB).
        cl_mem stage_in = nullptr;
        size_t stage_in_cap = 0;
        cl_mem stage_out = nullptr;
        size_t stage_out_cap = 0;
        // Per-slot cl_kernel handles (OpenCL clSetKernelArg is NOT thread-safe on a shared handle).
        cl_kernel k_stride_enc = nullptr;
        cl_kernel k_stride_dec = nullptr;
        cl_kernel k_rgba_delta_enc = nullptr;
        cl_kernel k_rgba_delta_dec_sum = nullptr;
        cl_kernel k_scan_u8_blocks = nullptr;
        cl_kernel k_rgba_delta_dec_apply = nullptr;
        cl_kernel k_pcm16_delta_enc = nullptr;
        cl_kernel k_pcm16_delta_dec_sum = nullptr;
        cl_kernel k_scan_u16_blocks = nullptr;
        cl_kernel k_pcm16_delta_dec_apply = nullptr;
        cl_kernel k_float_bp_enc = nullptr;
        cl_kernel k_float_bp_dec = nullptr;
        cl_kernel k_dds_bcn_enc = nullptr;
        cl_kernel k_dds_bcn_dec = nullptr;
        cl_kernel k_stl_enc = nullptr;
        cl_kernel k_stl_dec = nullptr;
        cl_kernel k_arm64_bcj_enc = nullptr;
        cl_kernel k_arm64_bcj_dec = nullptr;
        cl_kernel k_sparc_bcj_enc = nullptr;
        cl_kernel k_sparc_bcj_dec = nullptr;
        cl_kernel k_gear_mask_scan = nullptr;
        cl_kernel k_lrm_tile_hits = nullptr;
        cl_kernel k_crc32_chunk = nullptr;
        cl_mem gear_buf = nullptr;
        uint64_t gear_cache[256] = {0};
        bool gear_valid = false;
        cl_mem crc_tbl_buf = nullptr;
    };

    void release_event(cl_event& ev) const {
        if (ev && p_clReleaseEvent_) {
            p_clReleaseEvent_(ev);
        }
        ev = nullptr;
    }

    bool ensure_gear_tbl_locked(GpuSlot& slot, const uint64_t* gear_tbl) {
        if (slot.gear_buf && slot.gear_valid &&
            std::memcmp(slot.gear_cache, gear_tbl, 256 * sizeof(uint64_t)) == 0) {
            return true;
        }
        if (slot.gear_buf && p_clReleaseMemObject_) {
            p_clReleaseMemObject_(slot.gear_buf);
            slot.gear_buf = nullptr;
            slot.gear_valid = false;
        }
        cl_int err = 0;
        slot.gear_buf = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_READ_ONLY | PRISM_CL_MEM_COPY_HOST_PTR,
                                          256 * sizeof(uint64_t), const_cast<uint64_t*>(gear_tbl), &err);
        if (!slot.gear_buf || err != PRISM_CL_SUCCESS) {
            if (slot.gear_buf && p_clReleaseMemObject_) p_clReleaseMemObject_(slot.gear_buf);
            slot.gear_buf = nullptr;
            slot.gear_valid = false;
            return false;
        }
        std::memcpy(slot.gear_cache, gear_tbl, 256 * sizeof(uint64_t));
        slot.gear_valid = true;
        return true;
    }

    bool ensure_crc_tbl_locked(GpuSlot& slot) {
        if (slot.crc_tbl_buf) return true;
        static uint32_t tbl[256];
        static bool init = false;
        if (!init) {
            for (uint32_t i = 0; i < 256; ++i) {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k) {
                    c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                }
                tbl[i] = c;
            }
            init = true;
        }
        cl_int err = 0;
        slot.crc_tbl_buf = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_READ_ONLY | PRISM_CL_MEM_COPY_HOST_PTR,
                                             256 * sizeof(uint32_t), tbl, &err);
        if (!slot.crc_tbl_buf || err != PRISM_CL_SUCCESS) {
            if (slot.crc_tbl_buf && p_clReleaseMemObject_) p_clReleaseMemObject_(slot.crc_tbl_buf);
            slot.crc_tbl_buf = nullptr;
            return false;
        }
        return true;
    }

    void release_slot(GpuSlot& slot) {
        if (slot.stage_in && p_clReleaseMemObject_) { p_clReleaseMemObject_(slot.stage_in); slot.stage_in = nullptr; slot.stage_in_cap = 0; }
        if (slot.stage_out && p_clReleaseMemObject_) { p_clReleaseMemObject_(slot.stage_out); slot.stage_out = nullptr; slot.stage_out_cap = 0; }
        if (slot.pool_in && p_clReleaseMemObject_) { p_clReleaseMemObject_(slot.pool_in); slot.pool_in = nullptr; slot.pool_in_cap = 0; }
        if (slot.pool_out && p_clReleaseMemObject_) { p_clReleaseMemObject_(slot.pool_out); slot.pool_out = nullptr; slot.pool_out_cap = 0; }
        auto rel_k = [&](cl_kernel& k) {
            if (k && p_clReleaseKernel_) { p_clReleaseKernel_(k); k = nullptr; }
        };
        rel_k(slot.k_stride_enc);
        rel_k(slot.k_stride_dec);
        rel_k(slot.k_rgba_delta_enc);
        rel_k(slot.k_rgba_delta_dec_sum);
        rel_k(slot.k_scan_u8_blocks);
        rel_k(slot.k_rgba_delta_dec_apply);
        rel_k(slot.k_pcm16_delta_enc);
        rel_k(slot.k_pcm16_delta_dec_sum);
        rel_k(slot.k_scan_u16_blocks);
        rel_k(slot.k_pcm16_delta_dec_apply);
        rel_k(slot.k_float_bp_enc);
        rel_k(slot.k_float_bp_dec);
        rel_k(slot.k_dds_bcn_enc);
        rel_k(slot.k_dds_bcn_dec);
        rel_k(slot.k_stl_enc);
        rel_k(slot.k_stl_dec);
        rel_k(slot.k_arm64_bcj_enc);
        rel_k(slot.k_arm64_bcj_dec);
        rel_k(slot.k_sparc_bcj_enc);
        rel_k(slot.k_sparc_bcj_dec);
        rel_k(slot.k_gear_mask_scan);
        rel_k(slot.k_lrm_tile_hits);
        rel_k(slot.k_crc32_chunk);
        if (slot.gear_buf && p_clReleaseMemObject_) { p_clReleaseMemObject_(slot.gear_buf); slot.gear_buf = nullptr; slot.gear_valid = false; }
        if (slot.crc_tbl_buf && p_clReleaseMemObject_) { p_clReleaseMemObject_(slot.crc_tbl_buf); slot.crc_tbl_buf = nullptr; }
        if (slot.queue && p_clReleaseCommandQueue_) { p_clReleaseCommandQueue_(slot.queue); slot.queue = nullptr; }
    }

    int try_acquire_slot(std::unique_lock<std::mutex>& lk) {
        if (!kernels_ready_ || active_slots_ <= 0) return -1;
        const uint32_t n = static_cast<uint32_t>(active_slots_);
        const uint32_t start = rr_slot_.fetch_add(1u, std::memory_order_relaxed) % n;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t idx = (start + i) % n;
            std::unique_lock<std::mutex> cand(slots_[idx].mtx, std::try_to_lock);
            if (cand.owns_lock()) {
                lk = std::move(cand);
                return static_cast<int>(idx);
            }
        }
        return -1;
    }

    bool ensure_pool_locked(GpuSlot& slot, size_t in_bytes, size_t out_bytes) {
        if (!slot.pool_in || slot.pool_in_cap < in_bytes) {
            if (slot.pool_in) {
                p_clReleaseMemObject_(slot.pool_in);
                slot.pool_in = nullptr;
                slot.pool_in_cap = 0;
            }
            cl_int err = 0;
            slot.pool_in = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_READ_WRITE, in_bytes, nullptr, &err);
            if (!slot.pool_in || err != PRISM_CL_SUCCESS) {
                if (slot.pool_in) p_clReleaseMemObject_(slot.pool_in);
                slot.pool_in = nullptr;
                return false;
            }
            slot.pool_in_cap = in_bytes;
        }
        if (!slot.pool_out || slot.pool_out_cap < out_bytes) {
            if (slot.pool_out) {
                p_clReleaseMemObject_(slot.pool_out);
                slot.pool_out = nullptr;
                slot.pool_out_cap = 0;
            }
            cl_int err = 0;
            slot.pool_out = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_WRITE_ONLY, out_bytes, nullptr, &err);
            if (!slot.pool_out || err != PRISM_CL_SUCCESS) {
                if (slot.pool_out) p_clReleaseMemObject_(slot.pool_out);
                slot.pool_out = nullptr;
                return false;
            }
            slot.pool_out_cap = out_bytes;
        }
        return true;
    }

    bool ensure_stage_locked(GpuSlot& slot, size_t in_bytes, size_t out_bytes) {
        constexpr size_t MAX_STAGE_BYTES = (64ULL << 20);
        if (in_bytes > MAX_STAGE_BYTES || out_bytes > MAX_STAGE_BYTES) return false;
        if (!slot.stage_in || slot.stage_in_cap < in_bytes) {
            if (slot.stage_in) {
                p_clReleaseMemObject_(slot.stage_in);
                slot.stage_in = nullptr;
                slot.stage_in_cap = 0;
            }
            cl_int err = 0;
            slot.stage_in = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_READ_ONLY | PRISM_CL_MEM_ALLOC_HOST_PTR, in_bytes, nullptr, &err);
            if (!slot.stage_in || err != PRISM_CL_SUCCESS) {
                if (slot.stage_in) p_clReleaseMemObject_(slot.stage_in);
                slot.stage_in = nullptr;
                return false;
            }
            slot.stage_in_cap = in_bytes;
        }
        if (!slot.stage_out || slot.stage_out_cap < out_bytes) {
            if (slot.stage_out) {
                p_clReleaseMemObject_(slot.stage_out);
                slot.stage_out = nullptr;
                slot.stage_out_cap = 0;
            }
            cl_int err = 0;
            slot.stage_out = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_WRITE_ONLY | PRISM_CL_MEM_ALLOC_HOST_PTR, out_bytes, nullptr, &err);
            if (!slot.stage_out || err != PRISM_CL_SUCCESS) {
                if (slot.stage_out) p_clReleaseMemObject_(slot.stage_out);
                slot.stage_out = nullptr;
                return false;
            }
            slot.stage_out_cap = out_bytes;
        }
        return true;
    }

    bool acquire_io_buffers(GpuSlot& slot, const uint8_t* in, size_t in_bytes, uint8_t* out, size_t out_bytes,
                            bool zero_copy, cl_mem& b_in, cl_mem& b_out, bool& release_io, cl_event* out_ev = nullptr) {
        if (out_ev) *out_ev = nullptr;
        b_in = nullptr;
        b_out = nullptr;
        release_io = false;
        if (zero_copy) {
            cl_int err_in = 0, err_out = 0;
            b_in = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_READ_ONLY | PRISM_CL_MEM_USE_HOST_PTR,
                                     in_bytes, const_cast<uint8_t*>(in), &err_in);
            // WRITE_ONLY: all kernels write 100% of out_bytes, avoiding Host->VRAM shadow copy.
            b_out = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_WRITE_ONLY | PRISM_CL_MEM_USE_HOST_PTR,
                                      out_bytes, out, &err_out);
            if (!b_in || err_in != PRISM_CL_SUCCESS || !b_out || err_out != PRISM_CL_SUCCESS) {
                if (b_in) p_clReleaseMemObject_(b_in);
                if (b_out) p_clReleaseMemObject_(b_out);
                b_in = nullptr;
                b_out = nullptr;
                return false;
            }
            release_io = true;
            return true;
        }

        if (!ensure_pool_locked(slot, in_bytes, out_bytes)) return false;

        cl_event* ev_ptr = (out_ev && p_clReleaseEvent_) ? out_ev : nullptr;
        // Pinned host staging (CL_MEM_ALLOC_HOST_PTR) for >= 16 MiB discrete GPU transfers.
        bool staged = false;
        if ((!info_.unified || force_discrete_) && p_clEnqueueCopyBuffer_ && in_bytes >= (16ULL << 20) && ensure_stage_locked(slot, in_bytes, out_bytes)) {
            cl_int merr = 0;
            void* sptr = p_clEnqueueMapBuffer_(slot.queue, slot.stage_in, 1, PRISM_CL_MAP_WRITE, 0, in_bytes, 0, nullptr, nullptr, &merr);
            if (sptr && merr == PRISM_CL_SUCCESS) {
                std::memcpy(sptr, in, in_bytes);
                cl_event ev_unmap = nullptr;
                p_clEnqueueUnmapMemObject_(slot.queue, slot.stage_in, sptr, 0, nullptr, ev_ptr ? &ev_unmap : nullptr);
                cl_int cerr = p_clEnqueueCopyBuffer_(slot.queue, slot.stage_in, slot.pool_in, 0, 0, in_bytes,
                                                     ev_unmap ? 1u : 0u, ev_unmap ? &ev_unmap : nullptr, ev_ptr);
                release_event(ev_unmap);
                if (cerr == PRISM_CL_SUCCESS) {
                    staged = true;
                } else if (ev_ptr) {
                    release_event(*ev_ptr);
                }
            }
        }
        if (!staged) {
            if (p_clEnqueueWriteBuffer_(slot.queue, slot.pool_in, 0, 0, in_bytes, in, 0, nullptr, ev_ptr) != PRISM_CL_SUCCESS) {
                if (ev_ptr) release_event(*ev_ptr);
                return false;
            }
        }
        b_in = slot.pool_in;
        b_out = slot.pool_out;
        release_io = false;
        return true;
    }

    bool readback_output(GpuSlot& slot, cl_mem b_out, uint8_t* out, size_t out_bytes, bool zero_copy, cl_event wait_ev = nullptr) {
        if (zero_copy) {
            cl_int merr = 0;
            void* ptr = p_clEnqueueMapBuffer_(slot.queue, b_out, 1, PRISM_CL_MAP_READ, 0, out_bytes,
                                              wait_ev ? 1u : 0u, wait_ev ? &wait_ev : nullptr, nullptr, &merr);
            if (!ptr || merr != PRISM_CL_SUCCESS) return false;
            if (ptr != out) {
                std::memcpy(out, ptr, out_bytes);
            }
            p_clEnqueueUnmapMemObject_(slot.queue, b_out, ptr, 0, nullptr, nullptr);
            return true;
        }
        // Pinned host staging readback when stage_out is already allocated and large enough (discrete GPUs only).
        if ((!info_.unified || force_discrete_) && p_clEnqueueCopyBuffer_ && slot.stage_out && slot.stage_out_cap >= out_bytes && out_bytes >= (16ULL << 20)) {
            cl_event ev_copy = nullptr;
            cl_event* ev_copy_ptr = p_clReleaseEvent_ ? &ev_copy : nullptr;
            if (p_clEnqueueCopyBuffer_(slot.queue, b_out, slot.stage_out, 0, 0, out_bytes,
                                       wait_ev ? 1u : 0u, wait_ev ? &wait_ev : nullptr, ev_copy_ptr) == PRISM_CL_SUCCESS) {
                cl_int merr = 0;
                void* sptr = p_clEnqueueMapBuffer_(slot.queue, slot.stage_out, 1, PRISM_CL_MAP_READ, 0, out_bytes,
                                                   ev_copy ? 1u : 0u, ev_copy ? &ev_copy : nullptr, nullptr, &merr);
                release_event(ev_copy);
                if (sptr && merr == PRISM_CL_SUCCESS) {
                    std::memcpy(out, sptr, out_bytes);
                    p_clEnqueueUnmapMemObject_(slot.queue, slot.stage_out, sptr, 0, nullptr, nullptr);
                    return true;
                }
            }
            release_event(ev_copy);
        }
        return p_clEnqueueReadBuffer_(slot.queue, b_out, 1, 0, out_bytes, out,
                                      wait_ev ? 1u : 0u, wait_ev ? &wait_ev : nullptr, nullptr) == PRISM_CL_SUCCESS;
    }

    void ensure_init(bool build_kernels) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!probed_) {
            probed_ = true;
            probe_locked();
        }
        if (build_kernels && info_.available && !build_attempted_) {
            build_attempted_ = true;
            build_kernels_locked();
        }
    }

    void probe_locked() {
        if (const char* fd = std::getenv("PRISM_GPU_FORCE_DISCRETE")) {
            force_discrete_ = (std::strcmp(fd, "1") == 0 || to_lower_copy(fd) == "true");
        }

        dll_ = LoadLibraryA("OpenCL.dll");
        if (!dll_) return;

        p_clGetPlatformIDs_ = load_sym<fn_clGetPlatformIDs>(dll_, "clGetPlatformIDs");
        p_clGetPlatformInfo_ = load_sym<fn_clGetPlatformInfo>(dll_, "clGetPlatformInfo");
        p_clGetDeviceIDs_ = load_sym<fn_clGetDeviceIDs>(dll_, "clGetDeviceIDs");
        p_clGetDeviceInfo_ = load_sym<fn_clGetDeviceInfo>(dll_, "clGetDeviceInfo");
        p_clCreateContext_ = load_sym<fn_clCreateContext>(dll_, "clCreateContext");
        p_clCreateCommandQueue_ = load_sym<fn_clCreateCommandQueue>(dll_, "clCreateCommandQueue");
        p_clCreateProgramWithSource_ = load_sym<fn_clCreateProgramWithSource>(dll_, "clCreateProgramWithSource");
        p_clCreateProgramWithBinary_ = load_sym<fn_clCreateProgramWithBinary>(dll_, "clCreateProgramWithBinary");
        p_clGetProgramInfo_ = load_sym<fn_clGetProgramInfo>(dll_, "clGetProgramInfo");
        p_clBuildProgram_ = load_sym<fn_clBuildProgram>(dll_, "clBuildProgram");
        p_clCreateKernel_ = load_sym<fn_clCreateKernel>(dll_, "clCreateKernel");
        p_clCreateBuffer_ = load_sym<fn_clCreateBuffer>(dll_, "clCreateBuffer");
        p_clEnqueueReadBuffer_ = load_sym<fn_clEnqueueReadBuffer>(dll_, "clEnqueueReadBuffer");
        p_clEnqueueWriteBuffer_ = load_sym<fn_clEnqueueWriteBuffer>(dll_, "clEnqueueWriteBuffer");
        p_clEnqueueCopyBuffer_ = load_sym<fn_clEnqueueCopyBuffer>(dll_, "clEnqueueCopyBuffer");
        p_clEnqueueMapBuffer_ = load_sym<fn_clEnqueueMapBuffer>(dll_, "clEnqueueMapBuffer");
        p_clEnqueueUnmapMemObject_ = load_sym<fn_clEnqueueUnmapMemObject>(dll_, "clEnqueueUnmapMemObject");
        p_clSetKernelArg_ = load_sym<fn_clSetKernelArg>(dll_, "clSetKernelArg");
        p_clEnqueueNDRangeKernel_ = load_sym<fn_clEnqueueNDRangeKernel>(dll_, "clEnqueueNDRangeKernel");
        p_clFinish_ = load_sym<fn_clFinish>(dll_, "clFinish");
        p_clReleaseMemObject_ = load_sym<fn_clReleaseMemObject>(dll_, "clReleaseMemObject");
        p_clReleaseKernel_ = load_sym<fn_clReleaseKernel>(dll_, "clReleaseKernel");
        p_clReleaseProgram_ = load_sym<fn_clReleaseProgram>(dll_, "clReleaseProgram");
        p_clReleaseCommandQueue_ = load_sym<fn_clReleaseCommandQueue>(dll_, "clReleaseCommandQueue");
        p_clReleaseContext_ = load_sym<fn_clReleaseContext>(dll_, "clReleaseContext");
        p_clReleaseEvent_ = load_sym<fn_clReleaseEvent>(dll_, "clReleaseEvent");

        if (!p_clGetPlatformIDs_ || !p_clGetDeviceIDs_ || !p_clGetDeviceInfo_ ||
            !p_clCreateContext_ || !p_clCreateCommandQueue_ || !p_clCreateProgramWithSource_ ||
            !p_clBuildProgram_ || !p_clCreateKernel_ || !p_clCreateBuffer_ ||
            !p_clEnqueueReadBuffer_ || !p_clEnqueueWriteBuffer_ || !p_clEnqueueMapBuffer_ ||
            !p_clEnqueueUnmapMemObject_ || !p_clSetKernelArg_ || !p_clEnqueueNDRangeKernel_ ||
            !p_clFinish_ || !p_clReleaseMemObject_ || !p_clReleaseKernel_ || !p_clReleaseProgram_ ||
            !p_clReleaseCommandQueue_ || !p_clReleaseContext_) {
            return;
        }

        cl_uint num_plats = 0;
        if (p_clGetPlatformIDs_(0, nullptr, &num_plats) != PRISM_CL_SUCCESS || num_plats == 0) return;
        std::vector<cl_platform_id> plats(num_plats);
        if (p_clGetPlatformIDs_(num_plats, plats.data(), nullptr) != PRISM_CL_SUCCESS) return;

        struct Candidate {
            cl_device_id dev = nullptr;
            GpuInfo info;
            uint64_t global_mem = 0;
            uint64_t max_alloc = 0;
            size_t max_wg = 256;
            uint64_t score = 0;
        };
        std::vector<Candidate> candidates;

        for (cl_platform_id plat : plats) {
            char plat_buf[256] = {0};
            if (p_clGetPlatformInfo_) {
                p_clGetPlatformInfo_(plat, PRISM_CL_PLATFORM_NAME, sizeof(plat_buf) - 1, plat_buf, nullptr);
            }
            const std::string plat_name = trim_copy(plat_buf);

            cl_uint num_devs = 0;
            if (p_clGetDeviceIDs_(plat, PRISM_CL_DEVICE_TYPE_GPU, 0, nullptr, &num_devs) != PRISM_CL_SUCCESS || num_devs == 0) {
                continue;
            }
            std::vector<cl_device_id> devs(num_devs);
            if (p_clGetDeviceIDs_(plat, PRISM_CL_DEVICE_TYPE_GPU, num_devs, devs.data(), nullptr) != PRISM_CL_SUCCESS) {
                continue;
            }
            for (cl_device_id dev : devs) {
                cl_bool avail = 1, comp_avail = 1;
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_AVAILABLE, sizeof(avail), &avail, nullptr);
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_COMPILER_AVAILABLE, sizeof(comp_avail), &comp_avail, nullptr);
                if (avail == 0 || comp_avail == 0) continue;

                char name_buf[256] = {0};
                char vendor_buf[256] = {0};
                char ver_buf[256] = {0};
                cl_uint vendor_id = 0;
                cl_ulong mem_sz = 0;
                cl_ulong max_alloc = 0;
                cl_uint cus = 0;
                cl_uint clock_mhz = 0;
                cl_bool unified = 0;
                size_t max_wg = 256;

                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_NAME, sizeof(name_buf) - 1, name_buf, nullptr);
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_VENDOR, sizeof(vendor_buf) - 1, vendor_buf, nullptr);
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_VERSION, sizeof(ver_buf) - 1, ver_buf, nullptr);
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_VENDOR_ID, sizeof(vendor_id), &vendor_id, nullptr);
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_GLOBAL_MEM_SIZE, sizeof(mem_sz), &mem_sz, nullptr);
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_MAX_MEM_ALLOC_SIZE, sizeof(max_alloc), &max_alloc, nullptr);
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_MAX_COMPUTE_UNITS, sizeof(cus), &cus, nullptr);
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_MAX_CLOCK_FREQUENCY, sizeof(clock_mhz), &clock_mhz, nullptr);
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_HOST_UNIFIED_MEMORY, sizeof(unified), &unified, nullptr);
                p_clGetDeviceInfo_(dev, PRISM_CL_DEVICE_MAX_WORK_GROUP_SIZE, sizeof(max_wg), &max_wg, nullptr);

                Candidate c;
                c.dev = dev;
                c.global_mem = static_cast<uint64_t>(mem_sz);
                c.max_alloc = static_cast<uint64_t>(max_alloc);
                c.max_wg = (max_wg > 0) ? max_wg : 256ULL;
                c.info.available = true;
                c.info.name = trim_copy(name_buf);
                c.info.vendor = trim_copy(vendor_buf);
                c.info.vendor_id = static_cast<uint32_t>(vendor_id);
                c.info.vram_mb = c.global_mem / (1024ULL * 1024ULL);
                c.info.max_alloc_mb = c.max_alloc / (1024ULL * 1024ULL);
                c.info.compute_units = static_cast<uint32_t>(cus);
                c.info.clock_mhz = static_cast<uint32_t>(clock_mhz);
                c.info.unified = (unified != 0);
                c.info.discrete = !c.info.unified;
                c.info.opencl_version = trim_copy(ver_buf);

                const bool emulated = is_emulated_adapter(plat_name, c.info.name, c.info.vendor);
                uint64_t tier = 1000000ULL;
                if (!emulated) {
                    tier = c.info.discrete ? 1000000000000ULL : 1000000000ULL;
                }
                uint64_t eff_clock = std::max<uint64_t>(c.info.clock_mhz, 500ULL);
                c.score = tier + static_cast<uint64_t>(c.info.compute_units) * eff_clock * 1024ULL + c.info.vram_mb;
                candidates.push_back(std::move(c));
            }
        }

        if (candidates.empty()) return;

        size_t chosen = 0;
        bool forced_idx = false;
        if (const char* idx_env = std::getenv("PRISM_GPU_INDEX")) {
            char* endp = nullptr;
            long req = std::strtol(idx_env, &endp, 10);
            if (endp != idx_env && *endp == '\0' && req >= 0 && static_cast<size_t>(req) < candidates.size()) {
                chosen = static_cast<size_t>(req);
                forced_idx = true;
            }
        }
        if (!forced_idx) {
            uint64_t best_score = 0;
            for (size_t i = 0; i < candidates.size(); ++i) {
                if (candidates[i].score > best_score) {
                    best_score = candidates[i].score;
                    chosen = i;
                }
            }
        }

        const Candidate& sel = candidates[chosen];
        dev_ = sel.dev;
        info_ = sel.info;
        global_mem_bytes_ = sel.global_mem;
        max_alloc_bytes_ = sel.max_alloc;
        max_work_group_size_ = sel.max_wg;
    }

    void build_kernels_locked() {
        if (!dev_) return;
        cl_int err = 0;
        ctx_ = p_clCreateContext_(nullptr, 1, &dev_, nullptr, nullptr, &err);
        if (!ctx_ || err != PRISM_CL_SUCCESS) return;

        slots_[0].queue = p_clCreateCommandQueue_(ctx_, dev_, 0, &err);
        if (!slots_[0].queue || err != PRISM_CL_SUCCESS) {
            slots_[0].queue = nullptr;
            return;
        }
        // Only allocate a second command queue on discrete/external GPUs to avoid iGPU DDR4/TDP thrashing.
        if (!info_.unified || force_discrete_) {
            cl_int err_q1 = 0;
            slots_[1].queue = p_clCreateCommandQueue_(ctx_, dev_, 0, &err_q1);
            if (!slots_[1].queue || err_q1 != PRISM_CL_SUCCESS) {
                slots_[1].queue = nullptr;
            }
        }

        // Compute FNV-1a 64-bit key over vendor_id + device_version + driver_version + name + OpenCL source.
        char drv_buf[256] = {0};
        p_clGetDeviceInfo_(dev_, PRISM_CL_DRIVER_VERSION, sizeof(drv_buf) - 1, drv_buf, nullptr);
        char vid_buf[32];
        std::snprintf(vid_buf, sizeof(vid_buf), "%08x", info_.vendor_id);

        const char* src = kPrismOpenCLSource;
        const size_t slen = std::strlen(src);
        uint64_t h = 14695981039346656037ULL;
        auto mix = [&](const char* p, size_t n) {
            for (size_t i = 0; i < n; ++i) {
                h ^= static_cast<unsigned char>(p[i]);
                h *= 1099511628211ULL;
            }
        };
        mix(vid_buf, std::strlen(vid_buf));
        mix("|", 1);
        mix(info_.opencl_version.data(), info_.opencl_version.size());
        mix("|", 1);
        mix(drv_buf, std::strlen(drv_buf));
        mix("|", 1);
        mix(info_.name.data(), info_.name.size());
        mix("|", 1);
        mix(src, slen);

        std::filesystem::path cache_dir;
        if (const char* lad = std::getenv("LOCALAPPDATA")) {
            cache_dir = std::filesystem::path(lad) / "PRISM";
        } else if (const char* tmp = std::getenv("TEMP")) {
            cache_dir = std::filesystem::path(tmp) / "PRISM";
        }
        char fname[64];
        std::snprintf(fname, sizeof(fname), "ocl_cache_%016llx.bin", static_cast<unsigned long long>(h));
        const std::filesystem::path cache_path = cache_dir.empty() ? std::filesystem::path() : (cache_dir / fname);

        bool loaded_from_cache = false;
        if (!cache_path.empty() && p_clCreateProgramWithBinary_) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(cache_path, ec)) {
                std::ifstream fi(cache_path, std::ios::binary | std::ios::ate);
                if (fi) {
                    auto fsz = fi.tellg();
                    if (fsz > 0 && fsz < 64 * 1024 * 1024) {
                        std::vector<unsigned char> bin(static_cast<size_t>(fsz));
                        fi.seekg(0);
                        if (fi.read(reinterpret_cast<char*>(bin.data()), fsz)) {
                            const size_t bsz = bin.size();
                            const unsigned char* bptr = bin.data();
                            cl_int bstat = 0;
                            prog_ = p_clCreateProgramWithBinary_(ctx_, 1, &dev_, &bsz, &bptr, &bstat, &err);
                            // Pass nullptr build options when loading a precompiled binary (required by NVIDIA/Intel drivers).
                            if (prog_ && err == PRISM_CL_SUCCESS && bstat == PRISM_CL_SUCCESS &&
                                p_clBuildProgram_(prog_, 1, &dev_, nullptr, nullptr, nullptr) == PRISM_CL_SUCCESS) {
                                loaded_from_cache = true;
                            } else if (prog_) {
                                p_clReleaseProgram_(prog_);
                                prog_ = nullptr;
                            }
                        }
                    }
                }
            }
        }

        if (!loaded_from_cache) {
            prog_ = p_clCreateProgramWithSource_(ctx_, 1, &src, &slen, &err);
            if (!prog_ || err != PRISM_CL_SUCCESS) return;
            if (p_clBuildProgram_(prog_, 1, &dev_, "-cl-std=CL1.2", nullptr, nullptr) != PRISM_CL_SUCCESS) {
                return;
            }
            if (!cache_path.empty() && p_clGetProgramInfo_) {
                size_t bsz = 0;
                if (p_clGetProgramInfo_(prog_, PRISM_CL_PROGRAM_BINARY_SIZES, sizeof(size_t), &bsz, nullptr) == PRISM_CL_SUCCESS &&
                    bsz > 0 && bsz < 64 * 1024 * 1024) {
                    std::vector<unsigned char> bin(bsz);
                    unsigned char* ptrs[1] = { bin.data() };
                    if (p_clGetProgramInfo_(prog_, PRISM_CL_PROGRAM_BINARIES, sizeof(ptrs), ptrs, nullptr) == PRISM_CL_SUCCESS) {
                        std::error_code ec;
                        std::filesystem::create_directories(cache_dir, ec);
                        std::ofstream fo(cache_path, std::ios::binary | std::ios::trunc);
                        if (fo) {
                            fo.write(reinterpret_cast<const char*>(bin.data()), static_cast<std::streamsize>(bsz));
                        }
                    }
                }
            }
        }

        auto create_slot_kernels = [&](GpuSlot& slot) -> bool {
            cl_int kerr = 0;
            auto mk = [&](cl_kernel& dst, const char* name) -> bool {
                dst = p_clCreateKernel_(prog_, name, &kerr);
                return dst && kerr == PRISM_CL_SUCCESS;
            };
            return mk(slot.k_stride_enc, "k_stride_enc") &&
                   mk(slot.k_stride_dec, "k_stride_dec") &&
                   mk(slot.k_rgba_delta_enc, "k_rgba_delta_enc") &&
                   mk(slot.k_rgba_delta_dec_sum, "k_rgba_delta_dec_sum") &&
                   mk(slot.k_scan_u8_blocks, "k_scan_u8_blocks") &&
                   mk(slot.k_rgba_delta_dec_apply, "k_rgba_delta_dec_apply") &&
                   mk(slot.k_pcm16_delta_enc, "k_pcm16_delta_enc") &&
                   mk(slot.k_pcm16_delta_dec_sum, "k_pcm16_delta_dec_sum") &&
                   mk(slot.k_scan_u16_blocks, "k_scan_u16_blocks") &&
                   mk(slot.k_pcm16_delta_dec_apply, "k_pcm16_delta_dec_apply") &&
                   mk(slot.k_float_bp_enc, "k_float_bp_enc") &&
                   mk(slot.k_float_bp_dec, "k_float_bp_dec") &&
                   mk(slot.k_dds_bcn_enc, "k_dds_bcn_enc") &&
                   mk(slot.k_dds_bcn_dec, "k_dds_bcn_dec") &&
                   mk(slot.k_stl_enc, "k_stl_enc") &&
                   mk(slot.k_stl_dec, "k_stl_dec") &&
                   mk(slot.k_arm64_bcj_enc, "k_arm64_bcj_enc") &&
                   mk(slot.k_arm64_bcj_dec, "k_arm64_bcj_dec") &&
                   mk(slot.k_sparc_bcj_enc, "k_sparc_bcj_enc") &&
                   mk(slot.k_sparc_bcj_dec, "k_sparc_bcj_dec") &&
                   mk(slot.k_gear_mask_scan, "k_gear_mask_scan") &&
                   mk(slot.k_lrm_tile_hits, "k_lrm_tile_hits") &&
                   mk(slot.k_crc32_chunk, "k_crc32_chunk");
        };

        if (!create_slot_kernels(slots_[0])) {
            release_slot(slots_[0]);
            release_slot(slots_[1]);
            active_slots_ = 0;
            return;
        }
        active_slots_ = 1;
        if ((!info_.unified || force_discrete_) && slots_[1].queue) {
            if (create_slot_kernels(slots_[1])) {
                active_slots_ = 2;
            } else {
                release_slot(slots_[1]);
            }
        }
        kernels_ready_ = true;
    }

    template <typename SetArgsFn>
    bool run_1in_1out(GpuSlot& slot, cl_kernel kernel, const uint8_t* in, size_t in_bytes, uint8_t* out, size_t out_bytes,
                     size_t work_items, SetArgsFn&& set_args) {
        if (!kernel || work_items == 0 || in_bytes == 0 || out_bytes == 0) return false;
        const bool zero_copy = can_use_zero_copy(in, in_bytes, out, out_bytes);
        const bool chain_ev = (!zero_copy && p_clReleaseEvent_ != nullptr);
        cl_mem b_in = nullptr;
        cl_mem b_out = nullptr;
        bool release_io = false;
        cl_event ev_in = nullptr;
        if (!acquire_io_buffers(slot, in, in_bytes, out, out_bytes, zero_copy, b_in, b_out, release_io, chain_ev ? &ev_in : nullptr)) {
            release_event(ev_in);
            return false;
        }

        bool ok = false;
        cl_event ev_k = nullptr;
        if (set_args(kernel, b_in, b_out)) {
            const size_t local_sz = clamped_local_sz();
            const size_t global_sz = ((work_items + local_sz - 1) / local_sz) * local_sz;
            cl_int kerr = p_clEnqueueNDRangeKernel_(slot.queue, kernel, 1, nullptr, &global_sz, &local_sz,
                                                    ev_in ? 1u : 0u, ev_in ? &ev_in : nullptr, chain_ev ? &ev_k : nullptr);
            if (kerr == PRISM_CL_INVALID_WORK_GROUP_SIZE) {
                release_event(ev_k);
                kerr = p_clEnqueueNDRangeKernel_(slot.queue, kernel, 1, nullptr, &work_items, nullptr,
                                                 ev_in ? 1u : 0u, ev_in ? &ev_in : nullptr, chain_ev ? &ev_k : nullptr);
            }
            if (kerr == PRISM_CL_SUCCESS) {
                ok = readback_output(slot, b_out, out, out_bytes, zero_copy, ev_k);
            }
        }
        release_event(ev_k);
        release_event(ev_in);
        if (release_io) {
            p_clReleaseMemObject_(b_in);
            p_clReleaseMemObject_(b_out);
        }
        return ok;
    }

    template <typename SetArgsFn>
    bool run_inplace(GpuSlot& slot, cl_kernel kernel, uint8_t* data, size_t n_bytes, size_t work_items, SetArgsFn&& set_args) {
        if (!kernel || work_items == 0 || n_bytes == 0) return false;
        const bool zero_copy = can_use_zero_copy(data, n_bytes, data, n_bytes);
        const bool chain_ev = (!zero_copy && p_clReleaseEvent_ != nullptr);
        cl_mem b_rw = nullptr;
        bool release_rw = false;
        cl_event ev_in = nullptr;

        if (zero_copy) {
            cl_int err = 0;
            b_rw = p_clCreateBuffer_(ctx_, PRISM_CL_MEM_READ_WRITE | PRISM_CL_MEM_USE_HOST_PTR, n_bytes, data, &err);
            if (!b_rw || err != PRISM_CL_SUCCESS) {
                if (b_rw) p_clReleaseMemObject_(b_rw);
                return false;
            }
            release_rw = true;
        } else {
            if (!ensure_pool_locked(slot, n_bytes, 1)) return false;
            bool staged = false;
            if (p_clEnqueueCopyBuffer_ && n_bytes >= (16ULL << 20) && ensure_stage_locked(slot, n_bytes, n_bytes)) {
                cl_int merr = 0;
                void* sptr = p_clEnqueueMapBuffer_(slot.queue, slot.stage_in, 1, PRISM_CL_MAP_WRITE, 0, n_bytes, 0, nullptr, nullptr, &merr);
                if (sptr && merr == PRISM_CL_SUCCESS) {
                    std::memcpy(sptr, data, n_bytes);
                    cl_event ev_unmap = nullptr;
                    p_clEnqueueUnmapMemObject_(slot.queue, slot.stage_in, sptr, 0, nullptr, chain_ev ? &ev_unmap : nullptr);
                    cl_int cerr = p_clEnqueueCopyBuffer_(slot.queue, slot.stage_in, slot.pool_in, 0, 0, n_bytes,
                                                         ev_unmap ? 1u : 0u, ev_unmap ? &ev_unmap : nullptr, chain_ev ? &ev_in : nullptr);
                    release_event(ev_unmap);
                    if (cerr == PRISM_CL_SUCCESS) {
                        staged = true;
                    } else {
                        release_event(ev_in);
                    }
                }
            }
            if (!staged) {
                if (p_clEnqueueWriteBuffer_(slot.queue, slot.pool_in, 0, 0, n_bytes, data, 0, nullptr, chain_ev ? &ev_in : nullptr) != PRISM_CL_SUCCESS) {
                    release_event(ev_in);
                    return false;
                }
            }
            b_rw = slot.pool_in;
        }

        bool ok = false;
        cl_event ev_k = nullptr;
        if (set_args(kernel, b_rw)) {
            const size_t local_sz = clamped_local_sz();
            const size_t global_sz = ((work_items + local_sz - 1) / local_sz) * local_sz;
            cl_int kerr = p_clEnqueueNDRangeKernel_(slot.queue, kernel, 1, nullptr, &global_sz, &local_sz,
                                                    ev_in ? 1u : 0u, ev_in ? &ev_in : nullptr, chain_ev ? &ev_k : nullptr);
            if (kerr == PRISM_CL_INVALID_WORK_GROUP_SIZE) {
                release_event(ev_k);
                kerr = p_clEnqueueNDRangeKernel_(slot.queue, kernel, 1, nullptr, &work_items, nullptr,
                                                 ev_in ? 1u : 0u, ev_in ? &ev_in : nullptr, chain_ev ? &ev_k : nullptr);
            }
            if (kerr == PRISM_CL_SUCCESS) {
                ok = readback_output(slot, b_rw, data, n_bytes, zero_copy, ev_k);
            }
        }
        release_event(ev_k);
        release_event(ev_in);
        if (release_rw) {
            p_clReleaseMemObject_(b_rw);
        }
        return ok;
    }

    std::mutex mtx_;
    bool probed_ = false;
    bool build_attempted_ = false;
    bool kernels_ready_ = false;
    bool force_discrete_ = false;
    uint64_t global_mem_bytes_ = 0;
    uint64_t max_alloc_bytes_ = 0;
    size_t max_work_group_size_ = 256;
    GpuInfo info_;

    HMODULE dll_ = nullptr;
    cl_device_id dev_ = nullptr;
    cl_context ctx_ = nullptr;
    cl_program prog_ = nullptr;

    GpuSlot slots_[2];
    int active_slots_ = 0;
    std::atomic<uint32_t> rr_slot_{0};

    fn_clGetPlatformIDs p_clGetPlatformIDs_ = nullptr;
    fn_clGetPlatformInfo p_clGetPlatformInfo_ = nullptr;
    fn_clGetDeviceIDs p_clGetDeviceIDs_ = nullptr;
    fn_clGetDeviceInfo p_clGetDeviceInfo_ = nullptr;
    fn_clCreateContext p_clCreateContext_ = nullptr;
    fn_clCreateCommandQueue p_clCreateCommandQueue_ = nullptr;
    fn_clCreateProgramWithSource p_clCreateProgramWithSource_ = nullptr;
    fn_clCreateProgramWithBinary p_clCreateProgramWithBinary_ = nullptr;
    fn_clGetProgramInfo p_clGetProgramInfo_ = nullptr;
    fn_clBuildProgram p_clBuildProgram_ = nullptr;
    fn_clCreateKernel p_clCreateKernel_ = nullptr;
    fn_clCreateBuffer p_clCreateBuffer_ = nullptr;
    fn_clEnqueueReadBuffer p_clEnqueueReadBuffer_ = nullptr;
    fn_clEnqueueWriteBuffer p_clEnqueueWriteBuffer_ = nullptr;
    fn_clEnqueueCopyBuffer p_clEnqueueCopyBuffer_ = nullptr;
    fn_clEnqueueMapBuffer p_clEnqueueMapBuffer_ = nullptr;
    fn_clEnqueueUnmapMemObject p_clEnqueueUnmapMemObject_ = nullptr;
    fn_clSetKernelArg p_clSetKernelArg_ = nullptr;
    fn_clEnqueueNDRangeKernel p_clEnqueueNDRangeKernel_ = nullptr;
    fn_clFinish p_clFinish_ = nullptr;
    fn_clReleaseMemObject p_clReleaseMemObject_ = nullptr;
    fn_clReleaseKernel p_clReleaseKernel_ = nullptr;
    fn_clReleaseProgram p_clReleaseProgram_ = nullptr;
    fn_clReleaseCommandQueue p_clReleaseCommandQueue_ = nullptr;
    fn_clReleaseContext p_clReleaseContext_ = nullptr;
    fn_clReleaseEvent p_clReleaseEvent_ = nullptr;
};

#else

class PrismGpu {
public:
    static PrismGpu& instance() {
        static PrismGpu inst;
        return inst;
    }
    const GpuInfo& info() const { return info_; }
    bool available() const { return false; }
    bool should_offload(size_t) const { return false; }
    bool should_offload_kind(size_t, KernelKind) const { return false; }
    struct GpuFuture { bool valid() const { return false; } };
    GpuFuture submit_stride_enc_async(const uint8_t*, size_t, uint8_t*, size_t, uint32_t, uint8_t, uint16_t, uint64_t) { return GpuFuture{}; }
    bool await_job(GpuFuture&) { return false; }
    bool stride_enc(const uint8_t*, size_t, uint8_t*, size_t, uint32_t, uint8_t, uint16_t, uint64_t) { return false; }
    bool stride_dec(const uint8_t*, size_t, uint8_t*, size_t, uint32_t) { return false; }
    bool rgba_delta_enc(const uint8_t*, uint8_t*, size_t, uint8_t, bool) { return false; }
    bool rgba_delta_dec(const uint8_t*, uint8_t*, size_t, uint8_t, bool) { return false; }
    bool pcm16_delta_enc(const uint8_t*, uint8_t*, size_t, uint32_t) { return false; }
    bool pcm16_delta_dec(const uint8_t*, uint8_t*, size_t, uint32_t) { return false; }
    bool float_bp_enc(const uint8_t*, uint8_t*, size_t, uint8_t, uint8_t) { return false; }
    bool float_bp_dec(const uint8_t*, uint8_t*, size_t, uint8_t) { return false; }
    bool dds_bcn_enc(const uint8_t*, uint8_t*, size_t, uint8_t) { return false; }
    bool dds_bcn_dec(const uint8_t*, uint8_t*, size_t, uint8_t) { return false; }
    bool stl_enc(const uint8_t*, uint8_t*, size_t) { return false; }
    bool stl_dec(const uint8_t*, uint8_t*, size_t) { return false; }
    bool arm64_bcj_enc(uint8_t*, size_t, uint32_t) { return false; }
    bool arm64_bcj_dec(uint8_t*, size_t, uint32_t) { return false; }
    bool sparc_bcj_enc(uint8_t*, size_t, uint32_t) { return false; }
    bool sparc_bcj_dec(uint8_t*, size_t, uint32_t) { return false; }
    bool gear_mask_scan(const uint8_t*, size_t, const uint64_t*, uint64_t, uint32_t*) { return false; }
    bool crc32_chunks(const uint8_t*, size_t, uint32_t*, size_t = 65536) { return false; }
private:
    GpuInfo info_;
};

#endif

inline std::string json_escape(const std::string& s) {
    std::string esc;
    esc.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"') esc += "\\\"";
        else if (c == '\\') esc += "\\\\";
        else if (c >= 0x20) esc.push_back(static_cast<char>(c));
    }
    return esc;
}

inline std::string gpu_info_json() {
    const GpuInfo& gi = PrismGpu::instance().info();
    std::ostringstream oss;
    oss << "{\"available\":" << (gi.available ? "true" : "false")
        << ",\"name\":\"" << json_escape(gi.name) << "\""
        << ",\"vendor\":\"" << json_escape(gi.vendor) << "\""
        << ",\"vendor_id\":" << gi.vendor_id
        << ",\"vram_mb\":" << gi.vram_mb
        << ",\"compute_units\":" << gi.compute_units
        << ",\"clock_mhz\":" << gi.clock_mhz
        << ",\"unified\":" << (gi.unified ? "true" : "false")
        << ",\"discrete\":" << (gi.discrete ? "true" : "false")
        << ",\"max_alloc_mb\":" << gi.max_alloc_mb
        << ",\"opencl_version\":\"" << json_escape(gi.opencl_version) << "\""
        << "}";
    return oss.str();
}

} // namespace gpu
} // namespace prism

#endif // PRISM_GPU_HPP
