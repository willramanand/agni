#include "sema/types/ResultPositions.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>

#include "diagnostics/Recovery.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeFacts.hpp"
#include "model/TypeName.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/types/Facts.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
auto SaturatingAdd(size_t a, size_t b) -> size_t
{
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
auto NominalResultPositions(Program& program, const Type& type) -> size_t
{
    if (type.Reference() || type.m_Form == Type::Form::Owner || type.Pointer())
    {
        return 0;
    }
    TypeFacts ephemeral;
    auto& facts = LookupTypeFacts(program, type, ephemeral);
    if (facts.m_NominalResults)
    {
        return *facts.m_NominalResults;
    }
    size_t count = 0;
    const auto k_AddField = [&](const Type& field)
    {
        count = SaturatingAdd(count,
                              SaturatingAdd(ResultPositions(program, field), NominalResultPositions(program, field)));
    };
    if (type.m_Form != Type::Form::Named)
    {
        if (type.m_Element)
        {
            count = SaturatingAdd(count, NominalResultPositions(program, *type.m_Element));
        }
        if (type.m_Error)
        {
            count = SaturatingAdd(count, NominalResultPositions(program, *type.m_Error));
        }
    }
    else if (type.m_Traits && type.m_Traits->m_Results)
    {
        if (type.m_Traits->m_Enumeration)
        {
            if (const auto k_Found = program.m_Enumerations->find(type.m_Name);
                k_Found != program.m_Enumerations->end())
            {
                for (const auto& variant : k_Found->second->m_Variants)
                {
                    for (const auto& field : variant.m_Fields)
                    {
                        k_AddField(field.m_Type);
                    }
                }
            }
        }
        else if (const auto k_Found = program.m_Structures->find(type.m_Name); k_Found != program.m_Structures->end())
        {
            for (const auto& field : k_Found->second->m_Fields)
            {
                k_AddField(field.m_Type);
            }
        }
    }
    facts.m_NominalResults = count; // unordered_map references survive the inserts above
    return count;
}

} // namespace

// Structural result positions of a type with multiplicity (nominal types are
// spelled in source, so they are not alias amplification), memoized per
// distinct type: O(distinct nodes).
auto ResultPositions(Program& program, const Type& type) -> size_t
{
    if (type.m_Form == Type::Form::Named || type.m_Form == Type::Form::Parameter)
    {
        return 0;
    }
    if (auto* ctx = g_ActiveBodyCtx)
    {
        const uint64_t k_Key = type.m_Name.MemoKey();
        if (program.m_ResultPositionMemo)
        {
            if (const auto k_Found = program.m_ResultPositionMemo->find(k_Key);
                k_Found != program.m_ResultPositionMemo->end())
            {
                return k_Found->second.second;
            }
        }
        if (const auto k_Found = ctx->m_LocalResultPositionMemo.find(k_Key);
            k_Found != ctx->m_LocalResultPositionMemo.end())
        {
            return k_Found->second.second;
        }
        size_t count = type.m_Form == Type::Form::Result ? 1 : 0;
        const auto k_Add = [&](size_t more)
        {
            count = more > SIZE_MAX - count ? SIZE_MAX : count + more;
        };
        if (type.m_Element)
        {
            k_Add(ResultPositions(program, *type.m_Element));
        }
        if (type.m_Error)
        {
            k_Add(ResultPositions(program, *type.m_Error));
        }
        ctx->m_LocalResultPositionMemo.emplace(k_Key, std::pair{type.m_Name, count});
        return count;
    }
    if (!program.m_ResultPositionMemo)
    {
        program.m_ResultPositionMemo = std::make_unique<std::unordered_map<uint64_t, std::pair<TypeName, size_t>>>();
    }
    auto& memo = *program.m_ResultPositionMemo;
    if (const auto k_Found = memo.find(type.m_Name.MemoKey()); k_Found != memo.end())
    {
        return k_Found->second.second;
    }
    size_t count = type.m_Form == Type::Form::Result ? 1 : 0;
    const auto k_Add = [&](size_t more)
    {
        count = more > SIZE_MAX - count ? SIZE_MAX : count + more;
    };
    if (type.m_Element)
    {
        k_Add(ResultPositions(program, *type.m_Element));
    }
    if (type.m_Error)
    {
        k_Add(ResultPositions(program, *type.m_Error));
    }
    memo.emplace(type.m_Name.MemoKey(), std::pair{type.m_Name, count});
    return count;
}
// Spends `amount` positions of the result budget; units[0]'s share is kept
// apart so a root recheck can give it back (D243).
void SpendResultPositions(Program& program, const Source& source, size_t amount)
{
    const auto k_Add = [](size_t a, size_t b)
    {
        return a > SIZE_MAX - b ? SIZE_MAX : a + b;
    };
    if (auto* ctx = g_ActiveBodyCtx)
    {
        ctx->m_DeltaAliasResultPositions = k_Add(ctx->m_DeltaAliasResultPositions, amount);
        const bool k_IsRoot =
            !program.m_Units.empty() && (program.m_Units[0]->m_Source == &source ||
                                         (ctx->m_Unit == program.m_Units[0].get() && ctx->m_TaskSource == &source));
        if (k_IsRoot)
        {
            ctx->m_DeltaRootResultPositions = k_Add(ctx->m_DeltaRootResultPositions, amount);
        }
        if (ctx->m_CheckingUnit && ctx->m_CheckingUnit->m_ShippedStd)
        {
            ctx->m_DeltaStdResultPositions = k_Add(ctx->m_DeltaStdResultPositions, amount);
        }
        return;
    }
    program.m_AliasResultPositions = k_Add(program.m_AliasResultPositions, amount);
    if (!program.m_Units.empty() && program.m_Units[0]->m_Source == &source)
    {
        program.m_RootResultPositions = k_Add(program.m_RootResultPositions, amount);
    }
    if (program.m_CheckingUnit && program.m_CheckingUnit->m_ShippedStd)
    {
        program.m_StdResultPositions = k_Add(program.m_StdResultPositions, amount);
    }
    else if (amount && program.m_CheckingUnit && !program.m_Navigating)
    {
        auto& positions = program.m_CheckingUnit->m_PackageResultPositions;
        positions = k_Add(positions, amount);
    }
}
// Each use of a type spends its nominal result positions from the same budget
// alias uses spend theirs from (one per source byte, at least 2^22): result
// tracking enumerates every position of every value.
void ChargeNominalResults(Program& program, Source& source, const Type& type, Span span)
{
    if (!g_ActiveBodyCtx && !program.m_TypeFacts)
    {
        program.m_TypeFacts = std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
    }
    SpendResultPositions(program, source, NominalResultPositions(program, type));
    if (ActiveAliasResultPositions(program) > program.m_AliasResultBudget)
    {
        RecordThreadStop(source, "E0002",
                         "type uses reach more nested result positions (through aliases, struct "
                         "fields and enum payloads) than one per source byte (at least 4 Mi); "
                         "results are tracked per position",
                         span);
        return;
    }
}
// Values whose type is never spelled where they appear (inferred lets, call
// results, moves, match and if-let bindings) are tracked per result position
// too, so each one spends all of its positions, structural and nominal, from
// the same budget: `let a1 = a0;` copies every position of a0 in a few source
// bytes.
void ChargeValueResults(Program& program, Source& source, const Type& type, Span span)
{
    if (!program.m_TraitsFinal || !type.ContainsResult())
    {
        return;
    }
    if (!g_ActiveBodyCtx && !program.m_TypeFacts)
    {
        program.m_TypeFacts = std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
    }
    SpendResultPositions(program, source,
                         SaturatingAdd(ResultPositions(program, type), NominalResultPositions(program, type)));
    if (ActiveAliasResultPositions(program) > program.m_AliasResultBudget)
    {
        RecordThreadStop(source, "E0002",
                         "values reach more nested result positions (through aliases, struct "
                         "fields and enum payloads) than one per source byte (at least 4 Mi); "
                         "results are tracked per position",
                         span);
        return;
    }
}

} // namespace Agni
