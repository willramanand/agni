#pragma once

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

struct SourceLocFact
{
    std::string m_Path;
    uint32_t m_Line = 0;
};

struct ReceiverFact
{
    std::string m_Origin; // "implicit" | "explicit"
    std::string m_Type;   // "&Self", "&mut Self", "Self", etc.
    std::string m_Mode;   // "shared_borrow" | "exclusive_borrow" | "by_value" | "field_view"
    bool m_Pinned = false;
    std::vector<std::string> m_FieldView;
};

struct DefaultValueFact
{
    std::string m_Spelling;  // original source text
    std::string m_Type;      // declared parameter type
    std::string m_ValueKind; // "int" | "uint" | "float" | "bool" | "string" | "char" | "null" | "expr" | "unavailable"
    std::string m_ValueText; // lossless string value (handles integers beyond 2^53)
    std::string m_Target;    // active target name
};

struct ParameterFact
{
    size_t m_Position = 0; // 0-based explicit parameter index (EXCLUDES self receiver)
    std::string m_Name;
    std::string m_Type;
    std::string m_Mode;     // "shared_borrow" | "exclusive_borrow" | "by_value" | "raw_pointer"
    std::string m_Transfer; // "copy" | "move" | "depends_on_type" | "borrow"
    bool m_Pinned = false;
    bool m_Params = false;
    std::optional<DefaultValueFact> m_Default;
};

struct ArityFact
{
    std::optional<size_t> m_RequiredDirect;
    size_t m_Full = 0; // equals parameters.size() (excludes self)
    std::optional<std::string> m_UnavailableReason;
    bool m_ParamsVariadic = false;
    std::optional<size_t> m_ParamsPosition;
    std::string m_ParamsElementType;
    bool m_CVariadic = false;
};

struct DispatchFact
{
    std::string m_Origin; // "inherent" | "interface_impl" | "interface_default" | "delegated" | "builtin"
    std::optional<std::string> m_Interface;
    std::optional<std::string> m_DelegatedVia; // null when delegated field is private
};

struct ContractFact
{
    std::string m_Provenance; // "body" | "signature" | "unavailable"
    std::string m_Alloc;      // "no" | "may" | "yes"
    std::string m_Panics;     // "no" | "may" | "yes"
    std::string m_Blocks;     // "no" | "may" | "yes"
    std::string m_Thread;     // "any" | "transfer" | "local"
};

struct MemberSummary
{
    std::string m_Name;
    std::string m_Kind;
    std::string m_Path;
    std::string m_Signature;
    bool m_Associated = false;
};

struct SymbolRecord
{
    std::string m_Id; // stable deterministic identity (package|def_module|kind|owner|name|disambig)
    std::string m_Package;
    std::string m_Module;               // preferred public module path (e.g. "std::collection")
    std::optional<std::string> m_Owner; // e.g. "ArrayList"
    std::string m_Name;                 // e.g. "try_push", "ArrayList", "read_to_string"
    std::string m_Kind;                 // "module"|"struct"|"enum"|"interface"|"fn"|"method"|"associated_fn"|
                        // "field"|"variant"|"const"|"type"|"global"|"requirement"|"destructor"|"builtin"
    std::string m_Path;       // preferred public path
    std::string m_Definition; // canonical defining path
    std::vector<std::string> m_PublicPaths;
    std::vector<std::string> m_Imports;
    std::string m_Signature;
    std::vector<std::string> m_Generics;
    std::optional<ReceiverFact> m_Receiver;
    std::optional<ArityFact> m_Arity;
    std::vector<ParameterFact> m_Parameters;
    std::optional<std::string> m_ReturnType;
    std::optional<std::string> m_Fails;
    bool m_FailsKnown = true;
    std::vector<std::string> m_From;
    bool m_Unsafe = false;
    bool m_Async = false;
    bool m_Const = false;
    bool m_LinearType = false;
    bool m_LinearConsumer = false;
    bool m_Builtin = false;
    bool m_Associated = false;
    std::optional<DispatchFact> m_Dispatch;
    std::optional<ContractFact> m_Contract;
    std::string m_Summary;
    std::string m_Doc;
    std::optional<SourceLocFact> m_Source;
    std::vector<std::string> m_Targets;
    std::vector<std::string> m_Related;
    std::vector<MemberSummary> m_Members;
};

struct StdCoverageEntry
{
    std::string m_Module;
    std::string m_File;
    std::string m_Status; // "indexed" | "conditionally_unavailable" | "unsupported"
    std::string m_Reason;
    size_t m_SymbolCount = 0;
};

struct SymbolIndex
{
    std::string m_SchemaVersion = "1.0";
    std::string m_Target;
    std::string m_LanguageMode;
    std::string m_InputDigest;
    std::vector<SymbolRecord> m_Records;
    std::vector<StdCoverageEntry> m_Coverage;
};

enum class SymbolIndexParseMode
{
    Full,
    SearchFields,
    LookupHeader,
};

[[nodiscard]]
auto SymbolRecordToJson(const SymbolRecord& rec) -> Protocol::Json;
[[nodiscard]]
auto SymbolRecordFromJson(const Protocol::Json& obj) -> std::optional<SymbolRecord>;
[[nodiscard]]
auto SymbolRecordFromJsonSlice(std::string_view slice) -> std::optional<SymbolRecord>;
[[nodiscard]]
auto SymbolIndexToJson(const SymbolIndex& idx) -> Protocol::Json;
[[nodiscard]]
auto SymbolIndexFromJson(const Protocol::Json& obj) -> std::optional<SymbolIndex>;
[[nodiscard]]
auto SymbolIndexFromJsonText(std::string_view text, SymbolIndexParseMode mode = SymbolIndexParseMode::Full,
                             std::vector<std::pair<size_t, size_t>>* outRecordSpans = nullptr)
    -> std::optional<SymbolIndex>;
[[nodiscard]]
auto StdCoverageToJson(const SymbolIndex& idx) -> Protocol::Json;

} // namespace Agni::Query
