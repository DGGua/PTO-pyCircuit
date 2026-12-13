// Dhrystone on rv32i: two model instances, folded attempt 0, speculative attempt 1.
//
// Facts used (see opt/README.md):
//  * result_0 does not depend on clk (clk only feeds the state DFF and the
//    sampling capture), so a clock-low Step evaluated with an idle bus yields
//    exactly the result of the baseline's attempt-0 query for the same state.
//  * The baseline commit Step re-evaluates the converged query; reusing that
//    evaluation is exact.
//
// Protocol (lanes alternate ownership of cycles):
//   owner X of cycle c: receives committed state S_c from Y, guesses the
//     attempt-1 bus G from S_c, evaluates query(G) while Y evaluates its
//     clock-low Step on S_c (= attempt 0).  X then derives the baseline's
//     attempt-1 inputs I1 from Y's result; if I1 == G its evaluation IS the
//     baseline attempt 1, otherwise it is discarded and query(I1) is evaluated.
//     Iteration/convergence then continues exactly like the baseline, and the
//     converged evaluation is committed through SimSystem::Step.
//   X then hands S_{c+1} to Y and runs its own clock-low Step on S_{c+1},
//     publishing that result as attempt 0 of cycle c+1.
// The guess only affects speed, never the simulated sequence.
//
// usage: dhry_sim_fold2 <image.bin> [fold2|fold1] [cpuA cpuB]
//   fold1: single model, single thread, folded attempt 0 + commit reuse.
#include "dhry_common.inc"

struct Lane {
  Model model;
  System system;
  explicit Lane(const char *name) : model(name), system(model) {}
  void step(const char *what) {
    if (system.Step() != gfsim::SimStepResult::Running) throw std::runtime_error(what);
  }
  // Baseline reset sequence; returns the result of the final idle-bus low Step.
  ResWire init() {
    setBus(model.bus, false, 0, 0);
    model.clk = bit(false);
    model.rst = bit(true);
    system.AddModule(model);
    system.Build();
    system.Reset();
    model.rst = bit(false);
    model.evaluate();
    model.DiscardNext();
    for (int r = 0; r < 2; ++r) {
      setBus(model.bus, false, 0, 0);
      model.clk = bit(true);
      model.rst = bit(true);
      step("reset commit failed");
      model.clk = bit(false);
      model.rst = bit(false);
      step("reset low failed");
    }
    return model.result_0;
  }
  void query(const BusWire &bus) {
    model.bus = bus;
    model.clk = bit(true);
    model.rst = bit(false);
    model.evaluate();
    if (!model.validate()) {
      model.DiscardNext();
      throw std::runtime_error("query precheck failed");
    }
  }
  // Clock-low Step with an idle bus; returns attempt 0 for the held state.
  ResWire lowStep() {
    setBus(model.bus, false, 0, 0);
    model.clk = bit(false);
    step("low sample failed");
    return model.result_0;
  }
};

// Bus inputs the driver derives from a query result (baseline rule).
struct Inputs {
  bool imemReady = false, dmemReady = false, imemFault = false, dmemFault = false;
  std::uint32_t imemWord = 0, dmemWord = 0;
  bool operator==(const Inputs &) const = default;
  void toBus(BusWire &bus) const { setBus(bus, imemReady, imemWord, dmemWord); }
};
static Inputs derive(const ResWire &r, const Memory &mem) {
  const Pins q = pins(r);
  Inputs n;
  n.imemReady = q.imem_valid;
  n.dmemReady = q.dmem_valid;
  const bool imemIn = q.imem_valid && mem.inRange(q.imem_address);
  const bool dmemIn = q.dmem_valid && mem.inRange(q.dmem_address);
  n.imemFault = n.imemReady && !imemIn;
  n.dmemFault = n.dmemReady && !dmemIn;
  n.imemWord = (n.imemReady && imemIn) ? mem.word32(q.imem_address) : 0;
  n.dmemWord = (n.dmemReady && !q.dmem_write && dmemIn) ? mem.word32(q.dmem_address) : 0;
  return n;
}

// Guess of the attempt-1 inputs from the committed state alone (speed only).
static Inputs guess(const StateWire &w, const Memory &mem) {
  const auto packed = w.packed();
  const auto &s = packed.value();
#define sfield bitsOf
  Inputs g;
  const bool busy = sfield<1013, 1>(s);
  const std::uint32_t pc = static_cast<std::uint32_t>(busy ? sfield<981, 32>(s) : sfield<1046, 32>(s));
  const bool bufferValid = sfield<979, 1>(s);
  g.imemReady = busy || !bufferValid;
  if (g.imemReady) {
    g.imemFault = !mem.inRange(pc);
    g.imemWord = g.imemFault ? 0 : mem.word32(pc);
  }
  const bool wbStore = sfield<340, 1>(s) && sfield<204, 1>(s) && !sfield<102, 1>(s);
  const bool memLoad = sfield<615, 1>(s) && sfield<480, 1>(s) && !sfield<377, 1>(s) && !sfield<379, 1>(s);
  if (wbStore) {
    g.dmemReady = true;
    g.dmemFault = !mem.inRange(static_cast<std::uint32_t>(sfield<172, 32>(s)) & ~3u);
  } else if (memLoad) {
    const std::uint32_t a = static_cast<std::uint32_t>(sfield<447, 32>(s)) & ~3u;
    g.dmemReady = true;
    g.dmemFault = !mem.inRange(a);
    g.dmemWord = g.dmemFault ? 0 : mem.word32(a);
  }
#undef sfield
  return g;
}

// Per-lane statistics on private cache lines; the trace hash travels with the
// state handoff so its order equals the committed cycle order.
struct alignas(128) Stats {
  std::uint64_t cycles = 0, events = 0, hash = 0xcbf29ce484222325ull;
  std::uint64_t guessHits = 0, extraQueries = 0;
  bool terminal = false;
};
struct Run {
  Memory mem;
  Stats lane[2];
  Stats total() const {
    Stats t = lane[0];
    t.cycles += lane[1].cycles; t.events += lane[1].events;
    t.guessHits += lane[1].guessHits; t.extraQueries += lane[1].extraQueries;
    t.terminal = lane[0].terminal || lane[1].terminal;
    return t;
  }
  bool apply(Stats &st, const ResWire &committed) {
    auto &hash = st.hash; auto &events = st.events; auto &cycles = st.cycles; auto &terminal = st.terminal;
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

// Converge the cycle inputs from attempt-0 result r0, exactly reproducing the
// baseline attempt sequence; 'spec' (if non-null) names the inputs of a query
// already evaluated on this lane.  Commits the converged evaluation.
using PreCommit = void (*)(void *, Lane &, const ResWire &);
static ResWire converge(Lane &lane, Run &run, Stats &st, const ResWire &r0, const Inputs *spec,
                        PreCommit hook = nullptr, void *hookArg = nullptr) {
  Inputs cur;  // attempt-0 inputs: idle bus
  Inputs next = derive(r0, run.mem);
  if (next == cur) {  // attempt 0 itself converged: evaluate it for the commit
    if (spec) lane.model.DiscardNext();
    BusWire b; cur.toBus(b); lane.query(b);
    ++st.extraQueries;
    if (hook) hook(hookArg, lane, lane.model.result_0);
    lane.model.reuseEvaluated = true;
    lane.step("commit failed");
    return lane.model.result_0;
  }
  bool held = false;
  if (spec && *spec == next) { held = true; ++st.guessHits; }
  else if (spec) lane.model.DiscardNext();
  for (int attempt = 1; attempt < 8; ++attempt) {
    cur = next;
    if (!held) { BusWire b; cur.toBus(b); lane.query(b); ++st.extraQueries; }
    held = false;
    next = derive(lane.model.result_0, run.mem);
    if (next == cur) {
      if (hook) hook(hookArg, lane, lane.model.result_0);
      lane.model.reuseEvaluated = true;
      lane.step("commit failed");
      return lane.model.result_0;
    }
    lane.model.DiscardNext();
  }
  throw std::runtime_error("blocking memory feedback did not settle");
}

// Sequence-stamped handoff lines: every 64-byte line carries 7 payload words
// and the cycle number it belongs to, so the reader needs no separate token
// line (one coherence transfer per line, all lines in flight at once).
struct alignas(64) SeqLine {
  std::uint64_t w[7];
  std::atomic<std::uint64_t> seq{0};
};
template <std::size_t Words> struct SeqBlock {
  static constexpr std::size_t kLines = (Words + 6) / 7;
  SeqLine line[kLines];
  void publish(const std::uint64_t *src, std::uint64_t c) {
    for (std::size_t l = 0; l < kLines; ++l) {
      for (std::size_t i = 0; i < 7; ++i) {
        const std::size_t k = l * 7 + i;
        line[l].w[i] = k < Words ? src[k] : 0;
      }
      line[l].seq.store(c, std::memory_order_release);
    }
  }
  // Spin until every line carries cycle >= c (all lines polled each round so
  // their misses overlap); returns the smallest observed sequence number.
  std::uint64_t await(std::uint64_t c) const {
    while (true) {
      std::uint64_t lo = ~0ull;
      for (std::size_t l = 0; l < kLines; ++l) lo = std::min(lo, line[l].seq.load(std::memory_order_acquire));
      if (lo >= c) return lo;
    }
  }
  void read(std::uint64_t *dst) const {
    for (std::size_t l = 0; l < kLines; ++l)
      for (std::size_t i = 0; i < 7; ++i) {
        const std::size_t k = l * 7 + i;
        if (k < Words) dst[k] = line[l].w[i];
      }
  }
  void abort() { for (auto &l : line) l.seq.store(~0ull); }
  void own() const { for (auto &l : line) _m_prefetchw(&l); }
};
using StateMaskT = StateWire::packed_type::Mask;
using ResMaskT = ResWire::packed_type::Mask;
static constexpr std::size_t kStateWords = StateMaskT::kWords;
static constexpr std::size_t kResWords = ResMaskT::kWords;
// payload: state value plane, trace hash, compact flag
using StateBlock = SeqBlock<kStateWords + 2>;
using LowBlock = SeqBlock<kResWords>;

struct alignas(128) Slot {
  alignas(64) StateBlock seqState;
  alignas(64) LowBlock seqLow;
  alignas(128) std::atomic<std::uint64_t> stateToken{0};  // cycle whose state is in 'state'
  std::uint64_t stateStamp = 0, lowStamp = 0;              // TSC at publication (profiling)
  std::uint64_t hash = 0;                                  // trace hash after the previous cycle
  alignas(128) StateWire state;                            // full four-state copy (fallback)
  alignas(128) StateWire::packed_type::Mask stateValue;    // compact: value plane only
  bool compact = false;                                    // stateValue valid, state fully known
  alignas(128) std::atomic<std::uint64_t> lowToken{0};    // cycle whose attempt 0 is in 'low'
  alignas(128) ResWire low;
};
struct alignas(128) Shared {
  Slot toLane[2];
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
static constexpr std::uint64_t kDone = ~0ull;
// Early publication (fold2e): once the cycle has converged, the next state is
// the state DFF's D input (rising edge, no reset), so it is applied/published
// before the commit Step; after the Step the committed q is compared with the
// published value and any difference aborts the run.
struct EarlyCtx {
  Run *run; Stats *st; struct Slot *out; std::uint64_t cycle;
  bool published = false, done = false;
  std::uint64_t value[64];
};
static const bool g_compact = std::getenv("DHRY_FULLSTATE") == nullptr;
using StateMask = StateWire::packed_type::Mask;
static const StateMask kAllKnown = ~StateMask{0};
// Publish the committed state. A fully known state (no X, no Z) is exactly
// described by its value plane; otherwise the complete wire is sent.
static void publishState(Slot &out, const StateWire &s) {
  const auto &p = s.packed();
  out.compact = g_compact && s.isFullyKnown();
  if (out.compact) out.stateValue = p.value();
  else out.state = s;
}
static void receiveState(const Slot &in, StateWire &s) {
  if (in.compact) s = StateWire::fromPacked(StateWire::packed_type::fromMasks(in.stateValue, kAllKnown, StateMask{0}));
  else s = in.state;
}
static const bool g_prefetch = std::getenv("DHRY_NOPREFETCHW") == nullptr;
static const bool g_seqOwn = std::getenv("DHRY_SEQOWN") != nullptr;
// Push freshly written handoff lines out of the writer's private cache so the
// reader hits the shared L3 instead of a remote-L2 snoop (DHRY_CLDEMOTE=1).
static const bool g_demote = std::getenv("DHRY_CLDEMOTE") != nullptr;
static inline void demote(const void *p, std::size_t n) {
  if (!g_demote) return;
  for (std::size_t o = 0; o < n; o += 64) asm volatile("cldemote %0" ::"m"(*(static_cast<const char *>(p) + o)));
}
static inline void ownLines(const void *p, std::size_t n) {
  if (!g_prefetch) return;
  for (std::size_t o = 0; o < n; o += 64) _m_prefetchw(static_cast<const char *>(p) + o);
}
// Wait until token >= c. DHRY_PAUSE=1 uses _mm_pause (≈140 cycles on this
// microarchitecture); the default spins on plain acquire loads.
static const bool g_usePause = std::getenv("DHRY_PAUSE") != nullptr;
static inline std::uint64_t awaitToken(const std::atomic<std::uint64_t> &tok, std::uint64_t c) {
  std::uint64_t t;
  if (g_usePause) {
    while ((t = tok.load(std::memory_order_acquire)) < c) _mm_pause();
  } else {
    while ((t = tok.load(std::memory_order_acquire)) < c) {}
  }
  return t;
}
struct alignas(128) Prof { std::uint64_t latState = 0, latLow = 0, lowEndToConvEnd = 0, waitState = 0, copyIn = 0, spec = 0, waitLow = 0, conv = 0, copyOut = 0, low = 0, n = 0; };
static Prof g_prof[2];

int main(int argc, char **argv) {
  if (argc < 2) {
    std::cerr << "usage: dhry_sim_fold2 <image.bin> [fold2|fold1] [cpuA cpuB]\n";
    return 2;
  }
  const std::string mode = argc > 2 ? argv[2] : "fold2";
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

  if (mode == "fold1") {
    Lane a("a");
    ResWire r0 = a.init();
    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t tConv = 0, tLow = 0;
    std::uint64_t c = 0;
    for (; c < maxCycles; ++c) {
      const std::uint64_t k0 = __rdtsc();
      const bool done = run->apply(run->lane[0], converge(a, *run, run->lane[0], r0, nullptr));
      const std::uint64_t k1 = __rdtsc();
      r0 = a.lowStep();
      tLow += __rdtsc() - k1;
      tConv += k1 - k0;
      if (done) break;
    }
    std::cout << "fold1_tsc: conv=" << double(tConv) / c << " low=" << double(tLow) / c << "\n";
    seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  } else if (mode == "fold2" || mode == "fold2s" || mode == "fold2e") {
    const bool early = mode == "fold2e";
    const bool seqMode = mode == "fold2s" || early;
    std::atomic<int> ready{0};
    std::chrono::steady_clock::time_point t0;
    auto fail = [&](const char *what) {
      if (shared->error.exchange(1) == 0) std::snprintf(shared->message, sizeof shared->message, "%s", what);
      shared->stop.store(true);
      for (auto &s : shared->toLane) { s.stateToken.store(kDone); s.lowToken.store(kDone); s.seqState.abort(); s.seqLow.abort(); }
    };
    auto finish = [&](Slot &out) {
      seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      out.stateToken.store(kDone);
      out.lowToken.store(kDone);
      out.seqState.abort();
      out.seqLow.abort();
      shared->stop.store(true);
    };
    auto worker = [&](int id) {
      try {
        pinTo(cpu[id]);
        Lane lane(id ? "b" : "a");  // constructed on its own thread (own arena)
        const ResWire r0 = lane.init();
        Slot &in = shared->toLane[id];
        Stats &st = run->lane[id];
        Slot &out = shared->toLane[id ^ 1];
        ready.fetch_add(1);
        while (ready.load() < 2) _mm_pause();
        if (id == 0) t0 = std::chrono::steady_clock::now();
        bool earlyDone = false;
        for (std::uint64_t c = id; c < maxCycles; c += 2) {
          bool done;
          if (c == 0) {
            done = run->apply(st, converge(lane, *run, st, r0, nullptr));
          } else {
            Prof &pf = g_prof[id];
            std::uint64_t t, k0 = __rdtsc();
            std::uint64_t k1;
            if (seqMode) {
              t = in.seqState.await(c);
              if (t == kDone) return;
              k1 = __rdtsc();
              std::uint64_t buf[kStateWords + 2];
              in.seqState.read(buf);
              st.hash = buf[kStateWords];
              if (buf[kStateWords + 1]) {
                StateMaskT v{0};
                for (std::size_t k = 0; k < kStateWords; ++k) v.setWord(k, buf[k]);
                lane.model.state() = StateWire::fromPacked(StateWire::packed_type::fromMasks(v, kAllKnown, StateMask{0}));
              } else {
                lane.model.state() = in.state;  // not fully known: full wire (written before the lines)
              }
            } else {
              t = awaitToken(in.stateToken, c);
              if (t == kDone) return;
              k1 = __rdtsc();
              receiveState(in, lane.model.state());
              st.hash = in.hash;
            }
            std::uint64_t k2 = __rdtsc();
            const Inputs g = guess(lane.model.state(), run->mem);
            BusWire gb; g.toBus(gb);
            lane.query(gb);  // speculative attempt 1, concurrent with the other lane's low Step
            std::uint64_t k3 = __rdtsc();
            ResWire lowValue;
            const ResWire *attempt0 = &in.low;
            if (seqMode) {
              t = in.seqLow.await(c);
              if (t == kDone) return;
              std::uint64_t buf[kResWords];
              in.seqLow.read(buf);
              ResMaskT v{0};
              for (std::size_t k = 0; k < kResWords; ++k) v.setWord(k, buf[k]);
              // attempt 0 is consumed only through derive(), i.e. its value plane
              lowValue = ResWire::fromPacked(ResWire::packed_type::fromMasks(v, ~ResMaskT{0}, ResMaskT{0}));
              attempt0 = &lowValue;
              if (g_seqOwn) out.seqState.own();
            } else {
              t = awaitToken(in.lowToken, c);
              if (t == kDone) return;
              ownLines(&out.state, sizeof(StateWire));
            }
            std::uint64_t k4 = __rdtsc();
            if (!seqMode) {
              pf.latState += k1 - in.stateStamp;
              pf.latLow += (k4 > in.lowStamp ? k4 - in.lowStamp : 0);
            }
            if (early) {
              EarlyCtx ctx{run.get(), &st, &out, c + 1};
              auto hook = [](void *p, Lane &ln, const ResWire &r) {
                auto &x = *static_cast<EarlyCtx *>(p);
                x.done = x.run->apply(*x.st, r);  // memory effects first: the receiver reads memory
                if (x.done) return;
                const StateWire &d = ln.model.impl->pyc_instance_state_d.element(0);
                if (!d.isFullyKnown() || !ln.model.impl->pyc_instance_state_rst.element(0).isFullyKnown() ||
                    ln.model.impl->pyc_instance_state_rst.element(0).value().toBool())
                  return;  // fall back to publishing after the commit
                std::uint64_t buf[kStateWords + 2];
                const auto &v = d.packed().value();
                for (std::size_t k = 0; k < kStateWords; ++k) buf[k] = x.value[k] = v.word(k);
                buf[kStateWords] = x.st->hash;
                buf[kStateWords + 1] = 1;
                x.out->seqState.publish(buf, x.cycle);
                x.published = true;
              };
              converge(lane, *run, st, *attempt0, &g, hook, &ctx);
              done = ctx.done;
              if (ctx.published) {
                const auto &q = lane.model.state();
                bool same = q.isFullyKnown();
                const auto &v = q.packed().value();
                for (std::size_t k = 0; same && k < kStateWords; ++k) same = v.word(k) == ctx.value[k];
                if (!same) throw std::runtime_error("early-published state differs from committed state");
                earlyDone = true;
              }
            } else {
              done = run->apply(st, converge(lane, *run, st, *attempt0, &g));
            }
            std::uint64_t k5 = __rdtsc();
            pf.waitState += k1 - k0; pf.copyIn += k2 - k1; pf.spec += k3 - k2; pf.waitLow += k4 - k3; pf.conv += k5 - k4; ++pf.n;
          }
          if (done) { finish(out); return; }
          std::uint64_t m0 = __rdtsc();
          if (earlyDone) {
            earlyDone = false;  // already published from D
          } else if (seqMode) {
            const StateWire &s = lane.model.state();
            std::uint64_t buf[kStateWords + 2];
            const bool compact = s.isFullyKnown();
            if (!compact) out.state = s;
            const auto &v = s.packed().value();
            for (std::size_t k = 0; k < kStateWords; ++k) buf[k] = v.word(k);
            buf[kStateWords] = st.hash;
            buf[kStateWords + 1] = compact;
            out.seqState.publish(buf, c + 1);
          } else {
            publishState(out, lane.model.state());
            out.hash = st.hash;
            out.stateStamp = __rdtsc();
            out.stateToken.store(c + 1, std::memory_order_release);
            demote(&out.state, sizeof(StateWire) + 128);
          }
          std::uint64_t m1 = __rdtsc();
          if (seqMode) {
            const ResWire low = lane.lowStep();  // attempt 0 of cycle c+1
            std::uint64_t buf[kResWords];
            const auto &v = low.packed().value();
            for (std::size_t k = 0; k < kResWords; ++k) buf[k] = v.word(k);
            out.seqLow.publish(buf, c + 1);
          } else {
            out.low = lane.lowStep();  // attempt 0 of cycle c+1
            out.lowStamp = __rdtsc();
            out.lowToken.store(c + 1, std::memory_order_release);
            demote(&out.lowToken, 128 + sizeof(ResWire));
          }
          std::uint64_t m2 = __rdtsc();
          g_prof[id].copyOut += m1 - m0; g_prof[id].low += m2 - m1;
        }
      } catch (const std::exception &e) {
        fail(e.what());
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

  const Stats tot = run->total();
  // the lane that executed the last cycle holds the final hash
  const std::uint64_t finalHash = (mode == "fold1" || run->lane[0].terminal) ? run->lane[0].hash : run->lane[1].hash;
  std::cout << "mode=" << mode << "\n"
            << "cycles=" << tot.cycles << "\n"
            << "retire_events=" << tot.events << "\n"
            << "terminal=" << (tot.terminal ? "trap" : "none") << "\n"
            << "wall_seconds=" << seconds << "\n"
            << "cycles_per_second=" << double(tot.cycles) / seconds << "\n"
            << "guess_hit_rate=" << double(tot.guessHits) / double(tot.cycles) << "\n"
            << "extra_queries_per_cycle=" << double(tot.extraQueries) / double(tot.cycles) << "\n"
            << "trace_hash=" << std::hex << finalHash << std::dec << "\n";
  for (auto &p : g_prof) if (p.n) {
    const double n = double(p.n);
    std::cout << "lane_tsc: latState=" << p.latState / n << " latLow=" << p.latLow / n << " waitState=" << p.waitState / n << " copyIn=" << p.copyIn / n << " spec=" << p.spec / n
              << " waitLow=" << p.waitLow / n << " conv=" << p.conv / n << " copyOut=" << p.copyOut / n
              << " low=" << p.low / n << "\n";
  }
  for (unsigned w = 0; w < 8; ++w) {
    const std::size_t o = 0x80007F00ull - Memory::base + w * 4;
    const auto &m = run->mem.bytes;
    const std::uint32_t v = m[o] | m[o + 1] << 8 | m[o + 2] << 16 | m[o + 3] << 24;
    std::cout << "result[" << w << "]=0x" << std::hex << v << std::dec << "\n";
  }
  return 0;
}
