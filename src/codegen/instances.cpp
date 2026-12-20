#include "partition/instance_plan.h"
#include "partition/instance_memo.h"
#include "partition/partition.h"
#include "partition/reachability.h"

#include "associated_projection.hpp"
#include "base/concurrency/worker_limits.h"
#include "base/concurrency/worker_pool.h"
#include "base/depth_limits.h"
#include "base/string_hash.h"
#include "partition/memo.h"
#include "const_eval.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/recovery.h"
#include "ir/data_layout.h"
#include "language/builtin_roles.h"
#include "language/lang_items.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/borrow_traits.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/link_name.h"
#include "model/program.h"
#include "model/statement_queries.h"
#include "model/storage_layout.h"
#include "model/store_plan.h"
#include "model/type.h"
#include "model/type_encoding.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "partition/instance_shards.h"
#include "partition/instance_queries.h"
#include "partition/instance_recheck.h"
#include "partition/instance_walk.h"
#include "partition/instantiator.h"
#include "platform/environment.h"
#include "sema/associated_types.h"
#include "sema/instance_types.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/source_file.h"
#include "source/span.h"
#include "support/fingerprint.h"
#include "partition/instance_counters.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux {
bool MaterializePartitionMemo(Program& program, const PartitionMemo& memo,
                                Partition& result, InstanceCounters counters) {
    const size_t n_units = program.units.size();
    if (memo.unit_placements.size() != n_units || memo.instances_owned != result.instances_owned ||
        memo.cross_unit_inline != result.cross_unit_inline) {
        return false;
    }

    std::unordered_map<std::string_view, std::pair<size_t, const Function*>> tmpl_by_link;
    tmpl_by_link.reserve(memo.instances.size() + 16);
    std::vector<uint8_t> tmpl_unit_indexed(n_units, 0);
    auto get_tmpl = [&](size_t u, std::string_view link_name) -> const Function* {
        if (u >= n_units) {
            return nullptr;
        }
        if (!tmpl_unit_indexed[u]) {
            tmpl_unit_indexed[u] = 1;
            const auto& mod = program.units[u]->module;
            for (const auto& f : mod.functions) {
                if (!f.generics.empty()) {
                    tmpl_by_link.emplace(f.link_name, std::pair{u, &f});
                }
            }
            for (const auto& fp : mod.synthesized_methods) {
                if (!fp->generics.empty()) {
                    tmpl_by_link.emplace(fp->link_name, std::pair{u, fp.get()});
                    if (fp->async_poll) {
                        tmpl_by_link.emplace(fp->async_poll->link_name,
                                             std::pair{u, fp->async_poll});
                    }
                }
            }
        }
        const auto it = tmpl_by_link.find(link_name);
        return (it != tmpl_by_link.end() && it->second.first == u) ? it->second.second : nullptr;
    };

    for (const auto& name : memo.exported_fns) {
        const auto fit = result.functions.find(name);
        if (fit == result.functions.end()) {
            return false;
        }
        result.exported.insert(fit->second);
    }

    result.reached_extern_functions.reserve(memo.reached_extern_functions.size());
    for (const auto& ref : memo.reached_extern_functions) {
        if (ref.unit >= n_units) {
            return false;
        }
        const Function* found = nullptr;
        for (const auto& f : program.units[ref.unit]->module.functions) {
            if (f.c_abi == Function::CAbi::Extern && f.link_name == ref.link_name) {
                found = &f;
                break;
            }
        }
        if (!found) {
            return false;
        }
        result.reached_extern_functions.emplace_back(ref.unit, found);
    }

    result.reached_extern_globals.reserve(memo.reached_extern_globals.size());
    for (const auto& ref : memo.reached_extern_globals) {
        if (ref.unit >= n_units) {
            return false;
        }
        const GlobalDeclaration* found = nullptr;
        for (const auto& g : program.units[ref.unit]->module.globals) {
            if (g.c_extern && (g.link_name.empty() ? g.name : g.link_name) == ref.link_name) {
                found = &g;
                break;
            }
        }
        if (!found) {
            return false;
        }
        result.reached_extern_globals.emplace_back(ref.unit, found);
    }

    bool materialized = false;
    auto run_materialize = [&] {
        AstArenaScope arena_scope(ensure_arena(result).get());
        Instantiator instantiator(program, result, counters,
                                  Instantiator::Mode::kReplay);
        for (const auto& inst : memo.instances) {
            if (inst.is_async_poll) {
                instantiator.SetHasGenericFrames(true);
                break;
            }
        }

        for (const auto& ref : memo.const_for_fns) {
            if (ref.unit >= n_units) {
                return;
            }
            const auto fit = result.functions.find(ref.link_name);
            if (fit == result.functions.end() || !fit->second->body) {
                return;
            }
            const Function* orig = fit->second;
            const Function* exp = instantiator.ExpandConcrete(*orig, ref.unit);
            if (result.exported.contains(orig)) {
                result.exported.insert(exp);
            }
            result.functions[exp->link_name] = exp;
            if (result.cross_unit_inline) {
                result.function_units.emplace(exp, ref.unit);
            }
        }

        const bool trace_mat = EnvironmentValue("AGNI_INTERNAL_TRACE_PARTITION_MEMO") == "1";
        const size_t k = memo.instances.size();
        const auto mt0 =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        result.instances.reserve(k);
        result.instance_units.reserve(k);
        result.instance_layout_types.resize(k);
        struct BodyJob {
            size_t idx = 0;
            const Function* tmpl = nullptr;
            std::vector<Type> args;
            size_t unit = 0;
            std::string_view link_name;
            int next_sym = 0;
        };
        std::vector<BodyJob> parallel_jobs;
        std::vector<BodyJob> serial_jobs;
        parallel_jobs.reserve(k);
        struct TmplMeta {
            int next_sym = 0;
            bool safe = false;
            std::vector<Instantiator::ParamWarmSpec> param_types;
        };
        auto analyze_tmpl = [&](const Function& tmpl) -> TmplMeta {
            TmplMeta meta;
            meta.next_sym = MaxSymbolInFn(tmpl) + 1;
            if (!tmpl.body) {
                return meta;
            }
            std::unordered_set<std::string_view> seen_types;
            auto record_type = [&](const auto& self, const Type& t) -> void {
                if (((t.traits && t.traits->parametric) || t.form == Type::Result) &&
                    !t.name.empty() && seen_types.insert(t.name.str()).second) {
                    Instantiator::ParamWarmSpec spec{&t, nullptr, -1};
                    if (t.traits && t.traits->parametric) {
                        const void* owner_decl = nullptr;
                        const std::vector<Type>* inst_args = nullptr;
                        if (const Structure* st = instantiator.FindStructure(t.name);
                            st && st->instance_of) {
                            owner_decl = st->instance_of;
                            inst_args = &st->instance_args;
                        } else if (const Enumeration* en = instantiator.FindEnumeration(t.name);
                                   en && en->instance_of) {
                            owner_decl = en->instance_of;
                            inst_args = &en->instance_args;
                        }
                        if (owner_decl && inst_args && inst_args->size() == 1 &&
                            (*inst_args)[0].form == Type::Parameter) {
                            for (size_t gi = 0; gi < tmpl.generics.size(); ++gi) {
                                if (tmpl.generics[gi].name == (*inst_args)[0].name) {
                                    spec.owner_decl = owner_decl;
                                    spec.single_arg_idx = static_cast<int>(gi);
                                    break;
                                }
                            }
                        }
                    }
                    meta.param_types.push_back(spec);
                }
                if (t.element) {
                    self(self, *t.element);
                }
                if (t.error) {
                    self(self, *t.error);
                }
                if (t.params) {
                    for (const auto& p : *t.params) {
                        self(self, p);
                    }
                }
            };
            record_type(record_type, tmpl.result);
            for (const auto& p : tmpl.parameters) {
                record_type(record_type, p.type);
            }
            bool safe = true;
            std::function<void(const Expr&)> inspect_e;
            std::function<void(const Stmt&)> inspect_s;
            inspect_e = [&](const Expr& e) {
                if (e.kind == Expr::Boolean && e.link_name == deferred_static_assert_mark) {
                    safe = false;
                }
                record_type(record_type, e.type);
                record_type(record_type, e.cast_type);
                for (const auto& a : e.args) {
                    if (a) {
                        inspect_e(*a);
                    }
                }
                for (const auto& arm : e.arms) {
                    if (arm) {
                        if (arm->guard) {
                            inspect_e(*arm->guard);
                        }
                        if (arm->expr) {
                            inspect_e(*arm->expr);
                        }
                        if (arm->body) {
                            inspect_s(*arm->body);
                        }
                    }
                }
            };
            inspect_s = [&](const Stmt& st) {
                if (st.kind == Stmt::ConstFor) {
                    safe = false;
                }
                record_type(record_type, st.type);
                if (st.destructure) {
                    record_type(record_type, st.destructure->type);
                }
                if (st.init) {
                    inspect_s(*st.init);
                }
                if (st.condition) {
                    inspect_e(*st.condition);
                }
                if (st.place) {
                    inspect_e(*st.place);
                }
                if (st.expr) {
                    inspect_e(*st.expr);
                }
                if (st.increment) {
                    inspect_s(*st.increment);
                }
                for (const auto& ch : st.statements) {
                    if (ch) {
                        inspect_s(*ch);
                    }
                }
                if (st.body) {
                    inspect_s(*st.body);
                }
                if (st.otherwise) {
                    inspect_s(*st.otherwise);
                }
            };
            inspect_s(*tmpl.body);
            meta.safe = safe;
            return meta;
        };
        std::unordered_map<const Function*, TmplMeta> tmpl_meta;
        auto get_tmpl_meta = [&](const Function& tmpl) -> const TmplMeta& {
            if (const auto it = tmpl_meta.find(&tmpl); it != tmpl_meta.end()) {
                return it->second;
            }
            return tmpl_meta.emplace(&tmpl, analyze_tmpl(tmpl)).first->second;
        };
        std::unordered_map<const void*, std::unordered_set<std::string_view>> warmed_single;
        std::unordered_map<std::string_view, Type> decoded_arg_cache;

        size_t user_work = 0, std_work = 0;
        double decode_ms = 0.0, create_ms = 0.0;
        for (size_t i = 0; i < k; ++i) {
            const auto& spec = memo.instances[i];
            if (spec.unit >= n_units) {
                return;
            }
            result.instance_layout_types[i] = spec.layout_types;
            if (spec.is_async_poll) {
                if (result.instances.size() <= i || !result.instances[i] ||
                    result.instances[i]->link_name != spec.link_name) {
                    return;
                }
                continue;
            }
            const auto dt0 = trace_mat ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
            const Function* tmpl = get_tmpl(spec.unit, spec.template_link_name);
            if (!tmpl || tmpl->generics.size() != spec.encoded_args.size()) {
                return;
            }
            std::vector<Type> args;
            args.reserve(spec.encoded_args.size());
            for (const auto& enc : spec.encoded_args) {
                if (const auto cit = decoded_arg_cache.find(enc); cit != decoded_arg_cache.end()) {
                    args.push_back(cit->second);
                    continue;
                }
                auto decoded = DecodeMemoType(program, enc);
                if (!decoded) {
                    return;
                }
                decoded_arg_cache.emplace(enc, *decoded);
                args.push_back(std::move(*decoded));
            }
            const auto dt1 = trace_mat ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
            if (tmpl->async_function) {
                const auto created =
                    instantiator.CreateMemoized(tmpl, std::move(args), spec.unit, spec.link_name);
                if (!created || *created != i) {
                    return;
                }
            } else {
                if (program.units[spec.unit]->shipped_std) {
                    ++std_work;
                } else {
                    ++user_work;
                }
                const auto& meta = get_tmpl_meta(*tmpl);
                if (meta.safe && !meta.param_types.empty()) {
                    instantiator.PrewarmMemoTypes(*tmpl, args, spec.unit, meta.param_types,
                                                  spec.encoded_args, warmed_single);
                }
                result.instances.push_back(nullptr);
                result.instance_units.push_back(spec.unit);
                auto& dst = meta.safe ? parallel_jobs : serial_jobs;
                dst.push_back({i, tmpl, std::move(args), spec.unit, spec.link_name, meta.next_sym});
            }
            const auto dt2 = trace_mat ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
            if (trace_mat) {
                decode_ms += std::chrono::duration<double, std::milli>(dt1 - dt0).count();
                create_ms += std::chrono::duration<double, std::milli>(dt2 - dt1).count();
            }
        }
        counters.RecordReplay(user_work, std_work);
        if (result.instances.size() != k) {
            return;
        }
        const auto mt1 =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        size_t par_workers = 0;
        if (!parallel_jobs.empty()) {
            const size_t max_w = std::max<size_t>(1, PhysicalCpus());
            const size_t by_size = std::max<size_t>(1, parallel_jobs.size() / 256);
            const size_t workers = parallel_jobs.size() < 256 ? 1 : std::min(max_w, by_size);
            par_workers = workers;
            if (workers == 1) {
                for (const auto& job : parallel_jobs) {
                    auto f =
                        instantiator.CreateMemoShell(*job.tmpl, job.args, job.unit, job.link_name);
                    instantiator.CloneMemoBody(*f, *job.tmpl, job.args, job.unit, job.next_sym);
                    result.instances[job.idx] = std::move(f);
                }
            } else {
                std::vector<std::shared_ptr<AstArena>> worker_arenas(workers);
                std::vector<std::unique_ptr<Instantiator>> worker_insts(workers);
                std::vector<uint8_t> needs_serial(parallel_jobs.size(), 0);
                std::vector<const char*> bail_why(parallel_jobs.size(), nullptr);
                const size_t total_jobs = parallel_jobs.size();
                const auto escaped = RunPool(workers, workers, [&](size_t w) {
                    const size_t lo = (total_jobs * w) / workers;
                    const size_t hi = (total_jobs * (w + 1)) / workers;
                    auto arena = std::make_shared<AstArena>();
                    AstArenaScope scope(arena.get());
                    auto w_inst = std::make_unique<Instantiator>(
                        program, result, InstanceCounters{},
                        Instantiator::Mode::kParallelReplay);
                    w_inst->SetHasGenericFrames(instantiator.GetHasGenericFrames());
                    for (size_t j = lo; j < hi; ++j) {
                        const auto& job = parallel_jobs[j];
                        try {
                            auto f = w_inst->CreateMemoShell(*job.tmpl, job.args, job.unit,
                                                             job.link_name);
                            w_inst->CloneMemoBody(*f, *job.tmpl, job.args, job.unit, job.next_sym);
                            result.instances[job.idx] = std::move(f);
                        } catch (const Instantiator::MemoNeedsSerial& ex) {
                            needs_serial[j] = 1;
                            bail_why[j] = ex.why;
                        }
                    }
                    worker_arenas[w] = std::move(arena);
                    worker_insts[w] = std::move(w_inst);
                    return true;
                });
                for (const auto& error : escaped) {
                    if (error) {
                        std::rethrow_exception(error);
                    }
                }
                for (size_t w = 0; w < workers; ++w) {
                    if (worker_arenas[w]) {
                        result.retained_arenas.push_back(std::move(worker_arenas[w]));
                    }
                    if (worker_insts[w]) {
                        instantiator.MergeStorage(*worker_insts[w]);
                    }
                }
                for (size_t j = 0; j < total_jobs; ++j) {
                    if (needs_serial[j]) {
                        serial_jobs.push_back(std::move(parallel_jobs[j]));
                    }
                }
                if (trace_mat) {
                    std::unordered_map<std::string_view, size_t> why_counts;
                    for (size_t j = 0; j < total_jobs; ++j) {
                        if (needs_serial[j] && bail_why[j]) {
                            ++why_counts[bail_why[j]];
                        }
                    }
                    for (const auto& [rw, rc] : why_counts) {
                        std::cerr << "  bail " << rw << "=" << rc << "\n";
                    }
                }
            }
        }
        const auto mt_par =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        for (const auto& job : serial_jobs) {
            auto f = instantiator.CreateMemoShell(*job.tmpl, job.args, job.unit, job.link_name);
            instantiator.CloneMemoBody(*f, *job.tmpl, job.args, job.unit, job.next_sym);
            result.instances[job.idx] = std::move(f);
        }
        const auto mt_ser =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        instantiator.FinishFrameLayouts();
        result.functions.reserve(result.functions.size() + result.instances.size());
        for (const auto& f : result.instances) {
            result.functions.emplace(f->link_name, f.get());
        }
        const auto mt2 =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (trace_mat) {
            create_ms += std::chrono::duration<double, std::milli>(mt2 - mt1).count();
        }

        if (result.cross_unit_inline) {
            result.unit_buckets.assign(n_units, 1);
            result.unit_origins.resize(n_units, CopyOrigin::kRoot);
            for (size_t u = 0; u < n_units; ++u) {
                const auto& unit = *program.units[u];
                result.unit_origins[u] = unit.shipped_std                        ? CopyOrigin::kStandard
                                         : same_package(unit, *program.units[0]) ? CopyOrigin::kRoot
                                                                                 : CopyOrigin::kDependency;
            }
            for (size_t i = 0; i < result.instances.size(); ++i) {
                result.function_units.emplace(result.instances[i].get(), result.instance_units[i]);
                result.instance_indices.emplace(result.instances[i].get(), i);
            }
        }

        result.cgus.reserve(memo.cgus.size());
        for (const auto& mc : memo.cgus) {
            if (n_units > 0 && mc.unit >= n_units) {
                return;
            }
            Cgu cgu;
            cgu.unit = mc.unit;
            cgu.bucket = mc.bucket;
            cgu.buckets = mc.buckets;
            cgu.entry = mc.entry;
            cgu.whole_program = mc.whole_program;
            cgu.statics = mc.statics;
            cgu.instances = mc.instances;
            cgu.std_instances = mc.std_instances;
            if (result.cross_unit_inline && !cgu.instances &&
                cgu.unit < result.unit_buckets.size()) {
                result.unit_buckets[cgu.unit] = std::max<size_t>(1, mc.buckets);
            }
            cgu.fns.reserve(mc.non_generic_fns.size() + mc.placed_instances.size());
            for (const auto& fn_ref : mc.non_generic_fns) {
                if (fn_ref.unit >= n_units) {
                    return;
                }
                const auto fit = result.functions.find(fn_ref.link_name);
                if (fit == result.functions.end()) {
                    return;
                }
                cgu.fns.push_back({fn_ref.unit, fit->second});
            }
            for (const uint32_t idx : mc.placed_instances) {
                if (idx >= result.instances.size()) {
                    return;
                }
                cgu.fns.push_back({result.instance_units[idx], result.instances[idx].get()});
            }
            cgu.providers.reserve(mc.providers.size());
            for (const uint32_t p : mc.providers) {
                if (p >= n_units) {
                    return;
                }
                cgu.providers.push_back(p);
            }
            cgu.generic_providers.reserve(mc.generic_providers.size());
            for (const auto& gp : mc.generic_providers) {
                const Function* tmpl = get_tmpl(gp.unit, gp.link_name);
                if (!tmpl) {
                    return;
                }
                cgu.generic_providers.emplace_back(gp.unit, tmpl);
            }
            cgu.layout_types = mc.layout_types;
            result.cgus.push_back(std::move(cgu));
        }

        result.instances_placed = static_cast<size_t>(memo.instances_placed);
        result.reachability_pruned = memo.reachability_pruned;
        result.instance_verdict_hits = result.instances.size();
        result.instance_verdict_misses = 0;
        const auto mt3 =
            trace_mat ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (trace_mat) {
            auto ms = [](auto a, auto b) {
                return std::chrono::duration<double, std::milli>(b - a).count();
            };
            std::cerr << "[partition-memo-mat] init=" << ms(mt0, mt0) << " decode=" << decode_ms
                      << " create=" << create_ms << " par_ms=" << ms(mt1, mt_par)
                      << " ser_ms=" << ms(mt_par, mt_ser) << " fn_map=" << ms(mt_ser, mt2)
                      << " cgus=" << ms(mt2, mt3) << " par=" << parallel_jobs.size()
                      << " ser=" << serial_jobs.size() << " workers=" << par_workers << "\n";
        }
        materialized = true;
    };

    if (program.units.empty()) {
        run_materialize();
    } else {
        with_merged_diagnostics(*program.units[0]->source, program.units, run_materialize);
    }
    return materialized;
}
} // namespace crux
