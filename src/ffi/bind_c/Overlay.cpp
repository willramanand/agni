#include "ffi/bind_c/Overlay.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "platform/Files.hpp"
#include "TomlInclude.hpp"

namespace Agni::BindC
{
namespace
{
auto Identifier(std::string_view name) -> bool
{
    if (name.empty() || name.size() > k_OverlayMaxString || (name[0] >= '0' && name[0] <= '9'))
    {
        return false;
    }
    for (const char k_C : name)
    {
        if ((k_C < 'a' || k_C > 'z') && (k_C < 'A' || k_C > 'Z') && (k_C < '0' || k_C > '9') && k_C != '_')
        {
            return false;
        }
    }
    return true;
}

auto Decimal(std::string_view text) -> bool
{
    if (text.empty() || text.size() > 19)
    {
        return false;
    }
    for (const char k_C : text)
    {
        if (k_C < '0' || k_C > '9')
        {
            return false;
        }
    }
    return true;
}

// A `len`: a parameter name, a member path `a->b` (each part an identifier) or
// a constant.
auto LengthExpression(std::string_view text) -> bool
{
    if (Decimal(text))
    {
        return true;
    }
    size_t start = 0;
    while (true)
    {
        const size_t k_Arrow = text.find("->", start);
        if (!Identifier(text.substr(start, k_Arrow - start)))
        {
            return false;
        }
        if (k_Arrow == std::string_view::npos)
        {
            return true;
        }
        start = k_Arrow + 2;
    }
}

// Printable ASCII (no terminal escapes reach a generated comment or a report
// line).
auto Printable(std::string_view text) -> bool
{
    for (const char k_C : text)
    {
        if (static_cast<unsigned char>(k_C) < 0x20 || static_cast<unsigned char>(k_C) > 0x7e)
        {
            return false;
        }
    }
    return true;
}

struct Reader
{
    std::string& m_Error;

    auto Fail(std::string_view where, std::string_view what) -> bool
    {
        m_Error = std::string(where) + ": " + std::string(what);
        return false;
    }

    // Only `allowed` keys (an unknown key is refused, not ignored: a typo must
    // not drop a contract silently).
    auto Keys(const toml::table& table, std::string_view where, std::initializer_list<std::string_view> allowed) -> bool
    {
        for (const auto& [key, value] : table)
        {
            bool known = false;
            for (const std::string_view k_Name : allowed)
            {
                known = known || key.str() == k_Name;
            }
            if (!known)
            {
                return Fail(where, "unknown key (see the manual, chapter 25, Binding overlays)");
            }
        }
        return true;
    }

    auto Name(const toml::table& table, std::string_view key, std::string_view where) -> std::optional<std::string>
    {
        auto value = table[key].value_exact<std::string>();
        if (!value || !Identifier(*value))
        {
            Fail(where, std::string(key) + " must be an ASCII C identifier");
            return std::nullopt;
        }
        return value;
    }

    // An optional citation / text field: printable, at most overlay_max_string
    // bytes.
    auto Text(const toml::table& table, std::string_view key, std::string_view where, bool& ok)
        -> std::optional<std::string>
    {
        const toml::node* node = table.get(key);
        if (!node)
        {
            return std::string();
        }
        auto value = node->value_exact<std::string>();
        if (!value || value->empty() || value->size() > k_OverlayMaxString || !Printable(*value))
        {
            ok = Fail(where, std::string(key) + " must be a non-empty printable string of at " + "most 1024 bytes");
            return std::nullopt;
        }
        return value;
    }

    auto Tables(const toml::table& doc, std::string_view key) -> const toml::array*
    {
        const toml::node* node = doc.get(key);
        if (!node)
        {
            return nullptr;
        }
        const toml::array* array = node->as_array();
        if (!array || !array->is_array_of_tables())
        {
            Fail(key, "must be an array of tables");
            return nullptr;
        }
        if (array->size() > k_OverlayMaxEntries)
        {
            Fail(key, "too many entries (at most 262144)");
            return nullptr;
        }
        return array;
    }
};
} // namespace

auto ContractKind(std::string_view kind) -> bool
{
    static constexpr std::array<std::string_view, 10> k_Inds = {
        "nonnull",      "optional", "reads",      "reads_bytes",    "writes",
        "writes_bytes", "cstring",  "com_outptr", "com_outptr_opt", "unknown"};
    for (const std::string_view k_Known : k_Inds)
    {
        if (kind == k_Known)
        {
            return true;
        }
    }
    return false;
}

auto ParseOverlay(std::string_view text, std::string& error) -> std::optional<Overlay>
{
    if (text.size() > k_OverlayMaxBytes)
    {
        error = "overlay exceeds 8 MiB";
        return std::nullopt;
    }
    toml::parse_result parsed = toml::parse(text);
    if (!parsed)
    {
        error = "invalid TOML at line " + std::to_string(parsed.error().source().begin.line);
        return std::nullopt;
    }
    toml::table doc = std::move(parsed).table();
    Reader read{error};
    if (!read.Keys(doc, "overlay",
                   {"schema", "param", "result", "interface", "status", "unsafe", "single", "address", "addref"}))
    {
        return std::nullopt;
    }
    if (doc["schema"].value_exact<int64_t>() != int64_t{1})
    {
        error = "overlay: schema must be 1";
        return std::nullopt;
    }
    Overlay overlay;
    for (const std::string_view k_ArrayKey :
         {"param", "result", "interface", "status", "unsafe", "single", "address", "addref"})
    {
        if (doc.get(k_ArrayKey) && !read.Tables(doc, k_ArrayKey))
        {
            return std::nullopt;
        }
    }
    if (const toml::array* params = read.Tables(doc, "param"))
    {
        for (const toml::node& node : *params)
        {
            const toml::table& entry = *node.as_table();
            if (!read.Keys(entry, "[[param]]", {"function", "param", "contract", "len"}))
            {
                return std::nullopt;
            }
            const auto k_Function = read.Name(entry, "function", "[[param]]");
            const auto k_Param = k_Function ? read.Name(entry, "param", "[[param]]") : std::nullopt;
            if (!k_Param)
            {
                return std::nullopt;
            }
            Contract contract;
            contract.m_Kind = entry["contract"].value_exact<std::string>().value_or("");
            if (!ContractKind(contract.m_Kind))
            {
                error = "[[param]]: contract must be nonnull, optional, reads, "
                        "reads_bytes, "
                        "writes, writes_bytes, cstring, com_outptr, com_outptr_opt or "
                        "unknown";
                return std::nullopt;
            }
            const bool k_Sized = contract.m_Kind.starts_with("reads") || contract.m_Kind.starts_with("writes");
            const toml::node* lenNode = entry.get("len");
            if (k_Sized)
            {
                const std::optional<std::string> k_Len = lenNode ? lenNode->value_exact<std::string>() : std::nullopt;
                if (!k_Len || !LengthExpression(*k_Len))
                {
                    error = "[[param]]: len (a parameter, a->b path or a constant) is required "
                            "for "
                            "reads / writes and refused otherwise";
                    return std::nullopt;
                }
                contract.m_Len = *k_Len;
            }
            else if (lenNode != nullptr)
            {
                error = "[[param]]: len (a parameter, a->b path or a constant) is required "
                        "for "
                        "reads / writes and refused otherwise";
                return std::nullopt;
            }
            if (!overlay.m_Params[*k_Function].emplace(*k_Param, contract).second)
            {
                error = "[[param]]: " + *k_Function + "." + *k_Param + " is listed twice";
                return std::nullopt;
            }
        }
    }
    if (const toml::array* results = read.Tables(doc, "result"))
    {
        for (const toml::node& node : *results)
        {
            const toml::table& entry = *node.as_table();
            if (!read.Keys(entry, "[[result]]", {"function", "contract"}))
            {
                return std::nullopt;
            }
            const auto k_Function = read.Name(entry, "function", "[[result]]");
            if (!k_Function)
            {
                return std::nullopt;
            }
            const std::string k_Contract = entry["contract"].value_exact<std::string>().value_or("");
            if (k_Contract != "nullable" && k_Contract != "nonnull")
            {
                error = "[[result]]: contract must be nullable or nonnull";
                return std::nullopt;
            }
            if (!overlay.m_Results.emplace(*k_Function, k_Contract).second)
            {
                error = "[[result]]: " + *k_Function + " is listed twice";
                return std::nullopt;
            }
        }
    }
    if (const toml::array* interfaces = read.Tables(doc, "interface"))
    {
        for (const toml::node& node : *interfaces)
        {
            const toml::table& entry = *node.as_table();
            if (!read.Keys(entry, "[[interface]]", {"name", "share", "transfer"}))
            {
                return std::nullopt;
            }
            const auto k_Name = read.Name(entry, "name", "[[interface]]");
            bool ok = k_Name.has_value();
            const auto k_Share = ok ? read.Text(entry, "share", "[[interface]]", ok) : std::nullopt;
            const auto k_Transfer = ok ? read.Text(entry, "transfer", "[[interface]]", ok) : std::nullopt;
            if (!ok || !k_Share || !k_Transfer)
            {
                return std::nullopt;
            }
            if (!overlay.m_Interfaces.emplace(*k_Name, ComInterfaceConfig{*k_Share, *k_Transfer}).second)
            {
                error = "[[interface]]: " + *k_Name + " is listed twice";
                return std::nullopt;
            }
        }
    }
    // `[[status]]` (D-C72) and `[[unsafe]]` (D-C355): one COM method each.
    for (const auto& [k_Key, k_Label, k_Into] : {std::tuple{"status", "[[status]]", &overlay.m_Status},
                                                 std::tuple{"unsafe", "[[unsafe]]", &overlay.m_UnsafeMethods}})
    {
        const toml::array* methods = read.Tables(doc, k_Key);
        if (!methods)
        {
            continue;
        }
        for (const toml::node& node : *methods)
        {
            const toml::table& entry = *node.as_table();
            if (!read.Keys(entry, k_Label, {"interface", "method"}))
            {
                return std::nullopt;
            }
            const auto k_Interface = read.Name(entry, "interface", k_Label);
            const auto k_Method = k_Interface ? read.Name(entry, "method", k_Label) : std::nullopt;
            if (!k_Method)
            {
                return std::nullopt;
            }
            k_Into->insert(*k_Interface + "." + *k_Method);
        }
    }
    // `[[single]]` (D-C359): one COM method parameter proved one element despite
    // a count-like integer beside it.
    if (const toml::array* singles = read.Tables(doc, "single"))
    {
        for (const toml::node& node : *singles)
        {
            const toml::table& entry = *node.as_table();
            if (!read.Keys(entry, "[[single]]", {"interface", "method", "param"}))
            {
                return std::nullopt;
            }
            const auto k_Interface = read.Name(entry, "interface", "[[single]]");
            const auto k_Method = k_Interface ? read.Name(entry, "method", "[[single]]") : std::nullopt;
            const auto k_Param = k_Method ? read.Name(entry, "param", "[[single]]") : std::nullopt;
            if (!k_Param)
            {
                return std::nullopt;
            }
            overlay.m_SingleParams.insert(*k_Interface + "." + *k_Method + "." + *k_Param);
        }
    }
    // `[[address]]` (D-C360): a C type (typedef or record tag) whose integer
    // holds an address.
    if (const toml::array* addresses = read.Tables(doc, "address"))
    {
        for (const toml::node& node : *addresses)
        {
            const toml::table& entry = *node.as_table();
            if (!read.Keys(entry, "[[address]]", {"type"}))
            {
                return std::nullopt;
            }
            const auto k_Type = read.Name(entry, "type", "[[address]]");
            if (!k_Type)
            {
                return std::nullopt;
            }
            overlay.m_AddressTypes.insert(*k_Type);
        }
    }
    // `[[addref]]` (D-C363): the callee AddRefs every interface argument it
    // keeps. `method` is one method or `*` (every method of the interface);
    // `reason` (the SDK citation) is required.
    if (const toml::array* vouched = read.Tables(doc, "addref"))
    {
        for (const toml::node& node : *vouched)
        {
            const toml::table& entry = *node.as_table();
            if (!read.Keys(entry, "[[addref]]", {"interface", "method", "reason"}))
            {
                return std::nullopt;
            }
            const auto k_Interface = read.Name(entry, "interface", "[[addref]]");
            if (!k_Interface)
            {
                return std::nullopt;
            }
            const bool k_Every = entry["method"].value_exact<std::string>() == std::string("*");
            const auto k_Method = k_Every ? std::optional<std::string>("*") : read.Name(entry, "method", "[[addref]]");
            if (!k_Method)
            {
                error = "[[addref]]: method must be an ASCII C identifier or *";
                return std::nullopt;
            }
            bool ok = true;
            const auto k_Reason = read.Text(entry, "reason", "[[addref]]", ok);
            if (!ok || !k_Reason)
            {
                return std::nullopt;
            }
            if (k_Reason->empty())
            {
                error = "[[addref]]: reason (the SDK citation) is required";
                return std::nullopt;
            }
            const std::string k_Key = *k_Interface + "." + *k_Method;
            if (!overlay.m_Addref.emplace(k_Key, *k_Reason).second)
            {
                error = "[[addref]]: " + k_Key + " is listed twice";
                return std::nullopt;
            }
        }
    }
    return overlay;
}

auto ReadOverlay(const std::filesystem::path& path, std::string& error) -> std::optional<Overlay>
{
    const BoundedRead k_Input = ReadBounded(path, k_OverlayMaxBytes);
    if (k_Input.m_Status == BoundedRead::Status::TooLarge)
    {
        error = "overlay exceeds 8 MiB";
        return std::nullopt;
    }
    if (k_Input.m_Status != BoundedRead::Status::Ok)
    {
        error = "cannot read overlay " + path.string();
        return std::nullopt;
    }
    return ParseOverlay(k_Input.m_Text, error);
}
} // namespace Agni::BindC
