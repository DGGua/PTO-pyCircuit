// SPDX-License-Identifier: BSD-3-Clause

FailureOr<std::string> BehavioralEmitter::wholeStruct(
    Value value, const gfir::StructuredDefinition &definition,
    StringRef instancePrefix, SmallVectorImpl<unsigned> &named,
    SmallVectorImpl<unsigned> &reads) {
  auto leaves = definition.valueWires.find(value);
  if (leaves == definition.valueWires.end())
    return failure();
  const auto &first = definition.wires[leaves->second.front()];
  auto sameFifo = [&] {
    return llvm::all_of(leaves->second, [&](unsigned leaf) {
      return definition.wires[leaf].fifoQuery == first.fifoQuery;
    });
  };
  auto sameCall = [&] {
    return llvm::all_of(leaves->second, [&](unsigned leaf) {
      const auto &call = definition.wires[leaf].call;
      return call && call->receiver == first.call->receiver &&
             call->definition == first.call->definition;
    });
  };
  const bool data = first.fifoQuery &&
                    first.fifoQuery->second == gfir::StructuredFifoQuery::Data;
  if (data && sameFifo()) {
    const auto &fifo = definition.clocked->fifos[first.fifoQuery->first];
    auto name = instanceName(fifo.instance);
    if (failed(name))
      return failure();
    return pack(instancePrefix.str() + *name + ".data()");
  }
  if (first.call && sameCall()) {
    unsigned port = cast<OpResult>(value).getResultNumber();
    const auto &wide = wholeOutputs[first.call->definition];
    auto callee = program.definitions[first.call->definition].module;
    auto name = instanceName(first.call->receiver);
    if (failed(name) || !wide.contains(port) ||
        callee.getFunctionType().getResult(port) != value.getType())
      return failure();
    for (unsigned leaf : leaves->second)
      reads.append(definition.wires[leaf].dependencies);
    return pack(instancePrefix.str() + *name + "." +
                wholeOutputName(port) + "()");
  }
  auto create = value.getDefiningOp<ac::StructCreateOp>();
  if (!create)
    return failure();
  auto image = constantImage(create, definition);
  if (succeeded(image))
    return std::move(*image);
  SmallVector<std::string> fields;
  for (Value operand : create.getOperands()) {
    auto operandLeaves = definition.valueWires.find(operand);
    SmallVector<unsigned> operandNamed, operandReads;
    auto whole = wholeStruct(operand, definition, instancePrefix, operandNamed,
                             operandReads);
    if (succeeded(whole)) {
      named.append(operandNamed);
      reads.append(operandReads);
      fields.push_back(std::move(*whole));
      continue;
    }
    if (operandLeaves == definition.valueWires.end() ||
        operandLeaves->second.size() != 1)
      return failure();
    unsigned leaf = operandLeaves->second.front();
    if (isa<ac::TableType>(definition.wires[leaf].type))
      return failure();
    named.push_back(leaf);
    fields.push_back(wireName(leaf));
  }
  return concatenate(fields);
}

ArrayRef<unsigned> BehavioralEmitter::preparationDependencies(
    const gfir::StructuredDefinition &definition, unsigned node) {
  const auto &packed =
      callDependencies[&definition - program.definitions.data()];
  const unsigned firstCall = definition.firstClockedCallNode();
  if (serialBody || packed.empty() || node < firstCall)
    return definition.dependencies(node);
  return packed[node - firstCall];
}

FailureOr<std::string> BehavioralEmitter::constantImage(
    ac::StructCreateOp create, const gfir::StructuredDefinition &definition) {
  auto width = analysis.getPackedWidth(create.getType(), {}, create);
  auto leaves = definition.valueWires.find(create.getResult());
  if (failed(width) || *width > std::numeric_limits<unsigned>::max() ||
      leaves == definition.valueWires.end())
    return failure();
  Literal image{llvm::APInt(*width, 0), llvm::APInt(*width, 0),
                llvm::APInt(*width, 0)};
  for (unsigned leaf : leaves->second) {
    const auto &wire = definition.wires[leaf];
    Literal field{llvm::APInt(wire.width, 0), llvm::APInt(wire.width, 0),
                  llvm::APInt(wire.width, 0)};
    unsigned source = leaf;
    for (;;) {
      const auto &current = definition.wires[source];
      auto *op = current.endpoint.value.getDefiningOp();
      if (auto constant = dyn_cast<ac::BitsConstant4Op>(op)) {
        auto pattern = literal(constant.getPattern());
        field.value = pattern.value.zextOrTrunc(wire.width);
        field.known = pattern.known.zextOrTrunc(wire.width);
        field.z = pattern.z.zextOrTrunc(wire.width);
        break;
      }
      if (auto constant = dyn_cast<ac::BitsConstantOp>(op)) {
        auto number = integer(constant.getValue(), analysis, op);
        if (failed(number))
          return failure();
        field.value = number->zextOrTrunc(wire.width);
        field.known.setAllBits();
        break;
      }
      if (isa_and_nonnull<ac::StructCreateOp, ac::StructGetOp>(op) &&
          current.dependencies.size() == 1) {
        source = current.dependencies.front();
        continue;
      }
      return failure();
    }
    image.value.insertBits(field.value, wire.low);
    image.known.insertBits(field.known, wire.low);
    image.z.insertBits(field.z, wire.low);
  }
  std::string type = carrier(*width);
  if (image.known.isAllOnes() && image.z.isZero())
    return type + "::known(" + bitWords(image.value) + ")";
  return type + "::fromMasks(" + bitWords(image.value) + ", " +
         bitWords(image.known) + ", " + bitWords(image.z) + ")";
}

FailureOr<SmallVector<GroupField>> BehavioralEmitter::planGroupFields(
    const gfir::StructuredDefinition &definition,
    const PackedGroup &group) const {
  auto width = [&](Type type) -> FailureOr<unsigned> {
    auto bits = analysis.getPackedWidth(type, {}, definition.module);
    if (failed(bits) || *bits > std::numeric_limits<unsigned>::max())
      return failure();
    return unsigned(*bits);
  };
  if (!group.created) {
    auto bits = width(group.argument.getType());
    if (failed(bits))
      return failure();
    return SmallVector<GroupField>{{group.first, group.count, 0, *bits}};
  }
  auto record =
      analysis.lookupStruct(cast<ac::StructType>(group.argument.getType()));
  if (!record)
    return failure();
  SmallVector<GroupField> fields;
  for (auto [index, raw] : llvm::enumerate(record.getFields())) {
    auto field = cast<DictionaryAttr>(raw);
    GroupField input{0, 0, unsigned(index), 0};
    for (unsigned at = group.first; at < group.first + group.count; ++at) {
      const auto &leaf = definition.wires[definition.preparationInputs[at]];
      if (leaf.endpoint.path.front() != field.getAs<StringAttr>("name"))
        continue;
      if (!input.count)
        input.first = at;
      ++input.count;
    }
    if (!input.count)
      continue;
    Type type = field.getAs<TypeAttr>("type").getValue();
    if (isa<ac::StructType>(type)) {
      auto bits = width(type);
      if (failed(bits))
        return failure();
      input.width = *bits;
    }
    fields.push_back(input);
  }
  return fields;
}

FailureOr<BehavioralEmitter::GroupInput> BehavioralEmitter::groupInput(
    const gfir::StructuredDefinition &caller, Value actual,
    const gfir::StructuredDefinition &child, const PackedGroup &group,
    StringRef instancePrefix) {
  const auto &leaves = caller.valueWires.find(actual)->second;
  GroupInput input;
  for (unsigned at = group.first; at < group.first + group.count; ++at) {
    const auto &path = child.wires[child.preparationInputs[at]].endpoint.path;
    auto leaf = llvm::find_if(leaves, [&](unsigned wire) {
      return caller.wires[wire].endpoint.path == path;
    });
    if (leaf == leaves.end())
      return failure();
    input.leaves.push_back(*leaf);
  }
  auto create = actual.getDefiningOp<ac::StructCreateOp>();
  if (group.created && !create)
    return failure();
  for (const GroupField &field : group.fields) {
    unsigned at = field.first - group.first;
    if (!field.width) {
      input.named.push_back(input.leaves[at]);
      input.fields.push_back(
          {wireName(input.leaves[at]),
           child.wires[child.preparationInputs[field.first]].width, false});
      continue;
    }
    SmallVector<unsigned> named, reads;
    Value source = group.created ? create->getOperand(field.index) : actual;
    auto whole = wholeStruct(source, caller, instancePrefix, named, reads);
    if (failed(whole))
      return failure();
    input.named.append(named);
    input.reads.append(reads);
    input.fields.push_back({std::move(*whole), field.width, true});
  }
  return input;
}

void BehavioralEmitter::planPackedInputs() {
  packedGroups.resize(program.definitions.size());
  callDependencies.resize(program.definitions.size());
  for (auto [index, definition] : llvm::enumerate(program.definitions)) {
    if (!isClocked(definition) || wholeInput(definition))
      continue;
    const auto &inputs = definition.preparationInputs;
    SmallVector<PackedGroup> candidates;
    for (unsigned first = 0; first < inputs.size();) {
      Value value = definition.wires[inputs[first]].endpoint.value;
      auto argument = dyn_cast<BlockArgument>(value);
      unsigned last = first;
      auto plain = [&](unsigned at) {
        return definition.wires[inputs[at]].endpoint.value != value ||
               isa<ac::TableType>(definition.wires[inputs[at]].type);
      };
      const bool packable =
          argument && isa<ac::StructType>(argument.getType()) && !plain(first);
      if (packable)
        while (last < inputs.size() && !plain(last))
          ++last;
      if (packable && last - first >= 2)
        candidates.push_back({argument, first, last - first});
      first = std::max(last, first + 1);
    }
    if (candidates.empty())
      continue;
    enum class Shape { None, Whole, Created };
    struct SiteInput {
      Shape shape = Shape::None;
      GroupInput input;
    };
    const unsigned count = candidates.size();
    SmallVector<bool> same(count, true), first(count, true);
    SmallVector<bool> packed(count, false);
    SmallVector<Shape> shape(count, index == program.rootIndex
                                       ? Shape::Whole
                                       : Shape::None);
    SmallVector<SmallVector<GroupField>> created(count), wholeFields(count);
    auto packsField = [](const GroupField &field) { return field.width != 0; };
    for (auto [ordinal, group] : llvm::enumerate(candidates)) {
      group.created = true;
      auto fields = planGroupFields(definition, group);
      if (succeeded(fields) && llvm::any_of(*fields, packsField))
        created[ordinal] = std::move(*fields);
      group.created = false;
      fields = planGroupFields(definition, group);
      if (succeeded(fields))
        wholeFields[ordinal] = std::move(*fields);
    }
    SmallVector<SmallVector<SiteInput, 0>, 0> sites(program.definitions.size());
    for (auto [callerIndex, caller] : llvm::enumerate(program.definitions))
      for (auto [call, clocked] : llvm::enumerate(caller.clockedCalls)) {
        if (clocked.definition != index)
          continue;
        auto &site = sites[callerIndex];
        if (site.empty())
          site.resize(caller.clockedCalls.size() * count);
        auto operation = clocked.operation;
        for (auto [ordinal, group] : llvm::enumerate(candidates)) {
          auto &input = site[call * count + ordinal];
          auto actual = operation.getInputs()[group.argument.getArgNumber()];
          if (!created[ordinal].empty()) {
            group.created = true;
            group.fields = created[ordinal];
            auto transport = groupInput(caller, actual, definition, group, {});
            if (succeeded(transport)) {
              input.shape = Shape::Created;
              input.input = std::move(*transport);
            }
          }
          if (input.shape == Shape::None && !wholeFields[ordinal].empty()) {
            group.created = false;
            group.fields = wholeFields[ordinal];
            auto transport = groupInput(caller, actual, definition, group, {});
            if (succeeded(transport)) {
              input.shape = Shape::Whole;
              input.input = std::move(*transport);
            }
          }
          if (first[ordinal]) {
            shape[ordinal] = input.shape;
            first[ordinal] = false;
          }
          same[ordinal] &= input.shape == shape[ordinal];
        }
      }
    for (auto [ordinal, group] : llvm::enumerate(candidates)) {
      packed[ordinal] = same[ordinal] && shape[ordinal] != Shape::None;
      if (!packed[ordinal])
        continue;
      group.created = shape[ordinal] == Shape::Created;
      group.fields = group.created ? created[ordinal] : wholeFields[ordinal];
      packedGroups[index].push_back(std::move(group));
    }
    if (packedGroups[index].empty())
      continue;
    for (auto [callerIndex, caller] : llvm::enumerate(program.definitions)) {
      if (sites[callerIndex].empty())
        continue;
      auto &dependencies = callDependencies[callerIndex];
      if (dependencies.empty())
        for (const auto &clocked : caller.clockedCalls)
          dependencies.emplace_back(clocked.dependencies.begin(),
                                    clocked.dependencies.end());
      for (auto [call, clocked] : llvm::enumerate(caller.clockedCalls)) {
        if (clocked.definition != index)
          continue;
        auto &edges = dependencies[call];
        for (auto [ordinal, group] : llvm::enumerate(candidates)) {
          if (!packed[ordinal])
            continue;
          const auto &input = sites[callerIndex][call * count + ordinal].input;
          for (unsigned leaf : input.leaves)
            llvm::erase_if(edges,
                           [leaf](unsigned edge) { return edge == leaf; });
          edges.append(input.named);
          edges.append(input.reads);
        }
      }
    }
  }
}

LogicalResult BehavioralEmitter::declarePackedPreparation(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    unsigned index) {
  const auto &groups = packedGroups[index];
  out << "  ";
  preparationSignature(out, definition, tableWireTypes, nullptr, {}, groups,
                       "preparePacked");
  out << " {\n    prepare(";
  bool comma = !definition.explicitDomains;
  if (comma)
    out << "pyc_clock, pyc_reset";
  auto argument = [&](const std::string &value) {
    if (comma)
      out << ", ";
    out << value;
    comma = true;
  };
  for (auto [position, input] :
       llvm::enumerate(definition.preparationInputs)) {
    const PackedGroup *group = groupAt(groups, position);
    if (!group) {
      argument(wireName(input));
      continue;
    }
    if (position != group->first)
      continue;
    for (const GroupField &field : group->fields)
      for (unsigned at = field.first; at < field.first + field.count; ++at) {
        unsigned leaf = definition.preparationInputs[at];
        const auto &wire = definition.wires[leaf];
        if (!field.width) {
          argument(wireName(leaf));
          continue;
        }
        argument("pyc_behavior::slice<" + std::to_string(wire.width) + ">(" +
                 packedFieldName(*group, field) + ", " +
                 std::to_string(wire.low) + ")");
      }
  }
  for (auto [ordinal, input] : llvm::enumerate(definition.inputAvailability))
    argument(inputAvailabilityName(input, ordinal));
  if (hasIncomingWrites(definition))
    argument("pyc_incoming");
  if (hasObservations(definition)) {
    argument("pyc_sink");
    argument("pyc_observation_base");
  }
  out << ");\n  }\n";
  return success();
}

void BehavioralEmitter::hoistWholeInputs(raw_ostream &out, unsigned index,
                                             PreparationCall &call,
                                             StringRef indent) {
  for (auto [position, argument] : llvm::enumerate(call.arguments)) {
    if (!argument.whole)
      continue;
    auto local = "pyc_whole_" + std::to_string(index) + "_" +
                 std::to_string(position);
    out << indent << "const auto " << local << " = " << argument.value << ";\n";
    argument.value = local;
  }
}

bool BehavioralEmitter::wireBorrowed(
    unsigned index, const gfir::StructuredDefinition &definition,
    StringRef instancePrefix, bool groupSelects) const {
  const auto &wire = definition.wires[index];
  const bool committedTable =
      wire.state && isa<ac::TableType>(wire.type) &&
      isa<ac::TableType>(wire.endpoint.value.getType());
  return committedTable ||
         recordField(definition, wire, instancePrefix).has_value() ||
         (groupSelects && forwardedBits(definition, index).has_value()) ||
         (isa<ac::TableType>(wire.type) &&
          isa_and_nonnull<ac::StructCreateOp, ac::StructGetOp, ac::TableMapOp>(
              wire.endpoint.value.getDefiningOp()));
}

FailureOr<std::string> BehavioralEmitter::sharedLeaf(
    raw_ostream &out, StringRef indent, const gfir::StructuredWire &wire,
    std::string value) {
  const std::string read = slicedRead(wire, value).value_or(std::string());
  if (read.empty() || readUses.lookup(read) < 2)
    return value;
  auto found = sharedSources.find(read);
  if (found == sharedSources.end()) {
    found = sharedSources
                .try_emplace(read, "pyc_src_" + std::to_string(nextSource++))
                .first;
    out << indent << "const auto " << found->second << " = " << found->first()
        << ";\n";
  }
  constexpr StringRef pack = ">(pyc_behavior::pack(";
  auto open = value.find(pack);
  value.replace(open + pack.size(), read.size(), found->second);
  return value;
}

LogicalResult BehavioralEmitter::emitReplacedLeaves(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    ArrayRef<unsigned> calls, llvm::BitVector &emitted,
    StringRef instancePrefix, StringRef indent) {
  const unsigned wires = definition.wires.size();
  llvm::BitVector replaced(wires);
  SmallVector<unsigned> pending;
  for (unsigned node : calls)
    pending.append(definition.dependencies(node).begin(),
                   definition.dependencies(node).end());
  while (!pending.empty()) {
    unsigned at = pending.pop_back_val();
    if (at >= wires || replaced.test(at) || emitted.test(at) ||
        isa<BlockArgument>(definition.wires[at].endpoint.value))
      continue;
    replaced.set(at);
    pending.append(definition.wires[at].dependencies.begin(),
                   definition.wires[at].dependencies.end());
  }
  auto outer = sharedSources;
  for (unsigned at : definition.order) {
    if (at >= wires || !replaced.test(at))
      continue;
    const auto &wire = definition.wires[at];
    auto value = expression(wire, definition, instancePrefix);
    if (failed(value))
      return failure();
    value = sharedLeaf(out, indent, wire, std::move(*value));
    if (failed(value))
      return failure();
    out << indent << "const auto "
        << (wireBorrowed(at, definition, instancePrefix, false) ? "&" : "")
        << wireName(at) << " = " << *value << ";\n";
  }
  sharedSources = std::move(outer);
  for (unsigned at : replaced.set_bits())
    emitted.set(at);
  return success();
}

LogicalResult BehavioralEmitter::emitClockedCall(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    unsigned index, StringRef instancePrefix, StringRef indent, bool breakAfter,
    const PreparationCall &call) {
  auto member = instanceName(definition.clockedCalls[index].receiver);
  if (failed(member))
    return failure();
  out << indent << instancePrefix << *member << "."
      << (call.packed ? "preparePacked" : "prepare") << "(";
  auto value = [&](const PreparationArgument &arg) { out << arg.value; };
  llvm::interleaveComma(call.arguments, out, value);
  out << ");";
  if (breakAfter)
    out << " break;";
  out << "\n";
  return success();
}

FailureOr<PreparationCall> BehavioralEmitter::clockedArguments(
    const gfir::StructuredDefinition &definition, unsigned index,
    StringRef instancePrefix, bool packed) {
  const auto &call = definition.clockedCalls[index];
  const auto &child = program.definitions[call.definition];
  auto operation = call.operation;
  PreparationCall result;
  result.packed = packed && !packedGroups[call.definition].empty();
  auto &args = result.arguments;
  auto push = [&](std::string value, unsigned width = 0, bool whole = false) {
    args.push_back({std::move(value), width, whole});
  };
  if (call.domainInputs) {
    auto entry = program.root;
    auto policy = entry.getExecutionPolicyAttr();
    bool ifOne = policy && policy.getAs<StringAttr>("reset").getValue() == "if_one";
    push("pyc_behavior::Level::fromPacked(" +
         wireName(call.domainInputs->first) + ")");
    push("gfsim::interpretReset(pyc_behavior::Level::fromPacked(" +
         wireName(call.domainInputs->second) + "), gfsim::ResetSemantics::" +
         (ifOne ? "IfOne" : "Strict") + ")");
  } else {
    push("pyc_clock");
    push("pyc_reset");
  }
  if (const auto *whole = wholeInput(child)) {
    auto actual = operation.getInputs()[whole->argument.getArgNumber()];
    auto input = graphWire(actual, definition, operation);
    if (failed(input))
      return failure();
    push(std::move(*input));
  } else {
    const auto &groups = packedGroups[call.definition];
    for (auto [position, input] : llvm::enumerate(child.preparationInputs)) {
      const auto &endpoint = child.wires[input].endpoint;
      unsigned argument = cast<BlockArgument>(endpoint.value).getArgNumber();
      auto actual = operation.getInputs()[argument];
      const auto &leaves = definition.valueWires.find(actual)->second;
      auto leaf = llvm::find_if(leaves, [&](unsigned wire) {
        return definition.wires[wire].endpoint.path == endpoint.path;
      });
      if (leaf == leaves.end())
        return operation.emitOpError("clocked child preparation input is unresolved");
      const PackedGroup *group = packed ? groupAt(groups, position) : nullptr;
      if (!group) {
        push(wireName(*leaf), child.wires[input].width);
      } else if (position == group->first) {
        auto transport =
            groupInput(definition, actual, child, *group, instancePrefix);
        if (failed(transport))
          return operation.emitOpError("packed preparation input is not whole");
        for (auto &field : transport->fields)
          args.push_back(std::move(field));
      }
    }
  }
  for (const auto &input : child.inputAvailability) {
    auto actual = operation.getInputs()[input.port];
    const auto &leaves = definition.valueWires.find(actual)->second;
    auto leaf = llvm::find_if(leaves, [&](unsigned wire) {
      return definition.wires[wire].endpoint.path == input.path;
    });
    if (leaf == leaves.end()) return failure();
    const auto &sources = definition.wireAvailability.empty()
        ? gfir::StructuredAvailability{} : definition.wireAvailability[*leaf];
    auto available = availabilityExpression(definition, sources, instancePrefix);
    if (failed(available))
      return failure();
    push(definition.fourStateAvailability
             ? std::move(*available)
             : levelName.str() + "(" + *available + ")");
  }
  if (hasIncomingWrites(child)) {
    SmallVector<std::string> candidates;
    for (const auto &incoming : child.incomingStates) {
      if (!incoming.writable)
        continue;
      auto route = incoming.route;
      route.path.insert(route.path.begin(), call.receiver);
      auto slot = llvm::find_if(definition.childStates, [&](const auto &state) {
        return state.route == route && state.writer;
      });
      if (slot != definition.childStates.end()) {
        auto frame = frameName(*slot->writer);
        candidates.push_back(frame + ".pyc_running ? &" + frame + "." +
                             childCandidateName(slot - definition.childStates.begin()) + " : nullptr");
        continue;
      }
      auto parent = llvm::find_if(definition.incomingStates, [&](const auto &state) {
        return state.route == route && state.writable;
      });
      candidates.push_back(parent == definition.incomingStates.end() ? "nullptr" :
          "pyc_incoming." + incomingCandidateName(parent - definition.incomingStates.begin()));
    }
    push("{" + join(candidates, ", ") + "}");
  }
  return result;
}

void BehavioralEmitter::planPureWires() {
  // Prove that pulling publication work into the preparation graph never
  // pulls an effect or a fault earlier. Nodes without this proof still use
  // the ordinary getters at their original publication point.
  pureWires.reserve(program.definitions.size());
  for (const auto &module : program.definitions) {
    auto &wires = pureWires.emplace_back(module.wires.size());
    for (unsigned index : module.order) {
      if (index >= module.wires.size() ||
          (!module.wireAvailability.empty() && !module.wireAvailability[index].empty()))
        continue;
      const auto &wire = module.wires[index];
      if (!llvm::all_of(module.dependencies(index), [&](unsigned input) {
            return input < wires.size() && wires.test(input);
          }))
        continue;
      auto *op = wire.endpoint.value.getDefiningOp();
      bool total = isa<BlockArgument>(wire.endpoint.value) || wire.state ||
                   isTotalBitOperation(op) ||
                   isa_and_nonnull<ac::StructCreateOp, ac::StructGetOp, ac::TableGetOp>(op);
      if (wire.fifoQuery) {
        auto [fifo, query] = *wire.fifoQuery;
        total = query != gfir::StructuredFifoQuery::Ready ||
                !module.clocked->fifos[fifo].downstreamPop;
      }
      if (wire.call) {
        const auto &call = *wire.call;
        const auto &child = program.definitions[call.definition];
        const auto &result = child.outputs[call.output];
        // An ordinary getter may read committed state or FIFO views. A
        // prepared result has its own scheduling and publication contract.
        total = call.definition < pureWires.size() - 1 && !result.requiresPreparation &&
                !snapshotFields[call.definition].contains(call.output) &&
                pureWires[call.definition].test(result.wire);
      }
      if (total)
        wires.set(index);
    }
  }
}

// An unsampled Rule may have a prepare entry solely to publish its results.
// If its entire input cone reads only constants and committed storage, a
// successful low sample leaves both the inputs and published results intact.
void BehavioralEmitter::planStablePreparations() {
  auto root = program.root;
  if (program.namedClockDomains || root.getKind() != "module" || observedReplay)
    return;
  llvm::BitVector combinational(program.definitions.size());
  for (auto [index, module] : llvm::enumerate(program.definitions)) {
    if (module.explicitDomains || !privatePreparation.test(index) ||
        module.hasChecks() || !module.inputAvailability.empty())
      continue;
    if (module.clockedCalls.empty()) {
      if (!module.clocked || needsDomain(*module.clocked) ||
          !module.clocked->fifos.empty() || !module.clocked->memories.empty())
        continue;
      auto op = module.module;
      if (!op->walk([](Operation *nested) {
            return isTotalBitOperation(nested) ||
                   isa<gfir::ModuleOp, gfir::RuleOp, gfir::YieldOp, gfir::ResultOp,
                       ac::StructCreateOp, ac::StructGetOp>(nested)
                       ? WalkResult::advance() : WalkResult::interrupt();
          }).wasInterrupted())
        combinational.set(index);
      continue;
    }
    llvm::BitVector stable(module.wires.size());
    llvm::BitVector calls(module.order.size());
    for (unsigned node : module.order) {
      if (!llvm::all_of(module.dependencies(node), [&](unsigned input) {
            return input < stable.size() && stable.test(input);
          }))
        continue;
      if (node < module.wires.size()) {
        if (pureWires[index].test(node) &&
            !isa<BlockArgument>(module.wires[node].endpoint.value))
          stable.set(node);
      } else if (node >= module.firstClockedCallNode()) {
        const auto &call = module.clockedCalls[node - module.firstClockedCallNode()];
        if (combinational.test(call.definition))
          calls.set(node);
      }
    }
    if (calls.any())
      stablePreparations.try_emplace(module.module, std::move(calls));
  }
}

void BehavioralEmitter::planRootSampleOutputs(ArrayRef<unsigned> preparation) {
  const unsigned root = program.rootIndex;
  const auto &definition = program.definitions[root];
  // These paths have their own evaluation and publication schedules. In
  // particular, a native Table preparation can return before the graph.
  if (preparation.empty() || memoizedRules.test(root) ||
      nativeTables.contains(definition.module) || hasFifoReplay(definition))
    return;

  const auto prepared = wireClosure(definition, preparation);
  llvm::BitVector shared(definition.wires.size());
  for (unsigned index : definition.order) {
    if (index >= definition.wires.size() || !pureWires[root].test(index))
      continue;
    const auto &wire = definition.wires[index];
    auto *op = wire.endpoint.value.getDefiningOp();
    const bool work = wire.call || wire.fifoQuery ||
                      isa_and_nonnull<ac::BitsBinaryOp, ac::BitsUnaryOp, ac::BitsCompareOp,
                                      ac::BitsSelectOp, ac::BitsConcatOp, ac::TableGetOp>(op);
    if ((work && prepared.test(index)) ||
        llvm::any_of(wire.dependencies, [&](unsigned input) { return shared.test(input); }))
      shared.set(index);
  }

  const auto &wide = wholeOutputs[root];
  for (auto [index, output] : llvm::enumerate(definition.outputs)) {
    const auto &wire = definition.wires[output.wire];
    if (output.requiresPreparation || wide.contains(output.port.port) ||
        snapshotFields[root].contains(index) || isa<ac::TableType>(wire.type) ||
        !shared.test(output.wire))
      continue;
    // Keep the preparation signature and the ordinary whole-output paths.
    if (llvm::all_of(output.inputs, [&](unsigned input) { return prepared.test(input); }))
      rootSampleOutputs.set(index);
  }
}

LogicalResult BehavioralEmitter::emitTemporalWork(
    raw_ostream &out, unsigned module) {
  const auto &definition = program.definitions[module];
  const auto &wide = wholeOutputs[module];
  SmallVector<unsigned> needed;
  SmallVector<std::string> fifoPayloads;
  if (definition.hasChecks())
    out << "    pyc_checks_valid = false;\n"
        << "    pyc_failed_rule = " << noCheck << ";\n"
        << "    pyc_failed_check = " << noCheck << ";\n"
        << "    pyc_sampling_fault = gfsim::SampledClockFault::None;\n";
  for (auto [index, output] : llvm::enumerate(definition.outputs))
    if (output.requiresPreparation && !wide.contains(output.port.port) &&
        !snapshotFields[module].contains(index))
      needed.push_back(output.wire);
  if (definition.clocked) {
    const auto &plan = *definition.clocked;
    if (needsDomain(plan)) {
      out << "    const auto pyc_sample = pyc_domain.evaluate(pyc_clock, pyc_reset);\n";
      if (definition.hasChecks())
        out << "    pyc_sampling_fault = pyc_sample.fault;\n";
      if (llvm::any_of(plan.rules, [](const gfir::StructuredRule &rule) {
            return rule.sampled || rule.resultUses.empty() || rule.afterSnapshot;
          }))
        out << "    const bool pyc_active = " << activeSample << ";\n";
    }
    if (auto found = nativeTables.find(definition.module); found != nativeTables.end())
      out << found->second.preparation;
    for (unsigned index = 0; index < plan.rules.size(); ++index)
      needed.push_back(definition.wires.size() + index);
    auto needInputs = [&](gfir::CallOp call) {
      if (call)
        for (Value input : call.getInputs())
          needed.append(definition.valueWires.find(input)->second);
    };
    auto unconditional = [&](gfir::CallOp call) {
      if (!call || definition.wireAvailability.empty())
        return true;
      for (Value input : call.getInputs())
        for (unsigned leaf : definition.valueWires.find(input)->second)
          if (!definition.wireAvailability[leaf].empty())
            return false;
      return true;
    };
    // Remove only this payload use from the roots of the wire closure.
    // Other field uses, control pins and the actual preparation stay live.
    fifoPayloads.resize(plan.fifos.size());
    for (auto [index, fifo] : llvm::enumerate(plan.fifos)) {
      needInputs(fifo.rawOutput);
      auto raw = fifo.rawInput;
      if (!raw)
        continue;
      Value payload = raw.getInputs()[1];
      if (!observedReplay && !hasFifoReplay(definition) &&
          payload.getType() == fifo.element && payload.getDefiningOp<gfir::CallOp>() &&
          unconditional(raw) && unconditional(fifo.rawOutput)) {
        auto source = preparedStructSource(definition, payload, /*requireSnapshot=*/true);
        if (failed(source))
          return failure();
        fifoPayloads[index] = std::move(*source);
      }
      if (fifoPayloads[index].empty())
        needInputs(raw);
      else
        needed.append(definition.valueWires.find(raw.getInputs()[0])->second);
    }
    for (const auto &memory : plan.memories)
      needInputs(memory.raw);
  }
  for (unsigned index = 0; index < definition.clockedCalls.size(); ++index)
    needed.push_back(definition.firstClockedCallNode() + index);
  if (module == program.rootIndex) {
    planRootSampleOutputs(needed);
    for (unsigned index : rootSampleOutputs.set_bits())
      needed.push_back(definition.outputs[index].wire);
  }
  // When every demand is an edge-only Rule, even constructing its frame
  // and evaluating captures can wait. Keep clock history in the transaction.
  if (definition.clocked && !definition.hasChecks() && !definition.explicitDomains &&
      definition.clockedCalls.empty() && definition.childStates.empty() &&
      definition.incomingStates.empty() && definition.outputAvailability.empty() &&
      definition.fieldOutputs.empty() && !nativeTables.contains(definition.module) &&
      !memoizedRules.test(module) && !knownRecord(definition)) {
    const auto &plan = *definition.clocked;
    if (!plan.rules.empty() && needed.size() == plan.rules.size() &&
        plan.fifos.empty() && plan.memories.empty() &&
        llvm::all_of(plan.rules, [&](const auto &rule) {
          return hasInactiveRuleGate(plan, rule) && !rule.afterSnapshot &&
                 llvm::all_of(rule.dependencies, [&](unsigned input) {
                   return input < definition.wires.size() && pureWires[module].test(input);
                 });
        }))
      out << "    if (!pyc_sample.rising) {\n"
          << "      pyc_domain.prepare(pyc_sample);\n"
          << "      return;\n"
          << "    }\n";
  }
  // Split Rules may reuse their entire preparation graph on a cache hit.
  // Charge its evaluation only while the owned memo has no key.
  if (memoizedRules.test(module) && definition.clocked->rules.front().afterSnapshot)
    preparationWork[module].memoMiss =
        estimateMemoPreview(definition, definition.clocked->rules.front().dependencies);
  auto emitted = memoizedRules.test(module)
                     ? emitMemoizedRule(out, definition)
                     : emitWires(out, definition, needed, {}, false, nullptr, true, module);
  if (failed(emitted))
    return failure();
  if (definition.clocked && failed(emitPreparation(out, definition, "pyc_clock", fifoPayloads)))
    return failure();
  for (auto [index, output] : llvm::enumerate(definition.outputs))
    if (preparesOutput(module, index) && !wide.contains(output.port.port) &&
        !snapshotFields[module].contains(index))
      out << "    " << preparedName(index) << " = " << wireName(output.wire) << ";\n";
  auto operation = definition.module;
  for (unsigned port = 0, count = operation.getFunctionType().getNumResults();
       port < count; ++port) {
    auto whole = wide.find(port);
    if (whole != wide.end() && whole->second.snapshot)
      out << "    " << wholeSnapshotName(port) << " = " << whole->second.source << ";\n";
  }
  if (knownRecord(definition))
    out << "    }\n";
  auto assignAvailability = [&](StringRef member,
      ArrayRef<gfir::StructuredAvailabilitySource> sources) -> LogicalResult {
    auto available = availabilityExpression(definition, sources);
    if (failed(available))
      return failure();
    out << "    " << member << " = " << *available << ";\n";
    return success();
  };
  for (const auto &output : definition.outputAvailability)
    if (failed(assignAvailability(availabilityName(output.port), output.sources)))
      return failure();
  for (auto [index, field] : llvm::enumerate(definition.fieldOutputs))
    if (!field.sources.empty() &&
        failed(assignAvailability(fieldAvailabilityName(index), field.sources)))
      return failure();
  if (stablePreparations.contains(definition.module))
    out << "    pyc_pending_low = pyc_clock.isFullyKnown() && !pyc_clock.value().toBool();\n";
  if (definition.hasChecks())
    out << "    pyc_checks_valid = true;\n";
  return success();
}

LogicalResult BehavioralEmitter::emitPreparation(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    StringRef clock, ArrayRef<std::string> fifoPayloads) {
  const auto &plan = *definition.clocked;
  const bool hasState = !plan.variables.empty();
  // All Rules have finished issuing requests. Only prepare borrowed inputs
  // here; no owner is committed until SimSystem has accepted the sample.
  for (auto [index, fifo] : llvm::enumerate(plan.fifos)) {
    auto name = instanceName(fifo.instance);
    auto type = typedWire(fifo.element, fifo.instance);
    auto outReady = recipient(definition, fifo);
    if (failed(name) || failed(type) || failed(outReady))
      return failure();
    std::string enabled = levelName.str() + "(false)";
    std::string data = *type + "{}";
    if (auto raw = fifo.rawInput) {
      auto valid = graphWire(raw.getInputs()[0], definition, raw);
      if (failed(valid))
        return failure();
      enabled = *valid;
      data = fifoPayloads[index];
      if (data.empty()) {
        auto payload = graphWire(raw.getInputs()[1], definition, raw);
        if (failed(payload))
          return failure();
        data = std::move(*payload);
      }
    } else if (!fifo.producers.empty()) {
      enabled = wireName(definition.wires.size() + fifo.producers.front());
      data = frameName(fifo.producers.front()) + "." + payloadName(index);
      if (hasOrderedFifoBranches(plan.rules[fifo.producers.front()])) {
        auto frame = frameName(fifo.producers.front());
        enabled = levelName.str() + "(" + frame + ".pyc_running && " + frame +
                  ".pyc_push_reached[" + std::to_string(index) + "])";
      }
    }
    out << "    " << *name << ".prepare(" << clock << ", pyc_reset, "
        << enabled << ", " << data << ", " << *outReady << ");\n";
  }
  for (const auto &memory : plan.memories)
    if (failed(prepareMemory(out, definition, memory, clock)))
      return failure();
  if (!hasState) {
    if (needsDomain(plan))
      out << "    if (pyc_sample.fault == gfsim::SampledClockFault::None) "
             "pyc_domain.prepare(pyc_sample);\n";
    return success();
  }

  // FIFO preparation precedes state validation, including when a resource
  // and the sampled domain would both reject the same inputs.
  out << "    pyc_domain.prepare(pyc_sample);\n"
      << "    if (pyc_sample.rising) {\n"
      << "      if (pyc_sample.resetActive) {\n"
      << "        pyc_reset_state<true>();\n"
      << "      } else {\n";
  llvm::DenseMap<unsigned, unsigned> writers;
  for (auto [index, rule] : llvm::enumerate(plan.rules))
    for (unsigned state : rule.writes)
      writers.try_emplace(state, index);
  for (unsigned index = 0; index < plan.variables.size(); ++index) {
    auto state = stateName(index);
    if (auto writer = writers.find(index); writer != writers.end()) {
      std::string enabled = wireName(definition.wires.size() + writer->second);
      if (plan.rules[writer->second].sampled)
        enabled = "pyc_behavior::Level::fromPacked(gfsim::bit_and(" + enabled +
                  ".packed(), " + levelName.str() + "(" + frameName(writer->second) + ".pyc_running).packed()))";
      if (plan.conditionalWrites.contains(index))
        enabled = "pyc_behavior::Level::fromPacked(gfsim::bit_and(" + enabled +
                  ".packed(), " + frameName(writer->second) + '.' + intentName(index) + ".packed()))";
      out << "        " << state << ".prepare(" << enabled
          << ", " << frameName(writer->second) << '.' << stateName(index) << ");\n";
    } else {
      auto incoming = llvm::find_if(definition.incomingStates, [&](const auto &state) {
        return state.writable && state.route.path.empty() && state.route.state == index;
      });
      if (incoming != definition.incomingStates.end()) {
        out << "        if (const auto *candidate = pyc_incoming."
            << incomingCandidateName(incoming - definition.incomingStates.begin()) << ")\n"
            << "          " << state << ".prepare(" << levelName << "(true), *candidate);\n"
               "        else\n  ";
      }
      out << "        " << state << ".hold();\n";
    }
  }
  out << "      }\n    }\n";
  return success();
}

LogicalResult BehavioralEmitter::prepareMemory(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    const gfir::StructuredMemory &memory, StringRef clock) {
  auto name = instanceName(memory.instance);
  if (failed(name))
    return failure();
  if (memory.transactional) {
    const auto &plan = *definition.clocked;
    unsigned memoryIndex = &memory - plan.memories.data();
    auto calls = memoryPortCalls(plan, memoryIndex);
    if (failed(calls))
      return failure();
    auto zero = [&](unsigned width) {
      return "gfsim::wire<gfsim::Bits<" + std::to_string(width) + ">>::known(gfsim::Bits<" + std::to_string(width) + ">{0})";
    };
    auto enabled = [&](gfir::CallOp call, unsigned port) {
      if (!call)
        return std::string("false");
      auto frame = frameName(plan.transactionMemoryCalls.lookup(call).rule);
      return "(" + frame + ".pyc_running && " + frame + "." + memoryPinName(memoryIndex, port, 3) + ")";
    };
    auto pin = [&](gfir::CallOp call, unsigned port, unsigned argument, unsigned width) {
      if (!call)
        return zero(width);
      auto frame = frameName(plan.transactionMemoryCalls.lookup(call).rule);
      return "(" + enabled(call, port) + " ? " + frame + "." +
             memoryPinName(memoryIndex, port, argument) + " : " + zero(width) + ")";
    };
    SmallVector<std::string> reads, addresses;
    for (unsigned port = 0; port < memory.readPorts(); ++port) {
      reads.push_back(levelName.str() + "(" + enabled(calls->requests[port], port) + ")");
      addresses.push_back(pin(calls->requests[port], port, 0, memory.addressWidth));
    }
    auto width = analysis.getPackedWidth(memory.element, {}, memory.instance);
    if (failed(width))
      return failure();
    if (memory.asynchronous()) {
      std::string address = zero(memory.addressWidth);
      if (calls->reader) {
        auto frame = frameName(plan.transactionMemoryCalls.lookup(calls->reader).rule);
        address = "(" + frame + "." + memoryPinName(memoryIndex, 0, 3) + " ? " +
                  frame + "." + memoryPinName(memoryIndex, 0, 0) + " : " + address + ")";
      }
      out << "    " << *name << ".prepare(" << clock << ", pyc_reset, " << address
          << ", " << levelName << '(' << enabled(calls->writer, 2) << "), "
          << pin(calls->writer, 2, 0, memory.addressWidth) << ", "
          << pin(calls->writer, 2, 1, *width) << ", " << pin(calls->writer, 2, 2, memory.maskWidth)
          << ");\n";
      return success();
    }
    out << "    " << *name << ".prepare(" << clock << ", pyc_reset, {" << join(reads, ", ")
        << "}, {" << join(addresses, ", ") << "}, " << levelName << '(' << enabled(calls->writer, 2)
        << "), " << pin(calls->writer, 2, 0, memory.addressWidth) << ", "
        << pin(calls->writer, 2, 1, *width) << ", " << pin(calls->writer, 2, 2, memory.maskWidth)
        << ");\n";
    return success();
  }
  auto raw = memory.raw;
  SmallVector<std::string> inputs;
  for (Value value : raw.getInputs()) {
    auto input = graphWire(value, definition, raw);
    if (failed(input))
      return failure();
    inputs.push_back(std::move(*input));
  }
  out << "    " << *name << ".prepare(" << clock << ", pyc_reset, ";
  if (memory.asynchronous()) {
    out << inputs.front() << ", ";
  } else {
    SmallVector<std::string> enabled, addresses;
    for (unsigned port = 0; port < memory.readPorts(); ++port) {
      enabled.push_back(inputs[2 * port]);
      addresses.push_back(inputs[2 * port + 1]);
    }
    out << '{' << join(enabled, ", ") << "}, {" << join(addresses, ", ") << "}, ";
  }
  out << join(ArrayRef<std::string>(inputs).drop_front(memory.writeOffset()), ", ")
      << ");\n";
  return success();
}

LogicalResult BehavioralEmitter::emitLifecycle(
    raw_ostream &source, const gfir::StructuredDefinition &definition,
    StringRef name, bool memoized, raw_ostream *header) {
  for (StringRef action : {"reset", "discard", "commit"}) {
    const bool inlineCommit = header && action == "commit";
    auto &out = inlineCommit ? *header : source;
    if (inlineCommit)
      out << "inline ";
    out << "void " << name << "::" << action << "() noexcept {\n";
    if (stablePreparations.contains(definition.module))
      out << "  pyc_reuse_prepared = " << (action == "commit" ? "pyc_pending_low" : "false")
          << ";\n  pyc_pending_low = false;\n";
    if (memoized && action != "commit")
      out << "  pyc_memo_key.reset();\n";
    if (definition.hasChecks())
      out << "  pyc_checks_valid = false;\n";
    for (const auto &call : definition.clockedCalls) {
      auto member = instanceName(call.receiver);
      if (failed(member))
        return failure();
      out << "  " << *member << '.' << action << "();\n";
    }
    if (definition.clocked) {
      const auto &plan = *definition.clocked;
      for (const auto &fifo : plan.fifos) {
        auto member = instanceName(fifo.instance);
        if (failed(member))
          return failure();
        out << "  " << *member << '.' << action << "();\n";
      }
      for (const auto &memory : plan.memories) {
        auto member = instanceName(memory.instance);
        if (failed(member))
          return failure();
        out << "  " << *member << '.' << action << "();\n";
      }
      if (needsDomain(plan)) {
        if (action == "commit") {
          out << "  if (pyc_domain.commit()) {\n";
          if (memoized)
            out << "    pyc_memo_key.reset();\n";
          for (unsigned index = 0; index < plan.variables.size(); ++index) {
            out << "    " << stateName(index) << ".commit(";
            if (index == 0 && knownRecord(definition))
              out << "pyc_memo_known ? &pyc_memo_known->edit : nullptr";
            out << ");\n";
          }
          out << "  }\n";
        } else {
          out << "  pyc_domain." << action << "();\n";
          if (action == "reset" && !plan.variables.empty())
            out << "  pyc_reset_state();\n";
          if (action == "discard" && knownRecord(definition))
            out << "  " << stateName(0) << ".discard();\n";
        }
      }
    }
    out << "}\n";
  }
  return success();
}
