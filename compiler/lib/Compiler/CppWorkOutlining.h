#ifndef PYCIRCUIT_CPP_WORK_OUTLINING_H
#define PYCIRCUIT_CPP_WORK_OUTLINING_H
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace acir::compiler {
// This is a code-size target between complete statement groups, not a limit
// on an indivisible scalar expression or region evaluator.
class CppWorkOutlining {
public:
  static constexpr std::size_t outlineTriggerBytes = 256 * 1024;
  static constexpr std::size_t partBytes = 8 * 1024;
  static constexpr std::size_t pageFields = 32;
  static constexpr std::size_t dispatchFanout = 32;
  CppWorkOutlining() : stream(pending) {}

  struct PlaneReference {
    std::string storage, value;
  };
  PlaneReference plane(llvm::StringRef type, llvm::StringRef name,
                       bool borrowedConstant = false) {
    auto page = planes.size() / pageFields;
    planes.push_back({type.str(), name.str(), borrowedConstant});
    std::string value =
        "pyc_values.page_" + std::to_string(page) + "." + name.str();
    return {value, borrowedConstant ? "(*" + value + ")" : value};
  }
  // Called only at emission-owned statement boundaries, never by inspecting
  // generated C++ syntax. Region-local temporaries remain in one group.
  void finishStatement() {
    stream.flush();
    if (!pending.empty())
      append(parts, pending);
    pending.clear();
  }
  void initialize(llvm::StringRef statement) { append(initializers, statement); }
  void emit(llvm::raw_ostream &out, bool known = false,
            llvm::StringRef guard = {}) {
    std::string prefix = known ? "pyc_known_work" : "pyc_work";
    std::string frame = prefix + "_frame";
    out << "private:\n  // Work statement target: " << partBytes
        << " bytes; largest indivisible group: " << maxStatementBytes
        << " bytes.\n";
    for (std::size_t start = 0; start < planes.size(); start += pageFields) {
      auto page = start / pageFields;
      out << "  struct " << prefix << "_page_" << page << " {\n";
      for (std::size_t i = start;
           i < std::min(start + pageFields, planes.size()); ++i) {
        auto &plane = planes[i];
        out << "    " << (plane.constant ? "const " : "") << plane.type
            << (plane.constant ? " *" : " ") << plane.name
            << (plane.constant ? " = nullptr" : "") << ";\n";
      }
      // Each constructor initializes at most one page. A single large frame
      // constructor must not become the new unbounded generated function.
      out << "    pyc_work_noinline " << prefix << "_page_" << page
          << "() {}\n  };\n";
    }
    out << "  struct " << frame << " {\n";
    for (std::size_t start = 0; start < planes.size(); start += pageFields) {
      auto page = start / pageFields;
      out << "    " << prefix << "_page_" << page << " page_" << page << ";\n";
    }
    // Dynamic fields are overwritten on each Work. Fields proved independent
    // of ports and state are filled once, before publishing the new frame.
    out << "  };\n  std::unique_ptr<" << frame << "> " << frame
        << "_storage;\n";
    auto initCalls = emitParts(out, frame, initializers, frame + "_init_",
                               frame + "_init_dispatch_", "static ");
    auto calls = emitParts(out, frame, parts, prefix + "_part_",
                           prefix + "_dispatch_", "");
    out << "  static auto " << frame << "_create() {\n"
        << "    auto storage = std::make_unique_for_overwrite<" << frame
        << ">();\n";
    for (const auto &call : initCalls)
      out << "    " << call << "(*storage);\n";
    out << "    return storage;\n  }\n";
    if (known) {
      out << "  void pyc_run_known_work() {\n";
    } else {
      out << "public:\n  void Work() {\n    pyc_clear_check_snapshots();\n"
             "    try {\n";
      if (!guard.empty())
        out << "      if (" << guard << ") return pyc_run_known_work();\n";
    }
    out << "      if (!" << frame << "_storage) " << frame << "_storage = "
        << frame << "_create();\n"
        << "      auto &pyc_values = *" << frame << "_storage;\n";
    for (auto &name : calls)
      out << "      " << name << "(pyc_values);\n";
    if (!known)
      out << "    } catch (...) { DiscardNext(); throw; }\n";
    out << "  }\n";
  }

private:
  std::string pending;

public:
  llvm::raw_string_ostream stream;

private:
  struct Plane {
    std::string type, name;
    bool constant;
  };
  static std::vector<std::string>
  emitParts(llvm::raw_ostream &out, llvm::StringRef frame,
            const std::vector<std::string> &groups, const std::string &partPrefix,
            const std::string &dispatchPrefix, llvm::StringRef qualifier) {
    std::vector<std::string> calls;
    for (std::size_t i = 0; i < groups.size(); ++i) {
      auto name = partPrefix + std::to_string(i);
      out << "  " << qualifier << "pyc_work_noinline void " << name << "(" << frame
          << " &pyc_values) {\n"
          << groups[i] << "  }\n";
      calls.push_back(name);
    }
    // Preserve order, while also bounding call-only dispatch functions.
    for (std::size_t level = 0; calls.size() > dispatchFanout; ++level) {
      std::vector<std::string> next;
      for (std::size_t start = 0; start < calls.size();
           start += dispatchFanout) {
        auto name = dispatchPrefix + std::to_string(level) + "_" +
                    std::to_string(start / dispatchFanout);
        out << "  " << qualifier << "pyc_work_noinline void " << name << "(" << frame
            << " &pyc_values) {\n";
        for (std::size_t i = start;
             i < std::min(start + dispatchFanout, calls.size()); ++i)
          out << "    " << calls[i] << "(pyc_values);\n";
        out << "  }\n";
        next.push_back(name);
      }
      calls = std::move(next);
    }
    return calls;
  }
  void append(std::vector<std::string> &groups, llvm::StringRef statement) {
    maxStatementBytes = std::max(maxStatementBytes, statement.size());
    if (groups.empty() || (!groups.back().empty() &&
                           groups.back().size() + statement.size() > partBytes))
      groups.emplace_back();
    groups.back().append(statement);
  }

  std::vector<std::string> parts, initializers;
  std::vector<Plane> planes;
  std::size_t maxStatementBytes = 0;
};

inline llvm::StringRef cppWorkModulePoolSupport() {
  static const std::string pool = [] {
    std::string text = R"cpp(
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <thread>
#include <vector>

// Resident worker pool with a two-deep mailbox per worker: the dispatcher keeps
// the next task queued so a finished task is followed immediately by the next
// one, and the workers spin on their own mailbox instead of blocking. Threads
// live for the whole run; PYC_WORKERS sets how many there are.
//
// A batch started from inside a batch has no mailbox of its own: the calling
// thread already owns an outer slot and the outer generation is still live.
// Such a nested batch is published as a frame instead. Its leader runs its own
// share of the frame, and every thread that is currently idle - a worker
// waiting for its next mailbox tag, a worker inside a batch without a task,
// and the dispatching thread between hand-outs - steals one task from it. A
// frame stays published until its last task reports done, so the leader never
// reads a child's results early.

class pyc_module_pool {
public:
  static pyc_module_pool &instance() {
    static pyc_module_pool pool(workers_from_env());
    return pool;
  }
  static std::size_t workers_from_env() {
    if (const char *v = std::getenv("PYC_WORKERS")) {
      const long p = std::strtol(v, nullptr, 10);
      if (p > 0) return static_cast<std::size_t>(p);
    }
    return 1;
  }
  std::size_t workers() const { return workers_; }

  void run(std::span<const gfsim::WorkItem> items) {
    if (items.empty()) return;
    if (busy_ && items.size() > 1) {
      run_nested(items);
      return;
    }
    if (busy_ || workers_ <= 1 || items.size() <= 1) {
      for (const gfsim::WorkItem &it : items) it.work(it.instance);
      return;
    }
    const unsigned long gen = generation_.load(std::memory_order_relaxed) + 1;
    const std::uint64_t tag = tagOf(gen);
    batch_.store(items.data(), std::memory_order_relaxed);
    batchSize_.store(items.size(), std::memory_order_relaxed);
    for (std::size_t w = 0; w < workers_; ++w) {
      for (std::size_t k = 0; k < kDepth; ++k)
        slots_[w].s[k].claim.store(kEmpty, std::memory_order_relaxed);
      slots_[w].finished.store(0, std::memory_order_relaxed);
    }
    std::atomic_thread_fence(std::memory_order_release);
    generation_.store(gen, std::memory_order_release);
    busy_ = true;
    dispatch(tag);
    busy_ = false;
  }
)cpp";
    text += R"cpp(
private:
  static constexpr std::size_t kMaxWorkers = 64;
  static constexpr std::size_t kDepth = 2;
  static constexpr std::size_t kMaxFrames = 128;
  static constexpr std::uint64_t kEmpty = 0;
  static constexpr std::uint64_t kDone = 0x80000000ull << 32;
  static constexpr std::uint64_t kIndexMask = 0xffffffffull;
  // Slots reserve kEmpty (0) and kDone (bit 63). Tags take bits 32..62 and
  // are offset by one, so a wrapped generation is never mistaken for an empty
  // slot or for the batch-end marker.
  static constexpr std::uint64_t tagOf(unsigned long gen) {
    return ((static_cast<std::uint64_t>(gen) & 0x3fffffffull) + 1) << 32;
  }
  struct alignas(64) Slot {
    std::atomic<std::uint64_t> claim{kEmpty};
    std::atomic<std::size_t> index{0};
  };
  struct alignas(64) Mailbox {
    Slot s[kDepth];
    std::atomic<std::size_t> finished{0};
  };
  // One published nested batch. head packs the batch's generation with its
  // size, next packs the same generation with the number of claimed tasks,
  // and the frame is handed back only after every claimed task reported done.
  // The generation is what makes reuse safe: a thread that looked at a frame
  // while an older batch owned it cannot claim a task of the newer batch,
  // because its claim compares against the generation it observed. The
  // members carry no default initializer: GCC rejects an in-class static
  // definition of a member whose type still needs one, so the array is
  // value-initialized instead.
  struct alignas(64) Frame {
    std::atomic<const gfsim::WorkItem *> items;
    std::atomic<std::uint64_t> head;
    std::atomic<std::uint64_t> next;
    std::atomic<std::size_t> done;
  };
  static inline Frame frames_[kMaxFrames]{};
  static inline std::atomic<unsigned> frame_hi_{0};
  static inline std::atomic<std::uint64_t> frame_generation_{0};

  explicit pyc_module_pool(std::size_t workers)
      : workers_(workers < 1 ? 1 : (workers > kMaxWorkers ? kMaxWorkers : workers)) {
    if (workers_ <= 1) return;
    threads_.reserve(workers_);
    for (std::size_t i = 0; i < workers_; ++i)
      threads_.emplace_back([this, i] { worker(i); });
  }
  ~pyc_module_pool() {
    retire_.store(true, std::memory_order_release);
    for (auto &t : threads_)
      if (t.joinable()) t.join();
  }

  bool anySlotBusy() const {
    for (std::size_t w = 0; w < workers_; ++w)
      for (std::size_t k = 0; k < kDepth; ++k)
        if (slots_[w].s[k].claim.load(std::memory_order_acquire) != kEmpty) return true;
    return false;
  }

  void dispatch(std::uint64_t tag) {
    const std::size_t size = batchSize_.load(std::memory_order_relaxed);
    std::size_t next = 0;
    bool sent = false;
    for (;;) {
      if (!sent) {
        // Hand out one slot per worker before the second slot of any worker, so the
        // heaviest tasks land on different workers instead of queueing.
        for (std::size_t k = 0; k < kDepth; ++k) {
          for (std::size_t n = 0; n < workers_ && next < size; ++n) {
            const std::size_t w = (k & 1u) ? (workers_ - 1 - n) : n;
            Slot &s = slots_[w].s[k];
            if (s.claim.load(std::memory_order_relaxed) == kEmpty) {
              s.index.store(next, std::memory_order_relaxed);
              s.claim.store(tag, std::memory_order_release);
              ++next;
            }
          }
        }
        if (next >= size && !anySlotBusy()) {
          for (std::size_t w = 0; w < workers_; ++w)
            for (std::size_t k = 0; k < kDepth; ++k)
              slots_[w].s[k].claim.store(kDone, std::memory_order_release);
          sent = true;
        }
      } else {
        std::size_t finished = 0;
        for (std::size_t w = 0; w < workers_; ++w)
          finished += slots_[w].finished.load(std::memory_order_acquire);
        if (finished >= size) return;
      }
      __builtin_ia32_pause();
    }
  }

  // Publish a nested batch as a frame, run this thread's share of it, and
  // return only once every task another thread stole has finished.
  void run_nested(std::span<const gfsim::WorkItem> items) {
    Frame *frame = acquire_frame(items.data(), items.size());
    if (!frame) {
      for (const gfsim::WorkItem &it : items) it.work(it.instance);
      return;
    }
    const std::size_t size = items.size();
    for (;;) {
      const std::uint64_t claimed =
          frame->next.fetch_add(1, std::memory_order_relaxed);
      const std::size_t i = static_cast<std::size_t>(claimed & kIndexMask);
      if (i >= size) break;
      items[i].work(items[i].instance);
      frame->done.fetch_add(1, std::memory_order_release);
    }
    // The last claimed task may be running on another thread; help other
    // frames instead of spinning idle until this one finishes.
    while (frame->done.load(std::memory_order_acquire) < size) {
      help_frames();
      __builtin_ia32_pause();
    }
    // next is already past size, so no thread can claim this batch again,
    // and done == size means no claimed task is still running.
    frame->items.store(nullptr, std::memory_order_release);
  }

  // Claim a free frame and publish the batch as a new generation. items is
  // written before the next store that publishes the generation, so a thread
  // that wins a claim of this generation already sees the item array.
  Frame *acquire_frame(const gfsim::WorkItem *items, std::size_t size) {
    if (size > kIndexMask) return nullptr;
    for (std::size_t f = 0; f < kMaxFrames; ++f) {
      Frame &frame = frames_[f];
      const gfsim::WorkItem *expected = nullptr;
      if (!frame.items.compare_exchange_strong(expected, items,
                                               std::memory_order_release,
                                               std::memory_order_relaxed))
        continue;
      const std::uint64_t generation =
          frame_generation_.fetch_add(1, std::memory_order_relaxed) + 1;
      frame.head.store((generation << 32) | static_cast<std::uint64_t>(size),
                       std::memory_order_relaxed);
      frame.done.store(0, std::memory_order_relaxed);
      frame.next.store(generation << 32, std::memory_order_release);
      unsigned hi = frame_hi_.load(std::memory_order_relaxed);
      while (hi < f + 1 &&
             !frame_hi_.compare_exchange_weak(hi, static_cast<unsigned>(f + 1),
                                              std::memory_order_release,
                                              std::memory_order_relaxed)) {
      }
      return &frame;
    }
    return nullptr;
  }

  // Steal one task from the newest published frame. Only called when the
  // caller has no work of its own, so the mailbox stays the fast path.
  static void help_frames() {
    const unsigned hi = std::min<unsigned>(
        frame_hi_.load(std::memory_order_acquire),
        static_cast<unsigned>(kMaxFrames));
    for (unsigned f = hi; f-- > 0;) {
      Frame &frame = frames_[f];
      const std::uint64_t head = frame.head.load(std::memory_order_acquire);
      const std::uint64_t generation = head >> 32;
      const std::size_t size = static_cast<std::size_t>(head & kIndexMask);
      std::uint64_t claim = frame.next.load(std::memory_order_relaxed);
      // Both halves must describe the same generation, otherwise the frame
      // has already moved on to another batch.
      if ((claim >> 32) != generation) continue;
      const std::size_t i = static_cast<std::size_t>(claim & kIndexMask);
      if (i >= size) continue;
      if (!frame.next.compare_exchange_weak(claim, claim + 1,
                                            std::memory_order_acquire,
                                            std::memory_order_relaxed))
        continue;
      // The successful claim proves this frame is still in that generation
      // and that the batch cannot retire before the task reports done, so
      // the item array below belongs to the claimed batch.
      const gfsim::WorkItem *items = frame.items.load(std::memory_order_acquire);
      if (!items) continue;
      // A thread outside a batch can still execute a module Work that
      // dispatches children; those must publish frames instead of starting
      // a second top-level batch.
      struct BusyScope {
        BusyScope() : saved_(busy_) { busy_ = true; }
        ~BusyScope() { busy_ = saved_; }
        bool saved_;
      } busyScope;
      items[i].work(items[i].instance);
      frame.done.fetch_add(1, std::memory_order_release);
      return;
    }
  }
)cpp";
    text += R"cpp(
  void worker(std::size_t me) {
    unsigned long seen = 0;
    Mailbox &box = slots_[me];
    for (;;) {
      while (generation_.load(std::memory_order_acquire) == seen) {
        if (retire_.load(std::memory_order_relaxed)) return;
        help_frames();
        __builtin_ia32_pause();
      }
      if (retire_.load(std::memory_order_relaxed)) return;
      seen = generation_.load(std::memory_order_acquire);
      const std::uint64_t tag = tagOf(seen);
      const gfsim::WorkItem *batch = batch_.load(std::memory_order_relaxed);
      // A batch started by Work on this worker must not reset the shared
      // mailbox while the outer batch is still live, so it goes through the
      // frame stack instead.
      struct BusyScope {
        BusyScope() { busy_ = true; }
        ~BusyScope() { busy_ = false; }
      } busyScope;
      std::size_t done = 0;
      bool stop = false;
      while (!stop) {
        bool acted = false;
        for (std::size_t k = 0; k < kDepth; ++k) {
          const std::uint64_t c = box.s[k].claim.load(std::memory_order_acquire);
          if (c == tag) {
            const std::size_t i = box.s[k].index.load(std::memory_order_relaxed);
            batch[i].work(batch[i].instance);
            box.finished.store(++done, std::memory_order_release);
          // Free the slot only once the work is done, so a worker
          // busy with a long task is never seen as having room.
          box.s[k].claim.store(kEmpty, std::memory_order_release);
            acted = true;
          } else if (c == kDone) {
            stop = true;
          }
        }
        if (stop) break;
        if (!acted) {
          if (generation_.load(std::memory_order_acquire) != seen) break;
          help_frames();
          __builtin_ia32_pause();
        }
      }
    }
  }

  std::size_t workers_ = 1;
  std::vector<std::thread> threads_;
  std::atomic<unsigned long> generation_{0};
  std::atomic<bool> retire_{false};
  std::atomic<const gfsim::WorkItem *> batch_{nullptr};
  std::atomic<std::size_t> batchSize_{0};
  Mailbox slots_[kMaxWorkers];
  static inline thread_local bool busy_ = false;
)cpp";
    text += R"cpp(};
)cpp";
    return text;
  }();
  return pool;
}

inline llvm::StringRef cppWorkRuntimeSupport() {
  return R"cpp(
#if defined(_MSC_VER)
#define pyc_work_noinline __declspec(noinline)
#else
#define pyc_work_noinline __attribute__((noinline))
#endif

template <class Word, bool Value> const Word &pyc_work_bit() noexcept {
  static const Word bit = Word::known(gfsim::Bits<1>{Value});
  return bit;
}

template <std::size_t OutputLanes, std::size_t InputLanes, class Plane>
struct pyc_work_broadcast_view {
  const Plane &source;
  decltype(auto) element(std::size_t lane) const noexcept {
    return source.element(lane / OutputLanes * InputLanes + lane % InputLanes);
  }
};

template <std::size_t OutputLanes, std::size_t InputLanes, class Plane>
auto pyc_work_broadcast(const Plane &source) noexcept {
  return pyc_work_broadcast_view<OutputLanes, InputLanes, Plane>{source};
}

template <class Expression>
struct pyc_work_expression_view {
  Expression expression;
  auto element(std::size_t lane) const noexcept { return expression(lane); }
};

template <class Condition, class True, class False>
auto pyc_work_select_lane(const Condition &condition, const True &whenTrue,
                          const False &whenFalse, std::size_t lane) noexcept {
  const auto guard = condition.element(lane).packed();
  if (guard.isFullyKnown())
    return guard.value().toBool() ? whenTrue.element(lane)
                                  : whenFalse.element(lane);
  using Wire = std::remove_cvref_t<decltype(whenTrue.element(lane))>;
  return Wire::fromPacked(select(guard, whenTrue.element(lane).packed(),
                                        whenFalse.element(lane).packed()));
}

template <class Output, class Condition, class True, class False>
void pyc_work_select(Output &out, const Condition &condition,
                     const True &whenTrue, const False &whenFalse) noexcept {
  for (std::size_t lane = 0; lane < Output::size; ++lane)
    out.element(lane) = pyc_work_select_lane(condition, whenTrue, whenFalse, lane);
}

template <std::size_t Group, class Output, class Condition, class True,
          class False>
void pyc_work_select(Output &out,
                     const pyc_work_broadcast_view<Group, 1, Condition> &condition,
                     const True &whenTrue, const False &whenFalse) noexcept {
  static_assert(Output::size % Group == 0);
  using Wire = std::remove_cvref_t<decltype(out.element(0))>;
  for (std::size_t first = 0; first < Output::size; first += Group) {
    const auto guard = condition.source.element(first / Group).packed();
    if (guard.isFullyKnown()) {
      const auto copy = [&](const auto &source) {
        for (std::size_t lane = first; lane < first + Group; ++lane)
          out.element(lane) = source.element(lane);
      };
      if (guard.value().toBool())
        copy(whenTrue);
      else
        copy(whenFalse);
    } else {
      for (std::size_t lane = first; lane < first + Group; ++lane)
        out.element(lane) = Wire::fromPacked(
            select(guard, whenTrue.element(lane).packed(),
                         whenFalse.element(lane).packed()));
    }
  }
}
)cpp";
}
} // namespace acir::compiler
#endif
