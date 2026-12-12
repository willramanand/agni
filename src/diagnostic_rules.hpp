#pragma once

#include "crux.hpp"

namespace crux::diagnostic_rules {
// Rules describe a failing check. The code alone cannot establish its certainty.
struct Rule {
    const char* code;
    const char* kind;
    const char* name;
};

inline constexpr Rule live_shared{"E0202", "proven", "borrow.exclusive-while-shared"};
inline constexpr Rule live_exclusive{"E0202", "proven", "borrow.access-while-exclusive"};
inline constexpr Rule possible_conflict{"E0202", "conservative", "borrow.possible-conflict"};
inline constexpr Rule shared_source{"E0202", "proven", "borrow.exclusive-from-shared"};
inline constexpr Rule path_move{"E0203", "proven", "move.incoming-path"};
inline constexpr Rule path_field_move{"E0203", "proven", "move.field-incoming-path"};
inline constexpr Rule consume_argument{"E0205", "proven", "move.consuming-argument"};
inline constexpr Rule reborrow_identity{"E0902", "conservative", "borrow.reborrow-identity"};
inline constexpr Rule returned_origin{"E0902", "conservative", "borrow.returned-origin"};
inline constexpr Rule result_owner{"E0902", "conservative", "borrow.result-owner"};
inline constexpr Rule carried_origin{"E0902", "conservative", "borrow.carried-origin"};
inline constexpr Rule dereference_origin{"E0902", "conservative", "borrow.dereference-origin"};
inline constexpr Rule place_origin{"E0902", "conservative", "borrow.place-origin"};
inline constexpr Rule reference_liveness{"E0902", "conservative", "borrow.reference-liveness"};

inline Diagnostic error(const Source& source, Rule rule, Span span, std::string message,
                        std::string operation, std::string note) {
    Diagnostic diagnostic{rule.code, std::move(message), span, source.locate(span)};
    auto& facts = diagnostic.facts.emplace(rule.kind, rule.name, std::move(operation));
    facts.notes.push_back(std::move(note));
    return diagnostic;
}
} // namespace crux::diagnostic_rules
