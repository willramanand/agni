#include "ir/OperandText.hpp"
#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Lowering {
std::string Backend::live(int symbol) {
    return "%live" + std::to_string(symbol);
}
Backend::ResourceSlot Backend::local_resource(int symbol, const Type& type) {
    const auto& local = locals.at(symbol);
    return {place(symbol), local.live, type, local.moved};
}
void Backend::moved_slots(int symbol) {
    if (!partial_moves) {
        return;
    }
    auto first = std::lower_bound(partial_moves->begin(), partial_moves->end(), symbol,
                                  [](const auto& entry, int key) { return entry.first < key; });
    auto& local = locals.at(symbol);
    local.moved.clear();
    for (; first != partial_moves->end() && first->first == symbol; ++first) {
        const auto& path = first->second;
        auto name = live(symbol) + ".moved";
        for (size_t index : path) {
            name += "." + std::to_string(index);
        }
        local.moved.emplace_back(path, fn.flag(name));
    }
}
void Backend::reset_moved(int symbol, const std::vector<size_t>& prefix) {
    auto found = locals.find(symbol);
    if (found == locals.end()) {
        return;
    }
    for (const auto& [path, flag] : found->second.moved) {
        if (path.size() >= prefix.size() &&
            std::equal(prefix.begin(), prefix.end(), path.begin())) {
            fn.store(fn.boolean(false), flag);
        }
    }
}
bool Backend::field_chain(const Expr& place, int& symbol, std::vector<size_t>& path) {
    path.clear();
    const Expr* at = &place;
    for (; at->m_Kind == Expr::Kind::Member; at = at->m_Args[0].Get()) {
        path.push_back(at->m_FieldIndices[0]);
    }
    if (at->m_Kind != Expr::Kind::Name || !at->m_LinkName.Empty() || path.empty()) {
        return false;
    }
    std::reverse(path.begin(), path.end());
    symbol = at->m_Symbol;
    return true;
}
void Backend::moved_out(const Expr& place) {
    if (!place.m_Type.NeedsCleanup()) {
        return;
    }
    int symbol = -1;
    std::vector<size_t> path;
    if (!field_chain(place, symbol, path)) {
        fn.store(fn.boolean(false), locals.at(place.m_Symbol).live);
        return;
    }
    for (const auto& [moved, flag] : locals.at(symbol).moved) {
        if (moved == path) {
            fn.store(fn.boolean(true), flag);
            return;
        }
    }
    fail_internal("internal error: a partial move has no drop flag");
}
// Fields on a moved path are skipped by their flag; an aggregate above a moved field is
// dropped field by field in reverse declaration order, as its drop function would (no custom
// destructor: the checker rejects partial moves out of those, D110).
void Backend::partial_drop(const Type& type, const Addr& pointer, std::vector<size_t>& prefix,
                           const MovedFlags& moved) {
    if (!type.NeedsCleanup()) {
        return;
    }
    std::string skip;
    bool nested = false;
    for (const auto& [path, flag] : moved) {
        if (path == prefix) {
            auto keep = label();
            skip = label();
            fn.br(fn.load(flag), skip, keep);
            begin(keep);
        } else if (path.size() > prefix.size() &&
                   std::equal(prefix.begin(), prefix.end(), path.begin())) {
            nested = true;
        }
    }
    if (!nested) {
        drop_at(type, pointer);
    } else {
        const auto& structure = *program.m_Structures->at(type.m_Name);
        for (size_t field = structure.m_Fields.size(); field > 0; --field) {
            const auto& member = structure.m_Fields[field - 1];
            if (member.m_Type.NeedsCleanup()) {
                prefix.push_back(field - 1);
                partial_drop(member.m_Type, fn.field(pointer, field - 1), prefix, moved);
                prefix.pop_back();
            }
        }
    }
    if (!skip.empty()) {
        jump(skip);
        begin(skip);
    }
}
void Backend::drop_at(const Type& type, const Addr& pointer) {
    if (type.NeedsCleanup()) {
        fn.call(module.callee(drop_name(type)), {Arg(pointer, types)});
    }
}
void Backend::guarded_drop(const ResourceSlot& resource) {
    auto active = fn.load(resource.flag);
    auto yes = label(), end = label();
    fn.br(active, yes, end);
    begin(yes);
    fn.store(fn.boolean(false), resource.flag);
    if (resource.moved.empty()) {
        drop_at(resource.type, resource.pointer);
    } else {
        std::vector<size_t> prefix;
        partial_drop(resource.type, resource.pointer, prefix, resource.moved);
    }
    jump(end);
    begin(end);
}
// R4-4: the end of a destructuring `let`: the fields left in the hidden binding (the `..` rest)
// drop now, field by field; the struct destructor never runs (spec 6 destructuring).
void Backend::destructured_drop(int symbol, const Type& type) {
    if (!type.NeedsCleanup()) {
        return;
    }
    const auto resource = local_resource(symbol, type);
    auto active = fn.load(resource.flag);
    auto yes = label(), end = label();
    fn.br(active, yes, end);
    begin(yes);
    fn.store(fn.boolean(false), resource.flag);
    const auto& structure = *program.m_Structures->at(type.m_Name);
    std::vector<size_t> prefix;
    for (size_t field = structure.m_Fields.size(); field > 0; --field) {
        const auto& member = structure.m_Fields[field - 1];
        if (member.m_Type.NeedsCleanup()) {
            prefix.push_back(field - 1);
            partial_drop(member.m_Type, fn.field(resource.pointer, field - 1), prefix,
                         resource.moved);
            prefix.pop_back();
        }
    }
    jump(end);
    begin(end);
}
void Backend::cleanup_async_let(int symbol) {
    auto& frame = *async_frame;
    auto& al = frame.async_lets.at(symbol);
    const uint32_t cont_id = frame.next_defer_cont++;
    const auto cont_bb = label();
    al.continuations.push_back({cont_id, cont_bb});
    const auto run_bb = label(), check_ready_bb = label();
    const auto st_val = fn.load(al.state_slot);
    const auto is_running = fn.icmp(Pred::Eq, st_val, fn.integer(types.i8(), "1"));
    fn.br(is_running, run_bb, check_ready_bb);
    begin(check_ready_bb);
    const auto is_ready = fn.icmp(Pred::Eq, st_val, fn.integer(types.i8(), "2"));
    fn.br(is_ready, run_bb, cont_bb);
    begin(run_bb);
    fn.store(fn.integer(types.i32(), std::to_string(cont_id)), frame.defer_cont);
    jump(al.drain_entry);
    begin(cont_bb);
}
void Backend::cleanup_from(size_t depth) {
    for (size_t i = scopes.size(); i > depth; --i) {
        for (size_t j = scopes[i - 1].size(); j-- > 0;) {
            const auto action = scopes[i - 1][j];
            if (action.async_let_symbol >= 0) {
                cleanup_async_let(action.async_let_symbol);
            } else if (action.deferred) {
                cleanup_deferred(*action.deferred);
            } else {
                guarded_drop(action.resource);
            }
        }
    }
}
void Backend::cleanup_deferred(const Stmt& st) {
    const auto& deferred = deferred_calls.at(&st);
    if (async_frame && is_async_defer(st)) {
        auto& frame = *async_frame;
        auto [it, inserted] = frame.async_defer_index.emplace(&st, frame.async_defer_order.size());
        if (inserted) {
            frame.async_defer_order.push_back({&st, label(), {}});
        }
        auto& target = frame.async_defer_order[it->second];
        const uint32_t cont_id = frame.next_defer_cont++;
        const auto cont_bb = label();
        target.continuations.push_back({cont_id, cont_bb});
        const auto run_bb = label();
        const auto active = fn.load(deferred.flag);
        fn.br(active, run_bb, cont_bb);
        begin(run_bb);
        fn.store(fn.integer(types.i32(), std::to_string(cont_id)), frame.defer_cont);
        jump(target.entry_label);
        begin(cont_bb);
        return;
    }
    auto active = fn.load(deferred.flag);
    auto yes = label(), end = label();
    fn.br(active, yes, end);
    begin(yes);
    fn.store(fn.boolean(false), deferred.flag);
    if (st.m_Body) {
        auto saved_temps = std::move(owned_temporaries);
        auto saved_pending = std::move(pending_temporaries);
        owned_temporaries.clear();
        pending_temporaries.clear();
        scopes.emplace_back();
        statement(*st.m_Body);
        if (!fn.ended()) {
            cleanup_from(scopes.size() - 1);
            jump(end);
        } else {
            fn.set_ended(false);
        }
        scopes.pop_back();
        owned_temporaries = std::move(saved_temps);
        pending_temporaries = std::move(saved_pending);
    } else if (!fn.ended()) {
        jump(end);
    } else {
        fn.set_ended(false);
    }
    begin(end);
}
void Backend::flush_temporaries() {
    for (auto action = pending_temporaries.rbegin(); action != pending_temporaries.rend();
         ++action) {
        guarded_drop(*action);
    }
    pending_temporaries.clear();
}
void Backend::consume(const Expr& e) {
    if (!e.m_Type.NeedsCleanup()) {
        return;
    }
    if (e.m_Kind == Expr::Kind::Temporary) {
        fn.store(fn.boolean(false), locals.at(e.m_Symbol).live);
    } else {
        if (e.m_IsPlace) {
            fail_internal("internal error: unchecked resource copy reached lowering");
            return;
        }
        fn.store(fn.boolean(false), owned_temporary(e).flag);
    }
}
void Backend::local_slot(int symbol, const Type& type) {
    if (async_local(symbol)) {
        if (type.NeedsCleanup()) {
            moved_slots(symbol);
        }
        return;
    }
    auto& local = locals[symbol];
    // A generic R = void local holds nothing; a byte slot keeps the alloca sized (never read).
    // R9 step 4: an empty record, the shape of a void payload field (`task::Poll<void>`).
    local.slot =
        fn.stack_slot(SlotName(symbol), type.m_Name == "void" ? types.literal({}, false) : ir(type));
    if (type.NeedsCleanup()) {
        local.live = fn.flag(live(symbol));
        moved_slots(symbol);
    }
}
// A local that dies within its statement (an `if let` or arm binding, a checker temporary): a
// memory value takes a pooled statement slot, so sibling statements share one; its drop flag
// stays its own.
void Backend::statement_local(int symbol, const Type& type) {
    if (!memory(type) || (async_frame && async_frame->slots.contains(symbol))) {
        local_slot(symbol, type);
        return;
    }
    if (locals.count(symbol) != 0) {
        return; // may be re-emitted on another `defer` exit path
    }
    auto& local = locals[symbol];
    local.slot = statement_slot(type);
    if (type.NeedsCleanup()) {
        local.live = fn.flag(live(symbol));
        moved_slots(symbol);
    }
}
// The slot that keeps an owned (non-place) value droppable until it is consumed. A memory value
// takes a statement slot: it is consumed or dropped with the statement's pending temporaries. A
// defer's result (`pooled` false) keeps its own slot, since every exit re-emits the call.
const Backend::ResourceSlot& Backend::owned_temporary(const Expr& e, bool pooled) {
    auto found = owned_temporaries.find(&e);
    if (found == owned_temporaries.end()) {
        auto id = std::to_string(owned_temporary_id++);
        ResourceSlot resource{{}, {}, e.m_Type};
        if (pooled && memory(e.m_Type)) {
            resource.pointer = statement_slot(e.m_Type);
        } else {
            resource.pointer = fn.stack_slot("%ot" + id, ir(e.m_Type));
        }
        resource.flag = fn.flag("%otlive" + id);
        found = owned_temporaries.emplace(&e, std::move(resource)).first;
    }
    return found->second;
}
// Evaluates `e` for its effects; a memory value lands in a scratch slot or owned temporary.
void Backend::discard(const Expr& e) {
    if (memory(e.m_Type)) {
        view(e);
    } else {
        expression(e);
    }
}
// Scratch copies never outlive their statement: bindings, assignments, `if let` and match arms
// copy out of them, and borrowed rvalues live in Temporary slots instead. Statement slots die
// with their statement too: an `if let` or arm binding's scope closes inside it, a match
// scrutinee is copied out of or dropped in its arms, and a checker temporary is dropped with the
// statement's pending temporaries (the checker rejects retaining a reference into one). Slots
// taken by an enclosing statement (a match scrutinee, an `if` condition) stay taken while its
// body runs.
namespace {
std::optional<bool> const_bool(const Expr& e) {
    if (e.m_Kind == Expr::Kind::Boolean) {
        if (e.m_Constant) {
            return *e.m_Constant != 0;
        }
        return e.m_Text == "true";
    }
    if (e.m_Constant && e.m_Type.m_Name == "bool") {
        return *e.m_Constant != 0;
    }
    if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "!" && e.m_Args.size() == 1 && e.m_Args[0]) {
        if (auto inner = const_bool(*e.m_Args[0])) {
            return !*inner;
        }
        return std::nullopt;
    }
    if (e.m_Kind == Expr::Kind::Binary && (e.m_Text == "&&" || e.m_Text == "||") && e.m_Args.size() == 2 &&
        e.m_Args[0] && e.m_Args[1]) {
        const auto a = const_bool(*e.m_Args[0]);
        const auto b = const_bool(*e.m_Args[1]);
        if (a && b) {
            return e.m_Text == "&&" ? (*a && *b) : (*a || *b);
        }
    }
    return std::nullopt;
}
} // namespace

void Backend::statement(const Stmt& st) {
    if (fn.ended() || has_failure()) {
        return;
    }
    const auto mark = taken_scratch.size();
    const auto slot_mark = statement_slots.size();
    const DebugRestore at(*this, st.m_Span.m_Start);
    lower_statement(st);
    release_scratch(mark);
    release_statement_slots(slot_mark);
}
void Backend::lower_statement(const Stmt& st) {
    switch (st.m_Kind) {
    case Stmt::Kind::Block: {
        // H1.1: one lexical block per body; its cleanup / defer runs at the closing brace.
        const bool scoped = debug() && st.m_Span.m_End > st.m_Span.m_Start;
        if (scoped) {
            const auto [line, column] = source->Position(st.m_Span.m_Start);
            sink.scope_open(line, column);
        }
        scopes.emplace_back();
        for (const auto& child : st.m_Statements) {
            statement(*child);
        }
        if (!fn.ended()) {
            if (scoped) {
                locate_at(st.m_Span.m_End - 1);
            }
            cleanup_from(scopes.size() - 1);
        }
        scopes.pop_back();
        if (scoped) {
            sink.scope_close();
        }
        break;
    }
    case Stmt::Kind::Binding: {
        if (async_frame && st.m_AsyncLet) {
            init_async_let(st);
            break;
        }
        if (async_frame && st.m_Expr && st.m_Expr->m_Kind == Expr::Kind::Await) {
            await_binding(st); // R9 step 4: one suspension point
            break;
        }
        const bool first_emit = locals.count(st.m_Symbol) == 0;
        local_slot(st.m_Symbol, st.m_Type);
        const auto& local = locals.at(st.m_Symbol);
        if (debug() && first_emit) {
            debug_variable(st.m_Name, st.m_Span.m_Start, st.m_Type, local.slot.ptr, 0);
        }
        if (!st.m_Expr) {
            // D1121: set by the `if` statement that follows (the statement form of its `if`
            // initializer); it owns nothing until an arm assigns it.
            if (st.m_Type.NeedsCleanup()) {
                fn.store(fn.boolean(false), local.live);
                reset_moved(st.m_Symbol);
                scopes.back().push_back(local_resource(st.m_Symbol, st.m_Type));
            }
            break;
        }
        if (memory(st.m_Type)) {
            into(*st.m_Expr, local.slot);
        } else if (st.m_Type.m_Name == "void") {
            // A generic `let r = f();` instantiated with R = void (`thread::scope` over a void
            // body): the call runs, nothing is stored.
            expression(*st.m_Expr);
        } else {
            fn.store(expression(*st.m_Expr), local.slot);
        }
        consume(*st.m_Expr);
        if (st.m_Type.NeedsCleanup()) {
            fn.store(fn.boolean(true), local.live);
            reset_moved(st.m_Symbol);
            scopes.back().push_back(local_resource(st.m_Symbol, st.m_Type));
        }
        flush_temporaries();
        break;
    }
    case Stmt::Kind::Assign: {
        // c7 slice 4: `a[i] = v` through `a.index_mut(i)` runs `v` before the place (the borrow
        // engine's order), so the `&mut a` loan starts after the operands are computed.
        const bool late = st.m_ValueFirst;
        Addr target;
        bool placed = false;
        if (!late) {
            target = address(*st.m_Place);
            placed = true;
        }
        Value value;
        Addr built;
        const bool in_memory = memory(st.m_Type);
        // R4c c7: `a op= b` on a user type is `a = a.op(b)`; its PlaceValue reads `target`.
        const bool operator_call = st.m_Op != "=" && st.m_Expr->m_Kind != Expr::Kind::Binary;
        std::optional<Addr> outer = std::exchange(compound_place, std::nullopt);
        const Expr* outer_late = std::exchange(compound_late, nullptr);
        if (operator_call) {
            if (late) {
                compound_late = st.m_Place.Get(); // taken when the call reads the old value
            } else {
                compound_place = target;
            }
        }
        if (in_memory) {
            // The target is live and may be read by the right side (`p = P{a: p.b, b: p.a}`).
            built = scratch(st.m_Type);
            into(*st.m_Expr, built);
        } else if (st.m_Op == "=" || operator_call) {
            value = expression(*st.m_Expr);
        } else if (late) {
            auto rhs = expression(*st.m_Expr->m_Args[1]);
            target = address(*st.m_Place);
            placed = true;
            auto old = fn.load(target);
            value = arithmetic(*st.m_Expr, old, rhs);
        } else {
            auto old = fn.load(target);
            auto rhs = expression(*st.m_Expr->m_Args[1]);
            value = arithmetic(*st.m_Expr, old, rhs);
        }
        if (!placed) {
            // The right side ran; the place's address is next (or the call already took it).
            target = late && operator_call && compound_place ? *compound_place : address(*st.m_Place);
        }
        compound_place = outer;
        compound_late = outer_late;
        if (st.m_Type.NeedsCleanup()) {
            int symbol = -1;
            std::vector<size_t> path;
            if (st.m_Place->m_Kind == Expr::Kind::Name) {
                auto resource = local_resource(st.m_Place->m_Symbol, st.m_Type);
                guarded_drop(resource);
                fn.store(fn.boolean(true), resource.flag);
                reset_moved(st.m_Place->m_Symbol);
            } else if (field_chain(*st.m_Place, symbol, path) && !locals.at(symbol).moved.empty()) {
                // D110: the old field value may be (partly) moved out; it is whole again after.
                const auto moved = locals.at(symbol).moved;
                partial_drop(st.m_Type, target, path, moved);
                reset_moved(symbol, path);
            } else {
                drop_at(st.m_Type, target);
            }
            consume(*st.m_Expr);
        }
        if (in_memory) {
            copy(target, built);
        } else {
            bit_range(value, target, st.m_Expr->m_Span);
            fn.store(value, target);
        }
        flush_temporaries();
        break;
    }
    case Stmt::Kind::Expression:
    case Stmt::Kind::Discard:
        if (st.m_DestructureEnd) {
            destructured_drop(st.m_Expr->m_Symbol, st.m_Expr->m_Type);
            break;
        }
        discard(*st.m_Expr);
        if (st.m_Kind == Stmt::Kind::Expression && st.m_Expr->m_Kind == Expr::Kind::Call && st.m_Expr->m_Terminates) {
            // H2.1d: a `never` call does not come back: no temporaries, cleanup or defers run, so
            // the argument temporaries are dropped from the list, not flushed.
            pending_temporaries.clear();
            fn.unreachable();
            fn.set_ended(true);
            break;
        }
        flush_temporaries();
        break;
    case Stmt::Kind::Match:
        discard(*st.m_Expr);
        if (!fn.ended()) {
            flush_temporaries();
        }
        break;
    case Stmt::Kind::Defer: {
        auto found = deferred_calls.find(&st);
        if (found == deferred_calls.end()) {
            Addr flag;
            if (async_frame) {
                if (const auto df = async_frame->defer_flags.find(&st);
                    df != async_frame->defer_flags.end()) {
                    flag = df->second;
                }
            }
            if (!flag.ptr) {
                auto name = "%defer" + std::to_string(deferred_calls.size());
                flag = fn.flag(name + ".live");
            }
            DeferredSlot slots{flag, {}, {}};
            found = deferred_calls.emplace(&st, std::move(slots)).first;
        }
        fn.store(fn.boolean(true), found->second.flag);
        scopes.back().emplace_back(&st);
        break;
    }
    case Stmt::Kind::Return: {
        if (st.m_Expr && st.m_Expr->m_Kind == Expr::Kind::Match && st.m_Expr->m_Terminates) {
            // Every arm leaves. Lower the branches directly, since there is
            // no joined scalar to read or aggregate to copy into a result slot.
            const ValueScope value_scope(raw_place);
            const DebugRestore at_match(*this, st.m_Expr->m_Span.m_Start);
            matching(*st.m_Expr);
            if (!fn.ended() && !has_failure()) {
                fail_internal("internal error: terminating return match fell through");
                break;
            }
            // matching restores its pre-arm temporary list for a possible join.
            // Each returning arm already emitted its own cleanup. No join exists.
            pending_temporaries.clear();
            break;
        }
        if (async_frame) {
            async_return_statement(st); // R9 step 4: completes the operation
            fn.set_ended(true);
            break;
        }
        if (st.m_Expr && memory(st.m_Expr->m_Type)) {
            into(*st.m_Expr, result_slot);
            consume(*st.m_Expr);
            finish_return();
        } else if (st.m_Expr && c_result.kind == CPass::Kind::Coerce) {
            // R6a.6: a Win64 `i128` C result leaves through `%retslot` as `<2 x i64>`.
            fn.store(expression(*st.m_Expr), result_slot);
            consume(*st.m_Expr);
            finish_return();
        } else if (st.m_Expr) {
            auto value = expression(*st.m_Expr);
            consume(*st.m_Expr);
            flush_temporaries();
            cleanup_from(0);
            if (st.m_Expr->m_Type.m_Name == "void") {
                fn.ret();
            } else {
                fn.ret(value);
            }
        } else {
            flush_temporaries();
            cleanup_from(0);
            fn.ret();
        }
        fn.set_ended(true);
        break;
    }
    case Stmt::Kind::If:
    case Stmt::Kind::IfLet: {
        // D-GX.91: constant-condition `if` / `if let` lowers only the taken arm at every opt level.
        if (st.m_Kind == Stmt::Kind::If && st.m_Condition) {
            if (const auto taken = const_bool(*st.m_Condition)) {
                if (*taken) {
                    statement(*st.m_Body);
                } else if (st.m_Otherwise) {
                    statement(*st.m_Otherwise);
                }
                break;
            }
        }
        if (st.m_Kind == Stmt::Kind::IfLet && st.m_Condition && st.m_Condition->m_Kind == Expr::Kind::Null) {
            if (st.m_Otherwise) {
                statement(*st.m_Otherwise);
            }
            break;
        }
        if (st.m_Kind == Stmt::Kind::IfLet && st.m_Condition && st.m_Condition->m_Kind == Expr::Kind::Present &&
            !st.m_Condition->m_Type.Reference() && st.m_Condition->m_Args.size() == 1) {
            statement_local(st.m_Symbol, st.m_Type);
            if (memory(st.m_Type)) {
                into(*st.m_Condition->m_Args[0], place(st.m_Symbol));
            } else {
                fn.store(expression(*st.m_Condition->m_Args[0]), place(st.m_Symbol));
            }
            consume(*st.m_Condition->m_Args[0]);
            flush_temporaries();
            scopes.emplace_back();
            if (debug()) {
                debug_variable(st.m_Name, st.m_Span.m_Start, st.m_Type, locals.at(st.m_Symbol).slot.ptr, 0);
            }
            if (st.m_Type.NeedsCleanup()) {
                auto resource = local_resource(st.m_Symbol, st.m_Type);
                fn.store(fn.boolean(true), resource.flag);
                reset_moved(st.m_Symbol);
                scopes.back().push_back(std::move(resource));
            }
            statement(*st.m_Body);
            if (!fn.ended()) {
                cleanup_from(scopes.size() - 1);
            }
            scopes.pop_back();
            break;
        }
        if (st.m_Kind == Stmt::Kind::IfLet) {
            statement_local(st.m_Symbol, st.m_Type);
        }
        Value cond;
        if (st.m_Kind == Stmt::Kind::IfLet && st.m_Condition->m_Type.Reference()) {
            // A borrowed scrutinee (`if let v = &o`) binds a reference to the payload in place.
            const auto& optional_type = *st.m_Condition->m_Type.m_Element;
            auto optional = referent(*st.m_Condition, optional_type);
            cond = optional_present(optional, optional_type);
            fn.store(optional_payload(optional, optional_type).value(types), place(st.m_Symbol));
        } else if (st.m_Kind == Stmt::Kind::IfLet) {
            // The payload is copied before temporaries are flushed, present or not; it only
            // becomes live on the present edge.
            auto optional = view(*st.m_Condition);
            cond = optional_present(optional, st.m_Condition->m_Type);
            transfer(place(st.m_Symbol), optional_payload(optional, st.m_Condition->m_Type), st.m_Type);
            consume(*st.m_Condition);
        } else {
            cond = expression(*st.m_Condition);
        }
        flush_temporaries();
        auto yes = label(), no = label(), end = label();
        fn.br(cond, yes, no);
        begin(yes);
        scopes.emplace_back();
        if (st.m_Kind == Stmt::Kind::IfLet) {
            if (debug()) {
                debug_variable(st.m_Name, st.m_Span.m_Start, st.m_Type, locals.at(st.m_Symbol).slot.ptr, 0);
            }
            if (st.m_Type.NeedsCleanup()) {
                auto resource = local_resource(st.m_Symbol, st.m_Type);
                fn.store(fn.boolean(true), resource.flag);
                reset_moved(st.m_Symbol);
                scopes.back().push_back(std::move(resource));
            }
        }
        statement(*st.m_Body);
        bool a = fn.ended();
        if (!fn.ended()) {
            cleanup_from(scopes.size() - 1);
        }
        scopes.pop_back();
        jump(end);
        begin(no);
        if (st.m_Otherwise) {
            statement(*st.m_Otherwise);
        }
        bool b = fn.ended();
        jump(end);
        if (a && b) {
            fn.set_ended(true);
        } else {
            begin(end);
        }
        break;
    }
    case Stmt::Kind::While:
    case Stmt::Kind::For: {
        scopes.emplace_back();
        if (st.m_Init) {
            statement(*st.m_Init);
        }
        auto head = label(), body = label(), step = label(), exit = label();
        jump(head);
        begin(head);
        auto cond = st.m_Condition ? expression(*st.m_Condition) : fn.boolean(true);
        flush_temporaries();
        fn.br(cond, body, exit);
        begin(body);
        loops.push_back({exit, step, nullptr, nullptr});
        loop_scopes.push_back(scopes.size());
        statement(*st.m_Body);
        jump(step);
        begin(step);
        scopes.emplace_back();
        if (st.m_Increment) {
            statement(*st.m_Increment);
        }
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
        jump(head);
        loops.pop_back();
        loop_scopes.pop_back();
        begin(exit);
        cleanup_from(scopes.size() - 1);
        scopes.pop_back();
        break;
    }
    case Stmt::Kind::ConstFor: {
        bool exit_used = false;
        const std::string exit = label();
        for (size_t i = 0; i < st.m_Statements.size(); ++i) {
            const bool last = i + 1 == st.m_Statements.size();
            bool next_used = false;
            const std::string next = last ? exit : label();
            loops.push_back({exit, next, &exit_used, last ? &exit_used : &next_used});
            loop_scopes.push_back(scopes.size());
            statement(*st.m_Statements[i]);
            loops.pop_back();
            loop_scopes.pop_back();
            if (last) {
                break;
            }
            if (fn.ended()) {
                if (!next_used) {
                    break;
                }
                begin(next);
            } else if (next_used) {
                jump(next);
                begin(next);
            }
        }
        if (exit_used) {
            if (fn.ended()) {
                begin(exit);
            } else {
                jump(exit);
                begin(exit);
            }
        }
        break;
    }
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue: {
        // L5: a labeled jump leaves every scope inside its target loop (checker-resolved depth).
        const size_t target =
            st.m_LoopDepth >= 0 ? static_cast<size_t>(st.m_LoopDepth) : loops.size() - 1;
        flush_temporaries();
        cleanup_from(loop_scopes[target]);
        auto& loop = loops[target];
        if (st.m_Kind == Stmt::Kind::Break) {
            if (loop.exit_used) {
                *loop.exit_used = true;
            }
            jump(loop.exit);
        } else {
            if (loop.next_used) {
                *loop.next_used = true;
            }
            jump(loop.next);
        }
        break;
    }
    }
}
} // namespace Agni::Lowering
