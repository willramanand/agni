#pragma once

#include <expected>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "model/Type.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Interface;
struct Module;
struct Program;
struct Source;
struct Unit;
// An interface reference (`I`, `m::I`, `I<A>`) of an impl or a conformance
// item: the interface, its module and unit, and its resolved type arguments
// (D571). NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on
// MSVC
struct ResolvedInterface
{
    Interface* m_Interface = nullptr;
    Module* m_Home = nullptr;
    Unit* m_Owner = nullptr;
    std::string m_Instance;
    std::map<std::string, Type> m_Arguments;
    std::vector<Type> m_InstanceArguments;
    bool m_LocalArgument = false;
    SemaBailKind m_Bail = SemaBailKind::None;
};

// Resolve Self only when a missing argument actually defaults to it.
[[nodiscard]]
auto ResolveInterface(Program& program, Unit& unit, const Type& written, Span span,
                      const std::function<std::expected<Type, SemaBailKind>()>& selfType) -> ResolvedInterface;
void CheckConformanceSafety(Source& source, bool unsafeMarker, const Interface& interface, Span span);
[[nodiscard]]
auto ClaimConformance(Program& program, Source& source, const Interface* interface, const std::string& key,
                      const std::vector<Type>& arguments, const Module& module, Span span, const std::string& path,
                      const Type& target) -> SemaBailKind;

} // namespace Agni
