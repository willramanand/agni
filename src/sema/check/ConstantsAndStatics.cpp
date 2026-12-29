#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
// True if `type` directly contains (by value, not behind a reference/pointer) any interior-mutable
// cell (e.g. `Atomic<i64>[2]`, tuples, optionals, results, structs, enums). Used to place statics
// in writable `.data`/`.bss` instead of `.rdata` (FR-437).
auto HasInteriorMutability(const Program& program, const Type& type, std::unordered_set<std::string>& seen) -> bool
{
    if (type.m_Traits && (type.m_Traits->m_Interior || type.m_Traits->m_InteriorRoot))
    {
        return true;
    }
    switch (type.m_Form)
    {
    case Type::Form::Array:
    case Type::Form::Optional:
        return type.m_Element && HasInteriorMutability(program, *type.m_Element, seen);
    case Type::Form::Result:
        return (type.m_Element && HasInteriorMutability(program, *type.m_Element, seen)) ||
               (type.m_Error && HasInteriorMutability(program, *type.m_Error, seen));
    case Type::Form::Tuple:
        return type.m_Params && std::ranges::any_of(*type.m_Params,
                                                    [&](const Type& param)
                                                    {
                                                        return HasInteriorMutability(program, param, seen);
                                                    });
    case Type::Form::Named:
    {
        if (!seen.insert(type.m_Name.Str()).second)
        {
            return false;
        }
        if (program.m_Structures)
        {
            if (const auto k_S = program.m_Structures->find(type.m_Name); k_S != program.m_Structures->end())
            {
                return std::ranges::any_of(k_S->second->m_Fields,
                                           [&](const Field& f)
                                           {
                                               return HasInteriorMutability(program, f.m_Type, seen);
                                           });
            }
        }
        if (program.m_Enumerations)
        {
            if (const auto k_E = program.m_Enumerations->find(type.m_Name); k_E != program.m_Enumerations->end())
            {
                return std::ranges::any_of(k_E->second->m_Variants,
                                           [&](const Variant& v)
                                           {
                                               return std::ranges::any_of(v.m_Fields,
                                                                          [&](const Field& f)
                                                                          {
                                                                              return HasInteriorMutability(
                                                                                  program, f.m_Type, seen);
                                                                          });
                                           });
            }
        }
        return false;
    }
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
    case Type::Form::Owner:
    case Type::Form::Parameter:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::Interface:
    case Type::Form::FnPointer:
        return false;
    }
    return false;
}
auto RequireFieldOffset(const Lowering::IrTypes& types, Lowering::IrType shape, const std::vector<size_t>& indices)
    -> uint64_t
{
    const auto k_Offset = Lowering::FieldOffset(types, shape, indices);
    if (!k_Offset)
    {
        std::fprintf(stderr, "internal error: %.*s\n", static_cast<int>(types.Error().size()), types.Error().data());
        std::fflush(stderr);
        std::abort();
    }
    return *k_Offset;
}
// `T.from_le_bytes([..])` / `from_be_bytes` / `from_ne_bytes` on an integer T: an array literal
// argument that folds to a scalar (H7.1), so it is no composite constant.
static auto IntBytesCall(const Expr& e) -> bool
{
    if (e.m_Kind != Expr::Kind::Call || e.m_Args.size() != 1 || !e.m_Args[0] ||
        e.m_Args[0]->m_Kind != Expr::Kind::ArrayLiteral)
    {
        return false;
    }
    const auto k_Dot = e.m_Text.find('.');
    if (k_Dot == std::string::npos)
    {
        return false;
    }
    const std::string_view k_Member = std::string_view(e.m_Text).substr(k_Dot + 1);
    return Type{e.m_Text.substr(0, k_Dot)}.Integer() &&
           (k_Member == "from_le_bytes" || k_Member == "from_be_bytes" || k_Member == "from_ne_bytes");
}
// Struct, variant, `new` or array value anywhere in an initializer (iterative: parser-bounded
// but untrusted depth). The byte array of `T.from_le_bytes([..])` folds to a scalar: not one.
auto CompositeValue(const Expr& root) -> bool
{
    std::vector<const Expr*> pending{&root};
    while (!pending.empty())
    {
        const Expr& e = *pending.back();
        pending.pop_back();
        if (IntBytesCall(e))
        {
            for (const auto& byte : e.m_Args[0]->m_Args)
            {
                if (byte)
                {
                    pending.push_back(byte.Get());
                }
            }
            continue;
        }
        switch (e.m_Kind)
        {
        case Expr::Kind::Initializer:
        case Expr::Kind::Variant:
        case Expr::Kind::New:
        case Expr::Kind::ArrayLiteral:
        case Expr::Kind::ArrayRepeat:
            return true;
        case Expr::Kind::Integer:
        case Expr::Kind::Float:
        case Expr::Kind::Boolean:
        case Expr::Kind::Name:
        case Expr::Kind::Call:
        case Expr::Kind::Unary:
        case Expr::Kind::Binary:
        case Expr::Kind::Cast:
        case Expr::Kind::Member:
        case Expr::Kind::Null:
        case Expr::Kind::Present:
        case Expr::Kind::OptionalTest:
        case Expr::Kind::Borrow:
        case Expr::Kind::Dereference:
        case Expr::Kind::Move:
        case Expr::Kind::MethodCall:
        case Expr::Kind::Temporary:
        case Expr::Kind::PlaceValue:
        case Expr::Kind::Match:
        case Expr::Kind::Try:
        case Expr::Kind::Await:
        case Expr::Kind::Index:
        case Expr::Kind::Length:
        case Expr::Kind::Subslice:
        case Expr::Kind::RawAddress:
        case Expr::Kind::PointerMethod:
            break;
        }
        for (const auto& arg : e.m_Args)
        {
            if (arg)
            {
                pending.push_back(arg.Get());
            }
        }
        if (e.m_UpdateBase)
        {
            pending.push_back(e.m_UpdateBase.Get());
        }
    }
    return false;
}
} // namespace

void Checker::Constants()
{
    // L-7 slice 6: which constants call a const fn or read one that does (`[K.f]`, K a
    // call constant), in any declaration order; they all wait for the body pass.
    for (bool grew = true; grew;)
    {
        grew = false;
        for (const auto& c : m_Module.m_Constants)
        {
            if (!c.m_Placeholder && !c.m_Poisoned && !m_CallNames.contains(c.m_Name) && HoldsConstCall(*c.m_Expr))
            {
                m_CallNames.insert(c.m_Name);
                grew = true;
            }
        }
    }
    for (auto& c : m_Module.m_Constants)
    {
        // L-7 slice 3: a call to a `const fn` runs once that fn's body is checked: the
        // constant waits for the body pass (run(), const fns first).
        if (m_CallNames.contains(c.m_Name))
        {
            m_CallConstants.push_back(&c);
            continue;
        }
        // D671: a layout query needs struct fields resolved: checked after signatures.
        // PF1.c: a composite literal needs struct fields resolved too, and so does a
        // struct / array constant naming one (`up: Vec3 = UP`, in any order).
        if (!c.m_Placeholder && !c.m_Poisoned &&
            (HoldsLayoutQuery(*c.m_Expr) || CompositeConstant(c) ||
             (c.m_Name.starts_with("$default$") && c.m_Expr->m_Kind == Expr::Kind::Null) ||
             (c.m_Expr->m_Kind == Expr::Kind::Name &&
              (c.m_Type.m_Form == Type::Form::Array ||
               (c.m_Type.m_Form == Type::Form::Named && c.m_Type.Bits() == 0)))))
        {
            m_LateConstants.push_back(&c);
            m_LateNames.insert(c.m_Name);
            c.m_Late = true;
            continue;
        }
        CheckConstant(c);
        if (Aborted())
        {
            return;
        }
    }
}
void Checker::CheckConstant(Constant& c)
{
    ClearHintCache();
    if (!c.m_Placeholder && (c.m_Poisoned || RecoverNonthrowing(m_S,
                                                                [&]
                                                                {
                                                                    EvaluateConstant(c);
                                                                })))
    {
        ClearHintCache();
        return;
    }
    ClearHintCache();
    // Still bound, so uses abort silently instead of reporting an unknown name.
    c.m_Poisoned = true;
    m_ConstantInitializer = false;
    if (!m_Scopes.Current().contains(c.m_Name))
    {
        m_Scopes.Current()[c.m_Name] = {c.m_Type, -1, false, {}, {}, c.m_LinkName, true};
    }
}
auto Checker::HoldsConstCall(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::MethodCall && e.m_Text == "raw")
    {
        return true;
    }
    if (e.m_Kind == Expr::Kind::Call && !m_Scopes.HasLocalRoot(e.m_Text))
    {
        if (e.m_Text.ends_with(".raw") || e.m_Text.ends_with(".from_raw"))
        {
            return true;
        }
        if (const auto k_M = MemoryIntrinsicName(e.m_Text); k_M && *k_M == "type_id")
        {
            return true;
        }
        if (const auto k_Mb = MetaBuiltinName(e.m_Text);
            k_Mb && (*k_Mb == "of" || *k_Mb == "annotation" || *k_Mb == "has_annotation"))
        {
            return true;
        }
        const auto k_FindConstFnInModule = [](const Module& mod, const std::string& target) -> bool
        {
            for (const auto& f : mod.m_Functions)
            {
                if (!f.m_ConstFn)
                {
                    continue;
                }
                const auto k_Key = f.m_ConformanceQualifier ? QualifiedMemberName(f) : f.m_Name;
                if (k_Key == target)
                {
                    return true;
                }
            }
            return false;
        };
        const auto k_ResolvesConstFn = [&](const auto& self, Unit& unit, const std::string& path, size_t depth) -> bool
        {
            if (depth >= 8)
            {
                return false;
            }
            if (&unit == &m_Unit)
            {
                if (const auto k_Found = m_Functions.find(path);
                    k_Found != m_Functions.end() && k_Found->second->m_ConstFn)
                {
                    return true;
                }
            }
            else if (k_FindConstFnInModule(unit.m_Module, path))
            {
                return true;
            }
            if (const auto k_Selected = FindModuleMember(m_Program, unit, path))
            {
                if (k_FindConstFnInModule(*k_Selected->first, k_Selected->second))
                {
                    return true;
                }
                if (const auto k_Dot = k_Selected->second.find('.'); k_Dot != std::string::npos)
                {
                    const std::string k_TypeName = k_Selected->second.substr(0, k_Dot);
                    const std::string k_Method = k_Selected->second.substr(k_Dot + 1);
                    Unit* targetUnit = FindDeclaringUnit(m_Program, *k_Selected->first);
                    if (targetUnit)
                    {
                        for (const auto& alias : k_Selected->first->m_Aliases)
                        {
                            if (alias.m_Name == k_TypeName && !alias.m_Poisoned &&
                                alias.m_Target.m_Form == Type::Form::Named && !alias.m_Target.m_Name.Empty())
                            {
                                if (self(self, *targetUnit, alias.m_Target.m_Name.Str() + "." + k_Method, depth + 1))
                                {
                                    return true;
                                }
                            }
                        }
                    }
                }
            }
            if (const auto k_Dot = path.find('.'); k_Dot != std::string::npos)
            {
                const std::string k_TypeName = path.substr(0, k_Dot);
                const std::string k_Method = path.substr(k_Dot + 1);
                for (const auto& alias : unit.m_Module.m_Aliases)
                {
                    if (alias.m_Name == k_TypeName && !alias.m_Poisoned && alias.m_Target.m_Form == Type::Form::Named &&
                        !alias.m_Target.m_Name.Empty())
                    {
                        if (self(self, unit, alias.m_Target.m_Name.Str() + "." + k_Method, depth + 1))
                        {
                            return true;
                        }
                    }
                }
            }
            return false;
        };
        if (k_ResolvesConstFn(k_ResolvesConstFn, m_Unit, e.m_Text, 0))
        {
            return true;
        }
    }
    // A dotted name reads a member of its first segment (`K.attrs[0]`).
    if (e.m_Kind == Expr::Kind::Name && m_CallNames.contains(e.m_Text.substr(0, e.m_Text.find('.'))))
    {
        return true;
    }
    return (e.m_UpdateBase && HoldsConstCall(*e.m_UpdateBase)) || std::any_of(e.m_Args.begin(), e.m_Args.end(),
                                                                              [&](const E& arg)
                                                                              {
                                                                                  return arg && HoldsConstCall(*arg);
                                                                              });
}
auto Checker::ConstCallee(const Expr& call, bool any) const -> const Function*
{
    return ConstCalleeOf(m_Program, call, any);
}
// Runs a checked constant expression that did not fold through `const fn` calls; an
// evaluation failure is E0835 naming `what` (the constant context).
// `always`: a call constant reading another one's parts (`K.f + 1`) runs with no call.
void Checker::RunConstCalls(E& e, const std::string& what, bool always)
{
    if (e->m_Constant || e->m_FloatingConstant || (!always && !CallsConstFn(*e)))
    {
        return;
    }
    const auto k_Hooks = ConstGenerics();
    const auto k_Outcome = ConstEval::Expression(
        *e,
        [&](const Expr& call)
        {
            return ConstCallee(call, false);
        },
        &k_Hooks);
    if (!k_Outcome.m_Error.empty())
    {
        FailNonthrowing(m_S, "E0835", what + ": " + k_Outcome.m_Error,
                        k_Outcome.m_At.m_End > k_Outcome.m_At.m_Start ? k_Outcome.m_At : e->m_Span);
        return;
    }
    if (k_Outcome.m_Value && e->m_Type.m_Form == Type::Form::Named &&
        (e->m_Type.Integer() || e->m_Type.m_Name == "bool"))
    {
        e->m_Constant = *k_Outcome.m_Value;
    }
    else if (k_Outcome.m_Value && e->m_Type.m_Form == Type::Form::Named && e->m_Type.Floating())
    {
        e->m_FloatingConstant = ConstEval::FloatValue(*k_Outcome.m_Value); // L-7 slice 4
    }
}
auto Checker::ConstGenerics() -> ConstEval::Generics
{
    return ConstGenericsOf(m_Program, m_LayoutTypes, m_Module.m_Name);
}
auto Checker::CallsConstFn(const Expr& e) const -> bool
{
    return ConstCallee(e, true) || (e.m_UpdateBase && CallsConstFn(*e.m_UpdateBase)) ||
           std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [&](const E& arg)
                       {
                           return arg && CallsConstFn(*arg);
                       });
}
// L-7 slice 3: a const fn's checked body within the v1 subset may run at compile time
// (const_ready); anything else is E0901 naming the construct.
void Checker::ConstFnSubset(Function& f)
{
    // L-7 slice 6: a generic const fn runs per call with its type arguments; values of a
    // type parameter are not runnable (the Subset refuses them), layout queries are.
    if (const auto k_Refused = ConstEval::RefusedConstruct(
            f,
            [&](const Expr& call)
            {
                return ConstCallee(call, true);
            },
            &m_Program))
    {
        FailNonthrowing(m_S, "E0901",
                        "const fn '" + f.m_Name + "' uses " + k_Refused->second + ", which cannot run at compile time",
                        k_Refused->first);
        return;
    }
    f.m_ConstReady = true;
}
// Source names a tree calls / reads (unchecked: by spelling, shadowing over-approximates).
void Checker::Spelled(const Expr& e, std::vector<std::string>& calls, std::vector<std::string>& names)
{
    // A dotted name (`K.f`) depends on its first segment.
    (e.m_Kind == Expr::Kind::Call ? calls : names)
        .push_back(e.m_Kind == Expr::Kind::Call ? e.m_Text : e.m_Text.substr(0, e.m_Text.find('.')));
    for (const auto& arg : e.m_Args)
    {
        if (arg)
        {
            Spelled(*arg, calls, names);
        }
    }
    if (e.m_UpdateBase)
    {
        Spelled(*e.m_UpdateBase, calls, names);
    }
}
void Checker::Spelled(const Stmt& st, std::vector<std::string>& calls, std::vector<std::string>& names)
{
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
    {
        if (*e)
        {
            Spelled(**e, calls, names);
        }
    }
    for (const auto& child : st.m_Statements)
    {
        Spelled(*child, calls, names);
    }
    for (const S* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
    {
        if (*child)
        {
            Spelled(**child, calls, names);
        }
    }
}
// L-7 slice 3 review: a const fn body may read a const item that itself calls a const fn
// (`const S = sq(3); const fn g(x) { return x + S; }`), so bodies and call constants go in
// dependency order: a body after the call constants it names, a constant after every
// const fn its calls reach. What a cycle leaves keeps the old order (fns, then items).
auto Checker::ConstOrder(const std::vector<Function*>& fns) -> std::vector<std::pair<Function*, Constant*>>
{
    struct Uses
    {
        std::vector<std::string> m_Calls, m_Names;
    };
    std::unordered_map<std::string, Function*> byName;
    std::unordered_map<const Function*, Uses> fnUses;
    for (Function* f : fns)
    {
        byName[f->m_Name] = f;
        if (f->m_Body)
        {
            Spelled(*f->m_Body, fnUses[f].m_Calls, fnUses[f].m_Names);
        }
    }
    const std::vector<Constant*> k_Constants = std::exchange(m_CallConstants, {});
    std::unordered_map<const Constant*, Uses> constantUses;
    for (const Constant* c : k_Constants)
    {
        Spelled(*c->m_Expr, constantUses[c].m_Calls, constantUses[c].m_Names);
    }
    std::unordered_set<std::string> waiting(m_CallNames.begin(), m_CallNames.end());
    std::unordered_set<const Function*> placedFns;
    std::unordered_set<const Constant*> placedConstants;
    const auto k_NamesReady = [&](const Uses& uses)
    {
        return std::none_of(uses.m_Names.begin(), uses.m_Names.end(),
                            [&](const std::string& n)
                            {
                                return waiting.contains(n);
                            });
    };
    const auto k_CallsReady = [&](const Uses& uses)
    {
        std::vector<std::string> stack = uses.m_Calls;
        std::unordered_set<const Function*> seen;
        while (!stack.empty())
        {
            const auto k_Found = byName.find(stack.back());
            stack.pop_back();
            if (k_Found == byName.end() || !seen.insert(k_Found->second).second)
            {
                continue;
            }
            if (!placedFns.contains(k_Found->second))
            {
                return false;
            }
            const Uses& inner = fnUses[k_Found->second];
            stack.insert(stack.end(), inner.m_Calls.begin(), inner.m_Calls.end());
        }
        return true;
    };
    std::vector<std::pair<Function*, Constant*>> out;
    for (bool progress = true; progress;)
    {
        progress = false;
        for (Function* f : fns)
        {
            if (!placedFns.contains(f) && k_NamesReady(fnUses[f]))
            {
                out.emplace_back(f, nullptr);
                placedFns.insert(f);
                progress = true;
            }
        }
        for (Constant* c : k_Constants)
        {
            const Uses& uses = constantUses[c];
            if (!placedConstants.contains(c) && k_NamesReady(uses) && k_CallsReady(uses))
            {
                out.emplace_back(nullptr, c);
                placedConstants.insert(c);
                waiting.erase(c->m_Name);
                progress = true;
            }
        }
    }
    for (Function* f : fns)
    {
        if (!placedFns.contains(f))
        {
            out.emplace_back(f, nullptr);
        }
    }
    for (Constant* c : k_Constants)
    {
        if (!placedConstants.contains(c))
        {
            out.emplace_back(nullptr, c);
        }
    }
    return out;
}
// D690: a late const of an imported module (`d::SZ`, an item import) makes this one late
// too; imports check first (constants() and layout_constants() run deps first).
auto Checker::NamesImportedLateConstant(const Expr& e) -> bool
{
    const auto k_Selected = FindModuleMember(m_Program, m_Unit, e.m_Text);
    if (!k_Selected || k_Selected->first == &m_Module || !k_Selected->first->m_ConstantIndex)
    {
        return false;
    }
    const Constant* found = LookupConstantOrAbort(*k_Selected->first, k_Selected->second);
    return found && found->m_Late;
}
auto Checker::HoldsLayoutQuery(const Expr& e) -> bool
{
    if (LayoutQueryName(m_Program, m_Unit, e) || MetaBuiltinName(e.m_Text) == "has_hidden" ||
        (e.m_Kind == Expr::Kind::Name && (m_LateNames.contains(e.m_Text) || NamesImportedLateConstant(e))))
    {
        return true;
    }
    return (e.m_UpdateBase && HoldsLayoutQuery(*e.m_UpdateBase)) ||
           std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [&](const E& arg)
                       {
                           return arg && HoldsLayoutQuery(*arg);
                       });
}
// HX1.5 (L621): every constant fits the representation at the declaration (E0501), used
// or not (an unused `big = 300` on u8 passed before; uses check the same literal).
void Checker::CEnumRanges(const Structure& d)
{
    for (const auto& member : d.m_CEnumMembers)
    {
        auto literal = CEnumLiteral(member, member.m_Span);
        Expression(literal, d.m_Fields[0].m_Type);
        if (Aborted())
        {
            return;
        }
    }
}
auto Checker::CloneParsedExpr(const Expr& src) -> E
{
    auto copy = Agni::MakeExpr();
    copy->m_Kind = src.m_Kind;
    copy->m_Span = src.m_Span;
    copy->m_Text = src.m_Text;
    copy->m_Literal = src.m_Literal;
    copy->m_CastType = src.m_CastType;
    copy->m_TypeArgs = src.m_TypeArgs;
    copy->m_OwnerTypeArgs = src.m_OwnerTypeArgs;
    copy->m_TypeArgsOnType = src.m_TypeArgsOnType;
    copy->m_ModuleSegments = src.m_ModuleSegments;
    copy->m_TypeLevelPath = src.m_TypeLevelPath;
    copy->m_Args.reserve(src.m_Args.size());
    for (const auto& arg : src.m_Args)
    {
        copy->m_Args.push_back(arg ? CloneParsedExpr(*arg) : nullptr);
    }
    if (src.m_UpdateBase)
    {
        copy->m_UpdateBase = CloneParsedExpr(*src.m_UpdateBase);
        copy->m_UpdateBaseSpan = src.m_UpdateBaseSpan;
    }
    return copy;
}
void Checker::BackedEnumRanges(Enumeration& en)
{
    const Type& repr = *en.m_ReprType;
    const Wide k_Lo = Minimum(repr);
    const Wide k_Hi = Maximum(repr);
    Wide next = 0;
    bool overflowed = false;
    std::map<Wide, size_t> seen;
    for (size_t i = 0; i < en.m_Variants.size(); ++i)
    {
        Variant& variant = en.m_Variants[i];
        Wide val = 0;
        if (variant.m_Discriminant)
        {
            E disc = CloneParsedExpr(*variant.m_Discriminant);
            {
                const Unwind k_Restore(*this);
                m_ConstantInitializer = true;
                Expression(disc, repr);
            }
            if (Aborted())
            {
                return;
            }
            if (!disc->m_Constant)
            {
                FailNonthrowing(m_S, "E0501",
                                "enum discriminant for '" + en.m_Name + "." + variant.m_Name +
                                    "' must be a constant integer expression",
                                disc->m_Span);
                return;
            }
            val = *disc->m_Constant;
            if (val < k_Lo || val > k_Hi)
            {
                FailNonthrowing(m_S, "E0501",
                                "enum discriminant " + WideDecimal(val) + " for '" + en.m_Name + "." + variant.m_Name +
                                    "' is outside range of '" + DisplayType(repr) + "'",
                                disc->m_Span);
                return;
            }
        }
        else
        {
            if (overflowed)
            {
                FailNonthrowing(m_S, "E0501",
                                "enum discriminant for '" + en.m_Name + "." + variant.m_Name +
                                    "' overflows backing type '" + DisplayType(repr) + "'",
                                variant.m_Span);
                return;
            }
            val = next;
        }
        const auto [k_It, k_Inserted] = seen.emplace(val, i);
        if (!k_Inserted)
        {
            Diagnostic diag{
                "E0101",
                "duplicate discriminant value " + WideDecimal(val) + " for variant '" + variant.m_Name + "' in enum '" +
                    en.m_Name + "'",
                variant.m_Span,
                m_S.Locate(variant.m_Span),
            };
            diag.m_Related.push_back(
                {m_S.Locate(en.m_Variants[k_It->second].m_Span),
                 "variant '" + en.m_Variants[k_It->second].m_Name + "' already uses " + WideDecimal(val)});
            RecordStop(m_S, std::move(diag));
            return;
        }
        variant.m_DiscriminantValue = val;
        variant.m_HasDiscriminant = true;
        if (val == k_Hi)
        {
            overflowed = true;
        }
        else
        {
            next = val + 1;
            overflowed = false;
        }
    }
}
void Checker::LayoutConstants()
{
    // PF1.c: dependency order, so a late const may name one declared below it (a field
    // default naming a module const); a cycle or an unknown name falls back to module
    // order, which reports it.
    std::unordered_set<std::string> pendingNames;
    for (const Constant* c : m_LateConstants)
    {
        pendingNames.insert(c->m_Name);
    }
    std::vector<Constant*> pending = m_LateConstants;
    while (!pending.empty())
    {
        std::vector<Constant*> blocked;
        for (Constant* c : pending)
        {
            if (NamesPending(*c->m_Expr, pendingNames, c->m_Name))
            {
                blocked.push_back(c);
                continue;
            }
            CheckConstant(*c);
            if (Aborted())
            {
                return;
            }
            pendingNames.erase(c->m_Name);
        }
        if (blocked.size() == pending.size())
        {
            for (Constant* c : blocked)
            {
                CheckConstant(*c);
                if (Aborted())
                {
                    return;
                }
            }
            break;
        }
        pending = std::move(blocked);
    }
    m_LateConstants.clear();
}
auto Checker::NamesPending(const Expr& e, const std::unordered_set<std::string>& pending, const std::string& self)
    -> bool
{
    if (e.m_Kind == Expr::Kind::Name && e.m_Text != self && pending.contains(e.m_Text))
    {
        return true;
    }
    return (e.m_UpdateBase && NamesPending(*e.m_UpdateBase, pending, self)) ||
           std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [&](const E& arg)
                       {
                           return arg && NamesPending(*arg, pending, self);
                       });
}
// H4.3 (spec 12 rule 8, history.md#memory-model F): T must be Share and the initializer
// constant (E0862). Fills what lowering emits: the byte image (empty = all zero: .bss), size,
// alignment (`@layout::align` raises it) and placement (an InteriorMut inside = writable).
void Checker::StaticValue(GlobalDeclaration& g)
{
    const DeprecatedSuppressGuard k_DepGuard(FindDeprecation(g.m_Annotations).has_value());
    // R8.5: a `thread_local static` is never shared (each thread has its own copy), but no
    // thread-exit destructor runs, so its type has no cleanup.
    if (g.m_PerThread && g.m_Type.NeedsCleanup())
    {
        FailNonthrowing(m_S, "E0862",
                        "thread_local static type '" + DisplayType(g.m_Type) +
                            "' needs cleanup; no destructor runs at thread exit",
                        g.m_Span);
        return;
    }
    if (!g.m_PerThread && !MarkerType(m_Program, g.m_Type, true))
    {
        FailNonthrowing(m_S, "E0862",
                        "static type '" + DisplayType(g.m_Type) + "' is not Share" +
                            MarkerFailureTail(m_Program, g.m_Type, true) +
                            "; wrap the state in a synchronized type (`Atomic`, `Mutex`)",
                        g.m_Span);
        return;
    }
    Lowering::IrTypes types;
    std::set<std::string> open;
    const auto k_Laid = CheckedIrShape(types, m_Program, g.m_Type, open);
    if (!k_Laid)
    {
        FailNonthrowing(m_S, "E0862", "static type '" + DisplayType(g.m_Type) + "' has no fixed layout", g.m_Span);
        return;
    }
    g.m_Size = types.AllocSize(*k_Laid);
    g.m_Align = std::max<uint64_t>(types.Alignment(*k_Laid), 1);
    for (const auto& a : g.m_Annotations)
    {
        if (a.m_Space == "layout" && a.m_Name == "align" && a.m_Number)
        {
            g.m_Align = std::max<uint64_t>(g.m_Align, *a.m_Number);
        }
    }
    {
        std::unordered_set<std::string> seenInterior;
        g.m_Writable = HasInteriorMutability(m_Program, g.m_Type, seenInterior);
    }
    g.m_Image.assign(g.m_Size, '\0');
    StaticImage(g.m_Initializer, g.m_Type, 0, g);
    if (Aborted())
    {
        return;
    }
    if (std::ranges::all_of(g.m_Image,
                            [](char byte)
                            {
                                return byte == 0;
                            }))
    {
        g.m_Image.clear();
    }
}
// Returns the static aggregate form if `init` is an array / literal / optional / enum
// constructor (every sub-value folded into `g.image` at `offset`), else false.
auto Checker::StaticAggregate(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g, bool checkPrivacy)
    -> bool
{
    Lowering::IrTypes types;
    std::set<std::string> open;
    if ((init->m_Kind == Expr::Kind::ArrayLiteral || init->m_Kind == Expr::Kind::ArrayRepeat) &&
        type.m_Form == Type::Form::Array && type.m_Element && type.m_Length != Type::k_Unsized)
    {
        const auto k_Element = CheckedIrShape(types, m_Program, *type.m_Element, open);
        const uint64_t k_Width = k_Element ? types.AllocSize(*k_Element) : 0;
        if (init->m_Kind == Expr::Kind::ArrayLiteral)
        {
            if (init->m_Args.size() != type.m_Length)
            {
                FailNonthrowing(m_S, "E0102",
                                "array literal has " + std::to_string(init->m_Args.size()) + " elements; expected " +
                                    std::to_string(type.m_Length),
                                init->m_Span);
                return false;
            }
            for (size_t i = 0; i < init->m_Args.size(); ++i)
            {
                StaticImage(init->m_Args[i], *type.m_Element, offset + i * k_Width, g);
                if (Aborted())
                {
                    return false;
                }
            }
        }
        else
        {
            const LocalNames k_Locals = LocalBindingNames(m_Scopes);
            const auto k_Count = FoldLength(m_Program, m_Unit, *init->m_Count, &k_Locals);
            if (Aborted())
            {
                return false;
            }
            if (k_Count != type.m_Length)
            {
                FailNonthrowing(m_S, "E0102",
                                "repeat literal count must equal the array length " + std::to_string(type.m_Length),
                                init->m_Count->m_Span);
                return false;
            }
            StaticImage(init->m_Args[0], *type.m_Element, offset, g);
            if (Aborted())
            {
                return false;
            }
            for (uint64_t i = 1; i < type.m_Length && k_Width > 0; ++i)
            {
                std::memcpy(g.m_Image.data() + offset + i * k_Width, g.m_Image.data() + offset, k_Width);
            }
        }
        return true;
    }
    if (init->m_Kind == Expr::Kind::Null && type.m_Form == Type::Form::Optional)
    {
        return true;
    }
    if (init->m_Kind == Expr::Kind::Present && type.m_Form == Type::Form::Optional && type.m_Element &&
        !init->m_Args.empty())
    {
        if (type.NullNiche())
        {
            StaticImage(init->m_Args[0], *type.m_Element, offset, g);
            return !Aborted();
        }
        const auto k_Laid = CheckedIrShape(types, m_Program, type, open);
        if (!k_Laid)
        {
            return false;
        }
        g.m_Image[offset] = 1;
        StaticImage(init->m_Args[0], *type.m_Element, offset + RequireFieldOffset(types, *k_Laid, {1}), g);
        return !Aborted();
    }
    if (init->m_Kind == Expr::Kind::Variant && type.m_Form == Type::Form::Named && m_Program.m_Enumerations)
    {
        const auto k_Found = m_Program.m_Enumerations->find(type.m_Name);
        if (k_Found != m_Program.m_Enumerations->end() && init->m_Symbol >= 0 &&
            static_cast<size_t>(init->m_Symbol) < k_Found->second->m_Variants.size())
        {
            const auto& en = *k_Found->second;
            const size_t k_Vi = static_cast<size_t>(init->m_Symbol);
            const auto k_Laid = CheckedIrShape(types, m_Program, type, open);
            if (!k_Laid)
            {
                return false;
            }
            if (en.m_ReprType)
            {
                const uint64_t k_Width = types.AllocSize(*k_Laid);
                const Wide k_Val = en.m_Variants[k_Vi].m_HasDiscriminant ? en.m_Variants[k_Vi].m_DiscriminantValue
                                                                         : static_cast<Wide>(k_Vi);
                for (uint64_t b = 0; b < k_Width && b < 32; ++b)
                {
                    using UWide = unsigned _BitInt(256);
                    g.m_Image[offset + b] =
                        static_cast<char>(static_cast<unsigned>(static_cast<UWide>(k_Val) >> (8U * b)) & 0xFFU);
                }
                return true;
            }
            for (uint64_t b = 0; b < 4; ++b)
            {
                g.m_Image[offset + b] = static_cast<char>((static_cast<uint32_t>(k_Vi) >> (8 * b)) & 0xFFU);
            }
            const auto& fields = en.m_Variants[k_Vi].m_Fields;
            for (size_t i = 0; i < init->m_Args.size() && i < fields.size(); ++i)
            {
                StaticImage(init->m_Args[i], fields[i].m_Type,
                            offset + RequireFieldOffset(types, *k_Laid, {1 + k_Vi, i}), g);
                if (Aborted())
                {
                    return false;
                }
            }
            return true;
        }
    }
    if (type.m_Form != Type::Form::Named || init->m_Kind != Expr::Kind::Initializer)
    {
        return false;
    }
    const auto k_Found = m_Program.m_Structures->find(type.m_Name);
    if (k_Found == m_Program.m_Structures->end() || k_Found->second->m_CUnion)
    {
        return false;
    }
    const Structure& record = *k_Found->second;
    const Structure& own = record.m_InstanceOf ? *record.m_InstanceOf : record;
    const auto k_Cut = init->m_Text.find_last_of(".:");
    const std::string k_Spelled = (k_Cut == std::string::npos ? init->m_Text : init->m_Text.substr(k_Cut + 1));
    if (k_Spelled.substr(0, k_Spelled.find('<')) != own.m_Name)
    {
        return false;
    }
    const auto k_Laid = CheckedIrShape(types, m_Program, type, open);
    if (!k_Laid)
    {
        return false;
    }
    const auto k_FieldAt = [&](std::string_view name)
    {
        for (size_t i = 0; i < record.m_Fields.size(); ++i)
        {
            if (record.m_Fields[i].m_Name == name)
            {
                return i;
            }
        }
        return record.m_Fields.size();
    };
    if (init->m_UpdateBase)
    {
        if (record.m_Poisoned)
        {
            RecordPoisoned();
            return false;
        }
        const char* reason = nullptr;
        std::optional<std::unordered_set<std::string_view>> linearSeen;
        if (record.m_CUnion)
        {
            reason = "foreign-layout union";
        }
        else if (record.m_CLayout)
        {
            reason = "foreign-layout struct";
        }
        else if (Layout::PackedCap(record.m_Annotations) != 0)
        {
            reason = "packed struct";
        }
        else if (std::ranges::any_of(record.m_Fields,
                                     [](const Field& field)
                                     {
                                         return Layout::BitWidth(field) != 0;
                                     }))
        {
            reason = "bitfield struct";
        }
        else if (record.m_RefStruct || type.ContainsBorrow())
        {
            reason = "borrowed type";
        }
        else if (record.m_Linear || HoldsLinear(type, linearSeen))
        {
            reason = "linear type";
        }
        else if (record.HasDestructor())
        {
            reason = "type with a destructor";
        }
        else if (record.m_Distinct || record.m_CEnum || record.m_COpaque || record.m_Closure || record.m_AsyncFn)
        {
            reason = "not a plain struct";
        }
        else if (!type.Copyable())
        {
            reason = "non-Copy type";
        }
        if (reason)
        {
            FailNonthrowing(m_S, "E0102", std::string("this update requires a copyable record (") + reason + ")",
                            init->m_Span);
            return false;
        }
        if (checkPrivacy && own.m_ModuleName != m_Unit.m_Module.m_Name && !own.m_PublicSymbol)
        {
            FailNonthrowing(m_S, "E0111", "containing type is private to module " + own.m_ModuleName, init->m_Span);
            return false;
        }
        if (init->m_UpdateBase->m_Kind == Expr::Kind::Move)
        {
            FailNonthrowing(m_S, "E0102", "copy update base is copied and cannot be moved", init->m_UpdateBase->m_Span);
            return false;
        }
        StaticImage(init->m_UpdateBase, type, offset, g);
        if (Aborted())
        {
            return false;
        }
    }
    std::vector<bool> given(record.m_Fields.size(), false);
    for (size_t i = 0; i < init->m_FieldNames.size(); ++i)
    {
        const auto& name = init->m_FieldNames[i];
        const size_t k_At = k_FieldAt(name);
        if (k_At == record.m_Fields.size())
        {
            FailNonthrowing(m_S, "E0102", "struct '" + own.m_Name + "' has no field '" + name + "' to initialize here",
                            init->m_Args[i]->m_Span);
            return false;
        }
        if (given[k_At])
        {
            FailNonthrowing(m_S, "E0101", "duplicate field '" + name + "' in '" + own.m_Name + "' initializer",
                            init->m_Args[i]->m_Span);
            return false;
        }
        if (checkPrivacy &&
            (!record.m_Fields[k_At].m_PublicSymbol ||
             PackageHidden(m_Program, m_Unit, record.m_Fields[k_At], own.m_ModuleName)) &&
            own.m_ModuleName != m_Unit.m_Module.m_Name)
        {
            FailNonthrowing(m_S, "E0111", "field '" + name + "' of '" + own.m_Name + "' is private",
                            init->m_Args[i]->m_Span);
            return false;
        }
        given[k_At] = true;
        const uint64_t k_FieldOff = offset + RequireFieldOffset(types, *k_Laid, {k_At});
        if (init->m_UpdateBase)
        {
            const auto k_FieldIr = CheckedIrShape(types, m_Program, record.m_Fields[k_At].m_Type, open);
            const uint64_t k_FieldSize = k_FieldIr ? types.AllocSize(*k_FieldIr) : 0;
            if (k_FieldOff + k_FieldSize <= g.m_Image.size())
            {
                std::fill_n(g.m_Image.begin() + static_cast<std::ptrdiff_t>(k_FieldOff),
                            static_cast<std::ptrdiff_t>(k_FieldSize), '\0');
            }
        }
        StaticImage(init->m_Args[i], record.m_Fields[k_At].m_Type, k_FieldOff, g);
        if (Aborted())
        {
            return false;
        }
    }
    for (size_t i = 0; i < given.size(); ++i)
    {
        if (given[i])
        {
            continue;
        }
        if (init->m_UpdateBase)
        {
            if (checkPrivacy && own.m_ModuleName != m_Unit.m_Module.m_Name &&
                (!record.m_Fields[i].m_PublicSymbol ||
                 PackageHidden(m_Program, m_Unit, record.m_Fields[i], own.m_ModuleName)))
            {
                const Span k_Span = init->m_UpdateBaseSpan.m_End > init->m_UpdateBaseSpan.m_Start
                                        ? init->m_UpdateBaseSpan
                                        : init->m_Span;
                FailNonthrowing(m_S, "E0111",
                                "field '" + record.m_Fields[i].m_Name + "' is private to module " + own.m_ModuleName,
                                k_Span);
                return false;
            }
            continue;
        }
        auto value = FieldDefault(own, i, init->m_Span);
        if (Aborted())
        {
            return false;
        }
        if (value)
        { // RF1.a
            StaticImage(value, record.m_Fields[i].m_Type, offset + RequireFieldOffset(types, *k_Laid, {i}), g);
            if (Aborted())
            {
                return false;
            }
            continue;
        }
        FailNonthrowing(m_S, "E0102", "missing field '" + record.m_Fields[i].m_Name + "' in initializer", init->m_Span);
        return false;
    }
    return true;
}
// RF1.a (spec section 9): field `index` of `structure` has a default -> a Name expression
// reading its hidden constant (checked in the struct's own module), else nullptr.
auto Checker::FieldDefault(const Structure& structure, size_t index, Span span) -> E
{
    const Structure& own = structure.m_InstanceOf ? *structure.m_InstanceOf : structure;
    if (index >= own.m_Fields.size() || !own.m_Fields[index].m_HasDefault)
    {
        return nullptr;
    }
    const auto k_Name = DefaultConstantName(own.m_Name, own.m_Fields[index].m_Name);
    for (const auto& candidate : m_Program.m_Units)
    {
        if (candidate->m_Module.m_Name != own.m_ModuleName)
        {
            continue;
        }
        const Constant* found = LookupConstantOrAbort(candidate->m_Module, k_Name);
        if (!found)
        {
            return nullptr;
        }
        if (found->m_Poisoned)
        {
            RecordPoisoned();
            return nullptr;
        }
        NoteConstModuleUse(&candidate->m_Module);
        auto e = MakeExpr();
        e->m_Kind = Expr::Kind::Name;
        e->m_Text = k_Name;
        e->m_Span = span;
        if (StaticViewLiteral(*found))
        {
            ViewConstantUse(*e, *found); // `name: StringView = "x"` in a ref struct
            return e;
        }
        if (CompositeConstant(*found))
        {
            return CompositeUse(*found->m_Expr, span); // PF1.c: `m: f32[4] = [0.0; 4]`
        }
        e->m_Type = found->m_Type;
        e->m_Symbol = found->m_Symbol;
        e->m_Constant = found->m_Expr->m_Constant;
        e->m_FloatingConstant = found->m_Expr->m_FloatingConstant;
        e->m_LinkName = found->m_LinkName;
        e->m_IsPlace = true;
        return e;
    }
    return nullptr;
}
// RF1.c (D1029): a use of a static view constant becomes its literal (a static-text loan in
// the borrow checker, the shared text global in lowering).
void Checker::ViewConstantUse(Expr& e, const Constant& c)
{
    const Expr& literal = *c.m_Expr;
    e.m_Kind = Expr::Kind::Integer;
    e.m_Literal = literal.m_Literal;
    e.m_Text = literal.m_Text;
    e.m_Args.clear();
    if (literal.m_Literal == Expr::Literal::DirEntries)
    {
        e.m_Args.reserve(literal.m_Args.size());
        for (const auto& arg : literal.m_Args)
        {
            e.m_Args.push_back(CloneConstantExpr(*arg, e.m_Span));
        }
    }
    e.m_EmbedPending = literal.m_EmbedPending;
    e.m_Type = c.m_Type;
    e.m_ModuleSegments = 0;
    e.m_Symbol = -1;
    e.m_LinkName.Clear();
    e.m_Constant.Reset();
    e.m_FloatingConstant.reset();
    e.m_IsPlace = false;
    e.m_MutablePlace = false;
}
// PF1.c (P-007): the first element of a checked composite constant that is not a folded
// scalar, `none` or a nested array / struct / enum literal of them; nullptr = all constant.
auto Checker::NonConstantElement(const Expr& e) -> const Expr*
{
    if (e.m_Constant || e.m_FloatingConstant || e.m_Kind == Expr::Kind::Null ||
        (e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Text && e.m_Type.StringView()))
    {
        return nullptr;
    }
    switch (e.m_Kind)
    {
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Initializer:
    case Expr::Kind::Variant:
    case Expr::Kind::Present:
        for (const auto& arg : e.m_Args)
        {
            if (!arg)
            {
                return &e;
            }
            if (const Expr* bad = NonConstantElement(*arg))
            {
                return bad;
            }
        }
        if (e.m_UpdateBase)
        {
            if (const Expr* bad = NonConstantElement(*e.m_UpdateBase))
            {
                return bad;
            }
        }
        return nullptr;
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Name:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Member:
    case Expr::Kind::Null:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Dereference:
    case Expr::Kind::Move:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        return &e;
    }
}
// PF1.c: a use of a composite constant = a fresh copy of its checked tree at `span`. Scalar
// leaves become bare folded literals (no symbol, no link name), so the copy refers to
// nothing of the defining module and reads the same in any function or module.
auto Checker::CompositeUse(const Expr& e, Span span) const -> E
{
    return CloneConstant(e, span);
}
// L-7 slice 4b: a const fn's result value of `type` as a checked composite constant tree
// (ArrayLiteral / Initializer over folded leaves, the PF1.c form). A part the Machine
// cannot express (an enum, a missing field) becomes a bare Name non_constant_element names.
auto Checker::ConstantTree(const ConstEval::Value& v, const Type& type, Span span) -> E
{
    auto e = MakeExpr();
    e->m_Span = span;
    e->m_Type = type;
    const auto k_LeafBad = [&]
    {
        e->m_Kind = Expr::Kind::Name;
        return std::move(e);
    };
    if (type.m_Form == Type::Form::Named && type.Character())
    {
        e->m_Kind = Expr::Kind::Integer;
        e->m_Literal = Expr::Literal::Char;
        e->m_Constant = v.m_Bits;
        e->m_Text = WideDecimal(v.m_Bits);
        return e;
    }
    if (type.m_Form == Type::Form::Named && type.StringView() && v.m_Text)
    {
        e->m_Kind = Expr::Kind::Integer;
        e->m_Literal = Expr::Literal::Text;
        e->m_Text = *v.m_Text;
        return e;
    }
    if (type.m_Form == Type::Form::Named && (type.Integer() || type.m_Name == "bool"))
    {
        e->m_Kind = type.m_Name == "bool" ? Expr::Kind::Boolean : Expr::Kind::Integer;
        e->m_Literal = Expr::Literal::Number;
        e->m_Constant = v.m_Bits;
        e->m_Text =
            type.m_Name == "bool" ? (v.m_Bits != 0 ? "true" : "false") : WideDecimal(v.m_Bits); // u64 / i128 / u128 too
        return e;
    }
    if (type.m_Form == Type::Form::Named && type.Floating())
    {
        e->m_Kind = Expr::Kind::Float;
        e->m_Literal = Expr::Literal::Number;
        e->m_FloatingConstant = ConstEval::FloatValue(v.m_Bits);
        e->m_Text = std::to_string(*e->m_FloatingConstant);
        return e;
    }
    if (type.m_Form == Type::Form::Optional && type.m_Element)
    {
        if (v.m_Bits == 0)
        {
            e->m_Kind = Expr::Kind::Null;
            return e;
        }
        if (v.m_Parts.size() != 1)
        {
            return k_LeafBad();
        }
        e->m_Kind = Expr::Kind::Present;
        e->m_Args.push_back(ConstantTree(v.m_Parts[0], *type.m_Element, span));
        return e;
    }
    if (type.m_Form == Type::Form::Array && type.m_Element)
    {
        if (v.m_Parts.size() != type.m_Length)
        {
            return k_LeafBad();
        }
        e->m_Kind = Expr::Kind::ArrayLiteral;
        for (const auto& part : v.m_Parts)
        {
            e->m_Args.push_back(ConstantTree(part, *type.m_Element, span));
        }
        return e;
    }
    // RF2.d.6 (D1098): an enum value (tag in bits, payload fields in parts) is a Variant.
    if (type.m_Form == Type::Form::Named)
    {
        if (const auto k_Enumeration = m_Program.m_Enumerations->find(type.m_Name);
            k_Enumeration != m_Program.m_Enumerations->end())
        {
            const auto& variants = k_Enumeration->second->m_Variants;
            if (v.m_Bits < 0 || v.m_Bits >= static_cast<Wide>(variants.size()))
            {
                return k_LeafBad();
            }
            const Variant& variant = variants[static_cast<size_t>(v.m_Bits)];
            if (v.m_Parts.size() != variant.m_Fields.size())
            {
                return k_LeafBad();
            }
            e->m_Kind = Expr::Kind::Variant;
            e->m_Symbol = static_cast<int>(v.m_Bits);
            e->m_Text = type.m_Name.Str() + "." + variant.m_Name;
            for (size_t i = 0; i < v.m_Parts.size(); ++i)
            {
                e->m_FieldNames.push_back(variant.m_Fields[i].m_Name);
                e->m_FieldIndices.push_back(i);
                e->m_Args.push_back(ConstantTree(v.m_Parts[i], variant.m_Fields[i].m_Type, span));
            }
            return e;
        }
    }
    const auto k_Found =
        type.m_Form == Type::Form::Named ? m_Program.m_Structures->find(type.m_Name) : m_Program.m_Structures->end();
    if (k_Found == m_Program.m_Structures->end() || k_Found->second->m_CUnion ||
        v.m_Parts.size() != k_Found->second->m_Fields.size())
    {
        return k_LeafBad();
    }
    e->m_Kind = Expr::Kind::Initializer;
    e->m_Text = type.m_Name.Str();
    for (size_t i = 0; i < v.m_Parts.size(); ++i)
    {
        const Field& f = k_Found->second->m_Fields[i];
        e->m_FieldNames.push_back(f.m_Name);
        e->m_FieldIndices.push_back(i);
        e->m_Args.push_back(ConstantTree(v.m_Parts[i], f.m_Type, span));
    }
    return e;
}
void Checker::StaticConstValue(const ConstEval::Value& v, const Type& type, uint64_t offset, GlobalDeclaration& g,
                               Span span)
{
    Lowering::IrTypes types;
    std::set<std::string> open;
    const auto k_Laid = CheckedIrShape(types, m_Program, type, open);
    if (!k_Laid)
    {
        FailNonthrowing(m_S, "E0862", "static type '" + DisplayType(type) + "' has no fixed layout", span);
        return;
    }
    const uint64_t k_Width = types.AllocSize(*k_Laid);
    if (offset + k_Width > g.m_Image.size())
    {
        FailNonthrowing(m_S, "E0862", "static initializer does not fit its type", span);
        return;
    }
    if (type.m_Form == Type::Form::Named && (type.Integer() || type.Character() || type.m_Name == "bool"))
    {
        for (uint64_t b = 0; b < k_Width && b < 32; ++b)
        {
            using UWide = unsigned _BitInt(256);
            g.m_Image[offset + b] =
                static_cast<char>(static_cast<unsigned>(static_cast<UWide>(v.m_Bits) >> (8U * b)) & 0xFFU);
        }
        return;
    }
    if (type.m_Form == Type::Form::Named && type.Floating())
    {
        if (k_Width == 4)
        {
            const auto k_Narrow = static_cast<float>(ConstEval::FloatValue(v.m_Bits));
            std::memcpy(g.m_Image.data() + offset, &k_Narrow, sizeof k_Narrow);
        }
        else if (k_Width == 8)
        {
            const double k_Wide = ConstEval::FloatValue(v.m_Bits);
            std::memcpy(g.m_Image.data() + offset, &k_Wide, sizeof k_Wide);
        }
        return;
    }
    if ((type.Pointer() || type.FnPointer()) && v.m_Bits == 0)
    {
        return;
    }
    if (type.m_Form == Type::Form::Optional && type.m_Element)
    {
        if (v.m_Bits == 0)
        {
            return;
        }
        if (v.m_Parts.size() == 1)
        {
            if (!type.NullNiche())
            {
                g.m_Image[offset] = 1;
            }
            const uint64_t k_PayloadOff = type.NullNiche() ? 0 : RequireFieldOffset(types, *k_Laid, {1});
            StaticConstValue(v.m_Parts[0], *type.m_Element, offset + k_PayloadOff, g, span);
            return;
        }
    }
    if (type.m_Form == Type::Form::Array && type.m_Element && type.m_Length != Type::k_Unsized)
    {
        const auto k_Elem = CheckedIrShape(types, m_Program, *type.m_Element, open);
        const uint64_t k_ElemWidth = k_Elem ? types.AllocSize(*k_Elem) : 0;
        for (size_t i = 0; i < v.m_Parts.size() && i < type.m_Length; ++i)
        {
            StaticConstValue(v.m_Parts[i], *type.m_Element, offset + i * k_ElemWidth, g, span);
            if (Aborted())
            {
                return;
            }
        }
        return;
    }
    if (type.m_Form == Type::Form::Named && m_Program.m_Enumerations)
    {
        if (const auto k_Found = m_Program.m_Enumerations->find(type.m_Name);
            k_Found != m_Program.m_Enumerations->end() && v.m_Bits >= 0 &&
            static_cast<size_t>(v.m_Bits) < k_Found->second->m_Variants.size())
        {
            const auto& en = *k_Found->second;
            const size_t k_Vi = static_cast<size_t>(v.m_Bits);
            if (en.m_ReprType)
            {
                const Wide k_Val = en.m_Variants[k_Vi].m_HasDiscriminant ? en.m_Variants[k_Vi].m_DiscriminantValue
                                                                         : static_cast<Wide>(k_Vi);
                for (uint64_t b = 0; b < k_Width && b < 32; ++b)
                {
                    using UWide = unsigned _BitInt(256);
                    g.m_Image[offset + b] =
                        static_cast<char>(static_cast<unsigned>(static_cast<UWide>(k_Val) >> (8U * b)) & 0xFFU);
                }
                return;
            }
            for (uint64_t b = 0; b < 4; ++b)
            {
                g.m_Image[offset + b] = static_cast<char>((static_cast<uint32_t>(k_Vi) >> (8 * b)) & 0xFFU);
            }
            const auto& fields = en.m_Variants[k_Vi].m_Fields;
            for (size_t i = 0; i < v.m_Parts.size() && i < fields.size(); ++i)
            {
                StaticConstValue(v.m_Parts[i], fields[i].m_Type,
                                 offset + RequireFieldOffset(types, *k_Laid, {1 + k_Vi, i}), g, span);
                if (Aborted())
                {
                    return;
                }
            }
            return;
        }
    }
    if (type.m_Form == Type::Form::Named && m_Program.m_Structures)
    {
        if (const auto k_Found = m_Program.m_Structures->find(type.m_Name);
            k_Found != m_Program.m_Structures->end() && !k_Found->second->m_CUnion &&
            v.m_Parts.size() == k_Found->second->m_Fields.size())
        {
            const auto& fields = k_Found->second->m_Fields;
            for (size_t i = 0; i < fields.size(); ++i)
            {
                StaticConstValue(v.m_Parts[i], fields[i].m_Type, offset + RequireFieldOffset(types, *k_Laid, {i}), g,
                                 span);
                if (Aborted())
                {
                    return;
                }
            }
            return;
        }
    }
    FailNonthrowing(m_S, "E0862", "static initializer: a `const fn` result holds a value no constant can", span);
}
// Writes the constant `init` of `type` into `g.image` at `offset`, evaluating literals,
// composite constants, and checked `const fn` initializers uniformly via `const_eval`.
void Checker::StaticImage(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g)
{
    if (StaticAggregate(init, type, offset, g) || Aborted())
    {
        return;
    }
    if (init->m_Kind == Expr::Kind::Call)
    {
        const struct RepeatGuard
        {
            bool& m_Flag;
            bool m_Saved;
            ~RepeatGuard()
            {
                m_Flag = m_Saved;
            }
        } k_RepeatGuard{m_RepeatInStaticOrConst, m_RepeatInStaticOrConst};
        m_RepeatInStaticOrConst = true;
        Expression(init, type);
        m_RepeatInStaticOrConst = k_RepeatGuard.m_Saved;
        if (Aborted())
        {
            return;
        }
        if (CallsConstFn(*init))
        {
            auto hooks = ConstGenerics();
            hooks.m_AllowUninitRaw = true;
            const auto k_Outcome = ConstEval::Expression(
                *init,
                [&](const Expr& call)
                {
                    return ConstCallee(call, false);
                },
                &hooks);
            if (!k_Outcome.m_Error.empty())
            {
                FailNonthrowing(m_S, "E0835", "static initializer: " + k_Outcome.m_Error,
                                k_Outcome.m_At.m_End > k_Outcome.m_At.m_Start ? k_Outcome.m_At : init->m_Span);
                return;
            }
            if (k_Outcome.m_Full)
            {
                StaticConstValue(*k_Outcome.m_Full, type, offset, g, init->m_Span);
                return;
            }
            if (k_Outcome.m_Value)
            {
                StaticConstValue(ConstEval::Value{*k_Outcome.m_Value}, type, offset, g, init->m_Span);
                return;
            }
        }
        FailNonthrowing(m_S, "E0862",
                        "static initializer is not constant; use literals, const items, or `const fn` "
                        "calls",
                        init->m_Span);
        return;
    }
    if (CompositeValue(*init))
    {
        FailNonthrowing(m_S, "E0901",
                        "this static initializer is not implemented yet; use scalars, const items, "
                        "struct / array literals of them, or a `const fn` constructor",
                        init->m_Span);
        return;
    }
    m_ConstantInitializer = true;
    Expression(init, type);
    m_ConstantInitializer = false;
    if (Aborted())
    {
        return;
    }
    if (StaticAggregate(init, type, offset, g, false) || Aborted())
    {
        return;
    }
    if (init->m_Kind == Expr::Kind::Null && type.NullNiche())
    {
        return; // H4.2c: a niche None is one null (all-zero) word
    }
    Lowering::IrTypes types;
    std::set<std::string> open;
    const auto k_Laid = CheckedIrShape(types, m_Program, type, open);
    const uint64_t k_Width = k_Laid ? types.AllocSize(*k_Laid) : 0;
    if (offset + k_Width > g.m_Image.size())
    {
        FailNonthrowing(m_S, "E0862", "static initializer does not fit its type", init->m_Span);
        return;
    }
    if (init->m_Constant)
    {
        const Wide k_Value = *init->m_Constant;
        for (uint64_t i = 0; i < k_Width && i < 32; ++i)
        {
            using UWide = unsigned _BitInt(256);
            g.m_Image[offset + i] =
                static_cast<char>(static_cast<unsigned>(static_cast<UWide>(k_Value) >> (8U * i)) & 0xFFU);
        }
    }
    else if (init->m_FloatingConstant)
    {
        const double k_Value = *init->m_FloatingConstant;
        if (k_Width == 4)
        {
            const auto k_Narrow = static_cast<float>(k_Value);
            std::memcpy(g.m_Image.data() + offset, &k_Narrow, sizeof k_Narrow);
        }
        else if (k_Width == 8)
        {
            std::memcpy(g.m_Image.data() + offset, &k_Value, sizeof k_Value);
        }
    }
    else
    {
        FailNonthrowing(m_S, "E0862",
                        "static initializer is not constant; use literals, const items, or `const fn` "
                        "calls",
                        init->m_Span);
        return;
    }
}
void Checker::EvaluateConstant(Constant& c)
{
    Annotations::DeprecationInfo depInfo;
    const bool k_SelfDep = m_Unit.m_Source && Annotations::ParseLeadingDeprecation(
                                                  m_Unit.m_Source->m_Text, c.m_Span.m_Start, c.m_Span.m_End, depInfo);
    const DeprecatedSuppressGuard k_DepGuard(k_SelfDep);
    if (m_Functions.contains(c.m_Name))
    {
        FailNonthrowing(m_S, "E0101", "constant conflicts with function '" + c.m_Name + "'", c.m_Span);
        return;
    }
    c.m_Type = ResolveType(m_Program, m_Unit, c.m_Type, c.m_Span);
    if (Aborted())
    {
        return;
    }
    if (StaticViewLiteral(c))
    {
        // RF1.c (D1029): static read-only data; each use is the literal itself.
        m_ConstantInitializer = true;
        Expression(c.m_Expr, c.m_Type);
        m_ConstantInitializer = false;
        if (Aborted())
        {
            return;
        }
        if (c.m_Expr->m_Type != c.m_Type)
        {
            FailNonthrowing(m_S, "E0102",
                            "constant '" + c.m_Name + "' has type `" + DisplayType(c.m_Type) +
                                "` but its literal is `" + DisplayType(c.m_Expr->m_Type) + "`",
                            c.m_Expr->m_Span);
            return;
        }
        c.m_Symbol = m_Symbols.Bind(c.m_Name, c.m_Type, false, c.m_Span);
        m_Symbols.RecordConstant(c);
        m_Scopes.Current()[c.m_Name].m_LinkName = c.m_LinkName;
        m_Scopes.Current()[c.m_Name].m_View = &c;
        return;
    }
    const bool k_OptionalNullFieldDefault =
        c.m_Late && c.m_Name.starts_with("$default$") && c.m_Type.m_Form == Type::Form::Optional && c.m_Expr &&
        c.m_Expr->m_Kind == Expr::Kind::Null && !c.m_Expr->m_Constant && !c.m_Expr->m_FloatingConstant;
    const auto k_StaticTextType = [](const auto& self, const Type& t) -> bool
    {
        if ((t.m_Form == Type::Form::Array || t.m_Form == Type::Form::Optional) && t.m_Element)
        {
            return self(self, *t.m_Element);
        }
        return !t.ContainsBorrow() || t.StringView();
    };
    const bool k_StaticTextComposite =
        c.m_Late && (CompositeConstant(c) || c.m_Expr->m_Kind == Expr::Kind::Name) &&
        (c.m_Type.m_Form == Type::Form::Array || c.m_Type.m_Form == Type::Form::Optional ||
         (c.m_Type.m_Form == Type::Form::Named && c.m_Type.Bits() == 0)) &&
        k_StaticTextType(k_StaticTextType, c.m_Type);
    if (!k_StaticTextComposite && !k_OptionalNullFieldDefault && c.m_Type.ContainsRefStruct())
    {
        auto diagnostic = DiagnosticRules::Error(
            m_S, DiagnosticRules::k_StorageGlobalRefStruct, c.m_Span,
            "a ref struct cannot be stored in a global" + BorrowedInstanceNote(m_Program, c.m_Type), "declare-global",
            "Store an owned value and borrow it locally when needed.");
        if (diagnostic.m_Facts)
        {
            diagnostic.m_Facts->m_Place = c.m_Name;
        }
        RecordStop(m_S, std::move(diagnostic));
        return;
    }
    else if (!k_StaticTextComposite && !k_OptionalNullFieldDefault && c.m_Type.ContainsBorrow())
    {
        auto diagnostic = DiagnosticRules::Error(m_S, DiagnosticRules::k_StorageGlobalBorrow, c.m_Span,
                                                 "borrowed references cannot be stored in globals", "declare-global",
                                                 "Store an owned value and borrow it locally when needed.");
        if (diagnostic.m_Facts)
        {
            diagnostic.m_Facts->m_Place = c.m_Name;
        }
        RecordStop(m_S, std::move(diagnostic));
        return;
    }
    // PF1.c (P-007): an array / struct literal of constants, checked late (struct fields
    // resolved); each use is a copy of the checked tree (composite_use).
    if (c.m_Late && (CompositeConstant(c) || c.m_Expr->m_Kind == Expr::Kind::Name) &&
        (c.m_Type.m_Form == Type::Form::Array || c.m_Type.m_Form == Type::Form::Optional ||
         (c.m_Type.m_Form == Type::Form::Named && c.m_Type.Bits() == 0)))
    {
        m_ConstantInitializer = true;
        Expression(c.m_Expr, c.m_Type);
        m_ConstantInitializer = false;
        if (Aborted())
        {
            return;
        }
        if (!CompositeConstant(c))
        { // `const B: S = A` with A no composite constant
            FailNonthrowing(m_S, "E0901",
                            "constant requires a scalar constant expression; a composite constant "
                            "needs an array / struct literal",
                            c.m_Span);
            return;
        }
        if (const Expr* bad = NonConstantElement(*c.m_Expr))
        {
            FailNonthrowing(m_S, "E0901",
                            "composite constant element is not a constant; use literals, const "
                            "items and array / struct literals of them",
                            bad->m_Span);
            return;
        }
        c.m_Symbol = m_Symbols.Bind(c.m_Name, c.m_Type, false, c.m_Span);
        m_Symbols.RecordConstant(c);
        m_Scopes.Current()[c.m_Name].m_LinkName = c.m_LinkName;
        m_Scopes.Current()[c.m_Name].m_Composite = &c;
        return;
    }
    // L-7 slice 4b: a struct / array constant a const fn computes becomes the same checked
    // literal tree a PF1.c composite constant holds (each use copies it, importers too).
    if (m_CallNames.contains(c.m_Name) &&
        (c.m_Type.m_Form == Type::Form::Array || c.m_Type.m_Form == Type::Form::Optional ||
         (c.m_Type.m_Form == Type::Form::Named && c.m_Type.Bits() == 0)))
    {
        Expression(c.m_Expr, c.m_Type);
        if (Aborted())
        {
            return;
        }
        const auto k_Hooks = ConstGenerics();
        const auto k_Outcome = ConstEval::Expression(
            *c.m_Expr,
            [&](const Expr& call)
            {
                return ConstCallee(call, false);
            },
            &k_Hooks);
        if (!k_Outcome.m_Error.empty())
        {
            FailNonthrowing(m_S, "E0835", "constant '" + c.m_Name + "': " + k_Outcome.m_Error,
                            k_Outcome.m_At.m_End > k_Outcome.m_At.m_Start ? k_Outcome.m_At : c.m_Expr->m_Span);
            return;
        }
        if (!k_Outcome.m_Full)
        {
            FailNonthrowing(m_S, "E0901",
                            "constant '" + c.m_Name +
                                "': a const fn result holds a value no constant "
                                "can (scalars, structs and arrays of them)",
                            c.m_Expr->m_Span);
            return;
        }
        c.m_Expr = ConstantTree(*k_Outcome.m_Full, c.m_Type, c.m_Expr->m_Span);
        if (const Expr* bad = NonConstantElement(*c.m_Expr))
        {
            FailNonthrowing(m_S, "E0901",
                            "constant '" + c.m_Name +
                                "': a const fn result holds a value no constant "
                                "can (scalars, structs and arrays of them)",
                            bad->m_Span);
            return;
        }
        c.m_Symbol = m_Symbols.Bind(c.m_Name, c.m_Type, false, c.m_Span);
        m_Symbols.RecordConstant(c);
        m_Scopes.Current()[c.m_Name].m_LinkName = c.m_LinkName;
        m_Scopes.Current()[c.m_Name].m_Composite = &c;
        return;
    }
    // Other composite values (a heap `new`, a literal inside a scalar expression) stay
    // unsupported in constants.
    if (c.m_Type.m_Form != Type::Form::Named || c.m_Type.Bits() == 0 ||
        (CompositeValue(*c.m_Expr) && !HoldsLayoutQuery(*c.m_Expr) && !m_CallNames.contains(c.m_Name)))
    { // L-7 s4b: `sum([1, 2])` runs in the Machine
        FailNonthrowing(m_S, "E0901",
                        "constant requires a scalar constant expression; composite constants are "
                        "not implemented",
                        c.m_Span);
        return;
    }
    // L-7 slice 3: an initializer calling a const fn checks as ordinary code (its calls
    // resolve), then the interpreter runs it.
    const bool k_Calls = m_CallNames.contains(c.m_Name);
    m_ConstantInitializer = !k_Calls;
    Expression(c.m_Expr, c.m_Type);
    m_ConstantInitializer = false;
    if (Aborted())
    {
        return;
    }
    if (k_Calls)
    {
        RunConstCalls(c.m_Expr, "constant '" + c.m_Name + "'", true);
        if (Aborted())
        {
            return;
        }
    }
    if (!c.m_Expr->m_Constant && !c.m_Expr->m_FloatingConstant)
    {
        FailNonthrowing(m_S, "E0901",
                        "constant requires a scalar constant expression; function evaluation is not "
                        "implemented",
                        c.m_Span);
        return;
    }
    c.m_Symbol =
        m_Symbols.Bind(c.m_Name, c.m_Type, false, c.m_Span, c.m_Expr->m_Constant, c.m_Expr->m_FloatingConstant);
    m_Symbols.RecordConstant(c);
    m_Scopes.Current()[c.m_Name].m_LinkName = c.m_LinkName;
}

} // namespace Agni
