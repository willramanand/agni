#include "summary.hpp"

#include "cache/digest_bytes.h"
#include "cache/summary_records.h"
#include "base/digest.h"
#include "cache/cgu_keys.h"
#include "cache/surface_dependencies.h"
#include "hash.hpp"
#include "codegen/cgu.hpp"
#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/interface.h"
#include "model/program.h"
#include "model/summary_stale.h"
#include "model/surface_hash.h"
#include "model/unit.h"
#include "protocol/json_string.h"
#include "source/source_file.h"
#include "source/span.h"
#include "model/body_effects.h"
#include "syntax/parser.h"

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace crux {
using cache_internal::digest_bytes;

bool contains_const_for(const Stmt& st) {
    if (st.kind == Stmt::ConstFor) {
        return true;
    }
    for (const auto& s : st.statements) {
        if (s && contains_const_for(*s)) {
            return true;
        }
    }
    for (const Stmt* s : {st.body.get(), st.otherwise.get(), st.init.get(), st.increment.get()}) {
        if (s && contains_const_for(*s)) {
            return true;
        }
    }
    if (st.expr) {
        for (const auto& arm : st.expr->arms) {
            if (arm->body && contains_const_for(*arm->body)) {
                return true;
            }
        }
    }
    return false;
}

namespace {
std::string_view summary_exclusion(const Function& f) {
    if (!f.generics.empty() || f.owner_generics != 0) {
        return "generic";
    }
    if (f.const_fn) {
        return "const";
    }
    if (f.async_function) {
        return "async";
    }
    if (f.closure) {
        return "closure";
    }
    if (f.instance) {
        return "instance";
    }
    if (!f.body) {
        return "no_body";
    }
    if (contains_const_for(*f.body)) {
        return "const_for";
    }
    // inline_projection needs one `return` statement; anything that shape stays checked.
    if (f.body->kind == Stmt::Block && f.body->statements.size() == 1 && f.body->statements[0] &&
        f.body->statements[0]->kind == Stmt::Return) {
        return "single_return";
    }
    return {};
}
} // namespace

bool summary_plain_function(const Function& f) {
    return summary_exclusion(f).empty();
}

bool surface_deps_satisfied(
    const UnitSummary& importer,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states) {
    for (const auto& dep : importer.surface_deps) {
        const auto it = upstream_states.find(digest_bytes(dep.unit_key));
        if (it == upstream_states.end()) {
            return false;
        }
        if (!surface_dependency_matches(dep, it->second.first, it->second.second)) {
            return false;
        }
    }
    return true;
}

Digest compute_importer_summary_key(const Digest& secret, std::string_view context,
                                    const Source& importer_source,
                                    const std::vector<SurfaceDependency>& deps) {
    Hasher hasher(secret);
    hasher.update("crux-summary-importer-key-1\n");
    hasher.update(std::to_string(context.size()) + '\n').update(context);
    const Digest src_key = summary_source_key(secret, context, importer_source);
    hasher.update(src_key.data(), src_key.size());
    const Digest dep_key = combine_consumed_surface_key(secret, deps);
    hasher.update(dep_key.data(), dep_key.size());
    return hasher.digest();
}

Digest summary_source_key(const Digest& secret, std::string_view context, const Source& source) {
    Hasher hasher(secret);
    hasher.update("crux-summary-source-1\n");
    hasher.update(std::to_string(context.size()) + "\n").update(context);
    hasher.update(std::to_string(source.path.size()) + "\n").update(source.path);
    hasher.update(std::to_string(source.text.size()) + "\n").update(source.text);
    return hasher.digest();
}

void SummaryObservation::record(const Function& function, BodyEffects effects) {
    if (first == SummaryEffect::kCount) {
        first = effects.first;
        first_function = function.name;
    }
    auto& stored = functions[function.link_name];
    if (stored.kinds.none()) {
        stored.first = effects.first;
    }
    stored.kinds |= effects.kinds;
}

namespace {
constexpr std::array effect_names{
    "type_instance", "tuple",           "result_shape",     "dynamic_call",   "generic_call",
    "closure",       "async_operation", "async_poll",       "operation_poll", "write_instance",
    "diagnostic",    "registry",        "borrow_diagnostic"};
static_assert(effect_names.size() == static_cast<size_t>(SummaryEffect::kCount));

using Histogram = std::map<std::string_view, uint64_t>;
void count_effects(Histogram& counts, const BodyEffects& effects) {
    for (size_t i = 0; i < effect_names.size(); ++i) {
        if (effects.kinds.test(i)) {
            ++counts[effect_names[i]];
        }
    }
}
std::string histogram_json(const Histogram& counts) {
    std::string out = "{";
    for (const auto& [name, count] : counts) {
        if (out.size() > 1) {
            out += ',';
        }
        out += json_string(std::string(name)) + ":" + std::to_string(count);
    }
    return out + "}";
}
struct SummaryCounts {
    uint64_t units = 0;
    uint64_t functions = 0;
    Histogram lookup, collection, excluded, units_by_effect, fns_by_effect;

    void count(const SummaryObservation& observed) {
        ++lookup[observed.lookup];
        ++collection[observed.collection];
        for (const auto& [reason, n] : observed.excluded) {
            excluded[reason] += n;
        }
        if (!observed.functions.empty()) {
            ++units;
            functions += observed.functions.size();
            BodyEffects combined;
            for (const auto& entry : observed.functions) {
                count_effects(fns_by_effect, entry.second);
                combined.kinds |= entry.second.kinds;
            }
            count_effects(units_by_effect, combined);
        }
    }
    std::string json() const {
        return "{\"lookup\":" + histogram_json(lookup) +
               ",\"collection\":" + histogram_json(collection) +
               ",\"excluded_fns\":" + histogram_json(excluded) +
               ",\"units_tainted\":" + std::to_string(units) +
               ",\"fns_tainted\":" + std::to_string(functions) +
               ",\"units_by_effect\":" + histogram_json(units_by_effect) +
               ",\"fns_by_effect\":" + histogram_json(fns_by_effect) + "}";
    }
};
} // namespace

SummaryReport BodySummaries::report(const Program& program, bool explain) const {
    SummaryCounts user, standard;
    SummaryReport result;
    for (size_t i = 0; i < observations.size(); ++i) {
        const auto& observed = observations[i];
        const auto& unit = *program.units[i];
        (unit.shipped_std ? standard : user).count(observed);
        if (explain) {
            auto& line = result.explanation;
            line += "[cache] summary " + unit.module.name + " lookup=";
            line += observed.lookup;
            line += " collection=";
            line += observed.collection;
            if (observed.first != SummaryEffect::kCount) {
                line += " first_effect=";
                line += effect_names[static_cast<size_t>(observed.first)];
                line += " function=" + observed.first_function;
            }
            line += '\n';
        }
    }
    result.units_tainted = user.units + standard.units;
    result.fns_tainted = user.functions + standard.functions;
    result.json = "{\"user\":" + user.json() + ",\"std\":" + standard.json() + "}";
    return result;
}

void BodySummaries::index() {
    by_predict.clear();
    by_source.clear();
    std_by_predict.clear();
    std_by_source.clear();
    if (!read) {
        return;
    }
    for (const auto& unit : loaded.units) {
        by_predict.emplace(digest_bytes(unit.predict), &unit);
        by_source.emplace(digest_bytes(unit.source), &unit);
    }
    for (const auto& unit : std_loaded.units) {
        std_by_predict.emplace(digest_bytes(unit.predict), &unit);
        std_by_source.emplace(digest_bytes(unit.source), &unit);
    }
}

namespace {
Digest unit_self_ctx_key(const Digest& secret, const Unit& unit) {
    Hasher hasher(secret);
    hasher.update("crux-sdep-self-key-1\n");
    const std::string& p = unit.source ? unit.source->path : std::string{};
    hasher.update(std::to_string(p.size()) + '\n').update(p);
    return hasher.digest();
}

Digest unit_self_inputs_val(const Program& program, size_t index) {
    const auto& unit = *program.units[index];
    Hasher hasher;
    hasher.update("crux-sdep-self-val-1\n");
    auto put = [&](std::string_view sv) {
        hasher.update(std::to_string(sv.size()) + '\n').update(sv);
    };
    put(unit.source ? unit.source->path : std::string_view{});
    put(unit.package_id);
    put(unit.runtime_path);
    put(unit.module.name);
    hasher.update(std::to_string(unit.embedded.size()) + '\n');
    for (const auto& f : unit.embedded) {
        put(f.path);
        const Digest d = hash_bytes(f.bytes);
        hasher.update(d.data(), d.size());
    }
    hasher.update(std::to_string(unit.module.condition_inputs.size()) + '\n');
    for (const auto& cond : unit.module.condition_inputs) {
        put(cond);
    }
    put(imported_symbol_identities(program, index, false));
    return hasher.digest();
}

bool receiver_views_equal_entries(const ReceiverView& a, const ReceiverView& b) {
    if (a.active != b.active || a.entries.size() != b.entries.size()) {
        return false;
    }
    for (size_t i = 0; i < a.entries.size(); ++i) {
        if (a.entries[i].exclusive != b.entries[i].exclusive ||
            a.entries[i].field_indices != b.entries[i].field_indices) {
            return false;
        }
    }
    return true;
}

std::vector<SummaryReceiverView> collect_unit_inferred_views(const Unit& unit) {
    std::vector<SummaryReceiverView> out;
    for (size_t i = 0; i < unit.module.functions.size(); ++i) {
        const auto& f = unit.module.functions[i];
        if (f.inferred_receiver_view.active && !f.link_name.empty()) {
            out.push_back({static_cast<uint32_t>(i), false, f.link_name, f.inferred_receiver_view});
        }
    }
    for (size_t i = 0; i < unit.module.synthesized_methods.size(); ++i) {
        const auto& fp = unit.module.synthesized_methods[i];
        if (fp && fp->inferred_receiver_view.active && !fp->link_name.empty()) {
            out.push_back(
                {static_cast<uint32_t>(i), true, fp->link_name, fp->inferred_receiver_view});
        }
    }
    return out;
}

void refresh_unit_surface_state(BodySummaries& summaries, const Program& program, size_t u) {
    if (u >= program.units.size() || !program.units[u]) {
        return;
    }
    const Digest skey = unit_surface_key(program, u);
    const std::string raw_skey = digest_bytes(skey);
    summaries.unit_by_skey[raw_skey] = u;
    summaries.current_surface_states[raw_skey] = {unit_split_surface_hash(program, u),
                                                  unit_has_replace_bit(program, u)};
    const Digest self_key = unit_self_ctx_key(summaries.secret, *program.units[u]);
    const Digest self_val = unit_self_inputs_val(program, u);
    summaries.current_surface_states[digest_bytes(self_key)] = {
        SplitSurfaceHash{self_val, {}, {}, {}}, false};
}
} // namespace

void BodySummaries::begin(const Program& program) {
    observations.clear();
    if (trace) {
        observations.resize(program.units.size());
    }
    used.assign(program.units.size(), nullptr);
    predict.assign(program.units.size(), Digest{});
    std_predict.assign(program.units.size(), Digest{});
    used_std.assign(program.units.size(), 0);
    tainted.assign(program.units.size(), 0);
    recorded.assign(program.units.size(), {});
    recorded_keys.assign(program.units.size(), {});
    recorded_surface_deps.assign(program.units.size(), {});
    replayed_instance_calls.assign(program.units.size(), {});
    replayed_fn_instance_calls.clear();
    pending_effects.clear();
    current_plain_fn.clear();
    recording_plain = false;
    replaying_effects = false;
    capture_failed = false;
    effect_scope_depth = 0;
    scope_entry_reg = 0;
    scope_reg_delta = 0;
    skipped_units = 0;
    std_skipped_units = 0;
    split_surface_cutoffs = 0;
    split_surface_invalidations = 0;
    lazy_parsed = 0;
    taken.clear();
    std_taken.clear();
    unit_by_skey.clear();
    current_surface_states.clear();
}

const Digest& BodySummaries::source_key(const Source& source) const {
    {
        const std::lock_guard guard(source_keys_lock);
        const auto found = source_keys.find(&source);
        if (found != source_keys.end()) {
            return found->second;
        }
    }
    // Hashed outside the lock (the whole text): prefetch workers hash their files in parallel.
    // Node-based map: the returned reference survives later inserts.
    const Digest key = summary_source_key(secret, context, source);
    const std::lock_guard guard(source_keys_lock);
    return source_keys.emplace(&source, key).first->second;
}

const Digest& BodySummaries::std_source_key(const Source& source) const {
    {
        const std::lock_guard guard(source_keys_lock);
        const auto found = std_source_keys.find(&source);
        if (found != std_source_keys.end()) {
            return found->second;
        }
    }
    const Digest key = summary_source_key(secret, std_context, source);
    const std::lock_guard guard(source_keys_lock);
    return std_source_keys.emplace(&source, key).first->second;
}

void BodySummaries::forget(const Source& source) const {
    const std::lock_guard guard(source_keys_lock);
    source_keys.erase(&source);
    std_source_keys.erase(&source);
}

void BodySummaries::clear_source_keys() const {
    const std::lock_guard guard(source_keys_lock);
    source_keys.clear();
    std_source_keys.clear();
}

std::vector<Span> BodySummaries::skips(const Source& source) const {
    std::vector<Span> spans;
    if (!read || (by_source.empty() && std_by_source.empty())) {
        return spans;
    }
    const UnitSummary* matched = nullptr;
    if (!by_source.empty()) {
        const auto found = by_source.find(digest_bytes(source_key(source)));
        if (found != by_source.end()) {
            matched = found->second;
        }
    }
    if (!matched && !std_by_source.empty() && !std_context.empty()) {
        const auto found = std_by_source.find(digest_bytes(std_source_key(source)));
        if (found != std_by_source.end()) {
            matched = found->second;
        }
    }
    if (!matched) {
        return spans;
    }
    for (const auto& f : matched->functions) {
        if (f.body_end != 0) {
            spans.push_back({f.body_start, f.body_end});
        }
    }
    // Function order need not be source order; overlapping or out-of-file spans make the
    // loader's LexSkipping refuse them (a full parse follows).
    std::sort(spans.begin(), spans.end(),
              [](const Span& a, const Span& b) { return a.start < b.start; });
    return spans;
}

bool BodySummaries::commit_pending_effects(std::size_t index) {
    if (index >= recorded.size() || index >= recorded_keys.size()) {
        pending_effects.clear();
        return false;
    }
    auto& out = recorded[index];
    auto& keys = recorded_keys[index];
    for (auto& fx : pending_effects) {
        if (!ValidateRecordedEffect(fx)) {
            pending_effects.clear();
            return false;
        }
        std::string key;
        key.reserve(fx.primary.size() + fx.member.size() + 32);
        key.push_back(static_cast<char>(fx.kind));
        key += ':';
        key += std::to_string(fx.primary.size()) + ':' + fx.primary;
        key += std::to_string(fx.member.size()) + ':' + fx.member;
        key += std::to_string(fx.args.size()) + ':';
        for (const auto& arg : fx.args) {
            key += std::to_string(arg.size()) + ':' + arg;
        }
        if (!keys.insert(std::move(key)).second) {
            continue;
        }
        if (out.size() >= kSummaryEffectLimit) {
            pending_effects.clear();
            return false;
        }
        out.push_back(std::move(fx));
    }
    pending_effects.clear();
    return true;
}

void BodySummaries::enter_unit(Program& program, std::size_t index) {
    current = index;
    if (index < used.size()) {
        take_summary(program, index);
    }
    if (index >= program.units.size()) {
        return;
    }
    // Every lazy body the taken summary (if any) does not skip runs after all (a4b: a skipped
    // unit's copied functions too). They parsed alone when recorded, from the same bytes; a
    // refusal now means the summary lied (or the parser changed under one compiler identity):
    // rerun with summaries off.
    auto& unit = *program.units[index];
    AstArenaScope arena_scope(ensure_arena(unit.module).get());
    for (auto& f : unit.module.functions) {
        if (f.lazy_body.end == 0 || f.summary_skipped) {
            continue;
        }
        if (!ParseLazyBody(*unit.source, f)) {
            throw SummaryStale();
        }
        ++lazy_parsed;
    }
}

void BodySummaries::take_summary(Program& program, std::size_t index) {
    auto* observed = trace ? &observations[index] : nullptr;
    if (observed) {
        observed->lookup = miss;
    }
    const std::string unit_digest = unit_input_digest(program, index);
    {
        Hasher hasher(secret);
        hasher.update("crux-summary-predict-1\n");
        hasher.update(std::to_string(context.size()) + "\n").update(context);
        hasher.update(unit_digest);
        predict[index] = hasher.digest();
    }
    const bool is_std = index < program.units.size() && program.units[index]->shipped_std;
    if (is_std && !std_context.empty()) {
        Hasher hasher(secret);
        hasher.update("crux-summary-predict-1\n");
        hasher.update(std::to_string(std_context.size()) + "\n").update(std_context);
        hasher.update(unit_digest);
        std_predict[index] = hasher.digest();
    }
    if (!read) {
        return;
    }
    bool last_surface_miss = false;
    auto try_apply = [&](const UnitSummary* candidate,
                         const std::unordered_set<std::string>& taken_set, bool from_std) -> bool {
        last_surface_miss = false;
        if (!candidate) {
            return false;
        }
        auto& functions = program.units[index]->module.functions;
        const auto& candidate_fns = candidate->functions;
        for (const auto& r : candidate_fns) {
            if (r.index >= functions.size()) {
                if (observed) {
                    observed->lookup = "function_mismatch";
                }
                return false;
            }
            const auto& f = functions[r.index];
            if (!summary_plain_function(f) || r.name != f.link_name ||
                (!r.replaces.empty() && r.replaces.size() != f.parameters.size())) {
                if (observed) {
                    observed->lookup = "function_mismatch";
                }
                return false;
            }
        }
        for (const auto& dep : candidate->deps) {
            if (!taken_set.contains(digest_bytes(dep))) {
                if (observed) {
                    observed->lookup = "dependency_miss";
                }
                return false;
            }
        }
        if (!candidate->surface_deps.empty() &&
            !surface_deps_satisfied(*candidate, current_surface_states)) {
            last_surface_miss = true;
            if (observed) {
                observed->lookup = "surface_miss";
            }
            return false;
        }
        if (candidate->effects.size() > kSummaryEffectLimit ||
            (!candidate->effects.empty() && !replay_effect)) {
            throw SummaryStale{};
        }
        replaying_effects = true;
        try {
            for (const auto& fx : candidate->effects) {
                if (!ValidateRecordedEffect(fx) || !replay_effect(fx)) {
                    throw SummaryStale{};
                }
            }
        } catch (...) {
            replaying_effects = false;
            throw;
        }
        replaying_effects = false;
        if (index < recorded.size()) {
            recorded[index] = candidate->effects;
        }
        if (index < recorded_surface_deps.size()) {
            recorded_surface_deps[index] = candidate->surface_deps;
        }
        for (const auto& sd : candidate->surface_deps) {
            if (const auto sit = unit_by_skey.find(digest_bytes(sd.unit_key));
                sit != unit_by_skey.end()) {
                record_consumed_surface(program, index, sit->second, sd.consumed_mask);
            }
        }
        used[index] = candidate;
        if (observed) {
            observed->lookup = from_std ? "std_hit" : "local_hit";
        }
        ++skipped_units;
        if (from_std) {
            used_std[index] = 1;
            ++std_skipped_units;
        }
        taken.insert(digest_bytes(predict[index]));
        if (is_std && !std_context.empty()) {
            std_taken.insert(digest_bytes(std_predict[index]));
        }
        for (const auto& r : candidate_fns) {
            functions[r.index].summary_skipped = true;
        }
        return true;
    };
    auto refresh_surface_states = [&](const UnitSummary& candidate) {
        // Unit identities are stable during the body pass. Surface values can still
        // change, so reread each candidate's dependencies before testing its masks.
        if (unit_by_skey.empty()) {
            unit_by_skey.reserve(program.units.size());
            for (size_t u = 0; u < program.units.size(); ++u) {
                unit_by_skey[digest_bytes(unit_surface_key(program, u))] = u;
            }
        }
        const Digest self_key = unit_self_ctx_key(secret, *program.units[index]);
        const Digest self_val = unit_self_inputs_val(program, index);
        current_surface_states[digest_bytes(self_key)] = {SplitSurfaceHash{self_val, {}, {}, {}},
                                                          false};
        for (const auto& sd : candidate.surface_deps) {
            const auto it = unit_by_skey.find(digest_bytes(sd.unit_key));
            if (it != unit_by_skey.end() && it->second != index) {
                refresh_unit_surface_state(*this, program, it->second);
            }
        }
    };
    auto any_upstream_facet_changed = [&](const UnitSummary& s) -> bool {
        for (const auto& sd : s.surface_deps) {
            const std::string key = digest_bytes(sd.unit_key);
            if (!unit_by_skey.contains(key)) {
                continue;
            }
            const auto it = current_surface_states.find(key);
            if (it != current_surface_states.end() &&
                (sd.replace_bit != it->second.second ||
                 split_surface_changed_mask(sd.surface, it->second.first) != 0)) {
                return true;
            }
        }
        return false;
    };
    if (const auto found = by_predict.find(digest_bytes(predict[index]));
        found != by_predict.end()) {
        if (found->second && !found->second->surface_deps.empty()) {
            refresh_surface_states(*found->second);
        }
        if (try_apply(found->second, taken, false)) {
            if (found->second && any_upstream_facet_changed(*found->second)) {
                ++split_surface_cutoffs;
            }
            return;
        }
    }
    if (!by_source.empty() && index < program.units.size() && program.units[index]->source) {
        if (const auto found =
                by_source.find(digest_bytes(source_key(*program.units[index]->source)));
            found != by_source.end() && found->second && !found->second->surface_deps.empty()) {
            refresh_surface_states(*found->second);
            if (try_apply(found->second, taken, false)) {
                ++split_surface_cutoffs;
                return;
            }
            if (last_surface_miss) {
                ++split_surface_invalidations;
            }
        }
    }
    if (is_std && !std_context.empty() && !std_by_predict.empty()) {
        if (const auto found = std_by_predict.find(digest_bytes(std_predict[index]));
            found != std_by_predict.end()) {
            if (found->second && !found->second->surface_deps.empty()) {
                refresh_surface_states(*found->second);
            }
            (void)try_apply(found->second, std_taken, true);
        }
    }
}

void apply_summary_bits(Program& program) {
    auto* summaries = program.body_summaries;
    if (!summaries) {
        return;
    }
    for (size_t index = 0; index < program.units.size(); ++index) {
        if (!summaries->skips(index)) {
            continue;
        }
        auto& functions = program.units[index]->module.functions;
        for (const auto& recorded : summaries->used[index]->functions) {
            auto& f = functions[recorded.index];
            f.replaces_parameters = recorded.replaces;
            if (f.replaces_parameters.empty()) {
                f.replaces_parameters.assign(f.parameters.size(), false);
            }
            f.replacement_spans.assign(f.parameters.size(), Span{});
            f.replacement_calls.clear();
        }
        auto& synth = program.units[index]->module.synthesized_methods;
        for (const auto& iv : summaries->used[index]->inferred_views) {
            if (!iv.is_synthesized && iv.fn_index < functions.size() &&
                (iv.link_name.empty() || functions[iv.fn_index].link_name == iv.link_name)) {
                functions[iv.fn_index].inferred_receiver_view = iv.view;
            } else if (iv.is_synthesized && iv.fn_index < synth.size() && synth[iv.fn_index] &&
                       (iv.link_name.empty() || synth[iv.fn_index]->link_name == iv.link_name)) {
                synth[iv.fn_index]->inferred_receiver_view = iv.view;
            }
        }
    }
}

void verify_post_borrow_surfaces(const Program& program) {
    auto* summaries = program.body_summaries;
    if (!summaries || summaries->skipped_units == 0) {
        return;
    }
    for (size_t u = 0; u < program.units.size(); ++u) {
        refresh_unit_surface_state(*summaries, program, u);
    }
    std::vector<const Unit*> skipped_units;
    for (size_t u = 0; u < program.units.size(); ++u) {
        if (!summaries->skips(u)) {
            continue;
        }
        skipped_units.push_back(program.units[u].get());
        const auto* used = summaries->used[u];
        if (used && !used->surface_deps.empty() &&
            !surface_deps_satisfied(*used, summaries->current_surface_states)) {
            throw SummaryStale{};
        }
    }
    auto has_skipped_peer = [&](const Unit& unit) {
        return std::ranges::any_of(skipped_units, [&](const Unit* skipped) {
            return skipped && same_package(*skipped, unit);
        });
    };
    // Index loaded summaries by their path-stable `unit_self_ctx_key` stored in `surface_deps`
    // so adding, deleting, or reordering functions never hides an inferred view change.
    std::unordered_map<std::string, const UnitSummary*> loaded_by_self_key;
    for (const auto& prev_u : summaries->loaded.units) {
        for (const auto& sd : prev_u.surface_deps) {
            loaded_by_self_key.try_emplace(digest_bytes(sd.unit_key), &prev_u);
        }
    }
    for (size_t u = 0; u < program.units.size(); ++u) {
        if (summaries->skips(u) || !program.units[u] || program.units[u]->shipped_std ||
            program.units[u]->snapshot_hydrated || !program.units[u]->source ||
            !has_skipped_peer(*program.units[u])) {
            continue;
        }
        const auto& unit = *program.units[u];
        const Digest self_key = unit_self_ctx_key(summaries->secret, unit);
        const auto prev_it = loaded_by_self_key.find(digest_bytes(self_key));
        if (prev_it == loaded_by_self_key.end() || !prev_it->second) {
            auto has_receiver_method = [](const Function& f) {
                return f.receiver || f.inferred_receiver_view.active ||
                       (!f.parameters.empty() && f.parameters[0].name == "self");
            };
            for (const auto& f : unit.module.functions) {
                if (has_receiver_method(f)) {
                    throw SummaryStale{};
                }
            }
            for (const auto& fp : unit.module.synthesized_methods) {
                if (fp && has_receiver_method(*fp)) {
                    throw SummaryStale{};
                }
            }
            continue;
        }
        const auto& prev_u = *prev_it->second;
        auto make_key = [](bool synth, std::string_view link_name) {
            std::string k;
            k.reserve(link_name.size() + 2);
            k.push_back(synth ? '1' : '0');
            k.push_back(':');
            k.append(link_name);
            return k;
        };
        std::unordered_map<std::string, ReceiverView> prev_map;
        for (const auto& iv : prev_u.inferred_views) {
            if (!iv.link_name.empty()) {
                prev_map.emplace(make_key(iv.is_synthesized, iv.link_name), iv.view);
            }
        }
        std::unordered_set<std::string> matched_prev;
        const ReceiverView empty_rv{};
        for (const auto& f : unit.module.functions) {
            const std::string k = make_key(false, f.link_name);
            const auto it = prev_map.find(k);
            if (it != prev_map.end()) {
                matched_prev.insert(k);
            }
            const ReceiverView& old_rv = (it != prev_map.end()) ? it->second : empty_rv;
            if (!receiver_views_equal_entries(f.inferred_receiver_view, old_rv)) {
                throw SummaryStale{};
            }
        }
        for (const auto& fp : unit.module.synthesized_methods) {
            if (!fp) {
                continue;
            }
            const std::string k = make_key(true, fp->link_name);
            const auto it = prev_map.find(k);
            if (it != prev_map.end()) {
                matched_prev.insert(k);
            }
            const ReceiverView& old_rv = (it != prev_map.end()) ? it->second : empty_rv;
            if (!receiver_views_equal_entries(fp->inferred_receiver_view, old_rv)) {
                throw SummaryStale{};
            }
        }
        if (matched_prev.size() != prev_map.size()) {
            throw SummaryStale{};
        }
    }
}

SummaryCopies summary_copies(const Program& program, const Partition& cgus,
                             const std::vector<std::optional<std::vector<std::string>>>& callees) {
    SummaryCopies copies;
    copies.deps.resize(program.units.size());
    if (!cgus.cross_unit_inline) {
        return copies;
    }
    for (size_t i = 0; i < callees.size() && i < cgus.cgus.size(); ++i) {
        if (!callees[i]) {
            continue;
        }
        const size_t unit = cgus.cgus[i].unit;
        for (const auto& entry : *callees[i]) {
            const auto [name, loop_hot] = decode_cross_unit_callee(entry);
            const auto found = cgus.functions.find(name);
            if (found == cgus.functions.end()) {
                continue;
            }
            const auto from = copied_from(cgus, *found->second, loop_hot, 0);
            if (!from || *from == unit || *from >= copies.deps.size()) {
                continue;
            }
            copies.copied.push_back(found->second);
            if (unit < copies.deps.size()) {
                copies.deps[unit].push_back(*from);
            }
        }
    }
    for (auto& deps : copies.deps) {
        std::sort(deps.begin(), deps.end());
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    }
    std::sort(copies.copied.begin(), copies.copied.end(), std::less<>{});
    copies.copied.erase(std::unique(copies.copied.begin(), copies.copied.end()),
                        copies.copied.end());
    return copies;
}

bool SummaryCopies::has(const Function* f) const {
    return std::binary_search(copied.begin(), copied.end(), f, std::less<>{});
}

SummaryFile collect_summaries(const Program& program, const std::vector<std::string>& inputs,
                              const SummaryCopies* copies) {
    SummaryFile file;
    auto* summaries = program.body_summaries;
    if (!summaries || inputs.size() != program.units.size()) {
        return file;
    }
    std::unordered_map<std::string, size_t> s_to_idx;
    std::unordered_map<std::string, bool> seen, seen_source;
    for (size_t index = 0; index < program.units.size(); ++index) {
        auto* observed = summaries->trace ? &summaries->observations[index] : nullptr;
        const auto reject = [&](std::string_view reason) {
            if (observed) {
                observed->collection = reason;
            }
        };
        if (program.units[index]->snapshot_hydrated) {
            reject("snapshot");
            continue;
        }
        if (summaries->tainted[index]) {
            reject("tainted");
            continue;
        }
        if (inputs[index].size() != hash_size) {
            reject("invalid_input");
            continue;
        }
        if (!seen.emplace(digest_bytes(summaries->predict[index]), true).second) {
            reject("duplicate_prediction");
            continue;
        }
        UnitSummary unit;
        unit.predict = summaries->predict[index];
        std::copy(inputs[index].begin(), inputs[index].end(), unit.input.begin());
        unit.source = summaries->source_key(*program.units[index]->source);
        if (!seen_source.emplace(digest_bytes(unit.source), true).second) {
            reject("duplicate_source");
            continue;
        }
        const auto& functions = program.units[index]->module.functions;
        if (functions.size() > summary_function_limit || file.units.size() >= summary_unit_limit) {
            reject("limit");
            continue;
        }
        bool fits = true;
        for (size_t i = 0; i < functions.size(); ++i) {
            const auto& f = functions[i];
            if (const auto reason = summary_exclusion(f); !reason.empty()) {
                if (observed) {
                    ++observed->excluded[reason];
                }
                continue;
            }
            // a4b: another CGU lowered a copy of this body; the next build checks it again.
            if (copies && copies->has(&f)) {
                if (observed) {
                    ++observed->excluded["copied"];
                }
                continue;
            }
            // A record the parser would refuse would refuse the whole file: leave the unit out.
            if (f.parameters.size() > summary_parameter_limit ||
                f.link_name.size() > summary_name_limit ||
                f.link_name.find('\n') != std::string::npos) {
                fits = false;
                reject("limit");
                break;
            }
            SummaryFunction function;
            function.index = static_cast<uint32_t>(i);
            function.name = f.link_name;
            if (std::find(f.replaces_parameters.begin(), f.replaces_parameters.end(), true) !=
                f.replaces_parameters.end()) {
                function.replaces = f.replaces_parameters;
            }
            // Slice 2: a body still lazy keeps its span; a parsed one records its span when it
            // parses alone exactly as in the file (Function::body_portable).
            Span body{};
            if (f.lazy_body.end != 0) {
                body = f.lazy_body;
            } else if (f.body_portable && f.body) {
                body = f.body->span;
            }
            if (body.start < body.end && body.end <= summary_offset_limit) {
                function.body_start = static_cast<uint32_t>(body.start);
                function.body_end = static_cast<uint32_t>(body.end);
            }
            unit.functions.push_back(std::move(function));
        }
        if (copies && index < copies->deps.size()) {
            for (const size_t dep : copies->deps[index]) {
                if (dep < summaries->predict.size()) {
                    unit.deps.push_back(summaries->predict[dep]);
                }
            }
            std::sort(unit.deps.begin(), unit.deps.end());
            unit.deps.erase(std::unique(unit.deps.begin(), unit.deps.end()), unit.deps.end());
        }
        if (index < summaries->recorded.size()) {
            const auto& fx = summaries->recorded[index];
            if (fx.size() > kSummaryEffectLimit ||
                !std::all_of(fx.begin(), fx.end(), ValidateRecordedEffect)) {
                fits = false;
                reject("limit");
            } else {
                unit.effects = fx;
            }
        }
        if (fits) {
            if (summaries->skips(index) && index < summaries->recorded_surface_deps.size() &&
                !summaries->recorded_surface_deps[index].empty()) {
                unit.surface_deps = summaries->recorded_surface_deps[index];
                // Refresh upstream split surfaces/replace_bits in case non-skipped upstream had
                // non-invalidating edits (e.g. non-inline fn body edit).
                if (s_to_idx.empty()) {
                    s_to_idx.reserve(program.units.size());
                    for (size_t u = 0; u < program.units.size(); ++u) {
                        s_to_idx.emplace(digest_bytes(unit_surface_key(program, u)), u);
                    }
                }
                const Digest self_key = unit_self_ctx_key(summaries->secret, *program.units[index]);
                for (auto& sd : unit.surface_deps) {
                    if (DigestEqual(sd.unit_key, self_key)) {
                        sd.surface = {unit_self_inputs_val(program, index), {}, {}, {}};
                    } else if (const auto it = s_to_idx.find(digest_bytes(sd.unit_key));
                               it != s_to_idx.end()) {
                        sd.surface = unit_split_surface_hash(program, it->second);
                        sd.replace_bit = unit_has_replace_bit(program, it->second);
                    }
                }
            } else if (!program.units[index]->shipped_std) {
                if (index < program.consumed_surfaces.size()) {
                    unit.surface_deps.reserve(program.consumed_surfaces[index].size() + 1);
                    for (const auto& [imp, mask] : program.consumed_surfaces[index]) {
                        if (imp == index || imp >= program.units.size() ||
                            !valid_surface_mask(mask)) {
                            continue;
                        }
                        SurfaceDependency sd;
                        sd.unit_key = unit_surface_key(program, imp);
                        sd.consumed_mask = mask;
                        sd.replace_bit = unit_has_replace_bit(program, imp);
                        sd.surface = unit_split_surface_hash(program, imp);
                        if (!DigestEqual(sd.unit_key, unit.predict)) {
                            unit.surface_deps.push_back(sd);
                        }
                    }
                }
                SurfaceDependency self_sd;
                self_sd.unit_key = unit_self_ctx_key(summaries->secret, *program.units[index]);
                self_sd.consumed_mask = surface_facet_mask(SurfaceFacet::Decl);
                self_sd.replace_bit = false;
                self_sd.surface = {unit_self_inputs_val(program, index), {}, {}, {}};
                if (!DigestEqual(self_sd.unit_key, unit.predict)) {
                    unit.surface_deps.push_back(self_sd);
                }
                std::sort(unit.surface_deps.begin(), unit.surface_deps.end(),
                          [](const SurfaceDependency& a, const SurfaceDependency& b) {
                              return a.unit_key < b.unit_key;
                          });
            }
            if (unit.surface_deps.size() > summary_unit_limit) {
                fits = false;
                reject("limit");
            }
        }
        if (fits) {
            unit.inferred_views = collect_unit_inferred_views(*program.units[index]);
            file.units.push_back(std::move(unit));
        }
    }
    return file;
}
} // namespace crux
