#pragma once

#include "model/Ast.hpp"
#include "model/BodyChecks.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"
#include "typed_walk.hpp"

#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni {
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

    // The same resolve_type_shape rules apply to written fields and to
    // checked types that will be substituted in a function instance.
    // Only immediate children matter: T*? requires a pointer value but
    // its pointee may still be void.
    template <class Visit, class Require>
    static void inspect_parts(const Type& t, Span span, const Visit& visit,
                              const Require& require_value) {
        if (t.element) {
            visit(*t.element, span);
            if (t.form == Type::Optional) {
                require_value(*t.element, span, ValueRequirement::OptionalPayload);
            } else if (t.form == Type::Array) {
                require_value(*t.element, span, ValueRequirement::ArrayElement);
            } else if (t.reference()) {
                require_value(*t.element, span, ValueRequirement::ReferencePayload);
            } else if (t.form == Type::Owner) {
                require_value(*t.element, span, ValueRequirement::OwnerPayload);
            }
        }
        if (t.error) {
            visit(*t.error, span);
            require_value(*t.error, span, ValueRequirement::ResultError);
        }
        if (t.params) {
            const auto kind = t.is_tuple_type() ? ValueRequirement::TupleElement
                                                : ValueRequirement::FunctionParameter;
            for (const auto& p : *t.params) {
                visit(p, span);
                require_value(p, span, kind);
            }
        }
    }

    static void require_slot(Function& fn, const Type& part, Unit& unit, Span at,
                             ValueRequirement::Kind kind) {
        if (auto* p = slot(fn, part); p && !p->requires_value) {
            p->requires_value = std::make_shared<ValueRequirement>(&unit, at, kind);
        }
    }

    // Field syntax is resolved again during layout. Only a written type
    // argument here requires a value. An inferred Tag<void> may be phantom.
    template <class Owner>
    static void inspect_field(Function& fn, const Owner& owner, const std::vector<Type>& args,
                              const Type& field, Span span) {
        const auto require_value = [&](const Type& part, Span at, ValueRequirement::Kind kind) {
            if (part.form != Type::Named || part.args) {
                return;
            }
            for (size_t i = 0; i < owner.generics.size() && i < args.size(); ++i) {
                if (part.name == owner.generics[i].name) {
                    require_slot(fn, args[i], *owner.generic_unit, at, kind);
                    return;
                }
            }
        };
        std::vector<const Type*> work{&field};
        const auto visit = [&](const Type& part, Span) { work.push_back(&part); };
        while (!work.empty()) {
            const auto& t = *work.back();
            work.pop_back();
            inspect_parts(t, span, visit, require_value);
            if (!t.args) {
                continue;
            }
            for (const auto& arg : *t.args) {
                if (arg.value) {
                    continue;
                }
                work.push_back(&arg.type);
                require_value(arg.type, arg.span, ValueRequirement::TypeArgument);
            }
        }
    }

  public:
    void record(const Program& program, Unit& unit, Function& fn,
                std::span<const ProgramGenericCallEdge> edges) {
        for (auto& param : fn.generics) {
            param.requires_value.reset();
        }
        std::vector<std::pair<const Type*, Span>> pending;
        std::unordered_set<const Type*> seen;
        const auto visit = [&](const Type& t, Span at) {
            if ((t.element || t.params || (t.traits && t.traits->parametric)) &&
                seen.insert(&t).second) {
                pending.emplace_back(&t, at.m_Start < at.m_End ? at : fn.span);
            }
        };
        const auto require_value = [&](const Type& part, Span at, ValueRequirement::Kind kind) {
            require_slot(fn, part, unit, at, kind);
        };
        visit(fn.result, fn.span);
        for (const auto& p : fn.parameters) {
            visit(p.type, p.span);
        }
        // Use the call's span for explicit and inferred arguments. The
        // forwarding graph also covers synthetic calls outside the tree.
        typed_walk::walk_reach_stmt_impl(
            *fn.body,
            [&](const Expr& e) {
                if (e.instance_call) {
                    for (const auto& arg : e.instance_call->args) {
                        visit(arg, e.span);
                    }
                }
            },
            visit);
        for (const auto& edge : edges) {
            if (edge.caller != &fn) {
                continue;
            }
            for (size_t i = 0; i < edge.args.size(); ++i) {
                visit(edge.args[i], fn.span);
                if (auto* param = slot(fn, edge.args[i])) {
                    forwards.emplace_back(&edge.callee->generics[i], param);
                }
            }
        }
        for (size_t next = 0; next < pending.size(); ++next) {
            const auto [type, at] = pending[next];
            const Type& t = *type;
            inspect_parts(t, at, visit, require_value);
            if (t.form != Type::Named || !t.traits || !t.traits->parametric) {
                continue;
            }
            // Even a phantom Tag<Handle<R>> substitutes Handle<R>. Tag<R>
            // itself imposes nothing unless an actual field requires a value.
            if (const auto st = program.structures->find(t.name); st != program.structures->end()) {
                const auto& instance = *st->second;
                const auto* owner = instance.instance_of;
                for (const auto& arg : instance.instance_args) {
                    visit(arg, at);
                }
                for (const auto& field : instance.fields) {
                    visit(field.type, at);
                    if (owner && owner->generic_unit && !owner->closure && !owner->async_fn) {
                        require_slot(fn, field.type, *owner->generic_unit, field.span,
                                     ValueRequirement::Field);
                    }
                }
                if (owner && owner->generic_unit) {
                    for (size_t i = 0; i < owner->written_fields.size(); ++i) {
                        inspect_field(fn, *owner, instance.instance_args, owner->written_fields[i],
                                      owner->fields[i].span);
                    }
                }
            } else if (const auto en = program.enumerations->find(t.name);
                       en != program.enumerations->end()) {
                const auto& instance = *en->second;
                for (const auto& arg : instance.instance_args) {
                    visit(arg, at);
                }
                for (const auto& variant : instance.variants) {
                    for (const auto& field : variant.fields) {
                        visit(field.type, at);
                    }
                }
                if (const auto* owner = instance.instance_of; owner && owner->generic_unit) {
                    for (size_t v = 0; v < owner->written_fields.size(); ++v) {
                        const auto& fields = owner->written_fields[v];
                        for (size_t i = 0; i < fields.size(); ++i) {
                            inspect_field(fn, *owner, instance.instance_args, fields[i],
                                          owner->variants[v].fields[i].span);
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
} // namespace Agni
