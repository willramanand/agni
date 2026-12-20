#include "sema/types/nominal_layout.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include "base/DepthLimits.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/record_layout.h"
#include "ir/type_storage.h"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "sema/passes/declaration_recovery.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
std::string AggregateMessage(size_t limit) {
  return "aggregate nesting exceeds the compiler's stack-derived limit of " +
         std::to_string(limit) + " levels";
}
}  // namespace

MeasuredLayout MeasureLayout(Program& program, WorkerLayouts* worker,
                             std::set<std::string>& active, const Type& type,
                             Source& source, Span span) {
  const size_t aggregate_limit = GetDepthLimits().m_Aggregate;
  const auto check = [&](const MeasuredLayout& measured) {
    if (HasThreadBail()) {
      return measured;
    }
    if (measured.first.size > storage_limit) {
      RecordThreadStop(source, "E0002", "aggregate layout exceeds 1 MiB", span);
      return measured;
    }
    if (measured.second > aggregate_limit) {
      RecordThreadStop(source, "E0002", AggregateMessage(aggregate_limit),
                       span);
      return measured;
    }
    return measured;
  };
  if (type.form == Type::Optional &&
      !type.null_niche()) {  // H4.2c: a niche `T*?` is a word
    auto [inner, depth] =
        MeasureLayout(program, worker, active, *type.element, source, span);
    if (HasThreadBail()) {
      return {};
    }
    StorageLayout out{1, 1};
    layout::AppendField(out, inner);
    return check({layout::FinishRecord(out), depth + 1});
  }
  if (type.bits() || type.form == Type::Owner || type.reference() ||
      type.pointer() || type.fn_pointer() || type.null_niche() ||
      type.form == Type::Parameter || type.simd()) {
    return {
        layout::LayoutWith(type, [](const Type&) { return StorageLayout{}; }),
        0};
  }
  if (type.form == Type::Array) {
    auto [inner, depth] =
        MeasureLayout(program, worker, active, *type.element, source, span);
    if (HasThreadBail()) {
      return {};
    }
    auto size =
        inner.size != 0 && type.length > layout::kSaturatedSize / inner.size
            ? layout::kSaturatedSize
            : inner.size * type.length;
    return check({{size, inner.align}, depth + 1});
  }
  if (type.form == Type::Named && (type.name == "void" || type.name.empty())) {
    // R9 step 4 / L7.3: void generic payloads and uninferred closure
    // placeholders hold nothing.
    return {StorageLayout{0, 1}, 0};
  }
  // A by-value use of a type that failed poisons the containing layout (D201).
  if (IsPoisonedNominal(program, type)) {
    RecordThreadPoisoned();
    return {};
  }
  if (active.contains(type.name)) {
    RecordThreadStop(source, "E0102",
                     "recursive by-value struct layout involving " + type.name,
                     span);
    return {};
  }
  if (auto found = program.nominal_layouts->find(type.name);
      found != program.nominal_layouts->end()) {
    return {found->second, program.nominal_depths->at(type.name)};
  }
  if (worker) {
    if (auto found = worker->layouts.find(type.name);
        found != worker->layouts.end()) {
      return {found->second, worker->depths.at(type.name)};
    }
  }
  if (active.size() >= aggregate_limit) {
    RecordThreadStop(source, "E0002", AggregateMessage(aggregate_limit), span);
    return {};
  }
  active.insert(type.name);
  size_t depth = 1;
  const auto record = [&](const std::vector<Field>& fields,
                          const Structure* owner) {
    StorageLayout out;
    std::vector<StorageLayout> own;
    own.reserve(fields.size());
    for (const auto& field : fields) {
      auto [inner, field_depth] = check(
          MeasureLayout(program, worker, active, field.type, source, span));
      if (HasThreadBail()) {
        return StorageLayout{};
      }
      // H3.1b2: a field `@layout::align(N)` raises the field's alignment, not
      // its size; H3.2a / H3.2b: a packed record caps it (clang pack rule per
      // target, L13).
      own.push_back(
          owner ? layout::FieldLayout(inner, *owner, field, *program.target)
                : layout::FieldAligned(
                      inner, layout::RecordAlignment(field.annotations)));
      layout::AppendField(out, own.back());
      depth = std::max(depth, field_depth + 1);
      check({out, depth});
      if (HasThreadBail()) {
        return StorageLayout{};
      }
    }
    // H3.3a: bitfields share units by the target's C rule
    // (src/ir/record_layout.cc).
    if (owner && layout::HasBitfields(*owner)) {
      return layout::CStructPlaces(*owner, own, *program.target).whole;
    }
    return layout::FinishRecord(out);
  };
  StorageLayout result;
  if (type.traits && type.traits->enumeration) {
    const auto& en = *program.enumerations->at(type.name);
    if (en.repr_type) {
      auto [inner, repr_depth] = check(
          MeasureLayout(program, worker, active, *en.repr_type, source, span));
      if (HasThreadBail()) {
        return {};
      }
      result = inner;
      depth = std::max(depth, repr_depth);
    } else {
      result = {4, 4};
      for (const auto& variant : en.variants) {
        layout::AppendField(result, record(variant.fields, nullptr));
        if (HasThreadBail()) {
          return {};
        }
        check({result, depth});
        if (HasThreadBail()) {
          return {};
        }
      }
      result = layout::FinishRecord(result);
    }
  } else {
    const auto& structure = *program.structures->at(type.name);
    StorageLayout natural;
    if (structure.c_union) {
      // H3.1b3: every member at offset 0 (src/ir/record_layout.cc UnionOf).
      std::vector<StorageLayout> members;
      members.reserve(structure.fields.size());
      for (const auto& field : structure.fields) {
        auto [inner, field_depth] = check(
            MeasureLayout(program, worker, active, field.type, source, span));
        if (HasThreadBail()) {
          return {};
        }
        members.push_back(layout::FieldAligned(
            inner, layout::RecordAlignment(field.annotations)));
        depth = std::max(depth, field_depth + 1);
      }
      natural = layout::UnionOf(members);
    } else {
      natural = record(structure.fields, &structure);
      if (HasThreadBail()) {
        return {};
      }
    }
    // H3.1b: `@layout::align(N)` raises the record (one engine rule,
    // src/ir/record_layout.cc).
    result = layout::Aligned(natural,
                             layout::RecordAlignment(structure.annotations));
  }
  check({result, depth});
  if (HasThreadBail()) {
    return {};
  }
  active.erase(type.name);
  if (worker) {
    worker->layouts[type.name] = result;
    worker->depths[type.name] = depth;
  } else {
    (*program.nominal_layouts)[type.name] = result;
    (*program.nominal_depths)[type.name] = depth;
  }
  return {result, depth};
}

}  // namespace Agni
