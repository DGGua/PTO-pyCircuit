// SPDX-License-Identifier: BSD-3-Clause

void BehavioralEmitter::planParallelLevels() {
  parallelLevels.clear();
  if (parallelDepth == 0 || program.definitions.empty())
    return;
  const unsigned count = program.definitions.size();
  parallelLevels.try_emplace(program.rootIndex, 0u);
  SmallVector<unsigned> worklist{program.rootIndex};
  // A level grows only where one occurrence branches into several children.
  // This matches the resident module pool so a depth means the same thing.
  unsigned budget = count * 8 + 8;
  while (!worklist.empty() && budget-- != 0) {
    const unsigned module = worklist.pop_back_val();
    const unsigned level = parallelLevels.lookup(module);
    const auto &definition = program.definitions[module];
    llvm::SmallDenseSet<unsigned> children;
    for (const auto &call : definition.clockedCalls)
      if (call.definition < count)
        children.insert(call.definition);
    const unsigned nextLevel = level + (children.size() > 1 ? 1u : 0u);
    for (unsigned child : children) {
      auto found = parallelLevels.find(child);
      if (found == parallelLevels.end()) {
        parallelLevels.try_emplace(child, nextLevel);
        worklist.push_back(child);
      } else if (nextLevel < found->second) {
        found->second = nextLevel;
        worklist.push_back(child);
      }
    }
  }
}

void BehavioralEmitter::planAdaptiveBatches(unsigned module,
                                            const llvm::BitVector &needed,
                                            ArrayRef<unsigned> order) {
  auto &batches = adaptiveBatches[module];
  batches.clear();
  const auto &definition = program.definitions[module];
  SmallVector<unsigned> run;
  auto flush = [&] {
    if (run.size() >= 2) {
      AdaptiveBatch batch;
      batch.calls.append(run.begin(), run.end());
      batch.id = nextAdaptiveBatch++;
      batches.push_back(std::move(batch));
    }
    run.clear();
  };
  for (unsigned node : order) {
    if (!needed.test(node))
      continue;
    if (node >= definition.firstClockedCallNode())
      run.push_back(node);
    else
      flush();
  }
  flush();
}

LogicalResult BehavioralEmitter::emitAdaptiveBatch(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    const AdaptiveBatch &batch, StringRef instancePrefix) {
  emittedAdaptiveBatch = true;
  out << "    if (pyc_bpar::serial()) {\n";
  for (unsigned node : batch.calls)
    if (failed(emitClockedCall(out, definition,
                               node - definition.firstClockedCallNode(),
                               instancePrefix,
                               "      pyc_bpar::testLoad(" +
                                   std::to_string(batch.id) + "); ",
                               false)))
      return failure();
  out << "    } else {\n"
      << "      pyc_bpar::run(" << batch.id << ", " << batch.calls.size()
      << ", [&](unsigned pyc_i) {\n"
      << "      switch (pyc_i) {\n";
  for (auto [ordinal, node] : llvm::enumerate(batch.calls)) {
    const std::string indent =
        "      case " + std::to_string(ordinal) + ": ";
    if (failed(emitClockedCall(out, definition,
                               node - definition.firstClockedCallNode(),
                               instancePrefix, indent, true)))
      return failure();
  }
  out << "      default: break;\n      }\n    });\n";
  out << "    }\n";
  return success();
}
