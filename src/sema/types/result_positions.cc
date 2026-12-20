#include "sema/types/result_positions.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>

#include "model/program.h"
#include "model/type.h"
#include "model/type_facts.h"
#include "model/type_name.h"
#include "sema/body/worker_context.h"
#include "sema/types/facts.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux {

namespace {
size_t SaturatingAdd(size_t a, size_t b) {
  return b > SIZE_MAX - a ? SIZE_MAX : a + b;
}
// Result positions reached through struct fields and enum payloads, with
// multiplicity: `struct L1 { a: L0; b: L0; }` doubles them per level while
// source grows linearly, the same amplification as a doubling alias (whose own
// positions ResultPositions counts). Memoized per distinct type. Counting stops
// at references (they carry no obligation) and owners: the borrow engine keeps
// the positions behind an owner as one per-type summary, expanded only where a
// place projects into it (R4a.7, D105), which also keeps recursive nominal
// types finite.
size_t NominalResultPositions(Program& program, const Type& type) {
  if (type.reference() || type.form == Type::Owner || type.pointer()) {
    return 0;
  }
  TypeFacts ephemeral;
  auto& facts = LookupTypeFacts(program, type, ephemeral);
  if (facts.nominal_results) {
    return *facts.nominal_results;
  }
  size_t count = 0;
  auto add_field = [&](const Type& field) {
    count = SaturatingAdd(
        count, SaturatingAdd(ResultPositions(program, field),
                             NominalResultPositions(program, field)));
  };
  if (type.form != Type::Named) {
    if (type.element) {
      count =
          SaturatingAdd(count, NominalResultPositions(program, *type.element));
    }
    if (type.error) {
      count =
          SaturatingAdd(count, NominalResultPositions(program, *type.error));
    }
  } else if (type.traits && type.traits->results) {
    if (type.traits->enumeration) {
      if (auto found = program.enumerations->find(type.name);
          found != program.enumerations->end()) {
        for (const auto& variant : found->second->variants) {
          for (const auto& field : variant.fields) {
            add_field(field.type);
          }
        }
      }
    } else if (auto found = program.structures->find(type.name);
               found != program.structures->end()) {
      for (const auto& field : found->second->fields) {
        add_field(field.type);
      }
    }
  }
  facts.nominal_results =
      count;  // unordered_map references survive the inserts above
  return count;
}

}  // namespace

// Structural result positions of a type with multiplicity (nominal types are
// spelled in source, so they are not alias amplification), memoized per
// distinct type: O(distinct nodes).
size_t ResultPositions(Program& program, const Type& type) {
  if (type.form == Type::Named || type.form == Type::Parameter) {
    return 0;
  }
  if (auto* ctx = active_body_ctx) {
    const uint64_t key = type.name.memo_key();
    if (program.result_position_memo) {
      if (auto found = program.result_position_memo->find(key);
          found != program.result_position_memo->end()) {
        return found->second.second;
      }
    }
    if (auto found = ctx->local_result_position_memo.find(key);
        found != ctx->local_result_position_memo.end()) {
      return found->second.second;
    }
    size_t count = type.form == Type::Result ? 1 : 0;
    auto add = [&](size_t more) {
      count = more > SIZE_MAX - count ? SIZE_MAX : count + more;
    };
    if (type.element) {
      add(ResultPositions(program, *type.element));
    }
    if (type.error) {
      add(ResultPositions(program, *type.error));
    }
    ctx->local_result_position_memo.emplace(key, std::pair{type.name, count});
    return count;
  }
  if (!program.result_position_memo) {
    program.result_position_memo = std::make_unique<
        std::unordered_map<uint64_t, std::pair<TypeName, size_t>>>();
  }
  auto& memo = *program.result_position_memo;
  if (auto found = memo.find(type.name.memo_key()); found != memo.end()) {
    return found->second.second;
  }
  size_t count = type.form == Type::Result ? 1 : 0;
  auto add = [&](size_t more) {
    count = more > SIZE_MAX - count ? SIZE_MAX : count + more;
  };
  if (type.element) {
    add(ResultPositions(program, *type.element));
  }
  if (type.error) {
    add(ResultPositions(program, *type.error));
  }
  memo.emplace(type.name.memo_key(), std::pair{type.name, count});
  return count;
}
// Spends `amount` positions of the result budget; units[0]'s share is kept
// apart so a root recheck can give it back (D243).
void SpendResultPositions(Program& program, const Source& source,
                          size_t amount) {
  const auto add = [](size_t a, size_t b) {
    return a > SIZE_MAX - b ? SIZE_MAX : a + b;
  };
  if (auto* ctx = active_body_ctx) {
    ctx->delta_alias_result_positions =
        add(ctx->delta_alias_result_positions, amount);
    const bool is_root =
        !program.units.empty() &&
        (program.units[0]->source == &source ||
         (ctx->unit == program.units[0].get() && ctx->task_source == &source));
    if (is_root) {
      ctx->delta_root_result_positions =
          add(ctx->delta_root_result_positions, amount);
    }
    if (ctx->checking_unit && ctx->checking_unit->shipped_std) {
      ctx->delta_std_result_positions =
          add(ctx->delta_std_result_positions, amount);
    }
    return;
  }
  program.alias_result_positions = add(program.alias_result_positions, amount);
  if (!program.units.empty() && program.units[0]->source == &source) {
    program.root_result_positions = add(program.root_result_positions, amount);
  }
  if (program.checking_unit && program.checking_unit->shipped_std) {
    program.std_result_positions = add(program.std_result_positions, amount);
  } else if (amount && program.checking_unit && !program.navigating) {
    auto& positions = program.checking_unit->package_result_positions;
    positions = add(positions, amount);
  }
}
// Each use of a type spends its nominal result positions from the same budget
// alias uses spend theirs from (one per source byte, at least 2^22): result
// tracking enumerates every position of every value.
void ChargeNominalResults(Program& program, Source& source, const Type& type,
                          Span span) {
  if (!active_body_ctx && !program.type_facts) {
    program.type_facts =
        std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
  }
  SpendResultPositions(program, source, NominalResultPositions(program, type));
  if (ActiveAliasResultPositions(program) > program.alias_result_budget) {
    source.fail("E0002",
                "type uses reach more nested result positions (through "
                "aliases, struct fields "
                "and enum payloads) than one per source byte (at least 4 Mi); "
                "results are "
                "tracked per position",
                span);
  }
}
// Values whose type is never spelled where they appear (inferred lets, call
// results, moves, match and if-let bindings) are tracked per result position
// too, so each one spends all of its positions, structural and nominal, from
// the same budget: `let a1 = a0;` copies every position of a0 in a few source
// bytes.
void ChargeValueResults(Program& program, Source& source, const Type& type,
                        Span span) {
  if (!program.traits_final || !type.contains_result()) {
    return;
  }
  if (!active_body_ctx && !program.type_facts) {
    program.type_facts =
        std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
  }
  SpendResultPositions(program, source,
                       SaturatingAdd(ResultPositions(program, type),
                                     NominalResultPositions(program, type)));
  if (ActiveAliasResultPositions(program) > program.alias_result_budget) {
    source.fail("E0002",
                "values reach more nested result positions (through aliases, "
                "struct fields "
                "and enum payloads) than one per source byte (at least 4 Mi); "
                "results are "
                "tracked per position",
                span);
  }
}

}  // namespace crux
