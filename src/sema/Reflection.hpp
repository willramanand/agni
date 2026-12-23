#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "model/Ast.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Type;
struct Program;
struct GenericParam;
struct Function;
struct Structure;
struct Field;
// H9.2b (D-C69), L-7 slice 2 (checker.cpp): true when `t` can be a `std::dylib`
// symbol table (a `reflect c struct` of pub pointer-word fields), else false
// with the E0872 reason in `why`.
auto SymbolTableShape(const Program& program, const Type& t, std::string& why) -> bool;
// UA.2 / UA.5 (checker.cpp -> instances.cpp): shared meta reflection queries
// and constant cloning.
auto IsMetaRecord(const Program& program, const Type& type) -> bool;
auto IsMetaEnum(const Program& program, const Type& type) -> bool;
auto ConstForBoundMiss(Program& program, const GenericParam& param, const Type& fieldType) -> std::string;
auto MetaFieldOffset(const Program& program, const Type& type, size_t fieldIndex) -> uint64_t;
auto MetaVariantFieldOffset(const Program& program, const Type& type, size_t variantIndex, size_t fieldIndex)
    -> uint64_t;
struct MetaMethodEntry
{
    const Function* m_Fn = nullptr;
    size_t m_UnitIndex = 0;
    std::string m_ShortName;
};
auto MetaCollectMethods(const Program& program, const Structure& structure, const std::string& siteModule)
    -> std::vector<MetaMethodEntry>;
auto MetaFieldVisible(const Structure& structure, const Field& field, const std::string& siteModule) -> bool;
auto MetaHasHidden(const Program& program, const Type& type, const std::string& siteModule) -> bool;
// UA2: the `link_name` of a block `static_assert` the checker deferred to its
// instances (an Expr::Kind::Boolean keeping args = {condition, message}); the
// instantiator folds it per instance.
inline constexpr std::string_view k_DeferredStaticAssertMark = "agni.deferred_static_assert";
auto CloneConstantExpr(const Expr& e, Span span) -> E;

} // namespace Agni
