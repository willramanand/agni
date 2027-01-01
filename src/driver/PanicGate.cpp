#include "driver/PanicGate.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/PartitionPlan.hpp"
#include "ir/ArrayPassing.hpp"
#include "lowering/api/Emit.hpp"
#include "lowering/api/Options.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "model/Unit.hpp"
#include "partition/PanicGraph.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
// An allowlist is a small hand-written file (D1008).
constexpr size_t k_MaxAllowlistBytes = size_t{1} << 20U;

auto Trim(std::string_view text) -> std::string
{
    const auto k_First = text.find_first_not_of(" \t\r");
    if (k_First == std::string_view::npos)
    {
        return {};
    }
    const auto k_Last = text.find_last_not_of(" \t\r");
    return std::string(text.substr(k_First, k_Last - k_First + 1));
}

struct Symbols
{
    explicit Symbols(const Program& program);

    std::unordered_map<std::string, std::string> m_Display;
    std::map<std::string, std::pair<const Unit*, const Function*>> m_Exports;
    std::unordered_map<std::string, std::string> m_Aliases;
};

Symbols::Symbols(const Program& program)
{
    for (const auto& unit : program.m_Units)
    {
        const auto k_Prefix = "agni_fn_" + unit->m_Module.m_Name + '$';
        // The source spelling of the module path (`rhift::hash`; stored dotted).
        // RF2.d.6 (F-043): a project build stores `p_<identity>.lib`; display_name
        // spells the root package's modules bare (`lib`) and a dependency's under
        // its name (`rhift::core`).
        const std::string k_Module = DisplayName(unit->m_Module.m_Name);
        // The root package's modules also answer to `<package>::<module>::name`.
        std::string qualified;
        if (const auto k_Dot = unit->m_Module.m_Name.find('.');
            unit->m_Module.m_Name.starts_with("p_") && k_Dot != std::string::npos)
        {
            const auto k_Label = UserText(std::string_view(unit->m_Module.m_Name).substr(0, k_Dot));
            std::string head(k_Label);
            head += "::";
            if (!k_Label.starts_with("p_") && !k_Module.starts_with(head))
            {
                qualified = std::move(head);
                qualified += k_Module;
            }
        }
        for (const auto& f : unit->m_Module.m_Functions)
        {
            if (f.m_LinkName.empty())
            {
                continue;
            }
            if (f.m_CAbi == Function::CAbi::Extern || f.m_CAbi == Function::CAbi::Export)
            {
                m_Display.emplace(f.m_LinkName, f.m_LinkName);
                if (f.m_CAbi == Function::CAbi::Export)
                {
                    m_Exports.emplace(f.m_LinkName, std::pair{unit.get(), &f});
                }
            }
            else if (f.m_LinkName.starts_with(k_Prefix))
            {
                const auto k_Item = f.m_LinkName.substr(k_Prefix.size());
                std::string shown = k_Module;
                shown += "::";
                shown += k_Item;
                if (!qualified.empty())
                {
                    std::string alias = qualified;
                    alias += "::";
                    alias += k_Item;
                    m_Aliases.emplace(std::move(alias), shown);
                }
                m_Display.emplace(f.m_LinkName, std::move(shown));
            }
        }
    }
}

// The allowlist (D1008): `name: reason` per line, `#` comments and blank lines
// skipped. Every name must be a program function (by its display name) or
// `agni_allocate`, and every entry needs a reason, so the file documents each
// accepted panic.
auto ReadPanicAllowlist(const Program& program, Source& report, const PanicGateOptions& options, const Symbols& symbols,
                        std::set<std::string>& allowed) -> bool
{
    const auto k_Fail = [&](std::string code, std::string message) -> bool
    {
        RecordFailure(report, Diagnostic{std::move(code), std::move(message), {0, 0}, report.Locate({0, 0})});
        return false;
    };
    const auto& display = symbols.m_Display;
    const auto& aliases = symbols.m_Aliases;
    if (!options.m_AllowlistPath.empty())
    {
        const auto k_TextRes = TryReadWholeFile(options.m_AllowlistPath, k_MaxAllowlistBytes);
        if (!k_TextRes)
        {
            return k_Fail("E0005",
                          "cannot read --panic-allowlist '" + options.m_AllowlistPath + "': " + k_TextRes.error());
        }
        const auto& text = *k_TextRes;
        std::set<std::string> known;
        for (const auto& [k_Symbol, k_Name] : display)
        {
            known.insert(k_Name);
        }
        size_t number = 0;
        size_t start = 0;
        while (start < text.size())
        {
            auto end = text.find('\n', start);
            if (end == std::string::npos)
            {
                end = text.size();
            }
            auto line = Trim(std::string_view(text).substr(start, end - start));
            start = end + 1;
            ++number;
            if (line.empty() || line.starts_with('#'))
            {
                continue;
            }
            auto where = options.m_AllowlistPath;
            where += ':';
            where += std::to_string(number);
            where += ": ";
            // RF2.d.5 (F-040, D-C389): `@target::os(windows, linux) name: reason`
            // applies on those target OSes only (skipped elsewhere, so a symbol that
            // exists on one OS needs no per-OS file); `name?: reason` = optional, no
            // error when the program has no such function.
            if (line.starts_with("@target::os("))
            {
                const auto k_Close = line.find(')');
                if (k_Close == std::string::npos)
                {
                    where += "`@target::os(` needs `)`: `@target::os(windows) name: reason`";
                    return k_Fail("E0005", where);
                }
                bool matches = false;
                const auto k_List = std::string_view(line).substr(12, k_Close - 12);
                for (size_t at = 0; at <= k_List.size();)
                {
                    const auto k_Comma = std::min(k_List.find(',', at), k_List.size());
                    const auto k_Os = Trim(k_List.substr(at, k_Comma - at));
                    at = k_Comma + 1;
                    if (k_Os != "windows" && k_Os != "linux" && k_Os != "macos" && k_Os != "none" && k_Os != "uefi")
                    {
                        where += "`@target::os(..)` takes windows, linux, macos, none or uefi";
                        return k_Fail("E0005", where);
                    }
                    matches = matches || k_Os == std::string_view(program.m_Target->m_Os);
                }
                line = Trim(std::string_view(line).substr(k_Close + 1));
                if (!matches)
                {
                    continue;
                }
            }
            const auto k_Colon = line.find(": ");
            auto name = Trim(std::string_view(line).substr(0, k_Colon));
            const bool k_Optional = name.ends_with('?');
            if (k_Optional)
            {
                name.pop_back();
            }
            if (const auto k_Alias = aliases.find(name); k_Alias != aliases.end())
            {
                name = k_Alias->second;
            }
            if (k_Colon == std::string::npos || Trim(std::string_view(line).substr(k_Colon + 2)).empty())
            {
                where += "allowlist entry '";
                where += name;
                where += "' needs a reason: `name: why its panic is accepted`";
                return k_Fail("E0005", where);
            }
            if (name != PanicGraph::k_AllocationSymbol && !known.contains(name))
            {
                if (k_Optional)
                {
                    continue;
                }
                where += "allowlist names '";
                where += name;
                where += "', which is no function of the program (C functions by symbol, "
                         "others "
                         "as `module::name`) and not `agni_allocate`";
                return k_Fail("E0005", where);
            }
            allowed.insert(name);
        }
    }

    return true;
}
} // namespace

auto CheckPanicReachability(Program& program, Source& report, const PanicGateOptions& options)
    -> std::expected<void, SummaryStale>
{
    const auto k_Fail = [&](std::string code, std::string message) -> void
    {
        RecordFailure(report, Diagnostic{std::move(code), std::move(message), {0, 0}, report.Locate({0, 0})});
    };
    const Symbols k_Symbols(program);
    const auto& exports = k_Symbols.m_Exports;
    for (const auto& entry : options.m_Entries)
    {
        if (!exports.contains(entry))
        {
            k_Fail("E0005", "--deny-panic-from names no `export C fn` '" + entry + "' (give the C symbol)");
            return {};
        }
    }

    std::set<std::string> allowed;
    if (!ReadPanicAllowlist(program, report, options, k_Symbols, allowed))
    {
        return {};
    }
    // The build's own lowering: the same partition and checks give the same
    // calls.
    const auto k_ParseOptToggle = [](const char* name) -> std::optional<bool>
    {
        const auto k_Env = TryEnvironmentValue(name);
        if (!k_Env || !*k_Env || (*k_Env)->empty())
        {
            return std::nullopt;
        }
        std::string lower = **k_Env;
        for (char& ch : lower)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (lower == "on" || lower == "1" || lower == "true")
        {
            return true;
        }
        if (lower == "off" || lower == "0" || lower == "false")
        {
            return false;
        }
        return std::nullopt;
    };
    LoweringOptions lowering;
    // RF2.d.6 (F-043, D1094): the gate leaves out the P0008 unsafe-precondition
    // checks: they are a dev-build debugging aid (off in release,
    // `--unsafe-checks`), so a dev `agni check` judges the same panics as the
    // release library ships with. The dev binary keeps them.
    lowering.m_UnsafeChecks = false;
    lowering.m_Optimize = options.m_Release;
    lowering.m_OptBounds = k_ParseOptToggle("AGNI_INTERNAL_OPT_BOUNDS");
    lowering.m_OptAggregate = k_ParseOptToggle("AGNI_INTERNAL_OPT_AGGREGATE");
    lowering.m_OptInduction = k_ParseOptToggle("AGNI_INTERNAL_OPT_INDUCTION");
    lowering.m_OptRangeProof = k_ParseOptToggle("AGNI_INTERNAL_OPT_RANGE_PROOF");
    lowering.m_OptAttrs = k_ParseOptToggle("AGNI_INTERNAL_OPT_ATTRS");
    lowering.m_OptAsync = k_ParseOptToggle("AGNI_INTERNAL_OPT_ASYNC");
    auto plannedCgus = TryPlanPartition(program, options.m_Release, ReachabilityOptions{});
    if (!plannedCgus)
    {
        if (plannedCgus.error().m_Kind == ReachabilityError::Kind::SummaryStale)
        {
            return std::unexpected(SummaryStale{});
        }
        k_Fail("E9000", plannedCgus.error().m_Message);
        return {};
    }
    const auto k_Cgus = std::move(*plannedCgus);
    const struct ResetTransientAsyncFrames
    {
        Program& m_Program;
        const Partition& m_Partition;
        ResetTransientAsyncFrames(Program& p, const Partition& part) : m_Program(p), m_Partition(part)
        {
        }
        ResetTransientAsyncFrames(const ResetTransientAsyncFrames&) = delete;
        auto operator=(const ResetTransientAsyncFrames&) -> ResetTransientAsyncFrames& = delete;
        ResetTransientAsyncFrames(ResetTransientAsyncFrames&&) = delete;
        auto operator=(ResetTransientAsyncFrames&&) -> ResetTransientAsyncFrames& = delete;
        ~ResetTransientAsyncFrames()
        {
            const auto k_OwnedIn = [](const auto& vec, const Function* target)
            {
                return std::any_of(vec.begin(), vec.end(),
                                   [target](const auto& item)
                                   {
                                       return item.get() == target;
                                   });
            };
            if (m_Program.m_PartitionMutatedAsync &&
                (!m_Partition.m_Instances.empty() || !m_Partition.m_ExpandedFunctions.empty()))
            {
                for (const auto& op : m_Program.m_StructureInstances)
                {
                    if (op->m_InstanceOf && op->m_InstanceOf->m_AsyncFn && op->m_AsyncFn &&
                        (k_OwnedIn(m_Partition.m_Instances, op->m_AsyncFn) ||
                         k_OwnedIn(m_Partition.m_ExpandedFunctions, op->m_AsyncFn)))
                    {
                        op->m_AsyncFn = nullptr;
                        op->m_AsyncSlots.clear();
                        op->m_AsyncStates = 0;
                        op->m_Fields.clear();
                    }
                }
            }
            if (!m_Partition.m_ExpandedFunctions.empty())
            {
                const auto k_RestoreUnitAsync = [&](Function& f)
                {
                    if (!f.m_AsyncFunction || !f.m_AsyncOp || !f.m_AsyncOp->m_AsyncFn || f.m_AsyncOp->m_AsyncFn == &f)
                    {
                        return;
                    }
                    if (k_OwnedIn(m_Partition.m_ExpandedFunctions, f.m_AsyncOp->m_AsyncFn))
                    {
                        f.m_AsyncOp->m_AsyncFn = &f;
                    }
                };
                for (const auto& unit : m_Program.m_Units)
                {
                    for (auto& f : unit->m_Module.m_Functions)
                    {
                        k_RestoreUnitAsync(f);
                    }
                    for (const auto& fp : unit->m_Module.m_SynthesizedMethods)
                    {
                        if (fp)
                        {
                            k_RestoreUnitAsync(*fp);
                        }
                    }
                }
            }
        }
    } k_ResetFrames{program, k_Cgus};
    if (!report.m_Diagnostics.empty())
    {
        return {};
    }
    SettleLoweringMemos(program);
    PanicGraph graph;
    for (size_t i = 0; i < k_Cgus.m_Cgus.size(); ++i)
    {
        auto lowered = LlvmIr(program, k_Cgus, i, lowering);
        if (!lowered.Ok())
        {
            if (lowered.SummaryStale())
            {
                return std::unexpected(SummaryStale{});
            }
            if (lowered.HasDiagnostic() && lowered.m_Diagnostic)
            {
                const auto& d = *lowered.m_Diagnostic;
                const Source& locSrc = d.m_Source ? *d.m_Source : report;
                RecordFailure(report, Diagnostic{d.m_Code, d.m_Message, d.m_Span, locSrc.Locate(d.m_Span)});
                return {};
            }
            k_Fail("E9000", lowered.m_Message);
            return {};
        }
        graph.AddModule(lowered.m_Text);
    }
    for (const auto& entry : options.m_Entries)
    {
        const auto k_Path = graph.ShortestPath(entry, k_Symbols.m_Display, allowed);
        if (!k_Path)
        {
            continue;
        }
        const auto& [k_Unit, k_Function] = exports.at(entry);
        std::string message = "`export C fn` '";
        message += entry;
        message += "' can panic (--deny-panic-from): ";
        message += *k_Path;
        message += "; remove the panic or list the function in --panic-allowlist with a "
                   "reason";
        Diagnostic d{"E0613", std::move(message), k_Function->m_Span, std::nullopt};
        if (k_Unit->m_Source != &report)
        {
            d.m_Location = k_Unit->m_Source->Locate(k_Function->m_Span);
        }
        RecordFailure(report, std::move(d));
    }
    return {};
}

} // namespace Agni
