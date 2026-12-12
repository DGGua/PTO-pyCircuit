#ifndef PYCIRCUIT_CPP_WORK_OUTLINING_H
#define PYCIRCUIT_CPP_WORK_OUTLINING_H
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>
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
    if (pending.empty())
      return;
    maxStatementBytes = std::max(maxStatementBytes, pending.size());
    if (parts.empty() || (!parts.back().empty() &&
                          parts.back().size() + pending.size() > partBytes))
      parts.emplace_back();
    parts.back().append(pending);
    recordIntoPart(parts.size() - 1, pending);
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
    const bool parallelWork = !known && ::getenv("PYC_PARALLEL_WORK") != nullptr;
    if (parallelWork)
      emitParallelMachinery(out, frame);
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
    const bool parallel = !known && ::getenv("PYC_PARALLEL_WORK") != nullptr;
    if (parallel) {
      out << "      pyc_parallel_work(pyc_values);\n";
    } else {
      for (auto &name : calls)
        out << "      " << name << "(pyc_values);\n";
    }
    if (!known)
      out << "    } catch (...) { DiscardNext(); throw; }\n";
    out << "  }\n";
    if (::getenv("PYC_DUMP_WORK_GRAPH"))
      dumpGraph(llvm::errs());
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

  // Read/write sets per emitted statement group, used to derive the Work
  // dependency graph. Recording is always on; the dump is opt-in.
  struct PartInfo {
    std::string text;
    std::vector<std::string> reads, writes, pins;
  };
  std::vector<PartInfo> partInfo;

  static bool isMemberWrite(llvm::StringRef text, std::size_t pos,
                            llvm::StringRef member) {
    if (!text.substr(pos).starts_with(member))
      return false;
    std::size_t i = pos + member.size() - 1;
    int depth = 0;
    for (; i < text.size(); ++i) {
      if (text[i] == '(')
        ++depth;
      else if (text[i] == ')' && --depth == 0) {
        ++i;
        break;
      }
    }
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t'))
      ++i;
    return i < text.size() && text[i] == '=' &&
           (i + 1 >= text.size() || text[i + 1] != '=');
  }

  static std::size_t scanName(llvm::StringRef text, std::size_t pos) {
    while (pos < text.size()) {
      const char c = text[pos];
      const bool nameChar = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '_';
      if (!nameChar)
        break;
      ++pos;
    }
    return pos;
  }

  void recordIntoPart(std::size_t index, llvm::StringRef text) {
    while (partInfo.size() <= index)
      partInfo.emplace_back();
    PartInfo &info = partInfo[index];
    info.text += text.str();
    static constexpr llvm::StringLiteral planePrefix = "pyc_values.page_";
    std::size_t pos = 0;
    while ((pos = text.find(planePrefix, pos)) != llvm::StringRef::npos) {
      std::size_t p = pos + planePrefix.size();
      const std::size_t digits = p;
      p = scanName(text, p);
      if (p >= text.size() || text[p] != '.') {
        pos = digits;
        continue;
      }
      std::string token = text.slice(digits, p).str() + ".";
      const std::size_t nameStart = p + 1;
      p = scanName(text, nameStart);
      token += text.slice(nameStart, p).str();
      auto &target = isMemberWrite(text, p, ".element(") ? info.writes : info.reads;
      if (std::find(target.begin(), target.end(), token) == target.end())
        target.push_back(token);
      pos = p;
    }
    // Helper calls write their first argument: pyc_work_select(dest, ...).
    static constexpr llvm::StringLiteral selectPrefix = "pyc_work_select(";
    pos = 0;
    while ((pos = text.find(selectPrefix, pos)) != llvm::StringRef::npos) {
      const std::size_t start = pos + selectPrefix.size();
      if (text.substr(start).starts_with("pyc_values.page_")) {
        std::size_t p = start + 16;  // "pyc_values.page_"
        const std::size_t digits = p;
        p = scanName(text, p);
        if (p < text.size() && text[p] == '.') {
          std::string token = text.slice(digits, p).str() + ".";
          const std::size_t nameStart = p + 1;
          p = scanName(text, nameStart);
          token += text.slice(nameStart, p).str();
          if (std::find(info.writes.begin(), info.writes.end(), token) ==
              info.writes.end())
            info.writes.push_back(token);
        }
      }
      pos = start;
    }
    static constexpr llvm::StringLiteral pinPrefix = "pyc_instance_";
    pos = 0;
    while ((pos = text.find(pinPrefix, pos)) != llvm::StringRef::npos) {
      std::size_t p = pos;
      std::string chain;
      while (p < text.size()) {
        const std::size_t start = p;
        p = scanName(text, p);
        chain += text.slice(start, p).str();
        if (text.substr(p).starts_with("->pyc_instance_")) {
          chain += "/";
          p += 3;
          continue;
        }
        break;
      }
      std::string key;
      if (isMemberWrite(text, p, ".element("))
        key = chain;
      else if (text.substr(p).starts_with("->work("))
        key = chain + "/work";
      if (!key.empty() &&
          std::find(info.pins.begin(), info.pins.end(), key) == info.pins.end())
        info.pins.push_back(key);
      pos = p;
    }
  }

  void dumpGraph(llvm::raw_ostream &out) const {
    const std::size_t n = partInfo.size();
    if (n == 0)
      return;
    llvm::DenseMap<llvm::StringRef, std::size_t> writer;
    std::vector<std::vector<std::size_t>> edges(n);
    std::vector<std::size_t> work(n, 0);
    std::size_t unresolved = 0;
    for (std::size_t i = 0; i < n; ++i) {
      const std::string &text = partInfo[i].text;
      std::size_t ops = 0;
      for (std::size_t p = 0; (p = text.find(".element(", p)) != std::string::npos;
           p += 9)
        ++ops;
      for (std::size_t p = 0; (p = text.find("gfsim::", p)) != std::string::npos;
           p += 8)
        ++ops;
      work[i] = std::max<std::size_t>(ops, 1);
      for (const std::string &w : partInfo[i].writes)
        writer.try_emplace(llvm::StringRef(w), i);
    }
    for (std::size_t i = 0; i < n; ++i) {
      for (const std::string &r : partInfo[i].reads) {
        auto it = writer.find(llvm::StringRef(r));
        if (it == writer.end())
          continue;
        if (it->second < i)
          edges[it->second].push_back(i);
        else if (it->second > i)
          ++unresolved;
      }
    }
    std::vector<std::size_t> indeg(n, 0);
    for (auto &outs : edges)
      for (std::size_t dst : outs)
        ++indeg[dst];
    std::vector<std::size_t> level(n, 0), queue;
    for (std::size_t i = 0; i < n; ++i)
      if (indeg[i] == 0)
        queue.push_back(i);
    std::size_t visited = 0;
    while (!queue.empty()) {
      const std::size_t node = queue.back();
      queue.pop_back();
      ++visited;
      for (std::size_t dst : edges[node]) {
        level[dst] = std::max(level[dst], level[node] + 1);
        if (--indeg[dst] == 0)
          queue.push_back(dst);
      }
    }
    std::vector<std::size_t> width(n, 0), best(n, 0);
    std::size_t totalWork = 0;
    for (std::size_t i = 0; i < n; ++i) {
      ++width[level[i]];
      totalWork += work[i];
    }
    for (std::size_t lv = 0; lv < n; ++lv)
      for (std::size_t i = 0; i < n; ++i) {
        if (level[i] != lv)
          continue;
        best[i] += work[i];
        for (std::size_t dst : edges[i])
          best[dst] = std::max(best[dst], best[i]);
      }
    std::size_t critical = 0, widest = 0, levels = 0;
    for (std::size_t i = 0; i < n; ++i)
      critical = std::max(critical, best[i]);
    for (std::size_t lv = 0; lv < n; ++lv) {
      if (width[lv] == 0)
        continue;
      ++levels;
      widest = std::max(widest, width[lv]);
    }
    std::size_t edgeCount = 0;
    for (auto &outs : edges)
      edgeCount += outs.size();
    // Statement grouping sweep: how task size and wave count trade off.
    for (std::size_t group : {1, 2, 4, 8, 16, 32, 64}) {
      std::size_t levelCount = levels;
      std::vector<std::size_t> tasksPerLevel(levelCount, 0);
      std::vector<std::size_t> workPerLevel(levelCount, 0);
      std::vector<std::size_t> maxTaskPerLevel(levelCount, 0);
      std::size_t current = 0, currentWork = 0;
      std::size_t currentLevel = (level.empty() ? 0 : level[0]);
      for (std::size_t lv = 0; lv < levelCount; ++lv) {
        for (std::size_t i = 0; i < n; ++i) {
          if (level[i] != lv)
            continue;
          if (current == 0 || currentLevel != lv || current >= group) {
            if (current > 0) {
              ++tasksPerLevel[currentLevel];
              workPerLevel[currentLevel] += currentWork;
              maxTaskPerLevel[currentLevel] =
                  std::max(maxTaskPerLevel[currentLevel], currentWork);
            }
            current = 0;
            currentWork = 0;
            currentLevel = lv;
          }
          ++current;
          currentWork += work[i];
        }
      }
      if (current > 0) {
        ++tasksPerLevel[currentLevel];
        workPerLevel[currentLevel] += currentWork;
        maxTaskPerLevel[currentLevel] =
            std::max(maxTaskPerLevel[currentLevel], currentWork);
      }
      out << "[work-sweep] group=" << group << " tasks=";
      std::size_t totalTasks = 0;
      for (std::size_t v : tasksPerLevel)
        totalTasks += v;
      out << totalTasks;
      for (std::size_t k : {2, 4, 8, 16}) {
        double makespan = 0.0;
        for (std::size_t lv = 0; lv < levelCount; ++lv) {
          if (tasksPerLevel[lv] == 0)
            continue;
          makespan += std::max<double>(maxTaskPerLevel[lv],
                                       double(workPerLevel[lv]) / double(k));
        }
        out << " k" << k << "="
            << (makespan > 0 ? double(totalWork) / makespan : 1.0) << "x";
      }
      out << "\n";
    }

    out << "[work-graph] parts=" << n << " edges=" << edgeCount
        << " unresolved=" << unresolved << " cyclic=" << (visited != n)
        << " levels=" << levels << " widest=" << widest
        << " totalWork=" << totalWork << " critical=" << critical << "\n";
  }




  // Task-graph dataflow emission. Parts that touch instance pins or shared
  // capture state form an ordered spine; the remaining parts only exchange
  // frame planes and can run as soon as their producers finished.
  void emitParallelMachinery(llvm::raw_ostream &out, llvm::StringRef frame) {
    const std::size_t n = parts.size();
    if (n < 4)
      return;
    auto isSerial = [&](std::size_t index) {
      const PartInfo &info = partInfo[index];
      if (!info.pins.empty())
        return true;
      // A part that never dereferences the instance only touches frame planes
      // and root inputs, so it is local to its task.
      const std::string &text = info.text;
      return text.find("this->") != std::string::npos ||
             text.find("pyc_instance_") != std::string::npos ||
             text.find("pyc_capture") != std::string::npos ||
             text.find("pyc_stage") != std::string::npos ||
             text.find("pyc_check") != std::string::npos;
    };
    // A plane may be written more than one statement group; every extra write
    // is a hazard, so writers are chained and readers follow the last one.
    std::map<std::string, std::vector<std::size_t>> writers;
    for (std::size_t i = 0; i < n; ++i)
      for (const std::string &token : partInfo[i].writes)
        writers[token].push_back(i);
    for (auto &entry : writers) {
      auto &list = entry.second;
      std::sort(list.begin(), list.end());
      list.erase(std::unique(list.begin(), list.end()), list.end());
    }
    // A view group captures frame planes by reference and reads them when a
    // later group evaluates the view, so the capture is charged to consumers.
    auto isViewGroup = [&](std::size_t index) {
      const std::string &text = partInfo[index].text;
      return text.find("pyc_work_expression_view") != std::string::npos ||
             text.find("pyc_work_broadcast") != std::string::npos ||
             text.find("pyc_work_select") != std::string::npos ||
             text.find("pyc_work_bit") != std::string::npos;
    };
    std::map<std::string, std::vector<std::string>> viewDeps;
    for (std::size_t i = 0; i < n; ++i) {
      if (!isViewGroup(i))
        continue;
      for (const std::string &token : partInfo[i].writes)
        viewDeps[token] = partInfo[i].reads;
    }
    auto collect = [&](const std::string &token, std::set<std::string> &out) {
      std::vector<std::string> pending{token};
      std::set<std::string> seen{token};
      while (!pending.empty()) {
        const std::string current = pending.back();
        pending.pop_back();
        auto it = viewDeps.find(current);
        if (it == viewDeps.end())
          continue;
        for (const std::string &next : it->second)
          if (seen.insert(next).second) {
            out.insert(next);
            pending.push_back(next);
          }
      }
    };
    std::vector<std::set<std::size_t>> edges(n);
    std::size_t backwardReads = 0;
    for (std::size_t i = 0; i < n; ++i) {
      std::set<std::string> resolved;
      for (const std::string &token : partInfo[i].reads)
        resolved.insert(token);
      for (const std::string &token : partInfo[i].reads)
        collect(token, resolved);
      for (const std::string &dep : resolved) {
        auto it = writers.find(dep);
        if (it == writers.end())
          continue;
        const std::vector<std::size_t> &list = it->second;
        auto bound = std::lower_bound(list.begin(), list.end(), i);
        if (bound == list.begin()) {
          ++backwardReads;
          continue;
        }
        --bound;
        if (*bound != i)
          edges[*bound].insert(i);
      }
    }
    for (auto &entry : writers)
      for (std::size_t k = 1; k < entry.second.size(); ++k)
        edges[entry.second[k - 1]].insert(entry.second[k]);
    // Emission order already respects data dependencies, so plane edges only
    // go forward. Serial parts keep their relative order; plane-only parts are
    // ordered by plane def-use alone.
    std::size_t previousSerial = n;
    for (std::size_t i = 0; i < n; ++i) {
      if (!isSerial(i))
        continue;
      if (previousSerial != n)
        edges[previousSerial].insert(i);
      previousSerial = i;
    }

    std::vector<unsigned> offsets(n + 1, 0), succs;
    for (std::size_t i = 0; i < n; ++i) {
      offsets[i] = static_cast<unsigned>(succs.size());
      for (std::size_t dst : edges[i])
        if (dst != i)
          succs.push_back(static_cast<unsigned>(dst));
    }
    offsets[n] = static_cast<unsigned>(succs.size());
    std::size_t serialCount = 0;
    for (std::size_t i = 0; i < n; ++i)
      serialCount += isSerial(i) ? 1 : 0;
    llvm::errs() << "[work-parallel] parts=" << n << " serial=" << serialCount
                 << " edges=" << succs.size() << " backwardReads=" << backwardReads << "\n";

    out << "\n  static constexpr unsigned pyc_task_succ_offsets[" << (n + 1)
        << "] = {";
    for (std::size_t i = 0; i <= n; ++i)
      out << (i ? ", " : "") << offsets[i];
    out << "};\n  static constexpr unsigned pyc_task_succs["
        << (succs.empty() ? 1 : succs.size()) << "] = {";
    for (std::size_t i = 0; i < succs.size(); ++i)
      out << (i ? ", " : "") << succs[i];
    out << "};\n  void pyc_parallel_work(" << frame << " &pyc_values) {\n"
        << "    using pyc_owner = std::remove_reference_t<decltype(*this)>;\n"
        << "    using pyc_mem_fn = void (pyc_owner::*)(" << frame << " &);\n"
        << "    static constexpr pyc_mem_fn pyc_task_fns[" << n << "] = {";
    for (std::size_t i = 0; i < n; ++i)
      out << (i ? ", " : "") << "&pyc_owner::pyc_work_part_" << i;
    out << "};\n    using pyc_runner = pyc_task_runner<pyc_owner, " << frame
        << ">;\n    static pyc_runner pyc_pool(pyc_runner::workers_from_env());\n"
        << "    if (pyc_pool.workers() <= 1) {\n";
    for (std::size_t i = 0; i < n; ++i)
      out << "      pyc_work_part_" << i << "(pyc_values);\n";
    out << "      return;\n    }\n"
        << "    pyc_pool.run(this, pyc_task_fns, pyc_task_succ_offsets, "
           "pyc_task_succs, "
        << n << ", pyc_values);\n  }\n";
  }

  std::vector<std::string> parts, initializers;
  std::vector<Plane> planes;
  std::size_t maxStatementBytes = 0;
};





inline llvm::StringRef cppWorkParallelSupport() {
  return R"cpp(
#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// Persistent worker pool with dependency counters: a task becomes ready once
// every predecessor finished, so no per-level barrier is required.
template <class Owner, class Frame> class pyc_task_runner {
public:
  using MemFn = void (Owner::*)(Frame &);

  static std::size_t workers_from_env() {
    if (const char *value = std::getenv("PYC_WORKERS")) {
      const long parsed = std::strtol(value, nullptr, 10);
      if (parsed > 0)
        return static_cast<std::size_t>(parsed);
    }
    return 1;
  }

  explicit pyc_task_runner(std::size_t workers)
      : total_(workers < 1 ? 1 : workers), barrier_(total_) {
    for (std::size_t i = 1; i < total_; ++i)
      threads_.emplace_back([this] { worker(); });
  }

  ~pyc_task_runner() {
    stop_.store(true);
    barrier_.arrive_and_wait();
    for (auto &thread : threads_)
      thread.join();
  }

  std::size_t workers() const { return total_; }

  void run(Owner *owner, const MemFn *tasks, const unsigned *succOffsets,
           const unsigned *succs, unsigned count, Frame &frame) {
    if (total_ <= 1 || count < 2) {
      for (unsigned i = 0; i < count; ++i)
        (owner->*tasks[i])(frame);
      return;
    }
    owner_ = owner;
    tasks_ = tasks;
    succOffsets_ = succOffsets;
    succs_ = succs;
    count_ = count;
    frame_ = &frame;
    if (capacity_ < count) {
      remaining_ = std::make_unique<std::atomic<unsigned>[]>(count);
      capacity_ = count;
    }
    for (unsigned i = 0; i < count; ++i)
      remaining_[i].store(0, std::memory_order_relaxed);
    for (unsigned i = 0; i < count; ++i)
      for (unsigned e = succOffsets[i]; e < succOffsets[i + 1]; ++e)
        remaining_[succs[e]].fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard<std::mutex> guard(lock_);
      ready_.clear();
      for (unsigned i = 0; i < count; ++i)
        if (remaining_[i].load(std::memory_order_relaxed) == 0)
          ready_.push_back(i);
    }
    completed_.store(0, std::memory_order_relaxed);
    barrier_.arrive_and_wait();
    drain();
    barrier_.arrive_and_wait();
  }

private:
  void drain() {
    for (;;) {
      if (completed_.load(std::memory_order_acquire) >= count_)
        return;
      unsigned task;
      {
        std::lock_guard<std::mutex> guard(lock_);
        if (ready_.empty()) {
          task = static_cast<unsigned>(-1);
        } else {
          task = ready_.back();
          ready_.pop_back();
        }
      }
      if (task == static_cast<unsigned>(-1)) {
        std::this_thread::yield();
        continue;
      }
      (owner_->*tasks_[task])(*frame_);
      for (unsigned e = succOffsets_[task]; e < succOffsets_[task + 1]; ++e) {
        const unsigned next = succs_[e];
        if (remaining_[next].fetch_sub(1, std::memory_order_acq_rel) == 1) {
          std::lock_guard<std::mutex> guard(lock_);
          ready_.push_back(next);
        }
      }
      completed_.fetch_add(1, std::memory_order_acq_rel);
    }
  }

  void worker() {
    for (;;) {
      barrier_.arrive_and_wait();
      if (stop_.load(std::memory_order_relaxed))
        return;
      drain();
      barrier_.arrive_and_wait();
      if (stop_.load(std::memory_order_relaxed))
        return;
    }
  }

  std::size_t total_ = 1;
  std::barrier<> barrier_;
  std::vector<std::thread> threads_;
  std::atomic<bool> stop_{false};
  std::atomic<unsigned> completed_{0};
  std::unique_ptr<std::atomic<unsigned>[]> remaining_;
  std::size_t capacity_ = 0;
  std::vector<unsigned> ready_;
  std::mutex lock_;
  Owner *owner_ = nullptr;
  const MemFn *tasks_ = nullptr;
  const unsigned *succOffsets_ = nullptr;
  const unsigned *succs_ = nullptr;
  unsigned count_ = 0;
  Frame *frame_ = nullptr;
};
)cpp";
}




// PYC_XFER_PIPELINE merges the Work and Xfer batches so a module's Xfer may
// start as soon as its own module's Work finished.
inline bool cppXferPipelineEnabled() {
  const char *value = ::getenv("PYC_XFER_PIPELINE");
  return ::getenv("PYC_PARALLEL_DEPTH") != nullptr && value != nullptr &&
         std::strtoul(value, nullptr, 10) != 0;
}

inline llvm::StringRef cppWorkModulePoolSupport() {
  static const std::string pool = [] {
    std::string text = R"cpp(
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <thread>
#include <vector>

// Resident worker pool with a two-deep mailbox per worker: the dispatcher keeps
// the next task queued so a finished task is followed immediately by the next
// one, and the workers spin on their own mailbox instead of blocking. Threads
// live for the whole run; PYC_WORKERS sets how many there are. A thread already
// inside a batch runs a nested batch inline.

namespace probe {
struct Ev { unsigned i; int slot; double t0, t1; };
inline Ev ev[512];
inline unsigned n = 0;
inline double now() {
  return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline void record(unsigned i, int slot, double t0, double t1) {
  const unsigned k = n++;
  if (k < 512) ev[k] = {i, slot, t0, t1};
}
} // namespace probe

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
    if (workers_ <= 1 || items.size() <= 1 || busy_) {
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
    if (cppXferPipelineEnabled()) {
      text += R"cpp(
  // Dependency-gated batch: a task may run once the task named in its dep entry
  // finished, so a module's Xfer starts as soon as its own Work is done.
  void run(std::span<const gfsim::WorkItem> items, const unsigned *dep) {
    if (items.empty()) return;
    if (workers_ <= 1 || items.size() <= 1 || busy_ || items.size() > kMaxTasks) {
      for (const gfsim::WorkItem &it : items) it.work(it.instance);
      return;
    }
    const std::size_t size = items.size();
    const unsigned long gen = generation_.load(std::memory_order_relaxed) + 1;
    const std::uint64_t tag = tagOf(gen);
    batch_.store(items.data(), std::memory_order_relaxed);
    batchSize_.store(size, std::memory_order_relaxed);
    workCount_ = 0;
    while (workCount_ < size && dep[workCount_] == kNoDependency) ++workCount_;
    for (std::size_t i = 0; i < size; ++i) {
      done_[i].value.store(0, std::memory_order_relaxed);
      issued_[i] = 0;
    }
    for (std::size_t w = 0; w < workers_; ++w) {
      for (std::size_t k = 0; k < kDepth; ++k)
        slots_[w].s[k].claim.store(kEmpty, std::memory_order_relaxed);
      slots_[w].finished.store(0, std::memory_order_relaxed);
    }
    std::atomic_thread_fence(std::memory_order_release);
    generation_.store(gen, std::memory_order_release);
    busy_ = true;
    dispatchDependent(tag, size, dep);
    busy_ = false;
  }
)cpp";
    }
    text += R"cpp(
private:
  static constexpr std::size_t kMaxWorkers = 64;
  static constexpr std::size_t kDepth = 2;
  static constexpr std::uint64_t kEmpty = 0;
  static constexpr std::uint64_t kDone = 0x80000000ull << 32;
  static constexpr std::uint64_t kIndexMask = 0xffffffffull;
  static constexpr std::uint64_t tagOf(unsigned long gen) {
    return (static_cast<std::uint64_t>(gen) & 0x7fffffffull) << 32;
  }
  struct alignas(64) Slot {
    std::atomic<std::uint64_t> claim{kEmpty};
    std::atomic<std::size_t> index{0};
  };
  struct alignas(64) Mailbox {
    Slot s[kDepth];
    std::atomic<std::size_t> finished{0};
  };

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
)cpp";
    if (cppXferPipelineEnabled()) {
      text += R"cpp(
  void dispatchDependent(std::uint64_t tag, std::size_t size,
                         const unsigned *dep) {
    std::size_t nextWork = 0;
    std::size_t nextXfer = workCount_;
    std::size_t issued = 0;
    bool sent = false;
    for (;;) {
      if (!sent) {
        // One slot per worker before the second slot of any worker, as run() does.
        for (std::size_t k = 0; k < kDepth; ++k) {
          for (std::size_t n = 0; n < workers_ && issued < size; ++n) {
            const std::size_t w = (k & 1u) ? (workers_ - 1 - n) : n;
            Slot &s = slots_[w].s[k];
            if (s.claim.load(std::memory_order_relaxed) != kEmpty) continue;
            std::size_t index = size;
            if (nextWork < workCount_) {
              // Work without a dependency comes first so the critical path never
              // waits behind a ready Xfer.
              index = nextWork++;
            } else {
              // Then the first Xfer in cursor order whose dependency finished.
              for (std::size_t step = 0; step < size - workCount_; ++step) {
                const std::size_t candidate = nextXfer;
                nextXfer = nextXfer + 1 == size ? workCount_ : nextXfer + 1;
                if (issued_[candidate]) continue;
                const unsigned needed = dep[candidate];
                if (needed == kNoDependency ||
                    (needed < size &&
                     done_[needed].value.load(std::memory_order_acquire) != 0)) {
                  index = candidate;
                  break;
                }
              }
            }
            if (index == size) continue;
            issued_[index] = 1;
            s.index.store(index, std::memory_order_relaxed);
            s.claim.store(tag, std::memory_order_release);
            ++issued;
          }
        }
        if (issued >= size && !anySlotBusy()) {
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
)cpp";
    }
    text += R"cpp(
  void worker(std::size_t me) {
    unsigned long seen = 0;
    Mailbox &box = slots_[me];
    for (;;) {
      while (generation_.load(std::memory_order_acquire) == seen) {
        if (retire_.load(std::memory_order_relaxed)) return;
        __builtin_ia32_pause();
      }
      if (retire_.load(std::memory_order_relaxed)) return;
      seen = generation_.load(std::memory_order_acquire);
      const std::uint64_t tag = tagOf(seen);
      const gfsim::WorkItem *batch = batch_.load(std::memory_order_relaxed);
      std::size_t done = 0;
      bool stop = false;
      while (!stop) {
        bool acted = false;
        for (std::size_t k = 0; k < kDepth; ++k) {
          const std::uint64_t c = box.s[k].claim.load(std::memory_order_acquire);
          if (c == tag) {
            const std::size_t i = box.s[k].index.load(std::memory_order_relaxed);
            const double t0 = probe::now();
            batch[i].work(batch[i].instance);
)cpp";
    if (cppXferPipelineEnabled()) {
      text += R"cpp(            if (i < kMaxTasks) done_[i].value.store(1, std::memory_order_release);
)cpp";
    }
    text += R"cpp(            const double t1 = probe::now();
            probe::record(static_cast<unsigned>(i), static_cast<int>(me), t0, t1);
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
    if (cppXferPipelineEnabled()) {
      text += R"cpp(
  // Completion flags for the dependency-gated batch, one cache line per task so
  // workers finishing different tasks never share a line.
  struct alignas(64) DoneFlag {
    std::atomic<std::uint32_t> value{0};
  };
  static constexpr std::uint32_t kNoDependency = 0xffffffffu;
  static constexpr std::size_t kMaxTasks = 512;
  std::size_t workCount_ = 0;
  unsigned char issued_[kMaxTasks] = {};
  DoneFlag done_[kMaxTasks];
)cpp";
    }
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
