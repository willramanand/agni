#include "query/SymbolModel.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "protocol/Json.hpp"

namespace Agni::Query
{
namespace
{

auto OptStringToJson(const std::optional<std::string>& value) -> Protocol::Json
{
    return value.has_value() ? Protocol::Json::String(*value) : Protocol::Json{};
}

auto StringVecToJson(const std::vector<std::string>& values) -> Protocol::Json
{
    auto arr = Protocol::Json::Array();
    for (const auto& value : values)
    {
        arr.Push(Protocol::Json::String(value));
    }
    return arr;
}

auto ReadString(const Protocol::Json& obj, std::string_view key, std::string& out) -> bool
{
    const std::string* ptr = obj.StringAt(key);
    if (ptr == nullptr)
    {
        return false;
    }
    out = *ptr;
    return true;
}

auto ReadOptString(const Protocol::Json& obj, std::string_view key) -> std::optional<std::string>
{
    const Protocol::Json* ptr = obj.Get(key);
    if (ptr == nullptr || ptr->IsNull() || !ptr->IsString())
    {
        return std::nullopt;
    }
    return ptr->Text();
}

auto ReadBool(const Protocol::Json& obj, std::string_view key, bool fallback = false) -> bool
{
    const Protocol::Json* ptr = obj.Get(key);
    if (ptr == nullptr || !ptr->IsBoolean())
    {
        return fallback;
    }
    return ptr->AsBoolean();
}

auto ReadSizeT(const Protocol::Json& obj, std::string_view key, size_t fallback = 0) -> size_t
{
    const auto k_Val = obj.IntegerAt(key);
    if (!k_Val.has_value() || *k_Val < 0)
    {
        return fallback;
    }
    return static_cast<size_t>(*k_Val);
}

auto ReadOptSizeT(const Protocol::Json& obj, std::string_view key) -> std::optional<size_t>
{
    const Protocol::Json* ptr = obj.Get(key);
    if (ptr == nullptr || ptr->IsNull())
    {
        return std::nullopt;
    }
    const auto k_Val = ptr->Integer();
    if (!k_Val.has_value() || *k_Val < 0)
    {
        return std::nullopt;
    }
    return static_cast<size_t>(*k_Val);
}

auto ReadU32(const Protocol::Json& obj, std::string_view key, uint32_t fallback = 0) -> uint32_t
{
    const auto k_Val = obj.IntegerAt(key);
    if (!k_Val.has_value() || *k_Val < 0 || *k_Val > static_cast<int64_t>(UINT32_MAX))
    {
        return fallback;
    }
    return static_cast<uint32_t>(*k_Val);
}

auto ReadStringVec(const Protocol::Json& obj, std::string_view key) -> std::vector<std::string>
{
    std::vector<std::string> out;
    const Protocol::Json* ptr = obj.Get(key);
    if (ptr == nullptr || !ptr->IsArray())
    {
        return out;
    }
    out.reserve(ptr->Items().size());
    for (const auto& item : ptr->Items())
    {
        if (item.IsString())
        {
            out.push_back(item.Text());
        }
    }
    return out;
}

auto SourceLocToJson(const SourceLocFact& loc) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("path", Protocol::Json::String(loc.m_Path));
    obj.Set("line", Protocol::Json::Number(static_cast<int64_t>(loc.m_Line)));
    return obj;
}

auto SourceLocFromJson(const Protocol::Json* ptr) -> std::optional<SourceLocFact>
{
    if (ptr == nullptr || !ptr->IsObject())
    {
        return std::nullopt;
    }
    SourceLocFact loc;
    ReadString(*ptr, "path", loc.m_Path);
    loc.m_Line = ReadU32(*ptr, "line");
    return loc;
}

auto ReceiverToJson(const ReceiverFact& recv) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("origin", Protocol::Json::String(recv.m_Origin));
    obj.Set("type", Protocol::Json::String(recv.m_Type));
    obj.Set("mode", Protocol::Json::String(recv.m_Mode));
    obj.Set("pinned", Protocol::Json::Boolean(recv.m_Pinned));
    obj.Set("field_view", StringVecToJson(recv.m_FieldView));
    return obj;
}

auto ReceiverToCompactJson(const ReceiverFact& recv) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("origin", Protocol::Json::String(recv.m_Origin));
    obj.Set("type", Protocol::Json::String(recv.m_Type));
    obj.Set("mode", Protocol::Json::String(recv.m_Mode));
    if (recv.m_Pinned)
    {
        obj.Set("pinned", Protocol::Json::Boolean(true));
    }
    if (!recv.m_FieldView.empty())
    {
        obj.Set("field_view", StringVecToJson(recv.m_FieldView));
    }
    return obj;
}

auto ReceiverFromJson(const Protocol::Json* ptr) -> std::optional<ReceiverFact>
{
    if (ptr == nullptr || !ptr->IsObject())
    {
        return std::nullopt;
    }
    ReceiverFact recv;
    ReadString(*ptr, "origin", recv.m_Origin);
    ReadString(*ptr, "type", recv.m_Type);
    ReadString(*ptr, "mode", recv.m_Mode);
    recv.m_Pinned = ReadBool(*ptr, "pinned");
    recv.m_FieldView = ReadStringVec(*ptr, "field_view");
    return recv;
}

auto DefaultValueToJson(const DefaultValueFact& def) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("spelling", Protocol::Json::String(def.m_Spelling));
    obj.Set("type", Protocol::Json::String(def.m_Type));
    obj.Set("value_kind", Protocol::Json::String(def.m_ValueKind));
    obj.Set("value_text", Protocol::Json::String(def.m_ValueText));
    obj.Set("target", Protocol::Json::String(def.m_Target));
    return obj;
}

auto DefaultValueFromJson(const Protocol::Json* ptr) -> std::optional<DefaultValueFact>
{
    if (ptr == nullptr || !ptr->IsObject())
    {
        return std::nullopt;
    }
    DefaultValueFact def;
    ReadString(*ptr, "spelling", def.m_Spelling);
    ReadString(*ptr, "type", def.m_Type);
    ReadString(*ptr, "value_kind", def.m_ValueKind);
    ReadString(*ptr, "value_text", def.m_ValueText);
    ReadString(*ptr, "target", def.m_Target);
    return def;
}

auto ParameterToJson(const ParameterFact& param) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("position", Protocol::Json::Number(static_cast<int64_t>(param.m_Position)));
    obj.Set("name", Protocol::Json::String(param.m_Name));
    obj.Set("type", Protocol::Json::String(param.m_Type));
    obj.Set("mode", Protocol::Json::String(param.m_Mode));
    obj.Set("transfer", Protocol::Json::String(param.m_Transfer));
    obj.Set("pinned", Protocol::Json::Boolean(param.m_Pinned));
    obj.Set("params", Protocol::Json::Boolean(param.m_Params));
    obj.Set("default", param.m_Default.has_value() ? DefaultValueToJson(*param.m_Default) : Protocol::Json{});
    return obj;
}

auto ParameterToCompactJson(const ParameterFact& param) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("position", Protocol::Json::Number(static_cast<int64_t>(param.m_Position)));
    obj.Set("name", Protocol::Json::String(param.m_Name));
    obj.Set("type", Protocol::Json::String(param.m_Type));
    obj.Set("mode", Protocol::Json::String(param.m_Mode));
    obj.Set("transfer", Protocol::Json::String(param.m_Transfer));
    if (param.m_Pinned)
    {
        obj.Set("pinned", Protocol::Json::Boolean(true));
    }
    if (param.m_Params)
    {
        obj.Set("params", Protocol::Json::Boolean(true));
    }
    if (param.m_Default.has_value())
    {
        obj.Set("default", DefaultValueToJson(*param.m_Default));
    }
    return obj;
}

auto ParameterFromJson(const Protocol::Json& obj) -> std::optional<ParameterFact>
{
    if (!obj.IsObject())
    {
        return std::nullopt;
    }
    ParameterFact param;
    param.m_Position = ReadSizeT(obj, "position");
    ReadString(obj, "name", param.m_Name);
    ReadString(obj, "type", param.m_Type);
    ReadString(obj, "mode", param.m_Mode);
    ReadString(obj, "transfer", param.m_Transfer);
    param.m_Pinned = ReadBool(obj, "pinned");
    param.m_Params = ReadBool(obj, "params");
    param.m_Default = DefaultValueFromJson(obj.Get("default"));
    return param;
}

auto ArityToJson(const ArityFact& arity) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("required_direct", arity.m_RequiredDirect.has_value()
                                   ? Protocol::Json::Number(static_cast<int64_t>(*arity.m_RequiredDirect))
                                   : Protocol::Json{});
    obj.Set("full", Protocol::Json::Number(static_cast<int64_t>(arity.m_Full)));
    obj.Set("unavailable_reason", OptStringToJson(arity.m_UnavailableReason));
    obj.Set("params_variadic", Protocol::Json::Boolean(arity.m_ParamsVariadic));
    obj.Set("params_position", arity.m_ParamsPosition.has_value()
                                   ? Protocol::Json::Number(static_cast<int64_t>(*arity.m_ParamsPosition))
                                   : Protocol::Json{});
    obj.Set("params_element_type", Protocol::Json::String(arity.m_ParamsElementType));
    obj.Set("c_variadic", Protocol::Json::Boolean(arity.m_CVariadic));
    return obj;
}

auto ArityToCompactJson(const ArityFact& arity) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    if (arity.m_RequiredDirect.has_value())
    {
        obj.Set("required_direct", Protocol::Json::Number(static_cast<int64_t>(*arity.m_RequiredDirect)));
    }
    obj.Set("full", Protocol::Json::Number(static_cast<int64_t>(arity.m_Full)));
    if (arity.m_UnavailableReason.has_value())
    {
        obj.Set("unavailable_reason", Protocol::Json::String(*arity.m_UnavailableReason));
    }
    if (arity.m_ParamsVariadic)
    {
        obj.Set("params_variadic", Protocol::Json::Boolean(true));
    }
    if (arity.m_ParamsPosition.has_value())
    {
        obj.Set("params_position", Protocol::Json::Number(static_cast<int64_t>(*arity.m_ParamsPosition)));
    }
    if (!arity.m_ParamsElementType.empty())
    {
        obj.Set("params_element_type", Protocol::Json::String(arity.m_ParamsElementType));
    }
    if (arity.m_CVariadic)
    {
        obj.Set("c_variadic", Protocol::Json::Boolean(true));
    }
    return obj;
}

auto ArityFromJson(const Protocol::Json* ptr) -> std::optional<ArityFact>
{
    if (ptr == nullptr || !ptr->IsObject())
    {
        return std::nullopt;
    }
    ArityFact arity;
    arity.m_RequiredDirect = ReadOptSizeT(*ptr, "required_direct");
    arity.m_Full = ReadSizeT(*ptr, "full");
    arity.m_UnavailableReason = ReadOptString(*ptr, "unavailable_reason");
    arity.m_ParamsVariadic = ReadBool(*ptr, "params_variadic");
    arity.m_ParamsPosition = ReadOptSizeT(*ptr, "params_position");
    ReadString(*ptr, "params_element_type", arity.m_ParamsElementType);
    arity.m_CVariadic = ReadBool(*ptr, "c_variadic");
    return arity;
}

auto DispatchToJson(const DispatchFact& dispatch) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("origin", Protocol::Json::String(dispatch.m_Origin));
    obj.Set("interface", OptStringToJson(dispatch.m_Interface));
    obj.Set("delegated_via", OptStringToJson(dispatch.m_DelegatedVia));
    return obj;
}

auto DispatchToCompactJson(const DispatchFact& dispatch) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("origin", Protocol::Json::String(dispatch.m_Origin));
    if (dispatch.m_Interface.has_value())
    {
        obj.Set("interface", Protocol::Json::String(*dispatch.m_Interface));
    }
    if (dispatch.m_DelegatedVia.has_value())
    {
        obj.Set("delegated_via", Protocol::Json::String(*dispatch.m_DelegatedVia));
    }
    return obj;
}

auto DispatchFromJson(const Protocol::Json* ptr) -> std::optional<DispatchFact>
{
    if (ptr == nullptr || !ptr->IsObject())
    {
        return std::nullopt;
    }
    DispatchFact dispatch;
    ReadString(*ptr, "origin", dispatch.m_Origin);
    dispatch.m_Interface = ReadOptString(*ptr, "interface");
    dispatch.m_DelegatedVia = ReadOptString(*ptr, "delegated_via");
    return dispatch;
}

auto ContractToJson(const ContractFact& contract) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("provenance", Protocol::Json::String(contract.m_Provenance));
    obj.Set("alloc", Protocol::Json::String(contract.m_Alloc));
    obj.Set("panics", Protocol::Json::String(contract.m_Panics));
    obj.Set("blocks", Protocol::Json::String(contract.m_Blocks));
    obj.Set("thread", Protocol::Json::String(contract.m_Thread));
    return obj;
}

auto ContractFromJson(const Protocol::Json* ptr) -> std::optional<ContractFact>
{
    if (ptr == nullptr || !ptr->IsObject())
    {
        return std::nullopt;
    }
    ContractFact contract;
    ReadString(*ptr, "provenance", contract.m_Provenance);
    ReadString(*ptr, "alloc", contract.m_Alloc);
    ReadString(*ptr, "panics", contract.m_Panics);
    ReadString(*ptr, "blocks", contract.m_Blocks);
    ReadString(*ptr, "thread", contract.m_Thread);
    return contract;
}

auto MemberSummaryToJson(const MemberSummary& member) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("name", Protocol::Json::String(member.m_Name));
    obj.Set("kind", Protocol::Json::String(member.m_Kind));
    obj.Set("path", Protocol::Json::String(member.m_Path));
    obj.Set("signature", Protocol::Json::String(member.m_Signature));
    obj.Set("associated", Protocol::Json::Boolean(member.m_Associated));
    return obj;
}

auto MemberSummaryToCompactJson(const MemberSummary& member) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("name", Protocol::Json::String(member.m_Name));
    obj.Set("kind", Protocol::Json::String(member.m_Kind));
    obj.Set("path", Protocol::Json::String(member.m_Path));
    obj.Set("signature", Protocol::Json::String(member.m_Signature));
    if (member.m_Associated)
    {
        obj.Set("associated", Protocol::Json::Boolean(true));
    }
    return obj;
}

auto MemberSummaryFromJson(const Protocol::Json& obj) -> std::optional<MemberSummary>
{
    if (!obj.IsObject())
    {
        return std::nullopt;
    }
    MemberSummary member;
    ReadString(obj, "name", member.m_Name);
    ReadString(obj, "kind", member.m_Kind);
    ReadString(obj, "path", member.m_Path);
    ReadString(obj, "signature", member.m_Signature);
    member.m_Associated = ReadBool(obj, "associated");
    return member;
}

auto CoverageEntryToJson(const StdCoverageEntry& entry) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("module", Protocol::Json::String(entry.m_Module));
    obj.Set("file", Protocol::Json::String(entry.m_File));
    obj.Set("status", Protocol::Json::String(entry.m_Status));
    obj.Set("reason", Protocol::Json::String(entry.m_Reason));
    obj.Set("symbol_count", Protocol::Json::Number(static_cast<int64_t>(entry.m_SymbolCount)));
    return obj;
}

auto CoverageEntryFromJson(const Protocol::Json& obj) -> std::optional<StdCoverageEntry>
{
    if (!obj.IsObject())
    {
        return std::nullopt;
    }
    StdCoverageEntry entry;
    ReadString(obj, "module", entry.m_Module);
    ReadString(obj, "file", entry.m_File);
    ReadString(obj, "status", entry.m_Status);
    ReadString(obj, "reason", entry.m_Reason);
    entry.m_SymbolCount = ReadSizeT(obj, "symbol_count");
    return entry;
}

class SymbolIndexJsonReader
{
public:
    explicit SymbolIndexJsonReader(std::string_view input, SymbolIndexParseMode mode = SymbolIndexParseMode::Full,
                                   std::vector<std::pair<size_t, size_t>>* outRecordSpans = nullptr) noexcept
        : m_Input(input), m_Mode(mode), m_OutRecordSpans(outRecordSpans)
    {
    }

    [[nodiscard]]
    auto ParseRoot() -> std::optional<SymbolIndex>
    {
        SymbolIndex idx;
        if (!ParseIndexObject(idx))
        {
            return std::nullopt;
        }
        SkipWs();
        if (m_Pos != m_Input.size())
        {
            return std::nullopt;
        }
        return idx;
    }

    [[nodiscard]]
    auto ParseSingleRecord() -> std::optional<SymbolRecord>
    {
        SymbolRecord rec;
        if (!ParseRecord(rec))
        {
            return std::nullopt;
        }
        SkipWs();
        if (m_Pos != m_Input.size())
        {
            return std::nullopt;
        }
        return rec;
    }

private:
    static constexpr size_t k_MaxDepth = 64;
    static constexpr size_t k_MaxReserveRecords = 16384;
    static constexpr size_t k_ApproxBytesPerRecord = 800;

    std::string_view m_Input;
    SymbolIndexParseMode m_Mode = SymbolIndexParseMode::Full;
    std::vector<std::pair<size_t, size_t>>* m_OutRecordSpans = nullptr;
    size_t m_Pos = 0;
    std::string m_KeyScratch;

    void SkipWs() noexcept
    {
        const char* p = m_Input.data() + m_Pos;
        const char* const k_End = m_Input.data() + m_Input.size();
        while (p < k_End && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        {
            ++p;
        }
        m_Pos = static_cast<size_t>(p - m_Input.data());
    }

    auto ConsumeChar(char expected) noexcept -> bool
    {
        SkipWs();
        if (m_Pos >= m_Input.size() || m_Input[m_Pos] != expected)
        {
            return false;
        }
        ++m_Pos;
        return true;
    }

    auto ConsumeLiteral(std::string_view word) noexcept -> bool
    {
        if (m_Input.size() - m_Pos < word.size())
        {
            return false;
        }
        if (m_Input.substr(m_Pos, word.size()) != word)
        {
            return false;
        }
        m_Pos += word.size();
        return true;
    }

    auto TryConsumeNull() noexcept -> bool
    {
        SkipWs();
        return ConsumeLiteral("null");
    }

    static auto HexDigit(char ch, uint32_t& out) noexcept -> bool
    {
        if (ch >= '0' && ch <= '9')
        {
            out = static_cast<uint32_t>(ch - '0');
            return true;
        }
        if (ch >= 'a' && ch <= 'f')
        {
            out = static_cast<uint32_t>(ch - 'a' + 10);
            return true;
        }
        if (ch >= 'A' && ch <= 'F')
        {
            out = static_cast<uint32_t>(ch - 'A' + 10);
            return true;
        }
        return false;
    }

    auto ReadHex4(uint32_t& out) noexcept -> bool
    {
        if (m_Input.size() - m_Pos < 4)
        {
            return false;
        }
        uint32_t value = 0;
        for (size_t i = 0; i < 4; ++i)
        {
            uint32_t digit = 0;
            if (!HexDigit(m_Input[m_Pos++], digit))
            {
                return false;
            }
            value = (value << 4U) | digit;
        }
        out = value;
        return true;
    }

    static void AppendUtf8(uint32_t codePoint, std::string& out)
    {
        if (codePoint <= 0x7FU)
        {
            out.push_back(static_cast<char>(codePoint));
        }
        else if (codePoint <= 0x7FFU)
        {
            out.push_back(static_cast<char>(0xC0U | (codePoint >> 6U)));
            out.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
        }
        else if (codePoint <= 0xFFFFU)
        {
            out.push_back(static_cast<char>(0xE0U | (codePoint >> 12U)));
            out.push_back(static_cast<char>(0x80U | ((codePoint >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0U | (codePoint >> 18U)));
            out.push_back(static_cast<char>(0x80U | ((codePoint >> 12U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | ((codePoint >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
        }
    }

    auto ReadUnicodeEscape(std::string* out) -> bool
    {
        uint32_t point = 0;
        if (!ReadHex4(point))
        {
            return false;
        }
        if (point >= 0xD800U && point <= 0xDBFFU)
        {
            if (!ConsumeLiteral("\\u"))
            {
                return false;
            }
            uint32_t low = 0;
            if (!ReadHex4(low) || low < 0xDC00U || low > 0xDFFFU)
            {
                return false;
            }
            point = 0x10000U + ((point - 0xD800U) << 10U) + (low - 0xDC00U);
        }
        else if (point >= 0xDC00U && point <= 0xDFFFU)
        {
            return false;
        }
        if (out != nullptr)
        {
            AppendUtf8(point, *out);
        }
        return true;
    }

    auto ReadEscape(std::string* out) -> bool
    {
        if (m_Pos >= m_Input.size())
        {
            return false;
        }
        const char k_Esc = m_Input[m_Pos++];
        switch (k_Esc)
        {
        case '"':
        case '\\':
        case '/':
            if (out != nullptr)
            {
                out->push_back(k_Esc);
            }
            return true;
        case 'b':
            if (out != nullptr)
            {
                out->push_back('\b');
            }
            return true;
        case 'f':
            if (out != nullptr)
            {
                out->push_back('\f');
            }
            return true;
        case 'n':
            if (out != nullptr)
            {
                out->push_back('\n');
            }
            return true;
        case 'r':
            if (out != nullptr)
            {
                out->push_back('\r');
            }
            return true;
        case 't':
            if (out != nullptr)
            {
                out->push_back('\t');
            }
            return true;
        case 'u':
            return ReadUnicodeEscape(out);
        default:
            return false;
        }
    }

    static auto ReadHex4Ptr(const char*& p, const char* end, uint32_t& out) noexcept -> bool
    {
        if (end - p < 4)
        {
            return false;
        }
        uint32_t value = 0;
        for (size_t i = 0; i < 4; ++i)
        {
            uint32_t digit = 0;
            if (!HexDigit(*p++, digit))
            {
                return false;
            }
            value = (value << 4U) | digit;
        }
        out = value;
        return true;
    }

    static auto SkipStringPtr(const char*& p, const char* end) noexcept -> bool
    {
        if (p >= end || *p != '"')
        {
            return false;
        }
        ++p;
        while (p < end)
        {
            const auto k_Ch = static_cast<unsigned char>(*p++);
            if (k_Ch == '"')
            {
                return true;
            }
            if (k_Ch < 0x20U)
            {
                return false;
            }
            if (k_Ch == '\\')
            {
                if (p >= end)
                {
                    return false;
                }
                const char k_Esc = *p++;
                switch (k_Esc)
                {
                case '"':
                case '\\':
                case '/':
                case 'b':
                case 'f':
                case 'n':
                case 'r':
                case 't':
                    break;
                case 'u':
                {
                    uint32_t hi = 0;
                    if (!ReadHex4Ptr(p, end, hi))
                    {
                        return false;
                    }
                    if (hi >= 0xD800U && hi <= 0xDBFFU)
                    {
                        if (end - p < 6 || p[0] != '\\' || p[1] != 'u')
                        {
                            return false;
                        }
                        p += 2;
                        uint32_t lo = 0;
                        if (!ReadHex4Ptr(p, end, lo) || lo < 0xDC00U || lo > 0xDFFFU)
                        {
                            return false;
                        }
                    }
                    else if (hi >= 0xDC00U && hi <= 0xDFFFU)
                    {
                        return false;
                    }
                    break;
                }
                default:
                    return false;
                }
            }
        }
        return false;
    }

    static auto SkipNumberPtr(const char*& p, const char* end) noexcept -> bool
    {
        if (p < end && *p == '-')
        {
            ++p;
        }
        if (p >= end)
        {
            return false;
        }
        if (*p == '0')
        {
            ++p;
        }
        else if (*p >= '1' && *p <= '9')
        {
            ++p;
            while (p < end && *p >= '0' && *p <= '9')
            {
                ++p;
            }
        }
        else
        {
            return false;
        }
        if (p < end && *p == '.')
        {
            ++p;
            const char* const k_FracStart = p;
            while (p < end && *p >= '0' && *p <= '9')
            {
                ++p;
            }
            if (p == k_FracStart)
            {
                return false;
            }
        }
        if (p < end && (*p == 'e' || *p == 'E'))
        {
            ++p;
            if (p < end && (*p == '+' || *p == '-'))
            {
                ++p;
            }
            const char* const k_ExpStart = p;
            while (p < end && *p >= '0' && *p <= '9')
            {
                ++p;
            }
            if (p == k_ExpStart)
            {
                return false;
            }
        }
        return true;
    }

    auto ReadStringImpl(std::string* out) -> bool
    {
        SkipWs();
        const char* const k_Base = m_Input.data();
        const char* const k_End = k_Base + m_Input.size();
        const char* p = k_Base + m_Pos;
        if (p >= k_End || *p != '"')
        {
            return false;
        }
        ++p;
        if (out != nullptr)
        {
            out->clear();
        }
        const char* chunkStart = p;
        while (p < k_End)
        {
            const auto k_Ch = static_cast<unsigned char>(*p);
            if (k_Ch == '"')
            {
                if (out != nullptr)
                {
                    if (p > chunkStart)
                    {
                        if (out->empty())
                        {
                            out->assign(chunkStart, static_cast<size_t>(p - chunkStart));
                        }
                        else
                        {
                            out->append(chunkStart, static_cast<size_t>(p - chunkStart));
                        }
                    }
                }
                m_Pos = static_cast<size_t>((p + 1) - k_Base);
                return true;
            }
            if (k_Ch < 0x20U)
            {
                return false;
            }
            if (k_Ch == '\\')
            {
                if (out != nullptr && p > chunkStart)
                {
                    out->append(chunkStart, static_cast<size_t>(p - chunkStart));
                }
                m_Pos = static_cast<size_t>((p + 1) - k_Base);
                if (!ReadEscape(out))
                {
                    return false;
                }
                p = k_Base + m_Pos;
                chunkStart = p;
                continue;
            }
            ++p;
        }
        return false;
    }

    auto ReadString(std::string& out) -> bool
    {
        return ReadStringImpl(&out);
    }

    auto ReadOptString(std::optional<std::string>& out) -> bool
    {
        if (TryConsumeNull())
        {
            out.reset();
            return true;
        }
        std::string value;
        if (!ReadString(value))
        {
            return false;
        }
        out = std::move(value);
        return true;
    }

    auto ReadKey(std::string_view& outKey) -> bool
    {
        SkipWs();
        const char* const k_Base = m_Input.data();
        const char* const k_End = k_Base + m_Input.size();
        const char* p = k_Base + m_Pos;
        if (p >= k_End || *p != '"')
        {
            return false;
        }
        const size_t k_OpenPos = m_Pos;
        ++p;
        const char* const k_Start = p;
        while (p < k_End)
        {
            const auto k_Ch = static_cast<unsigned char>(*p);
            if (k_Ch == '"')
            {
                outKey = std::string_view(k_Start, static_cast<size_t>(p - k_Start));
                m_Pos = static_cast<size_t>((p + 1) - k_Base);
                return true;
            }
            if (k_Ch < 0x20U)
            {
                return false;
            }
            if (k_Ch == '\\')
            {
                m_Pos = k_OpenPos;
                if (!ReadString(m_KeyScratch))
                {
                    return false;
                }
                outKey = m_KeyScratch;
                return true;
            }
            ++p;
        }
        return false;
    }

    auto ReadBool(bool& out) noexcept -> bool
    {
        SkipWs();
        if (ConsumeLiteral("true"))
        {
            out = true;
            return true;
        }
        if (ConsumeLiteral("false"))
        {
            out = false;
            return true;
        }
        return false;
    }

    auto ReadUnsignedBounded(uint64_t maxVal, uint64_t& out) noexcept -> bool
    {
        SkipWs();
        if (m_Pos >= m_Input.size())
        {
            return false;
        }
        const char k_First = m_Input[m_Pos];
        if (k_First < '0' || k_First > '9')
        {
            return false;
        }
        uint64_t value = 0;
        if (k_First == '0')
        {
            ++m_Pos;
            if (m_Pos < m_Input.size())
            {
                const char k_Next = m_Input[m_Pos];
                if ((k_Next >= '0' && k_Next <= '9') || k_Next == '.' || k_Next == 'e' || k_Next == 'E')
                {
                    return false;
                }
            }
        }
        else
        {
            while (m_Pos < m_Input.size())
            {
                const char k_Ch = m_Input[m_Pos];
                if (k_Ch >= '0' && k_Ch <= '9')
                {
                    const auto k_Digit = static_cast<uint64_t>(k_Ch - '0');
                    if (value > (maxVal - k_Digit) / 10U)
                    {
                        return false;
                    }
                    value = value * 10U + k_Digit;
                    ++m_Pos;
                }
                else if (k_Ch == '.' || k_Ch == 'e' || k_Ch == 'E')
                {
                    return false;
                }
                else
                {
                    break;
                }
            }
        }
        out = value;
        return true;
    }

    auto ReadSizeT(size_t& out) noexcept -> bool
    {
        constexpr uint64_t k_Max = std::min<uint64_t>(static_cast<uint64_t>(std::numeric_limits<int64_t>::max()),
                                                      static_cast<uint64_t>(std::numeric_limits<size_t>::max()));
        uint64_t value = 0;
        if (!ReadUnsignedBounded(k_Max, value))
        {
            return false;
        }
        out = static_cast<size_t>(value);
        return true;
    }

    auto ReadOptSizeT(std::optional<size_t>& out) noexcept -> bool
    {
        if (TryConsumeNull())
        {
            out.reset();
            return true;
        }
        size_t value = 0;
        if (!ReadSizeT(value))
        {
            return false;
        }
        out = value;
        return true;
    }

    auto ReadU32(uint32_t& out) noexcept -> bool
    {
        uint64_t value = 0;
        if (!ReadUnsignedBounded(static_cast<uint64_t>(UINT32_MAX), value))
        {
            return false;
        }
        out = static_cast<uint32_t>(value);
        return true;
    }

    auto SkipValue(size_t baseDepth) noexcept -> bool
    {
        const char* const k_Base = m_Input.data();
        const char* const k_End = k_Base + m_Input.size();
        const char* p = k_Base + m_Pos;
        std::array<uint8_t, k_MaxDepth + 1> stack{};
        size_t depth = 0;

        const auto k_SkipWs = [&]() noexcept
        {
            while (p < k_End && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
            {
                ++p;
            }
        };

        while (true)
        {
            k_SkipWs();
            if (p >= k_End)
            {
                return false;
            }
            const char k_Ch = *p;
            if (k_Ch == '{' || k_Ch == '[')
            {
                if (baseDepth + depth + 1 > k_MaxDepth)
                {
                    return false;
                }
                const bool k_IsObj = (k_Ch == '{');
                ++p;
                k_SkipWs();
                if (p < k_End && *p == (k_IsObj ? '}' : ']'))
                {
                    ++p;
                }
                else
                {
                    stack[depth++] = k_IsObj ? 1U : 0U;
                    if (k_IsObj)
                    {
                        if (!SkipStringPtr(p, k_End))
                        {
                            return false;
                        }
                        k_SkipWs();
                        if (p >= k_End || *p != ':')
                        {
                            return false;
                        }
                        ++p;
                    }
                    continue;
                }
            }
            else if (k_Ch == '"')
            {
                if (!SkipStringPtr(p, k_End))
                {
                    return false;
                }
            }
            else if (k_Ch == 't')
            {
                if (k_End - p < 4 || std::memcmp(p, "true", 4) != 0)
                {
                    return false;
                }
                p += 4;
            }
            else if (k_Ch == 'f')
            {
                if (k_End - p < 5 || std::memcmp(p, "false", 5) != 0)
                {
                    return false;
                }
                p += 5;
            }
            else if (k_Ch == 'n')
            {
                if (k_End - p < 4 || std::memcmp(p, "null", 4) != 0)
                {
                    return false;
                }
                p += 4;
            }
            else if (k_Ch == '-' || (k_Ch >= '0' && k_Ch <= '9'))
            {
                if (!SkipNumberPtr(p, k_End))
                {
                    return false;
                }
            }
            else
            {
                return false;
            }

            while (true)
            {
                if (depth == 0)
                {
                    m_Pos = static_cast<size_t>(p - k_Base);
                    return true;
                }
                k_SkipWs();
                if (p >= k_End)
                {
                    return false;
                }
                const bool k_IsObj = (stack[depth - 1] != 0U);
                const char k_Close = k_IsObj ? '}' : ']';
                if (*p == k_Close)
                {
                    ++p;
                    --depth;
                    continue;
                }
                if (*p != ',')
                {
                    return false;
                }
                ++p;
                k_SkipWs();
                if (k_IsObj)
                {
                    if (!SkipStringPtr(p, k_End))
                    {
                        return false;
                    }
                    k_SkipWs();
                    if (p >= k_End || *p != ':')
                    {
                        return false;
                    }
                    ++p;
                }
                break;
            }
        }
    }

    template <typename Fn>
    auto ParseObject(Fn&& onField) -> bool
    {
        if (!ConsumeChar('{'))
        {
            return false;
        }
        SkipWs();
        if (m_Pos < m_Input.size() && m_Input[m_Pos] == '}')
        {
            ++m_Pos;
            return true;
        }
        while (true)
        {
            std::string_view key;
            if (!ReadKey(key) || !ConsumeChar(':') || !onField(key))
            {
                return false;
            }
            SkipWs();
            if (m_Pos >= m_Input.size())
            {
                return false;
            }
            if (m_Input[m_Pos] == ',')
            {
                ++m_Pos;
                continue;
            }
            if (m_Input[m_Pos] == '}')
            {
                ++m_Pos;
                return true;
            }
            return false;
        }
    }

    template <typename Fn>
    auto ParseArray(Fn&& onElement) -> bool
    {
        if (!ConsumeChar('['))
        {
            return false;
        }
        SkipWs();
        if (m_Pos < m_Input.size() && m_Input[m_Pos] == ']')
        {
            ++m_Pos;
            return true;
        }
        while (true)
        {
            if (!onElement())
            {
                return false;
            }
            SkipWs();
            if (m_Pos >= m_Input.size())
            {
                return false;
            }
            if (m_Input[m_Pos] == ',')
            {
                ++m_Pos;
                continue;
            }
            if (m_Input[m_Pos] == ']')
            {
                ++m_Pos;
                return true;
            }
            return false;
        }
    }

    auto ReadStringVec(std::vector<std::string>& out) -> bool
    {
        out.clear();
        return ParseArray(
            [&]() -> bool
            {
                std::string value;
                if (!ReadString(value))
                {
                    return false;
                }
                out.push_back(std::move(value));
                return true;
            });
    }

    auto ParseSourceLoc(std::optional<SourceLocFact>& out) -> bool
    {
        if (TryConsumeNull())
        {
            out.reset();
            return true;
        }
        SourceLocFact loc;
        const bool k_Ok = ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key == "path")
                {
                    return ReadString(loc.m_Path);
                }
                if (key == "line")
                {
                    return ReadU32(loc.m_Line);
                }
                return SkipValue(4);
            });
        if (!k_Ok)
        {
            return false;
        }
        out = std::move(loc);
        return true;
    }

    auto ParseReceiver(std::optional<ReceiverFact>& out) -> bool
    {
        if (TryConsumeNull())
        {
            out.reset();
            return true;
        }
        ReceiverFact recv;
        const bool k_Ok = ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key == "origin")
                {
                    return ReadString(recv.m_Origin);
                }
                if (key == "type")
                {
                    return ReadString(recv.m_Type);
                }
                if (key == "mode")
                {
                    return ReadString(recv.m_Mode);
                }
                if (key == "pinned")
                {
                    return ReadBool(recv.m_Pinned);
                }
                if (key == "field_view")
                {
                    return ReadStringVec(recv.m_FieldView);
                }
                return SkipValue(4);
            });
        if (!k_Ok)
        {
            return false;
        }
        out = std::move(recv);
        return true;
    }

    auto ParseDefaultValue(std::optional<DefaultValueFact>& out) -> bool
    {
        if (TryConsumeNull())
        {
            out.reset();
            return true;
        }
        DefaultValueFact def;
        const bool k_Ok = ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key == "spelling")
                {
                    return ReadString(def.m_Spelling);
                }
                if (key == "type")
                {
                    return ReadString(def.m_Type);
                }
                if (key == "value_kind")
                {
                    return ReadString(def.m_ValueKind);
                }
                if (key == "value_text")
                {
                    return ReadString(def.m_ValueText);
                }
                if (key == "target")
                {
                    return ReadString(def.m_Target);
                }
                return SkipValue(6);
            });
        if (!k_Ok)
        {
            return false;
        }
        out = std::move(def);
        return true;
    }

    auto ParseParameter(ParameterFact& param) -> bool
    {
        return ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key == "position")
                {
                    return ReadSizeT(param.m_Position);
                }
                if (key == "name")
                {
                    return ReadString(param.m_Name);
                }
                if (key == "type")
                {
                    return ReadString(param.m_Type);
                }
                if (key == "mode")
                {
                    return ReadString(param.m_Mode);
                }
                if (key == "transfer")
                {
                    return ReadString(param.m_Transfer);
                }
                if (key == "pinned")
                {
                    return ReadBool(param.m_Pinned);
                }
                if (key == "params")
                {
                    return ReadBool(param.m_Params);
                }
                if (key == "default")
                {
                    return ParseDefaultValue(param.m_Default);
                }
                return SkipValue(5);
            });
    }

    auto ParseArity(std::optional<ArityFact>& out) -> bool
    {
        if (TryConsumeNull())
        {
            out.reset();
            return true;
        }
        ArityFact arity;
        const bool k_Ok = ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key == "required_direct")
                {
                    return ReadOptSizeT(arity.m_RequiredDirect);
                }
                if (key == "full")
                {
                    return ReadSizeT(arity.m_Full);
                }
                if (key == "unavailable_reason")
                {
                    return ReadOptString(arity.m_UnavailableReason);
                }
                if (key == "params_variadic")
                {
                    return ReadBool(arity.m_ParamsVariadic);
                }
                if (key == "params_position")
                {
                    return ReadOptSizeT(arity.m_ParamsPosition);
                }
                if (key == "params_element_type")
                {
                    return ReadString(arity.m_ParamsElementType);
                }
                if (key == "c_variadic")
                {
                    return ReadBool(arity.m_CVariadic);
                }
                return SkipValue(4);
            });
        if (!k_Ok)
        {
            return false;
        }
        out = std::move(arity);
        return true;
    }

    auto ParseDispatch(std::optional<DispatchFact>& out) -> bool
    {
        if (TryConsumeNull())
        {
            out.reset();
            return true;
        }
        DispatchFact dispatch;
        const bool k_Ok = ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key == "origin")
                {
                    return ReadString(dispatch.m_Origin);
                }
                if (key == "interface")
                {
                    return ReadOptString(dispatch.m_Interface);
                }
                if (key == "delegated_via")
                {
                    return ReadOptString(dispatch.m_DelegatedVia);
                }
                return SkipValue(4);
            });
        if (!k_Ok)
        {
            return false;
        }
        out = std::move(dispatch);
        return true;
    }

    auto ParseContract(std::optional<ContractFact>& out) -> bool
    {
        if (TryConsumeNull())
        {
            out.reset();
            return true;
        }
        ContractFact contract;
        const bool k_Ok = ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key == "provenance")
                {
                    return ReadString(contract.m_Provenance);
                }
                if (key == "alloc")
                {
                    return ReadString(contract.m_Alloc);
                }
                if (key == "panics")
                {
                    return ReadString(contract.m_Panics);
                }
                if (key == "blocks")
                {
                    return ReadString(contract.m_Blocks);
                }
                if (key == "thread")
                {
                    return ReadString(contract.m_Thread);
                }
                return SkipValue(4);
            });
        if (!k_Ok)
        {
            return false;
        }
        out = std::move(contract);
        return true;
    }

    auto ParseMember(MemberSummary& member) -> bool
    {
        return ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key == "name")
                {
                    return ReadString(member.m_Name);
                }
                if (key == "kind")
                {
                    return ReadString(member.m_Kind);
                }
                if (key == "path")
                {
                    return ReadString(member.m_Path);
                }
                if (key == "signature")
                {
                    return ReadString(member.m_Signature);
                }
                if (key == "associated")
                {
                    return ReadBool(member.m_Associated);
                }
                return SkipValue(5);
            });
    }

    auto ParseCoverageEntry(StdCoverageEntry& entry) -> bool
    {
        return ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key == "module")
                {
                    return ReadString(entry.m_Module);
                }
                if (key == "file")
                {
                    return ReadString(entry.m_File);
                }
                if (key == "status")
                {
                    return ReadString(entry.m_Status);
                }
                if (key == "reason")
                {
                    return ReadString(entry.m_Reason);
                }
                if (key == "symbol_count")
                {
                    return ReadSizeT(entry.m_SymbolCount);
                }
                return SkipValue(4);
            });
    }

    auto ParseRecord(SymbolRecord& rec) -> bool
    {
        bool hasId = false;
        bool hasName = false;
        bool hasKind = false;
        bool hasPath = false;
        bool hasDefinition = false;
        bool hasPublicPaths = false;
        const bool k_Full = m_Mode == SymbolIndexParseMode::Full;
        const bool k_SearchOrFull = m_Mode != SymbolIndexParseMode::LookupHeader;
        const bool k_Ok = ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key.empty())
                {
                    return SkipValue(3);
                }
                switch (key[0])
                {
                case 'a':
                    if (key == "associated")
                    {
                        return ReadBool(rec.m_Associated);
                    }
                    if (!k_Full)
                    {
                        return SkipValue(3);
                    }
                    if (key == "arity")
                    {
                        return ParseArity(rec.m_Arity);
                    }
                    if (key == "async")
                    {
                        return ReadBool(rec.m_Async);
                    }
                    break;
                case 'b':
                    if (k_Full && key == "builtin")
                    {
                        return ReadBool(rec.m_Builtin);
                    }
                    break;
                case 'c':
                    if (!k_Full)
                    {
                        return SkipValue(3);
                    }
                    if (key == "const")
                    {
                        return ReadBool(rec.m_Const);
                    }
                    if (key == "contract")
                    {
                        return ParseContract(rec.m_Contract);
                    }
                    break;
                case 'd':
                    if (key == "definition")
                    {
                        hasDefinition = true;
                        return ReadString(rec.m_Definition);
                    }
                    if (!k_Full)
                    {
                        return SkipValue(3);
                    }
                    if (key == "dispatch")
                    {
                        return ParseDispatch(rec.m_Dispatch);
                    }
                    if (key == "doc")
                    {
                        return ReadString(rec.m_Doc);
                    }
                    break;
                case 'f':
                    if (!k_SearchOrFull)
                    {
                        return SkipValue(3);
                    }
                    if (key == "fails")
                    {
                        return ReadOptString(rec.m_Fails);
                    }
                    if (key == "fails_known")
                    {
                        return ReadBool(rec.m_FailsKnown);
                    }
                    if (k_Full && key == "from")
                    {
                        return ReadStringVec(rec.m_From);
                    }
                    break;
                case 'g':
                    if (k_Full && key == "generics")
                    {
                        return ReadStringVec(rec.m_Generics);
                    }
                    break;
                case 'i':
                    if (key == "id")
                    {
                        hasId = true;
                        return ReadString(rec.m_Id);
                    }
                    if (k_Full && key == "imports")
                    {
                        return ReadStringVec(rec.m_Imports);
                    }
                    break;
                case 'k':
                    if (key == "kind")
                    {
                        hasKind = true;
                        return ReadString(rec.m_Kind);
                    }
                    break;
                case 'l':
                    if (!k_Full)
                    {
                        return SkipValue(3);
                    }
                    if (key == "linear_type")
                    {
                        return ReadBool(rec.m_LinearType);
                    }
                    if (key == "linear_consumer")
                    {
                        return ReadBool(rec.m_LinearConsumer);
                    }
                    break;
                case 'm':
                    if (key == "module")
                    {
                        return ReadString(rec.m_Module);
                    }
                    if (k_Full && key == "members")
                    {
                        rec.m_Members.clear();
                        return ParseArray(
                            [&]() -> bool
                            {
                                MemberSummary member;
                                if (!ParseMember(member))
                                {
                                    return false;
                                }
                                rec.m_Members.push_back(std::move(member));
                                return true;
                            });
                    }
                    break;
                case 'n':
                    if (key == "name")
                    {
                        hasName = true;
                        return ReadString(rec.m_Name);
                    }
                    break;
                case 'o':
                    if (key == "owner")
                    {
                        return ReadOptString(rec.m_Owner);
                    }
                    break;
                case 'p':
                    if (key == "path")
                    {
                        hasPath = true;
                        return ReadString(rec.m_Path);
                    }
                    if (key == "package")
                    {
                        return ReadString(rec.m_Package);
                    }
                    if (key == "public_paths")
                    {
                        hasPublicPaths = true;
                        return ReadStringVec(rec.m_PublicPaths);
                    }
                    if (k_Full && key == "parameters")
                    {
                        rec.m_Parameters.clear();
                        return ParseArray(
                            [&]() -> bool
                            {
                                ParameterFact param;
                                if (!ParseParameter(param))
                                {
                                    return false;
                                }
                                rec.m_Parameters.push_back(std::move(param));
                                return true;
                            });
                    }
                    break;
                case 'r':
                    if (!k_Full)
                    {
                        return SkipValue(3);
                    }
                    if (key == "receiver")
                    {
                        return ParseReceiver(rec.m_Receiver);
                    }
                    if (key == "return_type")
                    {
                        return ReadOptString(rec.m_ReturnType);
                    }
                    if (key == "related")
                    {
                        return ReadStringVec(rec.m_Related);
                    }
                    break;
                case 's':
                    if (k_SearchOrFull && key == "signature")
                    {
                        return ReadString(rec.m_Signature);
                    }
                    if (k_SearchOrFull && key == "summary")
                    {
                        return ReadString(rec.m_Summary);
                    }
                    if (k_Full && key == "source")
                    {
                        return ParseSourceLoc(rec.m_Source);
                    }
                    break;
                case 't':
                    if (k_Full && key == "targets")
                    {
                        return ReadStringVec(rec.m_Targets);
                    }
                    break;
                case 'u':
                    if (k_Full && key == "unsafe")
                    {
                        return ReadBool(rec.m_Unsafe);
                    }
                    break;
                default:
                    break;
                }
                return SkipValue(3);
            });
        if (!k_Ok || !hasId || !hasName || !hasKind || !hasPath)
        {
            return false;
        }
        if (!hasDefinition)
        {
            rec.m_Definition = rec.m_Path;
        }
        if (!hasPublicPaths)
        {
            rec.m_PublicPaths.push_back(rec.m_Path);
        }
        return true;
    }

    auto ParseIndexObject(SymbolIndex& idx) -> bool
    {
        bool hasSchemaVersion = false;
        bool hasRecords = false;
        const bool k_Full = m_Mode == SymbolIndexParseMode::Full;
        const bool k_Ok = ParseObject(
            [&](std::string_view key) -> bool
            {
                if (key == "schema_version")
                {
                    hasSchemaVersion = true;
                    return ReadString(idx.m_SchemaVersion) && idx.m_SchemaVersion == "1.0";
                }
                if (key == "target")
                {
                    return ReadString(idx.m_Target);
                }
                if (key == "language_mode")
                {
                    return ReadString(idx.m_LanguageMode);
                }
                if (key == "input_digest")
                {
                    return ReadString(idx.m_InputDigest);
                }
                if (key == "records")
                {
                    hasRecords = true;
                    idx.m_Records.clear();
                    if (m_OutRecordSpans != nullptr)
                    {
                        m_OutRecordSpans->clear();
                    }
                    const size_t k_Hint =
                        std::min<size_t>(k_MaxReserveRecords, m_Input.size() / k_ApproxBytesPerRecord);
                    if (k_Hint > 0)
                    {
                        idx.m_Records.reserve(k_Hint);
                        if (m_OutRecordSpans != nullptr)
                        {
                            m_OutRecordSpans->reserve(k_Hint);
                        }
                    }
                    return ParseArray(
                        [&]() -> bool
                        {
                            SkipWs();
                            const size_t k_RecStart = m_Pos;
                            SymbolRecord rec;
                            if (!ParseRecord(rec))
                            {
                                return false;
                            }
                            const size_t k_RecEnd = m_Pos;
                            idx.m_Records.push_back(std::move(rec));
                            if (m_OutRecordSpans != nullptr)
                            {
                                m_OutRecordSpans->emplace_back(k_RecStart, k_RecEnd);
                            }
                            return true;
                        });
                }
                if (k_Full && key == "coverage")
                {
                    idx.m_Coverage.clear();
                    return ParseArray(
                        [&]() -> bool
                        {
                            StdCoverageEntry entry;
                            if (!ParseCoverageEntry(entry))
                            {
                                return false;
                            }
                            idx.m_Coverage.push_back(std::move(entry));
                            return true;
                        });
                }
                return SkipValue(1);
            });
        return k_Ok && hasSchemaVersion && idx.m_SchemaVersion == "1.0" && hasRecords;
    }
};

} // namespace

auto SymbolRecordToJson(const SymbolRecord& rec) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("id", Protocol::Json::String(rec.m_Id));
    obj.Set("package", Protocol::Json::String(rec.m_Package));
    obj.Set("module", Protocol::Json::String(rec.m_Module));
    obj.Set("owner", OptStringToJson(rec.m_Owner));
    obj.Set("name", Protocol::Json::String(rec.m_Name));
    obj.Set("kind", Protocol::Json::String(rec.m_Kind));
    obj.Set("path", Protocol::Json::String(rec.m_Path));
    obj.Set("definition", Protocol::Json::String(rec.m_Definition));
    obj.Set("public_paths", StringVecToJson(rec.m_PublicPaths));
    obj.Set("imports", StringVecToJson(rec.m_Imports));
    obj.Set("signature", Protocol::Json::String(rec.m_Signature));
    obj.Set("generics", StringVecToJson(rec.m_Generics));
    obj.Set("receiver", rec.m_Receiver.has_value() ? ReceiverToJson(*rec.m_Receiver) : Protocol::Json{});
    obj.Set("arity", rec.m_Arity.has_value() ? ArityToJson(*rec.m_Arity) : Protocol::Json{});

    auto params = Protocol::Json::Array();
    for (const auto& param : rec.m_Parameters)
    {
        params.Push(ParameterToJson(param));
    }
    obj.Set("parameters", std::move(params));

    obj.Set("return_type", OptStringToJson(rec.m_ReturnType));
    obj.Set("fails", OptStringToJson(rec.m_Fails));
    obj.Set("fails_known", Protocol::Json::Boolean(rec.m_FailsKnown));
    obj.Set("from", StringVecToJson(rec.m_From));
    obj.Set("unsafe", Protocol::Json::Boolean(rec.m_Unsafe));
    obj.Set("async", Protocol::Json::Boolean(rec.m_Async));
    obj.Set("const", Protocol::Json::Boolean(rec.m_Const));
    obj.Set("linear_type", Protocol::Json::Boolean(rec.m_LinearType));
    obj.Set("linear_consumer", Protocol::Json::Boolean(rec.m_LinearConsumer));
    obj.Set("builtin", Protocol::Json::Boolean(rec.m_Builtin));
    obj.Set("associated", Protocol::Json::Boolean(rec.m_Associated));
    obj.Set("dispatch", rec.m_Dispatch.has_value() ? DispatchToJson(*rec.m_Dispatch) : Protocol::Json{});
    obj.Set("contract", rec.m_Contract.has_value() ? ContractToJson(*rec.m_Contract) : Protocol::Json{});
    obj.Set("summary", Protocol::Json::String(rec.m_Summary));
    obj.Set("doc", Protocol::Json::String(rec.m_Doc));
    obj.Set("source", rec.m_Source.has_value() ? SourceLocToJson(*rec.m_Source) : Protocol::Json{});
    obj.Set("targets", StringVecToJson(rec.m_Targets));
    obj.Set("related", StringVecToJson(rec.m_Related));

    auto members = Protocol::Json::Array();
    for (const auto& member : rec.m_Members)
    {
        members.Push(MemberSummaryToJson(member));
    }
    obj.Set("members", std::move(members));
    return obj;
}

auto SymbolRecordFromJson(const Protocol::Json& obj) -> std::optional<SymbolRecord>
{
    if (!obj.IsObject())
    {
        return std::nullopt;
    }
    SymbolRecord rec;
    if (!ReadString(obj, "id", rec.m_Id) || !ReadString(obj, "name", rec.m_Name) ||
        !ReadString(obj, "kind", rec.m_Kind) || !ReadString(obj, "path", rec.m_Path))
    {
        return std::nullopt;
    }
    ReadString(obj, "package", rec.m_Package);
    ReadString(obj, "module", rec.m_Module);
    rec.m_Owner = ReadOptString(obj, "owner");
    if (obj.Get("definition") != nullptr)
    {
        ReadString(obj, "definition", rec.m_Definition);
    }
    else
    {
        rec.m_Definition = rec.m_Path;
    }
    if (obj.Get("public_paths") != nullptr)
    {
        rec.m_PublicPaths = ReadStringVec(obj, "public_paths");
    }
    else
    {
        rec.m_PublicPaths = {rec.m_Path};
    }
    rec.m_Imports = ReadStringVec(obj, "imports");
    ReadString(obj, "signature", rec.m_Signature);
    rec.m_Generics = ReadStringVec(obj, "generics");
    rec.m_Receiver = ReceiverFromJson(obj.Get("receiver"));
    rec.m_Arity = ArityFromJson(obj.Get("arity"));

    if (const Protocol::Json* paramsPtr = obj.Get("parameters"); paramsPtr != nullptr && paramsPtr->IsArray())
    {
        rec.m_Parameters.reserve(paramsPtr->Items().size());
        for (const auto& item : paramsPtr->Items())
        {
            if (auto param = ParameterFromJson(item))
            {
                rec.m_Parameters.push_back(std::move(*param));
            }
            else
            {
                return std::nullopt;
            }
        }
    }

    rec.m_ReturnType = ReadOptString(obj, "return_type");
    rec.m_Fails = ReadOptString(obj, "fails");
    rec.m_FailsKnown = ReadBool(obj, "fails_known", true);
    rec.m_From = ReadStringVec(obj, "from");
    rec.m_Unsafe = ReadBool(obj, "unsafe");
    rec.m_Async = ReadBool(obj, "async");
    rec.m_Const = ReadBool(obj, "const");
    rec.m_LinearType = ReadBool(obj, "linear_type");
    rec.m_LinearConsumer = ReadBool(obj, "linear_consumer");
    rec.m_Builtin = ReadBool(obj, "builtin");
    rec.m_Associated = ReadBool(obj, "associated");
    rec.m_Dispatch = DispatchFromJson(obj.Get("dispatch"));
    rec.m_Contract = ContractFromJson(obj.Get("contract"));
    ReadString(obj, "summary", rec.m_Summary);
    ReadString(obj, "doc", rec.m_Doc);
    rec.m_Source = SourceLocFromJson(obj.Get("source"));
    rec.m_Targets = ReadStringVec(obj, "targets");
    rec.m_Related = ReadStringVec(obj, "related");

    if (const Protocol::Json* membersPtr = obj.Get("members"); membersPtr != nullptr && membersPtr->IsArray())
    {
        rec.m_Members.reserve(membersPtr->Items().size());
        for (const auto& item : membersPtr->Items())
        {
            if (auto member = MemberSummaryFromJson(item))
            {
                rec.m_Members.push_back(std::move(*member));
            }
            else
            {
                return std::nullopt;
            }
        }
    }
    return rec;
}

auto SymbolRecordToCompactJson(const SymbolRecord& rec) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("id", Protocol::Json::String(rec.m_Id));
    if (!rec.m_Package.empty())
    {
        obj.Set("package", Protocol::Json::String(rec.m_Package));
    }
    if (!rec.m_Module.empty())
    {
        obj.Set("module", Protocol::Json::String(rec.m_Module));
    }
    if (rec.m_Owner.has_value())
    {
        obj.Set("owner", Protocol::Json::String(*rec.m_Owner));
    }
    obj.Set("name", Protocol::Json::String(rec.m_Name));
    obj.Set("kind", Protocol::Json::String(rec.m_Kind));
    obj.Set("path", Protocol::Json::String(rec.m_Path));
    if (rec.m_Definition != rec.m_Path)
    {
        obj.Set("definition", Protocol::Json::String(rec.m_Definition));
    }
    if (!(rec.m_PublicPaths.size() == 1 && rec.m_PublicPaths[0] == rec.m_Path))
    {
        obj.Set("public_paths", StringVecToJson(rec.m_PublicPaths));
    }
    if (!rec.m_Imports.empty())
    {
        obj.Set("imports", StringVecToJson(rec.m_Imports));
    }
    if (!rec.m_Signature.empty())
    {
        obj.Set("signature", Protocol::Json::String(rec.m_Signature));
    }
    if (!rec.m_Generics.empty())
    {
        obj.Set("generics", StringVecToJson(rec.m_Generics));
    }
    if (rec.m_Receiver.has_value())
    {
        obj.Set("receiver", ReceiverToCompactJson(*rec.m_Receiver));
    }
    if (rec.m_Arity.has_value())
    {
        obj.Set("arity", ArityToCompactJson(*rec.m_Arity));
    }
    if (!rec.m_Parameters.empty())
    {
        auto params = Protocol::Json::Array();
        for (const auto& param : rec.m_Parameters)
        {
            params.Push(ParameterToCompactJson(param));
        }
        obj.Set("parameters", std::move(params));
    }
    if (rec.m_ReturnType.has_value())
    {
        obj.Set("return_type", Protocol::Json::String(*rec.m_ReturnType));
    }
    if (rec.m_Fails.has_value())
    {
        obj.Set("fails", Protocol::Json::String(*rec.m_Fails));
    }
    if (!rec.m_FailsKnown)
    {
        obj.Set("fails_known", Protocol::Json::Boolean(false));
    }
    if (!rec.m_From.empty())
    {
        obj.Set("from", StringVecToJson(rec.m_From));
    }
    if (rec.m_Unsafe)
    {
        obj.Set("unsafe", Protocol::Json::Boolean(true));
    }
    if (rec.m_Async)
    {
        obj.Set("async", Protocol::Json::Boolean(true));
    }
    if (rec.m_Const)
    {
        obj.Set("const", Protocol::Json::Boolean(true));
    }
    if (rec.m_LinearType)
    {
        obj.Set("linear_type", Protocol::Json::Boolean(true));
    }
    if (rec.m_LinearConsumer)
    {
        obj.Set("linear_consumer", Protocol::Json::Boolean(true));
    }
    if (rec.m_Builtin)
    {
        obj.Set("builtin", Protocol::Json::Boolean(true));
    }
    if (rec.m_Associated)
    {
        obj.Set("associated", Protocol::Json::Boolean(true));
    }
    if (rec.m_Dispatch.has_value())
    {
        obj.Set("dispatch", DispatchToCompactJson(*rec.m_Dispatch));
    }
    if (rec.m_Contract.has_value())
    {
        obj.Set("contract", ContractToJson(*rec.m_Contract));
    }
    if (!rec.m_Summary.empty())
    {
        obj.Set("summary", Protocol::Json::String(rec.m_Summary));
    }
    if (!rec.m_Doc.empty())
    {
        obj.Set("doc", Protocol::Json::String(rec.m_Doc));
    }
    if (rec.m_Source.has_value())
    {
        obj.Set("source", SourceLocToJson(*rec.m_Source));
    }
    if (!rec.m_Targets.empty())
    {
        obj.Set("targets", StringVecToJson(rec.m_Targets));
    }
    if (!rec.m_Related.empty())
    {
        obj.Set("related", StringVecToJson(rec.m_Related));
    }
    if (!rec.m_Members.empty())
    {
        auto members = Protocol::Json::Array();
        for (const auto& member : rec.m_Members)
        {
            members.Push(MemberSummaryToCompactJson(member));
        }
        obj.Set("members", std::move(members));
    }
    return obj;
}

auto SymbolIndexToJson(const SymbolIndex& idx) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("schema_version", Protocol::Json::String(idx.m_SchemaVersion));
    obj.Set("target", Protocol::Json::String(idx.m_Target));
    obj.Set("language_mode", Protocol::Json::String(idx.m_LanguageMode));
    obj.Set("input_digest", Protocol::Json::String(idx.m_InputDigest));

    auto records = Protocol::Json::Array();
    for (const auto& rec : idx.m_Records)
    {
        records.Push(SymbolRecordToCompactJson(rec));
    }
    obj.Set("records", std::move(records));

    auto coverage = Protocol::Json::Array();
    for (const auto& entry : idx.m_Coverage)
    {
        coverage.Push(CoverageEntryToJson(entry));
    }
    obj.Set("coverage", std::move(coverage));
    return obj;
}

auto SymbolIndexFromJson(const Protocol::Json& obj) -> std::optional<SymbolIndex>
{
    if (!obj.IsObject())
    {
        return std::nullopt;
    }
    SymbolIndex idx;
    if (!ReadString(obj, "schema_version", idx.m_SchemaVersion) || idx.m_SchemaVersion != "1.0")
    {
        return std::nullopt;
    }
    ReadString(obj, "target", idx.m_Target);
    ReadString(obj, "language_mode", idx.m_LanguageMode);
    ReadString(obj, "input_digest", idx.m_InputDigest);

    const Protocol::Json* recordsPtr = obj.Get("records");
    if (recordsPtr == nullptr || !recordsPtr->IsArray())
    {
        return std::nullopt;
    }
    idx.m_Records.reserve(recordsPtr->Items().size());
    for (const auto& item : recordsPtr->Items())
    {
        if (auto rec = SymbolRecordFromJson(item))
        {
            idx.m_Records.push_back(std::move(*rec));
        }
        else
        {
            return std::nullopt;
        }
    }

    if (const Protocol::Json* covPtr = obj.Get("coverage"); covPtr != nullptr && covPtr->IsArray())
    {
        idx.m_Coverage.reserve(covPtr->Items().size());
        for (const auto& item : covPtr->Items())
        {
            if (auto entry = CoverageEntryFromJson(item))
            {
                idx.m_Coverage.push_back(std::move(*entry));
            }
            else
            {
                return std::nullopt;
            }
        }
    }
    return idx;
}

auto SymbolRecordFromJsonSlice(std::string_view slice) -> std::optional<SymbolRecord>
{
    SymbolIndexJsonReader reader(slice, SymbolIndexParseMode::Full, nullptr);
    return reader.ParseSingleRecord();
}

auto SymbolIndexFromJsonText(std::string_view text, SymbolIndexParseMode mode,
                             std::vector<std::pair<size_t, size_t>>* outRecordSpans) -> std::optional<SymbolIndex>
{
    SymbolIndexJsonReader reader(text, mode, outRecordSpans);
    return reader.ParseRoot();
}

auto StdCoverageToJson(const SymbolIndex& idx) -> Protocol::Json
{
    auto obj = Protocol::Json::Object();
    obj.Set("schema_version", Protocol::Json::String(idx.m_SchemaVersion));
    obj.Set("target", Protocol::Json::String(idx.m_Target));
    obj.Set("language_mode", Protocol::Json::String(idx.m_LanguageMode));
    obj.Set("input_digest", Protocol::Json::String(idx.m_InputDigest));

    size_t indexedCount = 0;
    size_t unavailableCount = 0;
    size_t unsupportedCount = 0;
    size_t totalSymbols = 0;

    auto modules = Protocol::Json::Array();
    for (const auto& entry : idx.m_Coverage)
    {
        modules.Push(CoverageEntryToJson(entry));
        totalSymbols += entry.m_SymbolCount;
        if (entry.m_Status == "indexed")
        {
            ++indexedCount;
        }
        else if (entry.m_Status == "conditionally_unavailable")
        {
            ++unavailableCount;
        }
        else
        {
            ++unsupportedCount;
        }
    }
    obj.Set("total", Protocol::Json::Number(static_cast<int64_t>(idx.m_Coverage.size())));
    obj.Set("indexed", Protocol::Json::Number(static_cast<int64_t>(indexedCount)));
    obj.Set("conditionally_unavailable", Protocol::Json::Number(static_cast<int64_t>(unavailableCount)));
    obj.Set("unsupported", Protocol::Json::Number(static_cast<int64_t>(unsupportedCount)));
    obj.Set("symbols", Protocol::Json::Number(static_cast<int64_t>(totalSymbols)));
    obj.Set("modules", std::move(modules));
    return obj;
}

} // namespace Agni::Query
