#include "borrow/flow_state.h"

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <utility>
#include <vector>

#include "borrow/loan_set.h"
#include "borrow/places.h"
#include "borrow/work.h"
#include "model/type.h"

namespace crux::borrow_internal {

void replace(Facts<Projection>& paths, const Projection& prefix,
             const Facts<Projection>& replacement) {
    Facts<Projection> result;
    for (const auto& path : paths) {
        if (!within(path, prefix)) {
            result.insert(path);
        }
    }
    for (const auto& path : replacement) {
        auto combined = prefix;
        combined.insert(combined.end(), path.begin(), path.end());
        result.insert(combined);
    }
    paths = std::move(result);
}

void set_tags(Value& value, const Projection& prefix, Facts<size_t> tags) {
    for (auto& [path, current] : value.tags) {
        if (path == prefix) {
            current = std::move(tags);
            return;
        }
    }
    value.tags.emplace_back(prefix, std::move(tags));
    std::sort(value.tags.begin(), value.tags.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
}

void refresh_presence(Value& value, const Type& type) {
    value.absences.clear();
    value.terminal = true;
    const Type* current = &type;
    Projection prefix;
    for (int depth = 0; current->form == Type::Optional; ++depth) {
        if (may_tag(value, prefix, 0)) {
            value.absences.insert(depth);
        }
        if (!may_tag(value, prefix, 1)) {
            value.terminal = false;
            break;
        }
        prefix.push_back(optional_payload);
        current = current->element.get();
    }
}

bool certain_reference(const Value& value, const Reference& reference) {
    if (!value.terminal || !value.absences.empty() || value.references.message().size() != 1) {
        return false;
    }
    Projection prefix;
    for (size_t i = 0; i < reference.at.size();) {
        auto tags = tags_at(value, prefix);
        size_t tag = reference.at[i] == optional_payload ? 1 : reference.at[i];
        if (!tags || tags->size() != 1 || !tags->contains(tag)) {
            return false;
        }
        prefix.push_back(reference.at[i++]);
        if (prefix.back() != optional_payload) {
            if (i == reference.at.size()) {
                throw std::logic_error("internal error: incomplete carried-reference projection");
            }
            prefix.push_back(reference.at[i++]);
        }
    }
    return true;
}

Value basic_value(const Type& type) {
    Value value;
    const Type* current = &type;
    int depth = 0;
    while (current->form == Type::Optional) {
        value.absences.insert(depth++);
        current = current->element.get();
    }
    return value;
}

Value unite(Value a, const Value& b) {
    charge(facts(b));
    a.references.join(b.references);
    a.absences.insert(b.absences.begin(), b.absences.end());
    a.moves.insert(b.moves.begin(), b.moves.end());
    a.results.insert(b.results.begin(), b.results.end());
    a.terminal = a.terminal || b.terminal;
    std::vector<std::pair<Projection, Facts<size_t>>> common;
    for (auto& [path, tags] : a.tags) {
        if (auto other = tags_at(b, path)) {
            tags.insert(other->begin(), other->end());
            common.emplace_back(std::move(path), std::move(tags));
        }
    }
    a.tags = std::move(common);
    return a;
}

void unite(std::vector<MovedField>& a, const std::vector<MovedField>& b) {
    if (std::ranges::equal(a, b, {}, &MovedField::path, &MovedField::path)) {
        for (size_t i = 0; i < a.size(); ++i) {
            a[i].certain = a[i].certain && b[i].certain;
        }
        return;
    }
    std::vector<MovedField> out;
    size_t i = 0, j = 0;
    while (i < a.size() || j < b.size()) {
        if (j == b.size() || (i < a.size() && a[i].path < b[j].path)) {
            out.push_back(a[i++]);
            out.back().certain = false;
        } else if (i == a.size() || b[j].path < a[i].path) {
            out.push_back(b[j++]);
            out.back().certain = false;
        } else {
            out.push_back(a[i]);
            out.back().certain = a[i++].certain && b[j++].certain;
        }
    }
    a = std::move(out);
}

State unite(State a, const State& b) {
    SiteScope site_scope(Site::edge);
    return State::unite(std::move(a), b);
}

} // namespace crux::borrow_internal
