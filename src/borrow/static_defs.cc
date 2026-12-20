#include "borrow/static_defs.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow_cfg.hpp"
#include "language/lang_items.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"

namespace crux::borrow_internal {

MayDefs::MayDefs(const Function& function, const Program& program) : program(program) {
    for (const auto& parameter : function.parameters) {
        node(parameter.symbol);
        if (parameter.symbol >= 0 && parameter.type.contains_borrow()) {
            parameters.push_back(parameter.symbol);
        }
    }
    if (function.body) {
        statement(*function.body);
    }
}

void MayDefs::slot_members(const Stmt& st, std::vector<int>& out) {
    // A place through a value no reference reached (`*c_call() = 0`: class -1) names no
    // local's storage.
    if (auto slot = slots.find(&st); slot != slots.end() && slot->second >= 0) {
        const uint32_t root = find(static_cast<uint32_t>(slot->second));
        append_members(root, out);
        // A parameter's referent is no local: its facts live on the parameter's own local,
        // so a write through a reborrow of it (`let c = &mut s.n; *c = 1`, a `&mut` match
        // payload) defines the parameter too (DF.4a debt: CROSSCHECK E9000 otherwise).
        for (const int parameter : parameters) {
            std::unordered_set<uint32_t> seen;
            for (uint32_t c = find(nodes.at(parameter)); seen.insert(c).second;) {
                if (pointee[c] < 0) {
                    break;
                }
                c = find(static_cast<uint32_t>(pointee[c]));
                if (c == root) {
                    out.push_back(parameter);
                    break;
                }
            }
        }
    }
}

void MayDefs::reach_members(int symbol, std::vector<int>& out) {
    auto at = nodes.find(symbol);
    if (at == nodes.end()) {
        return;
    }
    std::unordered_set<uint32_t> seen;
    for (uint32_t c = find(at->second); seen.insert(c).second;) {
        append_members(c, out);
        if (pointee[c] < 0) {
            break;
        }
        c = find(static_cast<uint32_t>(pointee[c]));
    }
}

void MayDefs::named(const Expr& e, std::vector<int>& out) {
    // A checker temporary (rvalue receiver / scrutinee / array base) is defined here too.
    if ((e.kind == Expr::Name || e.kind == Expr::Temporary) && e.symbol >= 0) {
        out.push_back(e.symbol);
    }
    for (const auto& arg : e.args) {
        if (arg) {
            named(*arg, out);
        }
    }
    for (const auto& arm : e.arms) {
        for (int symbol : arm->symbols) {
            if (symbol >= 0) {
                out.push_back(symbol);
            }
        }
        if (arm->guard) {
            named(*arm->guard, out);
        }
        if (arm->expr) {
            named(*arm->expr, out);
        }
        if (arm->body) { // RF2.d.2 (D1068): a value match's leaving block arm
            for (const auto& st : arm->body->statements) {
                if (!st) {
                    continue;
                }
                if (st->symbol >= 0) {
                    out.push_back(st->symbol);
                }
                for (const E* inner : {&st->place, &st->expr, &st->condition}) {
                    if (*inner) {
                        named(**inner, out);
                    }
                }
            }
        }
    }
}

void MayDefs::append_members(uint32_t root, std::vector<int>& out) {
    if (members_.empty()) { // classes are final once built: group the locals once
        for (const auto& [symbol, at] : nodes) {
            members_[find(at)].push_back(symbol);
        }
    }
    if (auto found = members_.find(root); found != members_.end()) {
        out.insert(out.end(), found->second.begin(), found->second.end());
    }
}

uint32_t MayDefs::find(uint32_t x) {
    while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
    }
    return x;
}

int32_t MayDefs::fresh() {
    const auto id = static_cast<uint32_t>(parent.size());
    parent.push_back(id);
    size.push_back(1);
    pointee.push_back(-1);
    return static_cast<int32_t>(id);
}

int32_t MayDefs::node(int symbol) {
    if (symbol < 0) {
        return fresh();
    }
    if (auto at = nodes.find(symbol); at != nodes.end()) {
        return static_cast<int32_t>(find(at->second));
    }
    const int32_t id = fresh();
    nodes.emplace(symbol, static_cast<uint32_t>(id));
    return id;
}

int32_t MayDefs::unify(int32_t a, int32_t b) {
    if (a < 0) {
        return b;
    }
    if (b < 0) {
        return a;
    }
    std::vector<std::pair<uint32_t, uint32_t>> todo{
        {static_cast<uint32_t>(a), static_cast<uint32_t>(b)}};
    while (!todo.empty()) {
        auto [x, y] = todo.back();
        todo.pop_back();
        x = find(x);
        y = find(y);
        if (x == y) {
            continue;
        }
        if (size[x] < size[y]) {
            std::swap(x, y);
        }
        parent[y] = x;
        size[x] += size[y];
        if (pointee[x] < 0) {
            pointee[x] = pointee[y];
        } else if (pointee[y] >= 0) {
            todo.emplace_back(static_cast<uint32_t>(pointee[x]),
                              static_cast<uint32_t>(pointee[y]));
        }
    }
    return static_cast<int32_t>(find(static_cast<uint32_t>(a)));
}

int32_t MayDefs::deref(int32_t c) {
    if (c < 0) {
        return -1;
    }
    const uint32_t at = find(static_cast<uint32_t>(c));
    if (pointee[at] < 0) {
        const int32_t next = fresh();
        pointee[find(static_cast<uint32_t>(c))] = next;
        return next;
    }
    return static_cast<int32_t>(find(static_cast<uint32_t>(pointee[at])));
}

bool MayDefs::owner(const Expr& e) {
    return e.type.form == Type::Owner;
}

int32_t MayDefs::address(const Expr& e) {
    switch (e.kind) {
    case Expr::Name:
        return node(e.symbol);
    case Expr::Member:
    case Expr::Index:
    case Expr::Subslice:
    case Expr::Length: {
        for (size_t i = 1; i < e.args.size(); ++i) {
            value(*e.args[i]);
        }
        const auto& base = *e.args[0];
        return base.type.reference() ? value(base) : address(base);
    }
    case Expr::Dereference:
        return owner(*e.args[0]) ? address(*e.args[0]) : value(*e.args[0]);
    case Expr::Temporary:
        value(e);
        return node(e.symbol);
    default: {
        const int32_t contents = value(e);
        const int32_t slot = fresh();
        pointee[static_cast<size_t>(slot)] = contents;
        return slot;
    }
    }
}

int32_t MayDefs::value(const Expr& e) {
    switch (e.kind) {
    case Expr::Name:
        return e.symbol >= 0 ? deref(node(e.symbol)) : -1;
    case Expr::Borrow:
        return address(*e.args[0]);
    case Expr::Subslice: // HX1.2: a view points into its base's storage (like a borrow)
        return address(e);
    case Expr::RawAddress: // HX1.2: `&raw mut v` points to v's storage
        return address(*e.args[0]);
    case Expr::Temporary: {
        const int32_t v = value(*e.args[0]);
        bind(e.symbol, v, false);
        return v;
    }
    case Expr::Dereference:
        return owner(*e.args[0]) ? value(*e.args[0]) : deref(value(*e.args[0]));
    case Expr::Member:
    case Expr::Index:
    case Expr::Length:
        return deref(address(e));
    case Expr::Match: {
        const int32_t scrutinee = value(*e.args[0]);
        int32_t joined = -1;
        for (const auto& arm : e.arms) {
            for (int symbol : arm->symbols) {
                bind(symbol, scrutinee, e.args[0]->type.reference());
            }
            if (arm->guard) {
                value(*arm->guard);
            }
            if (arm->body) { // D1107: an `if` arm's statements run before its value
                statement(*arm->body);
            }
            if (arm->expr) {
                joined = unify(joined, value(*arm->expr));
            }
        }
        return joined;
    }
    default: {
        if (e.kind == Expr::Integer) {
            return -1;
        }
        const bool call = e.kind == Expr::Call || e.kind == Expr::MethodCall;
        int32_t joined = -1;
        for (const auto& arg : e.args) {
            if (!arg) {
                continue;
            }
            const int32_t v = value(*arg);
            joined = unify(joined, v);
            if (call && v >= 0) {
                joined = unify(joined, deref(joined));
            }
        }
        return joined;
    }
    }
}

void MayDefs::bind(int symbol, int32_t source, bool borrowed) {
    if (symbol < 0) {
        return;
    }
    const int32_t mine = deref(node(symbol));
    unify(mine, source);
    if (borrowed) {
        unify(mine, deref(source));
    }
}

bool MayDefs::indirect(const Expr& e) {
    switch (e.kind) {
    case Expr::Dereference:
        return !owner(*e.args[0]) || indirect(*e.args[0]);
    case Expr::Member:
    case Expr::Index:
    case Expr::Subslice:
        return e.args[0]->type.reference() || indirect(*e.args[0]);
    default:
        return false;
    }
}

void MayDefs::statement(const Stmt& st) {
    switch (st.kind) {
    case Stmt::Binding:
        if (st.expr) {
            bind(st.symbol, value(*st.expr), false);
        }
        if (st.symbol >= 0 && st.type.pointer()) {
            // HX1.2: a place through a raw pointer roots at the pointer, like a parameter's
            // referent at the parameter (`let m = &mut *p; m.x = 1` defines p).
            parameters.push_back(st.symbol);
        }
        break;
    case Stmt::Assign: {
        const int32_t v = st.expr ? value(*st.expr) : -1;
        const int32_t slot = address(*st.place);
        unify(deref(slot), v);
        // Replacing an executor also invalidates the registrations of its
        // tasks. spawn_in has unified their storage classes with its own.
        if (indirect(*st.place) ||
            program.is_lang_item(LangItem::LocalExecutor, st.place->type)) {
            slots[&st] = slot;
        }
        break;
    }
    case Stmt::IfLet: {
        const int32_t v = value(*st.condition);
        bind(st.symbol, v, false);
        break;
    }
    default:
        for (const E* e : {&st.expr, &st.condition, &st.place}) {
            if (*e) {
                value(**e);
            }
        }
        break;
    }
    for (const auto& child : st.statements) {
        statement(*child);
    }
    for (const Stmt* child :
         {st.init.get(), st.body.get(), st.otherwise.get(), st.increment.get()}) {
        if (child) {
            statement(*child);
        }
    }
}


StaticDefs::StaticDefs(MayDefs& classes, const borrow_cfg::Forward& graph, bool skip_m) {
    using borrow_cfg::Step;
    std::vector<int> row;
    for (uint32_t bi = 0; bi < graph.blocks.size(); ++bi) {
        first_row.push_back(static_cast<uint32_t>(offsets.size()));
        for (const auto& step : graph.block_steps(bi)) {
            row.clear();
            switch (step.kind) {
            case Step::Simple:
                statement(classes, *step.stmt, row, skip_m);
                break;
            case Step::Close: {
                const auto scope = graph.scope_symbols(step.scope);
                row.insert(row.end(), scope.begin(), scope.begin() + step.count);
                break;
            }
            case Step::ArmExpr:
                expression(classes, *step.arm->expr, row, skip_m);
                break;
            case Step::ArmGuard:
                expression(classes, *step.arm->guard, row, skip_m);
                break;
            case Step::Return:
            case Step::ReturnEval:
                if (step.stmt->expr) {
                    expression(classes, *step.stmt->expr, row, skip_m);
                }
                break;
            case Step::ReturnFinish:
            default: // Enter / Prune / ClearHeld / End: deaths only
                break;
            }
            add(row);
        }
        row.clear();
        if (graph.blocks[bi].stmt &&
            graph.blocks[bi].branch != borrow_cfg::ForwardBlock::Goto) {
            statement(classes, *graph.blocks[bi].stmt, row, skip_m);
        }
        add(row);
    }
    offsets.push_back(static_cast<uint32_t>(defs.size()));
}

void StaticDefs::statement(MayDefs& classes, const Stmt& st, std::vector<int>& row, bool skip_m) {
    if (st.symbol >= 0) {
        row.push_back(st.symbol);
    }
    for (const E* e : {&st.place, &st.expr, &st.condition}) {
        if (*e) {
            expression(classes, **e, row, skip_m);
        }
    }
    if (!skip_m && st.kind == Stmt::Assign) {
        classes.slot_members(st, row);
    }
    // D419: `if let v = &opt` / `= r` binds into the referent (as a borrowed match).
    if (!skip_m && st.kind == Stmt::IfLet && st.condition && st.condition->type.reference()) {
        std::vector<int> scrutinee;
        MayDefs::named(*st.condition, scrutinee);
        for (const int symbol : scrutinee) {
            classes.reach_members(symbol, row);
        }
    }
}

void StaticDefs::calls(MayDefs& classes, const Expr& e, std::vector<int>& row) {
    // D419: a borrowed `match` scrutinee's payload bindings write the referent's local
    // (the classes its references reach), like a call's `&mut` argument.
    // sp6j slice 2: a read through a reference (`*q` of a Result) may write the referent
    // (its result obligation is observed), so a dereference reaches like one too.
    const bool borrowed = (e.kind == Expr::Match || e.kind == Expr::Dereference) &&
                          !e.args.empty() && e.args[0] && e.args[0]->type.reference();
    if (e.kind == Expr::Call || e.kind == Expr::MethodCall || borrowed) {
        std::vector<int> args;
        for (const auto& arg : e.args) {
            if (arg) {
                MayDefs::named(*arg, args);
            }
        }
        for (const int symbol : args) {
            classes.reach_members(symbol, row);
        }
    }
    for (const auto& arg : e.args) {
        if (arg) {
            calls(classes, *arg, row);
        }
    }
    for (const auto& arm : e.arms) {
        if (arm->guard) {
            calls(classes, *arm->guard, row);
        }
        if (arm->expr) {
            calls(classes, *arm->expr, row);
        }
        if (arm->body) { // RF2.d.2 (D1068): a value match's leaving block arm
            for (const auto& st : arm->body->statements) {
                if (!st) {
                    continue;
                }
                for (const E* inner : {&st->place, &st->expr, &st->condition}) {
                    if (*inner) {
                        calls(classes, **inner, row);
                    }
                }
                if (st->kind == Stmt::Assign) {
                    classes.slot_members(*st, row);
                }
            }
        }
    }
}


ShareForest::ShareForest(const borrow_cfg::Forward& graph, const StaticDefs& defs) {
    const auto& blocks = graph.blocks;
    const auto count = static_cast<uint32_t>(blocks.size());
    std::vector<uint32_t> innermost(count, none), rep(count), stamp(count, none), stack;
    parent_.assign(count, none);
    head_.assign(count, false);
    for (uint32_t b = 0; b < count; ++b) {
        rep[b] = b;
    }
    auto find = [&](uint32_t b) {
        uint32_t root = b;
        while (rep[root] != root) {
            root = rep[root];
        }
        while (rep[b] != root) {
            b = std::exchange(rep[b], root);
        }
        return root;
    };
    for (uint32_t h = count; h-- > 0;) {
        const auto preds = graph.block_predecessors(h);
        if (!blocks[h].loop_head || preds.empty()) {
            continue;
        }
        head_[h] = true;
        innermost[h] = h;
        stamp[h] = h;
        for (size_t i = 1; i < preds.size(); ++i) {
            const uint32_t x = find(preds[i].from);
            if (stamp[x] != h) {
                stamp[x] = h;
                stack.push_back(x);
            }
        }
        while (!stack.empty()) {
            const uint32_t x = stack.back();
            stack.pop_back();
            if (head_[x]) {
                parent_[x] = h;
            } else {
                innermost[x] = h;
            }
            rep[x] = h;
            const auto x_preds = graph.block_predecessors(x);
            units += 1 + x_preds.size();
            for (const auto& edge : x_preds) {
                const uint32_t y = find(edge.from);
                if (stamp[y] != h) {
                    stamp[y] = h;
                    stack.push_back(y);
                }
            }
        }
        if (find(preds[0].from) == h) { // irreducible: no sharing anywhere
            head_.assign(count, false);
            return;
        }
    }
    // Layout (borrow_ssa.cpp): each loop's blocks and inner loops in block order.
    const uint32_t root = count;
    std::vector<std::vector<uint32_t>> children(count + 1);
    for (uint32_t b = 0; b < count; ++b) {
        if (head_[b]) {
            children[parent_[b] == none ? root : parent_[b]].push_back(count + 1 + b);
            children[b].push_back(b);
        } else {
            children[innermost[b] == none ? root : innermost[b]].push_back(b);
        }
    }
    position_.assign(count, none);
    low_.assign(count, none);
    high_.assign(count, 0);
    uint32_t next_position = 0;
    std::vector<std::pair<uint32_t, size_t>> walk{{root, 0}};
    while (!walk.empty()) {
        auto& [node, next] = walk.back();
        if (next == children[node].size()) {
            if (node != root && low_[node] != none) {
                high_[node] = next_position - 1;
            }
            walk.pop_back();
            continue;
        }
        const uint32_t item = children[node][next++];
        if (item > count) {
            low_[item - count - 1] = next_position;
            walk.emplace_back(item - count - 1, 0);
        } else {
            position_[item] = next_position++;
        }
    }
    units += count;
    // Def positions per symbol, in layout order (sorted).
    std::vector<uint32_t> order(count, none);
    for (uint32_t b = 0; b < count; ++b) {
        if (position_[b] != none) {
            order[position_[b]] = b;
        }
    }
    for (const uint32_t b : order) {
        if (b == none) {
            continue;
        }
        defs.each_symbol(b, [&](int symbol) {
            ++units;
            auto& at = positions_[symbol];
            if (at.empty() || at.back() != position_[b]) {
                at.push_back(position_[b]);
            }
        });
    }
    // top = outermost loop; link_top = the outermost head reached through linked loops.
    top_.assign(count, none);
    link_top_.assign(count, none);
    for (uint32_t h = 0; h < count; ++h) {
        if (!head_[h]) {
            continue;
        }
        const uint32_t p = parent_[h];
        top_[h] = p == none ? h : top_[p];
        link_top_[h] = p != none && linked(graph, innermost, h, p) ? link_top_[p] : h;
    }
    // Anticipated phis: per symbol and top-level loop T holding defs of it, the innermost
    // loop L holding all of them (ranges nest: the first loop up from the first def's that
    // spans the last); L's owner o != L -> o anticipates the symbol's phi on its first run,
    // so the handle the loop nest copies never changes (inner heads then join into it).
    auto loop_of = [&](uint32_t at) {
        const uint32_t b = order[at];
        return head_[b] ? b : innermost[b];
    };
    for (const auto& [symbol, at] : positions_) {
        for (size_t i = 0; i < at.size();) {
            const uint32_t first = loop_of(at[i]);
            if (first == none) {
                ++i;
                continue;
            }
            const uint32_t top = top_[first];
            size_t j = i;
            while (j + 1 < at.size() && at[j + 1] <= high_[top]) {
                ++j;
            }
            uint32_t loop = first;
            while (high_[loop] < at[j]) {
                ++units;
                loop = parent_[loop];
            }
            owned_[link_top_[loop]].push_back(symbol);
            i = j + 1;
        }
    }
    for (auto& [head, symbols] : owned_) {
        std::sort(symbols.begin(), symbols.end());
    }
}

uint32_t ShareForest::owner(uint32_t h, int symbol) const {
    if (h >= head_.size() || !head_[h] || link_top_[h] == h) {
        return h;
    }
    const auto found = positions_.find(symbol);
    if (found == positions_.end()) {
        return h;
    }
    const uint32_t inner = defs_in(found->second, h);
    if (inner == 0 || inner != defs_in(found->second, top_[h])) {
        return h;
    }
    return link_top_[h];
}

bool ShareForest::linked(const borrow_cfg::Forward& graph, const std::vector<uint32_t>& innermost,
            uint32_t h, uint32_t p) {
    const auto head_succs = graph.block_successors(h);
    const auto outer_preds = graph.block_predecessors(p);
    if (outer_preds.size() != 2 || head_succs.size() != 2) {
        return false;
    }
    const uint32_t latch = outer_preds[1].from;
    uint32_t at = head_succs[1];
    for (;;) {
        ++units;
        if (at >= innermost.size() || innermost[at] != p || head_[at]) {
            return false;
        }
        if (at == latch) {
            return true;
        }
        const auto succs = graph.block_successors(at);
        if (succs.size() != 1) {
            return false;
        }
        at = succs[0];
    }
}

} // namespace crux::borrow_internal
