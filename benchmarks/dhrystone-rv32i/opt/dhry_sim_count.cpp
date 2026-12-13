#include "pycircuit_system.hpp"
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

using Root = pyc_root;
static std::uint64_t g_query_works = 0;
using BusWire = decltype(std::declval<Root>().bus);
using ResWire = decltype(std::declval<Root>().result_0);

static auto bit(bool x) { return gfsim::wire<gfsim::Bits<1>>::known(gfsim::Bits<1>{x}); }

// bus[67]=imem_ready bus[66:35]=imem_data bus[34]=imem_fault
// bus[33]=dmem_ready bus[32:1]=dmem_data bus[0]=dmem_fault
static void setBus(Root& root, bool imemReady, std::uint32_t imemData,
                   std::uint32_t dmemData) {
  std::uint64_t lo = 0, hi = 0, knownLo = 0, knownHi = 0;
  if (imemReady) hi |= std::uint64_t{1} << 3;
  lo |= std::uint64_t(imemData & 0x1FFFFFFFu) << 35;
  hi |= std::uint64_t(imemData >> 29) & 0x7u;
  lo |= std::uint64_t{1} << 33;
  lo |= std::uint64_t(dmemData) << 1;
  knownLo = ~0ull;
  knownHi = 0xFu;
  typename BusWire::packed_type::Mask value{0}, known{0}, z{0};
  value.setWord(0, lo);
  value.setWord(1, hi);
  known.setWord(0, knownLo);
  known.setWord(1, knownHi);
  root.bus = BusWire::fromPacked(BusWire::packed_type::fromMasks(value, known, z));
}

template <unsigned LOW, unsigned WIDTH>
static std::uint64_t field(const ResWire& w) {
  auto p = w.packed();
  std::uint64_t out = 0;
  for (unsigned i = 0; i < WIDTH; ++i) {
    const unsigned bitIndex = LOW + i;
    const auto b = std::uint64_t{1} << (bitIndex % 64);
    if (p.value().word(bitIndex / 64) & b) out |= std::uint64_t{1} << i;
  }
  return out;
}

struct Pins {
  bool imem_valid = false;
  std::uint32_t imem_address = 0;
  bool dmem_valid = false;
  bool dmem_write = false;
  std::uint32_t dmem_address = 0;
  std::uint32_t dmem_data = 0;
  std::uint32_t dmem_mask = 0;
  bool retire_valid = false;
  bool retire_trap = false;
};

static Pins pins(const ResWire& w) {
  Pins p;
  p.imem_valid = field<417, 1>(w) != 0;
  p.imem_address = static_cast<std::uint32_t>(field<385, 32>(w));
  p.dmem_valid = field<384, 1>(w) != 0;
  p.dmem_write = field<383, 1>(w) != 0;
  p.dmem_address = static_cast<std::uint32_t>(field<351, 32>(w));
  p.dmem_data = static_cast<std::uint32_t>(field<319, 32>(w));
  p.dmem_mask = static_cast<std::uint32_t>(field<315, 4>(w));
  p.retire_valid = field<314, 1>(w) != 0;
  p.retire_trap = field<45, 1>(w) != 0;
  return p;
}

class System final : public gfsim::SimSystem {
public:
  explicit System(Root& r) : r_(r) {}
private:
  bool Precheck() noexcept override { return r_.pyc_validate_checks(f_); }
  Root& r_;
  gfsim::SimFailureInfo f_{};
};

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "usage: dhry_sim <image.bin> [result_addr=0x80007F00] [max_cycles=200000000]\n"
                 "  image.bin : flat 64 KiB memory image loaded at 0x80000000\n"
                 "  result_addr: 8-word result block dumped after the program traps\n";
    return 2;
  }
  const std::uint64_t base = 0x80000000ull;
  const std::size_t size = 65536;
  std::vector<std::uint8_t> memory(size, 0);
  {
    std::ifstream in(argv[1], std::ios::binary);
    in.read(reinterpret_cast<char*>(memory.data()), memory.size());
    if (!in) throw std::runtime_error("image smaller than declared memory");
  }
  auto word32 = [&](std::uint32_t address) {
    const std::size_t off = address - base;
    return std::uint32_t{memory[off]} | std::uint32_t{memory[off + 1]} << 8 |
           std::uint32_t{memory[off + 2]} << 16 | std::uint32_t{memory[off + 3]} << 24;
  };

  Root root("clocked");
  setBus(root, false, 0, 0);
  root.pyc_7079635f636c6b = bit(false);
  root.pyc_7079635f727374 = bit(true);
  System system(root);
  system.AddModule(root);
  system.Build();
  system.Reset();
  root.pyc_7079635f727374 = bit(false);
  root.Work();
  root.DiscardNext();

  auto driveQuery = [&](bool imemFire, std::uint32_t imemWord, std::uint32_t dmemWord) {
    setBus(root, imemFire, imemWord, dmemWord);
    root.pyc_7079635f636c6b = bit(true);
    root.pyc_7079635f727374 = bit(false);
    root.Work();
    gfsim::SimFailureInfo f{};
    if (!root.pyc_validate_checks(f)) {
      root.DiscardNext();
      throw std::runtime_error("query precheck failed");
    }
    ResWire out = root.result_0;
    root.DiscardNext();
    return out;
  };
  auto driveCommit = [&](bool imemFire, std::uint32_t imemWord, std::uint32_t dmemWord) {
    setBus(root, imemFire, imemWord, dmemWord);
    root.pyc_7079635f636c6b = bit(true);
    root.pyc_7079635f727374 = bit(false);
    if (system.Step() != gfsim::SimStepResult::Running) throw std::runtime_error("commit failed");
    const ResWire result = root.result_0;
    root.pyc_7079635f636c6b = bit(false);
    if (system.Step() != gfsim::SimStepResult::Running) throw std::runtime_error("low sample failed");
    return result;
  };

  // Two reset commits exactly like run_generated's leading "R" rows.
  for (int r = 0; r < 2; ++r) {
    setBus(root, false, 0, 0);
    root.pyc_7079635f636c6b = bit(true);
    root.pyc_7079635f727374 = bit(true);
    if (system.Step() != gfsim::SimStepResult::Running) throw std::runtime_error("reset commit failed");
    root.pyc_7079635f636c6b = bit(false);
    root.pyc_7079635f727374 = bit(false);
    if (system.Step() != gfsim::SimStepResult::Running) throw std::runtime_error("reset low failed");
  }

  std::uint64_t events = 0, cycles = 0;
  bool terminal = false;
  const auto t0 = std::chrono::steady_clock::now();
  const std::uint64_t maxCycles = argc > 3 ? std::strtoull(argv[3], nullptr, 0) : 200000000ull;
  for (; cycles < maxCycles && !terminal; ++cycles) {
    // response state mirrors run_generated: ready/fault/data per channel,
    // starting from an empty response (ready=0) and settling to a fixed point.
    bool imemReady = false, dmemReady = false;
    bool imemFault = false, dmemFault = false;
    std::uint32_t imemWord = 0, dmemWord = 0;
    ResWire request;
    bool settled = false;
    for (int attempt = 0; attempt < 8; ++attempt) {
      ++g_query_works;
      setBus(root, imemReady, imemWord, dmemWord);
      root.pyc_7079635f636c6b = bit(true);
      root.pyc_7079635f727374 = bit(false);
      root.Work();
      gfsim::SimFailureInfo f{};
      if (!root.pyc_validate_checks(f)) {
        root.DiscardNext();
        throw std::runtime_error("query precheck failed");
      }
      request = root.result_0;
      root.DiscardNext();
      const Pins q = pins(request);
      // latency [0]: ready exactly when the channel presents a request.
      const bool nextImemReady = q.imem_valid;
      const bool nextDmemReady = q.dmem_valid;
      const bool imemInRange = q.imem_valid && q.imem_address >= base &&
                               q.imem_address + 4 <= base + size && q.imem_address % 4 == 0;
      const bool dmemInRange = q.dmem_valid && q.dmem_address >= base &&
                               q.dmem_address + 4 <= base + size && q.dmem_address % 4 == 0;
      const bool nextImemFault = nextImemReady && !imemInRange;
      const bool nextDmemFault = nextDmemReady && !dmemInRange;
      const std::uint32_t nextImemWord =
          (nextImemReady && imemInRange) ? word32(q.imem_address) : 0;
      const std::uint32_t nextDmemWord =
          (nextDmemReady && !q.dmem_write && dmemInRange) ? word32(q.dmem_address) : 0;
      settled = nextImemReady == imemReady && nextDmemReady == dmemReady &&
                nextImemFault == imemFault && nextDmemFault == dmemFault &&
                nextImemWord == imemWord && nextDmemWord == dmemWord;
      imemReady = nextImemReady;
      dmemReady = nextDmemReady;
      imemFault = nextImemFault;
      dmemFault = nextDmemFault;
      imemWord = nextImemWord;
      dmemWord = nextDmemWord;
      if (settled) break;
    }
    if (!settled) throw std::runtime_error("blocking memory feedback did not settle");
    setBus(root, imemReady, imemWord, dmemWord);
    root.pyc_7079635f636c6b = bit(true);
    root.pyc_7079635f727374 = bit(false);
    if (system.Step() != gfsim::SimStepResult::Running) throw std::runtime_error("commit failed");
    const ResWire committed = root.result_0;
    root.pyc_7079635f636c6b = bit(false);
    if (system.Step() != gfsim::SimStepResult::Running) throw std::runtime_error("low sample failed");
    const Pins p = pins(committed);
    if (p.dmem_valid && p.dmem_write) {
      for (int lane = 0; lane < 4; ++lane)
        if (p.dmem_mask >> lane & 1)
          memory[p.dmem_address - base + lane] = (p.dmem_data >> (lane * 8)) & 255;
    }
    if (p.retire_valid) ++events;
    terminal = p.retire_valid && p.retire_trap;
  }
  const auto t1 = std::chrono::steady_clock::now();
  const double seconds = std::chrono::duration<double>(t1 - t0).count();
  // One key=value per line so scripts can parse the summary.
  std::cout << "cycles=" << cycles << "\n"
            << "retire_events=" << events << "\n"
            << "terminal=" << (terminal ? "trap" : "none") << "\n"
            << "wall_seconds=" << seconds << "\n"
            << "cycles_per_second=" << (double(cycles) / seconds) << "\n"
            << "query_works=" << g_query_works << " per_cycle=" << double(g_query_works) / cycles
            << " total_works_per_cycle=" << (double(g_query_works) / cycles + 2.0) << std::endl;
  {
    const std::uint64_t resBase = argc > 2 ? std::strtoull(argv[2], nullptr, 0) : 0x80007F00ull;
    for (unsigned w = 0; w < 8; ++w) {
      const std::size_t off = resBase - base + w * 4;
      const std::uint32_t v = memory[off] | memory[off + 1] << 8 |
                              memory[off + 2] << 16 | memory[off + 3] << 24;
      std::cout << "result[" << w << "]=0x" << std::hex << v << std::dec << std::endl;
    }
  }
  return 0;
}
