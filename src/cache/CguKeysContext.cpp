#include "cache/CguKeys.hpp"
#include "cache/CguKeysInternal.hpp"
#include "cache/DigestBytes.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/RecordFields.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Projection.hpp"
#include "model/StatementQueries.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"

namespace Agni::CacheInternal
{

// PF1.a (P-008): the transitive layout of the nominal types `roots` names, as
// the clones of a generic over them see it: per struct / enum (instances
// included, private ones too) its ABI flags, built-in directives, destructor
// presence and every field / payload name and type, then the same for each type
// those fields reach (through references, pointers, optionals, arrays, results
// and type arguments), each type once, in first-reach order. A private struct's
// layout edit leaves its module's source the only changed input, which an
// instance placed in another unit's CGU (drop glue rooted everywhere,
// `linkonce_odr`) never folded.
auto LayoutText(const Program& program, const std::vector<std::string>& roots) -> std::string
{
    std::string out;
    std::set<std::string_view> seen;
    std::vector<std::string_view> work(roots.rbegin(), roots.rend());
    const auto k_Directives = [&](const std::vector<BuiltinAnnotation>& list)
    {
        for (const auto& a : list)
        {
            out += " @" + a.m_Space + "::" + a.m_Name;
            if (a.m_Number)
            {
                out += '(' + std::to_string(*a.m_Number) + ')';
            }
            else if (a.m_Text)
            {
                out += "(\"" + std::to_string(a.m_Text->size()) + ':' + *a.m_Text + '"';
                for (const auto& more : a.m_MoreTexts)
                {
                    out += ",\"" + std::to_string(more.size()) + ':' + more + '"';
                }
                out += ')';
            }
        }
    };
    const auto k_UserAnnotations = [&](const std::vector<UserAnnotation>& list)
    {
        for (const auto& ua : list)
        {
            if (!ua.m_ResolvedStruct.empty())
            {
                out += " @@" + ua.m_ResolvedStruct + '=' + ua.m_CanonicalValue;
            }
        }
    };
    // H5.4b gates: the written predicate tree (the resolved state is the
    // variant's `inactive`).
    const auto k_Conditions = [&](const auto& self, const std::vector<TargetPredicate>& list) -> void
    {
        for (const auto& p : list)
        {
            out += " ?" + std::to_string(static_cast<int>(p.m_Kind)) + '(' + std::to_string(p.m_Predicate.size()) +
                   ':' + p.m_Predicate + '=' + std::to_string(p.m_Value.size()) + ':' + p.m_Value;
            self(self, p.m_Children);
            out += ')';
        }
    };
    const auto k_Reach = [&](const auto& self, const Type& t) -> void
    {
        if (t.m_Form == Type::Form::Named)
        {
            work.emplace_back(t.m_Name.Str());
        }
        if (t.m_Element)
        {
            self(self, *t.m_Element);
        }
        if (t.m_Error)
        {
            self(self, *t.m_Error);
        }
        if (t.m_Params)
        {
            for (const auto& p : *t.m_Params)
            {
                self(self, p);
            }
        }
    };
    auto wideStr = [](Wide v)
    {
        if (v == 0)
        {
            return std::string("0");
        }
        const bool k_Neg = v < 0;
        std::string digits;
        for (; v != 0; v /= 10)
        {
            const auto k_D = static_cast<int>(v % 10);
            digits.push_back(static_cast<char>('0' + (k_D < 0 ? -k_D : k_D)));
        }
        if (k_Neg)
        {
            digits.push_back('-');
        }
        return std::string(digits.rbegin(), digits.rend());
    };
    const auto k_AppendConstExpr = [&](auto& self, const Expr& e) -> void
    {
        out += '(' + std::to_string(static_cast<int>(e.m_Kind)) + ':' + std::to_string(static_cast<int>(e.m_Literal)) +
               ':' + e.m_Type.m_Name.Str() + ':' + std::to_string(e.m_Text.size()) + ':' + e.m_Text;
        if (e.m_Constant)
        {
            out += ':' + wideStr(*e.m_Constant);
        }
        if (e.m_FloatingConstant)
        {
            out += ':' + FloatingBits(*e.m_FloatingConstant);
        }
        for (const auto& a : e.m_Args)
        {
            if (a)
            {
                self(self, *a);
            }
        }
        if (e.m_Count)
        {
            self(self, *e.m_Count);
        }
        if (e.m_UpdateBase)
        {
            self(self, *e.m_UpdateBase);
        }
        out += ')';
    };
    while (!work.empty())
    {
        const std::string_view k_Name = work.back();
        work.pop_back();
        if (!seen.insert(k_Name).second)
        {
            continue;
        }
        const std::string k_Key(k_Name);
        if (const auto k_S = program.m_Structures->find(k_Key); k_S != program.m_Structures->end())
        {
            const auto& structure = *k_S->second;
            out += "struct " + k_Key + " c=" + std::to_string(structure.m_CLayout) +
                   " u=" + std::to_string(structure.m_CUnion) + " linear=" + std::to_string(structure.m_Linear) +
                   " distinct=" + std::to_string(structure.m_Distinct) +
                   " drop=" + std::to_string(structure.HasDestructor());
            if (structure.m_Closure != nullptr)
            {
                out += " closure=" + structure.m_Closure->m_LinkName +
                       " once=" + std::to_string(structure.m_ClosureOnce) +
                       " mut=" + std::to_string(structure.m_ClosureMutable);
            }
            k_Directives(structure.m_Annotations);
            k_UserAnnotations(structure.m_UserAnnotations);
            out += " {";
            const size_t k_Mark = work.size();
            // Include field defaults (`has_default` + resolved default constant)
            // because `meta::Field.has_default()` / `meta::Field.default()` inspect
            // them across units.
            for (const auto& field : structure.m_Fields)
            {
                out += field.m_Name + ':' + field.m_Type.m_Name.Str();
                if (field.m_HasDefault)
                {
                    out += "=default";
                    const Structure* own = structure.m_InstanceOf ? structure.m_InstanceOf : &structure;
                    const std::string k_Cname = DefaultConstantName(own->m_Name, field.m_Name);
                    for (const auto& u : program.m_Units)
                    {
                        if (u->m_Module.m_Name != own->m_ModuleName)
                        {
                            continue;
                        }
                        for (const auto& c : u->m_Module.m_Constants)
                        {
                            if (c.m_Name == k_Cname && c.m_Expr)
                            {
                                k_AppendConstExpr(k_AppendConstExpr, *c.m_Expr);
                                break;
                            }
                        }
                    }
                }
                k_Directives(field.m_Annotations);
                k_UserAnnotations(field.m_UserAnnotations);
                out += ';';
                k_Reach(k_Reach, field.m_Type);
            }
            for (const auto& argument : structure.m_InstanceArgs)
            {
                k_Reach(k_Reach, argument);
            }
            std::reverse(work.begin() + static_cast<std::ptrdiff_t>(k_Mark), work.end());
            out += "}\n";
        }
        else if (const auto k_E = program.m_Enumerations->find(k_Key); k_E != program.m_Enumerations->end())
        {
            const auto& enumeration = *k_E->second;
            out += "enum " + k_Key + " linear=" + std::to_string(enumeration.m_Linear) +
                   " ref=" + std::to_string(enumeration.m_RefEnum) +
                   " drop=" + std::to_string(enumeration.HasDestructor());
            if (enumeration.m_ReprType)
            {
                out += " repr=" + enumeration.m_ReprType->m_Name.Str();
            }
            k_Conditions(k_Conditions, enumeration.m_TargetConditions);
            k_Directives(enumeration.m_Annotations);
            k_UserAnnotations(enumeration.m_UserAnnotations);
            out += " {";
            const size_t k_Mark = work.size();
            for (const auto& variant : enumeration.m_Variants)
            {
                out += variant.m_Name + (variant.m_Wraps ? " wraps" : "");
                if (variant.m_HasDiscriminant)
                {
                    out += '=' + wideStr(variant.m_DiscriminantValue);
                }
                if (variant.m_Inactive)
                {
                    out += " off";
                }
                k_Conditions(k_Conditions, variant.m_TargetConditions);
                k_UserAnnotations(variant.m_UserAnnotations);
                out += '{';
                for (const auto& field : variant.m_Fields)
                {
                    out += field.m_Name + ':' + field.m_Type.m_Name.Str();
                    k_UserAnnotations(field.m_UserAnnotations);
                    out += ';';
                    k_Reach(k_Reach, field.m_Type);
                }
                out += '}';
            }
            for (const auto& argument : enumeration.m_InstanceArgs)
            {
                k_Reach(k_Reach, argument);
            }
            std::reverse(work.begin() + static_cast<std::ptrdiff_t>(k_Mark), work.end());
            out += "}\n";
        }
    }
    return out;
}

void AppendImportedSurfaces(Hasher& hasher, const Program& program, size_t index)
{
    if (index < program.m_Units.size() && program.m_Units[index] && !program.m_Units[index]->m_ShippedStd &&
        index < program.m_ConsumedSurfaces.size() && !program.m_ConsumedSurfaces[index].empty())
    {
        auto depsRes = DeepImportOrder(program, index);
        if (!depsRes)
        {
            std::fprintf(stderr, "internal error: %s\n", depsRes.error().c_str());
            std::fflush(stderr);
            std::abort();
        }
        std::vector<size_t> deps = std::move(*depsRes);
        for (const auto& [k_DepIdx, k_Mask] : program.m_ConsumedSurfaces[index])
        {
            (void)k_Mask;
            if (k_DepIdx != index && k_DepIdx < program.m_Units.size())
            {
                deps.push_back(k_DepIdx);
            }
        }
        std::sort(deps.begin(), deps.end());
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
        std::sort(deps.begin(), deps.end(),
                  [&](size_t a, size_t b)
                  {
                      const auto& left = *program.m_Units[a];
                      const auto& right = *program.m_Units[b];
                      return std::tie(left.m_Module.m_Name, left.m_PackageId, left.m_Source->m_Path) <
                             std::tie(right.m_Module.m_Name, right.m_PackageId, right.m_Source->m_Path);
                  });
        HashField(hasher, std::to_string(deps.size()));
        const auto& masks = program.m_ConsumedSurfaces[index];
        for (const size_t k_Import : deps)
        {
            const auto& imported = *program.m_Units[k_Import];
            HashField(hasher, imported.m_Module.m_Name);
            HashField(hasher, imported.m_PackageId);
            const auto k_Mit = masks.find(k_Import);
            const uint8_t k_Mask = (k_Mit != masks.end() && ValidSurfaceMask(k_Mit->second))
                                       ? k_Mit->second
                                       : SurfaceFacetMask(SurfaceFacet::Decl);
            const auto k_SplitRes = UnitSplitSurfaceHash(program, k_Import);
            if (!k_SplitRes)
            {
                std::fprintf(stderr, "internal error: %s\n", k_SplitRes.error().c_str());
                std::fflush(stderr);
                std::abort();
            }
            const Digest k_DepDigest = ConsumedSurfaceDigest({}, UnitSurfaceKey(program, k_Import), k_Mask,
                                                             UnitHasReplaceBit(program, k_Import), *k_SplitRes);
            HashField(hasher, k_DepDigest);
        }
        return;
    }
    const auto k_ImportsRes = DeepImportOrder(program, index);
    if (!k_ImportsRes)
    {
        std::fprintf(stderr, "internal error: %s\n", k_ImportsRes.error().c_str());
        std::fflush(stderr);
        std::abort();
    }
    const auto& imports = *k_ImportsRes;
    HashField(hasher, std::to_string(imports.size()));
    for (const auto k_Import : imports)
    {
        const auto& imported = *program.m_Units[k_Import];
        HashField(hasher, imported.m_Module.m_Name);
        HashField(hasher, imported.m_PackageId);
        const auto k_HashRes = InterfaceSurfaceHash(program, k_Import);
        if (!k_HashRes)
        {
            std::fprintf(stderr, "internal error: %s\n", k_HashRes.error().c_str());
            std::fflush(stderr);
            std::abort();
        }
        HashField(hasher, k_HashRes->get());
    }
}

namespace
{
void CollectBodyCallsExpr(const Expr& e, std::vector<std::string_view>& out)
{
    if (e.m_Kind == Expr::Kind::Call && !e.m_LinkName.Empty())
    {
        out.push_back(e.m_LinkName.Str());
    }
    for (const auto& arg : e.m_Args)
    {
        if (arg)
        {
            CollectBodyCallsExpr(*arg, out);
        }
    }
    if (e.m_UpdateBase)
    {
        CollectBodyCallsExpr(*e.m_UpdateBase, out);
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if (arm->m_Guard)
        {
            CollectBodyCallsExpr(*arm->m_Guard, out);
        }
        if (arm->m_Expr)
        {
            CollectBodyCallsExpr(*arm->m_Expr, out);
        }
        if (arm->m_Body)
        {
            CollectBodyCallsStmt(*arm->m_Body, out);
        }
    }
}
} // namespace

void CollectBodyCallsStmt(const Stmt& st, std::vector<std::string_view>& out)
{
    if (st.m_Init)
    {
        CollectBodyCallsStmt(*st.m_Init, out);
    }
    if (st.m_Condition)
    {
        CollectBodyCallsExpr(*st.m_Condition, out);
    }
    if (st.m_Place)
    {
        CollectBodyCallsExpr(*st.m_Place, out);
    }
    if (st.m_Expr)
    {
        CollectBodyCallsExpr(*st.m_Expr, out);
    }
    if (st.m_Increment)
    {
        CollectBodyCallsStmt(*st.m_Increment, out);
    }
    for (const auto& child : st.m_Statements)
    {
        if (child)
        {
            CollectBodyCallsStmt(*child, out);
        }
    }
    if (st.m_Body)
    {
        CollectBodyCallsStmt(*st.m_Body, out);
    }
    if (st.m_Otherwise)
    {
        CollectBodyCallsStmt(*st.m_Otherwise, out);
    }
}

} // namespace Agni::CacheInternal

namespace Agni
{

using CacheInternal::AppendImportedSurfaces;
using CacheInternal::CollectBodyCallsStmt;
using CacheInternal::HashField;

// Phase 3A + Perf Track 4: signature-only unit-level context digest for generic
// instance providers and cross-unit copy keys. Hashes unit metadata, imports'
// interface surfaces, types, constants, `const fn`s, `inline_projection`s, and
// signatures/flags/`replaces_parameters` of public / template-visible functions
// while masking plain & generic bodies and omitting unreferenced private
// non-inline non-generic helper functions (plus closures lexically enclosed
// inside masked plain bodies). Editing or adding private non-inline helpers
// therefore leaves downstream CGU keys unchanged while preserving
// byte-identical codegen.
auto UnitProviderContextDigest(const Program& program, size_t index) -> std::string
{
    const auto& unit = *program.m_Units.at(index);
    const auto& text = unit.m_Source->m_Text;
    Hasher hasher;
    hasher.Update("agni-cgu-provider-ctx-2\n");
    HashField(hasher, unit.m_Source->m_Path);
    HashField(hasher, unit.m_PackageId);
    HashField(hasher, unit.m_RuntimePath);
    HashField(hasher, unit.m_Module.m_Name);
    if (!unit.m_Embedded.empty())
    {
        HashField(hasher, "embeds=" + std::to_string(unit.m_Embedded.size()));
        for (const auto& file : unit.m_Embedded)
        {
            HashField(hasher, file.m_Path);
            HashField(hasher, HashBytes(file.m_Bytes));
        }
    }
    if (!unit.m_Module.m_ConditionInputs.empty())
    {
        HashField(hasher, "conditions=" + std::to_string(unit.m_Module.m_ConditionInputs.size()));
        for (const auto& input : unit.m_Module.m_ConditionInputs)
        {
            HashField(hasher, input);
        }
    }
    const auto k_IdentitiesRes = ImportedSymbolIdentities(program, index, false);
    if (!k_IdentitiesRes)
    {
        std::fprintf(stderr, "internal error: %s\n", k_IdentitiesRes.error().c_str());
        std::fflush(stderr);
        std::abort();
    }
    HashField(hasher, *k_IdentitiesRes);
    AppendImportedSurfaces(hasher, program, index);

    // Collect private callees directly referenced by generic templates or `const
    // fn`s in this unit: those private functions' signatures/flags must remain
    // part of the provider context. Restrict to generic templates and `const fn`s
    // because their bodies are never lazy-skipped by module summaries, ensuring
    // identical provider digests across full and summary-skipped runs.
    std::unordered_set<std::string_view> templateReferenced;
    bool allTemplateBodiesPresent = true;
    const auto k_ScanTemplateRefs = [&](const Function& f)
    {
        const bool k_TemplateOrConst = !f.m_Generics.empty() || f.m_OwnerGenerics != 0 || f.m_ConstFn;
        if (!k_TemplateOrConst)
        {
            return;
        }
        if (!f.m_Body)
        {
            if (f.m_LazyBody.m_End != 0)
            {
                allTemplateBodiesPresent = false;
            }
            return;
        }
        std::vector<std::string_view> called;
        CollectBodyCallsStmt(*f.m_Body, called);
        for (const auto k_Name : called)
        {
            templateReferenced.insert(k_Name);
        }
    };
    for (const auto& f : unit.m_Module.m_Functions)
    {
        k_ScanTemplateRefs(f);
    }
    for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
    {
        if (fp)
        {
            k_ScanTemplateRefs(*fp);
        }
    }

    const auto k_IsPrivatePlainOmittable = [&](const Function& f)
    {
        if (!allTemplateBodiesPresent)
        {
            return false;
        }
        if (f.m_PublicSymbol || f.m_Closure || !f.m_Generics.empty() || f.m_OwnerGenerics != 0 || f.m_ConstFn ||
            f.m_AsyncFunction || f.m_Instance || InlineProjection(f) != nullptr || f.m_InlineHint == "inline" ||
            f.m_InlineHint == "always" || !f.m_DestructorTarget.empty() || f.m_ConformanceStatement.has_value() ||
            !f.m_AlsoImplements.empty() || f.m_ConformanceQualifier.HasValue() || f.m_PanicHook || f.m_Test ||
            f.m_Bench || f.m_CAbi != Function::CAbi::None || !f.m_Annotations.empty() ||
            (f.m_Body && ContainsConstFor(*f.m_Body)))
        {
            return false;
        }
        if (f.m_Span.m_Start >= f.m_Span.m_End || f.m_Span.m_End > text.size())
        {
            return false;
        }
        return !templateReferenced.contains(f.m_LinkName);
    };

    struct MaskedRange
    {
        Span m_Span{};
        bool m_Omit = false; // true = omit entire unreferenced private helper; false
                             // = \x01BODY\x01
    };
    std::vector<MaskedRange> maskedRanges;
    maskedRanges.reserve(unit.m_Module.m_Functions.size());
    std::vector<Span> maskedPlainSpans;
    maskedPlainSpans.reserve(unit.m_Module.m_Functions.size());
    std::vector<bool> skipFnMeta(unit.m_Module.m_Functions.size(), false);

    for (size_t fi = 0; fi < unit.m_Module.m_Functions.size(); ++fi)
    {
        const auto& f = unit.m_Module.m_Functions[fi];
        if (k_IsPrivatePlainOmittable(f))
        {
            skipFnMeta[fi] = true;
            maskedRanges.push_back({f.m_Span, true});
            maskedPlainSpans.push_back(f.m_Span);
            continue;
        }
        Span body{};
        if (f.m_LazyBody.m_End != 0)
        {
            body = f.m_LazyBody;
        }
        else if (f.m_Body)
        {
            body = f.m_Body->m_Span;
        }
        const bool k_ValidSpan = body.m_Start < body.m_End && body.m_End <= text.size();
        const bool k_MaskablePlain = !f.m_Closure && f.m_Generics.empty() && f.m_OwnerGenerics == 0 && !f.m_ConstFn &&
                                     !f.m_AsyncFunction && !f.m_Instance && !InlineProjection(f) &&
                                     f.m_InlineHint != "inline" && f.m_InlineHint != "always" &&
                                     !(f.m_Body && ContainsConstFor(*f.m_Body));
        const bool k_MaskableGeneric =
            !f.m_Closure && !f.m_ConstFn && !f.m_Instance && (!f.m_Generics.empty() || f.m_OwnerGenerics != 0);
        if (k_ValidSpan && k_MaskablePlain)
        {
            maskedRanges.push_back({body, false});
            maskedPlainSpans.push_back(body);
        }
        else if (k_ValidSpan && k_MaskableGeneric)
        {
            maskedRanges.push_back({body, false});
        }
    }
    const auto k_InsideMaskedPlain = [&](Span s)
    {
        if (s.m_Start >= s.m_End)
        {
            return false;
        }
        for (const auto& mp : maskedPlainSpans)
        {
            if (s.m_Start >= mp.m_Start && s.m_End <= mp.m_End)
            {
                return true;
            }
        }
        return false;
    };
    for (size_t fi = 0; fi < unit.m_Module.m_Functions.size(); ++fi)
    {
        const auto& f = unit.m_Module.m_Functions[fi];
        if (f.m_Closure && k_InsideMaskedPlain(f.m_Span))
        {
            skipFnMeta[fi] = true;
        }
    }

    const auto k_HashFnMeta = [&](const Function& f)
    {
        HashField(hasher, f.m_LinkName);
        std::string flags;
        flags += f.m_PublicSymbol ? '1' : '0';
        flags += f.m_Closure ? '1' : '0';
        flags += f.m_NeverResult ? '1' : '0';
        flags += f.m_UnsafeFunction ? '1' : '0';
        flags += f.m_FreshLoan ? '1' : '0';
        flags += f.m_CarriedView ? '1' : '0';
        flags += f.m_LinearConsumer ? '1' : '0';
        flags += f.m_ScopeBody ? '1' : '0';
        flags += static_cast<char>('0' + static_cast<int>(f.m_CAbi));
        HashField(hasher, flags);
        HashField(hasher, f.m_Result.m_Name.Str());
        HashField(hasher, "params=" + std::to_string(f.m_Parameters.size()));
        for (const auto& p : f.m_Parameters)
        {
            HashField(hasher, p.m_Type.m_Name.Str());
            std::string pflags;
            pflags += p.m_Params ? '1' : '0';
            pflags += p.m_RawAddress ? '1' : '0';
            pflags += p.m_Pinning ? '1' : '0';
            HashField(hasher, pflags);
        }
        HashField(hasher, f.m_InlineHint);
        HashField(hasher, std::to_string(static_cast<int>(f.m_Abi)));
        HashField(hasher, f.m_DestructorTarget);
        if (!f.m_DestructorTarget.empty() && f.m_Span.m_Start <= text.size())
        {
            const auto [k_Ln, k_Col] = unit.m_Source->Position(f.m_Span.m_Start);
            HashField(hasher, std::to_string(k_Ln) + ':' + std::to_string(k_Col));
        }
        std::string rep;
        rep.reserve(f.m_ReplacesParameters.size());
        for (const bool k_Bit : f.m_ReplacesParameters)
        {
            rep.push_back(k_Bit ? '1' : '0');
        }
        HashField(hasher, rep);
        HashField(hasher, std::to_string(f.m_TargetFeatures.size()));
        for (const auto& tf : f.m_TargetFeatures)
        {
            HashField(hasher, tf);
        }
        if (const auto* proj = InlineProjection(f))
        {
            HashField(hasher, "proj");
            HashField(hasher, ProjectionText(f, *proj));
        }
    };
    size_t keptFnCount = 0;
    for (const bool k_Skip : skipFnMeta)
    {
        if (!k_Skip)
        {
            ++keptFnCount;
        }
    }
    HashField(hasher, "fnmeta=" + std::to_string(keptFnCount));
    for (size_t fi = 0; fi < unit.m_Module.m_Functions.size(); ++fi)
    {
        if (!skipFnMeta[fi])
        {
            k_HashFnMeta(unit.m_Module.m_Functions[fi]);
        }
    }
    HashField(hasher, "synthmeta=" + std::to_string(unit.m_Module.m_SynthesizedMethods.size()));
    for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
    {
        k_HashFnMeta(*fp);
    }
    std::sort(maskedRanges.begin(), maskedRanges.end(),
              [](const MaskedRange& a, const MaskedRange& b)
              {
                  return a.m_Span.m_Start != b.m_Span.m_Start ? a.m_Span.m_Start < b.m_Span.m_Start
                                                              : a.m_Span.m_End > b.m_Span.m_End;
              });
    const auto k_IsWs = [](char c)
    {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    Hasher masked;
    masked.Update("agni-masked-src-2\n");
    size_t pos = 0;
    for (const auto& range : maskedRanges)
    {
        if (range.m_Span.m_End <= pos)
        {
            continue;
        }
        size_t start = range.m_Span.m_Start;
        if (range.m_Omit)
        {
            while (start > pos && k_IsWs(text[start - 1]))
            {
                --start;
            }
        }
        if (start > pos)
        {
            masked.Update(text.data() + pos, start - pos);
        }
        if (!range.m_Omit && range.m_Span.m_Start > pos)
        {
            masked.Update("\x01BODY\x01", 6);
        }
        pos = range.m_Span.m_End;
    }
    size_t tailEnd = text.size();
    while (tailEnd > pos && k_IsWs(text[tailEnd - 1]))
    {
        --tailEnd;
    }
    if (pos < tailEnd)
    {
        masked.Update(text.data() + pos, tailEnd - pos);
    }
    HashField(hasher, masked.GetDigest());
    const auto k_Digest = hasher.GetDigest();
    return CacheInternal::DigestBytes(k_Digest);
}

} // namespace Agni
