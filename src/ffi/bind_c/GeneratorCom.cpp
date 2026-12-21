#include "ffi/bind_c/Generator.hpp"
#include "ffi/bind_c/BindC.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::BindC
{

// H9.3b: `DEFINE_GUID(IID_X, l, w1, w2, b1, .., b8)` in a bound header: X's
// IID. Header text is untrusted: exactly 12 arguments, each part an integer
// literal within its C type, the name an `IID_` identifier; two different
// values for one name drop the IID (no guessing).
void Generator::DefineGuid(const std::vector<std::string>& args)
{
    if (args.size() != 12 || !args[0].starts_with("IID_") || !AsciiCIdentifier(args[0]))
    {
        return;
    }
    std::array<unsigned long long, 11> parts{};
    for (size_t i = 0; i < 11; ++i)
    {
        std::string_view literal = args[i + 1];
        while (!literal.empty() && std::string_view("uUlL").find(literal.back()) != std::string_view::npos)
        {
            literal.remove_suffix(1);
        }
        int base = 10;
        if (literal.starts_with("0x") || literal.starts_with("0X"))
        {
            literal.remove_prefix(2);
            base = 16;
        }
        const unsigned long long k_Limit = i == 0 ? 0xFFFFFFFFull : i < 3 ? 0xFFFFull : 0xFFull;
        const auto [k_End, k_Error] = std::from_chars(literal.data(), literal.data() + literal.size(), parts[i], base);
        if (literal.empty() || k_Error != std::errc() || k_End != literal.data() + literal.size() || parts[i] > k_Limit)
        {
            return;
        }
    }
    RecordGuid(args[0].substr(4), parts);
}

void Generator::RecordGuid(const std::string& name, const std::array<unsigned long long, 11>& parts)
{
    if (const auto [k_It, k_Fresh] = m_Guids.emplace(name, parts); !k_Fresh && k_It->second != parts)
    {
        m_BadGuids.insert(name);
    }
}

// H9.3b: MIDL headers (wincodec.h, objidlbase.h) carry most IIDs only as
// `MIDL_INTERFACE("8-4-4-4-12") X` in their C++ section, which a C parse
// never expands; the bound file's raw text is scanned for that exact shape.
// Untrusted text: the uuid is exactly 36 characters of hex digits and dashes
// at fixed positions, the name an ASCII identifier of at most 256 bytes;
// anything else is ignored. Same conflict rule as DEFINE_GUID.
void Generator::ScanMidl(std::string_view text)
{
    static constexpr std::string_view k_Open = "MIDL_INTERFACE(\"";
    for (size_t at = text.find(k_Open); at != std::string_view::npos; at = text.find(k_Open, at + 1))
    {
        size_t i = at + k_Open.size();
        if (text.size() - i < 38 || text.substr(i + 36, 2) != "\")")
        {
            continue;
        }
        const std::string_view k_Uuid = text.substr(i, 36);
        i += 38;
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n'))
        {
            ++i;
        }
        size_t end = i;
        while (end < text.size() && end - i <= 256 &&
               (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_'))
        {
            ++end;
        }
        const std::string k_Name(text.substr(i, end - i));
        if (k_Name.empty() || k_Name.size() > 256 || !AsciiCIdentifier(k_Name))
        {
            continue;
        }
        std::array<unsigned long long, 11> parts{};
        if (ParseUuid(k_Uuid, parts))
        {
            RecordGuid(k_Name, parts);
        }
    }
}

auto Generator::ParseUuid(std::string_view uuid, std::array<unsigned long long, 11>& parts) -> bool
{
    // Groups: 8-4-4-4-12; parts 3..10 are the last 16 digits as bytes.
    static constexpr std::array<std::pair<size_t, size_t>, 11> k_Spans{
        {{0, 8}, {9, 4}, {14, 4}, {19, 2}, {21, 2}, {24, 2}, {26, 2}, {28, 2}, {30, 2}, {32, 2}, {34, 2}}};
    if (uuid.size() != 36 || uuid[8] != '-' || uuid[13] != '-' || uuid[18] != '-' || uuid[23] != '-')
    {
        return false;
    }
    for (size_t k = 0; k < k_Spans.size(); ++k)
    {
        const std::string_view k_Digits = uuid.substr(k_Spans[k].first, k_Spans[k].second);
        for (const char k_C : k_Digits)
        {
            if (!std::isxdigit(static_cast<unsigned char>(k_C)))
            {
                return false;
            }
        }
        std::from_chars(k_Digits.data(), k_Digits.data() + k_Digits.size(), parts[k], 16);
    }
    return true;
}

auto Generator::Hex(unsigned long long value) -> std::string
{
    char buffer[24];
    std::snprintf(buffer, sizeof buffer, "0x%llx", value);
    return buffer;
}

// H9.3b: after the visit (slots and interfaces are both known): per interface
// its IID, the overlay's Share / Transfer grants, and one wrapper method per
// non-IUnknown slot.
void Generator::ComFinish()
{
    for (const std::string& iface : m_ComInterfaces)
    {
        if (m_ComWithIid.contains(iface))
        {
            const auto& g = m_Guids.at(iface);
            std::string bytes;
            for (size_t i = 3; i < 11; ++i)
            {
                bytes += (i > 3 ? ", " : "") + Hex(g[i]);
            }
            m_Items.push_back(Cat("pub fn ", iface, ".iid(): com::Guid {\n    return com::Guid { ",
                                  "data1: ", Hex(g[0]), ", data2: ", Hex(g[1]), ", data3: ", Hex(g[2]), ", data4: [",
                                  bytes, "] };\n}\n"));
        }
        else
        {
            Skip("interface", iface,
                 m_BadGuids.contains(iface) ? Cat("IID_", iface,
                                                  " is defined twice with different values: no "
                                                  "com::Interface")
                                            : Cat("no DEFINE_GUID IID_", iface, " or MIDL_INTERFACE(..) ", iface,
                                                  " in the bound headers: no com::Interface"));
        }
        if (m_Overlay)
        {
            if (const auto k_It = m_Overlay->m_Interfaces.find(iface); k_It != m_Overlay->m_Interfaces.end())
            {
                // D-C75: the citation is the invariant (overlay strings are
                // printable, one line, bounded by the reader).
                if (!k_It->second.m_Transfer.empty())
                {
                    m_Items.push_back("/// SAFETY(ffi): " + k_It->second.m_Transfer + "\n" + iface +
                                      " impl unsafe Transfer;\n");
                }
                if (!k_It->second.m_Share.empty())
                {
                    m_Items.push_back("/// SAFETY(ffi): " + k_It->second.m_Share + "\n" + iface +
                                      " impl unsafe Share;\n");
                }
            }
        }
        const auto k_Slots = m_ComVtbls.find(iface + "Vtbl");
        if (k_Slots == m_ComVtbls.end())
        {
            continue;
        }
        std::set<std::string> methods{"iid"};
        for (const ComSlot& slot : k_Slots->second)
        {
            if (slot.m_Name == "QueryInterface" || slot.m_Name == "AddRef" || slot.m_Name == "Release")
            {
                continue; // Com<T> owns these
            }
            if (!methods.insert(AgniName(slot.m_Name)).second)
            {
                Skip("method", slot.m_Name, "of " + iface + ": a second slot with this name");
                continue;
            }
            std::string reason;
            m_ComSlot = true;
            auto wrapper = ComWrapper(iface, slot, reason);
            m_ComSlot = false;
            if (wrapper)
            {
                m_Items.push_back(std::move(*wrapper));
            }
            else
            {
                Skip("method", slot.m_Name, Cat("of ", iface, ": ", reason));
            }
        }
        if (m_ComImplement.contains(iface))
        {
            std::string reason;
            if (auto server = ComServer(iface, m_ComImplement.at(iface), k_Slots->second, methods, reason))
            {
                m_Items.push_back(std::move(*server));
            }
            else
            {
                Skip("interface", iface,
                     "no " + std::string(BrandTitle()) + " implementation (X.implement): " + reason);
            }
        }
    }
    for (const auto& [k_Name, k_Bases] : m_ComImplement)
    {
        if (std::ranges::find(m_ComInterfaces, k_Name) == m_ComInterfaces.end())
        {
            Skip("interface", k_Name, "--com-implement names no bound COM interface");
        }
    }
}

// A public C record or enum need not promise Copy. Both wrappers and server
// thunks forward these by-value arguments exactly once.
auto Generator::MoveComValue(CXType arg) -> bool
{
    const auto k_Kind = m_Clang.m_ClangGetCanonicalType(arg).m_Kind;
    return k_Kind == k_CxTypeRecord || k_Kind == k_CxTypeEnum;
}

// H9.3d (D-C73, D-C398): Agni-implemented `iface` objects. `ifaceImpl` = one
// method per slot after IUnknown's with the slot's raw C parameters (callers
// are foreign code), one generic `extern C` thunk per slot over
// `com::Object<ifaceVtbl, T>`, and `iface.implement(value)` building the
// vtable. QueryInterface answers IUnknown, `iface` and each base the caller
// listed (`--com-implement X:Base`, D-C399; libclang gives C vtables no base
// list, and a same-shape unrelated interface must not answer S_OK). A listed
// base needs an IID and slots of its own whose slot list (names + types after
// `this`) starts `iface`'s (never an IUnknown-only marker such as
// IAgileObject: that is a promise), since the object hands out one pointer
// for all of them.
auto Generator::ComServer(const std::string& iface, const std::vector<std::string>& bases,
                          const std::vector<ComSlot>& slots, std::set<std::string>& methods, std::string& reason)
    -> std::optional<std::string>
{
    const std::string k_Vtbl = iface + "Vtbl";
    if (!m_ComWithIid.contains(iface))
    {
        reason = "no IID";
        return std::nullopt;
    }
    if (m_ComPartial.contains(k_Vtbl))
    {
        reason = "a slot is not bound";
        return std::nullopt;
    }
    // IUnknown's slots by their C types (typedefs as HRESULT / REFIID / ULONG
    // seen through): `long(X*, const GUID*, void**)`, `unsigned long(X*)`
    // twice.
    const auto k_Canonical = [&](CXType t)
    {
        return m_Clang.m_ClangGetCanonicalType(t);
    };
    const auto k_Pointee = [&](CXType t)
    {
        return k_Canonical(m_Clang.m_ClangGetPointeeType(k_Canonical(t)));
    };
    const auto k_Shaped = [&](size_t i, const char* name, bool query)
    {
        if (slots.size() <= i || slots[i].m_Name != name || slots[i].m_Types.empty() ||
            slots[i].m_Types[0] != iface + "*")
        {
            return false;
        }
        const CXType k_F = slots[i].m_Function;
        const int k_Args = m_Clang.m_ClangGetNumArgTypes(k_F);
        const auto k_Result = k_Canonical(m_Clang.m_ClangGetResultType(k_F)).m_Kind;
        if (!query)
        {
            return k_Args == 1 && k_Result == k_CxTypeULong;
        }
        if (k_Args != 3 || k_Result != k_CxTypeLong)
        {
            return false;
        }
        const CXType k_Riid = m_Clang.m_ClangGetArgType(k_F, 1);
        const CXType k_Ppv = m_Clang.m_ClangGetArgType(k_F, 2);
        const CXType k_Guid = k_Pointee(k_Riid);
        return k_Canonical(k_Riid).m_Kind == k_CxTypePointer && k_Guid.m_Kind == k_CxTypeRecord &&
               m_Clang.m_ClangIsConstQualifiedType(k_Guid) != 0 &&
               Spelling(m_Clang.m_ClangGetTypeDeclaration(k_Guid)) == "_GUID" &&
               k_Canonical(k_Ppv).m_Kind == k_CxTypePointer && k_Pointee(k_Ppv).m_Kind == k_CxTypePointer &&
               k_Canonical(m_Clang.m_ClangGetPointeeType(k_Pointee(k_Ppv))).m_Kind == k_CxTypeVoid;
    };
    if (!k_Shaped(0, "QueryInterface", true) || !k_Shaped(1, "AddRef", false) || !k_Shaped(2, "Release", false))
    {
        reason = "the vtable does not start with IUnknown's three slots";
        return std::nullopt;
    }
    const std::string k_Impl = iface + "Impl";
    const std::string k_Prefix = iface + "_impl_";
    std::vector<std::string> own{k_Impl, iface + ".implement"};
    for (const ComSlot& slot : slots)
    {
        own.push_back(k_Prefix + slot.m_Name);
    }
    for (const std::string& name : own)
    {
        if (m_Names.contains(name))
        {
            reason = name + " is a bound C name";
            return std::nullopt;
        }
    }
    if (!methods.insert("implement").second)
    {
        reason = "a slot is named implement";
        return std::nullopt;
    }
    for (const std::string& name : own)
    {
        m_Names.emplace(name, std::string(BrandTitle()) + " implementation of " + iface);
    }
    // The listed interfaces this object also is (checked vtable prefixes), for
    // QueryInterface.
    std::string iids = iface + ".iid()";
    size_t iidCount = 1;
    std::set<std::string> answered{iface, "IUnknown"};
    for (const std::string& base : bases)
    {
        if (!answered.insert(base).second)
        {
            continue;
        }
        const auto k_Other = m_ComVtbls.find(base + "Vtbl");
        bool prefixOf = std::ranges::find(m_ComInterfaces, base) != m_ComInterfaces.end() &&
                        m_ComWithIid.contains(base) && k_Other != m_ComVtbls.end() &&
                        !m_ComPartial.contains(base + "Vtbl") && k_Other->second.size() < slots.size() &&
                        k_Other->second.size() > 3;
        for (size_t i = 0; prefixOf && i < k_Other->second.size(); ++i)
        {
            const auto& a = k_Other->second[i].m_Types;
            const auto& b = slots[i].m_Types;
            prefixOf = k_Other->second[i].m_Name == slots[i].m_Name && a.size() == b.size() &&
                       std::equal(a.begin() + 1, a.end(), b.begin() + 1);
        }
        if (!prefixOf)
        {
            reason = "base ";
            reason += base;
            reason += " is no bound COM interface with an IID whose own slots start ";
            reason += iface;
            reason += "'s";
            return std::nullopt;
        }
        iids += ", " + base + ".iid()";
        ++iidCount;
    }
    const std::string k_Bound = "<T: " + k_Impl + " + Share + Transfer>";
    const std::string k_Object = "com::Object<" + k_Vtbl + ", T>";
    std::string out = Cat("/// `", iface, "` implemented in ", BrandTitle(),
                          ": one method per vtable slot after "
                          "IUnknown's, with\n/// the slot's raw C parameters (the callers are "
                          "foreign code: check every pointer).\n/// `",
                          iface, ".implement(value)` makes an object.\npub interface ", k_Impl, " {\n");
    std::string thunks;
    std::string table;
    for (size_t s = 0; s < slots.size(); ++s)
    {
        const ComSlot& slot = slots[s];
        const std::vector<std::string>& types = slot.m_Types;
        const std::string& result = types.back();
        const size_t k_Count = types.size() - 1;
        // Parameter names: the C names where usable, else argN; `this_` for
        // `this`.
        std::set<std::string> taken{"this_", "self", "T"};
        std::vector<std::string> names{"this_"};
        std::string args;
        const bool k_Member = k_Count >= 2 && types[1] == result && !result.empty() && result.ends_with('*') &&
                              k_Count == slot.m_Params.size() + 1;
        for (size_t i = 1; i < k_Count; ++i)
        {
            const size_t k_C = k_Member && i >= 2 ? i - 1 : i;
            std::string name = k_Member && i == 1 ? "result" : "";
            if (name.empty() && k_C < slot.m_Params.size() && AsciiCIdentifier(slot.m_Params[k_C]))
            {
                name = AgniName(slot.m_Params[k_C]);
            }
            if (name.empty() || !taken.insert(name).second)
            {
                // argN may itself be a C parameter's name: take the first free
                // spelling.
                name = "arg" + std::to_string(i);
                while (!taken.insert(name).second)
                {
                    name += '_';
                }
            }
            names.push_back(name);
            // The member ABI inserts an extra result pointer before the C
            // arguments.
            const bool k_Move = (!k_Member || i != 1) &&
                                MoveComValue(m_Clang.m_ClangGetArgType(slot.m_Function, static_cast<unsigned>(k_C)));
            args += Cat(i > 1 ? ", " : "", k_Move ? "move " : "", name);
        }
        std::string params;
        for (size_t i = 0; i < k_Count; ++i)
        {
            params += Cat(i ? ", " : "", names[i], ": ", types[i]);
        }
        const std::string k_Returns = result.empty() ? "" : ": " + result;
        std::string body;
        if (s == 0)
        {
            body = Cat("    let iids: com::Guid[", std::to_string(iidCount), "] = [", iids, "];\n",
                       "    /// SAFETY(ffi): COM calls a slot with this object's "
                       "own interface "
                       "pointer.\n    unsafe {\n        return ",
                       k_Object, ".query(this_, ", names[1], ", ", names[2], ", &iids);\n    }\n");
        }
        else if (s < 3)
        {
            body = Cat("    /// SAFETY(ffi): COM calls a slot with this object's own "
                       "interface "
                       "pointer.\n    unsafe {\n        return ",
                       k_Object, s == 1 ? ".add_ref" : ".release", "(this_);\n    }\n");
        }
        else
        {
            const std::string k_Method = AgniName(slot.m_Name);
            out += Cat("    fn ", k_Method, "(self: &Self", k_Count > 1 ? ", " : "",
                       params.substr(params.find(',') == std::string::npos ? params.size() : params.find(',') + 2), ")",
                       k_Returns, ";\n");
            body = Cat("    /// SAFETY(ffi): COM calls a slot with this object's own "
                       "interface "
                       "pointer, holding a\n    /// reference for the call.\n    "
                       "unsafe {\n"
                       "        ",
                       result.empty() ? "" : "return ", "(*", k_Object, ".value_of(this_)).", k_Method, "(", args,
                       ");\n    }\n");
        }
        thunks +=
            Cat("extern C fn ", k_Prefix, slot.m_Name, k_Bound, "(", params, ")", k_Returns, " {\n", body, "}\n\n");
        table += Cat("        ", AgniName(slot.m_Name), ": ", k_Prefix, slot.m_Name, "<T>,\n");
    }
    out += "}\n\n" + thunks;
    out += Cat("/// A new ", BrandTitle(), " `", iface, "` object over `value` (count 1): COM callers reach its `",
               k_Impl, "`\n/// methods, QueryInterface answers IUnknown, ", iface,
               " and its bases, the last Release drops `value`.\npub fn ", iface, ".implement", k_Bound,
               "(value: T): com::Com<", iface, "> {\n    let vtbl = ", k_Vtbl, " {\n", table,
               "    };\n    /// SAFETY(ffi): ", iface,
               "'s vtable, every slot this object's thunk.\n    unsafe {\n     "
               "   return "
               "com::new_object<",
               iface, ", ", k_Vtbl, ", T>(move value, move vtbl);\n    }\n}\n");
    return out;
}

// `X**` (pointer to pointer to a bound COM interface with an IID): that
// interface's name. `X* const*` is an input array (ID3D12Device.Evict), never
// an out-parameter.
auto Generator::ComOutInterface(CXType type) -> std::string
{
    const CXType k_Outer = m_Clang.m_ClangGetCanonicalType(type);
    if (k_Outer.m_Kind != k_CxTypePointer)
    {
        return "";
    }
    const CXType k_Inner = m_Clang.m_ClangGetCanonicalType(m_Clang.m_ClangGetPointeeType(k_Outer));
    if (k_Inner.m_Kind != k_CxTypePointer || m_Clang.m_ClangIsConstQualifiedType(k_Inner))
    {
        return "";
    }
    const CXType k_Record = m_Clang.m_ClangGetCanonicalType(m_Clang.m_ClangGetPointeeType(k_Inner));
    if (k_Record.m_Kind != k_CxTypeRecord)
    {
        return "";
    }
    const CXCursor k_Definition = m_Clang.m_ClangGetCursorDefinition(m_Clang.m_ClangGetTypeDeclaration(k_Record));
    const auto k_It = m_Records.find(CursorLocation(k_Definition));
    return k_It != m_Records.end() && m_ComWithIid.contains(k_It->second) ? k_It->second : "";
}

// Whether parameter `index` of a slot carries the SAL annotation `name`
// (`_In_`, `_Inout_`..), spelled as SAL or as its MIDL `__RPC__` form.
auto Generator::SlotSal(const ComSlot& slot, int index, std::string_view name) -> bool
{
    if (index < 0 || static_cast<size_t>(index) >= slot.m_Windows.size())
    {
        return false;
    }
    const auto& sites = m_Sal[slot.m_File];
    const auto [k_From, k_To] = slot.m_Windows[static_cast<size_t>(index)];
    for (auto site = sites.upper_bound(k_From); site != sites.end() && site->first <= k_To; ++site)
    {
        if (site->second.m_Name == name)
        {
            return true;
        }
    }
    const auto& rpc = m_RpcSal[slot.m_File];
    for (auto site = rpc.upper_bound(k_From); site != rpc.end() && site->first <= k_To; ++site)
    {
        if (site->second == name)
        {
            return true;
        }
    }
    return false;
}

// Whether parameter `index` of a slot carries a sized SAL annotation
// (`_Out_writes_(n)`,
// `_In_reads_(n)`, `_Inout_updates_(n)`, `_Outptr_result_buffer_(n)`, ..): an
// array, never the single out slot a `Com<Y>` wrapper passes.
auto Generator::SlotSized(const ComSlot& slot, int index) -> bool
{
    if (index < 0 || static_cast<size_t>(index) >= slot.m_Windows.size())
    {
        return false;
    }
    const auto& sites = m_Sal[slot.m_File];
    const auto [k_From, k_To] = slot.m_Windows[static_cast<size_t>(index)];
    for (auto site = sites.upper_bound(k_From); site != sites.end() && site->first <= k_To; ++site)
    {
        const std::string_view k_Kind =
            SalKind(site->second.m_Name) ? SalKind(site->second.m_Name) : std::string_view();
        if (k_Kind.starts_with("reads") || k_Kind.starts_with("writes"))
        {
            return true;
        }
    }
    const auto& sized = m_SalSized[slot.m_File];
    const auto k_First = sized.upper_bound(k_From);
    return k_First != sized.end() && *k_First <= k_To;
}

// Whether parameter `index` of a slot carries an explicit single-element
// out-slot annotation (single_out_name: `_COM_Outptr_`, `_Out_`,
// `__RPC__deref_out_opt`, ..) and no sized one (D-C358).
auto Generator::SlotSingleOut(const ComSlot& slot, int index) -> bool
{
    if (index < 0 || static_cast<size_t>(index) >= slot.m_Windows.size() || SlotSized(slot, index))
    {
        return false;
    }
    const auto [k_From, k_To] = slot.m_Windows[static_cast<size_t>(index)];
    const auto& outs = m_OutSlot[slot.m_File];
    const auto k_First = outs.upper_bound(k_From);
    return k_First != outs.end() && *k_First <= k_To;
}

// H9.3e (D-C359): an integer parameter whose name says it counts something
// (`NumViews`, `cCount`, `nItems`, `cbSize`, `Count`, `BufferSize`,
// `Length`): SAL / MIDL may annotate the pointer beside it as one element
// although the callee reads or writes that many.
auto Generator::CountName(std::string_view name) -> bool
{
    std::string lower(name);
    for (char& c : lower)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const auto k_Has = [&](std::string_view part)
    {
        return lower.find(part) != lower.npos;
    };
    if (k_Has("num") || k_Has("count") || k_Has("elements") || lower.ends_with("size") || lower.ends_with("length") ||
        lower.ends_with("len") || lower == "n" || lower == "c")
    {
        return true;
    }
    // Hungarian count prefixes: `c` / `cb` / `cch` / `n` before an upper-case
    // letter or digit.
    for (const std::string_view k_Prefix : {"cch", "cb", "c", "n"})
    {
        if (name.size() > k_Prefix.size() && name.starts_with(k_Prefix))
        {
            const char k_Next = name[k_Prefix.size()];
            if ((k_Next >= 'A' && k_Next <= 'Z') || (k_Next >= '0' && k_Next <= '9') || k_Next == '_')
            {
                return true;
            }
        }
    }
    return false;
}

// H9.3e (D-C362): an interface parameter whose name says it is a COM
// aggregation's controlling unknown (`pUnkOuter`, `punkOuter`, `pCtrlUnk`,
// `pUnkControlling`, `controllingUnknown`, `OuterObject`). The inner object
// keeps that pointer WITHOUT AddRef (COM aggregation rules), so a borrow
// would let safe code drop the outer while the inner still delegates AddRef /
// QueryInterface to it. Matched loosely: a false hit only costs an `unsafe
// fn`.
auto Generator::AggregationOuterName(std::string_view name) -> bool
{
    std::string lower(name);
    for (char& c : lower)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const auto k_Has = [&](std::string_view part)
    {
        return lower.find(part) != lower.npos;
    };
    return k_Has("outer") || k_Has("ctrlunk") || k_Has("unkcontrol") || k_Has("controlling");
}

auto Generator::IntegerType(CXType type) -> bool
{
    switch (m_Clang.m_ClangGetCanonicalType(type).m_Kind)
    {
    case k_CxTypeCharU:
    case k_CxTypeUChar:
    case k_CxTypeUShort:
    case k_CxTypeUInt:
    case k_CxTypeULong:
    case k_CxTypeULongLong:
    case k_CxTypeUInt128:
    case k_CxTypeCharS:
    case k_CxTypeSChar:
    case k_CxTypeShort:
    case k_CxTypeInt:
    case k_CxTypeLong:
    case k_CxTypeLongLong:
    case k_CxTypeInt128:
        return true;
    default:
        return false;
    }
}

// H9.3e (D-C360): an integer that holds a CPU / GPU address (d3d12.h
// `D3D12_CPU_DESCRIPTOR_HANDLE { SIZE_T ptr; }`,
// `D3D12_GPU_VIRTUAL_ADDRESS`): any typedef or record name on the sugar chain
// containing `HANDLE` / `ADDRESS` (any case) or listed under overlay
// `[[address]]`, or a record whose sole field is a pointer-sized integer
// named `ptr` / `address` / `addr`. Passing one lets the callee write
// anywhere.
auto Generator::AddressLike(CXType type) -> bool
{
    const auto k_Named = [&](const std::string& name)
    {
        if (m_Overlay && m_Overlay->m_AddressTypes.contains(name))
        {
            m_AddressSeen.insert(name);
            return true;
        }
        std::string upper(name);
        for (char& c : upper)
        {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        return upper.find("HANDLE") != upper.npos || upper.find("ADDRESS") != upper.npos;
    };
    CXType at = Unwrap(type);
    for (int depth = 0; at.m_Kind == k_CxTypeTypedef && depth < 64; ++depth)
    {
        const CXCursor k_Declaration = m_Clang.m_ClangGetTypeDeclaration(at);
        if (k_Named(Spelling(k_Declaration)))
        {
            return true;
        }
        at = Unwrap(m_Clang.m_ClangGetTypedefDeclUnderlyingType(k_Declaration));
    }
    const CXType k_Canonical = m_Clang.m_ClangGetCanonicalType(type);
    if (k_Canonical.m_Kind != k_CxTypeRecord)
    {
        return false;
    }
    const CXCursor k_Definition = m_Clang.m_ClangGetCursorDefinition(m_Clang.m_ClangGetTypeDeclaration(k_Canonical));
    if (Invalid(k_Definition))
    {
        return false;
    }
    if (k_Named(Spelling(k_Definition)))
    {
        return true;
    }
    struct Fields
    {
        Generator* m_Self;
        int m_Count;
        bool m_Address;
    } fields{this, 0, false};
    m_Clang.m_ClangVisitChildren(
        k_Definition,
        [](CXCursor child, CXCursor, CXClientData data)
        {
            auto& f = *static_cast<Fields*>(data);
            if (child.m_Kind == k_CxCursorFieldDecl)
            {
                ++f.m_Count;
                const std::string k_Name = f.m_Self->Spelling(child);
                const CXType k_Field = f.m_Self->m_Clang.m_ClangGetCursorType(child);
                f.m_Address = f.m_Self->IntegerType(k_Field) && f.m_Self->m_Clang.m_ClangTypeGetSizeOf(k_Field) >= 4 &&
                              (k_Name == "ptr" || k_Name == "address" || k_Name == "addr");
            }
            return CxChildVisitContinue;
        },
        &fields);
    return fields.m_Count == 1 && fields.m_Address;
}

auto Generator::GuidPointer(CXType type) -> bool
{
    const CXType k_Outer = m_Clang.m_ClangGetCanonicalType(type);
    if (k_Outer.m_Kind != k_CxTypePointer)
    {
        return false;
    }
    const CXType k_Record = m_Clang.m_ClangGetCanonicalType(m_Clang.m_ClangGetPointeeType(k_Outer));
    return k_Record.m_Kind == k_CxTypeRecord && Spelling(m_Clang.m_ClangGetTypeDeclaration(k_Record)) == "_GUID";
}

auto Generator::VoidOut(CXType type) -> bool
{
    const CXType k_Outer = m_Clang.m_ClangGetCanonicalType(type);
    if (k_Outer.m_Kind != k_CxTypePointer)
    {
        return false;
    }
    const CXType k_Inner = m_Clang.m_ClangGetCanonicalType(m_Clang.m_ClangGetPointeeType(k_Outer));
    return k_Inner.m_Kind == k_CxTypePointer && !m_Clang.m_ClangIsConstQualifiedType(k_Inner) &&
           m_Clang.m_ClangGetCanonicalType(m_Clang.m_ClangGetPointeeType(k_Inner)).m_Kind == k_CxTypeVoid;
}

// The SDK `BSTR` typedef (`OLECHAR*`, wtypes.h), by name.
auto Generator::BstrType(CXType type) -> bool
{
    type = Unwrap(type);
    return type.m_Kind == k_CxTypeTypedef && Spelling(m_Clang.m_ClangGetTypeDeclaration(type)) == "BSTR" &&
           m_Clang.m_ClangGetCanonicalType(type).m_Kind == k_CxTypePointer;
}

// `BSTR*` (non-const BSTR): a callee-allocated out-parameter the caller
// frees.
auto Generator::BstrOut(CXType type) -> bool
{
    type = Unwrap(type);
    if (type.m_Kind == k_CxTypeTypedef)
    {
        const CXType k_Canonical = m_Clang.m_ClangGetCanonicalType(type);
        if (k_Canonical.m_Kind != k_CxTypePointer)
        {
            return false;
        }
        // `LPBSTR` = `BSTR*`: look through to the declared pointee.
        type = Unwrap(m_Clang.m_ClangGetTypedefDeclUnderlyingType(m_Clang.m_ClangGetTypeDeclaration(type)));
    }
    if (type.m_Kind != k_CxTypePointer)
    {
        return false;
    }
    const CXType k_Pointee = m_Clang.m_ClangGetPointeeType(type);
    return !m_Clang.m_ClangIsConstQualifiedType(k_Pointee) && BstrType(k_Pointee);
}

// H9.3e (D-C354): a pointer-free value type (scalars, enums, structs / arrays
// of them; never a union or anything holding a raw / fn pointer): passing it,
// or a reference to it, needs no caller contract.
auto Generator::PointerFree(CXType type, int depth) -> bool
{
    const CXType k_Canonical = m_Clang.m_ClangGetCanonicalType(type);
    if (depth > 32 || AddressLike(type))
    {
        return false;
    }
    if (k_Canonical.m_Kind == k_CxTypeEnum || Scalar(k_Canonical.m_Kind) ||
        (k_Canonical.m_Kind == k_CxTypeWChar && m_Clang.m_ClangTypeGetSizeOf(k_Canonical) == 2))
    {
        return true;
    }
    if (k_Canonical.m_Kind == k_CxTypeConstantArray)
    {
        // The declared element (typedef sugar kept: `D3D12_GPU_VIRTUAL_ADDRESS
        // a[4]`).
        CXType declared = Unwrap(type);
        while (declared.m_Kind == k_CxTypeTypedef)
        {
            declared = Unwrap(m_Clang.m_ClangGetTypedefDeclUnderlyingType(m_Clang.m_ClangGetTypeDeclaration(declared)));
        }
        return PointerFree(declared.m_Kind == k_CxTypeConstantArray ? m_Clang.m_ClangGetArrayElementType(declared)
                                                                    : m_Clang.m_ClangGetArrayElementType(k_Canonical),
                           depth + 1);
    }
    if (k_Canonical.m_Kind != k_CxTypeRecord)
    {
        return false;
    }
    const CXCursor k_Definition = m_Clang.m_ClangGetCursorDefinition(m_Clang.m_ClangGetTypeDeclaration(k_Canonical));
    if (Invalid(k_Definition) || k_Definition.m_Kind != k_CxCursorStructDecl)
    {
        return false;
    }
    struct Walk
    {
        Generator* m_Self;
        int m_Depth;
        bool m_Ok;
    } walk{this, depth, true};
    m_Clang.m_ClangVisitChildren(
        k_Definition,
        [](CXCursor child, CXCursor, CXClientData data)
        {
            auto& w = *static_cast<Walk*>(data);
            // F-029: a C11 anonymous member (`union { .. };`, RF1.e `Outer_N`)
            // has no FieldDecl, so its record is walked here (a union is never
            // pointer-free).
            const bool k_Anonymous = (child.m_Kind == k_CxCursorStructDecl || child.m_Kind == k_CxCursorUnionDecl) &&
                                     w.m_Self->m_Clang.m_ClangCursorIsAnonymousRecordDecl(child);
            if (child.m_Kind == k_CxCursorFieldDecl || k_Anonymous)
            {
                w.m_Ok = w.m_Ok && w.m_Self->PointerFree(w.m_Self->m_Clang.m_ClangGetCursorType(child), w.m_Depth + 1);
            }
            return w.m_Ok ? CxChildVisitContinue : CxChildVisitBreak;
        },
        &walk);
    return walk.m_Ok;
}

// `[[status]]` (D-C72): `iface.method` returns its success code. D-C386
// (F-032): an entry on a base interface also covers every derived one, i.e. a
// bound interface whose vtable starts with the base's whole slot list
// (`IDXGISwapChain.Present` -> `IDXGISwapChain3.Present`).
auto Generator::StatusMethod(const std::string& iface, const std::string& method) -> bool
{
    if (!m_Overlay)
    {
        return false;
    }
    if (m_Overlay->m_Status.contains(iface + "." + method))
    {
        return true;
    }
    const auto k_Own = m_ComVtbls.find(iface + "Vtbl");
    if (k_Own == m_ComVtbls.end())
    {
        return false;
    }
    for (const std::string& entry : m_Overlay->m_Status)
    {
        const size_t k_Dot = entry.find('.');
        if (k_Dot == std::string::npos || entry.substr(k_Dot + 1) != method)
        {
            continue;
        }
        const auto k_Base = m_ComVtbls.find(entry.substr(0, k_Dot) + "Vtbl");
        if (k_Base == m_ComVtbls.end() || k_Base->second.size() > k_Own->second.size())
        {
            continue;
        }
        bool prefix = true;
        bool has = false;
        for (size_t i = 0; i < k_Base->second.size() && prefix; ++i)
        {
            prefix = k_Base->second[i].m_Name == k_Own->second[i].m_Name;
            has = has || k_Base->second[i].m_Name == method;
        }
        if (prefix && has)
        {
            return true;
        }
    }
    return false;
}

// The bound COM interface a record type is, else empty.
auto Generator::ComInterfaceName(CXType type) -> std::string
{
    const CXType k_Record = m_Clang.m_ClangGetCanonicalType(type);
    if (k_Record.m_Kind != k_CxTypeRecord)
    {
        return "";
    }
    const CXCursor k_Definition = m_Clang.m_ClangGetCursorDefinition(m_Clang.m_ClangGetTypeDeclaration(k_Record));
    const auto k_It = m_Records.find(CursorLocation(k_Definition));
    if (k_It == m_Records.end() ||
        std::find(m_ComInterfaces.begin(), m_ComInterfaces.end(), k_It->second) == m_ComInterfaces.end())
    {
        return "";
    }
    return k_It->second;
}

// H9.3e (D-C363): whether the overlay vouches that `iface.method` AddRefs
// every interface argument it keeps (`[[addref]]` per method or `iface.*`). A
// callee may retain a borrowed interface pointer WITHOUT AddRef (d3d12.h
// command lists: debug layer msg 921), and no header shows it, so an
// unvouched interface borrow keeps the wrapper `unsafe fn`.
auto Generator::AddrefVouched(const std::string& iface, const std::string& method) -> bool
{
    if (!m_Overlay)
    {
        return false;
    }
    for (const std::string& key : {Cat(iface, ".", method), Cat(iface, ".*")})
    {
        if (m_Overlay->m_Addref.contains(key))
        {
            m_AddrefUsed.insert(key);
            return true;
        }
    }
    return false;
}

// `counted`: the method has a count-like integer parameter (count_name,
// D-C359), so a pointer is proved only when overlay `[[single]]` names it
// (`single`).
auto Generator::MapComParam(const ComSlot& slot, int index, CXType arg, std::string& reason, bool counted, bool single)
    -> Generator::ComParam
{
    const auto k_Raw = [&]() -> ComParam
    {
        const auto k_Mapped = MapParam(arg, reason);
        if (!k_Mapped)
        {
            return {};
        }
        // An array parameter is a pointer (C11 6.7.6.3p7), never a proved value.
        const auto k_Kind = m_Clang.m_ClangGetCanonicalType(arg).m_Kind;
        const bool k_Array = k_Kind == k_CxTypeConstantArray || k_Kind == k_CxTypeIncompleteArray;
        return {*k_Mapped, !k_Array && PointerFree(arg) ? "#" : ""};
    };
    // Any sized annotation (SAL `_In_reads_(n)`, MIDL
    // `__RPC__in_ecount_full(n)`) = an array: never proved, whatever else the
    // parameter carries (D-C358).
    if (SlotSized(slot, index))
    {
        const auto k_Mapped = MapParam(arg, reason);
        return k_Mapped ? ComParam{*k_Mapped, ""} : ComParam{};
    }
    // The declared pointer (typedef sugar kept for the pointee's name: `const
    // GUID*`).
    CXType pointer = Unwrap(arg);
    while (pointer.m_Kind == k_CxTypeTypedef)
    {
        pointer = Unwrap(m_Clang.m_ClangGetTypedefDeclUnderlyingType(m_Clang.m_ClangGetTypeDeclaration(pointer)));
    }
    if (pointer.m_Kind != k_CxTypePointer)
    {
        return k_Raw();
    }
    const CXType k_Pointee = m_Clang.m_ClangGetPointeeType(pointer);
    const bool k_ReadOnly = m_Clang.m_ClangIsConstQualifiedType(k_Pointee);
    const bool k_In = SlotSal(slot, index, "_In_");
    const bool k_InOpt = SlotSal(slot, index, "_In_opt_");
    const bool k_Out = SlotSal(slot, index, "_Out_") || SlotSal(slot, index, "_Inout_");
    // D-C362: an aggregation outer is retained without AddRef: never a proved
    // borrow.
    const bool k_Outer = static_cast<size_t>(index) < slot.m_Params.size() &&
                         AggregationOuterName(slot.m_Params[static_cast<size_t>(index)]);
    const std::string k_Iface = ComInterfaceName(k_Pointee);
    if (!k_Iface.empty() && k_Outer)
    {
        return k_Raw();
    }
    if (!k_Iface.empty() && !k_ReadOnly && (k_In || k_InOpt))
    {
        return k_In ? ComParam{"&" + k_Iface, "com::this_ptr(#)", true}
                    : ComParam{"(&" + k_Iface + ")?", "com::opt_this(#)", true};
    }
    if (!PointerFree(k_Pointee) || !(k_ReadOnly ? k_In || k_InOpt : k_Out))
    {
        return k_Raw();
    }
    // SAL alone does not give an element count: beside a count-like integer the
    // pointer may be that many elements (d3d12.h `OMSetRenderTargets`), unless
    // the overlay says one.
    if (counted && !single)
    {
        return k_Raw();
    }
    // A character / 1- or 2-byte integer pointee is a string buffer in every
    // direction
    // (`LPCWSTR`, `LPCSTR` in; `LPWSTR` / `char*` under `_Out_` / `_Inout_` /
    // `__RPC__inout`): the callee reads or writes past one element, so it is
    // never a proved single-element borrow (D-C354, D-C361).
    {
        const CXType k_Element = m_Clang.m_ClangGetCanonicalType(k_Pointee);
        const long long k_Size = m_Clang.m_ClangTypeGetSizeOf(k_Element);
        if ((Scalar(k_Element.m_Kind) || k_Element.m_Kind == k_CxTypeWChar) && k_Size > 0 && k_Size <= 2 &&
            k_Element.m_Kind != k_CxTypeBool)
        {
            return k_Raw();
        }
    }
    std::string ignored;
    const auto k_Inner = MapType(k_Pointee, Use::Pointee, ignored);
    if (!k_Inner)
    {
        return k_Raw();
    }
    if (k_ReadOnly)
    {
        return k_In ? ComParam{"&" + *k_Inner, "&raw *#"} : ComParam{"(&" + *k_Inner + ")?", "com::opt_ptr(#)"};
    }
    return {"&mut " + *k_Inner, "&raw mut *#"};
}

// One wrapper `pub fn X.Method(self: &X, ..): R` over a vtable slot (D-C71,
// D-C72). H9.3e (D-C352..D-C357): `self` is a sealed struct only a live COM
// object yields, so the wrapper is safe iff every parameter is proved
// (com_param: values, references SAL / MIDL annotate, Bstr, Com results; an
// interface borrow only under `[[addref]]`, D-C363) and the overlay has no
// `[[unsafe]]` entry; else `pub unsafe fn`:
// - HRESULT + trailing `REFIID, void**` -> `<U: com::Interface>` returning
// `com::Com<U>`;
// - HRESULT + trailing `Y**` (Y a COM interface) -> `com::Com<Y>`;
// - HRESULT + overlay `status` -> the success code as `com::HResult`;
// - HRESULT + trailing `BSTR*` (not SAL `_Inout_`) -> the callee-allocated
// `bstr::Bstr`,
//   caller-owned (H9.3);
// - other HRESULT -> `fails com::HResult` without a value;
// - a `BSTR` parameter -> `&bstr::Bstr` (caller-owned borrow, passed with
// `as_raw()`);
// - an aggregate result (member form, or the SDK's explicit `R* (X*, R*
// RetVal)`) -> `R`;
// - anything else -> the slot's own result.
auto Generator::ComWrapper(const std::string& iface, const ComSlot& slot, std::string& reason)
    -> std::optional<std::string>
{
    const CXType k_Function = slot.m_Function;
    const int k_Count = m_Clang.m_ClangGetNumArgTypes(k_Function);
    const CXType k_Result = m_Clang.m_ClangGetResultType(k_Function);
    const CXType k_CanonicalResult = m_Clang.m_ClangGetCanonicalType(k_Result);
    const bool k_Hresult = Text(m_Clang, m_Clang.m_ClangGetTypeSpelling(k_Result)) == "HRESULT";
    const std::string k_Method = iface + "." + slot.m_Name;
    enum class Shape
    {
        Plain,
        Void,
        Status,
        Require,
        Generic,
        Typed,
        Text,
        Member,
        RetVal
    } shape = Shape::Plain;
    // The `Y` of a trailing `Y**` out-parameter (a bound COM interface), else
    // empty.
    const std::string k_OutIface =
        k_Hresult && k_Count >= 2
            ? ComOutInterface(m_Clang.m_ClangGetArgType(k_Function, static_cast<unsigned>(k_Count - 1)))
            : std::string();
    std::string record; // Member / RetVal result type
    int last = k_Count; // parameters 1..last-1 are the wrapper's own
    if (k_CanonicalResult.m_Kind == k_CxTypeRecord)
    {
        shape = Shape::Member;
        const auto k_Mapped = MapType(k_Result, Use::Pointee, reason);
        if (!k_Mapped)
        {
            return std::nullopt;
        }
        record = *k_Mapped;
    }
    else if (k_Count == 2 && slot.m_Params.size() == 2 && slot.m_Params[1] == "RetVal" &&
             k_CanonicalResult.m_Kind == k_CxTypePointer)
    {
        shape = Shape::RetVal;
        const auto k_Mapped = MapType(m_Clang.m_ClangGetPointeeType(k_Result), Use::Pointee, reason);
        if (!k_Mapped)
        {
            return std::nullopt;
        }
        record = *k_Mapped;
        last = 1;
    }
    else if (k_Hresult && StatusMethod(iface, slot.m_Name))
    {
        shape = Shape::Status;
    }
    else if (k_Hresult && k_Count >= 3 &&
             GuidPointer(m_Clang.m_ClangGetArgType(k_Function, static_cast<unsigned>(k_Count - 2))) &&
             VoidOut(m_Clang.m_ClangGetArgType(k_Function, static_cast<unsigned>(k_Count - 1))) &&
             !SlotSized(slot, k_Count - 1))
    {
        shape = Shape::Generic;
        last = k_Count - 2;
    }
    else if (k_Hresult && k_Count >= 2 && !SlotSized(slot, k_Count - 1) && !k_OutIface.empty())
    {
        shape = Shape::Typed;
        last = k_Count - 1;
    }
    else if (k_Hresult && k_Count >= 2 && !SlotSized(slot, k_Count - 1) && !SlotSal(slot, k_Count - 1, "_Inout_") &&
             !SlotSal(slot, k_Count - 1, "_Inout_opt_") && !SlotSal(slot, k_Count - 1, "deref_inout") &&
             BstrOut(m_Clang.m_ClangGetArgType(k_Function, static_cast<unsigned>(k_Count - 1))))
    {
        // `[in, out] BSTR*` (SAL `_Inout_`) passes a caller string in: never a
        // pure out.
        shape = Shape::Text;
        last = k_Count - 1;
    }
    else if (k_Hresult)
    {
        shape = Shape::Require;
    }
    else
    {
        shape = k_CanonicalResult.m_Kind == k_CxTypeVoid ? Shape::Void : Shape::Plain;
    }
    std::string params = "self: &" + iface;
    std::string args = "com_this";
    std::set<std::string> taken{"self"};
    bool usesBstr = false; // set com_bstr_ only once the wrapper is emitted
    // H9.3e (D-C354): safe when every parameter is proved; the overlay may veto
    // (D-C355).
    bool proved = !(m_Overlay && m_Overlay->m_UnsafeMethods.contains(k_Method));
    // D-C358: a trailing result form (`Com<U>`, `Com<Y>`, `Bstr`) hands the
    // callee one out slot; only an explicit single-element out annotation
    // proves that is all it writes.
    if (shape == Shape::Generic || shape == Shape::Typed || shape == Shape::Text)
    {
        proved = proved && SlotSingleOut(slot, k_Count - 1);
    }
    // D-C359: a count-like integer anywhere in the slot (the trailing out slot
    // included).
    bool counted = false;
    for (int i = 1; i < k_Count; ++i)
    {
        const std::string k_Name =
            static_cast<size_t>(i) < slot.m_Params.size() ? slot.m_Params[static_cast<size_t>(i)] : "";
        counted = counted ||
                  (IntegerType(m_Clang.m_ClangGetArgType(k_Function, static_cast<unsigned>(i))) && CountName(k_Name));
    }
    for (int i = 1; i < last; ++i)
    {
        const CXType k_Arg = m_Clang.m_ClangGetArgType(k_Function, static_cast<unsigned>(i));
        const bool k_TextIn = BstrType(k_Arg);
        std::string key = k_Method;
        key += '.';
        key += static_cast<size_t>(i) < slot.m_Params.size() ? slot.m_Params[static_cast<size_t>(i)] : std::string();
        const bool k_Single = m_Overlay && m_Overlay->m_SingleParams.contains(key);
        const ComParam k_Form =
            k_TextIn ? ComParam{"&bstr::Bstr", "#.as_raw()"} : MapComParam(slot, i, k_Arg, reason, counted, k_Single);
        if (k_Form.m_Type.empty())
        {
            return std::nullopt;
        }
        const std::optional<std::string> k_Mapped = k_Form.m_Type;
        // Asked even when already unproved: the entry is then used, not reported
        // stale.
        const bool k_Vouched = !k_Form.m_Borrow || AddrefVouched(iface, slot.m_Name);
        proved = proved && (k_TextIn || !k_Form.m_Pass.empty()) && k_Vouched;
        usesBstr = usesBstr || k_TextIn;
        std::string name = static_cast<size_t>(i) < slot.m_Params.size() ? slot.m_Params[static_cast<size_t>(i)] : "";
        name = AsciiCIdentifier(name) && !name.starts_with("com_") ? AgniName(name) : "";
        if (name.empty() || !taken.insert(name).second)
        {
            name = "a" + std::to_string(i);
            if (!taken.insert(name).second)
            {
                reason = "parameter names collide";
                return std::nullopt;
            }
        }
        params += ", " + name + ": " + *k_Mapped;
        std::string pass = k_Form.m_Pass.empty() ? "#" : k_Form.m_Pass;
        if (pass == "#" && MoveComValue(k_Arg))
        {
            pass = "move #";
        }
        pass.replace(pass.find('#'), 1, name);
        args += ", " + pass;
    }
    const std::string k_Call = "((*self.lpVtbl)." + AgniName(slot.m_Name) + ")(";
    const std::string k_HrCast = FixedHresult("HRESULT", k_Result) ? "" : " as i32";
    std::string signature = (proved ? "pub fn " : "pub unsafe fn ") + iface + "." + AgniName(slot.m_Name);
    std::string body = "        let com_this = com::this_ptr(self);\n";
    std::string after;
    switch (shape)
    {
    case Shape::Plain:
    {
        const auto k_Mapped = MapType(k_Result, Use::Value, reason);
        if (!k_Mapped)
        {
            return std::nullopt;
        }
        signature += "(" + params + "): " + *k_Mapped;
        body += "        return " + k_Call + args + ");\n";
        break;
    }
    case Shape::Void:
        signature += "(" + params + ")";
        body += "        " + k_Call + args + ");\n";
        break;
    case Shape::Status:
        signature += "(" + params + "): com::HResult fails com::HResult";
        body += "        return com::status(" + k_Call + args + ")" + k_HrCast + ");\n";
        break;
    case Shape::Require:
        signature += "(" + params + ") fails com::HResult";
        body += "        try com::require(" + k_Call + args + ")" + k_HrCast + ");\n";
        after = "    return ok();\n";
        break;
    case Shape::Generic:
        signature += "<U: com::Interface>(" + params + "): com::Com<U> fails com::HResult";
        body += "        let com_iid = U.iid();\n        var com_out: void*? = "
                "null;\n"
                "        let com_hr = " +
                k_Call + args + ", &raw com_iid, com::void_slot(&mut com_out));\n" +
                "        return com::Com<U>.adopt_out(com_hr" + k_HrCast + ", com_out);\n";
        break;
    case Shape::Typed:
        signature += "(" + params + "): com::Com<" + k_OutIface + "> fails com::HResult";
        body += "        var com_out: " + k_OutIface + "*? = null;\n        let com_hr = " + k_Call + args +
                ", com::out_slot(&mut com_out));\n        return com::Com<" + k_OutIface + ">.adopt_ptr(com_hr" +
                k_HrCast + ", com_out);\n";
        break;
    case Shape::Text:
        // Adopted before the HRESULT check: a failing callee should leave null,
        // and if it does not, the string is still freed.
        usesBstr = true;
        signature += "(" + params + "): bstr::Bstr fails com::HResult";
        body += "        var com_out: u16*? = null;\n        let com_hr = " + k_Call + args +
                ", bstr::out_slot(&mut com_out));\n"
                "        let com_text = bstr::Bstr.from_raw(com_out);\n"
                "        try com::require(com_hr" +
                k_HrCast +
                ");\n"
                "        return ok(com_text);\n";
        break;
    case Shape::Member:
    case Shape::RetVal:
        m_ComMemory = true;
        signature += "(" + params + "): " + record;
        body = "        let com_this = com::this_ptr(self);\n"
               "        var com_ret = memory::Uninit<" +
               record + ">.new();\n" + "        " + k_Call + "com_this, com_ret.as_mut_ptr()" +
               args.substr(std::string("com_this").size()) + ");\n" + "        return com_ret.assume_init();\n";
        break;
    }
    m_ComBstr = m_ComBstr || usesBstr;
    const char* safety = proved ? " {\n    /// SAFETY(ffi): The sealed "
                                  "receiver is live. Each argument is a "
                                  "value or a\n"
                                  "    /// reference the selected vtable slot "
                                  "may access for this call.\n"
                                : " {\n    /// SAFETY(ffi): The sealed "
                                  "receiver is live. The caller must keep "
                                  "each\n"
                                  "    /// pointer valid for the selected "
                                  "vtable slot's full contract.\n";
    return signature + safety + "    unsafe {\n" + body + "    }\n" + after + "}\n";
}

} // namespace Agni::BindC
