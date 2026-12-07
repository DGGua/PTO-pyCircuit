#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/ScopeExit.h"
#include <cstdlib>
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include <functional>

using namespace mlir;
namespace acir::ac {

FailureOr<SmallVector<Operation *>>
HardwareAnalysis::getIndependentWorkSubtrees(ModuleOp definition) const {
  SmallVector<Operation *> result;
  auto debugLog = [](const std::string &line) {
    std::error_code ec;
    llvm::raw_fd_ostream os("/tmp/pyc_split.log", ec, llvm::sys::fs::OF_Append);
    if (!ec)
      os << line << "\n";
  };
  HardwareBindings parent;
  parent.owner = definition;
  // Preparing pins must only read current state. Async memory Work also
  // diagnoses/stages effects, so keep such subtrees in the existing schedule.
  llvm::DenseSet<Operation *> active;
  // Storage owned by one subtree can be delegated: no other occurrence can
  // observe or mutate it, so its Work may run in that subtree's task.
  std::function<bool(Operation *, Operation *)> storageStaysLocal =
      [&](Operation *op, Operation *root) {
        for (Value result : op->getResults())
          for (Operation *user : result.getUsers()) {
            Operation *owner =
                user->getParentOfType<ModuleOp>().getOperation();
            if (!owner)
              return false;
            bool inside = false;
            for (Operation *cur = owner; cur && !inside; cur = cur->getParentOp())
              if (cur == root)
                inside = true;
            if (!inside)
              return false;
          }
        return true;
      };
  std::function<bool(ModuleOp, Operation *)> hasWorkDependentRead =
      [&](ModuleOp module, Operation *root) {
    if (!active.insert(module).second)
      return true;
    llvm::scope_exit cleanup([&] { active.erase(module); });
    for (Operation &op : module.getBody().front()) {
      if (::getenv("PYC_SPLIT_VERBOSE")) {
        auto *callee = isa<InstanceOp, CollectionOp>(op)
                           ? (isa<InstanceOp>(op)
                                  ? resolveCallee(cast<InstanceOp>(op))
                                  : resolveCallee(cast<CollectionOp>(op)))
                           : nullptr;
        llvm::errs() << "[walk] " << module.getSymName() << " op="
                     << op.getName().getStringRef() << " kind="
                     << (callee ? getPrimitiveKind(callee) : StringRef("<n/a>"))
                     << " isModule=" << (callee && isa<ModuleOp>(callee))
                     << "\n";
      }
      if (isa<SourceObserveOp>(op))
        return true;
      if (isa<SourceExpectOp>(op))
        return !::getenv("PYC_SPLIT_RELAX") || ::getenv("PYC_SPLIT_STRICT");
      if (!isa<InstanceOp, CollectionOp>(op))
        continue;
      auto *callee = isa<InstanceOp>(op)
                         ? resolveCallee(cast<InstanceOp>(op))
                         : resolveCallee(cast<CollectionOp>(op));
      if (callee && getPrimitiveKind(callee) == "byte_mem" &&
          ::getenv("PYC_SPLIT_EXCLUSIVE_MEM") && storageStaysLocal(&op, root))
        continue;
      if (!callee || getPrimitiveKind(callee) == "byte_mem") {
        if (::getenv("PYC_SPLIT_DEBUG")) {
          std::string line = "[split-reason] ";
          line += module.getSymName().str();
          line += " op=";
          line += op.getName().getStringRef().str();
          line += " kind=";
          line += (callee ? getPrimitiveKind(callee) : StringRef("<none>")).str();
          debugLog(line);
        }
        return true;
      }
      if (auto child = dyn_cast<ModuleOp>(callee))
        if (hasWorkDependentRead(child, root))
          return true;
    }
    return false;
  };
  for (Operation &op : definition.getBody().front()) {
    if (!isa<InstanceOp, CollectionOp>(op))
      continue;
    auto bindings = isa<InstanceOp>(op)
                        ? bindInstance(cast<InstanceOp>(op), parent)
                        : bindInstance(cast<CollectionOp>(op), parent);
    if (failed(bindings))
      return failure();
    auto child = dyn_cast<ModuleOp>(bindings->owner);
    if (!child)
      continue;
    if (hasWorkDependentRead(child, child)) {
      if (::getenv("PYC_SPLIT_DEBUG"))
        debugLog("[split-skip] " + child.getSymName().str() +
                 " observe/byte_mem subtree");
      continue;
    }
    auto facts = analyzeModule(child, *bindings);
    if (failed(facts))
      return failure();
    llvm::DenseSet<Value> visited;
    std::function<bool(Value)> prepared = [&](Value value) {
      if (!visited.insert(value).second)
        return true;
      if (auto argument = dyn_cast<BlockArgument>(value)) {
        if (argument.getOwner() == &definition.getBody().front())
          return true;
        if (auto rule = dyn_cast<RuleOp>(argument.getOwner()->getParentOp()))
          return prepared(rule.getCaptures()[argument.getArgNumber()]);
        return false;
      }
      Operation *producer = value.getDefiningOp();
      // A committed register output is stable before Work starts, so a child
      // reading it can be started without waiting for a sibling's Work.
      if (::getenv("PYC_PARALLEL_DEPTH") && !::getenv("PYC_SPLIT_STRICT") &&
          (isa_and_nonnull<InstanceOp, CollectionOp>(producer))) {
        if (auto instance = dyn_cast_or_null<InstanceOp>(producer))
          if (auto *leaf = resolveCallee(instance);
              leaf && getPrimitiveKind(leaf).starts_with("dff"))
            return true;
      }
      // Table views and their pure projections only read committed state.
      if (::getenv("PYC_SPLIT_RELAX") && !::getenv("PYC_SPLIT_STRICT") && producer &&
          isa<CollectionOp, TableGetOp, TableMapOp, TableSplatOp>(producer) &&
          llvm::all_of(producer->getOperands(), prepared))
        return true;
      // Pure wiring over committed state can be evaluated while preparing
      // pins, so a child consuming it still starts from a stable value.
      if (::getenv("PYC_SPLIT_EXCLUSIVE_MEM") && producer &&
          !isa<InstanceOp, CollectionOp, RuleOp, ModuleOp>(producer) &&
          isMemoryEffectFree(producer) &&
          llvm::all_of(producer->getOperands(), prepared))
        return true;
      if (isa_and_nonnull<InstanceOp, CollectionOp>(producer)) {
        if (producer != &op)
          return false;
        unsigned port = cast<OpResult>(value).getResultNumber();
        // Self feedback is independent only at an input-independent output
        // (a temporal cut). Preserve field-sensitive analysis conservatively:
        // every field of the referenced port must be independent.
        return llvm::none_of(facts->dependencies, [&](const auto &dependency) {
          return dependency.output.port == port && !dependency.inputs.empty();
        });
      }
      if (auto rule = dyn_cast_or_null<RuleOp>(producer))
        return prepared(
            cast<YieldOp>(rule.getBody().front().back())
                .getValues()[cast<OpResult>(value).getResultNumber()]);
      if (!producer || !isMemoryEffectFree(producer))
        return false;
      if (auto require = dyn_cast<ValueRequireOp>(producer))
        return prepared(require.getAvailability()) && prepared(require.getPath());
      return llvm::all_of(producer->getOperands(), prepared);
    };
    if (llvm::all_of(op.getOperands(), prepared)) {
      if (::getenv("PYC_SPLIT_DEBUG"))
        debugLog("[split-take] " + child.getSymName().str());
      result.push_back(&op);
    } else if (::getenv("PYC_SPLIT_DEBUG")) {
      std::string line = "[split-skip] " + child.getSymName().str() + " operand: ";
      for (Value operand : op.getOperands()) {
        Operation *producer = operand.getDefiningOp();
        line += (producer ? producer->getName().getStringRef() : StringRef("blockarg")).str();
        line += " ";
      }
      debugLog(line);
    }
  }
  return result;
}

} // namespace acir::ac
