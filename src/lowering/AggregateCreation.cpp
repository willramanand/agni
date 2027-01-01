#include "ir/Reflection.hpp"
#include "lowering/Backend.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Type.hpp"
#include "model/TypeIdentity.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
auto Backend::Memory(const Type& type) const -> bool
{
    if (type.m_Form == Type::Form::Array)
    {
        return type.m_Length != Type::k_Unsized;
    }
    if (type.NullNiche())
    {
        return false; // H4.2c (D889): one pointer word, an SSA value like `T*`
    }
    if (type.m_Form == Type::Form::Optional || type.m_Form == Type::Form::Result)
    {
        return true;
    }
    return type.m_Form == Type::Form::Named && m_MemoryNames.contains(type.m_Name.Str());
}
// Writes `e`'s value into `dest`, which nothing else can reach until the consumer marks it live.
void Backend::Into(const Expr& e, const Addr& dest)
{
    if (HasFailure())
    {
        return;
    }
    const ValueScope k_ValueScope(m_RawPlace); // H2.4a nit: a value is never a `&raw` operand
    const DebugRestore k_At(*this, e.m_Span.m_Start);
    if (!Memory(e.m_Type))
    {
        const auto k_Value = Expression(e);
        BitRange(k_Value, dest, e.m_Span);
        m_Fn.Store(k_Value, dest);
    }
    else if (e.m_IsPlace || e.m_Type.NeedsCleanup())
    {
        Copy(dest, View(e));
    }
    else
    {
        Construct(e, dest);
    }
}
// Whether `init` is all-zero bits. +0.0 is; -0.0 (0x8000...) is not and keeps its global.
static auto ZeroBits(const Init& init) -> bool
{
    static const auto k_PositiveZero = FloatingBits(0.0);
    switch (init.m_Kind)
    {
    case Init::Kind::Zero:
        return true;
    case Init::Kind::Integer:
        return init.m_Text == "0";
    case Init::Kind::Floating:
        return init.m_Text == k_PositiveZero;
    case Init::Kind::Bytes:
    case Init::Kind::Array:
    case Init::Kind::Address:
    case Init::Kind::Struct:
        return false;
    }
    return false;
}
// The global initializer of a literal built only from compile-time scalars.
auto Backend::ConstantInit(const Expr& e) -> std::optional<Init>
{
    if (e.m_Constant)
    {
        return Init::Integer(WideDecimal(*e.m_Constant));
    }
    if (e.m_FloatingConstant)
    {
        return Init::Floating(FloatingBits(*e.m_FloatingConstant));
    }
    if (e.m_Kind == Expr::Kind::ArrayRepeat)
    {
        // Only an all-zero repeat is constant: spelling out N elements would make the IR
        // grow with N.
        auto element = ConstantInit(*e.m_Args[0]);
        if (element && ZeroBits(*element))
        {
            return Init::Zero();
        }
        return std::nullopt;
    }
    if (e.m_Kind != Expr::Kind::ArrayLiteral)
    {
        return std::nullopt;
    }
    if (e.m_Args.empty())
    {
        return Init::Zero();
    }
    std::vector<Init> elements;
    elements.reserve(e.m_Args.size());
    bool allZero = true;
    for (const auto& arg : e.m_Args)
    {
        auto element = ConstantInit(*arg);
        if (!element)
        {
            return std::nullopt;
        }
        allZero = allZero && ZeroBits(*element);
        elements.push_back(std::move(*element));
    }
    // An all-zero literal is a memset, not a global as large as the value.
    if (allZero)
    {
        return Init::Zero();
    }
    // Init has no vector representation; fall back to per-lane stores for nonzero SIMD literals.
    if (e.m_Type.Simd())
    {
        return std::nullopt;
    }
    return Init::Array(Ir(*e.m_Type.m_Element), std::move(elements));
}
// UA-11: constant initializer for evaluated annotation values placed in static .rodata tables.
auto Backend::ConstAnnotationInit(const Expr& e) -> std::optional<Init>
{
    if (e.m_Type.StringView() && e.m_Kind == Expr::Kind::Integer)
    {
        const auto k_SvIr = Ir(e.m_Type);
        const auto k_SliceIr = m_Types.Fields(k_SvIr)->at(0);
        const auto k_Sym = TextGlobalName(e.m_Text);
        return Init::Record(
            k_SvIr, {Init::Record(k_SliceIr, {Init::Address(k_Sym), Init::Integer(std::to_string(e.m_Text.size()))})});
    }
    if (e.m_Constant)
    {
        return Init::Integer(WideDecimal(*e.m_Constant));
    }
    if (e.m_FloatingConstant)
    {
        return Init::Floating(FloatingBits(*e.m_FloatingConstant));
    }
    if (e.m_Kind == Expr::Kind::Variant)
    {
        if (e.m_Symbol < 0)
        {
            return std::nullopt;
        }
        if (e.m_Type.m_Form == Type::Form::Named && m_Program.m_Enumerations)
        {
            if (const auto k_En = m_Program.m_Enumerations->find(e.m_Type.m_Name);
                k_En != m_Program.m_Enumerations->end() && k_En->second->HasBackingInt())
            {
                const auto& var = k_En->second->m_Variants.at(static_cast<size_t>(e.m_Symbol));
                return Init::Integer(WideDecimal(var.m_DiscriminantValue));
            }
        }
        const auto k_EnumIr = Ir(e.m_Type);
        const auto* irFields = m_Types.Fields(k_EnumIr);
        if (!irFields || irFields->empty())
        {
            return std::nullopt;
        }
        std::vector<Init> parts(irFields->size(), Init::Zero());
        parts[0] = Init::Integer(std::to_string(e.m_Symbol));
        return Init::Record(k_EnumIr, std::move(parts));
    }
    if (e.m_Kind == Expr::Kind::ArrayLiteral)
    {
        if (e.m_Args.empty())
        {
            return Init::Zero();
        }
        std::vector<Init> elements;
        elements.reserve(e.m_Args.size());
        for (const auto& arg : e.m_Args)
        {
            auto el = ConstAnnotationInit(*arg);
            if (!el)
            {
                return std::nullopt;
            }
            elements.push_back(std::move(*el));
        }
        return Init::Array(Ir(*e.m_Type.m_Element), std::move(elements));
    }
    if (e.m_Kind == Expr::Kind::Initializer)
    {
        if (e.m_UpdateBase)
        {
            return std::nullopt;
        }
        const auto k_StIr = Ir(e.m_Type);
        const auto* irFields = m_Types.Fields(k_StIr);
        if (!irFields)
        {
            return std::nullopt;
        }
        if (irFields->empty())
        {
            return Init::Zero();
        }
        std::vector<Init> parts(irFields->size(), Init::Zero());
        for (size_t i = 0; i < e.m_Args.size(); ++i)
        {
            auto val = ConstAnnotationInit(*e.m_Args[i]);
            if (!val)
            {
                return std::nullopt;
            }
            const size_t k_Logical = i < e.m_FieldIndices.size() ? e.m_FieldIndices[i] : i;
            parts[m_Types.Physical(k_StIr, k_Logical)] = std::move(*val);
        }
        return Init::Record(k_StIr, std::move(parts));
    }
    return std::nullopt;
}
auto Backend::ArrayConstant(const Expr& e) -> std::optional<Addr>
{
    if (e.m_Kind != Expr::Kind::ArrayLiteral || e.m_Args.empty())
    {
        return std::nullopt;
    }
    auto constant = ConstantInit(e);
    if (!constant || constant->m_Kind == Init::Kind::Zero)
    {
        return std::nullopt;
    }
    const auto k_Text = Ty(e.m_Type) + ' ' + InitText(m_Types, Ir(e.m_Type), *constant);
    auto found = m_ArrayConstants.find(k_Text);
    if (found == m_ArrayConstants.end())
    {
        const auto k_Name = "@.array." + std::to_string(m_ArrayConstants.size());
        const auto k_Global = m_Module.Global(k_Name, "private unnamed_addr constant", Ir(e.m_Type), *constant);
        found = m_ArrayConstants.emplace(k_Text, k_Global).first;
    }
    return found->second;
}
// Builds the memory-typed rvalue `e` in the fresh slot `dest`.
void Backend::Construct(const Expr& e, const Addr& dest)
{
    if (e.m_Type.StringView() && e.m_Kind == Expr::Kind::Integer)
    {
        // D780: a text literal's StringView holds the static text's {ptr, len} as field 0.
        m_Fn.Store(TextView(e.m_Text), m_Fn.Field(dest, 0));
        return;
    }
    if (e.m_Type.CString() && e.m_Kind == Expr::Kind::Integer)
    {
        // SA.5: a `c"..."` / `w"..."` literal's CStr / WStr holds the NUL-terminated global's
        // {ptr, len without the NUL} as field 0.
        m_Fn.Store(e.m_Literal == Expr::Literal::WText ? WideTextView(e.m_Text) : TextView(e.m_Text),
                   m_Fn.Field(dest, 0));
        return;
    }
    if (e.m_Type.StringView() && e.m_Kind == Expr::Kind::Cast && e.m_Args[0]->m_Type.Slice())
    {
        // D556 `StringView.from_utf8_unchecked` / a text slice: the bytes become field 0.
        m_Fn.Store(Expression(*e.m_Args[0]), m_Fn.Field(dest, 0));
        return;
    }
    switch (e.m_Kind)
    {
    case Expr::Kind::PlaceValue: // c7: `a op= b`'s old value (a copyable type)
        Copy(dest, Address(e));
        return;
    case Expr::Kind::Initializer:
        if (e.m_UpdateBase)
        {
            const size_t k_Mark = m_TakenScratch.size();
            std::vector<Addr> tempSlots;
            tempSlots.reserve(e.m_Args.size());
            for (const auto& arg : e.m_Args)
            {
                const auto k_Slot = Scratch(arg->m_Type);
                Into(*arg, k_Slot);
                tempSlots.push_back(k_Slot);
            }
            const auto k_BaseSlot = Scratch(e.m_UpdateBase->m_Type);
            Into(*e.m_UpdateBase, k_BaseSlot);
            Copy(dest, k_BaseSlot);
            for (size_t i = 0; i < e.m_Args.size(); ++i)
            {
                Transfer(m_Fn.Field(dest, e.m_FieldIndices[i]), tempSlots[i], e.m_Args[i]->m_Type);
            }
            for (const auto& arg : e.m_Args)
            {
                Consume(*arg);
            }
            Consume(*e.m_UpdateBase);
            ReleaseScratch(k_Mark);
            return;
        }
        if (e.m_Args.empty())
        {
            Zero(dest);
            return;
        }
        if (!dest.m_Pointee->m_BitMembers.empty())
        {
            // H3.3a: bitfield writes read-modify-write their bytes: start from zero bytes
            // (padding bits too).
            Zero(dest);
        }
        for (size_t i = 0; i < e.m_Args.size(); ++i)
        {
            Into(*e.m_Args[i], m_Fn.Field(dest, e.m_FieldIndices[i]));
        }
        for (const auto& arg : e.m_Args)
        {
            Consume(*arg);
        }
        return;
    case Expr::Kind::ArrayLiteral:
    {
        if (e.m_Args.empty())
        {
            Zero(dest);
            return;
        }
        // A constant literal is one shared global copied in: no per-element stores.
        if (auto global = ArrayConstant(e))
        {
            Copy(dest, *global);
            return;
        }
        if (auto constant = ConstantInit(e); constant && constant->m_Kind == Init::Kind::Zero)
        {
            Zero(dest);
            return;
        }
        for (size_t i = 0; i < e.m_Args.size(); ++i)
        {
            const auto k_Index = m_Fn.Integer(m_Types.I64(), std::to_string(i));
            Into(*e.m_Args[i], m_Fn.Element(dest, k_Index, true));
        }
        // DF.1a: built elements stay droppable owned temporaries until the whole literal is
        // built, so a `try` exit midway drops them in reverse (as a struct initializer does).
        for (const auto& arg : e.m_Args)
        {
            Consume(*arg);
        }
        return;
    }
    case Expr::Kind::ArrayRepeat:
        Repeat(e, dest);
        return;
    case Expr::Kind::Move:
        Into(*e.m_Args[0], dest);
        MovedOut(*e.m_Args[0]);
        return;
    case Expr::Kind::Member:
        Copy(dest, e.m_IsPlace ? Address(e) : Field(e));
        return;
    case Expr::Kind::Variant:
        // Inactive payload bytes stay uninitialised: drops and matches switch on the tag first.
        if (e.m_Symbol < 0)
        { // RF2.d.1 (F-034): never store an unresolved tag as -1
            FailInternal("internal error: variant '" + e.m_Text + "' has no resolved tag");
            return;
        }
        m_Fn.Store(m_Fn.Integer(m_Types.I32(), std::to_string(e.m_Symbol)), m_Fn.Field(dest, 0));
        for (size_t i = 0; i < e.m_Args.size(); ++i)
        {
            if (e.m_Args[i]->m_Type.m_Form == Type::Form::Named && e.m_Args[i]->m_Type.m_Name == "void")
            {
                // Generic `Result<T, E>` instantiated with `T = void` (`ok(value)`): the `ok`
                // payload struct is `{}` with no field 0; evaluate for side effects only.
                Expression(*e.m_Args[i]);
                continue;
            }
            Into(*e.m_Args[i], m_Fn.Field(dest, static_cast<size_t>(e.m_Symbol) + 1, e.m_FieldIndices[i]));
        }
        for (const auto& arg : e.m_Args)
        {
            Consume(*arg);
        }
        if (e.m_Type.m_Form == Type::Form::Result && e.m_Symbol == 1)
        {
            RecordErrorTrace(0, e.m_Span.m_Start);
        }
        return;
    case Expr::Kind::Present:
        if (const auto& inner = *e.m_Args[0];
            inner.m_Kind == Expr::Kind::PointerMethod &&
            (inner.m_Text == "with_exposed_provenance" || inner.m_Text == "without_provenance"))
        {
            // A14 / D588: a pointer maker into `T*?` is None at address 0 (no P0008 check).
            Value present;
            const auto k_Pointer = PointerMethod(inner, &present);
            OptionalPointer(dest, e.m_Type, present, k_Pointer);
            return;
        }
        if (!e.m_Type.NullNiche())
        {
            m_Fn.Store(m_Fn.Boolean(true), m_Fn.Field(dest, 0));
        }
        Into(*e.m_Args[0], OptionalPayload(dest, e.m_Type));
        Consume(*e.m_Args[0]);
        return;
    case Expr::Kind::Cast:
    {
        // `char.from_u32(x)`: present iff x < 0xD800 or 0xE000 <= x <= 0x10FFFF (D535).
        const auto k_Value = Expression(*e.m_Args[0]);
        const auto k_Low = m_Fn.Icmp(Pred::Ult, k_Value, m_Fn.Integer(k_Value.m_Type, "55296"));
        const auto k_High =
            m_Fn.Binary(BinOp::And, m_Fn.Icmp(Pred::Uge, k_Value, m_Fn.Integer(k_Value.m_Type, "57344")),
                        m_Fn.Icmp(Pred::Ule, k_Value, m_Fn.Integer(k_Value.m_Type, "1114111")));
        m_Fn.Store(m_Fn.Binary(BinOp::Or, k_Low, k_High), m_Fn.Field(dest, 0));
        m_Fn.Store(k_Value, m_Fn.Field(dest, 1));
        return;
    }
    case Expr::Kind::Null:
        OptionalNone(dest, e.m_Type);
        return;
    case Expr::Kind::PointerMethod:
    {
        if (e.m_Text == "distinct_repr")
        {
            Into(*e.m_Args[0], dest); // H3.1c: D and T share one IR type
            return;
        }
        if (e.m_Text == "enum_from_raw")
        {
            const auto k_Raw = Expression(*e.m_Args[0]);
            const auto& en = *m_Program.m_Enumerations->at(e.m_CastType->m_Name);
            std::vector<Wide> vals;
            for (const auto& v : en.m_Variants)
            {
                if (!v.m_Inactive && v.m_HasDiscriminant)
                {
                    vals.push_back(v.m_DiscriminantValue);
                }
            }
            std::sort(vals.begin(), vals.end());
            const bool k_Contiguous =
                !vals.empty() && (vals.back() - vals.front() + Wide{1}) == static_cast<Wide>(vals.size());
            if (k_Contiguous)
            {
                const Wide k_Lo = vals.front();
                const Wide k_Span = vals.back() - k_Lo;
                using UWide = Agni::UnsignedWide;
                const Wide k_FullSpan =
                    static_cast<Wide>((UWide{1} << static_cast<unsigned>(en.m_ReprType->Bits())) - 1);
                Value valid;
                if (k_Span == k_FullSpan)
                {
                    valid = m_Fn.Boolean(true);
                }
                else
                {
                    const Value k_Off =
                        k_Lo == 0 ? k_Raw
                                  : m_Fn.Binary(BinOp::Sub, k_Raw, m_Fn.Integer(k_Raw.m_Type, WideDecimal(k_Lo)));
                    valid = m_Fn.Icmp(Pred::Ule, k_Off, m_Fn.Integer(k_Raw.m_Type, WideDecimal(k_Span)));
                }
                m_Fn.Store(valid, m_Fn.Field(dest, 0));
                m_Fn.Store(k_Raw, m_Fn.Field(dest, 1));
                return;
            }
            const auto k_Hit = Label();
            const auto k_Miss = Label();
            const auto k_Done = Label();
            std::vector<std::pair<Value, std::string>> cases;
            cases.reserve(vals.size());
            for (const Wide& val : vals)
            {
                cases.emplace_back(m_Fn.Integer(k_Raw.m_Type, WideDecimal(val)), k_Hit);
            }
            m_Fn.Switch(k_Raw, k_Miss, cases);
            Begin(k_Hit);
            m_Fn.Store(m_Fn.Boolean(true), m_Fn.Field(dest, 0));
            m_Fn.Store(k_Raw, m_Fn.Field(dest, 1));
            Jump(k_Done);
            Begin(k_Miss);
            OptionalNone(dest, e.m_Type);
            Jump(k_Done);
            Begin(k_Done);
            return;
        }
        if (e.m_Text == "uninit_value")
        {
            return; // H2.3c: Uninit.new leaves the slot unwritten (no store at all)
        }
        if (e.m_Text == "black_box")
        {
            Into(*e.m_Args[0], dest);
            Consume(*e.m_Args[0]);
            m_Fn.BlackBoxBarrier(dest.Value(m_Types));
            return;
        }
        if (e.m_Text == "reflect_descriptor" || e.m_Text == "type_name")
        {
            // H9.2b / VG G11: the StringView holds the static text's {ptr, len} as field 0 (D780).
            m_Fn.Store(PointerMethod(e, nullptr), m_Fn.Field(dest, 0));
            return;
        }
        if (e.m_Text == "type_id" || e.m_Text == "layout_id")
        {
            const auto [k_Hi, k_Lo] =
                e.m_Text == "layout_id" ? ReflectLayoutId(m_Program, e.m_CastType) : ReflectTypeId(e.m_CastType);
            m_Fn.Store(m_Fn.Integer(m_Types.I64(), std::to_string(k_Hi)), m_Fn.Field(dest, 0));
            m_Fn.Store(m_Fn.Integer(m_Types.I64(), std::to_string(k_Lo)), m_Fn.Field(dest, 1));
            return;
        }
        if (e.m_Text == "caller_location")
        {
            m_Fn.Store(CallerLocation(e).Value(m_Types), m_Fn.Field(dest, 0));
            return;
        }
        if (e.m_Text.starts_with("int."))
        {
            m_Fn.Store(IntMethod(e), dest); // H7.1 `to_*_bytes(): u8[N]`
            return;
        }
        if (e.m_Text == "float.sin_cos")
        {
            FloatSinCos(e, dest); // H7.7 `[sin, cos]`
            return;
        }
        if (e.m_Text == "fast.sin_cos")
        {
            FastSinCos(e, dest); // H7.8 `[sin, cos]`, one reduction
            return;
        }
        if (e.m_Text == "simd.to_array")
        {
            SimdToArray(e, dest);
            return;
        }
        if (auto bytes = ByteOperation(e))
        {
            m_Fn.Store(*bytes, dest); // an aggregate target (Plain array / struct)
            return;
        }
        if (e.m_Text.starts_with("atomic."))
        {
            // H4.2 compare_exchange*: `T fails T` is the only memory-valued atomic (a niche
            // `T*?` load / swap is an SSA word, H4.2c), written straight into `dest`.
            AtomicOperation(e, &dest);
            return;
        }
        if (e.m_Text == "meta_fn_annotation")
        {
            const Type& ann = *e.m_Type.m_Element;
            const UserAnnotation* hit = nullptr;
            for (const auto& u : m_Program.m_Units)
            {
                for (const auto& fnItem : u->m_Module.m_Functions)
                {
                    if (fnItem.m_LinkName == e.m_LinkName)
                    {
                        for (const auto& ua : fnItem.m_UserAnnotations)
                        {
                            if (ua.m_ResolvedStruct == ann.m_Name.Str())
                            {
                                hit = &ua;
                                break;
                            }
                        }
                        break;
                    }
                }
                if (hit)
                {
                    break;
                }
            }
            if (hit && hit->m_Evaluated)
            {
                m_Fn.Store(m_Fn.Boolean(true), m_Fn.Field(dest, 0));
                Into(*hit->m_Evaluated, OptionalPayload(dest, e.m_Type));
            }
            else
            {
                OptionalNone(dest, e.m_Type);
            }
            return;
        }
        if (e.m_Text == "reflect_type_annotation")
        {
            const Type& ann = *e.m_Type.m_Element;
            const std::vector<UserAnnotation>* list = nullptr;
            if (e.m_CastType->m_Form == Type::Form::Named)
            {
                if (const auto k_St = m_Program.m_Structures->find(e.m_CastType->m_Name);
                    k_St != m_Program.m_Structures->end())
                {
                    list = &k_St->second->m_UserAnnotations;
                }
                else if (const auto k_En = m_Program.m_Enumerations->find(e.m_CastType->m_Name);
                         k_En != m_Program.m_Enumerations->end())
                {
                    list = &k_En->second->m_UserAnnotations;
                }
            }
            const UserAnnotation* hit = nullptr;
            if (list)
            {
                for (const auto& ua : *list)
                {
                    if (ua.m_ResolvedStruct == ann.m_Name.Str())
                    {
                        hit = &ua;
                        break;
                    }
                }
            }
            if (hit && hit->m_Evaluated)
            {
                m_Fn.Store(m_Fn.Boolean(true), m_Fn.Field(dest, 0));
                Into(*hit->m_Evaluated, OptionalPayload(dest, e.m_Type));
            }
            else
            {
                OptionalNone(dest, e.m_Type);
            }
            return;
        }
        if (e.m_Text == "reflect_field_annotation" || e.m_Text == "reflect_variant_annotation")
        {
            const Type& ann = *e.m_Type.m_Element;
            const auto k_OptIr = Ir(e.m_Type);
            const auto k_Idx = Expression(*e.m_Args[0]);
            std::vector<Init> entries;
            bool anyPresent = false;
            const auto k_AppendUa = [&](const std::vector<UserAnnotation>& list)
            {
                for (const auto& ua : list)
                {
                    if (ua.m_ResolvedStruct == ann.m_Name.Str() && ua.m_Evaluated)
                    {
                        if (auto val = ConstAnnotationInit(*ua.m_Evaluated))
                        {
                            entries.push_back(Init::Record(k_OptIr, {Init::Integer("1"), std::move(*val)}));
                            anyPresent = true;
                            return;
                        }
                    }
                }
                entries.push_back(Init::Zero());
            };
            if (e.m_Text == "reflect_field_annotation")
            {
                std::string why;
                if (!ReflectDescriptor(m_Program, e.m_CastType, why))
                {
                    FailDiagnostic("E0102", why, e.m_Span);
                    return;
                }
                const auto& st = *m_Program.m_Structures->at(e.m_CastType->m_Name);
                for (const auto& f : st.m_Fields)
                {
                    if (f.m_PublicSymbol)
                    {
                        k_AppendUa(f.m_UserAnnotations);
                    }
                }
            }
            else
            {
                if (!m_Program.IsConcreteEnum(e.m_CastType))
                {
                    FailDiagnostic("E0102", "type " + DisplayType(e.m_CastType) + " is not an enum", e.m_Span);
                    return;
                }
                const auto& en = *m_Program.m_Enumerations->at(e.m_CastType->m_Name);
                for (const auto& v : en.m_Variants)
                {
                    k_AppendUa(v.m_UserAnnotations);
                }
            }
            if (!anyPresent || entries.empty())
            {
                OptionalNone(dest, e.m_Type);
                return;
            }
            const size_t k_EntryCount = entries.size();
            const auto k_ArrIr = m_Types.Array(k_EntryCount, k_OptIr);
            const auto k_Table =
                m_Module.Global("@.reflect.ann." + std::to_string(m_ReflectAnnCounter++),
                                "private unnamed_addr constant", k_ArrIr, Init::Array(k_OptIr, std::move(entries)));
            const auto k_InBounds =
                m_Fn.Icmp(Pred::Ult, k_Idx, m_Fn.Integer(k_Idx.m_Type, std::to_string(k_EntryCount)));
            const auto k_Hit = Label();
            const auto k_Miss = Label();
            const auto k_Done = Label();
            m_Fn.Br(k_InBounds, k_Hit, k_Miss);
            Begin(k_Hit);
            Copy(dest, m_Fn.Element(k_Table, k_Idx, true));
            Jump(k_Done);
            Begin(k_Miss);
            OptionalNone(dest, e.m_Type);
            Jump(k_Done);
            Begin(k_Done);
            return;
        }
        if (e.m_Text == "meta_variant_field" || e.m_Text == "meta_variant_field_mut")
        {
            const auto k_Target = Referent(*e.m_Args[0], e.m_CastType);
            const auto k_Tag = m_Fn.Load(m_Fn.Field(k_Target, 0));
            const auto k_Present = m_Fn.Icmp(Pred::Eq, k_Tag, m_Fn.Integer(m_Types.I32(), std::to_string(e.m_Symbol)));
            const auto k_Payload = m_Fn.Field(k_Target, static_cast<size_t>(e.m_Symbol) + 1, e.m_FieldIndices[0]);
            OptionalPointer(dest, e.m_Type, k_Present, k_Payload.Value(m_Types));
            return;
        }
        if (e.m_Text.starts_with("read"))
        {
            // H2.2b slice 2 (D663, A15): a bitwise copy out of `*p`; the pointee keeps its
            // bytes, so the caller owns the only live copy by contract.
            // The pointer erases its pointee like a reference: the same referent Addr.
            const auto k_Pointee = Referent(*e.m_Args[0], e.m_Type);
            if (e.m_Text != "read_unaligned")
            {
                Aligned(k_Pointee.Value(m_Types), e.m_Type, e.m_Span);
            }
            if (e.m_Text == "read")
            {
                Copy(dest, k_Pointee);
            }
            else
            {
                const unsigned k_Align = e.m_Text == "read_unaligned" ? 1 : 0;
                m_Fn.Store(m_Fn.RawLoad(Ir(e.m_Type), k_Pointee.Value(m_Types), k_Align, e.m_Text == "read_volatile"),
                           dest);
            }
            return;
        }
        // `T*?` from wrapping_* / with_addr (D588): None when the address is 0.
        Value present;
        const auto k_Pointer = PointerMethod(e, &present);
        OptionalPointer(dest, e.m_Type, present, k_Pointer);
        return;
    }
    case Expr::Kind::Match:
        MatchExpression(e, dest);
        return;
    case Expr::Kind::Await:
        FailInternal("internal error: await outside its suspension statement");
        return;
    case Expr::Kind::Try:
        Attempt(e, dest);
        return;
    case Expr::Kind::Binary:
        Coalesce(e, dest);
        return;
    case Expr::Kind::Call:
    {
        // An Indirect result is built by the callee straight into `dest` (sret).
        const auto k_Value = CallValue(e, dest);
        if (const auto* c = CCallee(e))
        {
            if (c->m_CResult.m_Kind == CPass::Kind::Coerce)
            {
                CStoreResult(c->m_CResult, k_Value, dest);
            }
        }
        else if (Returning(e.m_Type) == Passing::Direct)
        {
            m_Fn.StoreLeaves(k_Value, dest);
        }
        return;
    }
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Name:
    case Expr::Kind::Unary:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Dereference:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Temporary:
    case Expr::Kind::New:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
        FailInternal("internal error: memory value without a constructor");
        return;
    }
}
// `[v; N]`: `v` is evaluated once, also when N is 0, then copied N times by a counted loop, so
// the IR does not grow with N. An all-zero repeat is one memset.
void Backend::Repeat(const Expr& e, const Addr& dest)
{
    const auto& value = *e.m_Args[0];
    const auto& element = *e.m_Type.m_Element;
    const uint64_t k_Count = e.m_Type.m_Length;
    if (ConstantInit(e))
    {
        Zero(dest);
        return;
    }
    if (k_Count == 0)
    {
        // No element to write into: evaluate `v` into a scratch slot (or as a value) instead.
        if (Memory(element))
        {
            Into(value, Scratch(element));
        }
        else
        {
            Expression(value);
        }
        return;
    }
    const auto k_I64 = m_Types.I64();
    if (!Memory(element))
    {
        const auto k_Scalar = Expression(value);
        Consume(value); // DF.1a: `[null; N]` of a cleanup type
        if (k_Count == 1)
        {
            m_Fn.Store(k_Scalar, m_Fn.Element(dest, m_Fn.Integer(k_I64, "0"), true));
            return;
        }
        m_Fn.CounterLoop(m_Fn.Integer(k_I64, std::to_string(k_Count)),
                         [&](const Value& index)
                         {
                             m_Fn.Store(k_Scalar, m_Fn.Element(dest, index, true));
                         });
        return;
    }
    const auto k_First = m_Fn.Element(dest, m_Fn.Integer(k_I64, "0"), true);
    Into(value, k_First);
    Consume(value);
    if (k_Count == 1)
    {
        return;
    }
    m_Fn.CounterLoop(m_Fn.Integer(k_I64, std::to_string(k_Count - 1)),
                     [&](const Value& index)
                     {
                         const auto k_Next = m_Fn.Binary(BinOp::Add, index, m_Fn.Integer(k_I64, "1"));
                         Copy(m_Fn.Element(dest, k_Next, true), k_First);
                     });
}
} // namespace Agni::Lowering
