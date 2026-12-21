#include "ffi/bind_c/Generator.hpp"
#include "ffi/bind_c/BindC.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::BindC
{

// `pub c enum E: T { a = 1, .. }` (R6a.7 slice 3): T = the enum's integer
// type on this target, values exact.
void Generator::EnumDecl(CXCursor cursor, const std::string& sourceName)
{
    const Location k_Where = CursorLocation(cursor);
    if (m_Enums.contains(k_Where))
    {
        return;
    }
    m_Enums[k_Where] = "";
    if (!AsciiCIdentifier(sourceName))
    {
        Skip("enum", sourceName, "name is not an ASCII C identifier");
        return;
    }
    std::string reason;
    auto members = EnumMembers(cursor, reason);
    if (!members)
    {
        Skip("enum", sourceName, reason);
        return;
    }
    const std::string k_AgniName = AgniName(sourceName);
    if (!Claim(k_AgniName, "enum", sourceName))
    {
        return;
    }
    m_Enums[k_Where] = k_AgniName;
    std::string item = "pub c enum " + k_AgniName + ": " + members->first + " {\n";
    for (size_t i = 0; i < members->second.size(); ++i)
    {
        const auto& [k_Name, k_Value] = members->second[i];
        item += "    " + AgniName(k_Name) + " = " + k_Value;
        item += i + 1 < members->second.size() ? ",\n" : "\n";
    }
    m_Items.push_back(item + "}\n");
    Note("enum", k_AgniName, sourceName, Origin(cursor), "repr = " + TomlQuote(members->first) + "\n");
}

// An anonymous enum's constants as `pub const NAME: T = v;` (C uses them as
// plain ints).
void Generator::EnumConstants(CXCursor cursor)
{
    std::string reason;
    auto members = EnumMembers(cursor, reason);
    if (!members)
    {
        Skip("enum", "", reason);
        return;
    }
    for (const auto& [k_Name, k_Value] : members->second)
    {
        // C11 6.4.4.3: an enumeration constant has type `int` (clang extension:
        // wider values keep the enum's integer type).
        const long long k_Number = std::stoll(k_Value.front() == '-' ? k_Value : "0");
        const bool k_Fits =
            k_Value.front() == '-' ? k_Number >= INT32_MIN : k_Value.size() < 10 || std::stoull(k_Value) <= INT32_MAX;
        const std::string k_Type = k_Fits ? "c_int" : members->first;
        if (Claim(AgniName(k_Name), "enum constant", k_Name))
        {
            m_EnumConstantValues[AgniName(k_Name)] = k_Value;
            std::string item = "pub const " + AgniName(k_Name);
            item += ": ";
            item += k_Type;
            item += " = ";
            item += k_Value;
            item += ";\n";
            m_Constants.push_back(std::move(item));
            m_ConstantNotes.push_back({AgniName(k_Name), k_Name, k_Type});
        }
    }
}

auto Generator::EnumMembers(CXCursor cursor, std::string& reason) -> std::optional<Generator::Members>
{
    const CXType k_Integer = m_Clang.m_ClangGetCanonicalType(m_Clang.m_ClangGetEnumDeclIntegerType(cursor));
    const char* repr = Scalar(k_Integer.m_Kind);
    if (!repr || k_Integer.m_Kind == k_CxTypeBool || k_Integer.m_Kind == k_CxTypeInt128 ||
        k_Integer.m_Kind == k_CxTypeUInt128)
    {
        reason = std::string("enum integer type has no ") + std::string(BrandTitle()) + " c enum form";
        return std::nullopt;
    }
    const bool k_IsUnsigned = k_Integer.m_Kind == k_CxTypeUChar || k_Integer.m_Kind == k_CxTypeUShort ||
                              k_Integer.m_Kind == k_CxTypeUInt || k_Integer.m_Kind == k_CxTypeULong ||
                              k_Integer.m_Kind == k_CxTypeULongLong || k_Integer.m_Kind == k_CxTypeCharU;
    struct State
    {
        Generator* m_Self;
        bool m_IsUnsigned;
        Members m_Members;
        std::set<std::string> m_Names;
        std::string m_Reason;
    } state{this, k_IsUnsigned, {repr, {}}, {}, {}};
    m_Clang.m_ClangVisitChildren(
        cursor,
        [](CXCursor child, CXCursor, CXClientData data)
        {
            auto& s = *static_cast<State*>(data);
            if (child.m_Kind != k_CxCursorEnumConstantDecl)
            {
                return CxChildVisitContinue;
            }
            const Generator& g = *s.m_Self;
            const std::string k_Name = g.Spelling(child);
            if (!AsciiCIdentifier(k_Name) || !s.m_Names.insert(AgniName(k_Name)).second)
            {
                s.m_Reason = "a constant name is not an ASCII C identifier or clashes";
                return CxChildVisitBreak;
            }
            const std::string k_Value = s.m_IsUnsigned
                                            ? std::to_string(g.m_Clang.m_ClangGetEnumConstantDeclUnsignedValue(child))
                                            : std::to_string(g.m_Clang.m_ClangGetEnumConstantDeclValue(child));
            s.m_Members.second.emplace_back(k_Name, k_Value);
            return CxChildVisitContinue;
        },
        &state);
    if (!state.m_Reason.empty())
    {
        reason = state.m_Reason;
        return std::nullopt;
    }
    if (state.m_Members.second.empty())
    {
        reason = "an enum without constants";
        return std::nullopt;
    }
    return state.m_Members;
}

void Generator::BindFunction(CXCursor cursor, const std::string& name)
{
    if (!m_SeenFunctions.insert(name).second)
    {
        return;
    }
    if (!AsciiCIdentifier(name))
    {
        Skip("function", name, "name is not an ASCII C identifier");
        return;
    }
    if (m_Clang.m_ClangGetCursorLinkage(cursor) != 4)
    { // CXLinkage_External
        Skip("function", name, "no external linkage (static / inline)");
        return;
    }
    std::string logical = name;
    const bool k_Stripped =
        !m_StripPrefix.empty() && logical.starts_with(m_StripPrefix) && logical.size() > m_StripPrefix.size();
    if (k_Stripped)
    {
        logical = logical.substr(m_StripPrefix.size());
    }
    if (logical == "main" || logical.starts_with("agni_"))
    {
        Skip("function", name, "symbol reserved by the " + std::string(BrandTitle()) + " runtime");
        return;
    }
    // unwrap: a calling-convention attribute (`__cdecl`, `ms_abi`) makes
    // libclang report an attributed type, not the prototype, once
    // IncludeAttributedTypes is on.
    const CXType k_Type = Unwrap(m_Clang.m_ClangGetCursorType(cursor));
    if (k_Type.m_Kind != k_CxTypeFunctionProto)
    {
        Skip("function", name, "declared without a prototype");
        return;
    }
    if (m_Clang.m_ClangIsFunctionTypeVariadic(k_Type))
    {
        Skip("function", name, "variadic functions are not supported by bind-c");
        return;
    }
    const char* abi = CConvention(k_Type);
    if (!abi)
    {
        Skip("function", name, "calling convention has no " + std::string(BrandTitle()) + " ABI name");
        return;
    }
    std::string reason;
    std::ostringstream params;
    std::ostringstream types; // the parameter types alone (dylib table field)
    std::string layout;       // manifest `params`
    std::set<std::string> paramNames;
    const int k_Count = m_Clang.m_ClangGetNumArgTypes(k_Type);
    // H9.3a: SAL sites between the name and each parameter's end belong to it;
    // a result annotation sits between the previous function and the name.
    const Location k_Here = CursorLocation(cursor);
    const auto& sites = m_Sal[k_Here.m_File];
    const int k_Named = m_Clang.m_ClangCursorGetNumArguments(cursor);
    std::set<std::string> cParams;
    for (int i = 0; i < k_Named; ++i)
    {
        cParams.insert(Spelling(m_Clang.m_ClangCursorGetArgument(cursor, static_cast<unsigned>(i))));
    }
    const auto* stated = m_Overlay && m_Overlay->m_Params.contains(name) ? &m_Overlay->m_Params.at(name) : nullptr;
    if (stated)
    {
        for (const auto& [k_StatedParam, k_Ignored] : *stated)
        {
            if (!cParams.contains(k_StatedParam))
            {
                Skip("overlay", name,
                     "parameter " + k_StatedParam + " does not exist: the overlay entry is not applied");
            }
        }
    }
    unsigned window = k_Here.m_Offset;
    std::optional<Contract> resultContract;
    if (const unsigned k_Floor = m_SalFloor[k_Here.m_File]; k_Floor < k_Here.m_Offset)
    {
        for (auto site = sites.lower_bound(k_Floor); site != sites.end() && site->first < k_Here.m_Offset; ++site)
        {
            if (std::string_view(SalKind(site->second.m_Name)) == "nullable")
            {
                resultContract = Contract{"nullable", ""};
            }
        }
    }
    if (m_Overlay && m_Overlay->m_Results.contains(name))
    {
        resultContract = MergeContract(name + " result", resultContract, Contract{m_Overlay->m_Results.at(name), ""});
    }
    m_SalFloor[k_Here.m_File] = OffsetOf(m_Clang.m_ClangGetRangeEnd(m_Clang.m_ClangGetCursorExtent(cursor)));
    for (int i = 0; i < k_Count; ++i)
    {
        std::optional<Contract> contract;
        const std::string k_CParam =
            i < k_Named ? Spelling(m_Clang.m_ClangCursorGetArgument(cursor, static_cast<unsigned>(i))) : "";
        if (i < k_Named)
        {
            const unsigned k_End = OffsetOf(m_Clang.m_ClangGetRangeEnd(
                m_Clang.m_ClangGetCursorExtent(m_Clang.m_ClangCursorGetArgument(cursor, static_cast<unsigned>(i)))));
            for (auto site = sites.upper_bound(window); site != sites.end() && site->first <= k_End; ++site)
            {
                if (std::string_view(SalKind(site->second.m_Name)) == "nullable")
                {
                    continue;
                }
                std::string why;
                contract = SalContract(site->second, cParams, why);
                if (!why.empty())
                {
                    Skip("contract", name, Cat("parameter ", k_CParam, ": ", why, " (raw declaration only)"));
                }
            }
            window = std::max(window, k_End);
        }
        if (stated && stated->contains(k_CParam))
        {
            Contract over = stated->at(k_CParam);
            if ((over.m_Kind.starts_with("reads") || over.m_Kind.starts_with("writes")) &&
                !SalLength(over.m_Len, cParams))
            {
                Skip("contract", name,
                     "parameter " + k_CParam + ": overlay length " + over.m_Len +
                         " names no parameter (raw declaration only)");
                over = {"unknown", ""};
            }
            contract = MergeContract(Cat(name, ".", k_CParam), contract, over);
        }
        if (contract && contract->m_Kind == "unknown" && stated && stated->contains(k_CParam) &&
            stated->at(k_CParam).m_Kind == "unknown")
        {
            Skip("contract", name, "parameter " + k_CParam + ": overlay marks it unknown (raw declaration only)");
        }
        const auto k_Mapped = MapParam(m_Clang.m_ClangGetArgType(k_Type, static_cast<unsigned>(i)), reason);
        if (!k_Mapped)
        {
            Skip("function", name, reason);
            return;
        }
        std::string param;
        if (i < m_Clang.m_ClangCursorGetNumArguments(cursor))
        {
            param = Spelling(m_Clang.m_ClangCursorGetArgument(cursor, static_cast<unsigned>(i)));
        }
        param = AsciiCIdentifier(param) ? AgniName(param) : "";
        if (param.empty() || !paramNames.insert(param).second)
        {
            param = "arg" + std::to_string(i);
            paramNames.insert(param);
        }
        params << (i ? ", " : "") << param << ": " << *k_Mapped;
        types << (i ? ", " : "") << *k_Mapped;
        layout += (i ? ", " : "") + Part(param, m_Clang.m_ClangGetArgType(k_Type, static_cast<unsigned>(i)), contract);
    }
    std::string result;
    const CXType k_ResultType = m_Clang.m_ClangGetResultType(k_Type);
    if (m_Clang.m_ClangGetCanonicalType(k_ResultType).m_Kind != k_CxTypeVoid)
    {
        const auto k_Mapped = MapType(k_ResultType, Use::Value, reason);
        if (!k_Mapped)
        {
            Skip("function", name, reason);
            return;
        }
        result = ": " + *k_Mapped;
    }
    const std::string k_AgniName = AgniName(logical);
    if (!Claim(k_AgniName, "function", name))
    {
        return;
    }
    std::ostringstream item;
    if (k_AgniName != name)
    {
        item << "@link::name(\"" << name << "\")\n";
    }
    item << "pub extern " << abi << " fn " << k_AgniName << "(" << params.str() << ")" << result << ";\n";
    m_Items.push_back(item.str());
    if (!m_DylibTable.empty())
    {
        TableField(k_AgniName, name, abi, types.str(), result);
    }
    // Ownership of pointers is not in a C header: always "unknown" (a 9e
    // overlay may say).
    std::string conv = abi;
    std::ranges::transform(conv, conv.begin(),
                           [](unsigned char ch)
                           {
                               return static_cast<char>(std::tolower(ch));
                           });
    std::string extra = "linkage = \"external\"\nconv = \"" + conv + "\"\nownership = \"unknown\"\n";
    extra += "params = [" + layout + "]\n";
    if (const std::string k_Null = Nullability(k_ResultType); !k_Null.empty())
    {
        extra += "result_nullability = " + TomlQuote(k_Null) + "\n";
    }
    if (resultContract)
    {
        extra += "result_contract = " + TomlQuote(resultContract->m_Kind) + "\n";
    }
    Note("function", k_AgniName, name, Origin(cursor), extra);
}

// `c struct` / `c union` for a record definition; `agni_name` is its Agni
// name (the typedef name for an anonymous `typedef struct { .. } T;`). A
// bit-field binds as `@layout::bits(N)` (H3 storage layout = the C layout,
// D-C253). RF1.e: the first named field of a record, looking through leading
// anonymous members; it sits at the record's offset 0, so the enclosing
// record's offset of it is the member's.
auto Generator::FirstLeafField(CXCursor recordCursor) -> std::string
{
    std::pair<Generator*, std::string> state{this, {}};
    m_Clang.m_ClangVisitChildren(
        recordCursor,
        [](CXCursor child, CXCursor, CXClientData data)
        {
            auto& s = *static_cast<std::pair<Generator*, std::string>*>(data);
            if (child.m_Kind == k_CxCursorFieldDecl)
            {
                s.second = s.first->Spelling(child);
                return CxChildVisitBreak;
            }
            if ((child.m_Kind == k_CxCursorStructDecl || child.m_Kind == k_CxCursorUnionDecl) &&
                s.first->m_Clang.m_ClangCursorIsAnonymousRecordDecl(child))
            {
                s.second = s.first->FirstLeafField(child);
                return CxChildVisitBreak;
            }
            return CxChildVisitContinue;
        },
        &state);
    return state.second;
}

void Generator::Record(CXCursor cursor, const std::string& cName, const std::string& sourceName)
{
    const Location k_Where = CursorLocation(cursor);
    if (m_Records.contains(k_Where))
    {
        return;
    }
    const std::string k_Kind = cursor.m_Kind == k_CxCursorUnionDecl ? "union" : "struct";
    if (!AsciiCIdentifier(sourceName))
    {
        m_Records[k_Where] = "";
        Skip(k_Kind, sourceName, "name is not an ASCII C identifier");
        return;
    }
    if (m_Com && k_Kind == "struct" && sourceName == "_GUID")
    {
        // H9.3b: the SDK GUID is std::os::windows::com::Guid (same C layout), so
        // IIDs and `REFIID` parameters meet `Interface.iid()` without a cast.
        m_Records[k_Where] = "com::Guid";
        m_ComGuid = true;
        return;
    }
    const std::string k_AgniName = AgniName(sourceName);
    // Registered first so a self-referential field (`struct Node* next`)
    // resolves.
    m_Records[k_Where] = k_AgniName;
    // H9.3b: `XVtbl` in COM mode: its function-pointer fields are X's method
    // slots.
    const std::string k_VtblOf = m_Com && k_Kind == "struct" && k_AgniName.size() > 4 && k_AgniName.ends_with("Vtbl")
                                     ? k_AgniName.substr(0, k_AgniName.size() - 4)
                                     : std::string();
    struct Fields
    {
        Generator* m_Self;
        std::ostringstream m_Body;
        std::string m_Layout; // manifest `fields`
        std::string m_Reason;
        std::set<std::string> m_Names;
        bool m_InUnion;
        bool m_Ok = true;
        long long m_NaturalAlign = 1; // max field alignment (C natural record alignment)
        struct Placed
        {
            CXType m_Type;
            long long m_OffsetBits;
            long long m_Width; // bit-field width, -1 for an ordinary field
        };
        std::vector<Placed> m_Offsets;
        std::string m_VtblOf;         // H9.3b: the interface whose vtable this is
        std::vector<ComSlot> m_Slots; // its method slots
        std::string m_AgniName;       // this record's Agni name (anonymous members' prefix)
        int m_Anonymous = 0;          // anonymous members so far
        bool m_Partial = false;       // H9.3d: a slot bound as untyped `void*?`
    } fields{this,     {}, {},         {}, {},   cursor.m_Kind == k_CxCursorUnionDecl, true, 1, {},
             k_VtblOf, {}, k_AgniName, 0,  false};
    m_Clang.m_ClangVisitChildren(
        cursor,
        [](CXCursor child, CXCursor parent, CXClientData data)
        {
            auto& state = *static_cast<Fields*>(data);
            Generator& g = *state.m_Self;
            if ((child.m_Kind == k_CxCursorStructDecl || child.m_Kind == k_CxCursorUnionDecl) &&
                g.m_Clang.m_ClangCursorIsAnonymousRecordDecl(child))
            {
                // RF1.e (D-C375): a C11 anonymous member (`union { WORD AllFlags;
                // struct
                // {..}; };`) has no FieldDecl here (dropping it would shift every
                // later field). It binds as a synthesized named record `Outer_N` in
                // a field `anonymous` / `anonymousN`, at its first leaf field's
                // offset.
                const int k_Index = state.m_Anonymous++;
                const std::string k_InnerSource = state.m_AgniName + "_" + std::to_string(k_Index);
                g.Record(child, "", k_InnerSource);
                const std::string k_Inner = g.m_Records[g.CursorLocation(child)];
                if (k_Inner.empty())
                {
                    state.m_Reason = "anonymous member " + k_InnerSource + " is not bound (see its line)";
                    state.m_Ok = false;
                    return CxChildVisitBreak;
                }
                const std::string k_Leaf = g.FirstLeafField(child);
                const long long k_Offset =
                    k_Leaf.empty()
                        ? -1
                        : g.m_Clang.m_ClangTypeGetOffsetOf(g.m_Clang.m_ClangGetCursorType(parent), k_Leaf.c_str());
                const std::string k_Name = k_Index == 0 ? "anonymous" : "anonymous" + std::to_string(k_Index);
                if (k_Offset < 0 || !state.m_Names.insert(k_Name).second)
                {
                    state.m_Reason = "anonymous member " + k_InnerSource + " has no field slot";
                    state.m_Ok = false;
                    return CxChildVisitBreak;
                }
                const CXType k_InnerType = g.m_Clang.m_ClangGetCursorType(child);
                state.m_NaturalAlign = std::max(state.m_NaturalAlign, g.m_Clang.m_ClangTypeGetAlignOf(k_InnerType));
                state.m_Offsets.push_back({k_InnerType, k_Offset, -1});
                state.m_Body << "    pub " << k_Name << ": " << k_Inner << ";\n";
                state.m_Layout += (state.m_Layout.empty() ? "" : ", ") + std::string("{ name = ") + TomlQuote(k_Name) +
                                  ", offset_bits = " + std::to_string(k_Offset) + " }";
                return CxChildVisitContinue;
            }
            if (child.m_Kind != k_CxCursorFieldDecl)
            {
                return CxChildVisitContinue;
            }
            const std::string k_Field = g.Spelling(child);
            std::string bits;
            if (g.m_Clang.m_ClangCursorIsBitField(child))
            {
                if (k_Field.empty())
                {
                    state.m_Reason = "an unnamed (padding) bit-field is not bound yet";
                    state.m_Ok = false;
                    return CxChildVisitBreak;
                }
                if (state.m_InUnion)
                {
                    // E0801: `@layout::bits` is for struct / c struct fields only.
                    state.m_Reason = "a bit-field in a union is not bound yet";
                    state.m_Ok = false;
                    return CxChildVisitBreak;
                }
                bits = "@layout::bits(" + std::to_string(g.m_Clang.m_ClangGetFieldDeclBitWidth(child)) + ") ";
            }
            if (!AsciiCIdentifier(k_Field))
            {
                state.m_Reason = "a field name is not an ASCII C identifier";
                state.m_Ok = false;
                return CxChildVisitBreak;
            }
            const CXType k_FieldType = g.m_Clang.m_ClangGetCursorType(child);
            std::optional<std::string> mapped;
            const CXType k_Canonical = g.m_Clang.m_ClangGetCanonicalType(k_FieldType);
            if (!bits.empty() && k_Canonical.m_Kind == k_CxTypeEnum)
            {
                // E0842: `bits` needs an integer field type, so a bit-field of enum
                // type binds as the enum's integer type (same storage in C).
                const char* integer = Scalar(g.m_Clang
                                                 .m_ClangGetCanonicalType(g.m_Clang.m_ClangGetEnumDeclIntegerType(
                                                     g.m_Clang.m_ClangGetTypeDeclaration(k_Canonical)))
                                                 .m_Kind);
                if (integer && std::string_view(integer) != "c_bool")
                {
                    mapped = integer;
                }
                else
                {
                    state.m_Reason = "an enum bit-field has no " + std::string(BrandTitle()) + " integer type";
                }
            }
            else if (!state.m_VtblOf.empty() && k_Canonical.m_Kind == k_CxTypePointer &&
                     g.m_Clang.m_ClangGetCanonicalType(g.m_Clang.m_ClangGetPointeeType(k_Canonical)).m_Kind ==
                         k_CxTypeFunctionProto)
            {
                // H9.3b: a method slot: never null in a live vtable, `this`
                // non-null.
                const CXType k_Function = g.Unwrap(g.m_Clang.m_ClangGetPointeeType(k_FieldType));
                g.m_ComThis = state.m_VtblOf;
                g.m_ComSlot = true;
                std::vector<std::string> types;
                mapped = g.FnPointer(k_Function, state.m_Reason, &types);
                g.m_ComSlot = false;
                g.m_ComThis.clear();
                const bool k_Typed = mapped.has_value();
                if (!k_Typed)
                {
                    // One unbindable method (an unbound parameter type) must not drop
                    // the interface: every slot is one pointer, so the slot stays as
                    // an untyped `void*?` (same layout) and only that method gets no
                    // wrapper.
                    g.Skip("method", k_Field, "of " + state.m_VtblOf + ": " + state.m_Reason);
                    state.m_Reason.clear();
                    mapped = "void*?";
                    state.m_Partial = true;
                    state.m_Body << "    /// Not bound (see the skip line); layout only.\n";
                }
                const Location k_At = g.CursorLocation(child);
                ComSlot slot{k_Field, k_Function, {}, k_At.m_File, k_At.m_Offset, {}, std::move(types)};
                std::pair<Generator*, ComSlot*> names{&g, &slot};
                g.m_Clang.m_ClangVisitChildren(
                    child,
                    [](CXCursor parm, CXCursor, CXClientData data)
                    {
                        const auto& s = *static_cast<std::pair<Generator*, ComSlot*>*>(data);
                        if (parm.m_Kind == k_CxCursorParmDecl)
                        {
                            s.second->m_Params.push_back(s.first->Spelling(parm));
                            const unsigned k_From =
                                s.second->m_Windows.empty() ? s.second->m_Begin : s.second->m_Windows.back().second;
                            s.second->m_Windows.emplace_back(k_From,
                                                             s.first->OffsetOf(s.first->m_Clang.m_ClangGetRangeEnd(
                                                                 s.first->m_Clang.m_ClangGetCursorExtent(parm))));
                        }
                        return CxChildVisitContinue;
                    },
                    &names);
                if (k_Typed)
                {
                    state.m_Slots.push_back(std::move(slot));
                }
            }
            else
            {
                // RF1.e (D-C375): a named field of an unnamed record type (`struct
                // { UINT Slot; } VertexBuffer;`, also an array of one) binds that
                // record as `Outer_field` first, so map_type finds it.
                CXType element = k_Canonical;
                while (element.m_Kind == k_CxTypeConstantArray)
                {
                    element = g.m_Clang.m_ClangGetCanonicalType(g.m_Clang.m_ClangGetArrayElementType(element));
                }
                if (element.m_Kind == k_CxTypeRecord)
                {
                    const CXCursor k_Definition =
                        g.m_Clang.m_ClangGetCursorDefinition(g.m_Clang.m_ClangGetTypeDeclaration(element));
                    if (!g.Invalid(k_Definition) && g.m_Clang.m_ClangCursorIsAnonymous(k_Definition) &&
                        !g.m_Clang.m_ClangCursorIsAnonymousRecordDecl(k_Definition))
                    {
                        g.Record(k_Definition, "", state.m_AgniName + "_" + k_Field);
                    }
                }
                mapped = g.MapType(k_FieldType, Use::Field, state.m_Reason);
                if (!mapped && k_Canonical.m_Kind == k_CxTypePointer)
                {
                    const CXType k_Pointee =
                        g.m_Clang.m_ClangGetCanonicalType(g.m_Clang.m_ClangGetPointeeType(k_Canonical));
                    if (k_Pointee.m_Kind == k_CxTypeFunctionProto && g.m_Clang.m_ClangIsFunctionTypeVariadic(k_Pointee))
                    {
                        state.m_Reason.clear();
                        mapped = "void*?";
                        state.m_Body << "    /// Not bound (variadic function pointer); "
                                        "layout only.\n";
                    }
                }
            }
            if (!mapped)
            {
                state.m_Ok = false;
                return CxChildVisitBreak;
            }
            const std::string k_Name = AgniName(k_Field);
            if (!state.m_Names.insert(k_Name).second)
            {
                state.m_Reason = "field " + k_Field + " maps to a " + std::string(BrandTitle()) + " name already taken";
                state.m_Ok = false;
                return CxChildVisitBreak;
            }
            state.m_NaturalAlign = std::max(state.m_NaturalAlign, g.m_Clang.m_ClangTypeGetAlignOf(k_FieldType));
            state.m_Offsets.push_back({k_FieldType, g.m_Clang.m_ClangCursorGetOffsetOfField(child),
                                       bits.empty() ? -1 : g.m_Clang.m_ClangGetFieldDeclBitWidth(child)});
            state.m_Body << "    " << bits << "pub " << k_Name << ": " << *mapped << ";\n";
            std::string entry = "{ name = " + TomlQuote(k_Name) +
                                ", offset_bits = " + std::to_string(g.m_Clang.m_ClangCursorGetOffsetOfField(child));
            if (!bits.empty())
            {
                entry += ", bits = " + std::to_string(g.m_Clang.m_ClangGetFieldDeclBitWidth(child));
            }
            if (const std::string k_Null = g.Nullability(k_FieldType); !k_Null.empty())
            {
                entry += ", nullability = " + TomlQuote(k_Null);
            }
            state.m_Layout += (state.m_Layout.empty() ? "" : ", ") + entry + " }";
            return CxChildVisitContinue;
        },
        &fields);
    if (fields.m_Ok && fields.m_Body.str().empty())
    {
        fields.m_Reason = "a record without fields has no C layout";
        fields.m_Ok = false;
    }
    // R6a.9d: `__declspec(align(16))` / `_Alignas` on the record ->
    // `@layout::align(N)`,
    // `#pragma pack(N)` -> `@layout::packed(N)`. Then every non-bit-field
    // offset and the size must be the natural layout under that rule; else (an
    // aligned field) skip, never emit a record whose Agni layout differs from
    // clang's.
    const CXType k_RecordType = m_Clang.m_ClangGetCursorType(cursor);
    const long long k_Size = m_Clang.m_ClangTypeGetSizeOf(k_RecordType);
    const long long k_Align = m_Clang.m_ClangTypeGetAlignOf(k_RecordType);
    std::string directive;
    long long cap = 0;
    if (fields.m_Ok && k_Align > fields.m_NaturalAlign)
    {
        directive = "@layout::align(" + std::to_string(k_Align) + ")\n";
    }
    else if (fields.m_Ok && k_Align < fields.m_NaturalAlign)
    {
        directive = "@layout::packed(" + std::to_string(k_Align) + ")\n";
        cap = k_Align;
        if (k_Kind == "union")
        {
            // E0801: `@layout::packed` is for struct / c struct only, and an
            // unpacked union would claim a larger alignment than C's (RF1.e:
            // `#pragma pack` anonymous unions in winnt.h).
            fields.m_Reason = "a packed union is not bound yet";
            fields.m_Ok = false;
        }
    }
    if (fields.m_Ok)
    {
        // In bits. An ordinary field sits exactly at the next aligned offset; a
        // bit-field may share a unit, so it only must not start past the next
        // aligned unit (a larger gap = a member clang has but the visit did not
        // see, e.g. an MS anonymous `TOUCHPAD_PARAMETERS_V1;` member). The end,
        // rounded to the alignment, is the size.
        long long end = 0;
        for (const auto& placed : fields.m_Offsets)
        {
            long long fieldAlign = m_Clang.m_ClangTypeGetAlignOf(placed.m_Type);
            if (cap)
            {
                fieldAlign = std::min(fieldAlign, cap);
            }
            const long long k_Unit = fieldAlign * 8;
            const long long k_Next = fields.m_InUnion ? 0 : (end + k_Unit - 1) / k_Unit * k_Unit;
            const bool k_PlacedOk = placed.m_Width < 0 ? placed.m_OffsetBits == k_Next : placed.m_OffsetBits <= k_Next;
            if (!k_PlacedOk)
            {
                fields.m_Ok = false;
                break;
            }
            const long long k_TypeBits = m_Clang.m_ClangTypeGetSizeOf(placed.m_Type) * 8;
            if (placed.m_Width < 0)
            {
                end = std::max(end, placed.m_OffsetBits + k_TypeBits);
            }
            else if (m_Windows && k_TypeBits > 0)
            {
                // MSVC: a bit-field owns its whole storage unit.
                end = std::max(end, placed.m_OffsetBits / k_TypeBits * k_TypeBits + k_TypeBits);
            }
            else
            {
                end = std::max(end, placed.m_OffsetBits + placed.m_Width);
            }
        }
        if (fields.m_Ok && ((end + 7) / 8 + k_Align - 1) / k_Align * k_Align != k_Size)
        {
            fields.m_Ok = false;
        }
        if (!fields.m_Ok)
        {
            fields.m_Reason = "a field alignment attribute or hidden member is not bound yet";
        }
    }
    if (!fields.m_Ok)
    {
        m_Records[k_Where] = "";
        Skip(k_Kind, cName.empty() ? sourceName : cName, fields.m_Reason);
        return;
    }
    if (!Claim(k_AgniName, k_Kind, sourceName))
    {
        m_Records[k_Where] = "";
        return;
    }
    std::string head = "pub c " + k_Kind + " " + k_AgniName;
    std::string body = fields.m_Body.str();
    if (!k_VtblOf.empty())
    {
        m_ComVtbls[k_AgniName] = std::move(fields.m_Slots);
        if (fields.m_Partial)
        {
            m_ComPartial.insert(k_AgniName);
        }
    }
    // H9.3b: `X { lpVtbl: XVtbl* }` is a COM interface: the vtable pointer is
    // never null, and with an IID (DEFINE_GUID IID_X) X conforms to
    // com::Interface. H9.3e (D-C352): a sealed plain struct (private fields +
    // com::Sealed -> not constructible, readable or Copy outside this module),
    // so a `&X` is always a live object's interface.
    if (m_Com && k_Kind == "struct" &&
        (body == "    pub lpVtbl: (const " + k_AgniName + "Vtbl*)?;\n" ||
         body == "    pub lpVtbl: " + k_AgniName + "Vtbl*?;\n"))
    {
        head = "pub struct " + k_AgniName;
        body = "    lpVtbl: const " + k_AgniName + "Vtbl*;\n    com_seal: com::Sealed;\n";
        m_ComInterfaces.push_back(k_AgniName);
        if (m_Guids.contains(k_AgniName) && !m_BadGuids.contains(k_AgniName))
        {
            head = "/// SAFETY(ffi): The sealed interface belongs to a live COM "
                   "object, "
                   "its IID is\n/// IID_" +
                   k_AgniName + " from the bound headers; the vtable pointer comes first.\n" + head +
                   " impl unsafe com::Interface";
            m_ComWithIid.insert(k_AgniName);
        }
    }
    m_Items.push_back(directive + head + " {\n" + body + "}\n");
    Note(k_Kind, k_AgniName, cName.empty() ? sourceName : cName, Origin(cursor),
         "size = " + std::to_string(k_Size) + "\nalign = " + std::to_string(k_Align) + "\nfields = [" +
             fields.m_Layout + "]\n");
}

void Generator::TypedefDecl(CXCursor cursor, const std::string& name)
{
    const Location k_Where = CursorLocation(cursor);
    if (m_Typedefs.contains(k_Where))
    {
        return;
    }
    if (WellKnown(name))
    {
        m_Typedefs[k_Where] = WellKnown(name);
        return;
    }
    const CXType k_Declared = m_Clang.m_ClangGetTypedefDeclUnderlyingType(cursor);
    const CXType k_Underlying = Unwrap(k_Declared);
    if (k_Underlying.m_Kind == k_CxTypeRecord)
    {
        const CXCursor k_Declaration = m_Clang.m_ClangGetTypeDeclaration(k_Underlying);
        if (m_Clang.m_ClangCursorIsAnonymous(k_Declaration))
        {
            // `typedef struct { .. } T;` -> `c struct T` (union alike).
            Record(k_Declaration, "", name);
            m_Typedefs[k_Where] = m_Records[CursorLocation(k_Declaration)];
            return;
        }
        const CXCursor k_Definition = m_Clang.m_ClangGetCursorDefinition(k_Declaration);
        const std::string k_Tag = Spelling(k_Declaration);
        if (Invalid(k_Definition) && AsciiCIdentifier(name) && !m_Opaques.contains(k_Tag))
        {
            // `typedef struct T_s T;` with no definition -> `c opaque T` for both
            // names.
            if (!Claim(AgniName(name), "opaque typedef", name))
            {
                m_Typedefs[k_Where] = "";
                return;
            }
            m_Opaques[k_Tag] = AgniName(name);
            m_OpaqueNames.insert(AgniName(name));
            m_Typedefs[k_Where] = AgniName(name);
            m_Items.push_back("pub c opaque " + AgniName(name) + ";\n");
            Note("opaque", AgniName(name), name, Origin(cursor));
            return;
        }
        if (Invalid(k_Definition) && m_Opaques.contains(k_Tag) && m_Opaques[k_Tag] == name)
        {
            m_Typedefs[k_Where] = m_Opaques[k_Tag];
            return;
        }
        if (!Invalid(k_Definition) && Spelling(k_Definition) == name)
        {
            // `typedef struct T T;`: same name, the record item stands for both.
            Record(k_Definition, name, name);
            if (const std::string& agniName = m_Records[CursorLocation(k_Definition)]; !agniName.empty())
            {
                m_Typedefs[k_Where] = agniName;
                return;
            }
        }
    }
    if (k_Underlying.m_Kind == k_CxTypeEnum)
    {
        const CXCursor k_Declaration = m_Clang.m_ClangGetTypeDeclaration(k_Underlying);
        const CXCursor k_Definition = m_Clang.m_ClangGetCursorDefinition(k_Declaration);
        if (!Invalid(k_Definition) &&
            (m_Clang.m_ClangCursorIsAnonymous(k_Definition) || Spelling(k_Definition) == name))
        {
            // `typedef enum { .. } T;` / `typedef enum T T;` -> `c enum T`.
            EnumDecl(k_Definition, name);
            m_Typedefs[k_Where] = m_Enums[CursorLocation(k_Definition)];
            return;
        }
    }
    if (!AsciiCIdentifier(name))
    {
        m_Typedefs[k_Where] = "";
        Skip("typedef", name, "name is not an ASCII C identifier");
        return;
    }
    if (m_HandleSites.contains(Expansion(cursor)))
    {
        // VK_DEFINE_NON_DISPATCHABLE_HANDLE: a 64-bit handle value (a pointer to
        // an opaque struct on 64-bit targets, uint64_t elsewhere), never
        // dereferenced -> `distinct`.
        const std::string k_AgniName = AgniName(name);
        if (m_Clang.m_ClangTypeGetSizeOf(k_Underlying) != 8)
        {
            m_Typedefs[k_Where] = "";
            Skip("typedef", name, "handle is not 64 bits wide");
            return;
        }
        if (!Claim(k_AgniName, "handle", name))
        {
            m_Typedefs[k_Where] = "";
            return;
        }
        m_Typedefs[k_Where] = k_AgniName;
        m_Distincts.insert(k_AgniName);
        m_Items.push_back("pub distinct " + k_AgniName + ": u64;\n");
        Note("handle", k_AgniName, name, Origin(cursor), "repr = \"u64\"\n");
        return;
    }
    std::string reason;
    // A typedef of an incomplete record (`typedef struct T_s T;`, or chained
    // `typedef T U;`) aliases the opaque type and stays pointer-only.
    const CXType k_CanonUnderlying = m_Clang.m_ClangGetCanonicalType(k_Underlying);
    const bool k_OpaqueAlias =
        k_CanonUnderlying.m_Kind == k_CxTypeRecord &&
        Invalid(m_Clang.m_ClangGetCursorDefinition(m_Clang.m_ClangGetTypeDeclaration(k_CanonUnderlying)));
    const auto k_Mapped = FixedHresult(name, k_Underlying)
                              ? std::optional<std::string>{"i32"}
                              : MapType(k_Underlying, k_OpaqueAlias ? Use::Pointee : Use::Alias, reason);
    if (!k_Mapped)
    {
        m_Typedefs[k_Where] = "";
        Skip("typedef", name, reason);
        return;
    }
    const std::string k_AgniName = AgniName(name);
    // C11 6.7p3: a typedef may be restated with the same type (windows.h `INT`,
    // `__C_ASSERT__`); the restatement aliases the first item, a different type
    // is E0611. Same type = same mapped text or same canonical C type (wtypes.h
    // `typedef USHORT LANGID;` vs winnt.h `typedef WORD LANGID;`, both
    // `unsigned short`).
    const std::string k_Canonical =
        Text(m_Clang, m_Clang.m_ClangGetTypeSpelling(m_Clang.m_ClangGetCanonicalType(k_Declared)));
    if (const auto k_It = m_TypedefTexts.find(k_AgniName);
        k_It != m_TypedefTexts.end() && (k_It->second == *k_Mapped || m_TypedefCanonical.at(k_AgniName) == k_Canonical))
    {
        m_Typedefs[k_Where] = k_AgniName;
        return;
    }
    if (!Claim(k_AgniName, "typedef", name))
    {
        m_Typedefs[k_Where] = "";
        return;
    }
    m_TypedefTexts[k_AgniName] = *k_Mapped;
    m_TypedefCanonical[k_AgniName] = k_Canonical;
    if (k_OpaqueAlias)
    {
        m_OpaqueNames.insert(k_AgniName);
    }
    m_Typedefs[k_Where] = k_AgniName;
    m_Items.push_back("pub type " + k_AgniName + " = " + *k_Mapped + ";\n");
    const std::string k_Null = Nullability(k_Declared);
    Note("typedef", k_AgniName, name, Origin(cursor),
         k_Null.empty() ? std::string() : "nullability = " + TomlQuote(k_Null) + "\n");
}

} // namespace Agni::BindC
