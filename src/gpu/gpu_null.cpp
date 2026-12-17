#include <algorithm>
#include <vector>
// Native runtime: provisional "null" GPU. Consumes the PM4 ring buffer, performs the memory-visible
// side effects the game synchronises on (fences, swaps, interrupts), and draws nothing yet.
// Replaced by the native renderer in phase 3.
#define NOMINMAX
#include "../kernel/kernel.h"
#include "../runtime/runtime.h"
#include "native_graphics.h"
#include "tsc.h"
#include <windows.h>
#include <atomic>
#include <thread>

namespace nx { void SprofStartForThisThread(); }
using namespace nx;
#define A(n) ctx.r##n
static inline void ret(PPCContext& c, uint64_t v) { c.r3.u64 = v; }

namespace {

constexpr uint32_t kRegCpRbWptr = 0x01C5, kRegCpRbRptr = 0x01C4, kRegCohrStatusHost = 0x0A31;

struct Gpu {
  uint32_t ring_base = 0, ring_dwords = 0, rptr_wb = 0, wb_block_log2 = 0;
  uint32_t irq_cb = 0, irq_data = 0;
  std::atomic<uint32_t> wptr{0};
  std::atomic<uint32_t> rptr{0};
  uint64_t submit_seq = 0, done_seq = 0; std::condition_variable done_cv;  // GpuWaitForSubmitted (under mu)
  std::atomic<uint32_t> swaps{0};
  std::atomic<uint32_t> vblanks{0};
  std::atomic<uint64_t> packets{0};
  std::mutex mu; std::condition_variable cv;
  std::mutex execution_mu;  // ring reinitialization must not race packet execution
  std::atomic<uint32_t> generation{0};
  std::atomic<bool> resetting{false};
  // Flat register file (was a std::map: ~15 ms/frame for the ~400k constant/register writes of a heavy frame).
  struct RegFile { std::vector<uint32_t> v = std::vector<uint32_t>(0x10000, 0); uint32_t& operator[](uint32_t r) { return v[r & 0xFFFF]; } size_t count(uint32_t) const { return 1; } };
  std::mutex reg_mu; RegFile regs;
  std::mutex irq_mu;
  std::atomic<bool> started{false};
  uint32_t sample_count_addr = 0;
  uint64_t bin_mask = 0xFFFFFFFFull, bin_select = 0xFFFFFFFFull;
  // Hang diagnostics (GpuLogState): what the command processor is executing right now.
  std::atomic<uint32_t> cur_op{0}, cur_ib{0}, cur_ib_n{0};
  std::atomic<uint32_t> wait_info{0}, wait_addr{0}, wait_ref{0}, wait_mask{0}, wait_val{0}; std::atomic<uint64_t> wait_spins{0}; std::atomic<const uint32_t*> wait_pkt{nullptr};
} g;
thread_local uint32_t executing_generation = 0;

inline uint8_t* PhysPtr(uint32_t a) { return GetMemory().phys_base() + (a & 0x1FFFFFFF); }
inline uint32_t PRead(uint32_t a) { return __builtin_bswap32(*(uint32_t*)PhysPtr(a)); }

// All register writes must apply memory-visible side effects, including writes
// from PM4 and CPU MMIO. The driver uses scratch writeback as GPU semaphores.
static thread_local uint32_t wr_src_op = 0, wr_src_addr = 0;
static thread_local bool cp_thread = false;  // CommandProcessorMain (owns the D3D11 context)  // diagnostic: packet that is writing registers
static void WriteRegisterLocked(uint32_t reg, uint32_t value);
void WriteRegister(uint32_t reg, uint32_t value) {
  std::lock_guard lk(g.reg_mu);
  WriteRegisterLocked(reg, value);
}
// Logging-only diagnostics of a few constant registers (c20.w exposure, PS c509..c511 under NX_TRACE_FRAME).
static void RegDiag(uint32_t reg, uint32_t value) {
  if (reg == 0x4453 || reg == 0x4053) {  // diagnostic: PS/VS c20.w (PS base 256) - exposure-like constant, 16 here vs 1.35 in ReX
    static uint32_t lastv[2] = {0xFFFFFFFF, 0xFFFFFFFF}; static unsigned n = 0; uint32_t k = reg == 0x4453;
    static uint64_t last_swap = ~0ull; uint64_t sw = g.swaps.load(); (void)n;
    if (lastv[k] != value && value != 0x3F800000u && (last_swap == ~0ull || sw >= last_swap + 15)) { last_swap = sw; float f; memcpy(&f, &value, 4); Log("nx: C20W reg=%04X value=%08X (%g) op=%02X src=%08X swap=%llu", reg, value, f, wr_src_op, wr_src_addr, (unsigned long long)g.swaps.load()); }
    lastv[k] = value;
  }
  if (reg >= 0x4000 + 509 * 4 && reg < 0x4000 + 512 * 4) { static uint32_t last[12]; static bool init = false; static unsigned cwlog = 0; if (!init) { memset(last, 0xAB, sizeof last); init = true; } uint32_t k = reg - (0x4000 + 509 * 4); if (last[k] != value) { last[k] = value; static const char* tf = getenv("NX_TRACE_FRAME"); if (tf && (uint64_t)g.swaps >= (uint64_t)atoll(tf) - 1 && (uint64_t)g.swaps <= (uint64_t)atoll(tf) + 1 && cwlog++ < 3000) Log("nx: PSCONST write c%u.%u = %08X (%g)", (reg - 0x4000) / 4, (reg - 0x4000) & 3, value, *(float*)&value); } }
}
// RegDiag only logs (C20W / NX_TRACE_FRAME PSCONST); it ran for every register write (~3% of the CP thread, sprof2).
static const bool reg_diag = getenv("NX_REGDIAG") != nullptr || getenv("NX_TRACE_FRAME") != nullptr;
static void WriteRegisterLocked(uint32_t reg, uint32_t value) {
  g.regs[reg] = value;
  if (reg_diag) RegDiag(reg, value);
  GraphicsRegister(reg, value);
  if (reg >= 0x0578 && reg <= 0x057F) {
    uint32_t index = reg - 0x0578;
    if (g.regs[0x01DC] & (1u << index)) {
      if (cp_thread) GraphicsMexPublish();  // scratch writeback = GPU semaphore the guest polls
      uint32_t addr = g.regs[0x01DD] + index * 4;
      *(volatile uint32_t*)PhysPtr(addr) = __builtin_bswap32(value);
      static unsigned logged = 0;
      if (logged++ < 32) Log("nx: GPU scratch addr=%08X value=%08X", addr, value);
    }
  }
  if (reg == 0x2325) g.sample_count_addr = value;
}

uint32_t GpuSwap32(uint32_t v, uint32_t endian) {
  switch (endian & 3) {
    case 1: return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);                       // 8in16
    case 2: return __builtin_bswap32(v);                                                    // 8in32
    case 3: return (v << 16) | (v >> 16);                                                   // 16in32
    default: return v;
  }
}

void DispatchInterrupt(uint32_t source, uint32_t cpu) {
  std::lock_guard lk(g.irq_mu);
  if (!g.irq_cb) return;
  auto* thread = CurrentThread();
  PPCContext* c = thread->ctx;
  // sub_82D20310 clears 1 << PCR.current_cpu from the scratch interrupt mask.
  // Dispatch on the CPU requested by PM4, with the interrupt TLS convention.
  struct RestorePcr {
    uint32_t pcr, tls; uint8_t cpu;
    ~RestorePcr() { wr32(pcr, tls); wr8(pcr + 0x10C, cpu); }
  } restore{thread->pcr, rd32(thread->pcr), rd8(thread->pcr + 0x10C)};
  wr8(thread->pcr + 0x10C, (uint8_t)cpu);
  wr32(thread->pcr, 0);
  // The D3D handler ignores source 0 unless VBLANK_VLINE_STATUS is asserted.
  if (source == 0) WriteRegister(0x1951, 1);
  c->r3.u64 = source; c->r4.u64 = g.irq_data;
  CallGuest(*c, g.irq_cb);
  if (source == 0) WriteRegister(0x1951, 0);
}

// Executes packets in [rd, wr) of a dword buffer at host pointer `buf`. Returns number of dwords consumed.
struct Reader { const uint32_t* p; uint32_t n; };

void ExecuteIndirect(uint32_t guest_addr, uint32_t dwords);

// Decoded packet processing shared by the ring and indirect buffers.
void ProcessPacket(uint32_t hdr, const uint32_t* d) {
  ++g.packets;
  uint32_t type = hdr >> 30;
  if (type != 3) return;
  uint32_t op = (hdr >> 8) & 0x7F, count = ((hdr >> 16) & 0x3FFF) + 1;
  g.cur_op.store(op, std::memory_order_relaxed);
  auto D = [&](uint32_t i) { return __builtin_bswap32(d[i]); };
  // Predicated state packets must be skipped too, not just draw calls.
  if ((hdr & 1) && (!(g.bin_mask & g.bin_select) || op == 0x64)) return;
  static unsigned trace_packets = 0;
  if (trace_packets++ < 160) {
    std::string words;
    for (uint32_t i = 0; i < count && i < 8; ++i) { char s[16]; snprintf(s, sizeof s, " %08X", D(i)); words += s; }
    Log("nx: PM4 op=%02X count=%u data:%s", op, count, words.c_str());
  }
  switch (op) {
    case 0x50: g.bin_mask = (uint64_t(D(0)) << 32) | D(1); break;
    case 0x51: g.bin_select = (uint64_t(D(0)) << 32) | D(1); break;
    case 0x60: g.bin_mask = (g.bin_mask & 0xFFFFFFFF00000000ull) | D(0); break;
    case 0x61: g.bin_mask = (g.bin_mask & 0xFFFFFFFFull) | (uint64_t(D(0)) << 32); break;
    case 0x62: g.bin_select = (g.bin_select & 0xFFFFFFFF00000000ull) | D(0); break;
    case 0x63: g.bin_select = (g.bin_select & 0xFFFFFFFFull) | (uint64_t(D(0)) << 32); break;
    case 0x27: {  // shader code in physical memory
      GraphicsShader(D(0) & 3, (const uint32_t*)PhysPtr(D(0) & ~3u), D(1) & 0xFFFF);
      break; }
    case 0x2B: {
      uint32_t length = D(1) & 0xFFFF;
      if (length <= count - 2) GraphicsShader(D(0), d + 2, length);
      break; }
    case 0x2D: case 0x2F: {
      uint32_t offset = D(op == 0x2F ? 1 : 0), index = offset & 0x7FF;
      static constexpr uint32_t bases[] = {0x4000, 0x4800, 0x4900, 0x4908, 0x2000};
      uint32_t kind = (offset >> 16) & 0xFF;
      if (kind < 5) {
        uint32_t n = op == 0x2F ? D(2) & 0xFFF : count - 1;
        wr_src_op = op; wr_src_addr = op == 0x2F ? (D(0) & 0x3FFFFFFF) : 0;
        std::lock_guard lk(g.reg_mu);
        for (uint32_t i = 0; i < n; ++i)
          WriteRegisterLocked(bases[kind] + index + i, op == 0x2F ? PRead((D(0) & 0x3FFFFFFF) + i * 4) : D(i + 1));
        wr_src_op = 0; wr_src_addr = 0;
      }
      break; }
    case 0x21: {   // REG_RMW
      uint32_t info = D(0), am = D(1), om = D(2), v;
      { std::lock_guard lk(g.reg_mu); v = g.regs[info & 0x1FFF]; if ((info >> 31) & 1) am = g.regs[am & 0x1FFF]; if ((info >> 30) & 1) om = g.regs[om & 0x1FFF]; }
      WriteRegister(info & 0x1FFF, (v & am) | om);
      break; }
    case 0x55: case 0x56: {
      uint32_t index = D(0) & 0xFFFF;
      wr_src_op = op; wr_src_addr = 0;
      { std::lock_guard lk(g.reg_mu); for (uint32_t i = 1; i < count; ++i) WriteRegisterLocked(index + i - 1, D(i)); }
      break; }
    case 0x22: case 0x36: {
      uint32_t first = op == 0x22 ? 1 : 0;
      GraphicsDraw(D(first), count > first + 1 ? D(first + 1) : 0, count > first + 2 ? D(first + 2) : 0, count > first + 1 ? d + first + 1 : nullptr, count > first + 1 ? count - first - 1 : 0);
      break; }
    case 0x54: {   // INTERRUPT (cpu mask)
      GraphicsMexPublish();
      uint32_t mask = D(0);
      for (int n = 0; n < 6; n++) if (mask & (1u << n)) DispatchInterrupt(1, n);
      break; }
    case 0x64: {   // XE_SWAP
      GraphicsMexPublish();
      g.swaps++;
      GraphicsPresent(count > 1 ? D(1) : 0, count > 2 ? D(2) : 0, count > 3 ? D(3) : 0);
      break; }
    case 0x3F: case 0x37:   // INDIRECT_BUFFER(_PFD): (addr, size_dwords)
      ExecuteIndirect(D(0), D(1) & 0xFFFFF);
      break;
    case 0x3C: {   // WAIT_REG_MEM
      uint32_t info = D(0), addr = D(1), ref = D(2), mask = D(3);
      static unsigned logged = 0;
      if (logged++ < 64) Log("nx: GPU WAIT info=%08X addr=%08X ref=%08X mask=%08X", info, addr, ref, mask);
      bool mem = (info & 0x10) != 0;
      struct WaitTimer { LARGE_INTEGER a; WaitTimer() { QueryPerformanceCounter(&a); } ~WaitTimer() { LARGE_INTEGER b, fq; QueryPerformanceCounter(&b); QueryPerformanceFrequency(&fq); PerfAddCp(0, (uint64_t)((b.QuadPart - a.QuadPart) * 1000000 / fq.QuadPart)); } } wait_timer;
      g.wait_info = info; g.wait_addr = addr; g.wait_ref = ref; g.wait_mask = mask; g.wait_spins = 0; g.wait_pkt = d;
      for (int spin = 0;; spin++) {
        if (g.resetting || executing_generation != g.generation.load()) return;
        if (spin && (spin & 63) == 0) {  // the guest may still be patching this packet in memory: wait on what it says now
          const volatile uint32_t* vd = d;
          uint32_t i2 = __builtin_bswap32(vd[0]), a2 = __builtin_bswap32(vd[1]), r2 = __builtin_bswap32(vd[2]), m2 = __builtin_bswap32(vd[3]);
          if (i2 != info || a2 != addr || r2 != ref || m2 != mask) {
            static unsigned changed = 0;
            if (changed++ < 32) Log("nx: GPU WAIT packet changed while waiting (spin %d): info=%08X addr=%08X ref=%08X mask=%08X -> info=%08X addr=%08X ref=%08X mask=%08X",
                                    spin, info, addr, ref, mask, i2, a2, r2, m2);
            info = i2; addr = a2; ref = r2; mask = m2; mem = (info & 0x10) != 0;
            g.wait_info = info; g.wait_addr = addr; g.wait_ref = ref; g.wait_mask = mask;
          }
        }
        uint32_t v;
        if (mem) v = GpuSwap32(*(volatile uint32_t*)PhysPtr(addr & ~3u), addr & 3);
        else { std::lock_guard lk(g.reg_mu); v = g.regs.count(addr) ? g.regs[addr] : 0; if (addr == kRegCohrStatusHost) v &= 0x7FFFFFFF; }
        bool ok = false; uint32_t m = v & mask;
        if (mem && spin == 0 && logged <= 64) Log("nx: GPU WAIT initial value=%08X", v);
        switch (info & 7) { case 0: ok = false; break; case 1: ok = m < ref; break; case 2: ok = m <= ref; break; case 3: ok = m == ref; break;
          case 4: ok = m != ref; break; case 5: ok = m >= ref; break; case 6: ok = m > ref; break; default: ok = true; }
        if (ok) break;
        g.wait_val.store(v, std::memory_order_relaxed); g.wait_spins.store((uint64_t)spin + 1, std::memory_order_relaxed);
        GraphicsServiceMex(true);
        if (spin < 200) _mm_pause(); else Sleep(0);
      }
      break; }
    case 0x3D: {   // MEM_WRITE
      GraphicsMexPublish();
      uint32_t addr = D(0);
      for (uint32_t i = 1; i < count; i++, addr += 4) *(uint32_t*)PhysPtr(addr & ~3u) = GpuSwap32(D(i), addr & 3) ;
      break; }
    case 0x45: {   // COND_WRITE
      uint32_t info = D(0), poll = D(1), ref = D(2), mask = D(3), waddr = D(4), wdata = D(5), v;
      if (info & 0x10) v = GpuSwap32(*(uint32_t*)PhysPtr(poll & ~3u), poll & 3); else { std::lock_guard lk(g.reg_mu); v = g.regs.count(poll) ? g.regs[poll] : 0; }
      uint32_t m = v & mask; bool ok = false;
      switch (info & 7) { case 0: ok = false; break; case 1: ok = m < ref; break; case 2: ok = m <= ref; break; case 3: ok = m == ref; break;
        case 4: ok = m != ref; break; case 5: ok = m >= ref; break; case 6: ok = m > ref; break; default: ok = true; }
      if (ok && (info & 0x100)) GraphicsMexPublish();
      if (ok) { if (info & 0x100) *(uint32_t*)PhysPtr(waddr & ~3u) = GpuSwap32(wdata, waddr & 3); else WriteRegister(waddr, wdata); }
      break; }
    case 0x58: {   // EVENT_WRITE_SHD
      GraphicsMexPublish();
      uint32_t init = D(0), addr = D(1), val = D(2);
      uint32_t data = ((init >> 31) & 1) ? g.vblanks.load() : val;
      *(uint32_t*)PhysPtr(addr & ~3u) = GpuSwap32(data, addr & 3);
      static unsigned logged = 0;
      if (logged++ < 64) Log("nx: GPU fence addr=%08X value=%08X", addr, data);
      break; }
    case 0x5A: {   // EVENT_WRITE_EXT: screen extents
      uint32_t addr = D(1) & ~3u;
      uint16_t ext[6] = {0, 0x1000 >> 3, 0, 0x1000 >> 3, 0, 1};
      for (int i = 0; i < 6; i++) ((uint16_t*)PhysPtr(addr))[i] = __builtin_bswap16(ext[i]);
      break; }
    case 0x5B: {   // EVENT_WRITE_ZPD: fake occlusion sample counts (see notes: thresholds 4000/5000)
      uint32_t addr = g.sample_count_addr;
      if (addr) {
        static uint32_t counter = 5000; static uint64_t total = 0;
        counter = counter <= 4000 ? 5000 : counter - 1; total += counter;
        uint32_t* out = (uint32_t*)PhysPtr(addr);   // xe_gpu_depth_sample_counts: Total_A/B and ZPass_A/B (64-bit each, BE)
        uint64_t be = __builtin_bswap64(total);
        for (int i = 0; i < 4; i++) memcpy(out + i * 2, &be, 8);
      }
      break; }
    default: break;   // draws, state, constants, etc.: ignored by the null GPU
  }
}

// CP profile (PERF5): time per type-3 opcode (exclusive of nested indirect buffers) and in type-0/1 register writes.
static uint64_t cpp_t[257], cpp_n[257]; static uint64_t cpp_child = 0;  // time of completed children at this level
static const bool cp_prof = getenv("NX_PERFPROF") != nullptr;  // PERF5 per-packet timing (QPC per packet costs ~4% of the CP)
static inline uint64_t CpQpc() { if (!cp_prof) return 0; return nx::Tsc(); }  // TSC ticks (QPC was ~6% of the CP)
static void CpProfDump() {
  static uint64_t last = 0, swaps0 = 0; uint64_t now = CpQpc(); const double fq = nx::TscPerSec();
  if (!last) { last = now; swaps0 = g.swaps; return; }
  if ((double)(now - last) < fq * 5) return;
  double f = std::max<double>(1.0, (double)(g.swaps - swaps0)), ms = 1000.0 / fq / f;
  std::vector<int> ix; for (int i = 0; i < 257; ++i) if (cpp_t[i]) ix.push_back(i);
  std::sort(ix.begin(), ix.end(), [](int a, int b) { return cpp_t[a] > cpp_t[b]; });
  char b[600]; int o = 0;
  for (size_t k = 0; k < ix.size() && k < 10; ++k) o += snprintf(b + o, sizeof b - o, " %s%02X:%.2fms/%.0f", ix[k] == 256 ? "reg" : "", ix[k] & 0xFF, cpp_t[ix[k]] * ms, cpp_n[ix[k]] / f);
  Log("nx: PERF5 cp per frame:%s", b);
  memset(cpp_t, 0, sizeof cpp_t); memset(cpp_n, 0, sizeof cpp_n); last = now; swaps0 = g.swaps;
}
void ExecuteBuffer(const uint32_t* base, uint32_t dwords) {
  uint32_t i = 0;
  while (i < dwords) {
    if (g.resetting || executing_generation != g.generation.load()) return;
    uint32_t hdr = __builtin_bswap32(base[i]);
    uint32_t type = hdr >> 30;
    uint32_t cnt = ((hdr >> 16) & 0x3FFF) + 1;
    if (type == 3) {
      GraphicsServiceMex(true);
      uint32_t op = (hdr >> 8) & 0x7F; uint64_t saved = cpp_child; cpp_child = 0; uint64_t t0 = CpQpc();
      ProcessPacket(hdr, base + i + 1);
      uint64_t dt = CpQpc() - t0; cpp_t[op] += dt - cpp_child; ++cpp_n[op]; cpp_child = saved + dt;
      if (op == 0x64) CpProfDump();
      i += 1 + cnt;
    }
    else if (type == 0) {   // register writes
      struct RegT { uint64_t t = CpQpc(); ~RegT() { uint64_t d = CpQpc() - t; cpp_t[256] += d; ++cpp_n[256]; cpp_child += d; } } reg_t;
      uint32_t reg = hdr & 0x7FFF; bool one = (hdr >> 15) & 1;
      wr_src_op = 0x100; wr_src_addr = 0;
      std::lock_guard lk(g.reg_mu);  // once per packet
      if (!one && reg >= 0x4000 && reg + cnt <= 0x4800) {  // float constants (~450k writes per heavy frame): one block call
        for (uint32_t k = 0; k < cnt; k++) g.regs[reg + k] = __builtin_bswap32(base[i + 1 + k]);
        GraphicsConstBlockBE(reg, base + i + 1, cnt);
        if (reg_diag) {
          for (uint32_t d : {0x4053u, 0x4453u}) if (d >= reg && d < reg + cnt) RegDiag(d, g.regs[d]);
          for (uint32_t d = std::max(reg, 0x47F4u); d < reg + cnt; ++d) RegDiag(d, g.regs[d]);
        }
      } else
      for (uint32_t k = 0; k < cnt; k++) {
        uint32_t val = __builtin_bswap32(base[i + 1 + k]); uint32_t r = one ? reg : reg + k;
        WriteRegisterLocked(r, val);
      }
      i += 1 + cnt;
    }
    else if (type == 1) {
      WriteRegister(hdr & 0x7FF, __builtin_bswap32(base[i + 1]));
      WriteRegister((hdr >> 11) & 0x7FF, __builtin_bswap32(base[i + 2]));
      i += 3;
    }
    else i += 1;
  }
}
void ExecuteIndirect(uint32_t guest_addr, uint32_t dwords) {
  uint32_t pa = g.cur_ib.exchange(guest_addr), pn = g.cur_ib_n.exchange(dwords);
  ExecuteBuffer((const uint32_t*)PhysPtr(guest_addr), dwords);
  g.cur_ib = pa; g.cur_ib_n = pn;
}

void CommandProcessorMain(PPCContext&) {
  cp_thread = true; nx::SprofStartForThisThread();
  // (2026-12-17 prio1: THREAD_PRIORITY_HIGHEST here made the drops worse; slow frames wait on the GPU, not on the CPU.)
  for (;;) {
    if (g.wptr.load() == g.rptr) GraphicsMexPublish();  // CP going idle: the guest may now read anything
    {
      std::unique_lock lk(g.mu);
      LARGE_INTEGER a, b, fq; QueryPerformanceCounter(&a);
      g.cv.wait(lk, [] { return (!g.resetting && g.wptr.load() != g.rptr) || GraphicsMexRequestPending(); });
      QueryPerformanceCounter(&b); QueryPerformanceFrequency(&fq); PerfAddCp((uint64_t)((b.QuadPart - a.QuadPart) * 1000000 / fq.QuadPart), 0);
      if (g.resetting || g.wptr.load() == g.rptr) { lk.unlock(); GraphicsServiceMex(); continue; }
    }
    std::lock_guard execution_lock(g.execution_mu);
    if (g.resetting) continue;
    executing_generation = g.generation.load();
    uint32_t wr, size = g.ring_dwords; uint64_t seq;
    { std::lock_guard lk(g.mu); wr = g.wptr.load(); seq = g.submit_seq; }
    static unsigned logged = 0;
    if (logged++ < 64) Log("nx: GPU ring base=%08X size=%X rd=%X wr=%X", g.ring_base, size, g.rptr.load(), wr);
    uint32_t* ring = (uint32_t*)PhysPtr(g.ring_base);
    while (g.rptr != wr) {
      if (g.resetting || executing_generation != g.generation.load()) break;
      uint32_t hdr = __builtin_bswap32(ring[g.rptr]);
      uint32_t type = hdr >> 30, cnt = ((hdr >> 16) & 0x3FFF) + 1;
      uint32_t total = (type == 3 || type == 0) ? 1 + cnt : (type == 1 ? 3 : 1);
      // Copy a (possibly wrapping) packet into a flat buffer.
      uint32_t tmp[0x4001 + 8];
      for (uint32_t k = 0; k < total && k < 0x4001 + 8; k++) tmp[k] = ring[(g.rptr + k) % size];
      ExecuteBuffer(tmp, total);
      if (g.resetting || executing_generation != g.generation.load()) break;
      g.rptr = (g.rptr + total) % size;
      if (g.rptr_wb) *(uint32_t*)PhysPtr(g.rptr_wb) = __builtin_bswap32(g.rptr);
    }
    if (g.rptr == wr) { std::lock_guard lk(g.mu); g.done_seq = std::max(g.done_seq, seq); g.done_cv.notify_all(); }
  }
}

void VBlankMain(PPCContext&) {
  LARGE_INTEGER f, t0; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
  uint64_t n = 0;
  for (;;) {
    n++;
    LARGE_INTEGER due; due.QuadPart = t0.QuadPart + (int64_t)(n * f.QuadPart / 60);
    for (;;) { LARGE_INTEGER c; QueryPerformanceCounter(&c); int64_t left = due.QuadPart - c.QuadPart; if (left <= 0) break; if (left > f.QuadPart / 500) Sleep(1); else _mm_pause(); }
    ++g.vblanks;
    if (g.irq_cb) DispatchInterrupt(0, 2);
  }
}

void EnsureStarted() {
  if (g.started.exchange(true)) return;
  StartHostGuestThread(CommandProcessorMain);
  StartHostGuestThread(VBlankMain);
}

}  // namespace

namespace nx {
std::atomic<const char*> g_cp_where{"-"};  // set by the D3D11 backend around calls that can block (shader wait, Map, Present)
void GpuLogState() {
  Log("nx: CP now op=%02X ib=%08X/%X where=%s | last WAIT_REG_MEM info=%08X addr=%08X ref=%08X mask=%08X value=%08X spins=%llu",
      g.cur_op.load(), g.cur_ib.load(), g.cur_ib_n.load(), g_cp_where.load(), g.wait_info.load(), g.wait_addr.load(), g.wait_ref.load(),
      g.wait_mask.load(), g.wait_val.load(), (unsigned long long)g.wait_spins.load());
  if (const uint32_t* wp = g.wait_pkt.load(); wp && g.cur_op.load() == 0x3C) {  // the packet as it is in memory now, with 8 dwords around it
    std::string w; for (int k = -9; k < 8; ++k) { char t[16]; snprintf(t, sizeof t, k == -1 ? " [%08X]" : " %08X", __builtin_bswap32(wp[k])); w += t; }
    Log("nx: CP wait packet in memory now:%s", w.c_str());
  }
  uint32_t rp = g.rptr.load(), wp = g.wptr.load(), size = g.ring_dwords;
  if (size && rp < size) {
    const uint32_t* ring = (const uint32_t*)PhysPtr(g.ring_base);
    uint32_t hdr = __builtin_bswap32(ring[rp]);
    uint32_t type = hdr >> 30, cnt = ((hdr >> 16) & 0x3FFF) + 1;
    uint32_t a = __builtin_bswap32(ring[(rp + 1) % size]);
    uint32_t b = __builtin_bswap32(ring[(rp + 2) % size]);
    uint32_t c = __builtin_bswap32(ring[(rp + 3) % size]);
    Log("nx: GPU progress swaps=%u vblanks=%u packets=%llu rptr=%X wptr=%X next=%08X type=%u count=%u data=%08X,%08X,%08X",
        g.swaps.load(), g.vblanks.load(), (unsigned long long)g.packets.load(), rp, wp, hdr, type, cnt, a, b, c);
  } else {
    Log("nx: GPU progress swaps=%u vblanks=%u packets=%llu rptr=%X wptr=%X ring=%X/%X",
        g.swaps.load(), g.vblanks.load(), (unsigned long long)g.packets.load(), rp, wp, g.ring_base, size);
  }
}
// Waits until the command processor has executed everything the guest submitted so far (ReX
// IGraphicsSystem::WaitForSubmittedCommands). False on timeout.
void GpuWakeCp() { std::lock_guard lk(g.mu); g.cv.notify_all(); }
bool GpuWaitForSubmitted(uint32_t timeout_ms) {
  std::unique_lock lk(g.mu);
  uint64_t target = g.submit_seq;
  if (g.wptr.load() == g.rptr.load()) return true;
  return g.done_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return g.done_seq >= target || g.resetting.load(); });
}
uint32_t GpuMmioRead(uint32_t addr) {
  uint32_t r = (addr & 0xFFFF) / 4;
  if (r == kRegCpRbRptr) return g.rptr;
  std::lock_guard lk(g.reg_mu); return g.regs[r];
}
void GpuMmioWrite(uint32_t addr, uint32_t value) {
  uint32_t r = (addr & 0xFFFF) / 4;
  if (r == kRegCpRbWptr) { { std::lock_guard lk(g.mu); g.wptr = value; ++g.submit_seq; } g.cv.notify_all(); return; }
  WriteRegister(r, value);
}
}  // namespace nx

// ------------------------------------------------------------------ Vd* imports
NX_IMPORT(VdInitializeEngines) { ret(ctx, 1); }
NX_IMPORT(VdShutdownEngines) {}
NX_IMPORT(VdGetGraphicsAsicID) { ret(ctx, 0x11); }
NX_IMPORT(VdEnableDisableClockGating) { ret(ctx, 0); }
NX_IMPORT(VdSetGraphicsInterruptCallback) { g.irq_cb = A(3).u32; g.irq_data = A(4).u32; EnsureStarted(); }
NX_IMPORT(VdInitializeRingBuffer) {
  g.resetting = true;
  ++g.generation;  // cancel a wait in the previous ring before acquiring execution_mu
  std::lock_guard execution_lock(g.execution_mu);
  std::lock_guard lk(g.mu);
  // CP_RB_CNTL encodes log2 of the number of 8-byte units, not bytes.
  g.ring_base = A(3).u32; g.ring_dwords = 1u << (A(4).u32 + 1);
  // The driver replaces the bootstrap ring during device initialization.
  // Both cursors belong to the new ring; retaining the old rptr executes stale packets.
  g.rptr = 0; g.wptr = 0;
  if (g.rptr_wb) *(uint32_t*)PhysPtr(g.rptr_wb) = 0;
  g.resetting = false;
  Log("nx: GPU initialize ring base=%08X size=%X", g.ring_base, g.ring_dwords);
}
NX_IMPORT(VdEnableRingBufferRPtrWriteBack) { g.rptr_wb = A(3).u32; g.wb_block_log2 = A(4).u32; }
NX_IMPORT(VdGetSystemCommandBuffer) {
  memset(host(A(3).u32), 0, 0x94); wr32(A(3).u32, 0xBEEF0000); wr32(A(4).u32, 0xBEEF0001);
}
NX_IMPORT(VdSetSystemCommandBufferGpuIdentifierAddress) {}
NX_IMPORT(VdIsHSIOTrainingSucceeded) { ret(ctx, 1); }
NX_IMPORT(VdRetrainEDRAM) { ret(ctx, 0); }
NX_IMPORT(VdRetrainEDRAMWorker) { ret(ctx, 0); }
NX_IMPORT(VdSetDisplayMode) { ret(ctx, 0); }
NX_IMPORT(VdPersistDisplay) {
  if (A(4).u32) { uint32_t p = GetMemory().AllocPhysical(64, 32, 0xC0000000); wr32(A(4).u32, p); }
  ret(ctx, 1);
}
NX_IMPORT(VdGetCurrentDisplayGamma) { wr32(A(3).u32, 2); float f = 2.22222233f; uint32_t b; memcpy(&b, &f, 4); wr32(A(4).u32, b); }
static void FillVideoMode(uint32_t p) {
  memset(host(p), 0, 0x30);
  wr32(p + 0, 1280); wr32(p + 4, 720); wr32(p + 8, 0);               // width, height, interlaced
  wr32(p + 12, 1); wr32(p + 16, 1);                                   // widescreen, hi-def
  float rr = 60.0f; uint32_t b; memcpy(&b, &rr, 4); wr32(p + 20, b);  // refresh
  wr32(p + 24, 1); wr32(p + 28, 0x4A); wr32(p + 32, 1);               // NTSC, unknown_0x8a, unknown_0x01
}
NX_IMPORT(VdQueryVideoMode) { FillVideoMode(A(3).u32); }
NX_IMPORT(VdQueryVideoFlags) { ret(ctx, 1 | 2); }
NX_IMPORT(VdGetCurrentDisplayInformation) {
  uint32_t p = A(3).u32; memset(host(p), 0, 0x58);
  wr16(p, 1280); wr16(p + 2, 720);
  wr32(p + 8 + 0x10, 1280); wr32(p + 8 + 0x14, 720);
  wr32(p + 0x18 + 8, 1); wr32(p + 0x28 + 8, 1);
  wr16(p + 0x40, 320); wr16(p + 0x42, 180); wr16(p + 0x44, 320); wr16(p + 0x46, 180);
  wr16(p + 0x48, 1280); wr16(p + 0x4A, 720); float rr = 60.0f; uint32_t b; memcpy(&b, &rr, 4); wr32(p + 0x4C, b); wr16(p + 0x56, 1280);
}
NX_IMPORT(VdInitializeScalerCommandBuffer) {
  uint32_t dptr = rd32(ctx.r1.u32 + 0x54 + 16), cnt = rd32(ctx.r1.u32 + 0x54 + 24);
  for (uint32_t i = 0; i < cnt; i++) wr32(dptr + i * 4, 0x80000000);
  ret(ctx, cnt);
}
NX_IMPORT(VdCallGraphicsNotificationRoutines) { ret(ctx, 0); }
NX_IMPORT(VdSwap) {
  // (buffer_ptr, fetch_ptr, unk2, unk3, unk4, frontbuffer_ptr, texture_format_ptr, color_space_ptr, width, height)
  uint32_t buf = A(3).u32, fetch = A(4).u32;
  memset(host(buf), 0, 64 * 4);
  uint32_t o = 0;
  auto w = [&](uint32_t v) { wr32(buf + o * 4, v); o++; };
  // Type-0 write of the 6 fetch-constant dwords (value is irrelevant to the null GPU), then XE_SWAP.
  w(0x00050000u | 0x4800); for (int i = 0; i < 6; i++) w(rd32(fetch + i * 4));
  w(0xC0036400u); w(0x43415753u);   // 'SWAP' signature
  w(GetMemory().PhysicalOf(rd32(A(8).u32))); w(rd32(rd32(ctx.r1.u32 + 0x54))); w(rd32(rd32(ctx.r1.u32 + 0x54 + 8)));
  while (o < 64) w(0x80000000u);
}
