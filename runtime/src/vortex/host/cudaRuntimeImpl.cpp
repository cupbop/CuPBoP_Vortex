#include "cudaRuntimeImpl.h"
#include "cupbop_async.h"
#include "cupbop_dxa_layout.h"
#include "cupbop_launch_context.h"
#include "base_address.h"
#include "api.h"
#include "cuda_runtime.h"
#include "def.h"
#include "macros.h"
#include "structures.h"
#include <bits/stdint-uintn.h>
#include <cstddef>
#include <algorithm>
#include <iostream>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <vortex.h>
#include <fstream>
#include <limits>
#include <vector>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

// One queue, one loaded module and one set of device-side descriptor registers.
// Serialize a whole launch, including descriptor setup, argument upload and retirement.
static std::recursive_mutex device_operations;

// DepthFlexGPU rt_num_warps knob: VX_RT_NUM_WARPS=<k> caps the warps the Vortex CTA dispatcher uses
// per core (a runtime DCR, see vortex sw/runtime/common/queue.cpp). The launch checks below must use
// the effective count, or a block/CTA that needs more warps than the cap would never be admitted.
static uint32_t cupbop_rt_num_warps() {   // 0 = no cap
  static const uint32_t v = []() -> uint32_t {
    if (const char *e = getenv("VX_RT_NUM_WARPS")) { int k = atoi(e); if (k > 0) return (uint32_t)k; }
    return 0;
  }();
  return v;
}
#define CUPBOP_EFF_NUM_WARPS() ((cupbop_rt_num_warps() > 0 && cupbop_rt_num_warps() < (uint32_t)NUM_WARPS_VX) ? cupbop_rt_num_warps() : (uint32_t)NUM_WARPS_VX)
// DepthFlexGPU rt_simd_width knob ("as-if NT=k"): VX_RT_SIMD_WIDTH=<k> makes the Vortex CTA dispatcher split a
// CTA into warps of k lanes (vortex VX_DCR_KMU_SIMD_WIDTH), so the launch geometry below uses k as the warp
// width. The kernel must be translated and compiled for NT=k (VORTEX_NUM_THREADS=k) on the wider bitstream.
static uint32_t cupbop_rt_simd_width() {   // 0 = full width
  static const uint32_t v = []() -> uint32_t {
    if (const char *e = getenv("VX_RT_SIMD_WIDTH")) { int k = atoi(e); if (k > 0) return (uint32_t)k; }
    return 0;
  }();
  return v;
}
#define CUPBOP_EFF_NUM_THREADS() ((cupbop_rt_simd_width() > 0 && cupbop_rt_simd_width() < (uint32_t)NUM_THREADS_VX) ? cupbop_rt_simd_width() : (uint32_t)NUM_THREADS_VX)


// CTA local-memory knob (E2 lowering benchmark): CUPBOP_LMEM_SCALE=<k> (1, 2, 4, ...) reserves k times the local
// memory a CTA needs. The Vortex CTA dispatcher (SimX cta_dispatcher.cpp usable_slots, RTL VX_cta_dispatch) admits
// min(NUM_WARPS, floor(LMEM capacity / aligned lmem_size)) resident CTAs per core, so a larger reservation lowers
// the CTA occupancy per core without touching the kernel. Never below what the kernel needs, never above the
// device capacity; kernels that use no local memory are unaffected. Unset or 1: the launch is unchanged.
static uint32_t cupbop_lmem_scale() {
  static const uint32_t v = []() -> uint32_t {
    if (const char *e = getenv("CUPBOP_LMEM_SCALE")) { int k = atoi(e); if (k > 1) return (uint32_t)k; }
    return 1;
  }();
  return v;
}
static uint32_t cupbop_scaled_lmem(uint32_t need, uint64_t cap) {
  if (cupbop_lmem_scale() <= 1 || need == 0) return need;
  uint64_t want = (uint64_t)need * cupbop_lmem_scale();
  if (cap && want > cap) want = cap;
  return want > need ? (uint32_t)want : need;
}

// Global variable to support CudaMemcpytoSymbol
//NOTE: old approach used staging device buffer — replaced with inline args
//std::vector<std::vector<uint64_t> >  memcpy_symbol;
//std::vector<uint64_t> memcpy_symbol_single;
struct MemcpySymbolEntry {
  uint64_t dst_addr;   // symbol device address
  size_t   size;       // data size in bytes
  std::vector<uint8_t> data; // raw host bytes
};
std::vector<MemcpySymbolEntry> memcpy_symbol;
//create string vector
std::vector<std::string> symbol_name_vector;
// The __device__ variables of the module on the device (see the read-back at the end of cudaLaunchKernel_vortex)
static bool device_vars_registered = false;
static size_t device_var_start_idx = 0;

// A process can launch several modules (a path as `func`: Triton, one module per kernel). Every kernel image links at the
// same addresses and a load replaces the image on the device, so an address in memcpy_symbol means something only for its own
// module: in another image it is other data or code, which the service launch would overwrite. The list of a module that
// left the device waits here, and when the module comes back it restores the module's values, as it does across a BSS reset.
struct ModuleSymbols {
  std::vector<MemcpySymbolEntry> entries;
  bool device_vars_registered;
  size_t device_var_start_idx;
};
// Counts the modules that went on the device. A table read from a side file in the working directory holds for one module.
static uint64_t g_cupbop_module_gen = 1;
// `seen` is a table's generation: true when the table has to be read (again).
static bool cupbop_module_changed(uint64_t &seen) {
  if (seen == g_cupbop_module_gen) return false;
  seen = g_cupbop_module_gen;
  return true;
}
static void cupbop_switch_module(const std::string &from, const std::string &to) {
  static std::map<std::string, ModuleSymbols> parked;
  if (from.empty()) return;   // the first module: what cudaMemcpyToSymbol queued before the first launch is its own
  ++g_cupbop_module_gen;
  parked[from] = {std::move(memcpy_symbol), device_vars_registered, device_var_start_idx};
  memcpy_symbol.clear();
  device_vars_registered = false;
  device_var_start_idx = 0;
  auto it = parked.find(to);
  if (it == parked.end()) return;
  memcpy_symbol = std::move(it->second.entries);
  device_vars_registered = it->second.device_vars_registered;
  device_var_start_idx = it->second.device_var_start_idx;
  parked.erase(it);
}

// ── DXA descriptors (programmed into the DXA DCRs before each kernel launch) ─────────────────────────
// Field layout: vortex sw/runtime/include/dxa.h (VX_DCR_DXA_DESC_* offsets, META = rank | log2(elem)<<3 |
// layout<<5 | swizzle<<7). Rank 1-5; sizes in elements; strides in bytes for dims 1..rank-1; box = elements per dim of
// one transfer; destination layouts 0..3 are row-major, K-major, flat and block-major.
// smem_stride = multicast shared-memory stride between CTAs; fill = 32-bit pattern written for
// out-of-bounds elements (lane-replicated per 4 bytes).
struct DxaDescEntry {
  uint32_t slot;
  uint64_t base_addr;
  uint32_t rank;
  uint32_t size[5];
  uint32_t stride[4];
  uint32_t box[5];
  uint32_t elem_bytes;
  uint32_t layout;
  uint32_t tc_n, block_k;
  uint32_t swizzle;
  uint32_t smem_stride;
  uint32_t fill;
};
std::vector<DxaDescEntry> dxa_descriptors;

// The original NT8 binary used slot 7 for every kernel and wrote only "8".
// New binaries name the entry points that can use a launch-assigned descriptor.
static uint32_t cp_async_lanes_for_kernel(const std::string &kernel, bool &fixed_slot) {
  std::ifstream input("cupbop_cp_async_dxa.txt");
  uint32_t width = 0;
  if (!(input >> width) || (width != 8 && width != 32)) return 0;
  std::string entry;
  if (!(input >> entry)) {
    fixed_slot = width == 8;
    return fixed_slot ? width : 0;
  }
  do {
    if (entry == kernel) return width;
  } while (input >> entry);
  return 0;
}

// returns an error message, or "" when the descriptor can be programmed
static std::string dxa_desc_check(const DxaDescEntry &d) {
  if (d.slot >= 16) return "slot must be 0..15";
  if (d.rank < 1 || d.rank > 5) return "rank must be 1..5";
  if (d.elem_bytes != 1 && d.elem_bytes != 2 && d.elem_bytes != 4 && d.elem_bytes != 8) return "elem_bytes must be 1, 2, 4 or 8";
  if (const char *why = cupbop_dxa_check_layout(d.layout, d.rank, d.elem_bytes, d.box[0], d.box[1],
                                                 d.tc_n, d.block_k)) return why;
  if (d.swizzle && (d.swizzle != CUPBOP_TMAP_SWIZZLE_128B || d.layout != 0 ||
                    uint64_t(d.box[0]) * d.elem_bytes != 128))
    return "128B swizzle needs a row-major 128-byte innermost box";
  for (uint32_t i = 0; i < d.rank; ++i)
    if (d.box[i] < 1 || d.box[i] > 0xffff) return "box sizes must be 1..65535";
  return "";
}

static void dxa_fill_dense_strides(DxaDescEntry &d) {
  uint64_t st = d.elem_bytes;
  for (uint32_t i = 0; i + 1 < d.rank; ++i) { st *= d.size[i]; d.stride[i] = (uint32_t)st; }
}

static int dxa_queue(DxaDescEntry d, const char *api) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  std::string err = dxa_desc_check(d);
  if (!err.empty()) {
    fprintf(stderr, "%s: invalid DXA descriptor for slot %u: %s\n", api, d.slot, err.c_str());
    return 1;
  }
  dxa_descriptors.push_back(d);
  return 0;
}

static void dxa_program(vx_device_h dev, const DxaDescEntry &d) {
  // SimX (vortex 3.0 sim/simx/dxa) decides out-of-bounds per <= 64-byte span from the span's first element:
  // when the dim-0 end of the tensor is not on a 64-byte line, a box crossing it copies the bytes after the
  // end instead of the fill value. Say so for descriptors whose boxes can cross it.
  if (d.size[0] % d.box[0] != 0 && (d.base_addr + (uint64_t)d.size[0] * d.elem_bytes) % 64 != 0) {
    static std::set<std::pair<uint32_t, uint64_t>> warned;
    if (warned.insert({d.slot, d.base_addr}).second)
      fprintf(stderr, "warning: DXA slot %u: size0=%u is not a multiple of box0=%u and the dim-0 end is not 64-byte "
                      "aligned; this SimX fills out-of-bounds elements only from the next 64-byte line on\n",
              d.slot, d.size[0], d.box[0]);
  }
  const uint32_t dcr = 0x100 + d.slot * 24; // VX_DCR_DXA_DESC_BASE + slot * VX_DCR_DXA_DESC_STRIDE
  uint32_t esz = 0;
  for (uint32_t b = d.elem_bytes; b > 1; b >>= 1) esz++;
  const uint32_t meta = (d.rank & 7) | (esz << 3) | ((d.layout & 3) << 5) | ((d.swizzle & 3) << 7);
  vx_dcr_write(dev, dcr + 0, (uint32_t)(d.base_addr & 0xFFFFFFFF)); // BASE_LO
  vx_dcr_write(dev, dcr + 1, (uint32_t)(d.base_addr >> 32));        // BASE_HI
  for (uint32_t i = 0; i < d.rank; ++i) vx_dcr_write(dev, dcr + 2 + i, d.size[i]);       // SIZE0..4
  for (uint32_t i = 0; i + 1 < d.rank; ++i) vx_dcr_write(dev, dcr + 7 + i, d.stride[i]); // STRIDE0..3
  vx_dcr_write(dev, dcr + 11, meta);                                                     // META
  for (uint32_t i = 0; i < d.rank; ++i) vx_dcr_write(dev, dcr + 12 + i, 1);              // ESTRIDE0..4
  if (d.layout == CUPBOP_DXA_LAYOUT_FLAT || d.layout == CUPBOP_DXA_LAYOUT_BLOCK_MAJOR)
    vx_dcr_write(dev, dcr + 14, (d.block_k << 16) | d.tc_n); // ESTRIDE2 is unused by rank-2 source addressing
  vx_dcr_write(dev, dcr + 17, (d.box[0] & 0xFFFF) | ((d.rank > 1 ? d.box[1] & 0xFFFF : 0) << 16)); // TILESIZE01
  if (d.rank > 2)
    vx_dcr_write(dev, dcr + 18, (d.box[2] & 0xFFFF) | ((d.rank > 3 ? d.box[3] & 0xFFFF : 0) << 16)); // TILESIZE23
  if (d.rank > 4) vx_dcr_write(dev, dcr + 19, d.box[4] & 0xFFFF);                        // TILESIZE4
  vx_dcr_write(dev, dcr + 20, d.fill);                                                   // CFILL
  vx_dcr_write(dev, dcr + 21, d.smem_stride);                                            // SMEM_STRIDE
}

// API for host code to program DXA descriptors before kernel launch (they apply to the next launch)
extern "C" void cudaDxaProgramDesc2D(uint32_t slot, uint64_t base_addr,
                                      uint32_t size0, uint32_t size1,
                                      uint32_t stride0_bytes,
                                      uint32_t tile0, uint32_t tile1,
                                      uint32_t elem_bytes) {
  DxaDescEntry d{};
  d.slot = slot; d.base_addr = base_addr; d.rank = 2;
  d.size[0] = size0; d.size[1] = size1; d.stride[0] = stride0_bytes;
  d.box[0] = tile0; d.box[1] = tile1; d.elem_bytes = elem_bytes;
  if (elem_bytes != 1 && elem_bytes != 2 && elem_bytes != 4 && elem_bytes != 8) {
    // pre-2026-10-28 encoding: META = 2 | log2(elem_bytes) << 3 let a larger power of two spill into the
    // LAYOUT field (elem_bytes = 64 -> 4-byte elements, K-major); keep that meaning, prefer cudaDxaProgramDescNd
    uint32_t esz = 0;
    for (uint32_t b = elem_bytes; b > 1; b >>= 1) esz++;
    d.elem_bytes = 1u << (esz & 3);
    d.layout = (esz >> 2) & 3;
  }
  if (dxa_queue(d, "cudaDxaProgramDesc2D")) exit(1);
}

// General form: rank 1-5. strides_bytes (rank-1 entries) may be NULL for a dense tensor.
extern "C" int cudaDxaProgramDescNdTiled(uint32_t slot, uint64_t base_addr, uint32_t rank,
                                    const uint32_t *sizes, const uint32_t *strides_bytes,
                                    const uint32_t *box, uint32_t elem_bytes, uint32_t layout,
                                    uint32_t smem_stride_bytes, uint32_t fill, uint32_t tc_n, uint32_t block_k) {
  DxaDescEntry d{};
  d.slot = slot; d.base_addr = base_addr; d.rank = rank;
  d.elem_bytes = elem_bytes; d.layout = layout; d.smem_stride = smem_stride_bytes; d.fill = fill;
  d.tc_n = tc_n; d.block_k = block_k;
  if (rank < 1 || rank > 5 || !sizes || !box) {
    fprintf(stderr, "cudaDxaProgramDescNdTiled: rank must be 1..5 and sizes/box non-NULL\n");
    return 1;
  }
  for (uint32_t i = 0; i < rank; ++i) { d.size[i] = sizes[i]; d.box[i] = box[i]; }
  if (strides_bytes) for (uint32_t i = 0; i + 1 < rank; ++i) d.stride[i] = strides_bytes[i];
  else dxa_fill_dense_strides(d);
  return dxa_queue(d, "cudaDxaProgramDescNdTiled");
}

extern "C" int cudaDxaProgramDescNd(uint32_t slot, uint64_t base_addr, uint32_t rank,
                                    const uint32_t *sizes, const uint32_t *strides_bytes,
                                    const uint32_t *box, uint32_t elem_bytes, uint32_t layout,
                                    uint32_t smem_stride_bytes, uint32_t fill) {
  return cudaDxaProgramDescNdTiled(slot, base_addr, rank, sizes, strides_bytes, box, elem_bytes,
                                   layout, smem_stride_bytes, fill, 0, 0);
}

extern "C" int cudaDxaProgramDesc1D(uint32_t slot, uint64_t base_addr, uint32_t size0, uint32_t tile0,
                                    uint32_t elem_bytes) {
  return cudaDxaProgramDescNd(slot, base_addr, 1, &size0, nullptr, &tile0, elem_bytes, 0, 0, 0);
}

extern "C" int cudaDxaProgramDesc3D(uint32_t slot, uint64_t base_addr, uint32_t size0, uint32_t size1,
                                    uint32_t size2, uint32_t stride0_bytes, uint32_t stride1_bytes,
                                    uint32_t tile0, uint32_t tile1, uint32_t tile2, uint32_t elem_bytes) {
  const uint32_t sz[3] = {size0, size1, size2}, st[2] = {stride0_bytes, stride1_bytes}, bx[3] = {tile0, tile1, tile2};
  return cudaDxaProgramDescNd(slot, base_addr, 3, sz, st, bx, elem_bytes, 0, 0, 0);
}

// ── TMA tensor maps: CUDA driver API shim (software mode) ──────────────────────────────────────────
// cuTensorMapEncodeTiled writes a cupbop_tmap record (runtime/include/cupbop_async.h) into the 128-byte
// CUtensorMap and uploads a copy to device memory; record.self (the first 8 bytes) is that copy's device
// address, which is what reaches the kernel for a by-value CUtensorMap argument (8 bytes per argument).
// The device helpers (cudaKernelImpl_async.inc) copy boxes in software. Refused with an error (returned
// CUDA_ERROR_INVALID_VALUE = 1 and a message), never encoded approximately: swizzle, interleave, element
// strides other than 1, misaligned addresses or strides. Signature as in cuda.h (enums are int-sized).
// MPM counter ids for the per-launch record (CUPBOP_PERF_KERNEL_FILE): from the build's VX_types.h when the include
// path has it ($VORTEX_PATH/sw), else these values (the same in Vortex v3.0 and upstream master 50cb17454).
#if __has_include(<VX_types.h>)
#include <VX_types.h>
#endif
#ifndef VX_CSR_MCYCLE
#define VX_CSR_MCYCLE 0xB00
#endif
#ifndef VX_CSR_MINSTRET
#define VX_CSR_MINSTRET 0xB02
#endif
#ifndef VX_CSR_MPM_ACTIVE_WARPS
#define VX_CSR_MPM_ACTIVE_WARPS 0xB04
#endif
#ifndef VX_CSR_MPM_BRANCHES
#define VX_CSR_MPM_BRANCHES 0xB11
#endif
#ifndef VX_CSR_MPM_COALESCER_MISS
#define VX_CSR_MPM_COALESCER_MISS 0xB0A
#endif
#ifndef VX_CSR_MPM_DCACHE_BANK_ST
#define VX_CSR_MPM_DCACHE_BANK_ST 0xB08
#endif
#ifndef VX_CSR_MPM_DCACHE_EVICTS
#define VX_CSR_MPM_DCACHE_EVICTS 0xB07
#endif
#ifndef VX_CSR_MPM_DCACHE_MISS_R
#define VX_CSR_MPM_DCACHE_MISS_R 0xB05
#endif
#ifndef VX_CSR_MPM_DCACHE_MISS_W
#define VX_CSR_MPM_DCACHE_MISS_W 0xB06
#endif
#ifndef VX_CSR_MPM_DCACHE_MSHR_ST
#define VX_CSR_MPM_DCACHE_MSHR_ST 0xB09
#endif
#ifndef VX_CSR_MPM_DCACHE_READS
#define VX_CSR_MPM_DCACHE_READS 0xB03
#endif
#ifndef VX_CSR_MPM_DCACHE_WRITES
#define VX_CSR_MPM_DCACHE_WRITES 0xB04
#endif
#ifndef VX_CSR_MPM_DIVERGENCE
#define VX_CSR_MPM_DIVERGENCE 0xB12
#endif
#ifndef VX_CSR_MPM_DXA_GMEM_DEDUP
#define VX_CSR_MPM_DXA_GMEM_DEDUP 0xB05
#endif
#ifndef VX_CSR_MPM_DXA_GMEM_LT
#define VX_CSR_MPM_DXA_GMEM_LT 0xB07
#endif
#ifndef VX_CSR_MPM_DXA_GMEM_READS
#define VX_CSR_MPM_DXA_GMEM_READS 0xB04
#endif
#ifndef VX_CSR_MPM_DXA_LMEM_WRITES
#define VX_CSR_MPM_DXA_LMEM_WRITES 0xB06
#endif
#ifndef VX_CSR_MPM_DXA_NOSLOT_STALLS
#define VX_CSR_MPM_DXA_NOSLOT_STALLS 0xB08
#endif
#ifndef VX_CSR_MPM_DXA_TRANSFERS
#define VX_CSR_MPM_DXA_TRANSFERS 0xB03
#endif
#ifndef VX_CSR_MPM_ICACHE_MISS_R
#define VX_CSR_MPM_ICACHE_MISS_R 0xB04
#endif
#ifndef VX_CSR_MPM_ICACHE_MSHR_ST
#define VX_CSR_MPM_ICACHE_MSHR_ST 0xB05
#endif
#ifndef VX_CSR_MPM_ICACHE_READS
#define VX_CSR_MPM_ICACHE_READS 0xB03
#endif
#ifndef VX_CSR_MPM_IFETCHES
#define VX_CSR_MPM_IFETCHES 0xB1A
#endif
#ifndef VX_CSR_MPM_IFETCH_LT
#define VX_CSR_MPM_IFETCH_LT 0xB1B
#endif
#ifndef VX_CSR_MPM_INSTR_ALU
#define VX_CSR_MPM_INSTR_ALU 0xB13
#endif
#ifndef VX_CSR_MPM_INSTR_FPU
#define VX_CSR_MPM_INSTR_FPU 0xB14
#endif
#ifndef VX_CSR_MPM_INSTR_LSU
#define VX_CSR_MPM_INSTR_LSU 0xB15
#endif
#ifndef VX_CSR_MPM_INSTR_SFU
#define VX_CSR_MPM_INSTR_SFU 0xB16
#endif
#ifndef VX_CSR_MPM_INSTR_TCU
#define VX_CSR_MPM_INSTR_TCU 0xB17
#endif
#ifndef VX_CSR_MPM_ISSUED_THREADS
#define VX_CSR_MPM_ISSUED_THREADS 0xB07
#endif
#ifndef VX_CSR_MPM_ISSUED_WARPS
#define VX_CSR_MPM_ISSUED_WARPS 0xB06
#endif
#ifndef VX_CSR_MPM_L2CACHE_BANK_ST
#define VX_CSR_MPM_L2CACHE_BANK_ST 0xB08
#endif
#ifndef VX_CSR_MPM_L2CACHE_EVICTS
#define VX_CSR_MPM_L2CACHE_EVICTS 0xB07
#endif
#ifndef VX_CSR_MPM_L2CACHE_MISS_R
#define VX_CSR_MPM_L2CACHE_MISS_R 0xB05
#endif
#ifndef VX_CSR_MPM_L2CACHE_MISS_W
#define VX_CSR_MPM_L2CACHE_MISS_W 0xB06
#endif
#ifndef VX_CSR_MPM_L2CACHE_MSHR_ST
#define VX_CSR_MPM_L2CACHE_MSHR_ST 0xB09
#endif
#ifndef VX_CSR_MPM_L2CACHE_READS
#define VX_CSR_MPM_L2CACHE_READS 0xB03
#endif
#ifndef VX_CSR_MPM_L2CACHE_WRITES
#define VX_CSR_MPM_L2CACHE_WRITES 0xB04
#endif
#ifndef VX_CSR_MPM_L3CACHE_BANK_ST
#define VX_CSR_MPM_L3CACHE_BANK_ST 0xB08
#endif
#ifndef VX_CSR_MPM_L3CACHE_EVICTS
#define VX_CSR_MPM_L3CACHE_EVICTS 0xB07
#endif
#ifndef VX_CSR_MPM_L3CACHE_MISS_R
#define VX_CSR_MPM_L3CACHE_MISS_R 0xB05
#endif
#ifndef VX_CSR_MPM_L3CACHE_MISS_W
#define VX_CSR_MPM_L3CACHE_MISS_W 0xB06
#endif
#ifndef VX_CSR_MPM_L3CACHE_MSHR_ST
#define VX_CSR_MPM_L3CACHE_MSHR_ST 0xB09
#endif
#ifndef VX_CSR_MPM_L3CACHE_READS
#define VX_CSR_MPM_L3CACHE_READS 0xB03
#endif
#ifndef VX_CSR_MPM_L3CACHE_WRITES
#define VX_CSR_MPM_L3CACHE_WRITES 0xB04
#endif
#ifndef VX_CSR_MPM_LMEM_BANK_ST
#define VX_CSR_MPM_LMEM_BANK_ST 0xB09
#endif
#ifndef VX_CSR_MPM_LMEM_READS
#define VX_CSR_MPM_LMEM_READS 0xB07
#endif
#ifndef VX_CSR_MPM_LMEM_WRITES
#define VX_CSR_MPM_LMEM_WRITES 0xB08
#endif
#ifndef VX_CSR_MPM_LOADS
#define VX_CSR_MPM_LOADS 0xB1C
#endif
#ifndef VX_CSR_MPM_LOAD_LT
#define VX_CSR_MPM_LOAD_LT 0xB1D
#endif
#ifndef VX_CSR_MPM_MEM_BANK_ST
#define VX_CSR_MPM_MEM_BANK_ST 0xB06
#endif
#ifndef VX_CSR_MPM_MEM_LT
#define VX_CSR_MPM_MEM_LT 0xB05
#endif
#ifndef VX_CSR_MPM_MEM_READS
#define VX_CSR_MPM_MEM_READS 0xB03
#endif
#ifndef VX_CSR_MPM_MEM_WRITES
#define VX_CSR_MPM_MEM_WRITES 0xB04
#endif
#ifndef VX_CSR_MPM_SCHED_IDLE
#define VX_CSR_MPM_SCHED_IDLE 0xB03
#endif
#ifndef VX_CSR_MPM_STALLED_WARPS
#define VX_CSR_MPM_STALLED_WARPS 0xB05
#endif
#ifndef VX_CSR_MPM_STALL_ALU
#define VX_CSR_MPM_STALL_ALU 0xB0C
#endif
#ifndef VX_CSR_MPM_STALL_FETCH
#define VX_CSR_MPM_STALL_FETCH 0xB08
#endif
#ifndef VX_CSR_MPM_STALL_FPU
#define VX_CSR_MPM_STALL_FPU 0xB0D
#endif
#ifndef VX_CSR_MPM_STALL_IBUF
#define VX_CSR_MPM_STALL_IBUF 0xB09
#endif
#ifndef VX_CSR_MPM_STALL_LSU
#define VX_CSR_MPM_STALL_LSU 0xB0E
#endif
#ifndef VX_CSR_MPM_STALL_OPDS
#define VX_CSR_MPM_STALL_OPDS 0xB0B
#endif
#ifndef VX_CSR_MPM_STALL_SCRB
#define VX_CSR_MPM_STALL_SCRB 0xB0A
#endif
#ifndef VX_CSR_MPM_STALL_SFU
#define VX_CSR_MPM_STALL_SFU 0xB0F
#endif
#ifndef VX_CSR_MPM_STALL_TCU
#define VX_CSR_MPM_STALL_TCU 0xB10
#endif
#ifndef VX_CSR_MPM_STORES
#define VX_CSR_MPM_STORES 0xB1E
#endif
#ifndef VX_CSR_MPM_TCU_LMEM_READS
#define VX_CSR_MPM_TCU_LMEM_READS 0xB05
#endif
#ifndef VX_CSR_MPM_TCU_TBUF_CACHE_HITS
#define VX_CSR_MPM_TCU_TBUF_CACHE_HITS 0xB04
#endif
#ifndef VX_CSR_MPM_TCU_TBUF_STALLS
#define VX_CSR_MPM_TCU_TBUF_STALLS 0xB03
#endif
#ifndef VX_DCR_MPM_CLASS_CORE
#define VX_DCR_MPM_CLASS_CORE 1
#endif
#ifndef VX_DCR_MPM_CLASS_DCACHE
#define VX_DCR_MPM_CLASS_DCACHE 4
#endif
#ifndef VX_DCR_MPM_CLASS_DXA
#define VX_DCR_MPM_CLASS_DXA 16
#endif
#ifndef VX_DCR_MPM_CLASS_ICACHE
#define VX_DCR_MPM_CLASS_ICACHE 3
#endif
#ifndef VX_DCR_MPM_CLASS_L2CACHE
#define VX_DCR_MPM_CLASS_L2CACHE 5
#endif
#ifndef VX_DCR_MPM_CLASS_L3CACHE
#define VX_DCR_MPM_CLASS_L3CACHE 6
#endif
#ifndef VX_DCR_MPM_CLASS_MEM
#define VX_DCR_MPM_CLASS_MEM 7
#endif
#ifndef VX_DCR_MPM_CLASS_TCU
#define VX_DCR_MPM_CLASS_TCU 11
#endif
static_assert(sizeof(cupbop_tmap) == 128, "cupbop_tmap must match the CUtensorMap image");
static std::map<uint64_t, cupbop_tmap> dxa_tensor_maps;

static const char *upload_tensor_map(void *tensor_map, cupbop_tmap &record) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  void *device_record = nullptr;
  if (cudaMalloc(&device_record, sizeof(record)) != cudaSuccess || !device_record)
    return "cudaMalloc of the device record failed";
  record.self = reinterpret_cast<uintptr_t>(device_record);
  record.dxa_slot = UINT32_MAX;
  if (cudaMemcpy(device_record, &record, sizeof(record), cudaMemcpyHostToDevice) != cudaSuccess) {
    cudaFree(device_record);
    return "upload of the device record failed";
  }
  if (record.mode == CUPBOP_TMAP_MODE_DXA) dxa_tensor_maps.emplace(record.self, record);
  memcpy(tensor_map, &record, sizeof(record));
  return nullptr;
}

extern "C" int cuTensorMapEncodeTiled(void *tensorMap, int tensorDataType, uint32_t tensorRank, void *globalAddress,
                                      const uint64_t *globalDim, const uint64_t *globalStrides,
                                      const uint32_t *boxDim, const uint32_t *elementStrides, int interleave,
                                      int swizzle, int l2Promotion, int oobFill) {
  (void)l2Promotion; // a cache hint
  auto bad = [](const std::string &why) {
    fprintf(stderr, "cuTensorMapEncodeTiled (CuPBoP): %s\n", why.c_str());
    return 1; // CUDA_ERROR_INVALID_VALUE
  };
  static const uint32_t elem_of[13] = {1, 2, 4, 4, 8, 8, 2, 4, 8, 2, 4, 4, 4};
  if (!tensorMap || ((uintptr_t)tensorMap & 63)) return bad("tensorMap must be a 64-byte aligned CUtensorMap");
  if (tensorDataType < 0 || tensorDataType > 12)
    return bad("data type " + std::to_string(tensorDataType) + " is not supported (1/2/4/8-byte types only)");
  if (tensorRank < 1 || tensorRank > 5) return bad("rank must be 1..5");
  if (!globalAddress || ((uintptr_t)globalAddress & 15)) return bad("globalAddress must be 16-byte aligned");
  if (!globalDim || !boxDim || (tensorRank > 1 && !globalStrides)) return bad("NULL globalDim / globalStrides / boxDim");
  if (interleave != 0) return bad("interleave other than CU_TENSOR_MAP_INTERLEAVE_NONE is not supported");
  if (swizzle < 0 || swizzle > CUPBOP_TMAP_SWIZZLE_128B)
    return bad("expected NONE, 32B, 64B or 128B swizzle with 16-byte atoms");
  if (swizzle && uint64_t(boxDim[0]) * elem_of[tensorDataType] != (16u << swizzle))
    return bad("swizzle requires a full-width innermost box in CuPBoP");
  if (oobFill != 0 && oobFill != 1) return bad("unknown oobFill");
  cupbop_tmap r;
  memset(&r, 0, sizeof(r));
  r.magic = CUPBOP_TMAP_MAGIC;
  r.rank = tensorRank;
  r.swizzle = swizzle;
  r.gaddr = (uint64_t)(uintptr_t)globalAddress;
  r.elem = elem_of[tensorDataType];
  r.dtype = (uint32_t)tensorDataType;
  r.mode = CUPBOP_TMAP_MODE_SW;
  const bool is_float = tensorDataType >= 6; // FLOAT16 .. TFLOAT32_FTZ
  r.oob_nan = (oobFill == 1 && is_float) ? 1u : 0u;
  for (uint32_t i = 0; i < tensorRank; ++i) {
    if (globalDim[i] < 1 || globalDim[i] > (1ull << 32)) return bad("globalDim must be 1..2^32");
    if (boxDim[i] < 1 || boxDim[i] > 256) return bad("boxDim must be 1..256");
    if (elementStrides && elementStrides[i] != 1)
      return bad("elementStrides other than 1 are not supported (software tensor maps)");
    r.dim[i] = (uint32_t)std::min<uint64_t>(globalDim[i], 0xFFFFFFFFull);
    r.box[i] = boxDim[i];
  }
  if ((uint64_t)boxDim[0] * r.elem % 16) return bad("boxDim[0] * element size must be a multiple of 16 bytes");
  for (uint32_t i = 0; i + 1 < tensorRank; ++i) {
    if (globalStrides[i] % 16 || globalStrides[i] >= (1ull << 40))
      return bad("globalStrides must be multiples of 16 below 2^40");
    r.stride[i] = globalStrides[i];
  }
  // DXA mode (stage 3, opt-in CUPBOP_TMA_DXA=1): only for tensor maps the SimX DXA copies exactly -- it decides
  // out-of-bounds per 64-byte span from the span's first element, so every row must end on a 64-byte line
  bool dxa_layout = r.swizzle == 0;
#ifdef VX_DXA_SWIZZLE_128B
  dxa_layout |= r.swizzle == VX_DXA_SWIZZLE_128B;
#endif
  if (const char *e = getenv("CUPBOP_TMA_DXA"); e && atoi(e) && dxa_layout) {
    bool ok = (r.gaddr % 64 == 0) && ((uint64_t)r.dim[0] * r.elem % 64 == 0);
    for (uint32_t i = 0; i + 1 < tensorRank; ++i) ok = ok && r.stride[i] % 64 == 0 && r.stride[i] <= 0xFFFFFFFFull;
    if (ok) r.mode = CUPBOP_TMAP_MODE_DXA;
    else
      fprintf(stderr, "cuTensorMapEncodeTiled (CuPBoP): DXA mode needs 64-byte aligned rows (base, dim0 * element "
                      "size and strides multiples of 64); software copies for this tensor map\n");
  }
  if (const char *why = upload_tensor_map(tensorMap, r)) return bad(why);
  return 0; // CUDA_SUCCESS
}

extern "C" int cudaDxaSetTensorMapLayout(void *tensor_map, uint32_t layout, uint32_t tc_n, uint32_t block_k) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  const auto bad = [](const char *why) {
    fprintf(stderr, "cudaDxaSetTensorMapLayout (CuPBoP): %s\n", why);
    return 1;
  };
  if (!tensor_map || (reinterpret_cast<uintptr_t>(tensor_map) & 63u))
    return bad("tensor map must be a 64-byte aligned CUtensorMap");
  cupbop_tmap r;
  memcpy(&r, tensor_map, sizeof(r));
  if (r.magic != CUPBOP_TMAP_MAGIC || !r.self)
    return bad("tensor map was not encoded by CuPBoP's cuTensorMapEncodeTiled");
  if (layout != CUPBOP_DXA_LAYOUT_ROW_MAJOR && r.swizzle)
    return bad("non-row-major tensor maps need swizzle none");
  if (const char *why = cupbop_dxa_check_layout(layout, r.rank, r.elem, r.box[0], r.box[1], tc_n, block_k))
    return bad(why);
  const uint32_t geometry = tc_n | (block_k << 16);
  if (r.layout == layout && r.geometry == geometry) return 0;
  r.layout = layout;
  r.geometry = geometry;
  // Copies of the original opaque tensor map still refer to its previous device record.
  if (const char *why = upload_tensor_map(tensor_map, r)) return bad(why);
  return 0;
}
extern "C" int cuTensorMapEncodeIm2col(void *, int, uint32_t, void *, const uint64_t *, const uint64_t *, const int *,
                                       const int *, uint32_t, uint32_t, const uint32_t *, int, int, int, int) {
  fprintf(stderr, "cuTensorMapEncodeIm2col (CuPBoP): im2col tensor maps are not supported\n");
  return 1;
}

// Kernels that use mbarrier waits / TMA / bulk copies (warp-specialized synchronization) are listed by the
// translator in cupbop_async_kernels.txt. The core mapping (schedule 1) runs them only as a de facto 1:1
// mapping, one logical warp per physical warp (P == the CTA's warps); anything else is refused at launch.
static bool cupbop_async_kernel(const std::string &kname) {
  static std::vector<std::string> names;
  static uint64_t seen = 0;
  if (cupbop_module_changed(seen)) {
    names.clear();
    std::ifstream f("cupbop_async_kernels.txt");
    std::string s;
    while (f >> s) names.push_back(s);
  }
  for (auto &n : names)
    if (!kname.empty() && (kname.find(n) != std::string::npos || n.find(kname) != std::string::npos)) return true;
  return false;
}

// ── dxa_descriptors.txt sidecar (read from the working directory at the first launch of a module) ──
// Legacy line (the automatic cp.async conversion): kernel slot ptr_arg dim0_arg dim1_arg tile0 tile1 elem_bytes
//   -> rank 2, sizes from the integer arguments, dense row stride.
// v2 line (kernelTranslator from !vx.dxa.desc, or by hand):
//   desc <kernel> slot=S base=argK[+B] size=v,.. [stride=v,..] box=t,.. elem=E [rank=R] [layout=row|kmajor|flat|blockmajor] [tc_n=T] [block_k=K]
//        [smem_stride=B] [fill=P | fillf=F]
//   v = integer literal, argK (kernel argument K, read as 32 bits) or a '*' product of those;
//   base = argK (64-bit pointer argument) plus an optional byte offset.
struct DxaAutoDescEntry {
  std::string kernel_name;
  bool v2 = false;
  // legacy
  uint32_t slot = 0;
  int ptr_arg_idx = -1, dim0_arg_idx = -1, dim1_arg_idx = -1;
  uint32_t tile0 = 0, tile1 = 0, elem_bytes = 0;
  // v2
  std::map<std::string, std::string> kv;
  std::string line;
};
static std::vector<DxaAutoDescEntry> dxa_auto_descriptors;
static uint64_t dxa_auto_seen = 0;

static void load_dxa_auto_descriptors() {
  if (!cupbop_module_changed(dxa_auto_seen)) return;
  dxa_auto_descriptors.clear();
  std::ifstream ifs("dxa_descriptors.txt");
  if (!ifs.is_open()) return;
  std::string line;
  while (std::getline(ifs, line)) {
    if (line.empty() || line[0] == '#') continue;
    DxaAutoDescEntry e;
    std::istringstream iss(line);
    std::string first;
    iss >> first;
    if (first == "desc") {
      e.v2 = true;
      e.line = line;
      iss >> e.kernel_name;
      std::string tok;
      while (iss >> tok) {
        size_t eq = tok.find('=');
        if (eq == std::string::npos) {
          fprintf(stderr, "dxa_descriptors.txt: bad token `%s` in: %s\n", tok.c_str(), line.c_str());
          exit(1);
        }
        e.kv[tok.substr(0, eq)] = tok.substr(eq + 1);
      }
      dxa_auto_descriptors.push_back(e);
      continue;
    }
    e.kernel_name = first;
    iss >> e.slot >> e.ptr_arg_idx
        >> e.dim0_arg_idx >> e.dim1_arg_idx
        >> e.tile0 >> e.tile1 >> e.elem_bytes;
    if (!iss.fail()) dxa_auto_descriptors.push_back(e);
  }
}

// v2 value: product of integer literals and argK terms (32-bit argument values)
static bool dxa_eval(const std::string &v, void **args, int num_args, uint64_t &out) {
  out = 1;
  std::stringstream ss(v);
  std::string term;
  bool any = false;
  while (std::getline(ss, term, '*')) {
    any = true;
    if (term.rfind("arg", 0) == 0) {
      char *end = nullptr;
      long k = std::strtol(term.c_str() + 3, &end, 10);
      if (*end || k < 0 || k >= num_args) return false;
      uint32_t a = 0;
      memcpy(&a, args[k], sizeof(uint32_t));
      out *= a;
    } else {
      char *end = nullptr;
      long long c = std::strtoll(term.c_str(), &end, 0);
      if (term.empty() || *end) return false;
      out *= (uint64_t)c;
    }
  }
  return any;
}

static bool dxa_v2_resolve(const DxaAutoDescEntry &e, void **args, int num_args, DxaDescEntry &d, std::string &err) {
  auto get = [&](const char *k) -> const std::string * { auto it = e.kv.find(k); return it == e.kv.end() ? nullptr : &it->second; };
  auto list = [](const std::string &v) { std::vector<std::string> o; std::stringstream ss(v); std::string t; while (std::getline(ss, t, ',')) o.push_back(t); return o; };
  d = DxaDescEntry{};
  for (const char *k : {"slot", "base", "size", "box", "elem"})
    if (!get(k)) { err = std::string("missing ") + k + "="; return false; }
  d.slot = (uint32_t)std::strtoul(get("slot")->c_str(), nullptr, 0);
  {
    const std::string &b = *get("base");
    size_t plus = b.find('+');
    std::string a = b.substr(0, plus);
    char *end = nullptr;
    long k = a.rfind("arg", 0) == 0 ? std::strtol(a.c_str() + 3, &end, 10) : -1;
    if (k < 0 || k >= num_args || (end && *end)) { err = "base must be argK[+bytes] with K < " + std::to_string(num_args); return false; }
    memcpy(&d.base_addr, args[k], sizeof(uint64_t));
    if (plus != std::string::npos) {
      uint64_t off;
      if (!dxa_eval(b.substr(plus + 1), args, num_args, off)) { err = "bad base offset"; return false; }
      d.base_addr += off;
    }
  }
  auto sz = list(*get("size")), bx = list(*get("box"));
  d.rank = get("rank") ? (uint32_t)std::strtoul(get("rank")->c_str(), nullptr, 0) : (uint32_t)sz.size();
  if (d.rank < 1 || d.rank > 5 || sz.size() != d.rank || bx.size() != d.rank) { err = "rank / size= / box= mismatch"; return false; }
  d.elem_bytes = (uint32_t)std::strtoul(get("elem")->c_str(), nullptr, 0);
  for (uint32_t i = 0; i < d.rank; ++i) {
    uint64_t v;
    if (!dxa_eval(sz[i], args, num_args, v)) { err = "bad size entry `" + sz[i] + "`"; return false; }
    d.size[i] = (uint32_t)v;
    d.box[i] = (uint32_t)std::strtoul(bx[i].c_str(), nullptr, 0);
  }
  if (const std::string *st = get("stride")) {
    auto l = list(*st);
    if (l.size() + 1 != d.rank) { err = "stride= needs rank-1 entries"; return false; }
    for (uint32_t i = 0; i + 1 < d.rank; ++i) {
      uint64_t v;
      if (!dxa_eval(l[i], args, num_args, v)) { err = "bad stride entry `" + l[i] + "`"; return false; }
      d.stride[i] = (uint32_t)v;
    }
  } else {
    dxa_fill_dense_strides(d);
  }
  if (const std::string *l = get("layout")) {
    int layout = cupbop_dxa_parse_layout(l->c_str());
    if (layout < 0) { err = "layout must be row, kmajor, flat or blockmajor"; return false; }
    d.layout = static_cast<uint32_t>(layout);
  }
  auto geometry = [&](const char *key, uint32_t &value) {
    const std::string *v = get(key);
    if (!v) return true;
    char *end = nullptr;
    unsigned long number = std::strtoul(v->c_str(), &end, 0);
    if (end == v->c_str() || *end || number > 0xffffu) {
      err = std::string(key) + " must be an unsigned 16-bit literal";
      return false;
    }
    value = static_cast<uint32_t>(number);
    return true;
  };
  if (!geometry("tc_n", d.tc_n) || !geometry("block_k", d.block_k)) return false;
  if (const std::string *v = get("smem_stride")) d.smem_stride = (uint32_t)std::strtoul(v->c_str(), nullptr, 0);
  if (const std::string *v = get("fill")) d.fill = (uint32_t)std::strtoll(v->c_str(), nullptr, 0);
  if (const std::string *v = get("fillf")) { float f = std::strtof(v->c_str(), nullptr); memcpy(&d.fill, &f, 4); }
  err = dxa_desc_check(d);
  return err.empty();
}

// Debug print macros — enabled by setting CUPBOP_DEBUG=1 environment variable
static bool cupbop_debug_enabled() {
    static bool enabled = (std::getenv("CUPBOP_DEBUG") != nullptr);
    return enabled;
}
#define DBG_PRINT(...) do { if (cupbop_debug_enabled()) printf(__VA_ARGS__); } while(0)
#define DBG_COUT(x) do { if (cupbop_debug_enabled()) std::cout << x; } while(0)

#define RT_CHECK(_expr)                                         \
   do {                                                         \
     int _ret = _expr;                                          \
     if (0 == _ret)                                             \
       break;                                                   \
     printf("Error: '%s' returned %d!\n", #_expr, (int)_ret);   \
     std::abort();                                              \
   } while (false)


#ifdef VORTEX_ARCHITECTURE_64
using context_t = cupbop_launch_context<uint64_t>;
#else
using context_t = cupbop_launch_context<uint32_t>;
#endif

struct alignas(64) kernel_arg_t {
  context_t ctx;
  int kernel_idx;
  int num_args;
  uint64_t  args[0];
};

typedef void (*pfn_workgroup_func) (
  const void* args,
  const context_t* context,
  uint32_t group_x,
  uint32_t group_y,
  uint32_t group_z
);

class DeviceContext {
private:
  DeviceContext()
    : device_(nullptr)
    , krnl_buffer_(nullptr)
    , args_buffer_(nullptr)
    , module_(nullptr)
    , kernel_(nullptr)
    , service_kernel_(nullptr)
    , queue_(nullptr)
  {
    RT_CHECK(vx_dev_open(&device_));
    const char *driver = std::getenv("VORTEX_DRIVER");
    simx_ = !driver || strcmp(driver, "simx") == 0;
    // CUPBOP_LAUNCH2: one in-order queue for kernel launches (vx_enqueue_launch).
    vx_queue_info_t qi = { sizeof(qi), nullptr, VX_QUEUE_PRIORITY_NORMAL, 0 };
    RT_CHECK((int)vx_queue_create(device_, &qi, &queue_));
  }

  ~DeviceContext() {
    if (device_ != nullptr) {
      // Cleanup buffers
      if (krnl_buffer_ != nullptr)
	vx_mem_free(krnl_buffer_);
      if (args_buffer_ != nullptr)
	vx_mem_free(args_buffer_);
      if (service_kernel_) vx_kernel_release(service_kernel_);
      if (kernel_) vx_kernel_release(kernel_);
      if (module_) vx_module_release(module_);
      if (queue_)  vx_queue_release(queue_);
      if (grid_workspace_) vx_buffer_release(grid_workspace_);
      vx_dev_close(device_);
    }
  }

public:
  bool is_simx() const { return simx_; }
  bool device_lost() const { return device_lost_; }
  cudaError_t launch_result(vx_result_t result) {
    if (result == VX_SUCCESS) return cudaSuccess;
    if (result == VX_ERR_TIMEOUT || result == VX_ERR_DEVICE_LOST) device_lost_ = true;
    if (result == VX_ERR_OUT_OF_DEVICE_MEMORY || result == VX_ERR_OUT_OF_HOST_MEMORY)
      return cudaErrorMemoryAllocation;
    return cudaErrorLaunchFailure;
  }
  cudaError_t prepare_grid_workspace(uint64_t *address) {
    // CUDA driver ABI: byte size and the zeroed phase counter. The queue has
    // retired every previous launch before this buffer can be initialized again.
    const uint32_t words[] = {2 * sizeof(uint32_t), 0};
    if (!grid_workspace_) {
      vx_result_t result = vx_buffer_create(device_, sizeof(words), VX_MEM_READ_WRITE, &grid_workspace_);
      if (result != VX_SUCCESS) return launch_result(result);
    }
    vx_result_t result = vx_buffer_address(grid_workspace_, address);
    if (result != VX_SUCCESS) return launch_result(result);
    vx_event_h event = nullptr;
    result = vx_enqueue_write(queue_, grid_workspace_, 0, words, sizeof(words), 0, nullptr, &event);
    if (result != VX_SUCCESS) return launch_result(result);
    result = vx_event_wait_value(event, 1, VX_TIMEOUT_INFINITE);
    vx_event_release(event);
    return launch_result(result);
  }

  void cleanup_args() {
    if (args_buffer_ != nullptr) {
      vx_mem_free(args_buffer_);
      args_buffer_ = nullptr;
    }
  }

  void cleanup_krnl() {
    if (krnl_buffer_ != nullptr) {
      vx_mem_free(krnl_buffer_);
      krnl_buffer_ = nullptr;
    }
    if (service_kernel_) { vx_kernel_release(service_kernel_); service_kernel_ = nullptr; }
    if (kernel_) { vx_kernel_release(kernel_); kernel_ = nullptr; }
    if (module_) { vx_module_release(module_); module_ = nullptr; }
    last_krnl_path_.clear();
  }

  // CUPBOP_LAUNCH2: load kernel.vxbin as a module and resolve the single CuPBoP
  // entry (generated kernel_main, exposed by the vxbin symbol footer as "main").
  void load_module(const std::string& path) {
    RT_CHECK((int)vx_module_load_file(device_, path.c_str(), &module_));
    RT_CHECK((int)vx_module_get_kernel(module_, "main", &kernel_));
    // CUPBOP_FAST_ENTRY (translator, generate_wrapper.cpp): the service launches (kernel_idx -1 / -2) have their own
    // entry, cupbop_service_main, and kernel_main no longer tests kernel_idx < 0. A module without it (translated with
    // CUPBOP_FAST_ENTRY=0, or the flat schedule) takes them through kernel_main as before.
    if (vx_module_get_kernel(module_, "cupbop_service_main", &service_kernel_) != VX_SUCCESS) service_kernel_ = nullptr;
  }
  vx_module_h module() const { return module_; }
  vx_kernel_h kernel() const { return kernel_; }
  vx_kernel_h service_kernel() const { return service_kernel_ ? service_kernel_ : kernel_; }
  vx_queue_h  queue()  const { return queue_; }

  const std::string& last_krnl_path() const { return last_krnl_path_; }
  void set_last_krnl_path(const std::string& p) { last_krnl_path_ = p; }
private:

  vx_device_h device_;

  // Buffers
  vx_buffer_h krnl_buffer_;
  vx_buffer_h args_buffer_;
  std::string last_krnl_path_;
  vx_module_h module_;
  vx_kernel_h kernel_;
  vx_kernel_h service_kernel_;
  vx_queue_h  queue_;
  bool simx_;
  vx_buffer_h grid_workspace_ = nullptr;
  bool device_lost_ = false;

  // Pointer manager
  struct MemoryInfo {
    vx_buffer_h buffer_handle;
    size_t size;
    uint64_t base_addr;

    MemoryInfo() : buffer_handle(nullptr), size(0), base_addr(0) {}
    MemoryInfo(vx_buffer_h handle, size_t sz, uint64_t base)
        : buffer_handle(handle), size(sz), base_addr(base) {}
  };
  std::map<void*, MemoryInfo> ptr_map;
  
public:
  static DeviceContext* instance() {
    static DeviceContext s_inst;
    return &s_inst;
  }

  vx_device_h device() {    
    return device_;
  }

  vx_buffer_h* krnl_buffer() {
    return &krnl_buffer_;
  }

  vx_buffer_h* args_buffer() {
    return &args_buffer_;
  }

  vx_buffer_h get_krnl_buf() {
    return krnl_buffer_;
  }

  vx_buffer_h get_args_buf() {
    return args_buffer_;
  }
  
  std::vector<uint8_t> staging_alloc(size_t size) {
    return std::vector<uint8_t>(size);
  }

  void dev_mem_alloc(int size, int flag, uint64_t* mem_addr) {
    vx_buffer_h mem_buffer = nullptr;

    // Allocate memory on device
    RT_CHECK(vx_mem_alloc(this->device(), size, flag, &mem_buffer));
    RT_CHECK(vx_mem_address(mem_buffer, mem_addr));  

    // Register pointer with its handler
    ptr_map[(void*)(*mem_addr)] = MemoryInfo(mem_buffer, size, *mem_addr);
  }

  void dev_mem_free(void* mem_addr) {
    if (ptr_map.find(mem_addr) != ptr_map.end()) {
      MemoryInfo& info = ptr_map[mem_addr];
      vx_mem_free(info.buffer_handle);
      ptr_map.erase(mem_addr);
    }
  }

  void copy_to_dev(uint64_t mem_addr, void* host_ptr, int count) {
    // 정확한 주소 매칭
    auto it = ptr_map.find((void*)mem_addr);
    if (it != ptr_map.end()) {
      RT_CHECK(vx_copy_to_dev(it->second.buffer_handle, host_ptr, 0, count));
      return;
    }
    // 오프셋 기반 검색 (Triton: 할당 블록 내부 주소)
    for (auto& pair : ptr_map) {
      const MemoryInfo& info = pair.second;
      if (mem_addr >= info.base_addr && mem_addr < (info.base_addr + info.size)) {
        size_t offset = mem_addr - info.base_addr;
        if (offset + count <= info.size) {
          RT_CHECK(vx_copy_to_dev(info.buffer_handle, host_ptr, offset, count));
          return;
        }
      }
    }
    printf("copy_to_dev: ERROR - mem_addr=0x%lx not found!\n", mem_addr);
    std::abort();
  }

  void copy_from_dev(uint64_t mem_addr, void* host_ptr, int count) {
    // 정확한 주소 매칭
    if (ptr_map.find((void*)mem_addr) != ptr_map.end()) {
      auto& info = ptr_map[(void*)mem_addr];
      RT_CHECK(vx_copy_from_dev(host_ptr, info.buffer_handle, 0, count));
      return;
    }
    // 오프셋 기반 검색 (Triton: 할당 블록 내부 주소)
    for (auto& pair : ptr_map) {
      const MemoryInfo& info = pair.second;
      if (mem_addr >= info.base_addr && mem_addr < (info.base_addr + info.size)) {
        size_t offset = mem_addr - info.base_addr;
        if (offset + count <= info.size) {
          RT_CHECK(vx_copy_from_dev(host_ptr, info.buffer_handle, offset, count));
          return;
        }
      }
    }
    printf("copy_from_dev: ERROR - mem_addr=0x%lx not found!\n", mem_addr);
    std::abort();
  }

  void cleanup() {
    if (device_ != nullptr) { 
      if (krnl_buffer_ != nullptr)
	vx_mem_free(krnl_buffer_);
      if (args_buffer_ != nullptr)
	vx_mem_free(args_buffer_);

      vx_dev_close(device_);
      device_ = nullptr;
    }
  }
};

auto DC_init = DeviceContext::instance();

uint64_t NUM_THREADS_VX, NUM_WARPS_VX, NUM_CORES_VX;
int caps_return1 = vx_dev_caps(DC_init->device(), VX_CAPS_NUM_THREADS, &NUM_THREADS_VX);
int caps_return2 = vx_dev_caps(DC_init->device(), VX_CAPS_NUM_WARPS, &NUM_WARPS_VX);
int caps_return3 = vx_dev_caps(DC_init->device(), VX_CAPS_NUM_CORES, &NUM_CORES_VX);

// ─── CUPBOP_LAUNCH2 helpers (Vortex 3.0 KMU launch path) ──────────────────────
// The device wrapper exposes one entry (kernel_main). A launch with
// kernel_arg_t.kernel_idx >= 0 runs CUDA kernel #idx with the hardware CTA
// dispatcher placing the grid; kernel_idx == -1 / -2 are single-thread service
// launches (apply cudaMemcpyToSymbol list / device->device copies) used instead
// of host-side writes into the module image.
// Core mapping (schedule 1) launch geometry: lanes per physical warp L, physical warps per CTA P, translation-time
// trips (CUPBOP_VIRT_TRIPS) and the block's CUDA warps. Shared by the launch itself and the context-scratch sizing.
static void cupbop_virt_geometry(uint64_t block_threads, uint32_t &L, uint32_t &P, uint32_t &virt_trips,
                                 uint32_t &block_warps) {
  const uint32_t nt = CUPBOP_EFF_NUM_THREADS();
  // Lane gating: use only L of the NT lanes of each physical warp
  // (CUPBOP_VIRT_LANES, default NT). Emulates a narrower issue width on a wider
  // bitstream; TCU tile geometry, LSU lanes and the memory side stay the bitstream's.
  L = std::min<uint32_t>(nt, 32u); // a wider warp runs one 32-lane logical warp at a time
  if (char *env = std::getenv("CUPBOP_VIRT_LANES")) { int v = std::stoi(std::string(env)); if (v > 0 && (uint32_t)v < L) L = (uint32_t)v; }
  while (32 % L) L >>= 1;
  // Every physical warp must own at least one logical thread (its lanes leave
  // early otherwise and the CTA barrier would wait for it): P <= ceil(block/L).
  // Every physical warp must own a logical thread in whichever form the kernel took
  // (chunk of L per pass, or a 32-lane logical warp per pass when it stages warp ops),
  // so with L < 32 the cap is the number of CUDA warps.
  block_warps = (uint32_t)((block_threads + (L < 32 ? 32 : L) - 1) / (L < 32 ? 32 : L));
  P = block_warps;
  // CUPBOP_VIRT_TRIPS=k (translation-time constant, single-loop form with 32 lanes): every warp loop
  // runs exactly k passes of P*32 logical threads, so the default P is ceil(block / (32*k)).
  virt_trips = 0;
  if (char *env = std::getenv("CUPBOP_VIRT_TRIPS")) { int v = std::atoi(env); if (v > 0 && L == 32) virt_trips = (uint32_t)v; }
  if (virt_trips) { uint32_t p = (uint32_t)((block_threads + 32ull * virt_trips - 1) / (32ull * virt_trips)); P = std::max<uint32_t>(1u, std::min(P, p)); }
  if (char *env = std::getenv("CUPBOP_VIRT_WARPS")) { int v = std::stoi(std::string(env)); if (v > 0 && (uint32_t)v < P) P = (uint32_t)v; }
  if (P > CUPBOP_EFF_NUM_WARPS()) P = CUPBOP_EFF_NUM_WARPS();   // VX_RT_NUM_WARPS cap: fold the block onto the warps the core actually offers
}
// Core mapping: kernels the translator found to deadlock with more than one physical warp per CTA (insert_warp_loop.cpp
// note_p1_only_kernel: a thread-dependent branch between the warp loops guards region-boundary barriers), listed in
// cupbop_virt_p1_only.txt in the working directory. By default the translator's runtime guard in front of such a
// branch stops the simulation when the lanes actually disagree there (misaligned access at 0xdead0001);
// CUPBOP_VIRT_P1_STRICT=1 refuses every launch of a listed kernel with more than one physical warp per CTA instead
// (also catches physical warps that disagree as a whole, which the per-warp guard cannot see).
static bool cupbop_virt_p1_only(const std::string &lookup_name) {
  if (!std::getenv("CUPBOP_VIRT_P1_STRICT")) return false;
  std::ifstream f("cupbop_virt_p1_only.txt");
  std::string line;
  while (std::getline(f, line))
    if (!line.empty() && line[0] != '#' && line == lookup_name) return true;
  return false;
}

// Software stack (translator: generate_wrapper.cpp CUPBOP_BIG_STACK, set by examples/stack_fallback.sh when a kernel
// function's frame does not fit the 8 KB hardware stack): cupbop_big_stack.txt in the working directory holds the
// bytes per hardware thread (the stack stride); the kernel ELF then defines __cupbop_big_stack, which gets the base of
// (device hardware threads rounded up to 16) stacks of that size. Grown, never shrunk. No file or no symbol (every
// other kernel): nothing to do.
static void cupbop_big_stack_setup(const std::string &kernel_name) {
  static uint64_t big_stack_addr = 0, big_stack_size = 0;
  std::ifstream bf("cupbop_big_stack.txt");
  uint64_t per = 0;
  if (!bf.is_open() || !(bf >> per) || !per) return;
  std::fstream sf("lookup_global_symbols.txt", std::ios::in);
  std::string sa, st, sn;
  uint64_t sym = 0;
  while (sf >> sa >> st) {
    std::getline(sf, sn);
    if (!sn.empty() && sn[0] == ' ') sn = sn.substr(1);
    if (sn == "__cupbop_big_stack") { sym = std::stoull(sa, nullptr, 16); break; }
  }
  if (!sym) return;
  const uint64_t H = ((uint64_t)NUM_CORES_VX * NUM_WARPS_VX * NUM_THREADS_VX + 15) & ~15ull;
  const uint64_t need = H * per;
  if (need > big_stack_size) {
    if (big_stack_addr) cudaFree((void *)big_stack_addr);
    void *p = nullptr;
    if (cudaMalloc(&p, need) != cudaSuccess || !p) {
      fprintf(stderr, "cudaLaunchKernel: cannot allocate the %lu-byte software stack\n", (unsigned long)need);
      std::abort();
    }
    big_stack_addr = (uint64_t)p;
    big_stack_size = need;
  }
  if (std::getenv("CUPBOP_BIG_STACK_VERBOSE"))
    fprintf(stderr, "[big-stack] %s: %lu bytes x %lu hardware threads at 0x%lx\n", kernel_name.c_str(),
            (unsigned long)per, (unsigned long)H, (unsigned long)big_stack_addr);
  MemcpySymbolEntry e;
  e.dst_addr = sym;
  e.size = sizeof(uint64_t);
  e.data.resize(sizeof(uint64_t));
  memcpy(e.data.data(), &big_stack_addr, sizeof(uint64_t));
  for (auto &x : memcpy_symbol)
    if (x.dst_addr == sym) { x = std::move(e); return; }
  memcpy_symbol.push_back(std::move(e));
}

// Core-mapping context scratch (translator: insert_warp_loop.cpp virt_ctx_to_scratch, cupbop_ctx_scratch.txt in the
// working directory, one line per kernel: <name as in lookup.txt> <bytes per slot> <fixed slots or 0> <L>): bytes the
// launch of kernel `lookup_name` needs = H * B * slots, H = all hardware threads of the device rounded up to 16
// (the device's __cupbop_ctx_num_harts), slots = the fixed count or ceil(block / (P * L)); a fifth field 1 = sub-pass
// form, ceil(CUDA warps / P) * (32 / L) slots. 0 when the kernel keeps
// its context arrays on the stack.
static uint64_t cupbop_ctx_scratch_bytes(const std::string &lookup_name, uint64_t block_threads) {
  std::ifstream f("cupbop_ctx_scratch.txt");
  if (!f.is_open()) return 0;
  std::string line;
  while (std::getline(f, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream is(line);
    std::string name;
    uint64_t B = 0, fixed = 0, Lt = 32;
    if (!(is >> name >> B >> fixed >> Lt) || name != lookup_name) continue;
    uint32_t L, P, trips, bw;
    cupbop_virt_geometry(block_threads, L, P, trips, bw);
    uint64_t nested = 0;   // sub-pass form: slots per CUDA warp (a partial last warp keeps all its sub-pass slots)
    is >> nested;
    const uint64_t slots = fixed ? fixed : nested ? ((block_threads + 31) / 32 + P - 1) / P * (32 / Lt)
                                                  : (block_threads + (uint64_t)P * Lt - 1) / ((uint64_t)P * Lt);
    const uint64_t H = ((uint64_t)NUM_CORES_VX * NUM_WARPS_VX * NUM_THREADS_VX + 15) & ~15ull;
    const uint64_t bytes = H * B * slots;
    if (std::getenv("CUPBOP_CTX_SCRATCH_VERBOSE"))
      fprintf(stderr, "[ctx-scratch] %s: %lu bytes/slot x %lu slots x %lu hardware threads = %lu bytes\n",
              lookup_name.c_str(), (unsigned long)B, (unsigned long)slots, (unsigned long)H, (unsigned long)bytes);
    return bytes;
  }
  return 0;
}
// Frame scratch (translator: insert_warp_loop.cpp frame_alloca_to_scratch, cupbop_frame_scratch.txt: <name as in
// lookup.txt> <bytes per hardware thread>): the launch of `lookup_name` needs H * bytes. 0 when the kernel keeps its
// allocas on the stack.
static uint64_t cupbop_frame_scratch_bytes(const std::string &lookup_name) {
  std::ifstream f("cupbop_frame_scratch.txt");
  if (!f.is_open()) return 0;
  std::string line;
  while (std::getline(f, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream is(line);
    std::string name;
    uint64_t Fb = 0;
    if (!(is >> name >> Fb) || name != lookup_name) continue;
    const uint64_t H = ((uint64_t)NUM_CORES_VX * NUM_WARPS_VX * NUM_THREADS_VX + 15) & ~15ull;
    if (std::getenv("CUPBOP_CTX_SCRATCH_VERBOSE"))
      fprintf(stderr, "[frame-scratch] %s: %lu bytes x %lu hardware threads = %lu bytes\n", lookup_name.c_str(),
              (unsigned long)Fb, (unsigned long)H, (unsigned long)(H * Fb));
    return H * Fb;
  }
  return 0;
}
// By-value parameters in cupbop_byval_args.txt: kernel name, logical parameter
// count, one size per parameter (0 for a scalar), and an optional lifted-slots
// marker for a kernel whose replay callers may already supply physical slots.
// Returns false (one 8-byte slot per argument) when the kernel is not listed.
static bool cupbop_byval_layout(const std::string &lookup_name, std::vector<uint64_t> &bytes, bool &lifted_slots) {
  std::ifstream f("cupbop_byval_args.txt");
  if (!f.is_open()) return false;
  std::string line;
  while (std::getline(f, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream is(line);
    std::string name;
    size_t n = 0;
    if (!(is >> name >> n) || name != lookup_name) continue;
    bytes.assign(n, 0);
    for (size_t i = 0; i < n; ++i)
      if (!(is >> bytes[i])) return false;
    std::string layout;
    lifted_slots = (is >> layout) && layout == "lifted-slots";
    return true;
  }
  return false;
}
static int cupbop_schedule_flag() {
  if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG")) return std::stoi(std::string(env));
  return 2;
}
static std::string cupbop_strip_prefix(const std::string &s) {
  size_t i = 0;
  if (s.size() > 2 && s[0] == '_' && s[1] == 'Z') i = 2;
  while (i < s.size() && (s[i] == 'L' || (s[i] >= '0' && s[i] <= '9'))) i++;
  return s.substr(i);
}
// Launch rewrites of the translator (compilation/KernelTranslation/include/launch_fix.h): cupbop_launch_fix.txt, one line per
// kernel, <kernel> <key>=<value> ... What a kernel transformation changed about how its kernel has to be launched, so that the
// program keeps its launch as written. CUPBOP_LAUNCH_FIX=0 at run time ignores the file.
// A new key goes into cupbop_apply_launch_fix: a key this runtime does not know stops the launch, because a transformed kernel
// launched without its rewrite runs wrongly.
// cta_*: CUPBOP_CTA_LOOP; what the launched grid becomes is decided with the block's local memory, cupbop_cta_loop_launch.
// mbar_off, mbar_bytes: CUPBOP_TMA_DIRECT; the dynamic shared size loses the kernel's unused mbarrier words when they are its end.
struct cupbop_cta_fix { uint32_t dims = 0, inner = 0; bool chunk = false, linear = false; };
static void cupbop_apply_launch_fix(const std::string &func_stripped, size_t &sharedMem, cupbop_cta_fix &cta) {
  static std::map<std::string, std::vector<std::pair<std::string, uint64_t>>> table;
  static uint64_t seen = 0;
  if (cupbop_module_changed(seen)) {
    table.clear();
    const char *rt = std::getenv("CUPBOP_LAUNCH_FIX");
    if (!rt || std::atoi(rt) != 0) {
      std::ifstream f("cupbop_launch_fix.txt");
      std::string line;
      while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream is(line);
        std::string name, kv;
        is >> name;
        auto &e = table[cupbop_strip_prefix(name)];
        while (is >> kv) {
          const size_t eq = kv.find('=');
          if (eq == std::string::npos) { fprintf(stderr, "cupbop_launch_fix.txt: bad entry `%s`\n", kv.c_str()); std::abort(); }
          e.emplace_back(kv.substr(0, eq), std::stoull(kv.substr(eq + 1)));
        }
      }
    }
  }
  auto it = table.find(func_stripped);
  if (it == table.end()) return;
  uint64_t mbar_off = 0, mbar_bytes = 0;
  for (auto &[key, v] : it->second) {
    if (key == "mbar_off") {
      mbar_off = v;
    } else if (key == "mbar_bytes") {
      mbar_bytes = v;
    } else if (key == "dyn_smem") {
      DBG_PRINT("cudaLaunchKernel: %s: dynamic shared size %lu -> %lu (cupbop_launch_fix.txt)\n", func_stripped.c_str(), (unsigned long)sharedMem, (unsigned long)v);
      sharedMem = v;
    } else if (key == "cta_dims") {
      cta.dims = (uint32_t)v;
    } else if (key == "cta_inner") {
      cta.inner = (uint32_t)v;
    } else if (key == "cta_chunk") {
      cta.chunk = v != 0;
    } else if (key == "cta_linear") {
      cta.linear = v != 0;
    } else {
      fprintf(stderr, "cudaLaunchKernel: %s: unknown launch rewrite `%s` in cupbop_launch_fix.txt\n", func_stripped.c_str(), key.c_str());
      std::abort();
    }
  }
  // mbar_*: the kernel's mbarrier words, the last bytes of this launch's dynamic shared memory, have no access left
  // (CUPBOP_TMA_DIRECT). Only a launch that ends exactly behind them: with any other size the tail is not known to be theirs.
  if (mbar_bytes && sharedMem == mbar_off + mbar_bytes) {
    DBG_PRINT("cudaLaunchKernel: %s: dynamic shared size %lu -> %lu (unused mbarrier words, cupbop_launch_fix.txt)\n", func_stripped.c_str(), (unsigned long)sharedMem, (unsigned long)mbar_off);
    sharedMem = mbar_off;
  }
}
// Per-kernel static __shared__ bytes, written by mem_share2local into kernel_lmem.log.
static uint32_t cupbop_static_lmem_bytes(const std::string &func_stripped) {
  static std::map<std::string, uint32_t> table;
  static uint64_t seen = 0;
  if (cupbop_module_changed(seen)) {
    table.clear();
    std::ifstream f("kernel_lmem.log");
    std::string name; uint32_t bytes;
    while (f >> name >> bytes) {
      constexpr char align_prefix[] = "__cupbop_lmem_align.";
      bool alignment = name.compare(0, sizeof(align_prefix) - 1, align_prefix) == 0;
      std::string k = alignment ? align_prefix + cupbop_strip_prefix(name.substr(sizeof(align_prefix) - 1))
                                : cupbop_strip_prefix(name);
      if (table[k] < bytes) table[k] = bytes;
    }
  }
  auto it = table.find(func_stripped);
  return it == table.end() ? 0u : it->second;
}
// CUPBOP_SMEM_SHRINK (translator, smem_reserve.cpp): the CTA bytes a kernel can touch per block shape, from
// kernel_lmem_hi.log ("<kernel> <X> <Y> <Z> <bytes>"; no file = no entry). Launch: the smallest entry covering blockDim,
// at most the usual size. CUPBOP_SMEM_SHRINK_RT=0 at run time ignores the file.
static uint32_t cupbop_lmem_touched(const std::string &func_stripped, uint32_t statics, uint32_t dynamic, const dim3 &b) {
  // The high-water table proves bounds on declared static objects only. Lifted
  // CUDA entries can address the dynamic suffix through the same byte array.
  if (dynamic) return statics + dynamic;
  struct E { uint32_t x, y, z, bytes; };
  static std::map<std::string, std::vector<E>> table;
  static uint64_t seen = 0;
  if (cupbop_module_changed(seen)) {
    table.clear();
    const char *rt = std::getenv("CUPBOP_SMEM_SHRINK_RT");
    if (!rt || std::atoi(rt) != 0) {
      std::ifstream f("kernel_lmem_hi.log");
      std::string name; E e;
      while (f >> name >> e.x >> e.y >> e.z >> e.bytes) table[cupbop_strip_prefix(name)].push_back(e);
    }
  }
  auto it = table.find(func_stripped);
  if (it == table.end()) return statics;
  uint32_t best = statics;
  for (const E &e : it->second)
    if (b.x <= e.x && b.y <= e.y && b.z <= e.z && e.bytes < best) best = e.bytes;
  return best;
}
// Stack in local memory (CUPBOP_STACK_IN_LMEM = 0 | 1 | auto at translation; see generate_wrapper.cpp
// stack_lmem_prelude). The kernel ELF then calls the kernel through __cupbop_kcall_lmem, and examples/stack_fallback.sh
// wrote cupbop_lmem_stack.txt (mode, and per callbacks index the static stack bytes of the deepest call chain; flags
// other than ok = unbounded). Per launch: bytes per hardware thread = chain + run-time sized allocas of this launch
// (cupbop_dyn_stack.txt: the smallest bound B whose C(B) x CTA warps covers the block) + CUPBOP_STACK_LMEM_MARGIN
// (default 64) + 16 (the saved sp), rounded to 16. The Vortex CTA dispatcher admits min(NUM_WARPS, LMEM /
// stride) CTAs per core, stride = lmem_size rounded to 64 (SimX cta_dispatcher.cpp usable_slots, RTL VX_cta_dispatch),
// and a CTA also needs its warps among the RT_NW-capped ones: R0 = min(those slots, RT_NW warps / CTA warps) CTAs per
// core now. Core-wide form (tried first, CUPBOP_STACK_LMEM_FORM=core|cta restricts): every hardware thread of the core
// (RT_NW warps x lanes) gets a stack between the last CTA slot (min(NUM_WARPS, LMEM / A) x A, A = lmem_size rounded to
// 64) and the end of LMEM; lmem_size and the slots stay unchanged. CTA-slot form: the stacks fit when a slot of LMEM / R CTAs (R = R0; CUPBOP_STACK_LMEM_OCC=1 also tries R0-1 .. 1) holds
// the shared memory (lmem_size, after CUPBOP_LMEM_SCALE) plus CTA warps x lanes stacks of `bytes per hardware thread`
// each, the stride between stacks rounded up to 16 mod 32 bytes (CUPBOP_STACK_LMEM_PAD, default 16: sp stays 16-byte
// aligned, and the 32 lanes' accesses to one frame slot fall into 16 different LMEM banks of 8 bytes, 2 per bank;
// 0 = a plain multiple of 16; CUPBOP_STACK_LMEM_FILL=1 spreads the stacks over the whole slot instead of the smallest
// stride). Then lmem_size = shared + stacks (rounded to 64) and ctx.global_offset = {top of the stacks in the slot,
// stride, lanes per warp}; else global_offset[1] stays 0 and the kernel runs on the hardware stack as before. auto
// also keeps the hardware stack for a kernel whose chain and run-time allocas are 0. At run time CUPBOP_STACK_IN_LMEM=0
// turns it off (another value: the translated mode). One line per kernel and decision on stderr ("cupbop: stack in
// lmem ...").
struct CupbopLmemStackInfo {
  bool loaded = false;   // cupbop_lmem_stack.txt present (the ELF has the local-memory call)
  int mode = 0;          // 1 on, 2 auto
  std::map<int, std::pair<uint64_t, std::string>> chain;   // callbacks index -> (bytes, flags)
  bool dyn_none = false; // cupbop_dyn_stack.txt: run-time sized allocas without a launch-time bound
  std::string dyn_why;
  std::vector<std::pair<uint64_t, uint64_t>> thr;   // (B, C) points of cupbop_dyn_stack.txt "thresholds", B ascending
  bool has_dyn = false;
  long align16 = -1;     // allocas aligned to >= 16 bytes in kernel.ll (-1: not recorded)
};
static const CupbopLmemStackInfo &cupbop_lmem_stack_info() {
  static CupbopLmemStackInfo info;
  static uint64_t seen = 0;
  if (!cupbop_module_changed(seen)) return info;
  info = CupbopLmemStackInfo();
  std::ifstream f("cupbop_lmem_stack.txt");
  if (!f.is_open()) return info;
  info.loaded = true;
  std::string line;
  while (std::getline(f, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream is(line);
    std::string k;
    is >> k;
    if (k == "mode") is >> info.mode;
    else if (k == "align16") is >> info.align16;
    else if (k == "kernel") {
      int idx; uint64_t b; std::string fl;
      if (is >> idx >> b >> fl) info.chain[idx] = {b, fl};
    }
  }
  std::ifstream d("cupbop_dyn_stack.txt");
  while (d.is_open() && std::getline(d, line)) {
    std::istringstream is(line);
    std::string k;
    is >> k;
    if (k == "helper") {
      std::string w; is >> w;
      if (w == "none") { info.dyn_none = true; info.dyn_why = line; }
    } else if (k == "thresholds") {
      info.has_dyn = true;
      std::string pt;
      while (is >> pt) {
        size_t c = pt.find(':');
        if (c != std::string::npos) info.thr.push_back({std::stoull(pt.substr(0, c)), std::stoull(pt.substr(c + 1))});
      }
    } else if (k == "function") info.has_dyn = true;
  }
  return info;
}
static void cupbop_stack_lmem(DeviceContext *DC, kernel_arg_t *ka, const std::string &name, const uint32_t block[3],
                              uint64_t cuda_block_threads, uint32_t &lmem, uint64_t slot_alignment) {
  const CupbopLmemStackInfo &info = cupbop_lmem_stack_info();
  if (!info.loaded) return;
  int mode = info.mode;
  if (const char *e = getenv("CUPBOP_STACK_IN_LMEM"))
    if (!strcmp(e, "0") || !strcmp(e, "off")) mode = 0;
  static std::map<int, std::string> said;
  auto log = [&](const std::string &m) {
    std::string &prev = said[ka->kernel_idx];
    if (prev == m) return;
    prev = m;
    fprintf(stderr, "cupbop: stack in lmem: %s %s\n", name.c_str(), m.c_str());
  };
  if (!mode) { log("off (CUPBOP_STACK_IN_LMEM=0 at run time)"); return; }
  auto it = info.chain.find(ka->kernel_idx);
  if (it == info.chain.end()) { log("hardware stack: no chain for kernel index " + std::to_string(ka->kernel_idx)); return; }
  if (it->second.second != "ok") { log("hardware stack: call chain " + it->second.second); return; }
  const uint64_t chain = it->second.first;
  uint64_t cap = 0;
  if (vx_dev_caps(DC->device(), VX_CAPS_LOCAL_MEM_SIZE, &cap) != 0 || !cap) { log("hardware stack: no local memory"); return; }
  const uint64_t T = CUPBOP_EFF_NUM_THREADS(), effNW = CUPBOP_EFF_NUM_WARPS(), NWhw = NUM_WARPS_VX;
  const uint64_t cta_threads = (uint64_t)block[0] * block[1] * block[2];
  const uint64_t cta_warps = (cta_threads + T - 1) / T, n = cta_warps * T;
  uint64_t dyn = 0;
  if (info.dyn_none) { log("hardware stack: run-time sized allocas without a bound (" + info.dyn_why + ")"); return; }
  if (info.has_dyn) {
    bool found = false;
    for (auto &p : info.thr)
      if (p.second * cta_warps >= cuda_block_threads) { dyn = p.first; found = true; break; }
    if (!found) { log("hardware stack: run-time sized allocas not bounded for block " + std::to_string(cuda_block_threads)); return; }
  }
  const char *me = getenv("CUPBOP_STACK_LMEM_MARGIN");
  const uint64_t margin = me ? (uint64_t)std::max(0, atoi(me)) : 64;
  const uint64_t need = (chain + dyn + margin + 16 + 15) & ~15ull;
  char buf[512];
  if (mode == 2 && chain == 0 && dyn == 0) { log("hardware stack (auto: the kernel uses no stack)"); return; }
  const uint64_t A = (uint64_t(lmem) + slot_alignment - 1) & ~(slot_alignment - 1);
  if (A > cap) return;
  const uint64_t slots0 = A ? std::min<uint64_t>(NWhw, cap / A) : NWhw;
  const uint64_t R0 = std::min<uint64_t>(slots0, effNW / cta_warps);
  if (!R0) return;
  const char *oe = getenv("CUPBOP_STACK_LMEM_OCC");
  const bool occ = oe && atoi(oe) > 0;
  const char *pe = getenv("CUPBOP_STACK_LMEM_PAD");
  uint64_t pad = pe ? (uint64_t)std::max(0, atoi(pe)) : 16;   // stride = pad (mod 2 x pad); 0 = multiple of 16
  // pad 8 = an odd number of 8-byte words per stack: the 32 lanes' accesses to one frame slot hit 32 different banks,
  // but sp is only 8-byte aligned, which the RISC-V ABI does not allow; only for a module without allocas aligned to
  // 16 bytes or more (examples/stack_fallback.sh align16), else 16
  std::string padnote;
  if (pad && pad < 16) {
    if (pad != 8 || info.align16 != 0) { padnote = " (CUPBOP_STACK_LMEM_PAD=" + std::to_string(pad) + " refused: " +
        (pad != 8 ? std::string("only 8 or a multiple of 16") : std::to_string(info.align16) + " allocas aligned to 16+ bytes") + "; 16)"; pad = 16; }
  } else if (pad % 16) pad = (pad + 15) & ~15ull;
  const char *fe = getenv("CUPBOP_STACK_LMEM_FILL");
  const bool fill = fe && atoi(fe) > 0;
  auto down = [&](uint64_t v) -> uint64_t {   // largest stride <= v of the pattern (0 if none)
    if (!pad) return v & ~15ull;
    return v < pad ? 0 : (v - pad) / (2 * pad) * (2 * pad) + pad;
  };
  auto up = [&](uint64_t v) -> uint64_t {     // smallest stride >= v of the pattern
    if (!pad) return (v + 15) & ~15ull;
    return v <= pad ? pad : (v - pad + 2 * pad - 1) / (2 * pad) * (2 * pad) + pad;
  };
  // Core-wide form first: the CTA slots keep their layout (lmem_size unchanged, slots0 x A bytes) and every hardware
  // thread of the core (RT_NW-capped warps x lanes) gets a stack between the last slot and the end of LMEM. Fewer CTA
  // slots cost cycles even at the same CTAs per core (the dispatcher's round-robin waits for the next slot in order).
  // CUPBOP_STACK_LMEM_FORM = core | cta (only that form) | unset (core, else cta).
  const char *fm = getenv("CUPBOP_STACK_LMEM_FORM");
  const bool try_core = !fm || strcmp(fm, "cta"), try_cta = !fm || strcmp(fm, "core");
  if (try_core) {
    const uint64_t region = A ? slots0 * A : 0, nc = effNW * T;
    const uint64_t most = cap > region ? down((cap - region) / nc) : 0, least = up(need);
    if (most >= least) {
      const uint64_t stc = fill ? most : least;
      ka->ctx.global_offset[0] = (uint32_t)cap;
      ka->ctx.global_offset[1] = (uint32_t)stc;
      ka->ctx.global_offset[2] = (uint32_t)T | (1u << 16);
      snprintf(buf, sizeof buf, "on (core-wide): %lu bytes per thread (chain %lu + dyn %lu + margin %lu + 16), stride %lu x "
               "%lu threads per core above %lu CTA slots x %lu bytes (lmem_size unchanged, CTAs per core %lu)%s",
               (unsigned long)need, (unsigned long)chain, (unsigned long)dyn, (unsigned long)margin, (unsigned long)stc,
               (unsigned long)nc, (unsigned long)slots0, (unsigned long)A, (unsigned long)R0, padnote.c_str());
      log(buf);
      return;
    }
  }
  uint64_t R = 0, st = 0;
  for (uint64_t r = R0; try_cta && r >= (occ ? 1 : R0) && r >= 1; --r) {
    const uint64_t smax = (cap / r) & ~(slot_alignment - 1);
    if (smax <= A) continue;
    const uint64_t most = down((smax - A) / n), least = up(need);
    if (most >= least) { R = r; st = fill ? most : least; break; }
  }
  if (!R) {
    const uint64_t smax = (cap / R0) & ~(slot_alignment - 1);
    const uint64_t corefree = cap > (A ? slots0 * A : 0) ? down((cap - (A ? slots0 * A : 0)) / (effNW * T)) : 0;
    snprintf(buf, sizeof buf, "hardware stack: %lu bytes per thread (chain %lu + dyn %lu + margin %lu + 16) x %lu threads "
             "do not fit next to %lu bytes of shared memory at %lu CTAs per core (%lu bytes per thread there, %lu core-wide)%s",
             (unsigned long)need, (unsigned long)chain, (unsigned long)dyn, (unsigned long)margin, (unsigned long)n,
             (unsigned long)A, (unsigned long)R0, (unsigned long)(smax > A ? down((smax - A) / n) : 0), (unsigned long)corefree,
             occ ? ", nor at fewer CTAs" : " (CUPBOP_STACK_LMEM_OCC=1 tries fewer CTAs)");
    log(buf);
    return;
  }
  const uint64_t top = A + n * st, slot = (top + slot_alignment - 1) & ~(slot_alignment - 1);
  ka->ctx.global_offset[0] = (uint32_t)top;
  ka->ctx.global_offset[1] = (uint32_t)st;
  ka->ctx.global_offset[2] = (uint32_t)T;
  const uint32_t old = lmem;
  lmem = (uint32_t)slot;
  snprintf(buf, sizeof buf, "on (CTA slot): %lu bytes per thread (chain %lu + dyn %lu + margin %lu + 16), stride %lu x %lu threads, "
           "shared %u -> slot %lu bytes, CTAs per core %lu -> %lu (slots %lu, warps %lu)%s",
           (unsigned long)need, (unsigned long)chain, (unsigned long)dyn, (unsigned long)margin, (unsigned long)st,
           (unsigned long)n, old, (unsigned long)slot, (unsigned long)R0,
           (unsigned long)std::min<uint64_t>(std::min<uint64_t>(NWhw, cap / slot), effNW / cta_warps),
           (unsigned long)std::min<uint64_t>(NWhw, cap / slot), (unsigned long)(effNW / cta_warps), padnote.c_str());
  log(buf);
}

// ─── CUPBOP_PERF_KERNEL_FILE: per-launch performance record ───────────────────
// CUPBOP_PERF_KERNEL_FILE=<file> (measurement; unset = nothing is read or written): one JSON line per kernel launch,
// appended to <file>, with every MPM counter the device has (vx_mpm_query, the public runtime API, so SimX, rtlsim and
// the FPGA give the same record). The counters are read right before the kernel launch (after any service launch) and
// right after it (before the __device__ read-back launch). Whether a counter restarts at a launch depends on the
// Vortex version and the backend (v3.0 SimX: the core counters run free from device reset except the operand-stall
// count; caches, memory, LMEM, TCU and DXA restart at every launch; newer upstream keeps the memory counters running),
// so each counter is recorded as
//   raw   its value right after the launch,
//   delta raw minus its value right before the launch (signed; negative = it restarted at this launch),
//   mode  "r" = seen restarting at a launch of this process (value = raw), "c" = never seen restarting while it was
//         nonzero before a launch (value = delta), "0" = it was 0 before this launch (raw == delta, either way);
//         decided per class for the non-core counters (a drop of one dcache.* counter marks every dcache.* counter),
//         per counter for core.*,
//   val   the launch's own count by that mode.
// "c" can still be a restarting counter that has not yet been seen to drop; ci/perf_launches.py re-decides the mode
// over every record of a run (a single drop anywhere marks the counter restarting for the whole run).
// Names: core.* summed over cores (core.cycles: maximum over cores, its delta the maximum of the per-core deltas, as
// vx_dump_perf's cycles), icache/dcache per socket, l2 per cluster, mem.* (DRAM) once, lmem/coalescer per core,
// tcu per core, dxa per cluster; "per_core" holds each core's cycles and instrs. CUPBOP_PERF_KERNEL_FORMAT=text keeps
// the previous record (vx_dump_perf's text after each launch, for the stklmem tools).
struct CupbopPerfSnap {
  std::vector<std::pair<std::string, uint64_t>> v;   // name, value
  std::vector<uint64_t> cyc, ins;                      // per core
};
static uint64_t g_cupbop_service_launches = 0;
static bool cupbop_perf_json_on() {
  const char *pk = getenv("CUPBOP_PERF_KERNEL_FILE");
  if (!pk || !*pk) return false;
  const char *f = getenv("CUPBOP_PERF_KERNEL_FORMAT");
  return !(f && !strcmp(f, "text"));
}
static void cupbop_perf_snap(vx_device_h dev, CupbopPerfSnap &S) {
  S.v.clear(); S.cyc.clear(); S.ins.clear();
  uint64_t nc = 0, ncl = 1, ss = 1, isa = 0;
  vx_dev_caps(dev, VX_CAPS_NUM_CORES, &nc);
  if (vx_dev_caps(dev, VX_CAPS_NUM_CLUSTERS, &ncl) != 0 || !ncl) ncl = 1;
  if (vx_dev_caps(dev, VX_CAPS_SOCKET_SIZE, &ss) != 0 || !ss) ss = 1;
  vx_dev_caps(dev, VX_CAPS_ISA_FLAGS, &isa);
  auto q = [&](uint32_t cls, uint32_t addr, uint32_t core) {
    uint64_t x = 0;
    if (vx_mpm_query(dev, cls, addr, core, &x) != 0) x = 0;
    return x;
  };
  uint64_t cmax = 0, isum = 0;
  for (uint32_t c = 0; c < nc; ++c) {
    const uint64_t cy = q(VX_DCR_MPM_CLASS_CORE, VX_CSR_MCYCLE, c), in = q(VX_DCR_MPM_CLASS_CORE, VX_CSR_MINSTRET, c);
    S.cyc.push_back(cy); S.ins.push_back(in); cmax = std::max(cmax, cy); isum += in;
  }
  S.v.push_back({"core.cycles", cmax});
  S.v.push_back({"core.instrs", isum});
  auto sum_cores = [&](uint32_t cls, const char *name, uint32_t addr) {
    uint64_t t = 0;
    for (uint32_t c = 0; c < nc; ++c) t += q(cls, addr, c);
    S.v.push_back({name, t});
  };
  auto sum_reps = [&](uint32_t cls, const char *name, uint32_t addr, uint64_t group) {   // one core per socket / cluster
    uint64_t t = 0;
    for (uint64_t c = 0; c < nc; c += group) t += q(cls, addr, (uint32_t)c);
    S.v.push_back({name, t});
  };
  const uint32_t C = VX_DCR_MPM_CLASS_CORE;
  sum_cores(C, "core.sched_idle", VX_CSR_MPM_SCHED_IDLE);       sum_cores(C, "core.active_warps", VX_CSR_MPM_ACTIVE_WARPS);
  sum_cores(C, "core.stalled_warps", VX_CSR_MPM_STALLED_WARPS); sum_cores(C, "core.issued_warps", VX_CSR_MPM_ISSUED_WARPS);
  sum_cores(C, "core.issued_threads", VX_CSR_MPM_ISSUED_THREADS);
  sum_cores(C, "core.stall_fetch", VX_CSR_MPM_STALL_FETCH);     sum_cores(C, "core.stall_ibuf", VX_CSR_MPM_STALL_IBUF);
  sum_cores(C, "core.stall_scrb", VX_CSR_MPM_STALL_SCRB);       sum_cores(C, "core.stall_opds", VX_CSR_MPM_STALL_OPDS);
  sum_cores(C, "core.stall_alu", VX_CSR_MPM_STALL_ALU);         sum_cores(C, "core.stall_fpu", VX_CSR_MPM_STALL_FPU);
  sum_cores(C, "core.stall_lsu", VX_CSR_MPM_STALL_LSU);         sum_cores(C, "core.stall_sfu", VX_CSR_MPM_STALL_SFU);
  if (isa & VX_ISA_EXT_TCU) sum_cores(C, "core.stall_tcu", VX_CSR_MPM_STALL_TCU);
  sum_cores(C, "core.instr_alu", VX_CSR_MPM_INSTR_ALU);         sum_cores(C, "core.instr_fpu", VX_CSR_MPM_INSTR_FPU);
  sum_cores(C, "core.instr_lsu", VX_CSR_MPM_INSTR_LSU);         sum_cores(C, "core.instr_sfu", VX_CSR_MPM_INSTR_SFU);
  if (isa & VX_ISA_EXT_TCU) sum_cores(C, "core.instr_tcu", VX_CSR_MPM_INSTR_TCU);
  sum_cores(C, "core.branches", VX_CSR_MPM_BRANCHES);           sum_cores(C, "core.divergence", VX_CSR_MPM_DIVERGENCE);
  sum_cores(C, "core.ifetches", VX_CSR_MPM_IFETCHES);           sum_cores(C, "core.ifetch_lt", VX_CSR_MPM_IFETCH_LT);
  sum_cores(C, "core.loads", VX_CSR_MPM_LOADS);                 sum_cores(C, "core.load_lt", VX_CSR_MPM_LOAD_LT);
  sum_cores(C, "core.stores", VX_CSR_MPM_STORES);
  if (isa & VX_ISA_EXT_ICACHE) {
    const uint32_t K = VX_DCR_MPM_CLASS_ICACHE;
    sum_reps(K, "icache.reads", VX_CSR_MPM_ICACHE_READS, ss); sum_reps(K, "icache.miss_r", VX_CSR_MPM_ICACHE_MISS_R, ss);
    sum_reps(K, "icache.mshr_st", VX_CSR_MPM_ICACHE_MSHR_ST, ss);
  }
  if (isa & VX_ISA_EXT_DCACHE) {
    const uint32_t K = VX_DCR_MPM_CLASS_DCACHE;
    sum_reps(K, "dcache.reads", VX_CSR_MPM_DCACHE_READS, ss);   sum_reps(K, "dcache.writes", VX_CSR_MPM_DCACHE_WRITES, ss);
    sum_reps(K, "dcache.miss_r", VX_CSR_MPM_DCACHE_MISS_R, ss); sum_reps(K, "dcache.miss_w", VX_CSR_MPM_DCACHE_MISS_W, ss);
    sum_reps(K, "dcache.evicts", VX_CSR_MPM_DCACHE_EVICTS, ss); sum_reps(K, "dcache.bank_st", VX_CSR_MPM_DCACHE_BANK_ST, ss);
    sum_reps(K, "dcache.mshr_st", VX_CSR_MPM_DCACHE_MSHR_ST, ss);
  }
  const uint64_t cpc = (nc + ncl - 1) / ncl;   // cores per cluster
  if (isa & VX_ISA_EXT_L2CACHE) {
    const uint32_t K = VX_DCR_MPM_CLASS_L2CACHE;
    sum_reps(K, "l2.reads", VX_CSR_MPM_L2CACHE_READS, cpc);   sum_reps(K, "l2.writes", VX_CSR_MPM_L2CACHE_WRITES, cpc);
    sum_reps(K, "l2.miss_r", VX_CSR_MPM_L2CACHE_MISS_R, cpc); sum_reps(K, "l2.miss_w", VX_CSR_MPM_L2CACHE_MISS_W, cpc);
    sum_reps(K, "l2.evicts", VX_CSR_MPM_L2CACHE_EVICTS, cpc); sum_reps(K, "l2.bank_st", VX_CSR_MPM_L2CACHE_BANK_ST, cpc);
    sum_reps(K, "l2.mshr_st", VX_CSR_MPM_L2CACHE_MSHR_ST, cpc);
  }
  if (isa & VX_ISA_EXT_L3CACHE) {
    const uint32_t K = VX_DCR_MPM_CLASS_L3CACHE;
    sum_reps(K, "l3.reads", VX_CSR_MPM_L3CACHE_READS, nc);   sum_reps(K, "l3.writes", VX_CSR_MPM_L3CACHE_WRITES, nc);
    sum_reps(K, "l3.miss_r", VX_CSR_MPM_L3CACHE_MISS_R, nc); sum_reps(K, "l3.miss_w", VX_CSR_MPM_L3CACHE_MISS_W, nc);
    sum_reps(K, "l3.evicts", VX_CSR_MPM_L3CACHE_EVICTS, nc); sum_reps(K, "l3.bank_st", VX_CSR_MPM_L3CACHE_BANK_ST, nc);
    sum_reps(K, "l3.mshr_st", VX_CSR_MPM_L3CACHE_MSHR_ST, nc);
  }
  {
    const uint32_t K = VX_DCR_MPM_CLASS_MEM;
    if (isa & VX_ISA_EXT_LMEM) {
      sum_cores(K, "lmem.reads", VX_CSR_MPM_LMEM_READS); sum_cores(K, "lmem.writes", VX_CSR_MPM_LMEM_WRITES);
      sum_cores(K, "lmem.bank_st", VX_CSR_MPM_LMEM_BANK_ST);
    }
    sum_cores(K, "coalescer.misses", VX_CSR_MPM_COALESCER_MISS);
    sum_reps(K, "mem.reads", VX_CSR_MPM_MEM_READS, nc);   sum_reps(K, "mem.writes", VX_CSR_MPM_MEM_WRITES, nc);
    sum_reps(K, "mem.lat", VX_CSR_MPM_MEM_LT, nc);        sum_reps(K, "mem.bank_st", VX_CSR_MPM_MEM_BANK_ST, nc);
  }
  if (isa & VX_ISA_EXT_TCU) {
    const uint32_t K = VX_DCR_MPM_CLASS_TCU;
    sum_cores(K, "tcu.tbuf_stalls", VX_CSR_MPM_TCU_TBUF_STALLS); sum_cores(K, "tcu.tbuf_cache_hits", VX_CSR_MPM_TCU_TBUF_CACHE_HITS);
    sum_cores(K, "tcu.lmem_reads", VX_CSR_MPM_TCU_LMEM_READS);
  }
  if (isa & VX_ISA_EXT_DXA) {
    const uint32_t K = VX_DCR_MPM_CLASS_DXA;
    sum_reps(K, "dxa.transfers", VX_CSR_MPM_DXA_TRANSFERS, cpc);     sum_reps(K, "dxa.gmem_reads", VX_CSR_MPM_DXA_GMEM_READS, cpc);
    sum_reps(K, "dxa.gmem_dedup", VX_CSR_MPM_DXA_GMEM_DEDUP, cpc);   sum_reps(K, "dxa.lmem_writes", VX_CSR_MPM_DXA_LMEM_WRITES, cpc);
    sum_reps(K, "dxa.gmem_lt", VX_CSR_MPM_DXA_GMEM_LT, cpc);         sum_reps(K, "dxa.noslot_stalls", VX_CSR_MPM_DXA_NOSLOT_STALLS, cpc);
  }
  // ── Counters of the DTCU / DSE Vortex tree (branch dtcu): each group is read only when the build's VX_types.h
  // defines it, so other trees get the record above unchanged. The set and the scopes are those of the vortex_dse
  // harness (capture_launch_stats in vortex_dse/host/host_run.h, printed there as [MOTI_CNT]). Groups that the
  // hardware resets separately have their own name prefix (the restart decision above is taken per prefix).
#ifdef VX_CSR_MPM_STACK_STORES
  sum_cores(C, "core.stack_stores", VX_CSR_MPM_STACK_STORES);
  for (uint32_t c = 0; c < nc; ++c) {   // per core: the harness reports core 0 alone and loads_c<i> / load_lt_c<i>
    const std::string k = "_c" + std::to_string(c);
    S.v.push_back({"core.loads" + k, q(C, VX_CSR_MPM_LOADS, c)});
    S.v.push_back({"core.load_lt" + k, q(C, VX_CSR_MPM_LOAD_LT, c)});
    S.v.push_back({"core.stores" + k, q(C, VX_CSR_MPM_STORES, c)});
  }
#endif
#ifdef VX_CSR_MPM_L2CACHE_WRITE_NOFETCH
  if (isa & VX_ISA_EXT_L2CACHE) sum_reps(VX_DCR_MPM_CLASS_L2CACHE, "l2.write_nofetch", VX_CSR_MPM_L2CACHE_WRITE_NOFETCH, cpc);
#endif
#ifdef VX_CSR_MPM_L2CACHE_PIPE_CAP
  if (isa & VX_ISA_EXT_L2CACHE) {
    const uint32_t K = VX_DCR_MPM_CLASS_L2CACHE;
    sum_reps(K, "l2pipe.cap", VX_CSR_MPM_L2CACHE_PIPE_CAP, cpc); sum_reps(K, "l2pipe.head", VX_CSR_MPM_L2CACHE_PIPE_HEAD, cpc);
    sum_reps(K, "l2pipe.slot", VX_CSR_MPM_L2CACHE_PIPE_SLOT, cpc);
  }
#endif
#if defined(VX_DCR_MPM_CLASS_L2RQ) && defined(VX_CSR_MPM_L2RQ_GRANT_CORE)
  if (isa & VX_ISA_EXT_L2CACHE) {   // L2 requests per requester: four consecutive CSRs per group (core, dxa, dtcuc, dtcus)
    static const char *const who[4] = {"core", "dxa", "dtcuc", "dtcus"};
    const struct { const char *name; uint32_t csr; } groups[] = {
        {"grant", VX_CSR_MPM_L2RQ_GRANT_CORE}, {"lostc", VX_CSR_MPM_L2RQ_LOSTC_CORE}, {"loste", VX_CSR_MPM_L2RQ_LOSTE_CORE},
        {"block", VX_CSR_MPM_L2RQ_BLOCK_CORE}, {"miss", VX_CSR_MPM_L2RQ_MISS_CORE}, {"xevict", VX_CSR_MPM_L2RQ_XEVICT_CORE},
        {"evicted", VX_CSR_MPM_L2RQ_EVICTED_CORE}};
    for (const auto &g : groups)
      for (uint32_t r = 0; r < 4; ++r)
        sum_reps(VX_DCR_MPM_CLASS_L2RQ, (std::string("l2rq.") + g.name + "_" + who[r]).c_str(), g.csr + r, cpc);
  }
#endif
#ifdef VX_CSR_MPM_DCACHE_ARB_GRANT_CORE
  if (isa & VX_ISA_EXT_DCACHE) {   // socket scope: the dcache port arbiter (core vs DTCU), the DTCU store arbiter, the L2 crossbar ports
    const uint32_t K = VX_DCR_MPM_CLASS_DCACHE;
    const struct { const char *name; uint32_t csr; } socket[] = {
        {"dcarb.grant_core", VX_CSR_MPM_DCACHE_ARB_GRANT_CORE}, {"dcarb.grant_dtcu", VX_CSR_MPM_DCACHE_ARB_GRANT_DTCU},
        {"dcarb.lost_core", VX_CSR_MPM_DCACHE_ARB_LOST_CORE},   {"dcarb.lost_dtcu", VX_CSR_MPM_DCACHE_ARB_LOST_DTCU},
        {"dcarb.block_core", VX_CSR_MPM_DCACHE_ARB_BLOCK_CORE}, {"dcarb.block_dtcu", VX_CSR_MPM_DCACHE_ARB_BLOCK_DTCU},
        {"dsarb.grant", VX_CSR_MPM_DCACHE_DSARB_GRANT}, {"dsarb.lost", VX_CSR_MPM_DCACHE_DSARB_LOST}, {"dsarb.block", VX_CSR_MPM_DCACHE_DSARB_BLOCK},
        {"dcdtcu.reads", VX_CSR_MPM_DCACHE_DTCU_READS}, {"dcdtcu.writes", VX_CSR_MPM_DCACHE_DTCU_WRITES},
        {"dcdtcu.miss_r", VX_CSR_MPM_DCACHE_DTCU_MISS_R}, {"dcdtcu.miss_w", VX_CSR_MPM_DCACHE_DTCU_MISS_W},
        {"l2xbar.grant_p0", VX_CSR_MPM_DCACHE_L2XBAR_GRANT_P0}, {"l2xbar.grant_p1", VX_CSR_MPM_DCACHE_L2XBAR_GRANT_P0 + 1},
        {"l2xbar.lost_p0", VX_CSR_MPM_DCACHE_L2XBAR_LOST_P0},   {"l2xbar.lost_p1", VX_CSR_MPM_DCACHE_L2XBAR_LOST_P0 + 1},
        {"l2xbar.full_p0", VX_CSR_MPM_DCACHE_L2XBAR_FULL_P0},   {"l2xbar.full_p1", VX_CSR_MPM_DCACHE_L2XBAR_FULL_P0 + 1}};
    for (const auto &x : socket) sum_reps(K, x.name, x.csr, ss);
  }
#endif
#ifdef VX_CSR_MPM_DXA_STORES
  if (isa & VX_ISA_EXT_DXA) {
    const uint32_t K = VX_DCR_MPM_CLASS_DXA;
    sum_reps(K, "dxa.gmem_writes", VX_CSR_MPM_DXA_GMEM_WRITES, cpc); sum_reps(K, "dxa.lmem_reads", VX_CSR_MPM_DXA_LMEM_READS, cpc);
    sum_reps(K, "dxa.stores", VX_CSR_MPM_DXA_STORES, cpc);           sum_reps(K, "dxa.store_lt", VX_CSR_MPM_DXA_STORE_LT, cpc);
    sum_reps(K, "dxa.busy", VX_CSR_MPM_DXA_BUSY, cpc);               sum_reps(K, "dxa.load_qwait", VX_CSR_MPM_DXA_LOAD_QWAIT, cpc);
    sum_reps(K, "dxa.store_qwait", VX_CSR_MPM_DXA_STORE_QWAIT, cpc);
  }
#endif
#if defined(VX_CSR_MPM_DTCU_OP_REQS) && defined(VX_DCR_MPM_CLASS_DTCU_SOCKET) && defined(VX_DCR_MPM_CLASS_DTCU_CLUSTER)
  {   // the decoupled tensor units: one per socket (dtcus.*) and one per cluster (dtcuc.*)
    const struct { const char *name; uint32_t csr; } ctr[] = {
        {"op_reqs", VX_CSR_MPM_DTCU_OP_REQS}, {"out_reqs", VX_CSR_MPM_DTCU_OUT_REQS}, {"compute", VX_CSR_MPM_DTCU_COMPUTE},
        {"next_k_load_stall", VX_CSR_MPM_DTCU_NEXT_K_LOAD_STALL}, {"tma_mem_wait", VX_CSR_MPM_DTCU_TMA_MEM_WAIT},
        {"tma_buf_starve", VX_CSR_MPM_DTCU_TMA_BUF_STARVE}, {"tma_op_fill", VX_CSR_MPM_DTCU_TMA_OP_FILL},
        {"tma_addrgen", VX_CSR_MPM_DTCU_TMA_ADDRGEN}, {"tma_store_issue_stall", VX_CSR_MPM_DTCU_TMA_STORE_ISSUE_STALL},
        {"store_drain", VX_CSR_MPM_DTCU_STORE_DRAIN}, {"smem_read_model", VX_CSR_MPM_DTCU_SMEM_READ_MODEL},
        {"next_tile_load_stall", VX_CSR_MPM_DTCU_NEXT_TILE_LOAD_STALL}, {"prev_tile_store_stall", VX_CSR_MPM_DTCU_PREV_TILE_STORE_STALL},
        {"desc_wait", VX_CSR_MPM_DTCU_DESC_WAIT}, {"busy", VX_CSR_MPM_DTCU_BUSY}, {"tma_acc_init", VX_CSR_MPM_DTCU_TMA_ACC_INIT},
        {"instr_tcu", VX_CSR_MPM_DTCU_INSTR_TCU}, {"tma_win_full", VX_CSR_MPM_DTCU_TMA_WIN_FULL},
        {"tma_done_block", VX_CSR_MPM_DTCU_TMA_DONE_BLOCK}, {"tma_port_block", VX_CSR_MPM_DTCU_TMA_PORT_BLOCK},
        {"tma_tail_wait", VX_CSR_MPM_DTCU_TMA_TAIL_WAIT}, {"tma_fill_backlog", VX_CSR_MPM_DTCU_TMA_FILL_BACKLOG},
        {"tma_lat_sum", VX_CSR_MPM_DTCU_TMA_LAT_SUM}, {"tma_k0_lat_sum", VX_CSR_MPM_DTCU_TMA_K0_LAT_SUM},
        {"pf_reqs", VX_CSR_MPM_DTCU_PF_REQS}, {"pf_dropped", VX_CSR_MPM_DTCU_PF_DROPPED}, {"pf_lat_sum", VX_CSR_MPM_DTCU_PF_LAT_SUM},
        {"done_pend", VX_CSR_MPM_DTCU_DONE_PEND}, {"acc_overlap", VX_CSR_MPM_DTCU_ACC_OVERLAP}};
    const struct { const char *prefix; uint32_t cls; uint64_t group; } scope[] = {
        {"dtcus.", VX_DCR_MPM_CLASS_DTCU_SOCKET, ss}, {"dtcuc.", VX_DCR_MPM_CLASS_DTCU_CLUSTER, cpc}};
    for (const auto &sc : scope) {
      uint64_t busy_max = 0, active = 0;
      for (uint64_t c = 0; c < nc; c += sc.group) {
        const uint64_t b = q(sc.cls, VX_CSR_MPM_DTCU_BUSY, (uint32_t)c);
        busy_max = std::max(busy_max, b); active += b > 0;
      }
      for (const auto &x : ctr) sum_reps(sc.cls, (std::string(sc.prefix) + x.name).c_str(), x.csr, sc.group);
      S.v.push_back({std::string(sc.prefix) + "busy_max", busy_max});
      S.v.push_back({std::string(sc.prefix) + "active", active});
    }
  }
#endif
}
static CupbopPerfSnap g_cupbop_perf_pre;
static void cupbop_perf_pre(DeviceContext *DC) {
  if (cupbop_perf_json_on()) cupbop_perf_snap(DC->device(), g_cupbop_perf_pre);
}
static std::string cupbop_json_str(const std::string &x) {
  std::string o = "\"";
  for (char ch : x) {
    if (ch == '"' || ch == '\\') { o += '\\'; o += ch; }
    else if ((unsigned char)ch < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", ch); o += b; }
    else o += ch;
  }
  return o + "\"";
}
static void cupbop_perf_post(DeviceContext *DC, const std::string &kernel, int kernel_idx, int schedule,
                             const uint32_t grid[3], const uint32_t block[3], uint32_t ndim, uint32_t lmem,
                             const dim3 &cgrid, const dim3 &cblock, size_t dyn_smem, const dim3 &cluster = dim3(1,1,1)) {
  const char *pk = getenv("CUPBOP_PERF_KERNEL_FILE");
  if (!pk || !*pk) return;
  FILE *pf = fopen(pk, "a");
  if (!pf) { perror("CUPBOP_PERF_KERNEL_FILE"); return; }
  if (!cupbop_perf_json_on()) { vx_dump_perf(DC->device(), pf); fclose(pf); return; }   // CUPBOP_PERF_KERNEL_FORMAT=text
  static uint64_t launch_no = 0, last_service = 0;
  static std::map<std::string, char> mode;   // sticky per counter: 'r' once seen restarting
  CupbopPerfSnap post;
  cupbop_perf_snap(DC->device(), post);
  const CupbopPerfSnap &pre = g_cupbop_perf_pre;
  std::map<std::string, uint64_t> prev;
  for (auto &kv : pre.v) prev[kv.first] = kv.second;
  // core.cycles: the maximum of the per-core deltas (the cores run the whole launch; vx_dump_perf's max)
  int64_t cyc_delta = 0;
  for (size_t c = 0; c < post.cyc.size(); ++c)
    cyc_delta = std::max<int64_t>(cyc_delta, (int64_t)post.cyc[c] - (int64_t)(c < pre.cyc.size() ? pre.cyc[c] : 0));
  std::string raw = "{", dl = "{", md = "{", val = "{";
  bool first = true;
  for (auto &kv : post.v) {
    const std::string &n = kv.first;
    const uint64_t r = kv.second, p = prev.count(n) ? prev[n] : 0;
    int64_t d = (int64_t)r - (int64_t)p;
    if (n == "core.cycles") d = cyc_delta;
    // a cache / memory / LMEM / TCU / DXA counter restarts with its whole class (one Cache::PerfStats, LocalMem, ...
    // reset in SimX v3.0), so one drop marks the class; core.* counters are decided one by one (v3.0 restarts only
    // core.stall_opds)
    const std::string grp = n.compare(0, 5, "core.") == 0 ? n : n.substr(0, n.find('.')) + ".*";
    char &m = mode[grp];
    if (r < p) m = 'r';
    const char mm = m == 'r' ? 'r' : (p == 0 ? '0' : 'c');
    const int64_t v = mm == 'r' ? (int64_t)r : d;
    const std::string sep = first ? "" : ",", key = cupbop_json_str(n) + ":";
    raw += sep + key + std::to_string(r); dl += sep + key + std::to_string(d);
    md += sep + key + "\"" + std::string(1, mm) + "\""; val += sep + key + std::to_string(v);
    first = false;
  }
  raw += "}"; dl += "}"; md += "}"; val += "}";
  auto arr = [](const std::vector<uint64_t> &a, const std::vector<uint64_t> *b) {
    std::string o = "[";
    for (size_t i = 0; i < a.size(); ++i)
      o += (i ? "," : "") + std::to_string(b ? (int64_t)a[i] - (int64_t)(i < b->size() ? (*b)[i] : 0) : (int64_t)a[i]);
    return o + "]";
  };
  auto d3 = [](const uint32_t *x) { return "[" + std::to_string(x[0]) + "," + std::to_string(x[1]) + "," + std::to_string(x[2]) + "]"; };
  const uint32_t cg[3] = {cgrid.x, cgrid.y, cgrid.z}, cb[3] = {cblock.x, cblock.y, cblock.z};
  const uint32_t cd[3] = {cluster.x, cluster.y, cluster.z};
  std::string line = "{\"v\":1,\"pid\":" + std::to_string((long)getpid()) + ",\"launch\":" + std::to_string(launch_no) +
      ",\"kernel\":" + cupbop_json_str(kernel) + ",\"kernel_idx\":" + std::to_string(kernel_idx) +
      ",\"sched\":" + std::to_string(schedule) + ",\"ndim\":" + std::to_string(ndim) + ",\"grid\":" + d3(grid) +
      ",\"block\":" + d3(block) + ",\"cuda_grid\":" + d3(cg) + ",\"cuda_block\":" + d3(cb) + ",\"cluster\":" + d3(cd) +
      ",\"lmem\":" + std::to_string(lmem) + ",\"dyn_smem\":" + std::to_string(dyn_smem) +
      ",\"service_launches\":" + std::to_string(g_cupbop_service_launches - last_service) +
      ",\"cycles\":" + std::to_string(cyc_delta) +
      ",\"per_core\":{\"cycles\":" + arr(post.cyc, nullptr) + ",\"instrs\":" + arr(post.ins, nullptr) +
      ",\"cycles_delta\":" + arr(post.cyc, &pre.cyc) + ",\"instrs_delta\":" + arr(post.ins, &pre.ins) + "}" +
      ",\"raw\":" + raw + ",\"delta\":" + dl + ",\"mode\":" + md + ",\"val\":" + val + "}\n";
  fputs(line.c_str(), pf);
  fclose(pf);
  ++launch_no;
  last_service = g_cupbop_service_launches;
}
// service: a service launch (kernel_idx -1 / -2), which goes to cupbop_service_main when the module has it
static cudaError_t cupbop_launch_blob(DeviceContext *DC, const void *blob, size_t size, uint32_t ndim,
                               const uint32_t grid[3], const uint32_t block[3], uint32_t lmem_bytes,
                               bool service = false, dim3 cluster = dim3(1,1,1), uint32_t tmem_cols = 0) {
  vx_launch_info_t li = {};
  li.struct_size = sizeof(li);
  li.kernel      = service ? DC->service_kernel() : DC->kernel();
  if (service) ++g_cupbop_service_launches;
  li.args_host   = blob;
  li.args_size   = size;
  li.ndim        = ndim;
  for (int i = 0; i < 3; ++i) { li.grid_dim[i] = grid[i]; li.block_dim[i] = block[i];  }
  li.cluster_dim[0] = cluster.x;
  li.cluster_dim[1] = cluster.y;
  li.cluster_dim[2] = cluster.z;
#ifdef VX_CFG_TCU_TMEM_COLUMN_ENABLE
  li.tmem_cols = tmem_cols;
#endif
  li.lmem_size   = lmem_bytes;
  vx_event_h ev = nullptr;
  vx_result_t result = vx_enqueue_launch(DC->queue(), &li, 0, nullptr, &ev);
  if (result != VX_SUCCESS) return DC->launch_result(result);
  result = vx_event_wait_value(ev, 1, VX_TIMEOUT_INFINITE);
  vx_event_release(ev);
  return DC->launch_result(result);
}
// CUPBOP_CTA_LOOP (compilation/KernelTranslation/src/cta_loop.cpp): a kernel translated with the block loop reads context words
// no device code reads otherwise: printf_buffer (its low word: this launch loops) and, for the chunk form,
// printf_buffer_position, printf_buffer_capacity, work_dim. dims: mask of the grid dimensions the loop walks, inner: the
// innermost one. The other dimensions stay in the launched grid.
//   CUPBOP_CTA_K=<k>      about k blocks per hardware CTA. 0 or unset: persistent (what fits the cores at once)
//   CUPBOP_CTA_WAVES=<m>  persistent: m times what fits the cores at once (default 1)
//   CUPBOP_CTA_MIN_TRIPS=<t>  a launch loops when it has at least t blocks per hardware CTA (default 2)
//   chunk (translated with CUPBOP_CTA_LOOP_CHUNK=1, measurement): a hardware CTA runs neighbouring blocks, not a cyclic walk
//   linear (cta_linear, several looped dimensions): the looped dimensions are one index; the launch has H hardware CTAs on
//   `inner` and 1 on the other looped dimensions, H = what fits divided by the extent of the dimensions that are not looped
//   (README 8.15: the per-dimension split gave a 5 x 5 grid 5 CTAs where 8 fit)
static uint32_t cupbop_env_u32(const char *name, uint32_t dflt) {
  const char *e = getenv(name);
  return e && *e ? (uint32_t)strtoul(e, nullptr, 10) : dflt;
}
static void cupbop_cta_loop_launch(kernel_arg_t *ka, uint32_t dims, uint32_t inner, bool chunk, bool linear, uint32_t grid[3],
                                   const uint32_t block[3], uint32_t lmem) {
  const uint64_t cg[3] = {ka->ctx.num_groups[0], ka->ctx.num_groups[1], ka->ctx.num_groups[2]};
  const uint64_t blocks = cg[0] * cg[1] * cg[2];
  const uint64_t nt = CUPBOP_EFF_NUM_THREADS(), nw = CUPBOP_EFF_NUM_WARPS();
  const uint64_t cta_warps = ((uint64_t)block[0] * block[1] * block[2] + nt - 1) / nt;
  uint64_t per_core = cta_warps ? nw / cta_warps : 1;
  if (lmem) {   // the dispatcher's slots: LMEM capacity / stride (cta_dispatcher.cpp usable_slots)
    uint64_t cap = 0;
    if (vx_dev_caps(DeviceContext::instance()->device(), VX_CAPS_LOCAL_MEM_SIZE, &cap) == 0 && cap)
      per_core = std::min<uint64_t>(per_core, cap / (((uint64_t)lmem + 63) & ~63ull));
  }
  per_core = std::max<uint64_t>(per_core, 1);
  const char *ncs = getenv("VX_RT_NUM_CORES");
  const uint64_t nc = ncs && atoi(ncs) > 0 && (uint64_t)atoi(ncs) < NUM_CORES_VX ? (uint64_t)atoi(ncs) : NUM_CORES_VX;
  const uint64_t resident = per_core * nc;
  const uint32_t k = cupbop_env_u32("CUPBOP_CTA_K", 0);
  const uint64_t target = k ? std::max<uint64_t>((blocks + k - 1) / k, resident) : resident * std::max<uint32_t>(cupbop_env_u32("CUPBOP_CTA_WAVES", 1), 1);
  uint32_t *w = &ka->ctx.cluster_shape;   // CTA-loop geometry overlays cluster_shape, cluster_stride, work_dim
  w[0] = w[1] = w[2] = 0;
  ka->ctx.cluster_barriers = 0;                 // its low word: 1 = this launch loops
  if (target * cupbop_env_u32("CUPBOP_CTA_MIN_TRIPS", 2) > blocks) return;   // the old code, the grid as launched
  ka->ctx.cluster_barriers = 1;
  if (linear && !chunk) {
    uint64_t looped = 1, other = 1;
    for (int d = 0; d < 3; ++d) (dims >> d & 1 ? looped : other) *= cg[d];
    const uint64_t H = other >= target ? 1 : std::min<uint64_t>(looped, std::max<uint64_t>(target / other, 1));
    for (int d = 0; d < 3; ++d) grid[d] = (uint32_t)(dims >> d & 1 ? (d == (int)inner ? H : 1) : cg[d]);
    DBG_PRINT("cta_loop: blocks=%lu resident=%lu target=%lu linear hw grid=(%u,%u,%u)\n", (unsigned long)blocks, (unsigned long)resident,
              (unsigned long)target, grid[0], grid[1], grid[2]);
    return;
  }
  int order[3], n = 0;
  order[n++] = (int)inner;
  for (int d = 2; d >= 0; --d)
    if ((dims >> d & 1) && d != (int)inner) order[n++] = d;
  uint64_t hw[3] = {cg[0], cg[1], cg[2]};
  for (int i = 0; i < n; ++i) {
    const int d = order[i];
    const uint64_t other = hw[0] * hw[1] * hw[2] / hw[d];
    if (other >= target) { hw[d] = 1; continue; }
    hw[d] = std::max<uint64_t>(std::min(cg[d], target / other), 1);
    break;
  }
  for (int d = 0; d < 3; ++d) {
    grid[d] = (uint32_t)hw[d];
    if (chunk && hw[d] != cg[d]) w[d] = (uint32_t)((cg[d] + hw[d] - 1) / hw[d]);
    if (chunk && hw[d] != cg[d]) grid[d] = (uint32_t)((cg[d] + w[d] - 1) / w[d]);
  }
  DBG_PRINT("cta_loop: blocks=%lu resident=%lu target=%lu hw grid=(%u,%u,%u) k=(%u,%u,%u)\n", (unsigned long)blocks, (unsigned long)resident,
            (unsigned long)target, grid[0], grid[1], grid[2], w[0], w[1], w[2]);
}
// Service launch (grid 1, block 1): kernel_idx -1 or -2 with the op list after the header.
static void cupbop_service_launch(DeviceContext *DC, int kind, const std::vector<uint64_t> &list) {
  std::vector<uint8_t> blob(sizeof(kernel_arg_t) + list.size() * sizeof(uint64_t), 0);
  auto *ka = (kernel_arg_t *)blob.data();
  ka->kernel_idx = kind;
  ka->num_args = 0;
  memcpy(ka->args, list.data(), list.size() * sizeof(uint64_t));
  uint32_t one[3] = {1, 1, 1};
  RT_CHECK(cupbop_launch_blob(DC, blob.data(), blob.size(), 1, one, one, 0, true));
}
// Read device memory that lives inside the module image (BSS / __device__ vars):
// the service kernel copies each range into a host-visible staging buffer.
static void cupbop_read_device_ranges(DeviceContext *DC, const std::vector<std::pair<uint64_t, size_t>> &ranges,
                                      const std::vector<void *> &dsts) {
  if (ranges.empty()) return;
  size_t total = 0;
  for (auto &r : ranges) total += (r.second + 7) & ~size_t(7);
  static uint64_t staging_addr = 0; static size_t staging_cap = 0;
  if (total > staging_cap) {
    if (staging_addr) DC->dev_mem_free((void *)staging_addr);
    DC->dev_mem_alloc((int)total, VX_MEM_READ_WRITE, &staging_addr);
    staging_cap = total;
  }
  std::vector<uint64_t> list; list.push_back(ranges.size());
  uint64_t off = 0;
  for (auto &r : ranges) { list.push_back(staging_addr + off); list.push_back(r.first); list.push_back(r.second); off += (r.second + 7) & ~size_t(7); }
  cupbop_service_launch(DC, -2, list);
  std::vector<uint8_t> host(total);
  DC->copy_from_dev(staging_addr, host.data(), (int)total);
  off = 0;
  for (size_t i = 0; i < ranges.size(); ++i) { memcpy(dsts[i], host.data() + off, ranges[i].second); off += (ranges[i].second + 7) & ~size_t(7); }
}

// ─── Vortex libraries on this runtime's device (libvxblas, Vortex sw/blas) ───────────────────────────────────────────────
// A library with kernels of its own (its own module, at its own address) shares this runtime's device, memory and queue:
// cupbopVortexContext hands over the device and queue handles, cupbopVortexLaunch runs one vx_launch_info_t on that queue
// to completion and writes the same CUPBOP_PERF_KERNEL_FILE record as a kernel launched here (kernel_idx -3, the record's
// "kernel" = name). Nothing else of the runtime is involved: a program that calls neither runs as before.
extern "C" int cupbopVortexContext(void **device, void **queue) {
  auto DC = DeviceContext::instance();
  if (device) *device = DC->device();
  if (queue) *queue = DC->queue();
  return DC->device() && DC->queue() ? 0 : 1;
}

extern "C" int cupbopVortexLaunch(const void *launch_info, const char *name) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  auto DC = DeviceContext::instance();
  const vx_launch_info_t *li = static_cast<const vx_launch_info_t *>(launch_info);
  if (!li || !li->kernel) return 1;
  cupbop_perf_pre(DC);
  vx_event_h ev = nullptr;
  if ((int)vx_enqueue_launch(DC->queue(), li, 0, nullptr, &ev) != 0) return 1;
  const int rc = (int)vx_event_wait_value(ev, 1, VX_TIMEOUT_INFINITE);
  vx_event_release(ev);
  if (rc != 0) return rc;
  const dim3 grid(li->grid_dim[0], li->grid_dim[1], li->grid_dim[2]), block(li->block_dim[0], li->block_dim[1], li->block_dim[2]);
  cupbop_perf_post(DC, name ? name : "library", -3, 0, li->grid_dim, li->block_dim, li->ndim, li->lmem_size, grid, block, 0);
  return 0;
}


extern "C" {

cudaError_t cudaGetDevice(int *devPtr) { 
  *devPtr = 0;
  return cudaSuccess;
}

const char *cudaGetErrorName(cudaError_t error) { 
  return "SUCCESS\n";
}

cudaError_t cudaDeviceReset(void) { 
  scheduler_uninit(); 
  return cudaSuccess;
}

cudaError_t cudaDeviceSynchronize(void) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  if (DeviceContext::instance()->device_lost()) return cudaErrorLaunchFailure;
  cuSynchronizeBarrier(); 
  return cudaSuccess;
}

cudaError_t cudaThreadSynchronize(void) { 
  cuSynchronizeBarrier(); 
  return cudaSuccess;
}

cudaError_t cudaFreeHost(void *devPtr) { 
  free(devPtr);
  return cudaSuccess;
}

cudaError_t cudaMalloc(void **devPtr, size_t size) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  auto DC = DeviceContext::instance();
  uint64_t mem_addr;  
  // RT_CHECK(vx_mem_alloc(DC->device(), size, VX_MEM_TYPE_GLOBAL, &mem_addr));
  // RT_CHECK(vx_mem_alloc(DC->device(), size, VX_MEM_READ_WRITE, (void** )&mem_addr));
  DC->dev_mem_alloc(size, VX_MEM_READ_WRITE, &mem_addr);
  
  DBG_PRINT("cudaMalloc: size=%ld, mem_addr=%p\n", size, mem_addr);
  *devPtr = (void*)mem_addr;
   return cudaSuccess;
}

cudaError_t cudaFree(void *devPtr) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  auto DC = DeviceContext::instance(); 
  uint64_t mem_addr = (uint64_t)devPtr;  
  dxa_tensor_maps.erase(mem_addr);
  // vx_mem_free(DC->device(), mem_addr);
  DC->dev_mem_free(devPtr);
  
  DBG_PRINT("cudaFree: mem_addr=%lu\n", mem_addr);
  return cudaSuccess;
}

cudaError_t cudaMemset(void *devPtr, int value, size_t count) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  void* tmp_ptr;
  tmp_ptr = (void *) malloc(count);
  memset(tmp_ptr, value, count);

  auto DC = DeviceContext::instance();
  auto staging_buf = DC->staging_alloc(count);
  auto host_ptr = staging_buf.data();

  memcpy((char *)host_ptr, tmp_ptr, count);
  uint64_t mem_addr = (uint64_t)devPtr;
  // RT_CHECK(vx_copy_to_dev(DC->device(), mem_addr, host_ptr, count));
  DC->copy_to_dev(mem_addr, host_ptr, count);
  
  DBG_PRINT("cudaMemset: value=%d, dst=%lu, count=%ld\n", value, mem_addr, count);
  free(tmp_ptr);
  return cudaSuccess;
}

// cudaError_t cudaMemset(void *devPtr, int value, size_t count) {
//   auto DC = DeviceContext::instance();
//   auto staging_buf = DC->staging_alloc(count);
//   auto host_ptr = staging_buf.data();

//   // 정수 단위로 4바이트 정렬된 메모리에만 동작하는 memset 대체
//   if (count % sizeof(int) != 0) {
//     printf("cudaMemset: count (%lu) is not aligned to sizeof(int)\n", count);
//     return cudaErrorInvalidValue;
//   }

//   size_t num_ints = count / sizeof(int);
//   for (size_t i = 0; i < num_ints; ++i) {
//     host_ptr[i] = value;
//   }

//   uint64_t mem_addr = (uint64_t)devPtr;
//   DC->copy_to_dev(mem_addr, host_ptr, count);

//   printf("cudaMemset: int_value=%d, dst=%lu, count=%lu\n", value, mem_addr, count);
//   return cudaSuccess;
// }

cudaError_t cudaMemcpy(void *dst, const void *src, size_t count, cudaMemcpyKind kind) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  int vx_err; 
  if (kind == cudaMemcpyHostToHost) {
    memcpy(dst, src, count);
  } else if (kind == cudaMemcpyDeviceToHost) {
    auto DC = DeviceContext::instance();
    auto staging_buf = DC->staging_alloc(count);
    auto host_ptr = staging_buf.data();
    uint64_t mem_addr = (uint64_t)src;
    //  RT_CHECK(vx_copy_from_dev(DC->device(), host_ptr, mem_addr, count));
    DC->copy_from_dev(mem_addr, host_ptr, count);
    memcpy(dst, (char*)host_ptr, count);
    DBG_PRINT("cudamemcpyDeviceToHost: src=%lu, dst=%p, count=%ld\n", mem_addr, dst, count);
  } else if (kind == cudaMemcpyHostToDevice) {
    auto DC = DeviceContext::instance();
    auto staging_buf = DC->staging_alloc(count);
    auto host_ptr = staging_buf.data();
    memcpy((char *)host_ptr, src, count);
    uint64_t mem_addr = (uint64_t)dst;
    DBG_PRINT("(memcpy_) host_ptr value: %d %d, addr: %ld\n", *(char *)src, *(char *)host_ptr, host_ptr);
    // RT_CHECK(vx_copy_to_dev(DC->device(), mem_addr, host_ptr, count));
    DC->copy_to_dev(mem_addr, host_ptr, count);

    DBG_PRINT("cudaMemcpyHostToDevice: src=%p, dst=%lu, count=%ld\n", src, mem_addr, count);
  } else if (kind == cudaMemcpyDeviceToDevice) {
    auto DC = DeviceContext::instance();
    auto staging_buf = DC->staging_alloc(count);
    auto host_ptr = staging_buf.data();
    uint64_t mem_src_addr = (uint64_t)src;
    // RT_CHECK(vx_copy_from_dev(DC->device(), host_ptr, mem_src_addr, count));
    DC->copy_from_dev(mem_src_addr, host_ptr, count);
    RT_CHECK(vx_ready_wait(DC->device(), 1000));
    uint64_t mem_dst_addr = (uint64_t)dst;
    // RT_CHECK(vx_copy_to_dev(DC->device(), mem_dst_addr, host_ptr, count));
    DC->copy_to_dev(mem_dst_addr, host_ptr, count);
    
    DBG_PRINT("cudaMemcpyDeviceToDevice: src=%lu, dst=%lu, count=%ld\n", mem_src_addr, mem_dst_addr, count);
  } else if (kind == cudaMemcpyDefault) {
    std::abort(); // not supported!
  }
  return cudaSuccess;
}


cudaError_t cudaMemcpyFromSymbol(void *dst, 
                                 const void *symbol, 
                                 size_t count, 
                                 size_t offset, 
                                 cudaMemcpyKind kind) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);

// 2026 Feb 26, Currently not working!!!
    if (kind != cudaMemcpyDeviceToHost) {
        return cudaErrorInvalidValue;
    }

    std::string symbolName((char*)symbol);
    DBG_PRINT("cudaMemcpyFromSymbol: Looking for symbol '%s'\n", symbolName.c_str());

    std::fstream readfile;
    readfile.open("lookup_global_symbols.txt", std::ios::in);
    if (!readfile.is_open()) {
        printf("Error: Could not open lookup_global_symbols.txt\n");
        return cudaErrorFileNotFound;
    }

    std::string symbol_addr_str;
    std::string symbol_type_tmp;
    std::string symbol_name_tmp;
    uint64_t device_symbol_address = 0;
    bool found = false;

    while(readfile >> symbol_addr_str) {
        readfile >> symbol_type_tmp;
        std::getline(readfile, symbol_name_tmp);
        if (!symbol_name_tmp.empty() && symbol_name_tmp[0] == ' ') {
            symbol_name_tmp = symbol_name_tmp.substr(1);
        }

        if(symbolName == symbol_name_tmp) {
            device_symbol_address = std::stoull(symbol_addr_str, nullptr, 16);
            found = true;
            break;
        }
    }
    readfile.close();

    if (!found) {
        printf("Error: Symbol '%s' not found in lookup_global_symbols.txt\n", symbolName.c_str());
        return cudaErrorInvalidSymbol;
    }

    auto DC = DeviceContext::instance();
    uint64_t source_address = device_symbol_address + offset;

    DBG_PRINT("cudaMemcpyFromSymbol: Copying %zu bytes from device address 0x%llx to host address %p\n",
           count, source_address, dst);
    
    cupbop_read_device_ranges(DC, {{source_address, (size_t)count}}, {dst});

    return cudaSuccess;
}


cudaError_t cudaMemcpyToSymbol_host(void *dst, 
                                    const void *src, 
                                    size_t count,
                                    size_t offset, 
                                    cudaMemcpyKind kind,
                                    void *symbol) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
                                      
  assert(offset == 0 && "DO not support offset !=0\n");

  //symbol is a pointer to a string 
  //print the string that symbol points to
  DBG_PRINT("(CudaMemcpytoSymbol) symbol name: %s\n", symbol);

  // if vector length of symbol_name_vector == 0
  //printf("symbol_name_vector.size(): %lu\n", symbol_name_vector.size());
  if(symbol_name_vector.size() == 0)
  {
    // cast symbol to string
    std::string symbol_name((char*)symbol);
    //split the string by space
    std::string delimiter = " ";
    std::string token;
    size_t pos = 0;
    while ((pos = symbol_name.find(delimiter)) != std::string::npos) {
      token = symbol_name.substr(0, pos);
      symbol_name_vector.push_back(token);
      symbol_name.erase(0, pos + delimiter.length());
    }
  }

  //pop first element in symbol_name_vector
  std::string symbol_name_looking = symbol_name_vector[0];
  DBG_PRINT("symbol name looking: %s\n", symbol_name_looking);  
  
  //open file lookup_global_symbols.txt to read
  std::fstream readfile;
  readfile.open("lookup_global_symbols.txt", std::ios::in);
  std::string symbol_type_tmp;
  std::string symbol_name_tmp;
  std::string symbol_addr_tmp;
  
  //print src value
  DBG_PRINT("src value at initial memcpytosymbol, addr: %p\n", src);
  DBG_PRINT("src value at initial memcpytosymbol %f\n", *((float*)src+1));

  while(readfile >> symbol_addr_tmp)
  {
    readfile >> symbol_type_tmp;
    std::getline(readfile, symbol_name_tmp);
    symbol_name_tmp = symbol_name_tmp.substr(1, symbol_name_tmp.size()-1);  
  
    DBG_COUT("debug : " << symbol_name_looking << " vs " << symbol_name_tmp << std::endl);

    if(symbol_name_looking == symbol_name_tmp)
    {
      DBG_COUT("found the symbol name in the lookup file, it is " << symbol_name_looking << " with the address of " << symbol_addr_tmp << std::endl);
      readfile.close();
      symbol_name_vector.erase(symbol_name_vector.begin());
      break;
    }
  }

  int vx_err;
  //cast string(in hex) to uint64_t
  uint64_t symbol_addr = std::stoull(symbol_addr_tmp, nullptr, 16);

  // print symbol_addr_tmp, and compare it with dst
  DBG_PRINT("symbol_addr_tmp: %p, dst: %p\n", symbol_addr, dst);

  //NOTE: old approach — allocate staging device memory and copy host data there
  //auto DC = DeviceContext::instance();
  //uint64_t mem_addr;
  //DC->dev_mem_alloc(count, VX_MEM_READ_WRITE, &mem_addr);
  //auto staging_buf = DC->staging_alloc(count);
  //auto host_ptr = staging_buf.data();
  //memcpy((char *)host_ptr, src, count);
  //DC->copy_to_dev(mem_addr, host_ptr, count);
  //memcpy_symbol_single.push_back(std::stoull(symbol_addr_tmp, nullptr, 16));
  //memcpy_symbol_single.push_back((uint64_t)mem_addr);
  //memcpy_symbol_single.push_back((uint64_t)count);
  //memcpy_symbol_single.push_back((uint64_t)offset);
  //memcpy_symbol.push_back(memcpy_symbol_single);
  //memcpy_symbol_single.clear();

  // New approach: store raw bytes in host memory, inline into args at launch
  // Update existing entry for same dst_addr (dedup), or add new entry.
  // Entries persist across kernel launches so BSS zeroing doesn't lose data.
  bool found_existing = false;
  for (auto &existing : memcpy_symbol) {
    if (existing.dst_addr == symbol_addr && existing.size == count) {
      memcpy(existing.data.data(), src, count);
      found_existing = true;
      DBG_PRINT("(cudamemcpytosymbol) updated existing: dst=0x%lx, size=%ld\n", symbol_addr, count);
      break;
    }
  }
  if (!found_existing) {
    MemcpySymbolEntry entry;
    entry.dst_addr = symbol_addr;
    entry.size = count;
    entry.data.resize(count);
    memcpy(entry.data.data(), src, count);
    memcpy_symbol.push_back(std::move(entry));
    DBG_PRINT("(cudamemcpytosymbol) saved inline: dst=0x%lx, size=%ld\n", symbol_addr, count);
  }
              
  return cudaSuccess;
}

cudaError_t cudaSetDevice(int device) {
  init_device();  
  return cudaSuccess;
}

cudaError_t cudaStreamCopyAttributes(cudaStream_t dst, cudaStream_t src) {
  cstreamData *dst_stream = (cstreamData *)dst;
  cstreamData *src_stream = (cstreamData *)src;

  if (dst_stream == NULL || src_stream == NULL) {
    return cudaErrorInvalidValue; // 1
  }

  dst_stream->stream_priority = src_stream->stream_priority;
  dst_stream->stream_flags = src_stream->stream_flags;

  return cudaSuccess; // 0
}

static int stream_counter = 1;
/*
  cudaStream_t is a Opaque Structure

  Overwrites cudaStream_t into custom cstreamData structure
  (does hardware uses the cudaStream_t stream)

*/
cudaError_t cudaStreamCreate(cudaStream_t *pStream) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  cstreamData *s = (cstreamData *)calloc(1, sizeof(cstreamData));
  if (s == NULL)
    return cudaErrorMemoryAllocation;
  s->ev.status = C_RUN;
  s->id = stream_counter;
  stream_counter++;
  s->stream_priority = DEFAULT;
  create_KernelQueue(&(s->kernelQueue));

  INIT_LOCK(s->stream_lock);
  *pStream = (cudaStream_t)(s);

  return cudaSuccess;
}

cudaError_t cudaStreamDestroy(cudaStream_t stream) {
  cstreamData *s = (cstreamData *)(stream);

  free(s->kernelQueue);

  DESTROY_LOCK(s->stream_lock);

  free(s);

  return cudaSuccess;
}

cudaError_t cudaStreamSynchronize(cudaStream_t stream) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  if (DeviceContext::instance()->device_lost()) return cudaErrorLaunchFailure;
  if (!stream) return cudaDeviceSynchronize();
  cstreamData *e = ((cstreamData *)(stream));
  MUTEX_LOCK(e->stream_lock);

  e->ev.status = C_SYNCHRONIZE;
  e->ev.numKernelsToWait = e->kernelQueue->waiting_count;
  MUTEX_UNLOCK(e->stream_lock);

  return cudaSuccess;
}

cudaError_t cudaGetDeviceCount(int *count) {
  // dummy value
  *count = 1;

  return cudaSuccess;
}

static bool cupbop_supports_cooperative_launch() {
  // Original CUDA cubins update the workspace atomically even for one CTA.
  uint64_t isa = 0;
  return cupbop_schedule_flag() == 2 &&
         vx_dev_caps(DeviceContext::instance()->device(), VX_CAPS_ISA_FLAGS, &isa) == 0 && (isa & VX_ISA_STD_A);
}

#if defined(CUDART_VERSION) && CUDART_VERSION >= 12000
static bool cupbop_supports_cluster_launch() {
  const char *lmem = getenv("VORTEX_LOCALMEM_FLAG");
  if (cupbop_schedule_flag() != 2 || (lmem && atoi(lmem) != 1)) return false;
  uint64_t capacity = 0;
  return vx_dev_caps(DeviceContext::instance()->device(), VX_CAPS_LOCAL_MEM_SIZE, &capacity) == 0 && capacity != 0;
}

cudaError_t cudaDeviceGetAttribute(int *value, cudaDeviceAttr attr, int device) {
  if (!value) return cudaErrorInvalidValue;
  if (device != 0) return cudaErrorInvalidDevice;
  if (attr == cudaDevAttrCooperativeLaunch) {
    *value = cupbop_supports_cooperative_launch();
    return cudaSuccess;
  }
  if (attr != cudaDevAttrClusterLaunch) return cudaErrorNotSupported;
  *value = cupbop_supports_cluster_launch();
  return cudaSuccess;
}
#endif

cudaError_t cudaGetDeviceProperties(cudaDeviceProp *deviceProp, int device) {

  if (!deviceProp) return cudaErrorInvalidValue;
  if (device != 0) return cudaErrorInvalidDevice;
  // Legacy properties of this runtime.
  {
    *deviceProp = {};
#if defined(CUDART_VERSION) && CUDART_VERSION >= 12000
    deviceProp->clusterLaunch = cupbop_supports_cluster_launch();
#endif
    strcpy(deviceProp->name, "pthread");
    deviceProp->totalGlobalMem = 0;
    deviceProp->sharedMemPerBlock = 0;
    deviceProp->regsPerBlock = 0;
    deviceProp->warpSize = 0;
    deviceProp->memPitch = 0;
    deviceProp->maxThreadsPerBlock = 0;
    deviceProp->maxThreadsDim[0] = 1;
    deviceProp->maxThreadsDim[1] = 1;
    deviceProp->maxThreadsDim[2] = 1;

    deviceProp->maxGridSize[0] = 1;
    deviceProp->maxGridSize[1] = 1;
    deviceProp->maxGridSize[2] = 1;

    deviceProp->totalConstMem = 0;
    deviceProp->major = 0;
    deviceProp->minor = 0;
    deviceProp->textureAlignment = 0;
    deviceProp->multiProcessorCount = 0;
#if defined(CUDART_VERSION) && CUDART_VERSION >= 9000
    deviceProp->cooperativeLaunch = cupbop_supports_cooperative_launch();
#endif
  }
  return cudaSuccess;
}

#ifndef cudaGetDeviceProperties
// Only define _v2 separately when CUDA headers don't macro-expand it
cudaError_t cudaGetDeviceProperties_v2(cudaDeviceProp *deviceProp, int device) {
  return cudaGetDeviceProperties(deviceProp, device);
}
#endif


static cudaError_t lastError = cudaSuccess;
const char *cudaGetErrorString(cudaError_t error) {
  if (error == cudaSuccess) {
    return "cudaSuccess";
  }
  return "unknown";
}

cudaError_t cudaGetLastError(void) { 
  return lastError; 
}

static thread_local callParams callParamTemp;

/*
  Internal Cuda Library Functions
*/
extern "C" {

extern cudaError_t CUDARTAPI __cudaPopCallConfiguration(dim3 *gridDim,
                                                        dim3 *blockDim,
                                                        size_t *sharedMem,
                                                        void **stream) {
  //  printf("__cudaPopCallConfiguration: Grid: x:%d y:%d z:%d Block: %d, %d, %d
  //  ShMem: %lu\n",
  // gridDim->x, gridDim->y, gridDim->z, blockDim->x, blockDim->y, blockDim->z,
  // *sharedMem);

  *gridDim = callParamTemp.gridDim;
  *blockDim = callParamTemp.blockDim;
  *sharedMem = callParamTemp.shareMem;
  *stream = callParamTemp.stream;

  // printf("__cudaPopCallConfiguration After : Grid: x:%d y:%d z:%d Block: %d,
  // %d, %d ShMem: %lu\n", gridDim->x, gridDim->y, gridDim->z, blockDim->x,
  // blockDim->y, blockDim->z, *sharedMem);

  // exit(1);

  return cudaSuccess;
}

extern __host__ __device__ unsigned CUDARTAPI __cudaPushCallConfiguration(
    dim3 gridDim, dim3 blockDim, size_t sharedMem = 0, void *stream = 0) {

  // printf("__cudaPushCallConfiguration Grid: x:%d y:%d z:%d Block: %d, %d, %d
  // "
  //        "ShMem: %lu\n ",
  //        gridDim.x, gridDim.y, gridDim.z, blockDim.x, blockDim.y, blockDim.z,
  //        sharedMem);

  // memory checks allocations
  callParamTemp.gridDim = gridDim;

  // std::cout << "assign gridDim" << std::endl;

  callParamTemp.blockDim = blockDim;
  //  std::cout << "assign blockDim" << std::endl;
  callParamTemp.shareMem = sharedMem;
  //  std::cout << "assign shareMem" << std::endl;
  (callParamTemp.stream) = stream;

  //  printf("__cudaPushCallConfiguration After Grid: x:%d y:%d z:%d Block: %d,
  //  %d, %d ShMem: %lu\n",
  //   gridDim.x, gridDim.y, gridDim.z, blockDim.x, blockDim.y, blockDim.z,
  //   sharedMem);

  // return 0 continues the Pop
  return cudaSuccess;

  // return ne 0 skips the Pop
}
} // extern C

static cudaError_t cupbop_launch_kernel(const char *func, dim3 gridDim, dim3 blockDim, void **args,
                                        size_t sharedMem, cudaStream_t stream, int num_args,
                                        dim3 cluster, bool explicit_cluster, bool cooperative = false) {
  std::lock_guard<std::recursive_mutex> guard(device_operations);
  if (!func || !*func) return cudaErrorInvalidDeviceFunction;
  if (DeviceContext::instance()->device_lost()) return cudaErrorLaunchFailure;
  if (num_args < 0 || (num_args && !args)) return cudaErrorInvalidValue;
  const bool launch_by_path = strchr(func, '/') != nullptr;
  DBG_COUT("RUNTIME FUNCTION" << std::endl);
  DBG_COUT("kernel_name: " << func << std::endl);
  DBG_COUT("number of arguments: " << num_args << std::endl);

  // Strip mangling prefix to get the bare function name for matching.
  // Host func: _ZL19initiPKiS0_Pi → strip _Z, L, digits → initiPKiS0_Pi
  // Lookup:    L4initiPKiS0_Pi   → strip L, digits → initiPKiS0_Pi
  auto stripPrefix = [](const std::string &s) -> std::string {
    size_t i = 0;
    if (s.size() > 2 && s[0] == '_' && s[1] == 'Z') i = 2;
    while (i < s.size() && (s[i] == 'L' || (s[i] >= '0' && s[i] <= '9'))) i++;
    return s.substr(i);
  };
  const std::string func_stripped = stripPrefix(func);
  int kernel_index = -1;
  std::string kernel_name_tmp;
  {
    std::ifstream lookup("lookup.txt");
    int index, legacy_index = -1;
    std::string entry, legacy_name;
    bool ambiguous = false;
    while (lookup >> index >> entry) {
      lookup.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
      if (index < 0) continue;
      // A by-path launch uses the selected module and its lookup table in the
      // caller's working directory. Preserve its last-entry convention.
      if (launch_by_path || entry == func) {
        kernel_index = index;
        kernel_name_tmp = entry;
        if (!launch_by_path) break;
      } else if (stripPrefix(entry) == func_stripped) {
        if (legacy_index >= 0 && legacy_index != index) ambiguous = true;
        legacy_index = index;
        legacy_name = entry;
      }
    }
    if (kernel_index < 0 && !ambiguous) {
      kernel_index = legacy_index;
      kernel_name_tmp = std::move(legacy_name);
    }
  }
  if (kernel_index < 0) return cudaErrorInvalidDeviceFunction;
  DBG_COUT("kernel lookup matched " << kernel_name_tmp << " at index " << kernel_index << std::endl);
  const std::string table_name = stripPrefix(kernel_name_tmp);
  uint32_t tmem_cols = 0;
  bool paired_columns = false;
  {
    std::ifstream columns("cupbop_column_kernels.txt");
    for (std::string row; std::getline(columns, row);) {
      paired_columns = row == kernel_name_tmp + " pair";
      if (!paired_columns && row != kernel_name_tmp) continue;
#ifdef VX_CFG_TCU_TMEM_COLUMN_ENABLE
      tmem_cols = VX_CFG_TCU_TMEM_COLS / (paired_columns ? 2 : 1);
#else
      return cudaErrorInvalidConfiguration;
#endif
      break;
    }
  }
  cupbop_cta_fix cta_fix;
                      
  std::ifstream shapes("cupbop_cluster_dims.txt");
  std::string name;
  unsigned x, y, z;
  bool split_barrier = false;
  unsigned uses_barrier;
  while (shapes >> name >> x >> y >> z >> uses_barrier) {
    if (stripPrefix(name) != table_name) continue;
    split_barrier = uses_barrier;
    if (x) {
      if (explicit_cluster && (x != cluster.x || y != cluster.y || z != cluster.z))
        return cudaErrorInvalidValue;
      cluster = dim3(x,y,z);
      explicit_cluster = true;
    }
    break;
  }
  if (!gridDim.x || !gridDim.y || !gridDim.z || !blockDim.x || !blockDim.y || !blockDim.z ||
      ((explicit_cluster || split_barrier || cooperative) && uint64_t(blockDim.x) * blockDim.y > 1024 / blockDim.z) || sharedMem > UINT32_MAX)
    return cudaErrorInvalidConfiguration;
  if (!cluster.x || !cluster.y || !cluster.z || cluster.x > 16 || cluster.y > 16 || cluster.z > 16 ||
      cluster.x * cluster.y * cluster.z > 16 || gridDim.x % cluster.x || gridDim.y % cluster.y ||
      gridDim.z % cluster.z) return cudaErrorInvalidConfiguration;
  const unsigned members = cluster.x * cluster.y * cluster.z;
  const char *local_memory = getenv("VORTEX_LOCALMEM_FLAG");
  if (cooperative && !cupbop_supports_cooperative_launch()) return cudaErrorNotSupported;
  if (cooperative && (members != 1 || split_barrier))
    return cudaErrorInvalidConfiguration;
  if (paired_columns && (members != 2 || uint64_t(blockDim.x) * blockDim.y * blockDim.z != 128)) return cudaErrorInvalidConfiguration;
  if (tmem_cols && ((!paired_columns && members > 1) || cupbop_schedule_flag() != 2)) return cudaErrorInvalidConfiguration;
  if (members > 1 && local_memory && atoi(local_memory) != 1) return cudaErrorInvalidConfiguration;
  if ((members > 1 || split_barrier) && cupbop_schedule_flag() != 2) return cudaErrorInvalidConfiguration;
  DBG_PRINT("cudaLaunchKernel: gridDim=(%d, %d, %d), blockDim=(%d, %d, %d), sharedMem=%lu, num_args = %d\n",
    gridDim.x, gridDim.y, gridDim.z, blockDim.x, blockDim.y, blockDim.z, sharedMem, num_args);

  auto DC = DeviceContext::instance();
  if (explicit_cluster && sharedMem) {
    uint64_t max_shared = 0;
    if (vx_dev_caps(DC->device(), VX_CAPS_LOCAL_MEM_SIZE, &max_shared) || sharedMem > max_shared)
      return cudaErrorInvalidConfiguration;
  }
  DC->cleanup_args();

  int status = C_RUN;
  // upload kernel to device (reload when binary path changes)
  {
    // Use func as path if it looks like a file path (absolute or relative with /), else fallback
    std::string krnl_path = launch_by_path ? std::string(func) : "./kernel.vxbin";
    if (DC->module() == nullptr || krnl_path != DC->last_krnl_path()) {
      cupbop_switch_module(DC->last_krnl_path(), krnl_path);
      DC->cleanup_krnl();
      DC->load_module(krnl_path);
      DC->set_last_krnl_path(krnl_path);
    }
  }
  cupbop_apply_launch_fix(table_name, sharedMem, cta_fix);
  if (cooperative && cta_fix.dims) return cudaErrorInvalidConfiguration;


  // Allocate context pool and set __ctx_pool pointer. The pool also holds the core mapping's context scratch
  // (cupbop_ctx_scratch.txt): grown, never shrunk, to what this launch needs.
  {
    static uint64_t ctx_pool_addr = 0, ctx_pool_size = 0;
    uint64_t need = 32ull * 1024 * 1024; // 32MB pool — score-cuda has ~320 shfl_res allocas × 32KB = 10MB
    if (cupbop_schedule_flag() == 1) {
      const uint64_t sc = cupbop_ctx_scratch_bytes(kernel_name_tmp, (uint64_t)blockDim.x * blockDim.y * blockDim.z);
      if (sc > need) need = (sc + 0xFFFFull) & ~0xFFFFull;
    }
    if (need > ctx_pool_size) {
      if (ctx_pool_addr) cudaFree((void *)ctx_pool_addr);
      void *p = nullptr;
      if (cudaMalloc(&p, need) != cudaSuccess || !p) {
        fprintf(stderr, "cudaLaunchKernel: cannot allocate the %lu-byte context pool\n", (unsigned long)need);
        std::abort();
      }
      ctx_pool_addr = (uint64_t)p;
      ctx_pool_size = need;
      DBG_PRINT("ctx_pool: 0x%lx (%lu bytes)\n", ctx_pool_addr, (unsigned long)ctx_pool_size);
    }
    // Find __ctx_pool symbol address in ELF
    std::fstream sf("lookup_global_symbols.txt", std::ios::in);
    std::string sa, st, sn;
    while (sf >> sa >> st) {
      std::getline(sf, sn);
      if (!sn.empty() && sn[0] == ' ') sn = sn.substr(1);
      if (sn == "__ctx_pool") {
        uint64_t sym = std::stoull(sa, nullptr, 16);
        MemcpySymbolEntry e;
        e.dst_addr = sym;
        e.size = sizeof(uint64_t);
        e.data.resize(sizeof(uint64_t));
        memcpy(e.data.data(), &ctx_pool_addr, sizeof(uint64_t));
        bool found = false;
        for (auto &x : memcpy_symbol) {
          if (x.dst_addr == sym) { x = std::move(e); found = true; break; }
        }
        if (!found) memcpy_symbol.push_back(std::move(e));
        break;
      }
    }
    sf.close();
  }

  // Frame scratch (cupbop_frame_scratch.txt): the large allocas of this kernel, one area per hardware thread, in a
  // buffer of their own (__frame_pool), grown, never shrunk. Written only when the kernel image has the symbol.
  {
    static uint64_t frame_pool_addr = 0, frame_pool_size = 0;
    const uint64_t need = cupbop_frame_scratch_bytes(kernel_name_tmp);
    if (need > frame_pool_size) {
      if (frame_pool_addr) cudaFree((void *)frame_pool_addr);
      void *p = nullptr;
      const uint64_t sz = (need + 0xFFFFull) & ~0xFFFFull;
      if (cudaMalloc(&p, sz) != cudaSuccess || !p) {
        fprintf(stderr, "cudaLaunchKernel: cannot allocate the %lu-byte frame scratch\n", (unsigned long)sz);
        std::abort();
      }
      frame_pool_addr = (uint64_t)p;
      frame_pool_size = sz;
    }
    if (need) {
      std::fstream sf("lookup_global_symbols.txt", std::ios::in);
      std::string sa, st, sn;
      while (sf >> sa >> st) {
        std::getline(sf, sn);
        if (!sn.empty() && sn[0] == ' ') sn = sn.substr(1);
        if (sn != "__frame_pool") continue;
        uint64_t sym = std::stoull(sa, nullptr, 16);
        MemcpySymbolEntry e;
        e.dst_addr = sym;
        e.size = sizeof(uint64_t);
        e.data.resize(sizeof(uint64_t));
        memcpy(e.data.data(), &frame_pool_addr, sizeof(uint64_t));
        bool found = false;
        for (auto &x : memcpy_symbol)
          if (x.dst_addr == sym) { x = std::move(e); found = true; break; }
        if (!found) memcpy_symbol.push_back(std::move(e));
        break;
      }
    }
  }

  cupbop_big_stack_setup(kernel_name_tmp);

  // launch slots: one per argument, or ceil(bytes / 8) for a by-value struct parameter (cupbop_byval_layout)
  std::vector<uint64_t> byval_bytes;
  bool lifted_slots = false;
  const bool byval = cupbop_byval_layout(kernel_name_tmp, byval_bytes, lifted_slots);
  int num_slots = num_args;
  if (byval) {
    num_slots = 0;
    for (uint64_t b : byval_bytes) num_slots += b ? (int)((b + 7) / 8) : 1;
  }
  // Binary replay can already supply a pointer to each physical launch slot
  // for lifted kernels, including replay by name. Source launch stubs supply
  // one pointer per logical parameter,
  // even if the host translator's count includes x86-64 ABI fragments.
  const bool flat_args = !byval || (lifted_slots && num_args == num_slots && size_t(num_slots) != byval_bytes.size());
  const int nargs = flat_args ? num_args : (int)byval_bytes.size();
  if (nargs != num_args)
    DBG_PRINT("cudaLaunchKernel: %s: %zu kernel parameters, %d host arguments: using the kernel's\n",
              kernel_name_tmp.c_str(), byval_bytes.size(), num_args);

  // allocate staging buffer for kernel arguments
  size_t abuf_size = sizeof(kernel_arg_t) + ((num_slots > 1) ? (sizeof(uint64_t) * (num_slots - 1)) : 0);
  DBG_PRINT("(debug) abuf_size = %ld\n", abuf_size);

  //NOTE: old size calculation — 3 uint64_t per symbol (dst_addr, staging_addr, size)
  //size_t abuf_size_additional = (1 + memcpy_symbol.size() * 3) * sizeof(uint64_t);
  // New: count + per symbol (dst_addr, size, inline data padded to uint64_t)
  size_t abuf_size_additional = sizeof(uint64_t); // count field
  for (auto &entry : memcpy_symbol) {
    size_t data_slots = (entry.size + sizeof(uint64_t) - 1) / sizeof(uint64_t);
    abuf_size_additional += (2 + data_slots) * sizeof(uint64_t); // dst_addr + size + data
  }

  auto staging_buf = DC->staging_alloc(abuf_size+abuf_size_additional);

  auto abuf_ptr = (kernel_arg_t*)staging_buf.data();
  //auto abuf_ptr = (kernel_arg_t*)vx_host_ptr(staging_buf);
  assert(abuf_ptr);

  DBG_PRINT("*** kernel arg=%p, size=%ld\n", abuf_ptr, abuf_size);

  // write context
  context_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.num_groups[0] = gridDim.x;
  ctx.num_groups[1] = gridDim.y; 
  ctx.num_groups[2] = gridDim.z; 
  ctx.local_size[0] = blockDim.x;
  ctx.local_size[1] = blockDim.y;
  ctx.local_size[2] = blockDim.z;
  ctx.global_offset[0] = 0;
  ctx.global_offset[1] = 0;
  ctx.global_offset[2] = 0;
  ctx.dyn_shared_mem_size = sharedMem;

  memcpy(&abuf_ptr->ctx, &ctx, sizeof(context_t));
  
  // write the kerenel index here it retrives
  abuf_ptr->kernel_idx = kernel_index;
  abuf_ptr->num_args = num_slots;
  
  // Mark Debug Check 
  //printf("test:: kernel_idx %d sizes: %d %d \n", abuf_ptr->kernel_idx, sizeof(kernel_arg_t), sizeof(context_t));
  //printf("address_check 0x%x, 0x%x, %d\n", &(ctx.num_groups[2]), &(ctx.global_offset[0]), &(ctx.global_offset[0])-&(ctx.num_groups[2]));
  //printf("address_check 0x%x, 0x%x, %d\n", &(ctx.global_offset[1]), &(ctx.global_offset[2]), &(ctx.global_offset[0])-&(ctx.num_groups[2]));
  //printf("global_offset 0x%x, 0x%x, %x\n", ctx.global_offset[0], ctx.global_offset[1], ctx.global_offset[2]);

  DBG_PRINT("*** kernel ctx: num_groups[0]=%d, num_groups[1]=%d\n", abuf_ptr->ctx.num_groups[0],abuf_ptr->ctx.num_groups[1]);

  // write arguments
  if (flat_args) {
    for (int i = 0; i < nargs; ++i) {
      memcpy(&abuf_ptr->args[i], args[i], sizeof(uint64_t)); // 여기 체크 필요
      DBG_PRINT("*** cuda kernel args[%d]=0x%llx\n", i, (uint64_t)abuf_ptr->args[i]);
    }
  } else {
    int s = 0;
    for (size_t i = 0; i < byval_bytes.size(); ++i) {
      const uint64_t b = byval_bytes[i];
      if (!b) { memcpy(&abuf_ptr->args[s++], args[i], sizeof(uint64_t)); continue; }
      const int k = (int)((b + 7) / 8);
      memset(&abuf_ptr->args[s], 0, k * sizeof(uint64_t));
      memcpy(&abuf_ptr->args[s], args[i], b);
      DBG_PRINT("*** cuda kernel args[%zu]: by-value struct, %lu bytes in slots %d..%d\n", i, (unsigned long)b, s, s + k - 1);
      s += k;
    }
  }

  //NOTE: old packing — 3 uint64_t per symbol (dst_addr, staging_dev_addr, size)
  //abuf_ptr->args[num_args] = memcpy_symbol.size();
  //int memcpy_symbol_idx = 0;
  //for (int i=num_args+1; i < num_args + (1 + memcpy_symbol.size() * 3); i+=3)
  //{
  //  memcpy(&abuf_ptr->args[i], &memcpy_symbol[memcpy_symbol_idx][0], sizeof(uint64_t));
  //  memcpy(&abuf_ptr->args[i+1], &memcpy_symbol[memcpy_symbol_idx][1], sizeof(uint64_t));
  //  memcpy(&abuf_ptr->args[i+2], &memcpy_symbol[memcpy_symbol_idx][2], sizeof(uint64_t));
  //  memcpy_symbol_idx++;
  //}

  // New packing: [count | dst_addr, size, inline_data... | dst_addr, size, inline_data... | ...]
  abuf_ptr->args[num_slots] = memcpy_symbol.size();
  int slot = num_slots + 1;
  for (auto &entry : memcpy_symbol) {
    abuf_ptr->args[slot++] = entry.dst_addr;
    abuf_ptr->args[slot++] = entry.size;
    size_t data_slots = (entry.size + sizeof(uint64_t) - 1) / sizeof(uint64_t);
    abuf_ptr->args[slot + data_slots - 1] = 0; // zero-pad last slot
    memcpy(&abuf_ptr->args[slot], entry.data.data(), entry.size);
    slot += data_slots;
  }
  // NOTE: Do NOT clear memcpy_symbol here. Vortex's vx_start.S zeroes the BSS
  // section on every kernel launch, which wipes device-side __device__ globals.
  // By keeping the symbol data, we re-send it with every kernel launch so that
  // the device-side memcpy in the wrapper restores the symbol values after BSS
  // zeroing. This fixes cfd and any other benchmark using cudaMemcpyToSymbol
  // with multiple kernel launches.
  // memcpy_symbol.clear();
  // upload additional information for cudaMemcpytoSymbol
  
  
  // auto staging_buf_additional = DC->staging_alloc(abuf_size_additional);
  // auto abuf_ptr_additional = (uint64_t*)staging_buf_additional.data();
  // abuf_ptr_additional[0] = memcpy_symbol.size();
  // printf("memcpy_symbol.size(): %lu\n", memcpy_symbol.size());
  // int abuf_ptr_additional_idx = 1;
  // while (abuf_ptr_additional_idx < memcpy_symbol.size()+1)
  // {
  //   memcpy(&abuf_ptr_additional[abuf_ptr_additional_idx*3-2], &memcpy_symbol[abuf_ptr_additional_idx-1][0], sizeof(uint64_t));
  //   memcpy(&abuf_ptr_additional[abuf_ptr_additional_idx*3-1], &memcpy_symbol[abuf_ptr_additional_idx-1][1], sizeof(uint64_t));
  //   memcpy(&abuf_ptr_additional[abuf_ptr_additional_idx*3], &memcpy_symbol[abuf_ptr_additional_idx-1][2], sizeof(uint64_t));
  //   abuf_ptr_additional_idx++;
  // }

  
  // upload kernel arguments
  // RT_CHECK(vx_copy_to_dev(DC->device(), KERNEL_ARG_BASE_ADDR, abuf_ptr, abuf_size));
  const size_t abuf_total = abuf_size + abuf_size_additional; // host blob handed to vx_enqueue_launch
  DBG_PRINT("args_buffer: %p\n", DC->args_buffer());
  


  //RT_CHECK(vx_copy_to_dev(DC->device(), KERNEL_ARG_ADDITIONAL_INFO_BASE_ADDR, abuf_ptr_additional, abuf_size_additional));
  //DC->copy_to_dev(KERNEL_ARG_ADDITIONAL_INFO_BASE_ADDR, abuf_ptr_additional, abuf_size_additional);
  //RT_CHECK(vx_upload_bytes(DC->device(), abuf_ptr_additional, abuf_size_additional, (void**)KERNEL_ARG_ADDITIONAL_INFO_BASE_ADDR));
  

  DBG_PRINT("uploaded args\n");

  std::set<uint64_t> launch_tensor_maps;
  auto clear_tensor_slots = [&] {
    uint32_t invalid = UINT32_MAX;
    if (!DC->device_lost())
      for (uint64_t address : launch_tensor_maps)
        DC->copy_to_dev(address + offsetof(cupbop_tmap, dxa_slot), &invalid, sizeof(invalid));
  };
  // ── CUPBOP_LAUNCH2: hardware CTA dispatch via vx_enqueue_launch ─────────────
  {
    const int schedule = cupbop_schedule_flag();
    const int kernel_idx = abuf_ptr->kernel_idx;
    // 2) the kernel itself
    uint32_t grid[3], block[3], ndim, lmem = 0;
    if (schedule == 2) {
      // 1:1 mapping: CUDA block == Vortex CTA (must fit one core), __shared__ in CTA local memory
      const uint64_t block_threads = (uint64_t)blockDim.x * blockDim.y * blockDim.z;
      const uint64_t core_threads = (uint64_t)CUPBOP_EFF_NUM_WARPS() * CUPBOP_EFF_NUM_THREADS();   // VX_RT_NUM_WARPS/SIMD_WIDTH-aware
      if (block_threads > core_threads) {
        if (explicit_cluster || cooperative) return cudaErrorInvalidConfiguration;
        printf("Error: block_size %lu exceeds threads_per_core %lu (NUM_WARPS*NUM_THREADS); a CUDA block must fit one core in the 1:1 schedule\n",
               (unsigned long)block_threads, (unsigned long)core_threads);
        std::abort();
      }
      grid[0] = gridDim.x; grid[1] = gridDim.y; grid[2] = gridDim.z;
      block[0] = blockDim.x; block[1] = blockDim.y; block[2] = blockDim.z;
      ndim = 3;
      const uint32_t static_bytes = cupbop_static_lmem_bytes(table_name);
      if (sharedMem > UINT32_MAX - static_bytes) return cudaErrorInvalidConfiguration;
      lmem = cupbop_lmem_touched(table_name, static_bytes, (uint32_t)sharedMem, blockDim);
    } else if (schedule == 1) {
      // core mapping (virt): CTA == CUDA block, but only P physical warps
      // (CUPBOP_VIRT_WARPS, default = all block warps). The kernel loops over
      // the logical warps; __shared__ in CTA local memory as in 1:1.
      const uint64_t block_threads = (uint64_t)blockDim.x * blockDim.y * blockDim.z;
      const uint32_t nt = CUPBOP_EFF_NUM_THREADS();
      uint32_t L, P, virt_trips, block_warps;
      cupbop_virt_geometry(block_threads, L, P, virt_trips, block_warps);
      if ((P != block_warps || L != 32) && (cupbop_async_kernel(kernel_name_tmp) || cupbop_async_kernel(func_stripped))) {
        printf("Error: kernel %s uses mbarrier waits / TMA / bulk copies (warp-specialized synchronization); the core "
               "mapping runs it only with one logical warp per physical warp of 32 lanes (CUPBOP_VIRT_WARPS = the "
               "block's %u warps, no trips / lane gating), got %u physical warps of %u lanes. Use SCHEDULE=2.\n",
               func_stripped.c_str(), block_warps, P, L);
        std::abort();
      }
      if (P > 1 && cupbop_virt_p1_only(kernel_name_tmp)) {
        printf("Error: kernel %s deadlocks under the core mapping with more than one physical warp per CTA (a "
               "thread-dependent branch between its warp loops guards CTA barriers; cupbop_virt_p1_only.txt), got %u "
               "physical warps. Use CUPBOP_VIRT_WARPS=1 (or SCHEDULE=2).\n", func_stripped.c_str(), P);
        fflush(stdout);
        std::abort();
      }
      const char *virt_exact_env = std::getenv("CUPBOP_VIRT_TRIPS_EXACT");
      if (virt_trips && virt_exact_env && std::atoi(virt_exact_env) && (uint64_t)P * 32ull * virt_trips != block_threads) {
        printf("Error: CUPBOP_VIRT_TRIPS_EXACT needs physical warps x 32 x trips == threads per block (%u x 32 x %u != %lu)\n",
               P, virt_trips, (unsigned long)block_threads);
        std::abort();
      }
      if (virt_trips && (uint64_t)P * 32ull * virt_trips < block_threads) {
        printf("Error: CUPBOP_VIRT_TRIPS=%u with %u physical warps covers %llu of %lu threads per block; raise the trips or the warps\n",
               virt_trips, P, (unsigned long long)P * 32ull * virt_trips, (unsigned long)block_threads);
        std::abort();
      }
      if ((uint64_t)P * nt > (uint64_t)CUPBOP_EFF_NUM_WARPS() * nt) {
        printf("Error: block_size %lu exceeds threads_per_core %lu even with CUPBOP_VIRT_WARPS=%u\n",
               (unsigned long)((uint64_t)P * nt), (unsigned long)(NUM_WARPS_VX * NUM_THREADS_VX), P);
        std::abort();
      }
      // L reaches the kernel at translation time (CUPBOP_VIRT_LANES is a recipe knob: the
      // Vortex backend needs a memory-free lane count); the host only sizes the CTA.
      grid[0] = gridDim.x; grid[1] = gridDim.y; grid[2] = gridDim.z;
      // Never more hardware threads than logical ones: hardware thread h owns the
      // logical threads h, h+P*nt, ... and the kernel's uniform control flow
      // (loop exits between the region loops) reads per-hardware-thread scalars
      // that only an owned logical thread writes. With a CTA of P*nt threads a
      // 16-thread block (lud_diagonal) left lanes 16..31 without any logical
      // thread; their uninitialized copies split the warp on a uniform branch and
      // the CTA barriers deadlocked. min() keeps every hardware thread busy and
      // is what the 1:1 schedule does for partial warps anyway.
      // Lane gating needs the full warps dispatched (the kernel entry retires lanes >= L).
      block[0] = (L == nt) ? (uint32_t)std::min<uint64_t>((uint64_t)P * nt, block_threads) : P * nt; block[1] = 1; block[2] = 1;
      ndim = 3;
      const uint32_t static_bytes = cupbop_static_lmem_bytes(table_name);
      if (sharedMem > UINT32_MAX - static_bytes) return cudaErrorInvalidConfiguration;
      lmem = cupbop_lmem_touched(table_name, static_bytes, (uint32_t)sharedMem, blockDim);
      DBG_PRINT("virt: block_warps=%u physical_warps=%u lanes=%u cta_threads=%u\n", block_warps, P, L, block[0]);
    } else {
      // flat schedule: one CUDA block per hardware thread; the device entry recovers
      // the block index from (CTA, thread). __shared__ lives in global memory.
      const uint64_t total_blocks = (uint64_t)gridDim.x * gridDim.y * gridDim.z;
      const uint32_t nt = CUPBOP_EFF_NUM_THREADS();
      grid[0] = (uint32_t)((total_blocks + nt - 1) / nt); grid[1] = 1; grid[2] = 1;
      block[0] = nt; block[1] = 1; block[2] = 1;
      ndim = 1;
    }
    DBG_PRINT("launch2: sched=%d grid=(%u,%u,%u) block=(%u,%u,%u) lmem=%u args=%zu\n",
              schedule, grid[0], grid[1], grid[2], block[0], block[1], block[2], lmem, abuf_total);
    if (getenv("CUPBOP_LMEM_SCALE")) {   // CUPBOP_LMEM_SCALE: reserve more local memory per CTA (fewer CTAs per core)
      uint64_t lmem_cap = 0;
      if (vx_dev_caps(DC->device(), VX_CAPS_LOCAL_MEM_SIZE, &lmem_cap) != 0) lmem_cap = 0;
      const uint32_t need = lmem;
      lmem = cupbop_scaled_lmem(need, lmem_cap);
      fprintf(stderr, "cupbop: lmem scale %u: %s %u -> %u bytes per CTA (capacity %lu)\n", cupbop_lmem_scale(),
              func_stripped.c_str(), need, lmem, (unsigned long)lmem_cap);
    }
    if (cta_fix.dims && (schedule == 1 || schedule == 2))   // CUPBOP_CTA_LOOP
      cupbop_cta_loop_launch(abuf_ptr, cta_fix.dims, cta_fix.inner, cta_fix.chunk, cta_fix.linear, grid, block, lmem);
    // Preserve explicit CUDA shared alignment for every resident CTA. The
    // KMU rounds only to a memory block, including when CUDA adds dynamic bytes.
#ifdef VX_CFG_MEM_BLOCK_SIZE
    constexpr uint32_t block_alignment = VX_CFG_MEM_BLOCK_SIZE;
#else
    constexpr uint32_t block_alignment = 64;
#endif
    uint32_t alignment = std::max(block_alignment, cupbop_static_lmem_bytes("__cupbop_lmem_align." + table_name));
    uint64_t aligned_lmem = (uint64_t(lmem) + alignment - 1) & ~uint64_t(alignment - 1);
    if (aligned_lmem > UINT32_MAX) return cudaErrorInvalidConfiguration;
    if (alignment > block_alignment) lmem = uint32_t(aligned_lmem);
    cupbop_stack_lmem(DC, abuf_ptr, func_stripped, block, (uint64_t)blockDim.x * blockDim.y * blockDim.z, lmem, alignment);   // CUPBOP_STACK_IN_LMEM
    if (schedule == 1 || schedule == 2) {
      uint64_t lmem_cap = 0;
      if (vx_dev_caps(DC->device(), VX_CAPS_LOCAL_MEM_SIZE, &lmem_cap) == 0 && lmem > lmem_cap) {
        if (explicit_cluster || cooperative) return cudaErrorInvalidConfiguration;
        printf("Error: kernel needs %u bytes of local memory per block, device has %lu\n", lmem, (unsigned long)lmem_cap);
        std::abort();
      }
    }
    const uint64_t stride = (uint64_t(lmem) + alignment - 1) & ~(alignment - 1);
    const uint64_t threads = uint64_t(blockDim.x) * blockDim.y * blockDim.z;
    const uint32_t lanes = CUPBOP_EFF_NUM_THREADS();
    if (members > 1) {
      uint64_t capacity = 0;
      if (cta_fix.dims || vx_dev_caps(DC->device(), VX_CAPS_LOCAL_MEM_SIZE, &capacity) ||
          members * stride > capacity ||
          members * ((threads + lanes - 1) / lanes) > CUPBOP_EFF_NUM_WARPS())
        return cudaErrorInvalidConfiguration;
    }
    if (cta_fix.dims && split_barrier) return cudaErrorInvalidConfiguration;
    if (!cta_fix.dims) {
      abuf_ptr->ctx.cluster_shape = cluster.x | (cluster.y << 8) | (cluster.z << 16) |
                                  (uint32_t(explicit_cluster) << 24);
      abuf_ptr->ctx.cluster_stride = stride;
      // Blackwell's opaque response packs the Y and Z coordinates into 16 bits each.
      if (DC->is_simx() && (schedule == 1 || schedule == 2) && grid[1] <= 65536 && grid[2] <= 65536)
        abuf_ptr->ctx.direct_launch_flags = CUPBOP_LAUNCH_SIMX_CLC;
    }
    void *barriers = nullptr;
    if (cooperative) {
      uint64_t cores = 0, warps = 0, capacity = 0;
      if (vx_dev_caps(DC->device(), VX_CAPS_NUM_CORES, &cores) ||
          vx_dev_caps(DC->device(), VX_CAPS_NUM_WARPS, &warps) ||
          vx_dev_caps(DC->device(), VX_CAPS_LOCAL_MEM_SIZE, &capacity)) return cudaErrorInvalidConfiguration;
      static const unsigned core_cap = cupbop_env_u32("VX_RT_NUM_CORES", 0);
      if (core_cap) cores = std::min<uint64_t>(cores, core_cap);
      if (cupbop_rt_num_warps()) warps = std::min<uint64_t>(warps, cupbop_rt_num_warps());
      const uint64_t warps_per_cta = (threads + lanes - 1) / lanes;
      uint64_t per_core = warps / warps_per_cta;
      if (stride) per_core = std::min(per_core, capacity / stride);
      // Column-TMEM residency also depends on the target's physical budget.
      // Reserve an entire core per such CTA, which is safe for every admitted allocation.
      if (tmem_cols) per_core = std::min<uint64_t>(1, per_core);
      const uint64_t xy = uint64_t(gridDim.x) * gridDim.y;
      if (xy > 0x7fffffffu / gridDim.z || xy * gridDim.z > cores * per_core)
        return cudaErrorCooperativeLaunchTooLarge;
      const uint32_t blocks = uint32_t(xy * gridDim.z);
      abuf_ptr->ctx.direct_launch_flags |= CUPBOP_LAUNCH_COOPERATIVE;
      if (blocks > 1 && blocks <= cores && capacity && capacity <= UINT32_MAX) {
        // KMU must admit exactly one CTA per participating core. Otherwise
        // the global barrier's count in cores differs from the CUDA CTA count.
        lmem = uint32_t(capacity);
        abuf_ptr->ctx.cluster_stride = lmem;
        abuf_ptr->ctx.direct_launch_flags |= CUPBOP_LAUNCH_GRID_GBAR;
      }
      DBG_PRINT("cooperative grid %u CTA(s): %s\n", blocks, blocks == 1 ? "CTA barrier" :
                (abuf_ptr->ctx.direct_launch_flags & CUPBOP_LAUNCH_GRID_GBAR) ? "native global barrier" : "CTA phase counter");
    }
    if (cooperative) {
      cudaError_t ready = DC->prepare_grid_workspace(&abuf_ptr->ctx.cluster_barriers);
      if (ready != cudaSuccess) return ready;
    }
    if (split_barrier) {
      const size_t groups = size_t(gridDim.x / cluster.x) * (gridDim.y / cluster.y);
      const size_t nz = gridDim.z / cluster.z;
      const size_t bytes = (8 + 4 * threads * members + 7) & ~size_t(7);
      if (!nz || groups > SIZE_MAX / nz / bytes) return cudaErrorInvalidConfiguration;
      const size_t storage = groups * nz * bytes;
      cudaError_t error = cudaMalloc(&barriers, storage);
      if (error != cudaSuccess) return error;
      error = cudaMemset(barriers, 0, storage);
      if (error != cudaSuccess) { cudaFree(barriers); return error; }
      abuf_ptr->ctx.cluster_barriers = uintptr_t(barriers);
    }
    // ── DXA descriptor programming (before kernel launch) ──────────────────
    // Host API calls (cudaDxaProgramDesc*) queued since the previous launch, then the sidecar's entries
    // for this kernel (resolved against this launch's arguments).
    bool fixed_cp_slot = false;
    const uint32_t cp_width = cp_async_lanes_for_kernel(kernel_name_tmp, fixed_cp_slot);
    bool cp_dxa_available = false;
    std::set<uint32_t> dxa_slots;
    if (cp_width) {
      uint64_t isa = 0, threads = 0, vm = 0;
      RT_CHECK(vx_dev_caps(DC->device(), VX_CAPS_ISA_FLAGS, &isa));
      RT_CHECK(vx_dev_caps(DC->device(), VX_CAPS_NUM_THREADS, &threads));
      RT_CHECK(vx_dev_caps(DC->device(), VX_CAPS_VM_SUPPORT, &vm));
      cp_dxa_available = threads == cp_width && (isa & VX_ISA_EXT_DXA) && !vm;
      if (fixed_cp_slot && !cp_dxa_available) {
        fprintf(stderr, "cudaLaunchKernel: coalesced cp.async requires an 8-lane DXA device with flat global memory\n");
        std::abort();
      }
      if (fixed_cp_slot) dxa_slots.insert(CUPBOP_CP_ASYNC_DXA_SLOT);
    }
    for (auto &desc : dxa_descriptors) {
      if (fixed_cp_slot && desc.slot == CUPBOP_CP_ASYNC_DXA_SLOT) {
        fprintf(stderr, "cudaLaunchKernel: DXA slot %u is reserved for coalesced cp.async\n", desc.slot);
        std::abort();
      }
      DBG_PRINT("[DXA] slot=%u base=0x%lx rank=%u size=(%u,%u,%u) stride=(%u,%u) box=(%u,%u,%u) elem=%u layout=%u fill=0x%x\n",
                desc.slot, desc.base_addr, desc.rank, desc.size[0], desc.size[1], desc.size[2], desc.stride[0],
                desc.stride[1], desc.box[0], desc.box[1], desc.box[2], desc.elem_bytes, desc.layout, desc.fill);
      dxa_program(DC->device(), desc);
      dxa_slots.insert(desc.slot);
    }

    load_dxa_auto_descriptors();
    for (auto &adesc : dxa_auto_descriptors) {
      // Match kernel name
      if (kernel_name_tmp.find(adesc.kernel_name) == std::string::npos &&
          adesc.kernel_name.find(kernel_name_tmp) == std::string::npos)
        continue;
      DxaDescEntry d{};
      if (adesc.v2) {
        std::string err;
        if (!dxa_v2_resolve(adesc, args, nargs, d, err)) {
          fprintf(stderr, "dxa_descriptors.txt: %s\n  in: %s\n", err.c_str(), adesc.line.c_str());
          exit(1);
        }
      } else {
        if (adesc.ptr_arg_idx < 0 || adesc.ptr_arg_idx >= nargs) continue;
        d.slot = adesc.slot; d.rank = 2; d.elem_bytes = adesc.elem_bytes;
        memcpy(&d.base_addr, args[adesc.ptr_arg_idx], sizeof(uint64_t));
        if (adesc.dim0_arg_idx >= 0 && adesc.dim0_arg_idx < nargs)
          memcpy(&d.size[0], args[adesc.dim0_arg_idx], sizeof(uint32_t));
        if (adesc.dim1_arg_idx >= 0 && adesc.dim1_arg_idx < nargs)
          memcpy(&d.size[1], args[adesc.dim1_arg_idx], sizeof(uint32_t));
        d.stride[0] = d.size[0] * adesc.elem_bytes;
        d.box[0] = adesc.tile0; d.box[1] = adesc.tile1;
      }
      if (fixed_cp_slot && d.slot == CUPBOP_CP_ASYNC_DXA_SLOT) {
        fprintf(stderr, "cudaLaunchKernel: DXA slot %u is reserved for coalesced cp.async\n", d.slot);
        std::abort();
      }
      DBG_PRINT("[DXA-auto] slot=%u base=0x%lx rank=%u size=(%u,%u,%u) stride=(%u,%u) box=(%u,%u,%u) elem=%u layout=%u fill=0x%x\n",
                d.slot, d.base_addr, d.rank, d.size[0], d.size[1], d.size[2], d.stride[0], d.stride[1],
                d.box[0], d.box[1], d.box[2], d.elem_bytes, d.layout, d.fill);
      dxa_program(DC->device(), d);
      dxa_slots.insert(d.slot);
    }


    // A tensor map's first word is its registered device address, including maps inside a by-value parameter.
    std::vector<unsigned> tensor_slots;
    if (!dxa_tensor_maps.empty()) {
      int next_slot = 15;
      for (int i = 0; i < num_slots; ++i) {
        auto map = dxa_tensor_maps.find(abuf_ptr->args[i]);
        if (map == dxa_tensor_maps.end() || launch_tensor_maps.count(map->first)) continue;
        while (next_slot >= 8 && dxa_slots.count(next_slot)) --next_slot;
        if (next_slot < 8) {
          fprintf(stderr, "cudaLaunchKernel: no free TMA descriptor slots; remaining tensor maps use software copies\n");
          break;
        }
        const auto &r = map->second;
        DxaDescEntry d{};
        d.slot = next_slot; d.base_addr = r.gaddr; d.rank = r.rank; d.elem_bytes = r.elem; d.swizzle = r.swizzle;
        d.layout = r.layout; d.tc_n = r.geometry & 0xffffu; d.block_k = r.geometry >> 16;
        for (uint32_t k = 0; k < r.rank; ++k) { d.size[k] = r.dim[k]; d.box[k] = r.box[k]; }
        for (uint32_t k = 0; k + 1 < r.rank; ++k) d.stride[k] = (uint32_t)r.stride[k];
        d.fill = r.oob_nan ? (r.elem == 2 ? 0x7FFF7FFFu : 0x7FFFFFFFu) : 0u;
        std::string err = dxa_desc_check(d);
        if (!err.empty()) { fprintf(stderr, "cudaLaunchKernel: tensor map not DXA-representable (%s)\n", err.c_str()); continue; }
        dxa_program(DC->device(), d);
        DC->copy_to_dev(r.self + offsetof(cupbop_tmap, dxa_slot), &d.slot, sizeof(d.slot));
        tensor_slots.push_back(d.slot);
        dxa_slots.insert(d.slot);
        launch_tensor_maps.insert(r.self);
        --next_slot;
        DBG_PRINT("[TMA] arg %d: tensor map %lx -> DXA slot %u\n", i, (unsigned long)r.self, d.slot);
      }
    }

    if (members > 1) for (unsigned slot : tensor_slots) {
      // The launch fixes the aligned distance between receiver CTA pages.
      RT_CHECK(vx_dcr_write(DC->device(), 0x100 + slot * 24 + 21, uint32_t(stride)));
    }
    // A flat rank-1 descriptor takes the source word address as its DXA
    // coordinate. Reserve an unused slot after tensor maps and explicit
    // descriptors, and expose it only to this launch. Without a free slot,
    // or on a VM target, the device uses the original peer copy.
    const char *enable_raw_dxa = getenv("CUPBOP_TMA_DXA");
    if (enable_raw_dxa && atoi(enable_raw_dxa) && members > 1 && !cta_fix.dims && schedule == 2 && lanes == 32) {
      std::ifstream raw("cupbop_raw_multicast.txt");
      for (std::string kernel; raw >> kernel;) {
        if (kernel != kernel_name_tmp) continue;
        uint64_t isa = 0, vm = 0;
        RT_CHECK(vx_dev_caps(DC->device(), VX_CAPS_ISA_FLAGS, &isa));
        RT_CHECK(vx_dev_caps(DC->device(), VX_CAPS_VM_SUPPORT, &vm));
        if ((isa & VX_ISA_EXT_DXA) && !vm) {
          uint32_t slot = 0;
          while (slot < 16 && dxa_slots.count(slot)) ++slot;
          if (slot < 16) {
            DxaDescEntry d{};
            d.slot = slot;
            d.rank = 1;
            d.elem_bytes = sizeof(uint32_t);
            d.size[0] = 1u << 30;
            d.box[0] = CUPBOP_RAW_DXA_TILE_BYTES / d.elem_bytes;
            d.smem_stride = stride;
            dxa_program(DC->device(), d);
            dxa_slots.insert(slot);
            abuf_ptr->ctx.direct_launch_flags |= (slot + 1) << CUPBOP_RAW_DXA_SLOT_SHIFT;
          }
        }
        break;
      }
    }
    if (cp_dxa_available && (fixed_cp_slot || !cta_fix.dims)) {
      uint32_t slot = fixed_cp_slot ? CUPBOP_CP_ASYNC_DXA_SLOT : 0;
      if (!fixed_cp_slot)
        while (slot < 16 && dxa_slots.count(slot)) ++slot;
      if (slot < 16) {
        DxaDescEntry d{};
        d.slot = slot;
        d.rank = 1;
        d.elem_bytes = sizeof(uint32_t);
        d.size[0] = 1u << 30; // word indices in a flat 4 GiB window
        d.box[0] = cp_width * (16 / sizeof(uint32_t));
        dxa_program(DC->device(), d);
        if (!fixed_cp_slot)
          abuf_ptr->ctx.direct_launch_flags |= (slot + 1) << CUPBOP_CP_ASYNC_SLOT_SHIFT;
      }
    }
    // 1) restore cudaMemcpyToSymbol / __device__ variables (single-thread service launch)
    if (!memcpy_symbol.empty()) {
      abuf_ptr->kernel_idx = -1;
      uint32_t one[3] = {1, 1, 1};
      cudaError_t restored = cupbop_launch_blob(DC, abuf_ptr, abuf_total, 1, one, one, 0, true);
      if (restored != cudaSuccess) {
        clear_tensor_slots();
        if (barriers) cudaFree(barriers);
        return restored;
      }
      abuf_ptr->kernel_idx = kernel_idx;
    }
    cupbop_perf_pre(DC);   // CUPBOP_PERF_KERNEL_FILE (JSON): the counters right before the kernel
    // CUPBOP_PLACE=x,y,z (measurement, default off; experiments/cluster README 1k): hand the dispatcher a cluster shape for
    // placement only. The kernel still sees a cluster of one CTA (ctx.cluster_shape stays 1,1,1); the dispatcher keeps the
    // x*y*z neighbouring CTAs resident on one core together, which changes the order the grid is walked in and nothing
    // else. Applied only to a launch with no cluster of its own, no cluster barrier and no CTA loop, on schedule 2, when
    // the shape divides the launched grid and fits one core's warps and local memory. Otherwise the launch goes as it is.
    // One line on stderr either way.
    dim3 place = cluster;
    if (const char *pe = cooperative ? nullptr : getenv("CUPBOP_PLACE")) {
      unsigned px = 1, py = 1, pz = 1;
      const bool parsed = sscanf(pe, "%u,%u,%u", &px, &py, &pz) == 3 && px && py && pz;
      const uint64_t pm = (uint64_t)px * py * pz;
      const uint64_t cta_warps = (threads + lanes - 1) / lanes;
      uint64_t capacity = 0;
      const char *why = nullptr;
      if (!parsed) why = "not x,y,z";
      else if (pm == 1) why = "one CTA";
      else if (members > 1 || split_barrier || explicit_cluster) why = "the kernel has a cluster of its own";
      else if (tmem_cols) why = "CTA reserves the core TMEM";
      else if (cta_fix.dims) why = "CTA loop";
      else if (schedule != 2) why = "not schedule 2";
      else if (px > 16 || py > 16 || pz > 16 || pm > 16) why = "more than 16 CTAs";
      else if (grid[0] % px || grid[1] % py || grid[2] % pz) why = "does not divide the grid";
      else if (pm * cta_warps > CUPBOP_EFF_NUM_WARPS()) why = "more warps than a core has";
      else if (vx_dev_caps(DC->device(), VX_CAPS_LOCAL_MEM_SIZE, &capacity) || pm * stride > capacity) why = "more local memory than a core has";
      if (!why) place = dim3(px, py, pz);
      fprintf(stderr, "cupbop: place %s: %s %s%s (grid %u,%u,%u, %lu warps and %lu bytes per CTA)\n", func_stripped.c_str(), pe,
              why ? "not applied: " : "applied", why ? why : "", grid[0], grid[1], grid[2], (unsigned long)cta_warps, (unsigned long)stride);
    }
    cudaError_t result = cupbop_launch_blob(DC, abuf_ptr, abuf_total, ndim, grid, block, lmem, false, place, tmem_cols);
    if (result != cudaSuccess) {
      clear_tensor_slots();
      if (barriers) cudaFree(barriers);
      return result;
    }
    // A rejected enqueue leaves explicit descriptors available for the next launch.
    dxa_descriptors.clear();
    // CUPBOP_PERF_KERNEL_FILE=<file> (measurement): the device counters right after the kernel, one JSON line per launch
    // (cupbop_perf_post above; CUPBOP_PERF_KERNEL_FORMAT=text: vx_dump_perf's text, the stklmem record). The
    // Perf_counter_* dump at the end of this function comes after the __device__ read-back service launch below, and
    // SimX v3.0 resets its memory, L2 and LMEM counters at every launch, so for a program with __device__ variables that
    // dump shows the read-back copy's traffic (lifted CUTLASS: ~38 DRAM requests).
    cupbop_perf_post(DC, func_stripped, kernel_idx, schedule, grid, block, ndim, lmem, gridDim, blockDim, sharedMem, place);
    if (barriers) cudaFree(barriers);
  }

  // Descriptor DCRs are reused at the next launch, including launches that access a map indirectly.
  clear_tensor_slots();

  // Read back __device__ variables from device memory after kernel execution.
  // These are registered as memcpy_symbol entries so they get restored
  // before the next kernel launch (surviving BSS zeroing).
  {
    if (!device_vars_registered) {
      // Parse kernel_meta.log for DeviceVariables section
      std::ifstream meta("kernel_meta.log");
      DBG_PRINT("[device_var] meta file open=%d\n", meta.is_open());
      if (meta.is_open()) {
        std::string line;
        bool in_section = false;
        while (std::getline(meta, line)) {
          if (line == "DeviceVariables") { in_section = true; continue; }
          if (line == "END_DeviceVariables") { in_section = false; continue; }
          if (in_section) {
            std::istringstream iss(line);
            std::string name;
            uint64_t size;
            iss >> name >> size;
            // Strip C++ mangling prefix from kernel_meta.log name
            // e.g. _ZL4topL → topL (to match nm -C demangled names)
            auto stripMangle = [](const std::string &s) -> std::string {
              size_t i = 0;
              if (s.size() > 2 && s[0] == '_' && s[1] == 'Z') i = 2;
              while (i < s.size() && (s[i] == 'L' || (s[i] >= '0' && s[i] <= '9'))) i++;
              return s.substr(i);
            };
            std::string name_stripped = stripMangle(name);
            // Look up device address from lookup_global_symbols.txt
            std::ifstream sym("lookup_global_symbols.txt");
            std::string addr_s, type_s, sym_name;
            while (sym >> addr_s >> type_s) {
              std::getline(sym, sym_name);
              if (!sym_name.empty() && sym_name[0] == ' ')
                sym_name = sym_name.substr(1);
              if (sym_name == name_stripped) {
                uint64_t addr = std::stoull(addr_s, nullptr, 16);
                // Register as memcpy_symbol entry with current device value
                MemcpySymbolEntry entry;
                entry.dst_addr = addr;
                entry.size = size;
                entry.data.resize(size, 0);
                memcpy_symbol.push_back(std::move(entry));
                DBG_PRINT("[device_var] registered: %s (stripped=%s) addr=0x%lx size=%ld\n",
                          name.c_str(), name_stripped.c_str(), addr, size);
                break;
              }
            }
          }
        }
        device_vars_registered = true;
      }
    }
    // Read back only __device__ variable entries (not cudaMemcpyToSymbol ones).
    // device_var entries are appended at the end of memcpy_symbol by the
    // registration code above. Only read back those entries.
    if (device_vars_registered && device_var_start_idx == 0 && !memcpy_symbol.empty()) {
      // device vars were just registered — they're at the end
      // Find where they start by checking kernel_meta.log count
      std::ifstream meta2("kernel_meta.log");
      std::string line2;
      size_t dv_count = 0;
      bool in_sec = false;
      while (std::getline(meta2, line2)) {
        if (line2 == "DeviceVariables") { in_sec = true; continue; }
        if (line2 == "END_DeviceVariables") break;
        if (in_sec) dv_count++;
      }
      device_var_start_idx = memcpy_symbol.size() - dv_count;
    }
    if (device_vars_registered) {
      // Read back device vars using the kernel buffer handle.
      // BSS globals reside within the kernel binary's memory region.
      // CUPBOP_LAUNCH2: the module image is not a host-visible buffer; a service
      // launch copies the variables into a staging buffer we can read.
      std::vector<std::pair<uint64_t, size_t>> ranges; std::vector<void *> dsts;
      for (size_t i = device_var_start_idx; i < memcpy_symbol.size(); i++) {
        auto &entry = memcpy_symbol[i];
        ranges.push_back({entry.dst_addr, (size_t)entry.size}); dsts.push_back(entry.data.data());
        DBG_PRINT("[device_var] read-back[%ld]: addr=0x%lx size=%ld\n", i, entry.dst_addr, entry.size);
      }
      cupbop_read_device_ranges(DC, ranges, dsts);
    }
  }

  DBG_PRINT("sync device\n");

  // dump performance counters for every kernel to a file
  
  int schedule = 0;
  int local_mem_use = 1;
    if (char *env = std::getenv("VORTEX_SCHEDULE_FLAG")) {
      schedule = std::stoi(std::string(env));
    }
    if (char *env = std::getenv("VORTEX_LOCALMEM_FLAG")) {
      local_mem_use = std::stoi(std::string(env));
    }
  
  std::string filename;
  if(schedule == 2)
  {
    filename = "Perf_counter_" + std::to_string(NUM_CORES_VX) + "C_" + std::to_string(NUM_WARPS_VX) + "W_" + std::to_string(NUM_THREADS_VX) + "T_SCHE_"+ std::to_string(schedule) +"_LOCAL_MEM_"+ std::to_string(local_mem_use) + ".txt";
  }
  else
  {
    filename = "Perf_counter_" + std::to_string(NUM_CORES_VX) + "C_" + std::to_string(NUM_WARPS_VX) + "W_" + std::to_string(NUM_THREADS_VX) + "T_SCHE_"+ std::to_string(schedule) + ".txt";
  }

  std::cout << "output file: " << filename << std::endl;
  //convert filename to char* with its content
  char filename_char[filename.size() + 1];
  strcpy(filename_char, filename.c_str());
  
  FILE *outputFile = fopen(filename_char, "a");
  if (outputFile == NULL) {
    perror("Error opening the output file");
  }
  vx_dump_perf(DC->device(), outputFile);
  
  return cudaSuccess;
}

cudaError_t cudaLaunchKernel_vortex(const char *func, dim3 grid, dim3 block, void **args,
                                    size_t shared, cudaStream_t stream, int nargs) {
  return cupbop_launch_kernel(func, grid, block, args, shared, stream, nargs, dim3(1,1,1), false);
}

cudaError_t cupbopLaunchCooperativeKernel(const char *func, dim3 grid, dim3 block, void **args,
                                          size_t shared, cudaStream_t stream, int nargs) {
  return cupbop_launch_kernel(func, grid, block, args, shared, stream, nargs, dim3(1,1,1), false, true);
}

// Used by cubin replay with the geometry captured by the CUDA driver.
cudaError_t cupbopLaunchClusterKernel(const char *func, dim3 grid, dim3 block, void **args,
                                      size_t shared, cudaStream_t stream, int nargs, dim3 cluster) {
  return cupbop_launch_kernel(func, grid, block, args, shared, stream, nargs, cluster, true);
}
#if defined(CUDART_VERSION) && CUDART_VERSION >= 12000
cudaError_t cupbopLaunchKernelEx(const cudaLaunchConfig_t *config, const char *func, void **args, int nargs) {
  if (!config || (nargs && !args) || (config->numAttrs && !config->attrs)) return cudaErrorInvalidValue;
  dim3 cluster(1,1,1);
  bool has_cluster = false, cooperative = false;
  for (unsigned i = 0; i < config->numAttrs; ++i) {
    const auto &a = config->attrs[i];
    if (a.id == cudaLaunchAttributeIgnore) continue;
    if (a.id == cudaLaunchAttributeClusterSchedulingPolicyPreference) {
      // A preference is a hint. KMU always keeps a cluster resident on one core.
      auto policy = a.val.clusterSchedulingPolicyPreference;
      if (policy != cudaClusterSchedulingPolicyDefault && policy != cudaClusterSchedulingPolicySpread &&
          policy != cudaClusterSchedulingPolicyLoadBalancing) return cudaErrorInvalidValue;
      continue;
    }
    if (a.id == cudaLaunchAttributeCooperative) {
      cooperative = a.val.cooperative != 0;
      continue;
    }
    if (a.id != cudaLaunchAttributeClusterDimension) return cudaErrorNotSupported;
    if (has_cluster) return cudaErrorInvalidValue;
    cluster = dim3(a.val.clusterDim.x, a.val.clusterDim.y, a.val.clusterDim.z);
    has_cluster = true;
  }
  return cupbop_launch_kernel(func, config->gridDim, config->blockDim, args, config->dynamicSmemBytes,
                              config->stream, nargs, cluster, has_cluster, cooperative);
}
#endif

}
