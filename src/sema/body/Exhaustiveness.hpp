#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "model/WideConstant.hpp"

namespace Agni
{

struct Program;
struct Type;
struct Field;
struct Structure;
struct Enumeration;
struct MatchPattern;
// L2 match exhaustiveness (E0310): pattern-matrix usefulness (Maranget,
// "Warnings for pattern matching", 2007). A row is one unguarded arm's pattern,
// split into columns; each column has a type. Column constructors: bool `false`
// / `true`; the disjoint segments of an integer / char domain cut at every
// bound the column's patterns name; the single constructor of a tuple / struct;
// an enum's active variants. Any other type is opaque (only `_` / bindings
// match it). `missing` specializes the first column per constructor and
// recurses; when the column's patterns name only some constructors it recurses
// on the default matrix (rows whose first pattern is `_`). Patterns reaching
// here passed check_match_subpattern.
namespace Exhaustive
{
struct Pat
{
    enum class Kind
    {
        Wild,
        Ctor,
        Range
    };
    Kind m_Kind = Kind::Wild;
    size_t m_Ctor = 0;                           // Ctor: bool 0/1, variant index, product 0
    std::vector<std::pair<Wide, Wide>> m_Ranges; // Range: inclusive, one per `|` alternative
    std::vector<Pat> m_Subs;                     // Ctor: one per constructor field
};
using Row = std::vector<Pat>;

class Space
{
public:
    explicit Space(const Program& program) : m_Program(program)
    {
    }
    [[nodiscard]]
    auto Lower(const MatchPattern& pattern, const Type& type) const -> Pat;
    // One rendered pattern per column, or nullopt for complete coverage.
    [[nodiscard]]
    auto Missing(const std::vector<Row>& rows, std::span<const Type> columns) const
        -> std::optional<std::vector<std::string>>;

private:
    struct Ctor
    {
        size_t m_Index = 0;
        Wide m_Value = 0; // integer / char segment: its first value
    };

    const Program& m_Program;
    [[nodiscard]]
    auto LookupStructure(const Type& type) const -> const Structure*;
    [[nodiscard]]
    auto LookupEnumeration(const Type& type) const -> const Enumeration*;
    static auto Covers(const Pat& pattern, const Ctor& ctor) -> bool;
    auto Constructors(const Type& type, const std::vector<Row>& rows, std::vector<Ctor>& present,
                      std::vector<Ctor>& absent) const -> bool;
    [[nodiscard]]
    auto Fields(const Type& type, const Ctor& ctor) const -> std::vector<Type>;
    static auto CharacterText(Wide value) -> std::string;
    static auto FieldList(const std::vector<Field>& list, const std::vector<std::string>& parts, bool rest)
        -> std::string;
    [[nodiscard]]
    auto Render(const Type& type, const Ctor& ctor, const std::vector<std::string>& parts) const -> std::string;
};
} // namespace Exhaustive

} // namespace Agni
