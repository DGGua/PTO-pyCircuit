#include "pycircuit_system.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <string>
#include <vector>

// Host driver for the mt_bench design.
//
// One "cycle" is the pyCircuit host contract: drive clock low, Step, drive
// clock high, Step, sample the root result. A cycle is the benchmark step:
// the parent presents its seed pins, every leaf Work runs, the parent consumes
// the results and the top hash chain advances.
//
// Optional probe: with PYC_BENCH_PROBE=<file>, the driver runs PYC_PROBE_STEPS
// probe steps and dumps the resident pool's per-task records
// (task index, worker slot, start, end). This is the pool's built-in probe; the
// pool implementation is not modified.

template <unsigned W> auto known(std::uint64_t value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}
static auto bit(bool value) { return known<1>(value ? 1u : 0u); }

int main(int argc, char **argv) {
  const unsigned cycles = argc > 1 ? unsigned(std::strtoul(argv[1], nullptr, 10)) : 64;
  const std::string outPath = argc > 2 ? argv[2] : "/tmp/mt_bench/result.bin";
  const char *probePath = std::getenv("PYC_BENCH_PROBE");
  const unsigned probeSteps =
      std::getenv("PYC_PROBE_STEPS")
          ? unsigned(std::strtoul(std::getenv("PYC_PROBE_STEPS"), nullptr, 10))
          : 0;

  pyc_dut dut(pyc_module_pool::instance().workers());
  pyc_dut::Inputs in{};
  in.pyc_7079635f636c6b = bit(0);
  in.pyc_7079635f727374 = bit(1);
  in.seed = known<32>(0x12345678u);
  dut.drive(in);
  dut.system().Build();
  dut.system().Reset();
  for (unsigned c = 0; c < 2; ++c) {
    in.pyc_7079635f636c6b = bit(0);
    dut.drive(in);
    dut.system().Step();
    in.pyc_7079635f636c6b = bit(1);
    dut.drive(in);
    dut.system().Step();
  }
  in.pyc_7079635f727374 = bit(0);

  if (probePath) {
    std::ofstream probe(probePath, std::ios::trunc);
    probe << std::fixed << std::setprecision(4);
    for (unsigned s = 0; s < (probeSteps ? probeSteps : 1); ++s) {
      for (unsigned phase = 0; phase < 2; ++phase) {
        in.seed = known<32>(0x9e3779b9u * (s + 1) + phase);
        probe::n.store(0, std::memory_order_relaxed);
        in.pyc_7079635f636c6b = bit(phase == 1);
        dut.drive(in);
        const double base = probe::now();
        const auto started = std::chrono::steady_clock::now();
        dut.system().Step();
        const auto finished = std::chrono::steady_clock::now();
        const double stepUs =
            std::chrono::duration<double, std::micro>(finished - started).count();
        const unsigned recorded = probe::n.load(std::memory_order_acquire);
        probe << "STEP," << s << "," << phase << "," << stepUs << ","
              << recorded << "\n";
        for (unsigned k = 0; k < recorded && k < 512; ++k) {
          const auto &e = probe::ev[k];
          probe << "EV," << s << "," << phase << "," << e.i << "," << e.slot
                << "," << (e.t0 - base) << "," << (e.t1 - base) << ","
                << (e.t1 - e.t0) << "\n";
        }
      }
    }
  }

  std::vector<std::uint32_t> results;
  results.reserve(cycles);
  const auto started = std::chrono::steady_clock::now();
  for (unsigned c = 0; c < cycles; ++c) {
    in.seed = known<32>(0x9e3779b9u * (c + 1) + 0x12345678u);
    in.pyc_7079635f636c6b = bit(0);
    dut.drive(in);
    dut.system().Step();
    in.pyc_7079635f636c6b = bit(1);
    dut.drive(in);
    dut.system().Step();
    results.push_back(std::uint32_t(dut.sample().result.packed().value().value()));
  }
  const auto finished = std::chrono::steady_clock::now();
  const double seconds = std::chrono::duration<double>(finished - started).count();
  std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char *>(results.data()),
            std::streamsize(results.size() * 4));
  out.close();
  std::printf("{\"cycles\":%u,\"seconds\":%.9f,\"per_cycle_us\":%.6f,"
              "\"workers\":%zu,\"last\":%u}\n",
              cycles, seconds, seconds * 1e6 / cycles,
              pyc_module_pool::instance().workers(),
              results.empty() ? 0u : results.back());
  return 0;
}
