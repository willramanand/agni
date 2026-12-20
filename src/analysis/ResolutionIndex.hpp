#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct SymbolReference
{
    enum class Kind
    {
        Local,
        Function,
        Method,
        Structure,
        Field,
        Enumeration,
        Variant,
        Constant,
        Module,
        Alias
    } m_Kind = Kind::Local;
    std::string m_File;          // source path containing the identifier
    Span m_Span;                 // identifier bytes at the use or declaration
    std::string m_Target;        // defining source path
    Span m_Declaration;          // defining identifier bytes
    std::string m_Detail;        // rendered declaration for hover
    std::string m_DerefNote;     // implicit Deref/DerefMut chain for hover
    bool m_PublicSymbol = false; // declared `pub` (semantic tokens' `public` modifier)
};
// Completion probe (D207): the editor re-analyzes its text with
// `probe_identifier` at the cursor; the first lookup of that name that fails in
// the root unit records what the checker knew there. Recording never changes
// checking.
inline constexpr std::string_view k_ProbeIdentifier = "__crux_probe";
struct CompletionProbe
{
    enum class Kind
    {
        None,
        Scope,            // a plain name: locals, then the root unit's items, imports,
                          // keywords
        Member,           // `value.probe` or `value.probe()`: fields + receiver methods of
                          // `type`
        TypeMember,       // `Struct.probe`: methods of the structure `type`
        Module,           // `m::probe`: items of `module` (pub only when foreign)
        Variant,          // `Enum.probe`, `.probe` with an expected enum, match arms:
                          // `type`
        InitializerField, // `S { probe: ... }`: fields of the structure `type` not
                          // yet `given`
        Type,             // a type position; `module` set when module-qualified (`m::probe`)
    } m_Kind = Kind::None;
    std::string m_Type;   // structures / enumerations key ("module.Name") or the shown type
    std::string m_Module; // Module / Type: the module whose items complete
    bool m_Array = false; // Member on an array or slice: the builtin len() / slice()
    struct Local
    {
        std::string m_Name, m_Detail; // detail: `let x: T` / `var x: T`
    };
    std::vector<Local> m_Locals;      // Scope: innermost first, shadowed names dropped
    std::vector<std::string> m_Given; // InitializerField: fields already written
};
struct ResolutionIndex
{
    std::vector<SymbolReference> m_References;
    bool m_Probing = false; // set by the editor before checking a probe text
    CompletionProbe m_Probe;
    // Body-scoped probe recheck (history.md#editor-r3d R3d.1, D259 / D270): set
    // -> the root unit checks only the function body containing this byte offset;
    // its other bodies are skipped (a probe reads none of their results).
    // `probe_bodies_skipped` counts them.
    std::optional<size_t> m_ProbeFocus;
    size_t m_ProbeBodiesSkipped = 0;
};

} // namespace Agni
