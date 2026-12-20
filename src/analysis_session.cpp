// Editor root recheck rules (history.md#editor-tooling-r3 R3c.2, D241-D244).
#include "analysis_session.hpp"

#include "source/FilesystemProbe.hpp"
#include "syntax/Selection.hpp"

#include <set>

namespace Agni {
namespace fs = std::filesystem;
namespace {
fs::path probe_path(const std::string& bytes) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(bytes.data()), bytes.size()));
}
// The overlay the loader would read for the unit at `path`: the open document at the resolved
// path, else one at a path the loader resolved to it (modules/open_unit.cc).
const std::string* loader_overlay(const Program& program, const std::string& path,
                                  const SourceProvider& sources) {
    if (const auto* text = sources.Text(fs::path(path))) {
        return text;
    }
    const auto unit_bytes = ProbePathBytes(fs::path(path));
    for (const auto& probe : program.inputs_log) {
        if (probe.m_Kind == InputProbe::Kind::Canonical && probe.m_Result == unit_bytes &&
            probe.m_Path != probe.m_Result) {
            if (const auto* text = sources.Text(probe_path(probe.m_Path))) {
                return text;
            }
        }
    }
    return nullptr;
}
// `probe` answered now as the loader asks it (modules/paths.cc): open documents count as existing
// regular files that resolve lexically while unsaved. A query that fails differs ("#", "!").
std::string loader_answer(const InputProbe& probe, const SourceProvider& sources) {
    const auto path = probe_path(probe.m_Path);
    const auto flag = [](bool value) { return std::string(value ? "1" : "0"); };
    std::error_code error;
    switch (probe.m_Kind) {
    case InputProbe::Kind::Exists: {
        if (sources.Text(path)) {
            return "1";
        }
        return EvaluateProbe(probe);
    }
    case InputProbe::Kind::Regular: {
        if (sources.Text(path)) {
            return "1";
        }
        const bool value = fs::is_regular_file(path, error);
        return error ? "!" : flag(value);
    }
    case InputProbe::Kind::Canonical: {
        const bool exists = fs::exists(path, error);
        if (error) {
            return "!";
        }
        const auto value = sources.Text(path) && !exists ? fs::weakly_canonical(path, error)
                                                         : fs::canonical(path, error);
        return error ? "!" : ProbePathBytes(value);
    }
    case InputProbe::Kind::Equivalent: {
        const auto other = probe_path(probe.m_Other);
        const bool exists_a = fs::exists(path, error);
        if (error) {
            return "#";
        }
        const bool exists_b = fs::exists(other, error);
        if (error) {
            return "#";
        }
        if (exists_a && exists_b) {
            const bool eq = fs::equivalent(path, other, error);
            return error ? "#" : flag(eq);
        }
        const auto canon_a = fs::weakly_canonical(path, error);
        if (error) {
            return "#";
        }
        const auto canon_b = fs::weakly_canonical(other, error);
        return error ? "#" : flag(canon_a == canon_b);
    }
    case InputProbe::Kind::WeaklyCanonical:
    case InputProbe::Kind::Directory:
    case InputProbe::Kind::DirListing:
        return EvaluateProbe(probe);
    }
    return "#";
}
std::optional<std::pair<uintmax_t, fs::file_time_type>> stamp(const std::string& path) {
    std::error_code error;
    const auto size = fs::file_size(fs::path(path), error);
    if (error) {
        return std::nullopt;
    }
    const auto time = fs::last_write_time(fs::path(path), error);
    if (error) {
        return std::nullopt;
    }
    return std::pair{size, time};
}
size_t saturating(size_t a, size_t b) {
    return a > SIZE_MAX - b ? SIZE_MAX : a + b;
}
} // namespace

std::vector<UnitOrigin> unit_origins(const Program& program, const SourceProvider& sources) {
    std::vector<UnitOrigin> origins;
    for (size_t i = 1; i < program.units.size(); ++i) {
        const auto& unit = *program.units[i];
        UnitOrigin origin;
        origin.path = unit.source->m_Path;
        // The loader's stamp around its read (equal before and after, size = the text's);
        // without one the stamp proves nothing (unstamped: the next edit runs full).
        if (!loader_overlay(program, origin.path, sources) && unit.origin.m_DiskStamp) {
            origin.stamped = true;
            origin.size = unit.origin.m_DiskStamp->m_Size;
            origin.time = unit.origin.m_DiskStamp->m_Time;
        }
        origins.push_back(std::move(origin));
    }
    return origins;
}

std::string base_blocker(const Program& program, const std::vector<UnitOrigin>& origins,
                         const SourceProvider& sources, bool trust_disk) {
    if (program.units.empty() || !program.structures || !program.enumerations) {
        return "unchecked";
    }
    if (origins.size() + 1 != program.units.size()) {
        return "origins";
    }
    for (size_t i = 1; i < program.units.size(); ++i) {
        if (!program.units[i]->source->m_Diagnostics.empty()) {
            return "import diagnostics";
        }
    }
    // D272: with the disk and the open-document set unchanged, every probe answers as before.
    for (size_t i = 0; !trust_disk && i < program.inputs_log.size(); ++i) {
        const auto& probe = program.inputs_log[i];
        if (loader_answer(probe, sources) != probe.m_Result) {
            return "inputs";
        }
    }
    for (size_t i = 1; i < program.units.size(); ++i) {
        const auto& source = *program.units[i]->source;
        const auto& origin = origins[i - 1];
        if (origin.path != source.m_Path) {
            return "origins";
        }
        if (const auto* open = loader_overlay(program, source.m_Path, sources)) {
            if (*open != source.m_Text) {
                return "import changed";
            }
            continue;
        }
        if (trust_disk && origin.stamped) {
            continue; // D272: read from disk, which did not change
        }
        const auto now = origin.stamped ? stamp(source.m_Path) : std::nullopt;
        if (!now || now->first != origin.size || now->second != origin.time) {
            return "import changed";
        }
    }
    return {};
}

std::string root_blocker(const Program& program, const Module& module, const SourcePlan* plan,
                         size_t root_bytes) {
    const auto& old = program.units[0]->module;
    if ((plan ? plan->m_EntryPackage + '.' + module.name : module.name) != old.name) {
        return "module name";
    }
    if (module.imports.size() != old.imports.size()) {
        return "imports";
    }
    std::set<std::string> aliases;
    for (size_t i = 0; i < module.imports.size(); ++i) {
        // Changing an import into a re-export must run the loader's visibility checks.
        if (module.imports[i].path != old.imports[i].path ||
            module.imports[i].alias != old.imports[i].alias ||
            module.imports[i].public_symbol != old.imports[i].public_symbol) {
            return "imports";
        }
        aliases.insert(module.imports[i].alias);
    }
    // The loader reports a declaration an import alias takes (E0101, modules/import_walk.cc).
    const auto clashes = [&](const auto& declarations) {
        return std::any_of(declarations.begin(), declarations.end(), [&](const auto& declaration) {
            return aliases.contains(declaration.name);
        });
    };
    if (clashes(module.functions) || clashes(module.enumerations) || clashes(module.structures) ||
        clashes(module.constants) || clashes(module.aliases)) {
        return "import name";
    }
    // D243: what the recheck starts from must leave a full check's room. The type names the
    // last full check spent (every recheck starts from them, over a reset table) stay below
    // half the new budget; the other units' result positions fit the new budget.
    size_t bytes = root_bytes;
    for (size_t i = 1; i < program.units.size(); ++i) {
        bytes = saturating(bytes, program.units[i]->source->m_Text.size());
    }
    const size_t per_byte = Program::type_name_bytes_per_source_byte;
    const size_t names = std::max(Program::minimum_type_name_budget,
                                  bytes > SIZE_MAX / per_byte ? SIZE_MAX : bytes * per_byte);
    if (program.type_name_bytes_full > names / 2) {
        return "type name budget";
    }
    if (program.alias_result_positions == SIZE_MAX ||
        program.alias_result_positions -
                std::min(program.alias_result_positions, program.root_result_positions) >
            std::max(Program::minimum_alias_result_budget, bytes)) {
        return "result budget";
    }
    return {};
}

void prepare_root(Source& source, Module& module, const SourcePlan* plan,
                  const TargetDescription& target, std::vector<Span>& inactive_spans) {
    SelectTarget(source, module, target, inactive_spans);
    if (plan) {
        module.name = plan->m_EntryPackage + '.' + module.name;
    }
}

void prepare_root(Source& source, Module& module, const SourcePlan* plan, const BuildConfig& build,
                  std::vector<Span>& inactive_spans) {
    std::optional<BuildConfig> package_build;
    SelectTarget(source, module,
                  build.for_package(plan ? plan->m_EntryPackage : std::string_view{}, package_build),
                  inactive_spans);
    if (plan) {
        module.name = plan->m_EntryPackage + '.' + module.name;
    }
}

void install_root(Program& program, Source& source, Module module, std::vector<Span> inactive) {
    auto& unit = *program.units[0];
    unit.source = &source;
    unit.module = std::move(module);
    unit.inactive_spans = std::move(inactive);
    std::set<std::string> aliases, paths;
    for (const auto& import : unit.module.imports) {
        if (aliases.insert(import.alias).second) {
            if (auto found = unit.imported_symbols.find(import.alias);
                found != unit.imported_symbols.end()) {
                found->second.import_span = import.span;
            }
        }
        if (paths.insert(import.path).second) {
            if (auto found = unit.symbol_paths.find(import.path);
                found != unit.symbol_paths.end()) {
                found->second.import_span = import.span;
            }
        }
    }
}
} // namespace Agni
