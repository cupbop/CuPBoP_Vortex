// ── async family, software mode (translator lower_async_ptx, compilation/KernelTranslation/src/async_ptx.cpp)
// Included by cudaKernelImpl.cpp.
//
// mbarrier: the 8-byte mbarrier word in shared memory holds a record (runtime/include/cupbop_async.h) and
// the barrier itself is Vortex hardware barrier (id << 8) + CTA. A Vortex arrive counts one arrival per
// warp instruction whatever the thread mask, so a warp whose p active threads arrive counts N / p of the
// N expected thread arrivals (every arriving warp of a phase must have the same p: a p that does not
// divide N traps, unequal p that do divide N deadlock, which the launch timeout catches). Phase parity is
// relative to the hardware phase sampled at init. Copies (TMA, bulk) are synchronous: the translator moves
// an arrive that precedes them in the same thread to after them (async design §5.3), so the transaction
// count needs no hardware support.
#ifndef VX_CFG_NUM_BARRIERS
#define VX_CFG_NUM_BARRIERS 8
#endif
#include "cupbop_async.h"
#include "cupbop_launch_context.h"

// Stops the simulation (SimX: "invalid CSR read addr=0xc00" -- `unimp` is csrrw x0, cycle, x0). Deliberately
// not __builtin_trap(): the compiler would mark this function noreturn and put `unreachable` after every call,
// and the Vortex back end inserts no split/join for a divergent branch whose post-dominator is unreachable, so
// the warp would never reconverge. To the compiler this function returns.
// CUPBOP_ASYNC_CHECKS=1 at the kernel build: a message instead of a wild access when a program uses an mbarrier before its init, or a
// tensor map this runtime did not make. A correct program never gets there, and on the path of every transfer they cost tg sm90 a large part
// of its cycles, so they are off.
static __attribute__((noinline)) void cupbop_async_fail(const char *what, uint32_t a, uint32_t b) {
  (void)what; (void)a; (void)b; // (vx_printf from many lanes at once did not come out before the stop)
  __asm__ volatile("unimp" ::: "memory");
}
extern "C" uint64_t __cupbop_time_ns() {
  const uint64_t ticks = vx_rdcycle();
  constexpr uint64_t mhz = VX_CFG_PLATFORM_CLOCK_RATE;
  return ticks / mhz * 1000 + ticks % mhz * 1000 / mhz;
}
extern "C" void __cupbop_sleep_ns(uint32_t ns) {
  uint64_t start = vx_rdcycle();
  uint64_t delay = (uint64_t(ns) * VX_CFG_PLATFORM_CLOCK_RATE) / 1000;
  while (vx_rdcycle() - start < delay) {}
}
extern "C" void __cupbop_device_trap() {
  cupbop_async_fail("CUDA device trap", 0, 0);
}
#include "cudaKernelImpl_reduce.inc"

static __attribute__((always_inline)) inline uint32_t cupbop_mbar_hw(uint32_t rec) {
  return ((rec & 7u) << 8) + (uint32_t)csr_read_nv(VX_CSR_CTA_ID);
}
// current phase bit of a hardware barrier: an expect_tx of 0 events returns it and changes nothing
// (SimX wctl_unit: BAR.ARRIVE with rs2[31] writes back the phase, then attaches rs2[30:0] = 0 events)
static __attribute__((always_inline)) inline uint32_t cupbop_bar_phase(uint32_t hw) {
  uint32_t ph, rs2 = 0x80000000u;
  __asm__ volatile(".insn r %1, 6, 0, %0, %2, %3" : "=r"(ph) : "i"(RISCV_CUSTOM0), "r"(hw), "r"(rs2) : "memory");
  return ph & 1u;
}
static __attribute__((always_inline)) inline uint32_t cupbop_mbar_rec(const void *bar) {
  uint32_t rec = *(volatile const uint32_t *)bar;
#ifdef CUPBOP_ASYNC_CHECKS
  if ((rec >> 24) != CUPBOP_MBAR_MAGIC)
    cupbop_async_fail("mbarrier used before mbarrier.init (no record in its shared-memory word)",
                      (uint32_t)(uintptr_t)bar, rec);
#endif
  return rec;
}
extern "C" __attribute__((always_inline, convergent)) void __cupbop_mbar_init(void *bar, uint32_t count, uint32_t id) {
  if (id == 0 || id >= VX_CFG_NUM_BARRIERS) cupbop_async_fail("mbarrier id out of range", id, count);
  if (count == 0 || count > 0xFFFFFu) cupbop_async_fail("mbarrier count out of range", id, count);
  const uint32_t ph = cupbop_bar_phase((id << 8) + (uint32_t)csr_read_nv(VX_CSR_CTA_ID));
  volatile uint32_t *w = (volatile uint32_t *)bar;
  w[0] = id | (ph << 3) | (count << 4) | (CUPBOP_MBAR_MAGIC << 24);
  w[1] = CUPBOP_MBAR_TAG;
}
// arrive (cnt thread arrivals per active thread); returns the hardware phase before the arrival (the state)
extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_mbar_arrive(void *bar, uint32_t cnt) {
  const uint32_t rec = cupbop_mbar_rec(bar);
  const uint32_t n = (rec >> 4) & 0xFFFFFu;
  const uint32_t p = (uint32_t)__builtin_popcount((uint32_t)vx_active_threads()) * cnt;
  if (p == 0 || n % p) cupbop_async_fail("mbarrier arrivals of a warp do not divide the expected count", n, p);
  return (uint32_t)vx_barrier_arrive((int)cupbop_mbar_hw(rec), (int)(n / p)) & 1u;
}
// arrive.expect_tx: the copies completing the transaction already ran (synchronous, before this call)
extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_mbar_arrive_tx(void *bar, uint32_t bytes) {
  (void)bytes;
  return __cupbop_mbar_arrive(bar, 1);
}
// try_wait.parity, or a spin on test_wait.parity: block until the phase with this parity has completed
extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_mbar_wait_parity(void *bar, uint32_t parity) {
  const uint32_t rec = cupbop_mbar_rec(bar);
  vx_barrier_wait((int)cupbop_mbar_hw(rec), (int)((parity ^ (rec >> 3)) & 1u));
  return 1;
}
extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_mbar_test_parity(void *bar, uint32_t parity) {
  const uint32_t rec = cupbop_mbar_rec(bar);
  const uint32_t cur = cupbop_bar_phase(cupbop_mbar_hw(rec)) ^ ((rec >> 3) & 1u); // current CUDA phase parity
  return cur != (parity & 1u) ? 1u : 0u;
}
// try_wait / test_wait with the state an arrive returned (the raw hardware phase of that arrival)
extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_mbar_wait_state(void *bar, uint64_t state) {
  const uint32_t rec = cupbop_mbar_rec(bar);
  vx_barrier_wait((int)cupbop_mbar_hw(rec), (int)(state & 1u));
  return 1;
}
extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_mbar_test_state(void *bar, uint64_t state) {
  const uint32_t rec = cupbop_mbar_rec(bar);
  return cupbop_bar_phase(cupbop_mbar_hw(rec)) != (uint32_t)(state & 1u) ? 1u : 0u;
}
// elect.sync: the lowest active hardware lane of membermask
extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_elect_lane(uint32_t membermask) {
  const uint32_t m = (uint32_t)vx_active_threads() & membermask;
  return m ? (uint32_t)__builtin_ctz(m) : 0xFFFFFFFFu;
}
// The lowest bit of the mask against this lane's: no ctz, which is a table load on a core without Zbb
extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_elect_sync(uint32_t membermask) {
  const uint32_t m = (uint32_t)vx_active_threads() & membermask;
  return (m & (0u - m)) == (1u << (uint32_t)vx_thread_id()) ? 1u : 0u;
}
// clusters of one CTA: a cluster rank other than 0 cannot occur
extern "C" __attribute__((noinline)) void __cupbop_cluster_rank_fail(uint32_t rank) {
  cupbop_async_fail("cluster rank != 0 (clusters of more than one CTA are not supported)", rank, 0);
}

static __attribute__((always_inline)) inline const cupbop_tmap *cupbop_tmap_of(const void *desc, uint32_t rank) {
  const cupbop_tmap *t = *(const cupbop_tmap *const *)desc;
#ifdef CUPBOP_ASYNC_CHECKS
  if (!t || t->magic != CUPBOP_TMAP_MAGIC)
    cupbop_async_fail("tensor map was not made by cuTensorMapEncodeTiled (CuPBoP shim)", (uint32_t)(uintptr_t)desc,
                      t ? t->magic : 0);
  if (t->rank != rank) cupbop_async_fail("tensor map rank differs from the instruction's", t->rank, rank);
  if (t->mode != CUPBOP_TMAP_MODE_SW && t->mode != CUPBOP_TMAP_MODE_DXA)
    cupbop_async_fail("unknown tensor map mode", t->mode, 0);
#else
  (void)rank;
#endif
  return t;
}
// One DXA box transfer (async design stage 3): the operands are gathered from lane 0 into lanes 0-3 of x31 (x30
// for rank > 2) whatever the thread mask (vortex vx_dxa.h), so lane 0 issues; completion releases one event on
// the barrier. Unlike __vx_dxa_issue_* (a CTA-collective call) this is the calling thread's own transfer.
// meta: (hardware barrier << 4) | DXA slot.
// WGATHER writes every non-source lane of x31 (x30), active or not, and the compiler, which reserves neither register
// once these helpers are inlined into a kernel, keeps other values there: under a partial thread mask it would clobber
// the inactive lanes' values. So the queued path (__cupbop_txq_issue) runs it where the whole warp is converged and
// executes it, which matches the compiler's model (an instruction changes the lanes that execute it).
// CUPBOP_ASYNC_CHECKS=1: stop when the thread mask is not the full warp here.
static __attribute__((always_inline)) inline void cupbop_tma_dxa_issue_meta(uint32_t meta, void *smem, uint32_t rank,
                                                                           uint32_t c0, uint32_t c1, uint32_t c2,
                                                                           uint32_t c3, uint32_t c4, uint32_t peers = 0) {
#ifdef CUPBOP_ASYNC_CHECKS
  {
    const uint32_t m = (uint32_t)vx_active_threads(), full = (uint32_t)((1ull << vx_num_threads()) - 1u);
    if (m != full) cupbop_async_fail("WGATHER / DXA issue with a partial thread mask (x31/x30 of the inactive lanes)", m, full);
  }
#endif
  const uint32_t a0 = (uint32_t)vx_wgather((size_t)(uintptr_t)smem, (size_t)meta, (size_t)c0, (size_t)c1);
  if (rank <= 2 && !peers) {
    register uint32_t rs1 __asm__("x31") = a0;
    __asm__ volatile(".insn r %0, 0, %1, x0, %2, x0\n\t" : : "i"(RISCV_CUSTOM0), "i"(0x3), "r"(rs1) : "memory");
  } else {
#ifdef __VX_WGATHER_IN
    const uint32_t a1 = (uint32_t)__VX_WGATHER_IN("x30", 0, (size_t)c2, (size_t)c3, (size_t)c4, (size_t)peers);
#else
    // Vortex trees that predate the x31/x30 operand binding of vx_intrinsics.h (the dtcu tree, v3.0-502): the same
    // WGATHER instruction (CUSTOM1 r4, source lane 0) with its destination pinned to x30 here.
    uint32_t a1;
    {
      register size_t gathered __asm__("x30") = (size_t)c2;
      __asm__ volatile(".insn r4 %1, 0, 0, %0, %2, %3, %4" : "+r"(gathered)
                       : "i"(RISCV_CUSTOM1), "r"((size_t)c3), "r"((size_t)c4), "r"((size_t)peers));
      a1 = (uint32_t)gathered;
    }
#endif
    register uint32_t rs1 __asm__("x31") = a0;
    register uint32_t rs2 __asm__("x30") = a1;
    __asm__ volatile(".insn r %0, 0, %1, x0, %2, %3\n\t" : : "i"(RISCV_CUSTOM0), "i"(0x3), "r"(rs1), "r"(rs2)
                     : "memory");
  }
}
static __attribute__((always_inline)) inline void cupbop_tma_dxa_issue(uint32_t slot, uint32_t bar, void *smem,
                                                                      uint32_t rank, uint32_t c0, uint32_t c1,
                                                                      uint32_t c2, uint32_t c3, uint32_t c4) {
  cupbop_tma_dxa_issue_meta((bar << 4) | slot, smem, rank, c0, c1, c2, c3, c4);
}
#if defined(VX_CFG_EXT_DXA_ENABLE) && (VX_CFG_NUM_THREADS == 8 || VX_CFG_NUM_THREADS == 32)
static __attribute__((always_inline)) inline uint32_t cupbop_issue_cp_async_box(
    void *dst, const void *src, uint32_t read_source, uint32_t descriptor, uint32_t barrier_number,
    uintptr_t local_base, uintptr_t local_bytes) {
  constexpr unsigned lanes = VX_CFG_NUM_THREADS;
  constexpr unsigned copy_bytes = lanes * 16;
  if (vx_active_threads() != uint32_t((1ull << lanes) - 1))
    return 0;

  const uintptr_t source = reinterpret_cast<uintptr_t>(src);
  const uintptr_t destination = reinterpret_cast<uintptr_t>(dst);
  const uintptr_t source_base = vx_shfl_idx(source, 0, lanes - 1, 0);
  const uintptr_t destination_base = vx_shfl_idx(destination, 0, lanes - 1, 0);
  const unsigned lane_offset = vx_thread_id() * 16;
  const bool contiguous = (read_source != 0) & (source == source_base + lane_offset) &
                          (destination == destination_base + lane_offset);
  if (!vx_vote_all(contiguous) || ((source_base | destination_base) & 15) ||
      source_base > UINT32_MAX - (copy_bytes - 1) || local_bytes < copy_bytes ||
      destination_base - local_base > local_bytes - copy_bytes)
    return 0;

  const uint32_t barrier = (barrier_number << 8) + csr_read_nv(VX_CSR_CTA_ID);
  vx_fence();
  vx_barrier_expect_tx(barrier, 1);
  cupbop_tma_dxa_issue(descriptor, barrier, reinterpret_cast<void *>(destination_base),
                       1, source_base / sizeof(uint32_t), 0, 0, 0, 0);
  return barrier;
}

static __attribute__((always_inline)) inline void cupbop_cp_async_lsu16(
    void *dst, const void *src, uint32_t read_source) {
  const auto *input = static_cast<const volatile uint32_t *>(src);
  auto *output = static_cast<volatile uint32_t *>(dst);
  for (int word = 0; word < 4; ++word)
    output[word] = read_source ? input[word] : 0;
}

extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_cp_async_issue16(
    void *dst, const void *src, uint32_t read_source, uint32_t slot) {
  const auto &ctx = *reinterpret_cast<const cupbop_launch_context<uintptr_t> *>(csr_read_nv(VX_CSR_MSCRATCH));
  const unsigned descriptor = (ctx.direct_launch_flags >> CUPBOP_CP_ASYNC_SLOT_SHIFT) & CUPBOP_CP_ASYNC_SLOT_MASK;
  const unsigned barriers = vx_num_barriers();
  const unsigned cta_warps = csr_read_nv(VX_CSR_CTA_SIZE);
  const unsigned rank = csr_read_nv(VX_CSR_CTA_RANK);
  // Each simultaneously live copy has a compiler-assigned slot. Reserve a
  // different hardware barrier for every (slot, physical warp), leaving 0
  // for CTA synchronization. A replayed CUDA warp can issue 32/lanes boxes
  // per slot before its first wait, for each logical warp assigned to it.
  constexpr unsigned warps_per_rank = VX_CFG_MAX_BAR_EVENTS / (32 / VX_CFG_NUM_THREADS);
  const unsigned threads = ctx.local_size[0] * ctx.local_size[1] * ctx.local_size[2];
  const unsigned index = slot * cta_warps + rank;
  if (descriptor && slot < barriers && index + 1 < barriers && threads <= cta_warps * warps_per_rank * 32) {
    const uint32_t token = cupbop_issue_cp_async_box(dst, src, read_source, descriptor - 1, barriers - 1 - index,
                                                    csr_read_nv(VX_CSR_CTA_LMEM_ADDR), ctx.cluster_stride);
    if (token)
      return token;
  }
  cupbop_cp_async_lsu16(dst, src, read_source);
  return 0;
}

extern "C" __attribute__((always_inline, convergent)) void __cupbop_cp_async_wait(uint32_t token) {
  // A private single-warp BAR.SYNC consumes any still-outstanding events.
  // This also works if DXA completed (and advanced the phase) before the wait.
  if (token)
    vx_barrier(token, 1);
}

#if VX_CFG_NUM_THREADS == 8
// Already-translated NT8 bitcode used fixed descriptor 7 and expected each
// call to finish its own copy. Its launch flags can contain CTA-loop geometry.
extern "C" __attribute__((always_inline, convergent)) void __cupbop_cp_async_dxa16(
    void *dst, const void *src, uint32_t read_source) {
  const unsigned cta_warps = csr_read_nv(VX_CSR_CTA_SIZE);
  const unsigned barriers = vx_num_barriers();
  if (cta_warps < barriers) {
    const unsigned barrier_number = barriers - cta_warps + csr_read_nv(VX_CSR_CTA_RANK);
    const uint32_t token = cupbop_issue_cp_async_box(dst, src, read_source, CUPBOP_CP_ASYNC_DXA_SLOT,
                                                    barrier_number, 0, UINTPTR_MAX);
    if (token) {
      __cupbop_cp_async_wait(token);
      return;
    }
  }
  cupbop_cp_async_lsu16(dst, src, read_source);
}
#endif
#endif
static __attribute__((always_inline)) inline void cupbop_copy_elem(void *d, const void *s, uint32_t e) {
  switch (e) {
  case 1: *(uint8_t *)d = *(const uint8_t *)s; break;
  case 2: *(uint16_t *)d = *(const uint16_t *)s; break;
  case 4: *(uint32_t *)d = *(const uint32_t *)s; break;
  default: *(uint64_t *)d = *(const uint64_t *)s; break;
  }
}
// A TMA swizzle permutes 16-byte sectors without changing the bytes in a sector.
static inline bool cupbop_copy_tma_sectors(uintptr_t dst, uintptr_t src, unsigned bytes,
                                         uintptr_t dst_phase, uintptr_t src_phase) {
  if ((dst | src | bytes) & 15u) return false;
  for (unsigned off = 0; off < bytes; off += 16) {
    void *out = __builtin_assume_aligned(reinterpret_cast<void *>((dst + off) ^ dst_phase), 16);
    const void *in = __builtin_assume_aligned(reinterpret_cast<const void *>((src + off) ^ src_phase), 16);
    __builtin_memcpy(out, in, 16);
  }
  return true;
}
static __attribute__((always_inline)) inline void cupbop_fill_elem(void *d, uint32_t e, uint32_t nan) {
  switch (e) {
  case 1: *(uint8_t *)d = 0; break;
  case 2: *(uint16_t *)d = nan ? 0x7FFFu : 0; break;
  case 4: *(uint32_t *)d = nan ? 0x7FFFFFFFu : 0; break;
  default: *(uint64_t *)d = nan ? 0x7FFFFFFFFFFFFFFFull : 0; break;
  }
}

static inline uint32_t cupbop_tma_permuted_index(const cupbop_tmap &t, uint32_t n, uint32_t k) {
  if (t.layout == CUPBOP_DXA_LAYOUT_K_MAJOR) return n * (t.rank > 1 ? t.box[1] : 1u) + k;

  const uint32_t tc_n = t.geometry & 0xffffu;
  const uint32_t n_blocks = t.box[0] / tc_n;
  const uint32_t n_block = n / tc_n;
  const uint32_t n_in = n % tc_n;
  if (t.layout == CUPBOP_DXA_LAYOUT_FLAT) {
    const uint32_t ratio = t.elem < 4 ? 4 / t.elem : 1;
    const uint32_t k_words = 2 * tc_n;
    const uint32_t k_word = k / ratio;
    const uint32_t block = (k_word / k_words) * n_blocks + n_block;
    return ((block * k_words + k_word % k_words) * tc_n + n_in) * ratio + k % ratio;
  }
  const uint32_t block_k = t.geometry >> 16;
  const uint32_t block = (k / block_k) * n_blocks + n_block;
  return (block * tc_n + n_in) * block_k + k % block_k;
}

// One box of the tensor <-> a box in shared memory (innermost dimension first). Load: out-of-
// bounds elements are filled (0, or NaN); store: out-of-bounds elements are not written.
static __attribute__((noinline)) void cupbop_tma_box(void *smem, const void *desc, uint32_t rank, int32_t c0,
                                                    int32_t c1, int32_t c2, int32_t c3, int32_t c4, int store) {
  const cupbop_tmap *t = cupbop_tmap_of(desc, rank);
  if (t->swizzle && (reinterpret_cast<uintptr_t>(smem) & 127u))
    cupbop_async_fail("unaligned shared destination for a swizzled tensor map", (uintptr_t)smem, t->swizzle);
  const int32_t c[5] = {c0, c1, c2, c3, c4};
  uint32_t b[5], dm[5];
  for (int i = 0; i < 5; ++i) {
    b[i] = i < (int)rank ? t->box[i] : 1u;
    dm[i] = i < (int)rank ? t->dim[i] : 1u;
  }
  const uint32_t e = t->elem;
  const bool row_major = t->layout == CUPBOP_DXA_LAYOUT_ROW_MAJOR;
  const unsigned sector_mask = (1u << t->swizzle) - 1;
  char *s = (char *)smem;
  for (uint32_t j4 = 0; j4 < b[4]; ++j4)
    for (uint32_t j3 = 0; j3 < b[3]; ++j3)
      for (uint32_t j2 = 0; j2 < b[2]; ++j2)
        for (uint32_t j1 = 0; j1 < b[1]; ++j1) {
          const int64_t g1 = (int64_t)c[1] + j1, g2 = (int64_t)c[2] + j2, g3 = (int64_t)c[3] + j3,
                        g4 = (int64_t)c[4] + j4;
          const bool row_in = g1 >= 0 && g1 < (int64_t)dm[1] && g2 >= 0 && g2 < (int64_t)dm[2] && g3 >= 0 &&
                              g3 < (int64_t)dm[3] && g4 >= 0 && g4 < (int64_t)dm[4];
          const char *row = (const char *)(uintptr_t)t->gaddr;
          if (row_in) {
            if (rank > 1) row += (uint64_t)g1 * t->stride[0];
            if (rank > 2) row += (uint64_t)g2 * t->stride[1];
            if (rank > 3) row += (uint64_t)g3 * t->stride[2];
            if (rank > 4) row += (uint64_t)g4 * t->stride[3];
          }
          // CUDA tiled maps XOR the low sector bits with the absolute 128-byte line.
          uintptr_t flip = (((uintptr_t)s >> 7) & sector_mask) << 4;
          const unsigned row_bytes = b[0] * e;
          if (row_major && !store && row_in && c0 >= 0 && uint64_t(c0) + b[0] <= dm[0] &&
              cupbop_copy_tma_sectors(uintptr_t(s), uintptr_t(row + uint64_t(c0) * e), row_bytes, flip, 0)) {
            s += row_bytes;
            continue;
          }
          for (uint32_t j0 = 0; j0 < b[0]; ++j0, s += e) {
            char *shared = row_major ? (char *)((uintptr_t)s ^ flip)
                : static_cast<char *>(smem) + size_t(cupbop_tma_permuted_index(*t, j0, j1)) * e;
            const int64_t g0 = (int64_t)c[0] + j0;
            const bool in = row_in && g0 >= 0 && g0 < (int64_t)dm[0];
            if (store) {
              if (in) {
                void *destination = (void *)(row + (uint64_t)g0 * e);
                if (store == 1) cupbop_copy_elem(destination, shared, e);
                else cupbop_reduce_element(destination, shared, t->dtype, store - 2);
              }
            } else if (in) {
              cupbop_copy_elem(shared, row + (uint64_t)g0 * e, e);
            } else {
              cupbop_fill_elem(shared, e, t->oob_nan);
            }
          }
        }
}
// The DXA path of a TMA load: the host gives a DXA slot (< 16) at launch to DXA-mode tensor maps only (a software-mode
// map keeps 0xFFFFFFFF), the DXA gathers its operands from lane 0, and it takes unsigned coordinates. Bitwise, not
// short-circuit: one branch.
static constexpr uint32_t cupbop_dxa_swizzle_flag = 16u;

static __attribute__((always_inline)) inline uint32_t cupbop_tma_slot(const cupbop_tmap *t) {
#ifdef VX_DXA_SWIZZLE_128B
  return t->dxa_slot | (t->swizzle ? cupbop_dxa_swizzle_flag : 0u);
#else
  return t->swizzle ? UINT32_MAX : t->dxa_slot;
#endif
}

static __attribute__((always_inline)) inline bool cupbop_tma_dxa_ok(uint32_t slot, const void *smem, int32_t c0,
                                                                  int32_t c1, int32_t c2, int32_t c3, int32_t c4) {
#ifdef VX_DXA_SWIZZLE_128B
  const bool aligned = !(slot & cupbop_dxa_swizzle_flag) || !(reinterpret_cast<uintptr_t>(smem) & 127u);
  return (slot < 32u) & aligned & (vx_thread_id() == 0) & ((c0 | c1 | c2 | c3 | c4) >= 0);
#else
  // Without the 128B-swizzle DXA, cupbop_tma_slot never sets the swizzle flag: the slot is < 16 or none (0xFFFFFFFF).
  (void)smem;
  return (slot < 16u) & (vx_thread_id() == 0) & ((c0 | c1 | c2 | c3 | c4) >= 0);
#endif
}
// cp.async.bulk.tensor.<rank>d global -> shared: one copy by each calling thread (the elected one). DXA mode
// (the host gave the tensor map a DXA slot at launch): an asynchronous DXA transfer completing on the mbarrier's
// hardware barrier, when the caller is lane 0 and no coordinate is negative (the DXA takes unsigned coordinates);
// otherwise, and in software mode, a synchronous copy.
extern "C" __attribute__((always_inline, convergent)) void __cupbop_tma_load(void *smem, const void *desc,
                                                                           void *mbar, uint32_t rank, int32_t c0,
                                                                           int32_t c1, int32_t c2, int32_t c3,
                                                                           int32_t c4) {
#if defined(VX_CFG_EXT_DXA_ENABLE) || defined(VX_CFG_EXT_DXA_ENABLED)
  const cupbop_tmap *t = cupbop_tmap_of(desc, rank);
  const uint32_t slot = cupbop_tma_slot(t);
  if (cupbop_tma_dxa_ok(slot, smem, c0, c1, c2, c3, c4)) {
    const uint32_t hw = cupbop_mbar_hw(cupbop_mbar_rec(mbar));
    vx_barrier_expect_tx((int)hw, 1);
    cupbop_tma_dxa_issue(slot & 15u, hw, smem, rank, (uint32_t)c0, (uint32_t)c1, (uint32_t)c2, (uint32_t)c3,
                         (uint32_t)c4);
    return;
  }
#endif
  (void)mbar;
  cupbop_tma_box(smem, desc, rank, c0, c1, c2, c3, c4, 0);
}
// The DXA releases its event on the barrier when its last shared-memory write is sent, and those writes take
// the LMEM port first, so a transfer can complete before the issuing thread's following arrive (which reads the
// mbarrier record from shared memory): with no arrival yet the release flips the phase, the arrive flips it
// back, and the waiters hang. A copy the translator knows is followed by a moved arrive (async design §5.3)
// therefore only registers its event here and queues the issue; that arrive arrives first (__cupbop_mbar_arrive*_m),
// and then the whole warp, converged again after the arrive's region, issues the queue (__cupbop_txq_issue, placed by
// the translator: async_ptx.cpp, placeIssue): every expect_tx, then the arrival, then the transfers.
// The queue is a per-thread stack object the translator allocates and initializes (async_ptx.cpp txQueue).
// The translator numbers
// the TMA loads of one moved arrive 0..K-1 (async_ptx.cpp, queueCopies): load j fills entry j, and the issue after the
// arrive issues the valid entries among 0..K-1 and clears them. Every access has a constant offset, so after inlining SROA
// keeps the queue in registers: no stack traffic and no loop on the path of a transfer. An entry past the queue (also
// when the translator finds no converged issue point), or a load the DXA cannot take, copies
// synchronously.
#define CUPBOP_TXQ_N 4
typedef struct cupbop_txq {
  struct { void *smem; uint32_t meta, bytes, valid; int32_t c[5]; void *mbar; } e[CUPBOP_TXQ_N];
} cupbop_txq;
static_assert(__builtin_offsetof(cupbop_txq, e[0].bytes) == 12 &&
              __builtin_offsetof(cupbop_txq, e[0].valid) == 16 && sizeof(cupbop_txq) == 192,
              "cupbop_txq: the translator's queue layout (async_ptx.cpp txQueue)");
// The DXA slot of a tensor map (0xFFFFFFFF: none), which the host sets at launch: the translator reads it once, at the
// kernel's entry, when the tensor map is a kernel parameter, so that a transfer does not wait on the loads of the record.
extern "C" __attribute__((always_inline)) uint32_t __cupbop_tma_slot(const void *desc, uint32_t rank) {
#if defined(VX_CFG_EXT_DXA_ENABLE) || defined(VX_CFG_EXT_DXA_ENABLED)
  return cupbop_tma_slot(cupbop_tmap_of(desc, rank));
#else
  (void)desc; (void)rank;
  return 0xFFFFFFFFu;
#endif
}
// j: the queue entry; id: the mbarrier's Vortex barrier number when the translator knows it (finalize_mbarrier_ids), else
// 0xFFFFFFFF and the record holds it; slot: __cupbop_tma_slot of desc.
extern "C" __attribute__((always_inline, convergent)) void __cupbop_tma_load_qi(void *q_, uint32_t j, uint32_t id,
                                                                              uint32_t slot, void *smem,
                                                                              const void *desc, void *mbar,
                                                                              uint32_t rank, int32_t c0, int32_t c1,
                                                                              int32_t c2, int32_t c3, int32_t c4) {
  cupbop_txq *q = static_cast<cupbop_txq *>(q_);
  if (j < CUPBOP_TXQ_N) {
    // For __cupbop_txq_check only (CUPBOP_TMA_BYTE_CHECK=1 at translation). An overflow saturates and the check reports
    // it; without the check these stores are dead and the tensor-map reads fold away.
    const cupbop_tmap *t = cupbop_tmap_of(desc, rank);
    uint64_t bytes = t->elem;
    for (uint32_t dim = 0; dim < rank; ++dim) bytes *= t->box[dim];
    q->e[j].mbar = mbar;
    q->e[j].bytes = bytes > UINT32_MAX ? UINT32_MAX : (uint32_t)bytes;
  }
#if defined(VX_CFG_EXT_DXA_ENABLE) || defined(VX_CFG_EXT_DXA_ENABLED)
  if ((j < CUPBOP_TXQ_N) & cupbop_tma_dxa_ok(slot, smem, c0, c1, c2, c3, c4)) {
    const uint32_t hw = id != 0xFFFFFFFFu ? (id << 8) + (uint32_t)csr_read_nv(VX_CSR_CTA_ID) : cupbop_mbar_hw(cupbop_mbar_rec(mbar));
    vx_barrier_expect_tx((int)hw, 1);
    auto &e = q->e[j < CUPBOP_TXQ_N ? j : 0];
    e.smem = smem; e.meta = (hw << 4) | (slot & 15u); e.valid = 1;
    e.c[0] = c0; e.c[1] = c1; e.c[2] = c2; e.c[3] = c3; e.c[4] = c4;
    return;
  }
#endif
  (void)q_; (void)j; (void)id; (void)slot; (void)mbar;
  cupbop_tma_box(smem, desc, rank, c0, c1, c2, c3, c4, 0);
}

extern "C" __attribute__((always_inline, convergent)) void __cupbop_txq_check(void *q_, uint32_t count, void *mbar,
                                                                               uint32_t expected, uint32_t counted) {
  cupbop_txq *q = static_cast<cupbop_txq *>(q_);
  uint64_t bytes = 0;
  for (uint32_t j = 0; j < CUPBOP_TXQ_N; ++j) {
    if (j >= count) break;
    const auto entry_bytes = q->e[j].bytes;
    if (entry_bytes == UINT32_MAX) cupbop_async_fail("tensor copy bytes overflow mbarrier transaction", j, count);
    if (counted && entry_bytes && q->e[j].mbar != mbar)
      cupbop_async_fail("TMA copy and mbarrier.arrive.expect_tx target different barriers", j, count);
    bytes += entry_bytes;
    q->e[j].bytes = 0;
  }
  if (counted && bytes != expected)
    cupbop_async_fail("TMA copies do not balance mbarrier.arrive.expect_tx bytes", bytes, expected);
}
// The DXA issue of a moved arrive's queued copies (entries 0..K-1), by every lane of a converged warp: the translator
// calls it where the warp is converged after the arrive's region (async_ptx.cpp, placeIssue). Only lane 0 queues a DXA
// transfer (cupbop_tma_dxa_ok), so a vote tells the whole warp whether lane 0 holds entry j, and lane 0 is WGATHER's
// source lane. Every branch here is uniform: the vote, and wide (bit j: entry j's rank > 2, a constant of the
// translator), so that no lane takes another path to the issue.
// The back end cannot see through a vote's inline asm that the result is the same in every lane, and would put a split/join
// around each branch on it. llvm.riscv.vx.uniform (the intrinsic translator mark_uniform_branches puts on uniform branch
// conditions) tells it. (An __UNIFORM__ variable did the same but kept a stack slot written at every vote: async_tg3 +7.6%
// instead of +2.7% against the issue under the elected thread's mask; with split/join, +4.8%.)
extern "C" bool cupbop_vx_uniform(bool) __asm__("llvm.riscv.vx.uniform.i1.i1");
extern "C" __attribute__((always_inline, convergent)) void __cupbop_txq_issue(void *q_, uint32_t K, uint32_t wide) {
#if defined(VX_CFG_EXT_DXA_ENABLE) || defined(VX_CFG_EXT_DXA_ENABLED)
  cupbop_txq *q = (cupbop_txq *)q_;
  // one vote for the warps that queued nothing (all but the issuing one), then one per entry (unrolled, K and wide are
  // constants)
  uint32_t v = 0;
  for (uint32_t j = 0; j < CUPBOP_TXQ_N; ++j)
    if (j < K) v |= q->e[j].valid;
  if (K == 1 || cupbop_vx_uniform(vx_vote_any((int)v) != 0))
    for (uint32_t j = 0; j < CUPBOP_TXQ_N; ++j)
      if (j < K && cupbop_vx_uniform(vx_vote_any((int)q->e[j].valid) != 0))
        cupbop_tma_dxa_issue_meta(q->e[j].meta, q->e[j].smem, (wide >> j) & 1u ? 3u : 2u, (uint32_t)q->e[j].c[0],
                                  (uint32_t)q->e[j].c[1], (uint32_t)q->e[j].c[2], (uint32_t)q->e[j].c[3],
                                  (uint32_t)q->e[j].c[4]);
  for (uint32_t j = 0; j < CUPBOP_TXQ_N; ++j)
    if (j < K) q->e[j].valid = 0; // by every lane: after inlining a constant, not a value carried to the next issue
#else
  (void)q_; (void)K; (void)wide;
#endif
}
// ---- the direct DXA form of an elected TMA load (translator async_direct.cpp, CUPBOP_TMA_DIRECT=1) ----------------------
// Every thread of the CTA calls it, with its warp converged, and `when`, the slot (__cupbop_tma_slot), the barrier
// (__vx_dxa_barrier_id), the destination and the coordinates are the same in every thread: the translator checked.
// When `when` holds, the CTA's first warp makes the one transfer and registers it on the barrier; every warp then waits
// with __vx_dxa_wait(bar). There is no mbarrier record: the barrier's number is the translator's constant, and the
// hardware barrier holds the phase and the pending transfers.
// A tensor map without a DXA slot (software mode), or a negative coordinate (the DXA takes unsigned ones): lane 0 of
// that warp copies the box in place of the transfer. The warp arrives at the wait only after it, so the wait still
// orders the copy before every read.
// Both tests have one value in every lane of a warp, which the back end cannot see through the CSR read and the
// arguments: without the marks it puts a split/join around each. CUPBOP_TMA_DIRECT_UNIFORM=0 at the kernel compile
// leaves them unmarked (measurement). CUPBOP_TMA_DIRECT_SOFT=0 compiles the software copy out, to measure what its
// presence costs the DXA path: such a kernel is wrong on a tensor map without a slot.
#if !defined(CUPBOP_TMA_DIRECT_UNIFORM) || CUPBOP_TMA_DIRECT_UNIFORM
#define CUPBOP_TMA_DIRECT_U(c) cupbop_vx_uniform(c)
#else
#define CUPBOP_TMA_DIRECT_U(c) (c)
#endif
// cupbop_tma_dxa_ok for a converged warp: without the lane test (lane 0 is WGATHER's source lane)
static __attribute__((always_inline)) inline bool cupbop_tma_dxa_ok_warp(uint32_t slot, const void *smem, int32_t c0,
                                                                       int32_t c1, int32_t c2, int32_t c3,
                                                                       int32_t c4) {
#ifdef VX_DXA_SWIZZLE_128B
  const bool aligned = !(slot & cupbop_dxa_swizzle_flag) || !(reinterpret_cast<uintptr_t>(smem) & 127u);
  return (slot < 32u) & aligned & ((c0 | c1 | c2 | c3 | c4) >= 0);
#else
  (void)smem;
  return (slot < 16u) & ((c0 | c1 | c2 | c3 | c4) >= 0);
#endif
}
extern "C" __attribute__((always_inline, convergent)) void __cupbop_tma_direct(uint32_t when, uint32_t slot,
                                                                             uint32_t bar, void *smem,
                                                                             const void *desc, uint32_t rank,
                                                                             int32_t c0, int32_t c1, int32_t c2,
                                                                             int32_t c3, int32_t c4) {
  if (CUPBOP_TMA_DIRECT_U((when == 0) | ((uint32_t)csr_read_nv(VX_CSR_CTA_RANK) != 0))) return;
#if defined(VX_CFG_EXT_DXA_ENABLE) || defined(VX_CFG_EXT_DXA_ENABLED)
  if (CUPBOP_TMA_DIRECT_U(cupbop_tma_dxa_ok_warp(slot, smem, c0, c1, c2, c3, c4))) {
    vx_barrier_expect_tx((int)bar, 1);
    cupbop_tma_dxa_issue(slot & 15u, bar, smem, rank, (uint32_t)c0, (uint32_t)c1, (uint32_t)c2, (uint32_t)c3,
                         (uint32_t)c4);
    return;
  }
#endif
  (void)slot; (void)bar;
#if !defined(CUPBOP_TMA_DIRECT_SOFT) || CUPBOP_TMA_DIRECT_SOFT
  if (vx_thread_id() == 0) cupbop_tma_box(smem, desc, rank, c0, c1, c2, c3, c4, 0);
#else
  (void)desc;
#endif
}
// p active threads arriving cnt times each, of a warp: the general case of __cupbop_mbar_arrive (popcount, which is a
// sequence of ALU operations on a core without Zbb), out of line so that the one-thread path does not compute it
static __attribute__((noinline)) uint32_t cupbop_mbar_arrivals(uint32_t m, uint32_t cnt) {
  return (uint32_t)__builtin_popcount(m) * cnt;
}
// The moved arrive (cnt thread arrivals by each active thread). single: the translator proved that one thread of the
// block executes it (Triton's TMA issue), so p = cnt; otherwise a warp of one active thread is found at run time. For
// p = 1 the warp arrivals are the expected count n itself: no division.
static __attribute__((always_inline)) inline uint32_t cupbop_mbar_arrive_moved(void *bar, uint32_t cnt, uint32_t single) {
  const uint32_t rec = cupbop_mbar_rec(bar);
  const uint32_t n = (rec >> 4) & 0xFFFFFu;
  uint32_t p = cnt;
  if (!single) {
    const uint32_t m = (uint32_t)vx_active_threads();
    if (m & (m - 1u)) p = cupbop_mbar_arrivals(m, cnt);
  }
  uint32_t w = n;
  if (p != 1u) {
    if (p == 0 || n % p) cupbop_async_fail("mbarrier arrivals of a warp do not divide the expected count", n, p);
    w = n / p;
  }
  return (uint32_t)vx_barrier_arrive((int)cupbop_mbar_hw(rec), (int)w) & 1u;
}
// The moved arrive of queued copies; their issue follows, by the converged warp (__cupbop_txq_issue)
extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_mbar_arrive_m(uint32_t single, void *bar, uint32_t cnt) {
  return cupbop_mbar_arrive_moved(bar, cnt, single);
}
// arrive.expect_tx: one arrival per thread; the transaction is the queued copies (or synchronous ones, done already)
extern "C" __attribute__((always_inline, convergent)) uint32_t __cupbop_mbar_arrive_tx_m(uint32_t single, void *bar,
                                                                                        uint32_t bytes) {
  (void)bytes;
  return cupbop_mbar_arrive_moved(bar, 1, single);
}
// cp.async.bulk.tensor.<rank>d shared -> global
extern "C" __attribute__((always_inline)) void __cupbop_tma_store(const void *desc, void *smem, uint32_t rank,
                                                                int32_t c0, int32_t c1, int32_t c2, int32_t c3,
                                                                int32_t c4) {
  cupbop_tma_box(smem, desc, rank, c0, c1, c2, c3, c4, 1);
}
// cp.async.bulk (non-tensor, any direction): size a multiple of 16, both addresses 16-byte aligned
extern "C" __attribute__((noinline)) void __cupbop_bulk_copy(void *dst, const void *src, uint32_t bytes) {
  if ((bytes & 15u) || (((uintptr_t)dst | (uintptr_t)src) & 15u))
    cupbop_async_fail("cp.async.bulk needs 16-byte aligned addresses and a multiple of 16 bytes",
                      (uint32_t)(uintptr_t)dst, bytes);
  uint64_t *d = (uint64_t *)dst;
  const uint64_t *s = (const uint64_t *)src;
  for (uint32_t i = 0; i < bytes / 8; ++i) d[i] = s[i];
}

extern "C" __attribute__((noinline, convergent)) void __cupbop_tensormap_publish(void *dst, const void *src) {
  static_assert(sizeof(cupbop_tmap) == 128, "TMA descriptors are 128 bytes");
  if (!__cupbop_elect_sync(UINT32_MAX)) return;
  if (!dst || !src || (((uintptr_t)dst | (uintptr_t)src) & 15u))
    cupbop_async_fail("tensor-map publication needs aligned shared and global addresses",
                      (uint32_t)(uintptr_t)dst, (uint32_t)(uintptr_t)src);
  const auto *source = static_cast<const cupbop_tmap *>(src);
  if (source->magic != CUPBOP_TMAP_MAGIC || source->rank < 1 || source->rank > 5 ||
      (source->mode != CUPBOP_TMAP_MODE_SW && source->mode != CUPBOP_TMAP_MODE_DXA))
    cupbop_async_fail("tensor-map publication needs a complete CuPBoP tensor-map record", source->magic, source->rank);
  __cupbop_bulk_copy(dst, src, sizeof(cupbop_tmap));
  auto *published = static_cast<cupbop_tmap *>(dst);
  // Consumers follow self. A dynamically published map has no host-registered DXA slot.
  published->self = (uintptr_t)published;
  published->mode = CUPBOP_TMAP_MODE_SW;
  published->dxa_slot = UINT32_MAX;
  vx_fence();
}

extern "C" void __cupbop_tensor_reduce(const void *desc,void *src,unsigned rank,int c0,int c1,int c2,int c3,int c4,unsigned op) {
  const unsigned t = cupbop_tmap_of(desc,rank)->dtype;
  const bool supported = op == ReduceAdd ? (t == 2 || t == 3 || t == 4 || t == 6 || t == 7 || t == 9) :
                         op == ReduceMin || op == ReduceMax ? (t >= 2 && t <= 6) || t == 9 :
                         op == ReduceInc || op == ReduceDec ? t == 2 : t >= 2 && t <= 5;
  if (!supported) cupbop_async_fail("invalid tensor reduction operation or element type",op,t);
  cupbop_tma_box(src,desc,rank,c0,c1,c2,c3,c4,int(op)+2);
}
