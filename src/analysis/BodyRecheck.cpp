#include "analysis/recheck.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ratio>
#include <string>
#include <utility>
#include <vector>

#include "borrow/check.h"
#include "diagnostics/diagnostic.h"
#include "diagnostics/item_paths.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/interface.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/type_facts.h"
#include "model/unit.h"
#include "sema/incremental/CheckDirtyBodies.hpp"
#include "sema/incremental/stage_bodies.h"
#include "source/source_file.h"
#include "source/source_origin.h"
#include "source/span.h"

namespace crux
{
UnitBodyRecheckOutcome recheck_non_root_bodies(Program& program, const std::vector<DirtyUnitInput>& dirty_units,
                                               bool executable, uint64_t& borrow_work, double* resolve_ms_out,
                                               double* borrow_ms_out, const PassReport* report)
{
    UnitBodyRecheckOutcome out;
    auto edits = StageBodyChanges(program, dirty_units);
    if (!edits)
    {
        out.fallback_full = true;
        return out;
    }
    auto& parsed = edits->parsed;
    const auto& parsed_pos = edits->parsed_pos;

    // Step 2: Scrub any transient post-check result_shapes left over from previous partition().
    std::erase_if(program.result_shapes,
                  [&](const std::unique_ptr<Enumeration>& shape)
                  {
                      if (!shape->post_check_only)
                      {
                          return false;
                      }
                      program.enumerations->erase(shape->name);
                      if (program.nominal_layouts)
                      {
                          program.nominal_layouts->erase(shape->name);
                      }
                      if (program.nominal_depths)
                      {
                          program.nominal_depths->erase(shape->name);
                      }
                      return true;
                  });

    // Save O(1) rollback snapshot for every dirty unit + Program append-only table sizes.
    struct SavedBorrowState
    {
        std::vector<bool> replaces_parameters;
        std::vector<Span> replacement_spans;
        std::vector<ReplacementCall> replacement_calls;
        ReceiverView inferred_receiver_view;
    };
    struct SavedPlainFn
    {
        size_t fn_index = 0;
        S body;
        Span span{};
        Span lazy_body{};
        bool summary_skipped = false;
        std::vector<Span> param_spans;
        std::vector<int> param_symbols;
        std::vector<bool> param_raw_address;
        std::vector<std::pair<int, std::vector<size_t>>> partial_moves;
    };
    struct SavedUnit
    {
        size_t unit_index = 0;
        std::string old_iface;
        std::unique_ptr<Source> storage;
        Source* source = nullptr;
        SourceOrigin origin;
        std::vector<const Module*> implicit_import_uses;
        std::vector<Span> inactive_spans;
        std::vector<Span> import_spans, struct_spans, enum_spans, alias_spans, iface_spans, conform_spans;
        std::vector<std::vector<Span>> struct_field_spans, enum_variant_spans;
        std::vector<SavedPlainFn> fns;
        std::vector<SavedBorrowState> all_fn_borrows;
        std::vector<SavedBorrowState> synth_borrows;
    };
    std::vector<SavedUnit> snapshots;
    snapshots.reserve(parsed.size());
    const size_t saved_struct_insts = program.structure_instances.size();
    const size_t saved_enum_insts = program.enumeration_instances.size();
    const size_t saved_tuples = program.tuple_structures.size();
    const size_t saved_result_shapes = program.result_shapes.size();
    const size_t saved_closures = program.closure_environments.size();
    const size_t saved_async_polls = program.async_polls.size();
    const size_t saved_const_fns_size = program.const_functions.size();
    const size_t saved_conformances_size = program.conformances.size();
    const size_t saved_assoc_types_size = program.associated_types.size();
    const size_t saved_assoc_consts_size = program.associated_consts.size();
    const size_t saved_conformance_methods_size = program.conformance_methods.size();
    const size_t saved_conformance_homes_size = program.conformance_homes.size();
    const size_t saved_type_name_bytes_spent = program.type_name_bytes_spent;
    const size_t saved_alias_result_positions = program.alias_result_positions;
    const uint64_t saved_body_effects = program.body_effects;
    const size_t saved_instance_name_bytes = program.instance_name_bytes;
    const bool saved_has_const_for = program.has_const_for;
    const bool saved_executable_build = program.executable_build;
    const size_t saved_type_name_budget = program.type_name_budget;
    const size_t saved_alias_result_budget = program.alias_result_budget;
    const size_t saved_type_name_bytes_prior = program.type_name_bytes_prior;
    const size_t saved_type_name_bytes_start = program.type_name_bytes_start;
    const bool saved_reclaim_failed = program.reclaim_failed;
    const bool saved_snapshot_reclaim_failed = program.snapshot_reclaim_failed;

    // Step 3: Snapshot and install new plain bodies & updated spans into each dirty unit.
    for (size_t input = 0; input < parsed.size(); ++input)
    {
        auto& p = parsed[input];
        auto& unit = *program.units[p.unit_index];
        SavedUnit snap;
        snap.unit_index = p.unit_index;
        snap.old_iface = interface_text(unit.module);
        snap.storage = std::move(unit.storage);
        snap.source = unit.source;
        snap.origin = unit.origin;
        snap.implicit_import_uses = unit.implicit_import_uses;
        snap.inactive_spans = std::move(unit.inactive_spans);
        snap.import_spans.reserve(unit.module.imports.size());
        for (size_t i = 0; i < unit.module.imports.size(); ++i)
        {
            snap.import_spans.push_back(unit.module.imports[i].span);
            unit.module.imports[i].span = p.module.imports[i].span;
        }
        snap.struct_spans.reserve(unit.module.structures.size());
        snap.struct_field_spans.resize(unit.module.structures.size());
        for (size_t i = 0; i < unit.module.structures.size(); ++i)
        {
            snap.struct_spans.push_back(unit.module.structures[i].span);
            unit.module.structures[i].span = p.module.structures[i].span;
            const size_t fc = std::min(unit.module.structures[i].fields.size(), p.module.structures[i].fields.size());
            snap.struct_field_spans[i].reserve(fc);
            for (size_t f = 0; f < fc; ++f)
            {
                snap.struct_field_spans[i].push_back(unit.module.structures[i].fields[f].span);
                unit.module.structures[i].fields[f].span = p.module.structures[i].fields[f].span;
            }
        }
        snap.enum_spans.reserve(unit.module.enumerations.size());
        snap.enum_variant_spans.resize(unit.module.enumerations.size());
        for (size_t i = 0; i < unit.module.enumerations.size(); ++i)
        {
            snap.enum_spans.push_back(unit.module.enumerations[i].span);
            unit.module.enumerations[i].span = p.module.enumerations[i].span;
            const size_t vc =
                std::min(unit.module.enumerations[i].variants.size(), p.module.enumerations[i].variants.size());
            snap.enum_variant_spans[i].reserve(vc);
            for (size_t v = 0; v < vc; ++v)
            {
                snap.enum_variant_spans[i].push_back(unit.module.enumerations[i].variants[v].span);
                unit.module.enumerations[i].variants[v].span = p.module.enumerations[i].variants[v].span;
            }
        }
        snap.alias_spans.reserve(unit.module.aliases.size());
        for (size_t i = 0; i < unit.module.aliases.size(); ++i)
        {
            snap.alias_spans.push_back(unit.module.aliases[i].span);
            unit.module.aliases[i].span = p.module.aliases[i].span;
        }
        snap.iface_spans.reserve(unit.module.interfaces.size());
        for (size_t i = 0; i < unit.module.interfaces.size(); ++i)
        {
            snap.iface_spans.push_back(unit.module.interfaces[i].span);
            unit.module.interfaces[i].span = p.module.interfaces[i].span;
        }
        snap.conform_spans.reserve(unit.module.conformances.size());
        for (size_t i = 0; i < unit.module.conformances.size(); ++i)
        {
            snap.conform_spans.push_back(unit.module.conformances[i].span);
            unit.module.conformances[i].span = p.module.conformances[i].span;
        }
        // Snapshot borrow fields for ALL functions and synthesized_methods in this dirty unit,
        // because check_borrows_units visits every function & synthesized method in dirty units.
        snap.all_fn_borrows.reserve(unit.module.functions.size());
        for (const auto& f : unit.module.functions)
        {
            snap.all_fn_borrows.push_back(SavedBorrowState{f.replaces_parameters, f.replacement_spans,
                                                           f.replacement_calls, f.inferred_receiver_view});
        }
        snap.synth_borrows.reserve(unit.module.synthesized_methods.size());
        for (const auto& fp : unit.module.synthesized_methods)
        {
            if (fp)
            {
                snap.synth_borrows.push_back(SavedBorrowState{fp->replaces_parameters, fp->replacement_spans,
                                                              fp->replacement_calls, fp->inferred_receiver_view});
            }
            else
            {
                snap.synth_borrows.emplace_back();
            }
        }
        snap.fns.reserve(p.replaceable_fns.size());
        for (const size_t fi : p.replaceable_fns)
        {
            auto& of = unit.module.functions[fi];
            auto& nf = p.module.functions[fi];
            SavedPlainFn sf;
            sf.fn_index = fi;
            sf.body = std::move(of.body);
            sf.span = of.span;
            sf.lazy_body = of.lazy_body;
            sf.summary_skipped = of.summary_skipped;
            sf.param_spans.reserve(of.parameters.size());
            sf.param_symbols.reserve(of.parameters.size());
            sf.param_raw_address.reserve(of.parameters.size());
            for (size_t pi = 0; pi < of.parameters.size(); ++pi)
            {
                sf.param_spans.push_back(of.parameters[pi].span);
                sf.param_symbols.push_back(of.parameters[pi].symbol);
                sf.param_raw_address.push_back(of.parameters[pi].raw_address);
                of.parameters[pi].span = nf.parameters[pi].span;
                of.parameters[pi].symbol = -1;
                of.parameters[pi].raw_address = false;
            }
            sf.partial_moves = std::move(of.partial_moves);
            of.body = std::move(nf.body);
            of.span = nf.span;
            of.lazy_body = {};
            of.summary_skipped = false;
            of.replaces_parameters.assign(of.parameters.size(), false);
            of.replacement_spans.assign(of.parameters.size(), Span{});
            of.replacement_calls.clear();
            of.inferred_receiver_view = {};
            of.partial_moves.clear();
            snap.fns.push_back(std::move(sf));
        }
        unit.storage = std::move(p.source);
        unit.source = unit.storage.get();
        unit.origin = {std::nullopt, dirty_units[input].read_stat};
        unit.inactive_spans = std::move(p.inactive);
        snapshots.push_back(std::move(snap));
    }

    auto rollback = [&]()
    {
        auto pop_tail = [&](auto& vec, auto& map, size_t keep)
        {
            while (vec.size() > keep)
            {
                const auto& key = vec.back()->type.name.str();
                map->erase(key);
                if (program.nominal_layouts)
                {
                    program.nominal_layouts->erase(key);
                }
                if (program.nominal_depths)
                {
                    program.nominal_depths->erase(key);
                }
                if (program.nominal_contains_array)
                {
                    program.nominal_contains_array->erase(key);
                }
                vec.pop_back();
            }
        };
        pop_tail(program.structure_instances, program.structures, saved_struct_insts);
        pop_tail(program.enumeration_instances, program.enumerations, saved_enum_insts);
        pop_tail(program.tuple_structures, program.structures, saved_tuples);
        pop_tail(program.closure_environments, program.structures, saved_closures);
        while (program.result_shapes.size() > saved_result_shapes)
        {
            const auto& key = program.result_shapes.back()->name;
            program.enumerations->erase(key);
            if (program.nominal_layouts)
            {
                program.nominal_layouts->erase(key);
            }
            if (program.nominal_depths)
            {
                program.nominal_depths->erase(key);
            }
            if (program.nominal_contains_array)
            {
                program.nominal_contains_array->erase(key);
            }
            program.result_shapes.pop_back();
        }
        if (program.async_polls.size() > saved_async_polls)
        {
            program.async_polls.resize(saved_async_polls);
        }
        program.instance_bound_checks.clear();
        program.alias_bound_checks.clear();
        program.deferred_storage.clear();
        program.deferred_copy.clear();
        program.deferred_bounds.clear();
        program.unsettled_instances.clear();
        program.instance_nesting = 0;
        program.template_fields = 0;
        program.opaque_pointee = false;
        program.type_nesting = 0;
        program.alias_level = 0;
        program.alias_targets_resolving = 0;
        program.type_parameters = nullptr;
        program.checking_unit = nullptr;
        program.checking_phase = Program::phase_other;
        program.type_name_bytes_spent = saved_type_name_bytes_spent;
        program.alias_result_positions = saved_alias_result_positions;
        program.body_effects = saved_body_effects;
        program.instance_name_bytes = saved_instance_name_bytes;
        program.has_const_for = saved_has_const_for;
        program.executable_build = saved_executable_build;
        program.type_name_budget = saved_type_name_budget;
        program.alias_result_budget = saved_alias_result_budget;
        program.type_name_bytes_prior = saved_type_name_bytes_prior;
        program.type_name_bytes_start = saved_type_name_bytes_start;
        program.reclaim_failed = saved_reclaim_failed;
        program.snapshot_reclaim_failed = saved_snapshot_reclaim_failed;
        program.type_facts.reset();
        program.result_position_memo.reset();
        for (auto& snap : snapshots)
        {
            auto& unit = *program.units[snap.unit_index];
            unit.storage = std::move(snap.storage);
            unit.source = snap.source;
            unit.origin = snap.origin;
            unit.implicit_import_uses = std::move(snap.implicit_import_uses);
            unit.inactive_spans = std::move(snap.inactive_spans);
            for (size_t i = 0; i < snap.import_spans.size(); ++i)
            {
                unit.module.imports[i].span = snap.import_spans[i];
            }
            for (size_t i = 0; i < snap.struct_spans.size(); ++i)
            {
                unit.module.structures[i].span = snap.struct_spans[i];
                for (size_t f = 0; f < snap.struct_field_spans[i].size(); ++f)
                {
                    unit.module.structures[i].fields[f].span = snap.struct_field_spans[i][f];
                }
            }
            for (size_t i = 0; i < snap.enum_spans.size(); ++i)
            {
                unit.module.enumerations[i].span = snap.enum_spans[i];
                for (size_t v = 0; v < snap.enum_variant_spans[i].size(); ++v)
                {
                    unit.module.enumerations[i].variants[v].span = snap.enum_variant_spans[i][v];
                }
            }
            for (size_t i = 0; i < snap.alias_spans.size(); ++i)
            {
                unit.module.aliases[i].span = snap.alias_spans[i];
            }
            for (size_t i = 0; i < snap.iface_spans.size(); ++i)
            {
                unit.module.interfaces[i].span = snap.iface_spans[i];
            }
            for (size_t i = 0; i < snap.conform_spans.size(); ++i)
            {
                unit.module.conformances[i].span = snap.conform_spans[i];
            }
            for (auto& sf : snap.fns)
            {
                auto& f = unit.module.functions[sf.fn_index];
                f.body = std::move(sf.body);
                f.span = sf.span;
                f.lazy_body = sf.lazy_body;
                f.summary_skipped = sf.summary_skipped;
                for (size_t pi = 0; pi < sf.param_spans.size(); ++pi)
                {
                    f.parameters[pi].span = sf.param_spans[pi];
                    f.parameters[pi].symbol = sf.param_symbols[pi];
                    f.parameters[pi].raw_address = sf.param_raw_address[pi];
                }
                f.partial_moves = std::move(sf.partial_moves);
            }
            for (size_t i = 0; i < snap.all_fn_borrows.size() && i < unit.module.functions.size(); ++i)
            {
                auto& f = unit.module.functions[i];
                auto& sb = snap.all_fn_borrows[i];
                f.replaces_parameters = std::move(sb.replaces_parameters);
                f.replacement_spans = std::move(sb.replacement_spans);
                f.replacement_calls = std::move(sb.replacement_calls);
                f.inferred_receiver_view = std::move(sb.inferred_receiver_view);
            }
            for (size_t i = 0; i < snap.synth_borrows.size() && i < unit.module.synthesized_methods.size(); ++i)
            {
                if (unit.module.synthesized_methods[i])
                {
                    auto& f = *unit.module.synthesized_methods[i];
                    auto& sb = snap.synth_borrows[i];
                    f.replaces_parameters = std::move(sb.replaces_parameters);
                    f.replacement_spans = std::move(sb.replacement_spans);
                    f.replacement_calls = std::move(sb.replacement_calls);
                    f.inferred_receiver_view = std::move(sb.inferred_receiver_view);
                }
            }
        }
        program.phases_complete = true;
        program.borrows_checked = true;
    };

    std::vector<size_t> ordered_dirty;
    ordered_dirty.reserve(parsed.size());
    for (const size_t u : program.order)
    {
        if (parsed_pos.contains(u))
        {
            ordered_dirty.push_back(u);
        }
    }

    auto& root = *program.units[0]->source;
    const size_t root_start = root.diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.units.size());
    for (const auto& unit : program.units)
    {
        starts.emplace_back(unit->source, unit->source->diagnostics.size());
    }

    // The warm driver requests samples. Direct callers may omit either one.
    using Clock = std::chrono::steady_clock;
    const auto resolve_t0 = resolve_ms_out ? Clock::now() : Clock::time_point{};
    const auto checked = CheckDirtyBodies(program, *edits, ordered_dirty, executable, report);
    if (resolve_ms_out)
    {
        *resolve_ms_out = std::chrono::duration<double, std::milli>(Clock::now() - resolve_t0).count();
    }

    // Check if any global registry grew or transient queue is non-empty: if so, roll back cleanly
    // and let the caller fall back to a full check so global tables stay 100% parity-identical.
    const bool global_grew =
        program.structure_instances.size() != saved_struct_insts ||
        program.enumeration_instances.size() != saved_enum_insts || program.tuple_structures.size() != saved_tuples ||
        program.result_shapes.size() != saved_result_shapes || program.closure_environments.size() != saved_closures ||
        program.async_polls.size() != saved_async_polls || program.const_functions.size() != saved_const_fns_size ||
        program.conformances.size() != saved_conformances_size ||
        program.associated_types.size() != saved_assoc_types_size ||
        program.associated_consts.size() != saved_assoc_consts_size ||
        program.conformance_methods.size() != saved_conformance_methods_size ||
        program.conformance_homes.size() != saved_conformance_homes_size || !program.instance_bound_checks.empty() ||
        !program.alias_bound_checks.empty() || !program.deferred_copy.empty() || !program.deferred_bounds.empty() ||
        !program.deferred_storage.empty() || !program.unsettled_instances.empty();

    bool any_dirty_diag = checked == BodyCheckStatus::Stopped;
    bool hit_budget = false;
    for (const size_t u : ordered_dirty)
    {
        for (const auto& d : program.units[u]->source->diagnostics)
        {
            any_dirty_diag = true;
            if (d.code == "E0002")
            {
                hit_budget = true;
            }
        }
    }
    if (hit_budget || program.reclaim_failed || program.snapshot_reclaim_failed || (!any_dirty_diag && global_grew))
    {
        rollback();
        out.fallback_full = true;
        return out;
    }
    if (any_dirty_diag)
    {
        // Merge dirty-unit type diagnostics into root with exact spelling, then roll back so the
        // cached Program stays 100% clean for the next build (`edit -> error -> fix` stays warm!).
        if (global_grew)
        {
            // If a failing body also created a new instance/result_shape before failing, fall back
            // cleanly just in case an instance bound error would differ on full check.
            rollback();
            out.fallback_full = true;
            return out;
        }
        merge_diagnostics(root, root_start, starts);
        spell_item_paths(program, root, root_start);
        rollback();
        out.syntax_or_check_error = true;
        return out;
    }

    // Step 5: Run borrow checking for ONLY `ordered_dirty`!
    const auto borrow_t0 = borrow_ms_out ? Clock::now() : Clock::time_point{};
    bool borrow_stopped = false;
    // Stop-only boundary: source.fail() / recover() still throw Stop until Wave R6.
    try
    {
        check_borrows_units(program, ordered_dirty, borrow_work, report);
    }
    catch (const Stop&)
    {
        borrow_stopped = true;
    }
    if (borrow_ms_out)
    {
        *borrow_ms_out = std::chrono::duration<double, std::milli>(Clock::now() - borrow_t0).count();
    }
    if (borrow_stopped || root.diagnostics.size() > root_start)
    {
        bool borrow_budget = false;
        for (size_t i = root_start; i < root.diagnostics.size(); ++i)
        {
            if (root.diagnostics[i].code == "E0002")
            {
                borrow_budget = true;
                break;
            }
        }
        rollback();
        if (borrow_budget)
        {
            root.diagnostics.resize(root_start);
            out.fallback_full = true;
        }
        else
        {
            out.syntax_or_check_error = true;
            out.failed_in_borrow = true;
        }
        return out;
    }

    // Step 6: Post-check interface verification (catches `replaces_parameters` flips on ANY pub /
    // conformance function or synthesized method AND `inline_projection` changes!).
    const auto externally_callable_fn = [](const Function& f)
    {
        return f.public_symbol || f.conformance_statement.has_value() || !f.also_implements.empty() ||
               f.conformance_qualifier.has_value() || f.default_body_template;
    };
    for (const auto& snap : snapshots)
    {
        const auto& unit = *program.units[snap.unit_index];
        if (interface_text(unit.module) != snap.old_iface)
        {
            rollback();
            out.fallback_full = true;
            return out;
        }
        for (size_t i = 0; i < unit.module.functions.size() && i < snap.all_fn_borrows.size(); ++i)
        {
            const auto& f = unit.module.functions[i];
            const auto& old_rv = snap.all_fn_borrows[i].inferred_receiver_view;
            const bool rv_changed = f.inferred_receiver_view.active != old_rv.active ||
                                    f.inferred_receiver_view.entries.size() != old_rv.entries.size() || [&]
            {
                for (size_t ei = 0; ei < old_rv.entries.size(); ++ei)
                {
                    const auto& a = f.inferred_receiver_view.entries[ei];
                    const auto& b = old_rv.entries[ei];
                    if (a.exclusive != b.exclusive || a.field_indices != b.field_indices)
                    {
                        return true;
                    }
                }
                return false;
            }();
            if (externally_callable_fn(f) &&
                (f.replaces_parameters != snap.all_fn_borrows[i].replaces_parameters || rv_changed))
            {
                rollback();
                out.fallback_full = true;
                return out;
            }
        }
        for (size_t i = 0; i < unit.module.synthesized_methods.size() && i < snap.synth_borrows.size(); ++i)
        {
            const auto& fp = unit.module.synthesized_methods[i];
            if (fp && fp->replaces_parameters != snap.synth_borrows[i].replaces_parameters)
            {
                rollback();
                out.fallback_full = true;
                return out;
            }
        }
    }

    // Step 7: Cap retained_arenas growth per unit so many warm non-root edits cannot hoard
    // slab memory; if pushing would exceed the budget, roll back and ask for a clean rebuild.
    static constexpr size_t kMaxRetainedArenasPerUnit = 16;
    static constexpr size_t kMaxRetainedArenaBytes = size_t{8} * 1024 * 1024;
    for (const auto& p : parsed)
    {
        if (!p.module.arena)
        {
            continue;
        }
        const auto& retained = program.units[p.unit_index]->module.retained_arenas;
        size_t retained_bytes = p.module.arena->allocated_bytes();
        for (const auto& a : retained)
        {
            if (a)
            {
                retained_bytes += a->allocated_bytes();
            }
        }
        if (retained.size() >= kMaxRetainedArenasPerUnit || retained_bytes > kMaxRetainedArenaBytes)
        {
            rollback();
            out.fallback_full = true;
            return out;
        }
    }

    // Step 8: Commit!
    for (auto& p : parsed)
    {
        if (p.module.arena)
        {
            program.units[p.unit_index]->module.retained_arenas.push_back(std::move(p.module.arena));
        }
    }
    program.phases_complete = true;
    program.borrows_checked = true;
    program.type_facts.reset();
    program.result_position_memo.reset();
    out.applied = true;
    out.checked_units = std::move(ordered_dirty);
    return out;
}
} // namespace crux
