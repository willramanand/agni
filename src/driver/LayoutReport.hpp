#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace Agni
{

struct Program;
struct TargetDescription;

// H3.1b3 (D703, layout oracle D-C54): `--emit-layout` JSON of the layout
// engine's result for every laid-out non-generic struct / c struct / c union of
// the non-std modules, sorted by name: {"records":[{name, kind, size, align,
// fields:[{name, offset, size, align}]}]}.
auto LayoutReport(const Program& program) -> std::string;

struct LayoutReportOptions
{
    std::string m_TypeFilter; // Empty = all non-std laid-out structs/enums/instances.
    std::string m_TargetName; // Empty = program.m_Target->m_Name.
    std::uint64_t m_CacheLineBytes = 64;
};

// Detailed layout report (JSON schema 1.0) matching compiler/LLVM DataLayout
// for structs, instantiated generic structs/enums, nested records, unions,
// distinct wrappers, repr/tagged enums, and null-niche optionals.
auto DetailedLayoutReportJson(const Program& program, const LayoutReportOptions& options = {}) -> std::string;

// Human-readable table of the same exact layout report.
auto DetailedLayoutReportText(const Program& program, const LayoutReportOptions& options = {}) -> std::string;

// Standalone layout JSON for a primitive, pointer, optional, slice, array,
// result, or tuple type expression without a source file.
auto StandaloneTypeLayoutJson(std::string_view typeExpr, const TargetDescription& target,
                              std::string_view targetProfile = {}, std::uint64_t cacheLineBytes = 64) -> std::string;

// Standalone layout text for a primitive, pointer, optional, slice, array,
// result, or tuple type expression without a source file.
auto StandaloneTypeLayoutText(std::string_view typeExpr, const TargetDescription& target,
                              std::string_view targetProfile = {}, std::uint64_t cacheLineBytes = 64) -> std::string;

} // namespace Agni
