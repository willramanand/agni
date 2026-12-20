#ifndef AGNI_SRC_SEMA_REFLECTION_H_
#define AGNI_SRC_SEMA_REFLECTION_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "model/Ast.hpp"
#include "source/Span.hpp"

namespace Agni {

struct Type;
struct Program;
struct GenericParam;
struct Function;
struct Structure;
struct Field;
// H9.2b (D-C69), L-7 slice 2 (checker.cpp): true when `t` can be a `std::dylib`
// symbol table (a `reflect c struct` of pub pointer-word fields), else false
// with the E0872 reason in `why`.
bool symbol_table_shape(const Program& program, const Type& t,
                        std::string& why);
// UA.2 / UA.5 (checker.cpp -> instances.cpp): shared meta reflection queries
// and constant cloning.
bool is_meta_record(const Program& program, const Type& type);
bool is_meta_enum(const Program& program, const Type& type);
std::string const_for_bound_miss(Program& program, const GenericParam& param,
                                 const Type& field_type);
uint64_t meta_field_offset(const Program& program, const Type& type,
                           size_t field_index);
struct MetaMethodEntry {
  const Function* fn = nullptr;
  size_t unit_index = 0;
  std::string short_name;
};
std::vector<MetaMethodEntry> meta_collect_methods(
    const Program& program, const Structure& structure,
    const std::string& site_module);
bool meta_field_visible(const Structure& structure, const Field& field,
                        const std::string& site_module);
bool meta_has_hidden(const Program& program, const Type& type,
                     const std::string& site_module);
// UA2: the `link_name` of a block `static_assert` the checker deferred to its
// instances (an Expr::Kind::Boolean keeping args = {condition, message}); the
// instantiator folds it per instance.
inline constexpr std::string_view deferred_static_assert_mark =
    "crux.deferred_static_assert";
E clone_constant_expr(const Expr& e, Span span);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_REFLECTION_H_
