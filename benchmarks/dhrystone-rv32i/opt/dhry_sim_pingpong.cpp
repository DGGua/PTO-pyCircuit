// Dhrystone on rv32i with two model instances that take turns owning cycles.
//
//   cycle N   (owner A): inject state N, fixpoint queries, commit -> state N+1,
//                        apply the store, hand state N+1 to B, then run A's own
//                        clock-low step while B already works on cycle N+1.
//   cycle N+1 (owner B): same, handing state N+2 back to A.
//
// Per cycle the critical path is: handoff + converged queries (the commit
// reuses the converged evaluation).  The clock-low step, which is needed for
// the next rising-edge detection of the owner but whose outputs the driver
// never consumes, runs in the shadow of the other model's cycle.
//
// Each model is its own SimSystem; every commit and every low step still goes
// through SimSystem::Step (Work -> whole-system Precheck -> Xfer).  The first
// failing check anywhere stops the run and is reported.
//
// usage: dhry_sim_pingpong <image.bin> [mode=pingpong|serial] [cpuA cpuB]
//   serial: the same two-model protocol executed on one thread (reference).
#include "pycircuit_system.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <immintrin.h>
#include <iostream>
#include <memory>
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
// FNV-1a over the committed result_0 value plane (418 bits -> 7 words).
static std::uint64_t mix(std::uint64_t h, const ResWire &w) {
  const auto p = w.packed();
  for (unsigned i = 0; i < 7; ++i) {
    h ^= p.value().word(i) + 0x9E3779B97F4A7C15ull * p.knownMask().word(i);
    h *= 0x100000001B3ull;
  }
  return h;
}

// Mirrors the generated Core wrapper; can reuse an evaluation already done
// with the exact inputs of the following Step.
class Model final : public gfsim::SimModule {
public:
  explicit Model(std::string name) : gfsim::SimModule(name), impl(std::make_shared<Family>(name, nullptr)) {}
  BusWire bus;
  BitWire clk, rst;
  ResWire result_0;
  std::shared_ptr<Family> impl;
  bool reuseEvaluated = false;
  void evaluate() {
    impl->bus.element(0) = bus;
    impl->pyc_7079635f636c6b.element(0) = clk;
    impl->pyc_7079635f727374.element(0) = rst;
    impl->Work();
    result_0 = impl->result_0.element(0);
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
  bool validate() const noexcept {  // same predicate as Core::pyc_validate_checks
    if (!impl->pyc_get_check_valid_0(0) || !impl->pyc_get_sampling_valid_0(0)) return false;
    const auto &s = impl->pyc_get_sampling_evaluation_0(0);
    if (s.fault != gfsim::SampledClockFault::None) return false;
    const auto &reached = impl->pyc_get_check_path_0(0);
    if (!reached.isFullyKnown()) return false;
    if (s.rising && !s.resetActive && reached.value().toBool() && !impl->pyc_get_check_condition_0(0).isFullyKnown())
      return false;
    return true;
  }
  StateWire &state() { return impl->pyc_instance_state_q.element(0); }
};
class System final : public gfsim::SimSystem {
public:
  explicit System(Model &m) : m_(m) {}
private:
  bool Precheck() noexcept override { return m_.validate(); }
  Model &m_;
};

struct Memory {
  static constexpr std::uint64_t base = 0x80000000ull;
  static constexpr std::size_t size = 65536;
  std::vector<std::uint8_t> bytes = std::vector<std::uint8_t>(size, 0);
  std::uint32_t word32(std::uint32_t a) const {
    const std::size_t o = a - base;
    return std::uint32_t{bytes[o]} | std::uint32_t{bytes[o + 1]} << 8 | std::uint32_t{bytes[o + 2]} << 16 |
           std::uint32_t{bytes[o + 3]} << 24;
  }
  bool inRange(std::uint32_t a) const { return a >= base && a + 4 <= base + size && a % 4 == 0; }
};

// One simulated model with its own system and the per-cycle protocol.
struct Lane {
  Model model;
  System system;
  explicit Lane(const char *name) : model(name), system(model) {}
  void step(const char *what) {
    if (system.Step() != gfsim::SimStepResult::Running) throw std::runtime_error(what);
  }
  void init() {
    setBus(model.bus, false, 0, 0);
    model.clk = bit(false);
    model.rst = bit(true);
    system.AddModule(model);
    system.Build();
    system.Reset();
    model.rst = bit(false);
    model.evaluate();
    model.DiscardNext();
    for (int r = 0; r < 2; ++r) {  // two reset commits, as in the baseline driver
      setBus(model.bus, false, 0, 0);
      model.clk = bit(true);
      model.rst = bit(true);
      step("reset commit failed");
      model.clk = bit(false);
      model.rst = bit(false);
      step("reset low failed");
    }
  }
  // Fixpoint queries + commit, exactly the baseline protocol (with reuse).
  ResWire commitCycle(const Memory &mem) {
    bool imemReady = false, dmemReady = false, imemFault = false, dmemFault = false;
    std::uint32_t imemWord = 0, dmemWord = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
      setBus(model.bus, imemReady, imemWord, dmemWord);
      model.clk = bit(true);
      model.rst = bit(false);
      model.evaluate();
      if (!model.validate()) {
        model.DiscardNext();
        throw std::runtime_error("query precheck failed");
      }
      const Pins q = pins(model.result_0);
      const bool nImemReady = q.imem_valid, nDmemReady = q.dmem_valid;
      const bool imemIn = q.imem_valid && mem.inRange(q.imem_address);
      const bool dmemIn = q.dmem_valid && mem.inRange(q.dmem_address);
      const bool nImemFault = nImemReady && !imemIn, nDmemFault = nDmemReady && !dmemIn;
      const std::uint32_t nImemWord = (nImemReady && imemIn) ? mem.word32(q.imem_address) : 0;
      const std::uint32_t nDmemWord = (nDmemReady && !q.dmem_write && dmemIn) ? mem.word32(q.dmem_address) : 0;
      const bool settled = nImemReady == imemReady && nDmemReady == dmemReady && nImemFault == imemFault &&
                           nDmemFault == dmemFault && nImemWord == imemWord && nDmemWord == dmemWord;
      imemReady = nImemReady; dmemReady = nDmemReady; imemFault = nImemFault; dmemFault = nDmemFault;
      imemWord = nImemWord; dmemWord = nDmemWord;
      if (settled) {
        // This evaluation used exactly the converged inputs: commit it.
        model.reuseEvaluated = true;
        step("commit failed");
        return model.result_0;
      }
      model.DiscardNext();
    }
    throw std::runtime_error("blocking memory feedback did not settle");
  }
  void lowStep() {
    model.clk = bit(false);
    step("low sample failed");
  }
};

struct Run {
  Memory mem;
  std::uint64_t cycles = 0, events = 0, hash = 0xcbf29ce484222325ull;
  bool terminal = false;
  bool apply(const ResWire &committed) {  // returns true when the program trapped
    hash = mix(hash, committed);
    const Pins p = pins(committed);
    if (p.dmem_valid && p.dmem_write)
      for (int lane = 0; lane < 4; ++lane)
        if (p.dmem_mask >> lane & 1) mem.bytes[p.dmem_address - Memory::base + lane] = (p.dmem_data >> (lane * 8)) & 255;
    if (p.retire_valid) ++events;
    ++cycles;
    terminal = p.retire_valid && p.retire_trap;
    return terminal;
  }
};

// Handoff from the owner of cycle N to the owner of cycle N+1.
struct alignas(128) Mailbox {
  alignas(128) std::atomic<std::uint64_t> token{0};  // cycle number the receiver may start
  alignas(128) StateWire state;                       // committed state for that cycle
};
struct alignas(128) Shared {
  Mailbox toLane[2];
  alignas(128) std::atomic<bool> stop{false};
  alignas(128) std::atomic<int> error{0};
  char message[256] = {};
};

static void pinTo(int cpu) {
  if (cpu < 0) return;
  cpu_set_t s;
  CPU_ZERO(&s);
  CPU_SET(cpu, &s);
  pthread_setaffinity_np(pthread_self(), sizeof(s), &s);
}
static void prefetchWrite(const void *p, std::size_t n) {
  for (std::size_t o = 0; o < n; o += 64) _m_prefetchw(static_cast<const char *>(p) + o);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    std::cerr << "usage: dhry_sim_pingpong <image.bin> [pingpong|serial] [cpuA cpuB]\n";
    return 2;
  }
  const std::string mode = argc > 2 ? argv[2] : "pingpong";
  const int cpu[2] = {argc > 4 ? std::atoi(argv[3]) : -1, argc > 4 ? std::atoi(argv[4]) : -1};
  auto run = std::make_unique<Run>();
  {
    std::ifstream in(argv[1], std::ios::binary);
    in.read(reinterpret_cast<char *>(run->mem.bytes.data()), Memory::size);
    if (!in) throw std::runtime_error("image smaller than declared memory");
  }
  const std::uint64_t maxCycles = 200000000ull;
  auto shared = std::make_unique<Shared>();
  double seconds = 0;

  if (mode == "serial") {
    Lane a("a"), b("b");
    a.init();
    b.init();
    Lane *lanes[2] = {&a, &b};
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint64_t c = 0; c < maxCycles; ++c) {
      Lane &owner = *lanes[c & 1];
      Lane &next = *lanes[(c + 1) & 1];
      const bool done = run->apply(owner.commitCycle(run->mem));
      next.model.state() = owner.model.state();
      owner.lowStep();
      if (done) break;
    }
    seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  } else if (mode == "pingpong") {
    std::atomic<int> ready{0};
    std::chrono::steady_clock::time_point t0;
    auto worker = [&](int id) {
      try {
        pinTo(cpu[id]);
        Lane lane(id ? "b" : "a");  // constructed on its own thread (own arena)
        lane.init();
        Mailbox &in = shared->toLane[id];
        Mailbox &out = shared->toLane[id ^ 1];
        ready.fetch_add(1);
        while (ready.load() < 2) _mm_pause();
        if (id == 0) t0 = std::chrono::steady_clock::now();
        for (std::uint64_t c = id; c < maxCycles; c += 2) {
          if (c > 0) {
            std::uint64_t t;
            while ((t = in.token.load(std::memory_order_acquire)) < c) {
              if (shared->stop.load(std::memory_order_relaxed)) return;
              _mm_pause();
            }
            if (t == ~0ull) return;  // other lane finished the program
            lane.model.state() = in.state;
          }
          prefetchWrite(&out.state, sizeof(StateWire));
          const bool done = run->apply(lane.commitCycle(run->mem));
          if (done) {
            seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            out.token.store(~0ull, std::memory_order_release);
            shared->stop.store(true);
            lane.lowStep();
            return;
          }
          out.state = lane.model.state();
          out.token.store(c + 1, std::memory_order_release);
          lane.lowStep();  // off the critical path: the other lane owns c+1 now
        }
      } catch (const std::exception &e) {
        if (shared->error.exchange(1) == 0) std::snprintf(shared->message, sizeof shared->message, "%s", e.what());
        shared->stop.store(true);
        shared->toLane[0].token.store(~0ull);
        shared->toLane[1].token.store(~0ull);
      }
    };
    std::thread tb(worker, 1);
    worker(0);
    tb.join();
    if (shared->error.load()) {
      std::cerr << "FAIL: " << shared->message << "\n";
      return 1;
    }
  } else {
    std::cerr << "bad mode\n";
    return 2;
  }

  std::cout << "mode=" << mode << "\n"
            << "cycles=" << run->cycles << "\n"
            << "retire_events=" << run->events << "\n"
            << "terminal=" << (run->terminal ? "trap" : "none") << "\n"
            << "wall_seconds=" << seconds << "\n"
            << "cycles_per_second=" << double(run->cycles) / seconds << "\n"
            << "trace_hash=" << std::hex << run->hash << std::dec << "\n";
  for (unsigned w = 0; w < 8; ++w) {
    const std::size_t o = 0x80007F00ull - Memory::base + w * 4;
    const auto &m = run->mem.bytes;
    const std::uint32_t v = m[o] | m[o + 1] << 8 | m[o + 2] << 16 | m[o + 3] << 24;
    std::cout << "result[" << w << "]=0x" << std::hex << v << std::dec << "\n";
  }
  return 0;
}
