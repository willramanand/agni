#ifndef AGNI_SRC_SEMA_BODY_EXHAUSTIVENESS_H_
#define AGNI_SRC_SEMA_BODY_EXHAUSTIVENESS_H_

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "model/WideConstant.hpp"

namespace Agni {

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
namespace exhaustive {
struct Pat {
  enum class Kind { kWild, kCtor, kRange };
  Kind kind = Kind::kWild;
  size_t ctor = 0;  // Ctor: bool 0/1, variant index, product 0
  std::vector<std::pair<Wide, Wide>>
      ranges;             // Range: inclusive, one per `|` alternative
  std::vector<Pat> subs;  // Ctor: one per constructor field
};
using Row = std::vector<Pat>;

class Space {
 public:
  explicit Space(const Program& program) : program_(program) {}
  Pat Lower(const MatchPattern& pattern, const Type& type) const;
  // One rendered pattern per column, or nullopt for complete coverage.
  std::optional<std::vector<std::string>> Missing(
      const std::vector<Row>& rows, std::span<const Type> columns) const;

 private:
  struct Ctor {
    size_t index = 0;
    Wide value = 0;  // integer / char segment: its first value
  };

  const Program& program_;
  const Structure* LookupStructure(const Type& type) const;
  const Enumeration* LookupEnumeration(const Type& type) const;
  static bool Covers(const Pat& pattern, const Ctor& ctor);
  bool Constructors(const Type& type, const std::vector<Row>& rows,
                    std::vector<Ctor>& present,
                    std::vector<Ctor>& absent) const;
  std::vector<Type> Fields(const Type& type, const Ctor& ctor) const;
  static std::string CharacterText(Wide value);
  static std::string FieldList(const std::vector<Field>& list,
                               const std::vector<std::string>& parts,
                               bool rest);
  std::string Render(const Type& type, const Ctor& ctor,
                     const std::vector<std::string>& parts) const;
};
}  // namespace exhaustive

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_EXHAUSTIVENESS_H_
