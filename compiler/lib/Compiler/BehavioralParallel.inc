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
  const unsigned calls = definition.clockedCalls.size();
  if (calls < 2)
    return;
  const unsigned firstCall = definition.firstClockedCallNode();
  const unsigned nodes = definition.order.size();

  // Position of every emitted node in this body's walk order. Preparations
  // batched together run at the walk position of the run's first member, so
  // all constraints below are phrased over these positions.
  llvm::DenseMap<unsigned, unsigned> position;
  for (auto [at, node] : llvm::enumerate(order))
    if (needed.test(node))
      position.try_emplace(node, at);

  // Direct dependencies, extended by the availability sources a prepare
  // expression reads. Unemitted nodes cannot constrain the emitted order.
  llvm::SmallVector<SmallVector<unsigned>> dependencies(nodes);
  for (unsigned node : order) {
    if (!needed.test(node))
      continue;
    auto &edges = dependencies[node];
    auto inputs = preparationDependencies(definition, node);
    edges.append(inputs.begin(), inputs.end());
    if (node < firstCall)
      continue;
    const auto &call = definition.clockedCalls[node - firstCall];
    const auto &child = program.definitions[call.definition];
    auto operation = call.operation;
    for (const auto &input : child.inputAvailability) {
      if (definition.wireAvailability.empty())
        continue;
      Value actual = operation.getInputs()[input.port];
      auto leaves = definition.valueWires.find(actual);
      if (leaves == definition.valueWires.end())
        continue;
      auto leaf = llvm::find_if(leaves->second, [&](unsigned wire) {
        return definition.wires[wire].endpoint.path == input.path;
      });
      if (leaf == leaves->second.end())
        continue;
      for (const auto &source : definition.wireAvailability[*leaf]) {
        using Kind = gfir::StructuredAvailabilitySource::Kind;
        switch (source.kind) {
        case Kind::Input:
        case Kind::FieldInput:
          break;
        case Kind::Rule:
          edges.push_back(definition.wires.size() + source.index);
          break;
        case Kind::ChildOutput:
        case Kind::ChildField:
          edges.push_back(firstCall + source.index);
          break;
        case Kind::PureOutput:
          edges.push_back(source.index);
          break;
        case Kind::Select:
          edges.push_back(definition.availabilitySelects[source.index].wire);
          break;
        }
      }
    }
  }

  // Which clocked calls each node transitively reads, and the walk position
  // of the first reader of each call. Dependencies precede their users in the
  // walk, so one forward pass settles both.
  const unsigned unread = ~0u;
  llvm::SmallVector<llvm::BitVector> reads(nodes, llvm::BitVector(calls));
  SmallVector<unsigned> firstReader(calls, unread);
  SmallVector<unsigned> latestDependency(nodes, unread);
  for (unsigned node : order) {
    if (!needed.test(node))
      continue;
    auto &mine = reads[node];
    if (node >= firstCall)
      mine.set(node - firstCall);
    for (unsigned dep : dependencies[node]) {
      if (!needed.test(dep))
        continue;
      unsigned reach = std::max(position[dep],
                                latestDependency[dep] == unread
                                    ? 0u
                                    : latestDependency[dep]);
      mine |= reads[dep];
      latestDependency[node] =
          latestDependency[node] == unread
              ? reach
              : std::max(latestDependency[node], reach);
    }
    const unsigned self = node >= firstCall ? node - firstCall : unread;
    for (unsigned call : mine.set_bits())
      if (call != self && firstReader[call] == unread)
        firstReader[call] = position[node];
  }

  SmallVector<unsigned> run;
  unsigned front = unread;
  unsigned readerCut = unread;
  llvm::BitVector members(calls);
  auto flush = [&] {
    if (run.size() >= 2) {
      AdaptiveBatch batch;
      batch.calls.append(run.begin(), run.end());
      batch.id = nextAdaptiveBatch++;
      batches.push_back(std::move(batch));
    }
    run.clear();
    members.reset();
    front = unread;
    readerCut = unread;
  };
  for (unsigned node : order) {
    if (!needed.test(node) || node < firstCall)
      continue;
    const unsigned at = position[node];
    // No batch member may sit in this call's transitive dependencies, no
    // batch member may be read before this call joins the run, and every
    // dependency of this call must already be emitted when the run opens.
    if (members.anyCommon(reads[node]) ||
        (front != unread &&
         (readerCut <= at ||
          (latestDependency[node] != unread &&
           latestDependency[node] >= position[front]))))
      flush();
    run.push_back(node);
    members.set(node - firstCall);
    if (front == unread)
      front = node;
    if (firstReader[node - firstCall] != unread)
      readerCut = std::min(readerCut, firstReader[node - firstCall]);
  }
  flush();
}

LogicalResult BehavioralEmitter::emitAdaptiveBatch(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    const AdaptiveBatch &batch, StringRef instancePrefix,
    const llvm::BitVector &declared) {
  emittedAdaptiveBatch = true;
  emittedBatch = true;
  emittedParallel = true;
  // The serial arm keeps the per-field calls, each right after the leaves
  // it reads. Whole inputs are read into locals only on the parallel arm,
  // on this thread before the batch, so a task captures nothing but those
  // locals.
  out << "    if (pyc_bpar::serial()) {\n";
  auto testLoad =
      "      pyc_bpar::testLoad(" + std::to_string(batch.id) + "); ";
  llvm::BitVector emitted(definition.wires.size());
  for (unsigned node : batch.calls) {
    unsigned index = node - definition.firstClockedCallNode();
    auto call = clockedArguments(definition, index, instancePrefix, false);
    if (failed(call) ||
        failed(emitReplacedLeaves(out, definition, {node}, declared,
                                  instancePrefix, "      ", &emitted)) ||
        failed(emitClockedCall(out, definition, index, instancePrefix,
                               testLoad, false, *call)))
      return failure();
  }
  out << "    } else {\n";
  llvm::DenseMap<unsigned, PreparationCall> arguments;
  for (unsigned node : batch.calls) {
    unsigned index = node - definition.firstClockedCallNode();
    auto call = clockedArguments(definition, index, instancePrefix, true);
    if (failed(call))
      return failure();
    hoistWholeInputs(out, index, *call, "      ");
    arguments.try_emplace(index, std::move(*call));
  }
  out << "      pyc_bpar::run(" << batch.id << ", " << batch.calls.size()
      << ", [&](unsigned pyc_i) {\n"
      << "      switch (pyc_i) {\n";
  for (auto [ordinal, node] : llvm::enumerate(batch.calls)) {
    const std::string indent =
        "      case " + std::to_string(ordinal) + ": ";
    unsigned index = node - definition.firstClockedCallNode();
    if (failed(emitClockedCall(out, definition, index, instancePrefix,
                               indent, true, arguments.at(index))))
      return failure();
  }
  out << "      default: break;\n      }\n    });\n    }\n";
  return success();
}
