#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceOrigin.hpp"

namespace Agni
{

struct Unit
{
    Source* m_Source = nullptr;
    std::unique_ptr<Source> m_Storage;
    Module m_Module;
    std::map<std::string, size_t> m_Imports;
    std::map<std::string, size_t> m_ImportPaths;
    // D1105 (W0922): imported modules a method resolved through without the
    // source naming them (an impl / conformance statement found via a module
    // import, D569). Written by the unit's own checker only; the unused-import
    // lint reads it after the check.
    std::vector<const Module*> m_ImplicitImportUses;
    // FR-933: modules whose constants were resolved/inlined (composite structs,
    // static views, defaults, re-exported facade constants) into this unit.
    // Surface::CollectDependencies folds these with Decl|Inline so editing a
    // pub const in a path dependency always invalidates consumers.
    std::vector<const Module*> m_ConsumedConstModules;
    struct ImportedSymbol
    {
        enum class Kind
        {
            Structure,
            Enumeration,
            Function,
            Constant,
            Alias,
            Interface,
            Static
        };
        Kind m_Kind{};
        size_t m_Unit = 0; // the defining unit, also through `pub import` re-exports
                           // (R5.3d)
        std::string m_Name;
        Span m_DeclarationSpan, m_ImportSpan;
        bool m_Reexported = false; // bound by `pub import`: importers of this unit may name it
    };
    std::map<std::string, ImportedSymbol> m_ImportedSymbols;
    std::map<std::string, ImportedSymbol> m_SymbolPaths;
    // Public aliases bind to the role whose declaration lives in the hidden leaf.
    std::map<std::string, LangItem> m_BuiltinTypes;
    std::string m_PackageId;
    // Loaded from the shipped stdlib/ (D554): only these units reach std-internal
    // primitives such as the unchecked StringView retype (D556).
    bool m_ShippedStd = false;
    // Phase 8A: true when this `shipped_std` unit was hydrated from a verified
    // binary `std.agnimod` snapshot (already target-selected, checked, and
    // borrow-checked).
    bool m_SnapshotHydrated = false;
    std::vector<Span> m_InactiveSpans;
    // The path runtime panics print: relative to the unit's module root, `/`
    // separators (load_program fills it; empty -> lowering uses source->path).
    std::string m_RuntimePath;
    SourceOrigin m_Origin;
    // L4 (D642): the files this unit's `@build::embed` literals read (canonical
    // path, bytes), in source order. Their bytes join the unit's CGU key and the
    // no-op input manifest.
    struct EmbeddedFile
    {
        std::string m_Path, m_Bytes;
    };
    std::vector<EmbeddedFile> m_Embedded;
    // Snapshot accounting, written only by the serial checker and worker commit.
    // Package snapshots include just the units they own, never their
    // dependencies.
    mutable size_t m_PackageResultPositions = 0;
};
// D1106: `pub(pkg)` scope. The shipped std is one package of its own, apart
// from the package being built (single-file builds give both an empty id).
inline auto SamePackage(const Unit& a, const Unit& b) -> bool
{
    return a.m_ShippedStd == b.m_ShippedStd && (a.m_ShippedStd || a.m_PackageId == b.m_PackageId);
}

} // namespace Agni
