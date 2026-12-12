#include "pycircuit_system.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <utility>
#include <vector>

// Direct per-leaf Work measurement: each leaf is constructed on its own, so no
// pool dispatch or sibling interference is involved. The reported number is the
// median of 15 clock-high Work calls after Reset (the clock-high Work is the one
// that performs the table read-modify-write).

template <unsigned W> auto known(std::uint64_t value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}
static auto bit(bool value) { return known<1>(value ? 1u : 0u); }
using Clock = std::chrono::steady_clock;

template <class T> std::pair<double, double> leaf_work_us(const char *name) {
  gfsim::WorkExecutor executor(1);
  T leaf(std::string(name), &executor);
  leaf.seed = known<32>(0x12345678u);
  leaf.pyc_7079635f636c6b = bit(1);
  leaf.pyc_7079635f727374 = bit(1);
  leaf.Build();
  leaf.Reset();
  leaf.Xfer();
  leaf.pyc_7079635f727374 = bit(0);
  std::vector<double> samples;
  for (unsigned i = 0; i < 27; ++i) {
    const auto t0 = Clock::now();
    leaf.Work();
    const auto t1 = Clock::now();
    leaf.Xfer();
    if (i >= 2) samples.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
  }
  std::sort(samples.begin(), samples.end());
  // The minimum is the least-disturbed estimate of the leaf's Work cost; the
  // median is reported for the distribution.
  return {samples[samples.size() / 2], samples.front()};
}

int main() {
  const std::size_t workers = pyc_module_pool::instance().workers();
  std::printf("# workers=%zu\n", workers);
  std::printf("leaf,median_us,min_us\n");
  { auto r = leaf_work_us<mt_bench::leaves::Leaf00>("Leaf00"); std::printf("Leaf00,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf01>("Leaf01"); std::printf("Leaf01,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf02>("Leaf02"); std::printf("Leaf02,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf03>("Leaf03"); std::printf("Leaf03,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf04>("Leaf04"); std::printf("Leaf04,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf05>("Leaf05"); std::printf("Leaf05,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf06>("Leaf06"); std::printf("Leaf06,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf07>("Leaf07"); std::printf("Leaf07,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf08>("Leaf08"); std::printf("Leaf08,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf09>("Leaf09"); std::printf("Leaf09,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf10>("Leaf10"); std::printf("Leaf10,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf11>("Leaf11"); std::printf("Leaf11,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf12>("Leaf12"); std::printf("Leaf12,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf13>("Leaf13"); std::printf("Leaf13,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf14>("Leaf14"); std::printf("Leaf14,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf15>("Leaf15"); std::printf("Leaf15,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf16>("Leaf16"); std::printf("Leaf16,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf17>("Leaf17"); std::printf("Leaf17,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf18>("Leaf18"); std::printf("Leaf18,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf19>("Leaf19"); std::printf("Leaf19,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf20>("Leaf20"); std::printf("Leaf20,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf21>("Leaf21"); std::printf("Leaf21,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf22>("Leaf22"); std::printf("Leaf22,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf23>("Leaf23"); std::printf("Leaf23,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf24>("Leaf24"); std::printf("Leaf24,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf25>("Leaf25"); std::printf("Leaf25,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf26>("Leaf26"); std::printf("Leaf26,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf27>("Leaf27"); std::printf("Leaf27,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf28>("Leaf28"); std::printf("Leaf28,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf29>("Leaf29"); std::printf("Leaf29,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf30>("Leaf30"); std::printf("Leaf30,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf31>("Leaf31"); std::printf("Leaf31,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf32>("Leaf32"); std::printf("Leaf32,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf33>("Leaf33"); std::printf("Leaf33,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf34>("Leaf34"); std::printf("Leaf34,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf35>("Leaf35"); std::printf("Leaf35,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf36>("Leaf36"); std::printf("Leaf36,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf37>("Leaf37"); std::printf("Leaf37,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf38>("Leaf38"); std::printf("Leaf38,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf39>("Leaf39"); std::printf("Leaf39,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf40>("Leaf40"); std::printf("Leaf40,%.3f,%.3f\n", r.first, r.second); }
  { auto r = leaf_work_us<mt_bench::leaves::Leaf41>("Leaf41"); std::printf("Leaf41,%.3f,%.3f\n", r.first, r.second); }
  return 0;
}
