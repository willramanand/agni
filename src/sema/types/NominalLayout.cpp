#include "sema/types/NominalLayout.hpp"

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
#include "sema/passes/DeclarationRecovery.hpp"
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
    if (measured.first.m_Size > k_StorageLimit) {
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
  if (type.m_Form == Type::Form::Optional &&
      !type.NullNiche()) {  // H4.2c: a niche `T*?` is a word
    auto [inner, depth] =
        MeasureLayout(program, worker, active, *type.m_Element, source, span);
    if (HasThreadBail()) {
      return {};
    }
    StorageLayout out{1, 1};
    layout::AppendField(out, inner);
    return check({layout::FinishRecord(out), depth + 1});
  }
  if (type.Bits() || type.m_Form == Type::Form::Owner || type.Reference() ||
      type.Pointer() || type.FnPointer() || type.NullNiche() ||
      type.m_Form == Type::Form::Parameter || type.Simd()) {
    return {
        layout::LayoutWith(type, [](const Type&) { return StorageLayout{}; }),
        0};
  }
  if (type.m_Form == Type::Form::Array) {
    auto [inner, depth] =
        MeasureLayout(program, worker, active, *type.m_Element, source, span);
    if (HasThreadBail()) {
      return {};
    }
    auto size =
        inner.m_Size != 0 && type.m_Length > layout::kSaturatedSize / inner.m_Size
            ? layout::kSaturatedSize
            : inner.m_Size * type.m_Length;
    return check({{size, inner.m_Align}, depth + 1});
  }
  if (type.m_Form == Type::Form::Named && (type.m_Name == "void" || type.m_Name.Empty())) {
    // R9 step 4 / L7.3: void generic payloads and uninferred closure
    // placeholders hold nothing.
    return {StorageLayout{0, 1}, 0};
  }
  // A by-value use of a type that failed poisons the containing layout (D201).
  if (IsPoisonedNominal(program, type)) {
    RecordThreadPoisoned();
    return {};
  }
  if (active.contains(type.m_Name)) {
    RecordThreadStop(source, "E0102",
                     "recursive by-value struct layout involving " + type.m_Name,
                     span);
    return {};
  }
  if (auto found = program.m_NominalLayouts->find(type.m_Name);
      found != program.m_NominalLayouts->end()) {
    return {found->second, program.m_NominalDepths->at(type.m_Name)};
  }
  if (worker) {
    if (auto found = worker->layouts.find(type.m_Name);
        found != worker->layouts.end()) {
      return {found->second, worker->depths.at(type.m_Name)};
    }
  }
  if (active.size() >= aggregate_limit) {
    RecordThreadStop(source, "E0002", AggregateMessage(aggregate_limit), span);
    return {};
  }
  active.insert(type.m_Name);
  size_t depth = 1;
  const auto record = [&](const std::vector<Field>& fields,
                          const Structure* owner) {
    StorageLayout out;
    std::vector<StorageLayout> own;
    own.reserve(fields.size());
    for (const auto& field : fields) {
      auto [inner, field_depth] = check(
          MeasureLayout(program, worker, active, field.m_Type, source, span));
      if (HasThreadBail()) {
        return StorageLayout{};
      }
      // H3.1b2: a field `@layout::align(N)` raises the field's alignment, not
      // its size; H3.2a / H3.2b: a packed record caps it (clang pack rule per
      // target, L13).
      own.push_back(
          owner ? layout::FieldLayout(inner, *owner, field, *program.m_Target)
                : layout::FieldAligned(
                      inner, layout::RecordAlignment(field.m_Annotations)));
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
      return layout::CStructPlaces(*owner, own, *program.m_Target).whole;
    }
    return layout::FinishRecord(out);
  };
  StorageLayout result;
  if (type.m_Traits && type.m_Traits->m_Enumeration) {
    const auto& en = *program.m_Enumerations->at(type.m_Name);
    if (en.m_ReprType) {
      auto [inner, repr_depth] = check(
          MeasureLayout(program, worker, active, *en.m_ReprType, source, span));
      if (HasThreadBail()) {
        return {};
      }
      result = inner;
      depth = std::max(depth, repr_depth);
    } else {
      result = {4, 4};
      for (const auto& variant : en.m_Variants) {
        layout::AppendField(result, record(variant.m_Fields, nullptr));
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
    const auto& structure = *program.m_Structures->at(type.m_Name);
    StorageLayout natural;
    if (structure.m_CUnion) {
      // H3.1b3: every member at offset 0 (src/ir/record_layout.cc UnionOf).
      std::vector<StorageLayout> members;
      members.reserve(structure.m_Fields.size());
      for (const auto& field : structure.m_Fields) {
        auto [inner, field_depth] = check(
            MeasureLayout(program, worker, active, field.m_Type, source, span));
        if (HasThreadBail()) {
          return {};
        }
        members.push_back(layout::FieldAligned(
            inner, layout::RecordAlignment(field.m_Annotations)));
        depth = std::max(depth, field_depth + 1);
      }
      natural = layout::UnionOf(members);
    } else {
      natural = record(structure.m_Fields, &structure);
      if (HasThreadBail()) {
        return {};
      }
    }
    // H3.1b: `@layout::align(N)` raises the record (one engine rule,
    // src/ir/record_layout.cc).
    result = layout::Aligned(natural,
                             layout::RecordAlignment(structure.m_Annotations));
  }
  check({result, depth});
  if (HasThreadBail()) {
    return {};
  }
  active.erase(type.m_Name);
  if (worker) {
    worker->layouts[type.m_Name] = result;
    worker->depths[type.m_Name] = depth;
  } else {
    (*program.m_NominalLayouts)[type.m_Name] = result;
    (*program.m_NominalDepths)[type.m_Name] = depth;
  }
  return {result, depth};
}

}  // namespace Agni
