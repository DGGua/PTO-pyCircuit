#include "pycircuit_system.hpp"

#include <cstdlib>
#include <iostream>

namespace {
using Byte = gfsim::wire<gfsim::Bits<8>>;
auto level(bool value) {
  return gfsim::wire<gfsim::Bits<1>>::known(gfsim::Bits<1>{value});
}
Byte byte(unsigned value) { return Byte::known(gfsim::Bits<8>{value}); }
void require(bool success, const char *message) {
  if (!success) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}
// An expected byte of -1 is unknown.
bool isByte(const Byte &value, int expected) {
  if (!value.isFullyKnown())
    return expected < 0;
  return expected >= 0 && value.value().value() == unsigned(expected);
}
} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "expected worker count");
  gfsim::WorkExecutor executor(std::stoul(argv[1]));
  pyc_root root("packed", &executor);
    root.pyc_7079635f636c6b = level(false);
    root.pyc_7079635f727374 = level(false);
    root.note = decltype(root.note)::fromPacked(
        gfsim::FourState<16>::known(gfsim::Bits<16>{0x1122}));
    root.Reset();
  root.Xfer();
  // A head is readable on the edge after its offer and while it is taken.
  // `held` is the item the Source committed on the previous edge; `offered`
  // follows the gated item of the same edge and holds otherwise.
  auto edge = [&](bool offer, Byte data, Byte tag, bool take) {
    root.offer = level(offer);
    root.data = data;
    root.tag = tag;
    root.take = level(take);
    for (bool high : {true, false}) {
      root.pyc_7079635f636c6b = level(high);
      root.Work();
      gfsim::SimFailureInfo failure;
      require(root.pyc_validate_checks(failure), "guard check failed");
      root.Xfer();
    }
  };
  auto check = [&](int queued, int sourced, int gated, int gatedSource,
                   int offered) {
    require(isByte(root.queued, queued), "queued item");
    require(isByte(root.sourced, sourced), "child whole output");
    require(isByte(root.gated, gated), "queued frame");
    require(isByte(root.gated_source, gatedSource), "framed child output");
    require(isByte(root.offered, offered), "gated whole output");
    // A StructCreate of constants arrives as one literal of the same value.
    require(isByte(root.tied, 0x11), "constant whole input");
    require(isByte(root.hazy, -1), "unknown constant whole input");
    require(isByte(root.mixed, 0x33), "input port read field by field");
  };
  edge(true, byte(0x5a), byte(0x0f), false);
  check(0x00, 0x00, 0x00, 0x00, 0x55);
  edge(true, byte(0x11), byte(0x22), false);
  check(0x55, 0x55, 0x55, 0x55, 0x33);
  edge(false, byte(0x11), byte(0x22), true);
  check(0x55, 0x33, 0x55, 0x55, 0x33);
  edge(true, byte(0xa5), byte(0x5a), true);
  check(0x33, 0x33, 0x33, 0x33, 0xff);
  edge(false, byte(0xa5), byte(0x5a), true);
  check(0xff, 0xff, 0xff, 0x33, 0xff);
  edge(false, byte(0xa5), byte(0x5a), false);
  check(0x00, 0xff, 0xff, 0x33, 0xff);
  // An unknown field stays unknown through each packed input.
  edge(true, Byte::unknown(), byte(0x0f), false);
  check(0x00, 0xff, 0xff, 0xff, -1);
  edge(false, byte(0x11), byte(0x22), false);
  check(-1, -1, -1, 0xff, -1);
  edge(false, byte(0x11), byte(0x22), true);
  check(-1, 0x33, -1, 0xff, -1);
  edge(false, byte(0x11), byte(0x22), false);
  check(0x00, 0x33, -1, 0xff, -1);
  return 0;
}
