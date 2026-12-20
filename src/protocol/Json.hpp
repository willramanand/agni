#pragma once

// Small bounded JSON value, parser and serializer for editor and tool messages.
// Every limit is enforced while parsing untrusted client input.
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Protocol
{

struct JsonLimits
{
    size_t m_MaxDepth = 64;
    size_t m_MaxString = size_t{8} * 1024 * 1024;
    size_t m_MaxArray = 100000;
    size_t m_MaxMembers = 4096;
    size_t m_MaxNodes = 1000000;
};

class Json
{
public:
    enum class Kind
    {
        Null,
        Boolean,
        Number,
        String,
        Array,
        Object,
    };

    Json() noexcept = default;
    [[nodiscard]]
    static auto Boolean(bool value) noexcept -> Json;
    [[nodiscard]]
    static auto Number(int64_t value) noexcept -> Json;
    [[nodiscard]]
    static auto String(std::string value) noexcept -> Json;
    [[nodiscard]]
    static auto Array() noexcept -> Json;
    [[nodiscard]]
    static auto Object() noexcept -> Json;

    [[nodiscard]]
    auto GetKind() const noexcept -> Kind
    {
        return m_Kind;
    }
    [[nodiscard]]
    auto IsNull() const noexcept -> bool
    {
        return m_Kind == Kind::Null;
    }
    [[nodiscard]]
    auto IsString() const noexcept -> bool
    {
        return m_Kind == Kind::String;
    }
    [[nodiscard]]
    auto IsObject() const noexcept -> bool
    {
        return m_Kind == Kind::Object;
    }
    [[nodiscard]]
    auto IsArray() const noexcept -> bool
    {
        return m_Kind == Kind::Array;
    }
    [[nodiscard]]
    auto IsNumber() const noexcept -> bool
    {
        return m_Kind == Kind::Number;
    }
    [[nodiscard]]
    auto IsBoolean() const noexcept -> bool
    {
        return m_Kind == Kind::Boolean;
    }
    [[nodiscard]]
    auto AsBoolean() const noexcept -> bool
    {
        return m_Kind == Kind::Boolean && m_Boolean;
    }
    // String payload, or the exact lexeme of a number.
    [[nodiscard]]
    auto Text() const noexcept -> const std::string&
    {
        return m_Text;
    }
    [[nodiscard]]
    auto Integer() const noexcept -> std::optional<int64_t>;
    [[nodiscard]]
    auto Items() const noexcept -> const std::vector<Json>&
    {
        return m_Items;
    }
    [[nodiscard]]
    auto Members() const noexcept -> const std::vector<std::pair<std::string, Json>>&
    {
        return m_Members;
    }
    [[nodiscard]]
    auto Get(std::string_view key) const noexcept -> const Json*;
    [[nodiscard]]
    auto StringAt(std::string_view key) const noexcept -> const std::string*;
    [[nodiscard]]
    auto IntegerAt(std::string_view key) const noexcept -> std::optional<int64_t>;

    auto Set(std::string key, Json value) noexcept -> Json&;
    auto Push(Json value) noexcept -> Json&;
    [[nodiscard]]
    auto Dump() const noexcept -> std::string;
    void Dump(std::string& out) const noexcept;

private:
    friend class JsonParser;
    Kind m_Kind = Kind::Null;
    bool m_Boolean = false;
    std::string m_Text;
    std::vector<Json> m_Items;
    std::vector<std::pair<std::string, Json>> m_Members;
};

struct JsonParseOutcome
{
    std::optional<Json> m_Value;
    std::string m_Error;
};

[[nodiscard]]
auto TryParseJson(std::string_view input, const JsonLimits& limits = {}) noexcept -> JsonParseOutcome;

} // namespace Agni::Protocol
