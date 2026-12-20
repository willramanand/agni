#include "borrow/engine.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/flow_state.h"
#include "borrow/places.h"
#include "borrow/work.h"
#include "diagnostic_render.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/program.h"
#include "model/type.h"
#include "sema/linear.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/identifier.h"

namespace crux::borrow_internal {

void BorrowChecker::result_paths(const Type& type, Projection prefix, Facts<Projection>& paths,
                  bool one_level) const {
    // Unbounded by count: every result path is a distinct Result inside one value, so the
    // paths are bounded by the value's storage (storage_limit), and the recursion depth by
    // the type nesting and aggregate nesting guards.
    if (!generic_results.tracks(type)) {
        return;
    }
    // An opaque parameter has one position for both kinds of duty.
    if (type.form == Type::Parameter) {
        paths.insert(prefix);
        return;
    }
    // DF.4a (spec 9 Linear): a linear root is itself one obligation (E0208), beside the
    // positions its fields hold; only a move of the whole value ends it.
    if (type.form == Type::Named && type.traits->linear_root) {
        paths.insert(prefix);
    }
    if (type.form == Type::Result) {
        paths.insert(prefix);
        auto success = prefix;
        success.insert(success.end(), {0, 0});
        descend(*type.element, std::move(success), paths, one_level);
        prefix.insert(prefix.end(), {1, 0});
        descend(*type.error, std::move(prefix), paths, one_level);
    } else if (type.form == Type::Optional) {
        prefix.push_back(optional_payload);
        descend(*type.element, std::move(prefix), paths, one_level);
    } else if (type.form == Type::Owner) {
        // The obligation follows the owner path (R4a.7): positions behind the handle stay
        // one summary until a place projects into them, so a recursive type (`next: own
        // Node?`) lists finitely many.
        prefix.push_back(owner_deref);
        summarize(*type.element, std::move(prefix), paths);
    } else if (type.form == Type::Named) {
        if (type.traits->enumeration) {
            const auto& variants = program.enumerations->at(type.name)->variants;
            for (size_t v = 0; v < variants.size(); ++v) {
                for (size_t f = 0; f < variants[v].fields.size(); ++f) {
                    auto field = prefix;
                    field.push_back(v);
                    field.push_back(f);
                    descend(variants[v].fields[f].type, std::move(field), paths, one_level);
                }
            }
        } else {
            const auto& fields = program.structures->at(type.name)->fields;
            for (size_t f = 0; f < fields.size(); ++f) {
                auto field = prefix;
                field.push_back(f);
                descend(fields[f].type, std::move(field), paths, one_level);
            }
        }
    } else {
        throw std::logic_error(
            "internal error: indirect result storage reached value analysis");
    }
}

void BorrowChecker::summarize(const Type& type, Projection prefix, Facts<Projection>& paths) const {
    if (!generic_results.tracks(type)) {
        return;
    }
    auto [found, inserted] = summary_index.emplace(&type, summary_types.size());
    if (inserted) {
        summary_types.push_back(&type);
    }
    prefix.push_back(every_result);
    prefix.push_back(found->second);
    paths.insert(prefix);
}

const Type* BorrowChecker::type_at(const Type& type, const Projection& path, size_t from) const {
    const Type* current = &type;
    for (size_t i = from; i < path.size();) {
        if (current->form == Type::Array && current->length != Type::unsized &&
            current->element->contains_borrow()) {
            current = current->element.get(); // PF1.b (D1036): no position of its own
        } else if ((current->form == Type::Optional && path[i] == optional_payload) ||
                   (current->form == Type::Owner && path[i] == owner_deref)) {
            current = current->element.get();
            ++i;
        } else if (current->form == Type::Result && i + 1 < path.size() && path[i] <= 1 &&
                   path[i + 1] == 0) {
            current = path[i] == 0 ? current->element.get() : current->error.get();
            i += 2;
        } else if (current->form == Type::Named && current->traits &&
                   current->traits->enumeration) {
            const auto& variants = program.enumerations->at(current->name)->variants;
            if (i + 1 >= path.size() || path[i] >= variants.size() ||
                path[i + 1] >= variants[path[i]].fields.size()) {
                return nullptr;
            }
            current = &variants[path[i]].fields[path[i + 1]].type;
            i += 2;
        } else if (current->form == Type::Named) {
            const auto found = program.structures->find(current->name);
            if (found == program.structures->end() || path[i] >= found->second->fields.size()) {
                return nullptr;
            }
            current = &found->second->fields[path[i]].type;
            ++i;
        } else {
            return nullptr;
        }
    }
    return current;
}

bool BorrowChecker::has_element_projection(const Type& owner, const Type& element) const {
    std::vector<const Type*> work{&owner};
    std::unordered_set<const Type*> seen;
    while (!work.empty()) {
        const auto* type = work.back();
        work.pop_back();
        charge(1);
        if (*type == element) {
            return true;
        }
        if (!type->contains_linear() || (type->traits && type->traits->never_drops) ||
            !seen.insert(type).second) {
            continue;
        }
        Facts<Projection> fields;
        result_paths(*type, {}, fields, true);
        charge(fields.size());
        for (const auto& field : fields) {
            if (summary(field)) {
                work.push_back(summary_types[field.back()]);
            }
        }
    }
    return false;
}

void BorrowChecker::binding_origin(DiagnosticFacts& facts, int id, const char* subject) const {
    if (id < 0) {
        return;
    }
    const auto bind = [&](std::string_view name, Span at) {
        if (valid_identifier(name) && at.start < at.end && at.end <= source.text.size()) {
            facts.place = name;
            facts.origin.push_back(
                {"declaration", source.locate(at), subject + facts.place + "' declared here"});
        }
    };
    for (const auto& p : function.parameters) {
        if (p.symbol == id) {
            bind(p.name, p.span);
            return;
        }
    }
    for (const auto& step : cfg.instructions) {
        if (const auto* st = step.stmt;
            st && st->symbol == id && (st->kind == Stmt::Binding || st->kind == Stmt::IfLet)) {
            bind(st->name, st->span);
            return;
        }
        if (const auto* arm = step.arm) {
            for (size_t i = 0; i < arm->symbols.size() && i < arm->bindings.size(); ++i) {
                if (arm->symbols[i] == id) {
                    bind(arm->bindings[i], arm->span);
                    return;
                }
            }
        }
    }
}

void BorrowChecker::check_rollback(const Type& type, const Facts<Projection>& pending, Span span,
                    CancellationPoint point, int id) const {
    if (!type.contains_linear() || pending.empty()) {
        return;
    }
    std::vector<const Type*> work;
    std::unordered_set<const Type*> seen;
    const auto enqueue = [&](const Type& sub) {
        if (sub.contains_linear() && seen.insert(&sub).second) {
            work.push_back(&sub);
        }
    };
    const auto check_root = [&](const Type& at) {
        if (at.form != Type::Named || !at.traits || !at.traits->linear_root) {
            return;
        }
        if (!at.traits->destructor) {
            auto diagnostic = diagnostic_rules::error(
                source, diagnostic_rules::linear_rollback, span,
                "cancellation " + std::string(point.description) +
                    " could drop a live linear `" + display_diagnostic_type(program, at) +
                    "` without rollback. Supply a synchronous `drop fn` or consume "
                    "the value before suspension",
                point.operation,
                point.suspension
                    ? "Consume the value before suspension or provide synchronous rollback."
                    : "Cancellation can precede the first instruction. Provide synchronous "
                      "rollback or acquire the value inside the body.");
            auto& facts = *diagnostic.facts;
            binding_origin(facts, id, "linear obligation on '");
            if (point.suspension) {
                facts.origin.push_back({"suspension", source.locate(span),
                                        "cancellation is possible at this suspension"});
            }
            source.fail(std::move(diagnostic));
        }
        // A generic owner can drop its storage while silently abandoning
        // elements held behind a pointer. D869 makes each admitted linear
        // argument part of the owner's duty even without a visible field.
        const auto hidden = [&](const auto& instance) {
            if (!instance.instance_of) {
                return;
            }
            const auto& params = instance.instance_of->generics;
            charge(instance.instance_args.size());
            for (size_t i = 0; i < instance.instance_args.size() && i < params.size(); ++i) {
                const auto& arg = instance.instance_args[i];
                if (params[i].linear && arg.contains_linear() &&
                    !has_element_projection(at, arg)) {
                    enqueue(arg);
                }
            }
        };
        if (at.traits->enumeration) {
            const auto* item = program.enumerations->at(at.name);
            if (!item->ref_enum) {
                hidden(*item);
            }
        } else {
            const auto* item = program.structures->at(at.name);
            if (!item->ref_struct) {
                hidden(*item);
            }
        }
    };
    const auto visit = [&](const Type& base, const Facts<Projection>& paths) {
        charge(1 + paths.size());
        for (const auto& path : paths) {
            if (summary(path)) {
                enqueue(*summary_types[path.back()]);
            } else if (const auto* at = type_at(base, path, 0)) {
                check_root(*at);
            }
        }
    };
    visit(type, pending);
    while (!work.empty()) {
        const auto* sub = work.back();
        work.pop_back();
        Facts<Projection> paths;
        result_paths(*sub, {}, paths, true);
        visit(*sub, paths);
    }
}

void BorrowChecker::fail_linear(const Local& local, std::string_view what, Span span, int id,
                 std::string operation) {
    std::string message(what);
    message += linear_consume_hint(program, local.type);
    // Joins union pending paths, so the presence of a path alone is not proof.
    // A ready whole linear root carries its own obligation on every incoming
    // path. A field overwrite concerns the field, not its enclosing root.
    // Parameters start with a summary of the entire value. The receiver
    // of a consuming method is exempt from its own root obligation.
    const bool receiver = function.linear_consumer && !function.parameters.empty() &&
                          function.parameters.front().symbol == id;
    const bool definite =
        !receiver && operation != "overwrite-field" && local.status == Local::Ready &&
        local.moved_fields.empty() && local.type.form == Type::Named && local.type.traits &&
        local.type.traits->linear_root &&
        std::ranges::any_of(local.pending_results, [&](const Projection& path) {
            return path.empty() || (path.size() == 2 && summary(path) &&
                                    *summary_types[path.back()] == local.type);
        });
    auto diagnostic = diagnostic_rules::error(
        source, definite ? diagnostic_rules::linear_pending : diagnostic_rules::linear_possible,
        span, std::move(message), std::move(operation),
        "Ensure every incoming path transfers the outstanding value to a consumer.");
    binding_origin(*diagnostic.facts, id, "linear obligation on '");
    source.fail(std::move(diagnostic));
}

Facts<Projection> BorrowChecker::project_results(const Facts<Projection>& paths,
                                  const Projection& prefix) const {
    Facts<Projection> result;
    for (const auto& path : paths) {
        const size_t base = path.size() - 2;
        if (summary(path) && prefix.size() > base &&
            std::equal(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(base),
                       prefix.begin())) {
            if (const auto* type = type_at(*summary_types[path.back()], prefix, base)) {
                summarize(*type, {}, result);
            }
        } else if (within(path, prefix)) {
            result.insert(Projection(path.begin() + static_cast<std::ptrdiff_t>(prefix.size()),
                                     path.end()));
        }
    }
    return result;
}

void BorrowChecker::expand_toward(Facts<Projection>& paths, const Projection& prefix, bool inclusive) const {
    for (;;) {
        std::optional<Projection> found;
        for (const auto& path : paths) {
            const size_t base = path.size() - 2;
            if (summary(path) &&
                (base < prefix.size() || (inclusive && base == prefix.size())) &&
                std::equal(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(base),
                           prefix.begin())) {
                found = path;
                break;
            }
        }
        if (!found) {
            return;
        }
        paths.erase_if([&](const Projection& path) { return path == *found; });
        const auto& type = *summary_types[found->back()];
        found->resize(found->size() - 2);
        result_paths(type, std::move(*found), paths, true);
    }
}

bool BorrowChecker::released_by_self_drop(int id, const Local& local) const {
    if (!function.linear_consumer || id != function.parameters.front().symbol ||
        local.type.form != Type::Named || !local.type.traits ||
        !local.type.traits->destructor || local.type.traits->enumeration) {
        return false;
    }
    const auto& fields = program.structures->at(local.type.name)->fields;
    return std::ranges::all_of(local.pending_results, [&](const Projection& path) {
        if (const auto* at =
                summary(path) ? summary_types[path.back()] : type_at(local.type, path, 0);
            at && !at->contains_linear()) {
            return true;
        }
        if (path.empty() || path.front() >= fields.size()) {
            return false;
        }
        const auto& field = fields[path.front()].type;
        return field.form == Type::Optional && !field.null_niche() && field.contains_linear() &&
               !field.contains_result();
    });
}

void BorrowChecker::check_results(const State& state, Span span, bool error_exit) {
    check_holes(state, span);
    if (state.held_results().definite) {
        source.fail("E0301", "this exit would discard an earlier unhandled result argument",
                    span);
    }
    for (const int slot : state.held_results().slots) {
        generic_results.abandon(static_cast<size_t>(slot));
    }
    // The pending index, not every local (one unit each). Pick a stable binding for E0208.
    charge(1 + state.pending().size());
    const Local* linear = nullptr;
    int linear_id = -1;
    for (const int id : state.pending()) {
        const auto* local = state.local(id);
        if (local && !local->pending_results.empty()) {
            if (any_result(local->type, local->pending_results)) {
                source.fail(
                    "E0301",
                    "a result must be handled or explicitly discarded on every exit path",
                    span);
            }
            if (abandon_paths(local->type, local->pending_results) && !error_exit &&
                (!linear || id < linear_id) && !released_by_self_drop(id, *local)) {
                linear = local; // the lowest id: deterministic across engines
                linear_id = id;
            }
        }
    }
    if (linear) {
        fail_linear(*linear, "a linear value is not consumed before this exit", span, linear_id,
                    "exit");
    }
    if (close_check() || liveness_work_report()) {
        // Test hooks: the index covers every local with obligations; the locals still in
        // the state feed `end_locals` (forward-work line).
        size_t locals = 0;
        state.for_each_local([&](int id, const Local& local) {
            ++locals;
            if (!local.pending_results.empty() && !state.pending().contains(id)) {
                throw std::logic_error(
                    "internal error: a local with pending results is missing from the index");
            }
        });
        end_locals = std::max(end_locals, locals);
    }
}

} // namespace crux::borrow_internal
