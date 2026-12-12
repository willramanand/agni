#pragma once

#include "crux.hpp"
#include "typed_walk.hpp"

#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace crux {
// A wrapper can store a callback result without exposing it in its signature.
// Infer the restriction once in the defining unit, before an importer hashes
// that unit's public interface. The caller never inspects a provider's body.
class ValueRequirements {
    std::vector<std::pair<const GenericParam*, GenericParam*>> forwards;

    static GenericParam* slot(Function& fn, const Type& t) {
        if (t.form == Type::Parameter) {
            for (auto& param : fn.generics) {
                if (t.name == param.name && t.parameter_scope == param.type.parameter_scope) {
                    return &param;
                }
            }
        }
        return nullptr;
    }

    // A written field such as Packet<T>* re-resolves its type arguments
    // during layout. A bare T* or a function returning T does not.
    template <class Owner>
    static void field_arguments(Function& fn, const Owner& owner, const std::vector<Type>& args,
                                const Type& field) {
        std::vector<const Type*> work{&field};
        while (!work.empty()) {
            const auto& t = *work.back();
            work.pop_back();
            if (t.element) {
                work.push_back(t.element.get());
            }
            if (t.error) {
                work.push_back(t.error.get());
            }
            if (t.params) {
                for (const auto& p : *t.params) {
                    work.push_back(&p);
                }
            }
            if (!t.args) {
                continue;
            }
            for (const auto& arg : *t.args) {
                if (arg.value) {
                    continue;
                }
                work.push_back(&arg.type);
                if (arg.type.form != Type::Named || arg.type.args) {
                    continue;
                }
                for (size_t i = 0; i < owner.generics.size() && i < args.size(); ++i) {
                    if (arg.type.name == owner.generics[i].name) {
                        if (auto* p = slot(fn, args[i]); p && !p->requires_value) {
                            p->requires_value = std::make_shared<ValueRequirement>(
                                owner.generic_unit, arg.span, true);
                        }
                    }
                }
            }
        }
    }

  public:
    void record(const Program& program, Function& fn,
                std::span<const ProgramGenericCallEdge> edges) {
        for (auto& param : fn.generics) {
            param.requires_value.reset();
        }
        std::vector<const Type*> pending;
        std::unordered_set<const Type*> seen;
        const auto visit = [&](const Type& t) {
            if ((t.element || t.params || (t.traits && t.traits->parametric)) &&
                seen.insert(&t).second) {
                pending.push_back(&t);
            }
        };
        for (const auto& edge : edges) {
            if (edge.caller != &fn) {
                continue;
            }
            for (size_t i = 0; i < edge.args.size(); ++i) {
                visit(edge.args[i]);
                if (auto* param = slot(fn, edge.args[i])) {
                    forwards.emplace_back(&edge.callee->generics[i], param);
                }
            }
        }
        visit(fn.result);
        for (const auto& p : fn.parameters) {
            visit(p.type);
        }
        typed_walk::walk_reach_stmt_impl(*fn.body, [](const Expr&) {}, visit);
        while (!pending.empty()) {
            const Type& t = *pending.back();
            pending.pop_back();
            if (t.element) {
                visit(*t.element);
            }
            if (t.error) {
                visit(*t.error);
            }
            if (t.params) {
                for (const auto& p : *t.params) {
                    visit(p);
                }
            }
            if (t.form != Type::Named || !t.traits || !t.traits->parametric) {
                continue;
            }
            // Even a phantom Tag<Handle<R>> substitutes Handle<R>. Tag<R>
            // itself imposes nothing unless an actual field requires a value.
            if (const auto st = program.structures->find(t.name); st != program.structures->end()) {
                const auto& instance = *st->second;
                const auto* owner = instance.instance_of;
                for (const auto& arg : instance.instance_args) {
                    visit(arg);
                }
                for (const auto& field : instance.fields) {
                    visit(field.type);
                    if (owner && owner->generic_unit && !owner->closure && !owner->async_fn) {
                        if (auto* p = slot(fn, field.type); p && !p->requires_value) {
                            p->requires_value = std::make_shared<ValueRequirement>(
                                owner->generic_unit, field.span, false);
                        }
                    }
                }
                if (owner && owner->generic_unit) {
                    for (const auto& field : owner->written_fields) {
                        field_arguments(fn, *owner, instance.instance_args, field);
                    }
                }
            } else if (const auto en = program.enumerations->find(t.name);
                       en != program.enumerations->end()) {
                const auto& instance = *en->second;
                for (const auto& arg : instance.instance_args) {
                    visit(arg);
                }
                for (const auto& variant : instance.variants) {
                    for (const auto& field : variant.fields) {
                        visit(field.type);
                    }
                }
                if (const auto* owner = instance.instance_of; owner && owner->generic_unit) {
                    for (const auto& fields : owner->written_fields) {
                        for (const auto& field : fields) {
                            field_arguments(fn, *owner, instance.instance_args, field);
                        }
                    }
                }
            }
        }
    }

    void publish() {
        // Declaration order decides which witness wins when several apply.
        // Each slot transitions once, even across mutually recursive calls.
        std::unordered_map<const GenericParam*, std::vector<GenericParam*>> callers;
        std::vector<const GenericParam*> work;
        for (const auto& [callee, caller] : forwards) {
            auto& incoming = callers[callee];
            if (incoming.empty() && callee->requires_value) {
                work.push_back(callee);
            }
            incoming.push_back(caller);
        }
        for (size_t i = 0; i < work.size(); ++i) {
            const auto* source = work[i];
            if (const auto found = callers.find(source); found != callers.end()) {
                for (auto* p : found->second) {
                    if (!p->requires_value) {
                        p->requires_value = source->requires_value;
                        work.push_back(p);
                    }
                }
            }
        }
    }
};
} // namespace crux
