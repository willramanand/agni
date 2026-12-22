#include "query/SymbolModel.hpp"

#include <cstddef>
#include <cstdint>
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
    ReadString(obj, "definition", rec.m_Definition);
    rec.m_PublicPaths = ReadStringVec(obj, "public_paths");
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
        records.Push(SymbolRecordToJson(rec));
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
