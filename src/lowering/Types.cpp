#include "ir/RecordLayout.hpp"
#include "lowering/Backend.hpp"
#include "ir/TypeShape.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "Utf8.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
auto LowerIrType(IrTypes& types, const Program& program, const Type& t) -> IrType
{
    auto shape = IrShape(types, t,
                         [&](const Type& named) -> std::optional<IrType>
                         {
                             if (named.m_Name == "void")
                             {
                                 return types.VoidType();
                             }
                             if (program.m_Structures)
                             {
                                 // H3.1c: `distinct D: T` is T in every position (never a one-field wrapper).
                                 const auto k_Found = program.m_Structures->find(named.m_Name.Str());
                                 if (k_Found != program.m_Structures->end() && k_Found->second->m_Distinct)
                                 {
                                     return LowerIrType(types, program, k_Found->second->m_Fields[0].m_Type);
                                 }
                             }
                             if (program.m_Enumerations)
                             {
                                 const auto k_Found = program.m_Enumerations->find(named.m_Name.Str());
                                 if (k_Found != program.m_Enumerations->end() && k_Found->second->m_ReprType)
                                 {
                                     return LowerIrType(types, program, *k_Found->second->m_ReprType);
                                 }
                             }
                             return types.Named("agni_user_" + named.m_Name);
                         });
    if (!shape)
    {
        types.Fail("internal error: unsupported type reached LLVM lowering");
        return {};
    }
    return *shape;
}
auto Backend::Ir(const Type& t) -> IrType
{
    if (t.m_Form == Type::Form::Named && !t.m_Element)
    {
        const std::string_view k_Key = t.m_Name.Str();
        if (const auto k_It = m_IrNamedCache.find(k_Key); k_It != m_IrNamedCache.end())
        {
            return k_It->second;
        }
        const IrType k_Resolved = LowerIrType(m_Types, m_Program, t);
        if (k_Resolved)
        {
            m_IrNamedCache.emplace(std::string(k_Key), k_Resolved);
        }
        return k_Resolved;
    }
    if (t.Slice())
    {
        return m_Types.SliceType();
    }
    if (t.InterfaceReference() ||
        (t.m_Form == Type::Form::Owner && t.m_Element && t.m_Element->m_Form == Type::Form::Interface))
    {
        return m_Types.FatPtrType();
    }
    if (t.Reference() || t.m_Form == Type::Form::Owner || t.Pointer() || t.FnPointer() || t.NullNiche())
    {
        return m_Types.Ptr();
    }
    return LowerIrType(m_Types, m_Program, t);
}
auto Backend::Ty(const Type& t) -> std::string
{
    return Ir(t).Text();
}
auto Backend::TextGlobalName(const std::string& bytes) -> std::string
{
    auto found = m_TextConstants.find(bytes);
    if (found == m_TextConstants.end())
    {
        const auto k_Name = "@.text." + std::to_string(m_TextConstants.size());
        const auto k_Global = m_Module.Global(k_Name, "private unnamed_addr constant",
                                              m_Types.Array(bytes.size() + 1, m_Types.I8()), Init::Bytes(bytes));
        found = m_TextConstants.emplace(bytes, std::make_pair(k_Global, k_Name)).first;
    }
    return found->second.second;
}
auto Backend::TextView(const std::string& bytes) -> Value
{
    (void)TextGlobalName(bytes);
    const auto& global = m_TextConstants.at(bytes).first;
    const auto k_View = m_Fn.Insert(m_Fn.Poison(m_Types.SliceType()), global.Value(m_Types), 0);
    return m_Fn.Insert(k_View, m_Fn.Integer(m_Types.I64(), std::to_string(bytes.size())), 1);
}
// R6a.9f: a `w"..."` literal's {ptr, len}: the UTF-8 text re-encoded as UTF-16 units in a
// `[n + 1 x i16]` constant (naturally 2-aligned, NUL unit last); len = n units.
auto Backend::WideTextView(const std::string& bytes) -> Value
{
    auto found = m_WideConstants.find(bytes);
    if (found == m_WideConstants.end())
    {
        std::vector<Init> units;
        std::vector<unsigned char> raw;
        raw.reserve(bytes.size());
        for (const char k_Byte : bytes)
        {
            raw.push_back(static_cast<unsigned char>(k_Byte));
        }
        for (size_t at = 0; at < raw.size();)
        {
            const auto k_Scalar = agni_utf8_decode(raw.data() + at, raw.size() - at);
            if (k_Scalar.width == 0)
            {
                FailInternal("internal error: w\"\" literal is not valid UTF-8");
                return {};
            }
            at += k_Scalar.width;
            if (k_Scalar.value >= 0x10000)
            {
                const uint32_t k_V = k_Scalar.value - 0x10000;
                units.push_back(Init::Integer(std::to_string(0xD800U + (k_V >> 10U))));
                units.push_back(Init::Integer(std::to_string(0xDC00U + (k_V & 0x3FFU))));
            }
            else
            {
                units.push_back(Init::Integer(std::to_string(k_Scalar.value)));
            }
        }
        units.push_back(Init::Integer("0"));
        const auto k_Count = units.size() - 1;
        const auto k_Name = "@.wtext." + std::to_string(m_WideConstants.size());
        const auto k_Unit = m_Types.Integer(16);
        const auto k_Global = m_Module.Global(k_Name, "private unnamed_addr constant",
                                              m_Types.Array(units.size(), k_Unit), Init::Array(k_Unit, units));
        found = m_WideConstants.emplace(bytes, std::pair{k_Global, k_Count}).first;
    }
    const auto k_View = m_Fn.Insert(m_Fn.Poison(m_Types.Literal({m_Types.Ptr(), m_Types.I64()}, true)),
                                    found->second.first.Value(m_Types), 0);
    return m_Fn.Insert(k_View, m_Fn.Integer(m_Types.I64(), std::to_string(found->second.second)), 1);
}
auto Backend::EmbedDirView(const Expr& e) -> Value
{
    const size_t k_Count = e.m_Args.size() / 2;
    if (k_Count == 0)
    {
        if (!m_EmbedDirEmpty)
        {
            m_EmbedDirEmpty =
                m_Module.Global("@.embed_dir.empty", "private unnamed_addr constant", m_Types.I8(), Init::Integer("0"));
        }
        const auto k_View = m_Fn.Insert(m_Fn.Poison(m_Types.Literal({m_Types.Ptr(), m_Types.I64()}, true)),
                                        m_EmbedDirEmpty->Value(m_Types), 0);
        return m_Fn.Insert(k_View, m_Fn.Integer(m_Types.I64(), "0"), 1);
    }
    const Type& elemType = *e.m_Type.m_Element->m_Element;
    const auto k_ElemIr = Ir(elemType);
    const auto* elemFields = m_Types.Fields(k_ElemIr);
    const auto k_SvIr = elemFields->at(0);
    const auto k_SvSliceIr = m_Types.Fields(k_SvIr)->at(0);
    const auto k_BytesIr = elemFields->at(1);
    std::vector<Init> entries;
    entries.reserve(k_Count);
    for (size_t i = 0; i < k_Count; ++i)
    {
        const std::string& path = e.m_Args[2 * i]->m_Text;
        const std::string& bytes = e.m_Args[2 * i + 1]->m_Text;
        const auto k_PathSym = TextGlobalName(path);
        const auto k_BytesSym = TextGlobalName(bytes);
        auto svInit = Init::Record(k_SvIr, {Init::Record(k_SvSliceIr, {Init::Address(k_PathSym),
                                                                       Init::Integer(std::to_string(path.size()))})});
        auto bytesInit =
            Init::Record(k_BytesIr, {Init::Address(k_BytesSym), Init::Integer(std::to_string(bytes.size()))});
        entries.push_back(Init::Record(k_ElemIr, {std::move(svInit), std::move(bytesInit)}));
    }
    const auto k_Name = "@.embed_dir." + std::to_string(m_EmbedDirConstants++);
    const auto k_Global = m_Module.Global(k_Name, "private unnamed_addr constant", m_Types.Array(k_Count, k_ElemIr),
                                          Init::Array(k_ElemIr, std::move(entries)));
    const auto k_View =
        m_Fn.Insert(m_Fn.Poison(m_Types.Literal({m_Types.Ptr(), m_Types.I64()}, true)), k_Global.Value(m_Types), 0);
    return m_Fn.Insert(k_View, m_Fn.Integer(m_Types.I64(), std::to_string(k_Count)), 1);
}
auto Backend::TypeLabel(const Type& type) -> Addr
{
    const auto k_Found = m_TypeLabels.find(type.m_Name);
    if (k_Found != m_TypeLabels.end())
    {
        return k_Found->second;
    }
    const auto k_Name = "@.resource_type." + std::to_string(m_TypeLabels.size());
    auto label = m_Module.Global(k_Name, "private unnamed_addr constant",
                                 m_Types.Array(type.m_Name.Size() + 1, m_Types.I8()), Init::Bytes(type.m_Name));
    m_TypeLabels[type.m_Name] = label;
    return label;
}
auto Backend::DropName(const Type& type) -> std::string
{
    const auto k_Found = m_DropNames.find(type.m_Name);
    if (k_Found != m_DropNames.end())
    {
        return k_Found->second;
    }
    // Named after the type, not a counter: every CGU that drops the type defines the same
    // helper, which the linker folds (D34).
    auto name = "agni_drop$" + type.m_Name;
    m_DropNames[type.m_Name] = name;
    m_DropTypes.push_back(type);
    m_Module.Declare({name, m_Types.VoidType(), {m_Types.Ptr()}, {Ir(type)}, {}});
    return name;
}
// Registers a named body on first use, so field access through the builder is checked, and
// declares it. A field's own named type is defined (recursively) while the body is built; a
// struct reaches itself only through a pointer, which never names the pointee.
void Backend::DefineNamed(IrType named)
{
    // `%agni_user_Res`, or `%"agni_user_Opt<i32>"` (llvm_name quotes a generic instance; an Agni
    if (HasFailure())
    {
        return;
    }
    // type name holds no `"` / `\` / control byte, so nothing inside is escaped).
    static constexpr std::string_view k_Prefix = "%agni_user_";
    static constexpr std::string_view k_Quoted = "%\"agni_user_";
    const auto& spelling = named.Text();
    std::string name;
    if (spelling.starts_with(k_Prefix))
    {
        name = spelling.substr(k_Prefix.size());
    }
    else if (spelling.starts_with(k_Quoted) && spelling.size() > k_Quoted.size() && spelling.back() == '"')
    {
        name = spelling.substr(k_Quoted.size(), spelling.size() - k_Quoted.size() - 1);
    }
    else
    {
        FailInternal("internal error: IR type mismatch: unknown named type " + spelling);
        return;
    }
    std::vector<IrType> unionMembers;
    std::vector<IrType> variantPayloads;
    auto body = NamedBody(
        m_Types, m_Program, name,
        [&](const Type& field) -> std::optional<IrType>
        {
            // R9 step 4: a void payload field (`task::Poll<void>.ready`) is an empty record.
            if (field.m_Form == Type::Form::Named && field.m_Name == "void")
            {
                return m_Types.Literal({}, false);
            }
            return Ir(field);
        },
        &unionMembers, &variantPayloads);
    if (!body)
    {
        if (HasFailure())
        {
            return;
        }
        FailInternal("internal error: IR type mismatch: no struct or enum " + name);
        return;
    }
    m_Module.DefineType(named, *body);
    if (!unionMembers.empty())
    {
        m_Types.SetUnion(named, std::move(unionMembers));
    }
    if (!variantPayloads.empty())
    {
        m_Types.SetVariantPayloads(named, std::move(variantPayloads));
    }
    // H3.2a: a packed record's fields keep their own shapes + capped place alignment.
    if (m_Program.m_Structures)
    {
        const auto k_Found = m_Program.m_Structures->find(name);
        const auto k_Cap = k_Found != m_Program.m_Structures->end() && !k_Found->second->m_CUnion
                               ? Layout::PackedCap(k_Found->second->m_Annotations)
                               : 0;
        if (k_Cap != 0)
        {
            std::vector<IrTypeNode::PackedMember> members;
            for (const auto& member : k_Found->second->m_Fields)
            {
                const auto k_Shape = Ir(member.m_Type);
                const auto k_Natural = m_Types.Alignment(k_Shape);
                const auto k_Align = Layout::FieldAlignment(k_Natural, *k_Found->second, member, *m_Program.m_Target);
                members.push_back({k_Shape, k_Align < k_Natural ? k_Align : 0});
            }
            m_Types.SetPacked(named, std::move(members));
        }
        // H3.3a slice 2: a bitfield record's fields at the engine's byte / bit places.
        if (k_Found != m_Program.m_Structures->end() && !k_Found->second->m_CUnion &&
            Layout::HasBitfields(*k_Found->second))
        {
            const auto& record = *k_Found->second;
            std::vector<StorageLayout> own;
            std::vector<IrType> shapes;
            own.reserve(record.m_Fields.size());
            shapes.reserve(record.m_Fields.size());
            for (const auto& member : record.m_Fields)
            {
                shapes.push_back(Ir(member.m_Type));
                own.push_back(Layout::FieldLayout({m_Types.AllocSize(shapes.back()), m_Types.Alignment(shapes.back())},
                                                  record, member, *m_Program.m_Target));
            }
            const auto k_Places = Layout::CStructPlaces(record, own, *m_Program.m_Target);
            std::vector<IrTypeNode::BitMember> members;
            members.reserve(record.m_Fields.size());
            for (size_t i = 0; i < record.m_Fields.size(); ++i)
            {
                const auto& at = k_Places.m_Fields[i];
                members.push_back({shapes[i], at.m_ByteOffset, static_cast<unsigned>(at.m_BitOffset),
                                   static_cast<unsigned>(at.m_BitWidth), record.m_Fields[i].m_Type.SignedInt()});
            }
            m_Types.SetBits(named, std::move(members));
        }
    }
}
namespace
{
auto ConstantValue(const Constant& c) -> Init
{
    return c.m_Expr->m_FloatingConstant ? Init::Floating(FloatingBits(*c.m_Expr->m_FloatingConstant))
                                        : Init::Integer(WideDecimal(*c.m_Expr->m_Constant));
}
} // namespace
void Backend::DeclareConstants(const Unit& unit)
{
    for (const auto& c : unit.m_Module.m_Constants)
    {
        if (StaticViewLiteral(c) || CompositeConstant(c))
        {
            continue; // RF1.c (D1029), PF1.c: uses lower as the literal
        }
        m_Constants[c.m_LinkName] =
            m_Module.Global('@' + c.m_LinkName, "internal constant", Ir(c.m_Type), ConstantValue(c));
    }
}
auto Backend::StaticStorage(const GlobalDeclaration& g, bool define) -> Addr
{
    ThreadLocal tls = ThreadLocal::None;
    if (g.m_PerThread)
    {
        // R8.5: an ELF / Mach-O executable (entry `main`, `agni test`, a fuzz target) takes
        // local-exec. Windows keeps the default: its access reads `_tls_index`, the reference
        // that links the CRT's TLS directory (`_tls_used`, libcmt tlssup); local-exec skips it
        // and the image gets no TLS directory at all (garbage per-thread data).
        const auto& root = m_Program.m_Units[0]->m_Module.m_Functions;
        const bool k_Executable = m_Options.m_Test || m_Options.m_Bench || !m_Options.m_FuzzTarget.empty() ||
                                  std::ranges::any_of(root,
                                                      [](const auto& f)
                                                      {
                                                          return f.m_Name == "main";
                                                      });
        const bool k_Windows = std::string_view{m_Program.m_Target->m_Os} == "windows";
        tls = k_Executable && !k_Windows ? ThreadLocal::LocalExec : ThreadLocal::GeneralDynamic;
    }
    return m_Module.StaticStorage('@' + g.m_LinkName, Ir(g.m_Type), g.m_Size, &g.m_Image, define, g.m_Writable,
                                  g.m_Align, tls);
}
void Backend::DefineStatics()
{
    if (!m_Cgu.m_Statics)
    {
        return;
    }
    for (size_t index = 0; index < m_Program.m_Units.size(); ++index)
    {
        if (!m_Cgu.m_WholeProgram && index != m_Cgu.m_Unit)
        {
            continue;
        }
        for (const auto& g : m_Program.m_Units[index]->m_Module.m_Globals)
        {
            if (g.m_IsStatic)
            {
                m_Constants[g.m_LinkName] = StaticStorage(g, true);
            }
        }
    }
}
auto Backend::Constant(const std::string& linkName) -> const Addr&
{
    const auto k_Found = m_Constants.find(linkName);
    if (k_Found != m_Constants.end())
    {
        return k_Found->second;
    }
    const auto k_Imported = m_Partition.m_Constants.find(linkName);
    if (k_Imported == m_Partition.m_Constants.end())
    {
        // R6a.7 slice 4: an `extern C let / var` is an external global, never folded (spec 14);
        // `@link::dllimport` on Windows reads it through the import table (`__imp_name`).
        if (const auto k_Foreign = m_Partition.m_ForeignGlobals.find(linkName);
            k_Foreign != m_Partition.m_ForeignGlobals.end())
        {
            const auto& g = *k_Foreign->second;
            const bool k_Dllimport = g.m_Dllimport && std::string_view{m_Program.m_Target->m_Os} == "windows";
            return m_Constants[linkName] = m_Module.ExternalGlobal('@' + linkName, Ir(g.m_Type), k_Dllimport);
        }
        // H4.3: a static another CGU defines.
        if (const auto k_Other = m_Partition.m_Statics.find(linkName); k_Other != m_Partition.m_Statics.end())
        {
            return m_Constants[linkName] = StaticStorage(*k_Other->second, false);
        }
        FailInternal("internal error: IR type mismatch: unknown constant @" + linkName);
        static const Addr k_Empty{};
        return k_Empty;
    }
    const auto& c = *k_Imported->second;
    return m_Constants[linkName] = m_Module.Global('@' + linkName, "private constant", Ir(c.m_Type), ConstantValue(c));
}
} // namespace Agni::Lowering
