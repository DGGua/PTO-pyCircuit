// Experimental Dhrystone driver for parallel-simulation exploration.
//
// Modes (argv[2]):
//   base    same Work/Step sequence as sim/dhry_sim.cpp (4 Work per cycle)
//   reuse   commit directly from the converged query (skips the identical
//           re-evaluation inside the commit Step)            -> 3 Work/cycle
//   shadow  reuse + a second model instance on another thread computes the
//           next cycle's first fixpoint query while the primary runs the
//           low-phase Step                                   -> ~2 Work on the critical path
//   verify  shadow + recompute that query on the primary and require an
//           identical result every cycle
//
// Every mode keeps the original fixpoint iteration and convergence test, the
// whole-system Precheck before Xfer, and both clock phases per cycle.
#include "pycircuit_system.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <immintrin.h>
#include <iostream>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace types = rv32i_core::types;
using Family = rv32i_core::core::pyc_family_Core<1>;
using BusWire = gfsim::wire<types::BusInputs>;
using ResWire = gfsim::wire<types::Pins>;
using StateWire = gfsim::wire<types::Machine>;
using BitWire = gfsim::wire<gfsim::Bits<1>>;

static BitWire bit(bool x) { return BitWire::known(gfsim::Bits<1>{x}); }
static std::uint64_t mixHash(std::uint64_t h, const gfsim::wire<rv32i_core::types::Pins> &w) {
  const auto p = w.packed();
  for (unsigned i = 0; i < 7; ++i) {
    h ^= p.value().word(i) + 0x9E3779B97F4A7C15ull * p.knownMask().word(i);
    h *= 0x100000001B3ull;
  }
  return h;
}
static std::uint64_t g_hash = 0xcbf29ce484222325ull;
static inline std::uint64_t tsc() { return __rdtsc(); }
static std::uint64_t T_wait = 0, T_query = 0, T_commit = 0, T_low = 0, T_shadow = 0;

// bus[67]=imem_ready bus[66:35]=imem_data bus[34]=imem_fault
// bus[33]=dmem_ready bus[32:1]=dmem_data bus[0]=dmem_fault
static void setBus(BusWire &bus, bool imemReady, std::uint32_t imemData, std::uint32_t dmemData) {
  std::uint64_t lo = 0, hi = 0;
  if (imemReady) hi |= std::uint64_t{1} << 3;
  lo |= std::uint64_t(imemData & 0x1FFFFFFFu) << 35;
  hi |= std::uint64_t(imemData >> 29) & 0x7u;
  lo |= std::uint64_t{1} << 33;
  lo |= std::uint64_t(dmemData) << 1;
  typename BusWire::packed_type::Mask value{0}, known{0}, z{0};
  value.setWord(0, lo);
  value.setWord(1, hi);
  known.setWord(0, ~0ull);
  known.setWord(1, 0xFull);
  bus = BusWire::fromPacked(BusWire::packed_type::fromMasks(value, known, z));
}

template <unsigned LOW, unsigned WIDTH> static std::uint64_t field(const ResWire &w) {
  const auto p = w.packed();
  std::uint64_t out = 0;
  for (unsigned i = 0; i < WIDTH; ++i) {
    const unsigned b = LOW + i;
    if (p.value().word(b / 64) & (std::uint64_t{1} << (b % 64))) out |= std::uint64_t{1} << i;
  }
  return out;
}

struct Pins {
  bool imem_valid, dmem_valid, dmem_write, retire_valid, retire_trap;
  std::uint32_t imem_address, dmem_address, dmem_data, dmem_mask;
};
static Pins pins(const ResWire &w) {
  return {field<417, 1>(w) != 0, field<384, 1>(w) != 0, field<383, 1>(w) != 0,
          field<314, 1>(w) != 0, field<45, 1>(w) != 0,
          static_cast<std::uint32_t>(field<385, 32>(w)), static_cast<std::uint32_t>(field<351, 32>(w)),
          static_cast<std::uint32_t>(field<319, 32>(w)), static_cast<std::uint32_t>(field<315, 4>(w))};
}

// Mirrors the generated rv32i_core::core::Core wrapper, but keeps the family
// accessible (state wire) and can skip a Work whose result is already present.
class Model final : public gfsim::SimModule {
public:
  explicit Model(std::string name)
      : gfsim::SimModule(name), impl(std::make_shared<Family>(name, nullptr)), instance_(std::move(name)) {}
  BusWire bus;
  BitWire clk, rst;
  ResWire result_0;
  StateWire result_1;
  std::shared_ptr<Family> impl;
  bool reuseEvaluated = false;  // next Work() reuses the evaluation already done

  void evaluate() {
    impl->bus.element(0) = bus;
    impl->pyc_7079635f636c6b.element(0) = clk;
    impl->pyc_7079635f727374.element(0) = rst;
    impl->Work();
    result_0 = impl->result_0.element(0);
    result_1 = impl->result_1.element(0);
  }
  void Work() override {
    if (reuseEvaluated) { reuseEvaluated = false; return; }
    evaluate();
  }
  void Xfer() noexcept override { impl->Xfer(); }
  void DiscardNext() noexcept override { reuseEvaluated = false; impl->DiscardNext(); }
  void Reset() noexcept override {
    impl->bus.element(0) = bus;
    impl->pyc_7079635f636c6b.element(0) = clk;
    impl->pyc_7079635f727374.element(0) = rst;
    impl->Reset();
  }
  bool HasWork() const noexcept override { return true; }
  // Same predicate as the generated Core::pyc_validate_checks.
  bool validate() const noexcept {
    if (!impl->pyc_get_check_valid_0(0) || !impl->pyc_get_sampling_valid_0(0)) return false;
    const auto &s = impl->pyc_get_sampling_evaluation_0(0);
    if (s.fault != gfsim::SampledClockFault::None) return false;
    const auto &reached = impl->pyc_get_check_path_0(0);
    if (!reached.isFullyKnown()) return false;
    if (s.rising && !s.resetActive && reached.value().toBool() && !impl->pyc_get_check_condition_0(0).isFullyKnown())
      return false;
    return true;
  }

private:
  std::string instance_;
};

class System final : public gfsim::SimSystem {
public:
  explicit System(Model &m) : m_(m) {}
private:
  bool Precheck() noexcept override { return m_.validate(); }
  Model &m_;
};

// Second model instance that evaluates "attempt 0" (empty memory response,
// clk=1, rst=0) for a given committed state. It never commits.
// Mailbox between the threads. Each direction owns its own cache lines; the
// shadow model itself is constructed by the shadow thread (own stack + arena),
// so no line of it is ever written by the primary.
struct alignas(128) Mailbox {
  alignas(128) std::atomic<std::uint64_t> request{0};  // written by primary
  alignas(128) StateWire state;                         // written by primary
  alignas(128) std::atomic<std::uint64_t> done{0};      // written by shadow
  alignas(128) ResWire out;                             // written by shadow
  alignas(128) std::atomic<bool> stop{false};
  alignas(128) std::uint64_t shadowTsc = 0;
  std::uint64_t wakeTsc = 0, copyTsc = 0;   // shadow-side totals
  alignas(128) std::uint64_t publishStamp = 0;  // written by primary with request
};

static void shadowLoop(Mailbox &mb) {
  auto impl = std::make_unique<Family>("shadow", nullptr);
  BusWire emptyBus;
  setBus(emptyBus, false, 0, 0);
  std::uint64_t seen = 0, spent = 0;
  while (true) {
    std::uint64_t r;
    while ((r = mb.request.load(std::memory_order_acquire)) == seen) {
      if (mb.stop.load(std::memory_order_relaxed)) { mb.shadowTsc = spent; return; }
      _mm_pause();
    }
    seen = r;
    const std::uint64_t s0 = tsc();
    mb.wakeTsc += s0 - mb.publishStamp;
    static const bool noCopyS = std::getenv("DHRY_NOCOPY") != nullptr;
    if (!noCopyS) impl->pyc_instance_state_q.element(0) = mb.state;
    mb.copyTsc += tsc() - s0;
    impl->bus.element(0) = emptyBus;
    impl->pyc_7079635f636c6b.element(0) = bit(true);
    impl->pyc_7079635f727374.element(0) = bit(false);
    impl->Work();
    mb.out = impl->result_0.element(0);
    impl->DiscardNext();
    spent += tsc() - s0;
    mb.done.store(r, std::memory_order_release);
  }
}

static void pin(std::thread::native_handle_type h, int cpu) {
  if (cpu < 0) return;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  pthread_setaffinity_np(h, sizeof(set), &set);
}

int main(int argc, char **argv) {
  if (argc < 3) {
    std::cerr << "usage: dhry_sim_par <image.bin> <base|reuse|shadow|verify> [max_cycles] [cpu_main cpu_shadow]\n";
    return 2;
  }
  const std::string mode = argv[2];
  const bool reuse = mode != "base";
  const bool useShadow = mode == "shadow" || mode == "verify";
  const bool verify = mode == "verify";
  const bool spin = mode == "spin" || mode == "spinwork";
  // fold: the clock-low Step is evaluated with an idle bus; since result_0 does
  // not depend on clk (clk only feeds the state DFF and the sampling capture),
  // its result_0 IS the next cycle's attempt-0 query result.  foldverify also
  // recomputes attempt 0 every cycle and counts mismatches.
  const bool fold = mode == "fold" || mode == "foldverify";
  const bool foldVerify = mode == "foldverify";
  if (mode != "base" && mode != "reuse" && !useShadow && !spin && !fold) { std::cerr << "bad mode\n"; return 2; }
  ResWire lowResult;
  struct alignas(128) Flag { std::atomic<bool> v{false}; char pad[127]; };
  auto spinStopBox = std::make_unique<Flag>();
  std::atomic<bool> &spinStop = spinStopBox->v;
  std::thread spinner;
  const std::uint64_t maxCycles = argc > 3 ? std::strtoull(argv[3], nullptr, 0) : 200000000ull;
  const int cpuMain = argc > 5 ? std::atoi(argv[4]) : -1;
  const int cpuShadow = argc > 5 ? std::atoi(argv[5]) : -1;

  const std::uint64_t base = 0x80000000ull;
  const std::size_t size = 65536;
  std::vector<std::uint8_t> memory(size, 0);
  {
    std::ifstream in(argv[1], std::ios::binary);
    in.read(reinterpret_cast<char *>(memory.data()), memory.size());
    if (!in) throw std::runtime_error("image smaller than declared memory");
  }
  auto word32 = [&](std::uint32_t a) {
    const std::size_t o = a - base;
    return std::uint32_t{memory[o]} | std::uint32_t{memory[o + 1]} << 8 | std::uint32_t{memory[o + 2]} << 16 |
           std::uint32_t{memory[o + 3]} << 24;
  };

  pin(pthread_self(), cpuMain);
  Model model("clocked");
  setBus(model.bus, false, 0, 0);
  model.clk = bit(false);
  model.rst = bit(true);
  System system(model);
  system.AddModule(model);
  system.Build();
  system.Reset();
  model.rst = bit(false);
  model.evaluate();
  model.DiscardNext();

  auto step = [&](const char *what) {
    if (system.Step() != gfsim::SimStepResult::Running) throw std::runtime_error(what);
  };
  for (int r = 0; r < 2; ++r) {  // two reset commits, as in the baseline driver
    setBus(model.bus, false, 0, 0);
    model.clk = bit(true);
    model.rst = bit(true);
    step("reset commit failed");
    model.clk = bit(false);
    model.rst = bit(false);
    step("reset low failed");
  }
  lowResult = model.result_0;  // reset low Step ran with an idle bus

  auto mbStorage = std::make_unique<Mailbox>();
  Mailbox &mb = *mbStorage;
  std::thread worker;
  std::uint64_t seq = 0;
  // DHRY_NOCOPY=1 (timing experiment only, results invalid): skip the state handoff.
  static const bool noCopy = std::getenv("DHRY_NOCOPY") != nullptr;
  auto launchShadow = [&] {
    if (!noCopy) mb.state = model.impl->pyc_instance_state_q.element(0);
    mb.publishStamp = tsc();
    mb.request.store(++seq, std::memory_order_release);
  };
  if (useShadow) {
    worker = std::thread([&] { shadowLoop(mb); });
    pin(worker.native_handle(), cpuShadow);
    launchShadow();
  }
  if (spin) {
    const bool doWork = mode == "spinwork";
    spinner = std::thread([&, doWork] {
      // spin: pause loop only. spinwork: evaluate a private model nonstop.
      if (!doWork) { while (!spinStop.load(std::memory_order_relaxed)) _mm_pause(); return; }
      auto impl = std::make_unique<Family>("spin", nullptr);
      BusWire b; setBus(b, false, 0, 0);
      while (!spinStop.load(std::memory_order_relaxed)) {
        impl->bus.element(0) = b;
        impl->pyc_7079635f636c6b.element(0) = bit(true);
        impl->pyc_7079635f727374.element(0) = bit(false);
        impl->Work();
        impl->DiscardNext();
      }
    });
    pin(spinner.native_handle(), cpuShadow);
  }

  // One fixpoint query on the primary: evaluate and check, keep the result.
  auto query = [&](bool imemReady, std::uint32_t imemWord, std::uint32_t dmemWord) {
    setBus(model.bus, imemReady, imemWord, dmemWord);
    model.clk = bit(true);
    model.rst = bit(false);
    model.evaluate();
    if (!model.validate()) {
      model.DiscardNext();
      throw std::runtime_error("query precheck failed");
    }
    return model.result_0;
  };

  std::uint64_t events = 0, cycles = 0, verifyMismatch = 0, works = 0;
  bool terminal = false;
  const auto t0 = std::chrono::steady_clock::now();
  for (; cycles < maxCycles && !terminal; ++cycles) {
    bool imemReady = false, dmemReady = false, imemFault = false, dmemFault = false;
    std::uint32_t imemWord = 0, dmemWord = 0;
    ResWire request;
    bool settled = false;
    bool primaryHoldsLast = false;  // primary's pending evaluation == last query
    for (int attempt = 0; attempt < 8; ++attempt) {
      primaryHoldsLast = !(attempt == 0 && (useShadow || fold));
      if (attempt == 0 && fold) {
        request = lowResult;
        if (foldVerify) {
          const ResWire mine = query(false, 0, 0);
          model.DiscardNext();
          ++works;
          if (std::memcmp(&mine, &request, sizeof(ResWire)) != 0) ++verifyMismatch;
        }
      } else if (attempt == 0 && useShadow) {
        const std::uint64_t w0 = tsc();
        while (mb.done.load(std::memory_order_acquire) != seq) _mm_pause();
        T_wait += tsc() - w0;
        request = mb.out;
        if (verify) {
          const ResWire mine = query(false, 0, 0);
          model.DiscardNext();
          ++works;
          if (std::memcmp(&mine, &request, sizeof(ResWire)) != 0) ++verifyMismatch;
        }
      } else {
        const std::uint64_t q0 = tsc();
        request = query(imemReady, imemWord, dmemWord);
        T_query += tsc() - q0;
        ++works;
      }
      const Pins q = pins(request);
      const bool nImemReady = q.imem_valid, nDmemReady = q.dmem_valid;
      const bool imemIn = q.imem_valid && q.imem_address >= base && q.imem_address + 4 <= base + size && q.imem_address % 4 == 0;
      const bool dmemIn = q.dmem_valid && q.dmem_address >= base && q.dmem_address + 4 <= base + size && q.dmem_address % 4 == 0;
      const bool nImemFault = nImemReady && !imemIn, nDmemFault = nDmemReady && !dmemIn;
      const std::uint32_t nImemWord = (nImemReady && imemIn) ? word32(q.imem_address) : 0;
      const std::uint32_t nDmemWord = (nDmemReady && !q.dmem_write && dmemIn) ? word32(q.dmem_address) : 0;
      settled = nImemReady == imemReady && nDmemReady == dmemReady && nImemFault == imemFault &&
                nDmemFault == dmemFault && nImemWord == imemWord && nDmemWord == dmemWord;
      imemReady = nImemReady; dmemReady = nDmemReady; imemFault = nImemFault; dmemFault = nDmemFault;
      imemWord = nImemWord; dmemWord = nDmemWord;
      if (settled) break;
      // The primary keeps an evaluation only if it is the converged one.
      if (primaryHoldsLast) model.DiscardNext();
    }
    if (!settled) throw std::runtime_error("blocking memory feedback did not settle");
    // Commit. The converged query was evaluated with exactly these inputs
    // against the same committed state, so its pending result is the commit.
    // (If attempt 0 itself converged under the shadow, the primary has not
    // evaluated it, so evaluate it here.)
    setBus(model.bus, imemReady, imemWord, dmemWord);
    model.clk = bit(true);
    model.rst = bit(false);
    // In base mode the converged evaluation is discarded and recomputed by
    // Step, exactly like sim/dhry_sim.cpp.
    if (!reuse && primaryHoldsLast) model.DiscardNext();
    model.reuseEvaluated = reuse && primaryHoldsLast;
    if (!model.reuseEvaluated) ++works;
    const std::uint64_t c0 = tsc();
    step("commit failed");
    const ResWire committed = model.result_0;
    if (useShadow) launchShadow();  // next cycle's attempt 0 runs concurrently with the low phase
    const std::uint64_t l0 = tsc();
    T_commit += l0 - c0;
    model.clk = bit(false);
    if (fold) setBus(model.bus, false, 0, 0);
    step("low sample failed");
    if (fold) lowResult = model.result_0;
    T_low += tsc() - l0;
    ++works;
    g_hash = mixHash(g_hash, committed);
    const Pins p = pins(committed);
    if (p.dmem_valid && p.dmem_write)
      for (int lane = 0; lane < 4; ++lane)
        if (p.dmem_mask >> lane & 1) memory[p.dmem_address - base + lane] = (p.dmem_data >> (lane * 8)) & 255;
    if (p.retire_valid) ++events;
    terminal = p.retire_valid && p.retire_trap;
  }
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  if (useShadow) {
    mb.stop.store(true);
    worker.join();
    T_shadow = mb.shadowTsc;
  }
  if (spin) { spinStop.store(true); spinner.join(); }
  std::cout << "mode=" << mode << "\n"
            << "cycles=" << cycles << "\n"
            << "retire_events=" << events << "\n"
            << "terminal=" << (terminal ? "trap" : "none") << "\n"
            << "wall_seconds=" << seconds << "\n"
            << "cycles_per_second=" << (double(cycles) / seconds) << "\n"
            << "primary_works_per_cycle=" << double(works) / double(cycles) << "\n"
            << "trace_hash=" << std::hex << g_hash << std::dec << "\n";
  if (verify || foldVerify) std::cout << "verify_mismatch=" << verifyMismatch << "\n";
  const double n = double(cycles);
  std::cout << "tsc_per_cycle: query=" << T_query / n << " commit=" << T_commit / n << " low=" << T_low / n
            << " wait=" << T_wait / n << " shadow_work=" << T_shadow / n
            << " shadow_wake=" << mb.wakeTsc / n << " shadow_copy=" << mb.copyTsc / n << "\n"
            << "sizeof: Machine_wire=" << sizeof(StateWire) << " Pins_wire=" << sizeof(ResWire)
            << " Family=" << sizeof(Family) << "\n";
  for (unsigned w = 0; w < 8; ++w) {
    const std::size_t o = 0x80007F00ull - base + w * 4;
    const std::uint32_t v = memory[o] | memory[o + 1] << 8 | memory[o + 2] << 16 | memory[o + 3] << 24;
    std::cout << "result[" << w << "]=0x" << std::hex << v << std::dec << "\n";
  }
  return 0;
}
