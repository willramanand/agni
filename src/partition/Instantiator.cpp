#include "partition/Instantiator.hpp"

#ifdef _MSVC_STL_VERSION
#include <yvals.h>
#endif

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "partition/ExpandingGenerics.hpp"
#include "partition/Partition.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni {

// HX1.4 (L924 / L878): `Instantiator::Clone` copies Expr / Stmt fields by hand
// and `create` copies the generic's Function fields, so a new field silently
// drops from every instance (fresh_loan did: L1437). The sizes pin the field
// lists on the Windows x64 Debug MSVC STL build (the dev / gate host; other
// layouts skip the pin): a size change fails here, so the new field gets copied
// (or knowingly skipped) and the size updated.
#if defined(_MSVC_STL_VERSION) && defined(_WIN64) && _ITERATOR_DEBUG_LEVEL == 2
// Phase 9: hybrid 8-byte TypeName, 4-byte CompactString/InternedString,
// link_name/Stmt::name
// -> 4-byte InternedString, and E/S -> 8-byte AstPtr (Expr 672 -> 624, Stmt 368
// -> 312, Function 1512 -> 1496).
static_assert(sizeof(Expr) == 624,
              "Expr changed: copy the new field in Instantiator::Clone");
static_assert(sizeof(Stmt) == 312,
              "Stmt changed: copy the new field in Instantiator::Clone");
// H7.4 slice 2: inherited_target_features is checker-only (skipped). R9 s5:
// async_function / async_op / async_poll are set per instance by async_instance
// (async_body on its poll). P2 b4 slice 2: lazy_body / body_portable are
// skipped (a generic body is never lazy). D1106: package_only is checker-only
// visibility (skipped, like public_symbol). UA.1: user_annotations (+32 bytes)
// copied in create(). test_serial / test_tags (+32 bytes) are only on
// non-generic `test` declarations (skipped). GE.2: receiver_view_* +
// exported/inferred_receiver_view copied in create() (+128 bytes). LC2:
// builtin_slot belongs to the declaration. create() rejects bodiless builtins,
// so instances keep the unbound sentinel. reflect_slot is also
// declaration-only.
static_assert(sizeof(Function) == 1504,
              "Function changed: copy the new field in Instantiator::Create if "
              "the borrow "
              "check or lowering reads it on instances");
#endif
Program& Instantiator::MutableProgram() const {
  if (!writable_program_) {
    std::fputs(
        "internal error: MutableProgram called during parallel replay\n",
        stderr);
    std::abort();
  }
  return *writable_program_;
}

Instantiator::Instantiator(Program& program, Partition& result,
                           InstanceCounters counters, Mode mode)
    : program_(program),
      writable_program_(mode == Mode::kParallelReplay ? nullptr : &program),
      result_(result),
      counters_(counters),
      expanding_(mode == Mode::kInstantiate
                     ? ExpandingGenerics(program)
                     : std::unordered_set<const Function*>{}),
      memo_replay_(mode != Mode::kInstantiate) {
  if (memo_replay_) {
    return;
  }
  for (size_t u = 0; u < program.m_Units.size(); ++u) {
    const auto register_fn = [&](const Function& f) {
      unit_of_.emplace(&f, u);
      unit_of_link_.emplace(f.m_LinkName, u);
      if (f.m_AsyncPoll) {
        // R9 step 4: an async fn's poll belongs to the fn's unit.
        has_generic_frames_ = has_generic_frames_ || !f.m_Generics.empty();
        unit_of_.emplace(f.m_AsyncPoll, u);
        unit_of_link_.emplace(f.m_AsyncPoll->m_LinkName, u);
      }
    };
    for (const auto& f : program.m_Units[u]->m_Module.m_Functions) {
      register_fn(f);
    }
    for (const auto& fp : program.m_Units[u]->m_Module.m_SynthesizedMethods) {
      register_fn(*fp);
    }
  }
}

void Instantiator::SetHasGenericFrames(bool v) { has_generic_frames_ = v; }

bool Instantiator::GetHasGenericFrames() const { return has_generic_frames_; }

size_t Instantiator::Instantiate(
    const std::shared_ptr<const InstanceCall>& call, Span span,
    size_t span_unit) {
  const size_t index = Create({call, span, span_unit, 1});
  while (!pending_.empty() && !Bailed()) {
    auto [parent, request] = std::move(pending_.back());
    pending_.pop_back();
    const size_t callee = Create(request);
    if (Bailed()) {
      break;
    }
    callees_[parent].push_back(callee);
  }
  return index;
}

size_t Instantiator::UnitDeclaring(const Function* f) const {
  return unit_of_.at(f);
}

std::optional<size_t> Instantiator::MaybeUnitOf(const Function* f) const {
  if (const auto it = unit_of_.find(f); it != unit_of_.end()) {
    return it->second;
  }
  return std::nullopt;
}

std::optional<size_t> Instantiator::MaybeUnitOfLink(
    std::string_view link) const {
  if (const auto it = unit_of_link_.find(link); it != unit_of_link_.end()) {
    return it->second;
  }
  return std::nullopt;
}

}  // namespace Agni
