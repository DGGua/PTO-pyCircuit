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

// Bit-field extraction from an already packed value plane (pack once per wire).
template <unsigned LOW, unsigned WIDTH, class Mask> static std::uint64_t bitsOf(const Mask &v) {
  const unsigned w0 = LOW / 64, s = LOW % 64;
  std::uint64_t out = v.word(w0) >> s;
  if (s + WIDTH > 64) out |= v.word(w0 + 1) << (64 - s);
  return WIDTH == 64 ? out : out & ((std::uint64_t{1} << WIDTH) - 1);
}
struct Pins {
  bool imem_valid, dmem_valid, dmem_write, retire_valid, retire_trap;
  std::uint32_t imem_address, dmem_address, dmem_data, dmem_mask;
};
static Pins pins(const ResWire &w) {
  const auto p = w.packed();
  const auto &v = p.value();
  return {bitsOf<417, 1>(v) != 0, bitsOf<384, 1>(v) != 0, bitsOf<383, 1>(v) != 0,
          bitsOf<314, 1>(v) != 0, bitsOf<45, 1>(v) != 0,
          static_cast<std::uint32_t>(bitsOf<385, 32>(v)), static_cast<std::uint32_t>(bitsOf<351, 32>(v)),
          static_cast<std::uint32_t>(bitsOf<319, 32>(v)), static_cast<std::uint32_t>(bitsOf<315, 4>(v))};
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
