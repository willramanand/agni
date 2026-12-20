// R9 steps 4 + 6 (docs/history.md#async 2.1, D1057-D1061): an `async fn` lowers as two
// functions. The fn itself is the constructor: it moves its arguments into a zeroed operation
// frame (state 0) and returns it. `<f>$op.poll` runs the body as a state machine over that
// frame: every local the body binds lives in a frame field (with its drop flag beside it), so it
// survives a suspension; each `let x = await child;` (async_transform made every await one) is a
// resume state that polls the child and returns `pending` until it is ready. Dropping the frame
// at any state drops exactly the slots whose flags are set (drop_async_frame).
#include "language/LangItems.hpp"
#include "lowering/SourcePaths.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/Backend.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Lowering {
namespace {
void collect_defers_expr(const Expr& e, std::vector<const Stmt*>& out, size_t depth);
void collect_defers_stmt(const Stmt& st, std::vector<const Stmt*>& out, size_t depth = 0) {
    if (st.m_Kind == Stmt::Kind::Defer) {
        if (depth == 0) {
            out.push_back(&st);
        }
        if (st.m_Body) {
            collect_defers_stmt(*st.m_Body, out, depth + 1);
        }
        return;
    }
    if (st.m_Kind == Stmt::Kind::IfLet) {
        if (st.m_Condition) {
            collect_defers_expr(*st.m_Condition, out, depth);
        }
        if (st.m_Body) {
            collect_defers_stmt(*st.m_Body, out, depth);
        }
        if (st.m_Otherwise) {
            collect_defers_stmt(*st.m_Otherwise, out, depth);
        }
        return;
    }
    if (st.m_Kind == Stmt::Kind::Binding) {
        for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
            if (*e) {
                collect_defers_expr(**e, out, depth);
            }
        }
        return;
    }
    if (st.m_Kind == Stmt::Kind::If || st.m_Kind == Stmt::Kind::While || st.m_Kind == Stmt::Kind::For) {
        if (st.m_Init) {
            collect_defers_stmt(*st.m_Init, out, depth);
        }
        if (st.m_Kind == Stmt::Kind::If && st.m_Condition) {
            collect_defers_expr(*st.m_Condition, out, depth);
        }
        if (st.m_Kind != Stmt::Kind::If) {
            for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
                if (*e) {
                    collect_defers_expr(**e, out, depth);
                }
            }
        }
        if (st.m_Body) {
            collect_defers_stmt(*st.m_Body, out, depth);
        }
        if (st.m_Otherwise) {
            collect_defers_stmt(*st.m_Otherwise, out, depth);
        }
        if (st.m_Increment) {
            collect_defers_stmt(*st.m_Increment, out, depth);
        }
        return;
    }
    if (st.m_Kind == Stmt::Kind::Assign) {
        for (const E* e : {&st.m_Expr, &st.m_Place}) {
            if (*e) {
                collect_defers_expr(**e, out, depth);
            }
        }
        return;
    }
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
        if (*e) {
            collect_defers_expr(**e, out, depth);
        }
    }
    for (const auto& inner : st.m_Statements) {
        if (inner) {
            collect_defers_stmt(*inner, out, depth);
        }
    }
    for (const S* branch : {&st.m_Init, &st.m_Body, &st.m_Otherwise, &st.m_Increment}) {
        if (*branch) {
            collect_defers_stmt(**branch, out, depth);
        }
    }
}
void collect_defers_expr(const Expr& e, std::vector<const Stmt*>& out, size_t depth) {
    for (const auto& a : e.m_Args) {
        if (a) {
            collect_defers_expr(*a, out, depth);
        }
    }
    for (const auto& arm : e.m_Arms) {
        if (arm->m_Guard) {
            collect_defers_expr(*arm->m_Guard, out, depth);
        }
        if (arm->m_Body) {
            collect_defers_stmt(*arm->m_Body, out, depth);
        }
        if (arm->m_Expr) {
            collect_defers_expr(*arm->m_Expr, out, depth);
        }
    }
}
} // namespace
const Type& Backend::lowered_result(const Function& f) {
    return f.m_AsyncOp ? f.m_AsyncOp->m_Type : f.m_Result;
}
bool Backend::is_async_defer(const Stmt& st) {
    if (st.m_Kind != Stmt::Kind::Defer || !st.m_Body) {
        return false;
    }
    const Stmt* inner = st.m_Body.Get();
    return inner->m_Kind != Stmt::Kind::Block && inner->m_Expr && inner->m_Expr->m_Kind == Expr::Kind::Await;
}
void Backend::lower_async_constructor(const Function& f) {
    // L10.10: `async fn main` and async closures reuse this constructor path uniformly
    // (0-param `main` produces a zeroed state-0 `main$op`; capturing closures store `$env`).
    const auto& op = *f.m_AsyncOp;
    auto out = result_slot ? result_slot : fn.stack_slot("%opslot", ir(op.m_Type));
    fn.memset0(out); // state 0, every drop flag clear
    if (!f.m_Parameters.empty()) {
        for (const auto& slot : op.m_AsyncSlots) {
            if (slot.m_Symbol < 0) {
                continue;
            }
            const auto parameter =
                std::find_if(f.m_Parameters.begin(), f.m_Parameters.end(),
                             [&](const Agni::Parameter& p) { return p.m_Symbol == slot.m_Symbol; });
            if (parameter == f.m_Parameters.end()) {
                continue;
            }
            auto& local = locals.at(slot.m_Symbol);
            copy(fn.field(out, slot.m_Value), local.slot);
            if (slot.m_Flag != SIZE_MAX) {
                // The frame owns the argument now: the constructor's own exit must not drop it.
                fn.store(fn.boolean(false), local.live);
                fn.store(fn.boolean(true), fn.field(out, slot.m_Flag));
            }
        }
    }
    cleanup_from(0);
    if (result_indirect) {
        fn.ret();
    } else if (result_slot) {
        fn.ret(direct_result());
    } else {
        fn.ret(fn.load(out));
    }
}
void Backend::lower_async_poll(const Function& p) {
    const auto& f = *p.m_AsyncBody;
    const auto& op = *f.m_AsyncOp;
    current_result = f.m_Result;
    partial_moves = &f.m_PartialMoves;
    auto& frame = async_frame.emplace();
    frame.body = &f;
    frame.passing = returning(p.m_Result);
    frame.done = false;
    const auto self = fn.load(locals.at(p.m_Parameters[0].m_Symbol).slot);
    frame.cx = fn.load(locals.at(p.m_Parameters[1].m_Symbol).slot);
    const auto base = Addr::assume(types, self, ir(op.m_Type));
    // Every frame address is computed here, in the entry block, so it dominates each resume.
    std::vector<const Stmt*> defers;
    if (f.m_Body) {
        collect_defers_stmt(*f.m_Body, defers);
    }
    frame.state = fn.field(base, 0);
    for (const auto& slot : op.m_AsyncSlots) {
        if (slot.m_Symbol == -1) {
            const auto& fname = op.m_Fields[slot.m_Value].m_Name;
            if (fname == "$defer_cont") {
                frame.defer_cont = fn.field(base, slot.m_Value);
            } else if (fname == "$result") {
                frame.result_buf = fn.field(base, slot.m_Value);
                if (slot.m_Flag != SIZE_MAX) {
                    frame.result_live = fn.field(base, slot.m_Flag);
                }
            } else if (fname.rfind("$al_state$", 0) == 0) {
                const int sym = std::stoi(fname.substr(10));
                auto& al = frame.async_lets[sym];
                al.symbol = sym;
                al.state_slot = fn.field(base, slot.m_Value);
                frame.async_let_order.push_back(sym);
            } else if (fname.rfind("$al_res$", 0) == 0) {
                const int sym = std::stoi(fname.substr(8));
                auto& al = frame.async_lets[sym];
                al.symbol = sym;
                al.out_type = op.m_Fields[slot.m_Value].m_Type;
                al.res_slot = fn.field(base, slot.m_Value);
                if (slot.m_Flag != SIZE_MAX) {
                    al.res_live = fn.field(base, slot.m_Flag);
                }
            }
            continue;
        }
        if (slot.m_Symbol <= -2 && slot.m_Flag != SIZE_MAX) {
            const size_t idx = static_cast<size_t>(-2 - slot.m_Symbol);
            if (idx < defers.size()) {
                frame.defer_flags.emplace(defers[idx], fn.field(base, slot.m_Flag));
            }
            continue;
        }
        if (slot.m_Symbol < 0) {
            continue;
        }
        Local local;
        local.slot = fn.field(base, slot.m_Value);
        if (slot.m_Flag != SIZE_MAX) {
            local.live = fn.field(base, slot.m_Flag);
        }
        frame.slots.emplace(slot.m_Symbol, local);
    }
    frame.poll_slot = result_slot ? result_slot : fn.stack_slot("%pollslot", ir(p.m_Result));
    const bool empty = f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name == "void";
    frame.poll_payload = empty ? Addr{} : fn.field(frame.poll_slot, 1, 0);
    result_slot = (!empty && frame.result_buf.ptr) ? frame.result_buf : frame.poll_payload;
    result_indirect = false;
    const auto start = label(), invalid = label();
    frame.resumes.reserve(op.m_AsyncStates);
    std::vector<std::pair<Value, std::string>> cases;
    cases.reserve(op.m_AsyncStates + 1);
    cases.emplace_back(fn.integer(types.i32(), "0"), start);
    for (size_t k = 1; k <= op.m_AsyncStates; ++k) {
        frame.resumes.push_back(label());
        cases.emplace_back(fn.integer(types.i32(), std::to_string(k)), frame.resumes.back());
    }
    frame.begun.assign(op.m_AsyncStates, false);
    fn.switch_(fn.load(frame.state), invalid, cases);
    // A poll after `ready` (or of a corrupted frame) is a contract violation (D1084).
    begin(invalid);
    guard(fn.boolean(true), "P0012", f.m_Span);
    fn.unreachable();
    begin(start);
    for (size_t i = 0; i < f.m_Parameters.size(); ++i) {
        const auto& parameter = f.m_Parameters[i];
        auto& local = locals[parameter.m_Symbol] = frame.slots.at(parameter.m_Symbol);
        if (debug()) {
            debug_variable(parameter.m_Name, parameter.m_Span.m_Start, parameter.m_Type, local.slot.ptr, 0);
        }
        if (parameter.m_Type.NeedsCleanup()) {
            moved_slots(parameter.m_Symbol);
            scopes.back().push_back(local_resource(parameter.m_Symbol, parameter.m_Type));
        }
    }
    statement(*f.m_Body);
    if (!fn.ended()) {
        finish_return(); // falling off a void body completes the operation
    }
    emit_async_defers();
    emit_async_lets();
    // A resume state the body never reached (an await after a `return`) is dead.
    for (size_t k = 0; k < frame.resumes.size(); ++k) {
        if (!frame.begun[k]) {
            begin(frame.resumes[k]);
            fn.unreachable();
        }
    }
    async_frame.reset();
}
bool Backend::async_local(int symbol) {
    if (!async_frame) {
        return false;
    }
    const auto found = async_frame->slots.find(symbol);
    if (found == async_frame->slots.end()) {
        return false;
    }
    locals[symbol] = found->second;
    return true;
}
void Backend::async_return() {
    auto& frame = *async_frame;
    if (frame.passing == Passing::Indirect) {
        fn.ret();
    } else if (frame.passing == Passing::Direct) {
        const auto saved = result_slot;
        result_slot = frame.poll_slot;
        fn.ret(direct_result());
        result_slot = saved;
    } else {
        fn.ret(fn.load(frame.poll_slot));
    }
    fn.set_ended(true);
}
void Backend::async_complete() {
    auto& frame = *async_frame;
    if (frame.result_live.ptr) {
        fn.store(fn.boolean(true), frame.result_live);
    }
    flush_temporaries();
    cleanup_from(0);
    if (frame.result_buf.ptr && frame.poll_payload.ptr) {
        if (memory(frame.body->m_Result)) {
            copy(frame.poll_payload, frame.result_buf);
        } else {
            fn.store(fn.load(frame.result_buf), frame.poll_payload);
        }
        if (frame.result_live.ptr) {
            fn.store(fn.boolean(false), frame.result_live);
        }
    }
    fn.store(fn.integer(types.i32(), "0"), fn.field(frame.poll_slot, 0));
    fn.store(fn.integer(types.i32(), std::to_string(Structure::k_AsyncDone)), frame.state);
    async_return();
}
void Backend::async_return_statement(const Stmt& st) {
    if (st.m_Expr) {
        if (st.m_Expr->m_Type.m_Form == Type::Form::Named && st.m_Expr->m_Type.m_Name == "void") {
            expression(*st.m_Expr);
        } else if (memory(st.m_Expr->m_Type)) {
            into(*st.m_Expr, result_slot);
        } else {
            fn.store(expression(*st.m_Expr), result_slot);
        }
        consume(*st.m_Expr);
    }
    async_complete();
}
void Backend::call_into_slot(const std::string& link_name, const std::vector<Arg>& args,
                             const Addr& dest) {
    const auto& target_fn = *partition.functions.at(link_name);
    const auto& callee = module.callee(link_name);
    const auto value = fn.call(callee, args, callee.sret ? &dest : nullptr);
    if (!callee.sret && value &&
        !(target_fn.m_Result.m_Form == Type::Form::Named && target_fn.m_Result.m_Name == "void")) {
        if (returning(target_fn.m_Result) == Passing::Direct) {
            fn.store_leaves(*value, dest);
        } else {
            fn.store(*value, dest);
        }
    }
}
void Backend::init_async_let(const Stmt& st) {
    auto& frame = *async_frame;
    const bool first_emit = locals.count(st.m_Symbol) == 0;
    local_slot(st.m_Symbol, st.m_Type);
    const auto& local = locals.at(st.m_Symbol);
    if (debug() && first_emit) {
        debug_variable(st.m_Name, st.m_Span.m_Start, st.m_Type, local.slot.ptr, 0);
    }
    auto& al = frame.async_lets.at(st.m_Symbol);
    al.child_type = st.m_Type;
    if (st.m_Condition) {
        al.out_type = st.m_Condition->m_Type;
        al.poll_link = st.m_Condition->m_LinkName;
        if (st.m_Condition->m_Args.size() >= 2) {
            al.cancel_new_link = st.m_Condition->m_Args[0]->m_LinkName;
            al.cancel_scope_type = st.m_Condition->m_Args[0]->m_Type;
            al.cancel_scope_link = st.m_Condition->m_Args[1]->m_LinkName;
        }
    }
    if (al.drain_entry.empty()) {
        al.drain_entry = label();
    }
    if (memory(st.m_Type)) {
        into(*st.m_Expr, local.slot);
    } else {
        fn.store(expression(*st.m_Expr), local.slot);
    }
    consume(*st.m_Expr);
    if (st.m_Type.NeedsCleanup()) {
        fn.store(fn.boolean(true), local.live);
        reset_moved(st.m_Symbol);
    }
    flush_temporaries();
    fn.store(fn.integer(types.i8(), "1"), al.state_slot);
    scopes.back().push_back(CleanupAction::for_async_let(st.m_Symbol));
    poll_async_let_step(st.m_Symbol);
}
void Backend::poll_async_let_step(int symbol) {
    auto& frame = *async_frame;
    const auto& al = frame.async_lets.at(symbol);
    const auto active = label(), ready = label(), after = label();
    const auto is_running = fn.icmp(Pred::Eq, fn.load(al.state_slot), fn.integer(types.i8(), "1"));
    fn.br(is_running, active, after);
    begin(active);
    const auto& poll_fn = *partition.functions.at(al.poll_link);
    const auto polled = scratch(poll_fn.m_Result);
    const auto& child_local = locals.at(symbol);
    call_into_slot(al.poll_link, {Arg(child_local.slot.value(types)), Arg(frame.cx)}, polled);
    const auto is_ready =
        fn.icmp(Pred::Eq, fn.load(fn.field(polled, 0)), fn.integer(types.i32(), "0"));
    fn.br(is_ready, ready, after);
    begin(ready);
    if (!(al.out_type.m_Form == Type::Form::Named && al.out_type.m_Name == "void")) {
        const auto payload = fn.field(polled, 1, 0);
        if (memory(al.out_type)) {
            copy(al.res_slot, payload);
        } else {
            fn.store(fn.load(payload), al.res_slot);
        }
        if (al.out_type.NeedsCleanup() && al.res_live.ptr) {
            fn.store(fn.boolean(true), al.res_live);
        }
    }
    if (al.child_type.NeedsCleanup() && child_local.live.ptr) {
        fn.store(fn.boolean(false), child_local.live);
        drop_at(al.child_type, child_local.slot);
    }
    fn.store(fn.integer(types.i8(), "2"), al.state_slot);
    fn.jump(after);
    begin(after);
}
void Backend::poll_active_async_lets(int skip_symbol) {
    for (const auto& scope : scopes) {
        for (const auto& action : scope) {
            if (action.async_let_symbol >= 0 && action.async_let_symbol != skip_symbol) {
                poll_async_let_step(action.async_let_symbol);
            }
        }
    }
}
void Backend::await_binding(const Stmt& st, bool shielded) {
    auto& frame = *async_frame;
    const auto& awaited = *st.m_Expr;
    const auto& operand = *awaited.m_Args[0];
    local_slot(st.m_Symbol, st.m_Type);
    int async_let_sym = -1;
    if (operand.m_Kind == Expr::Kind::Move && !operand.m_Args.empty() &&
        operand.m_Args[0]->m_Kind == Expr::Kind::Name && frame.async_lets.contains(operand.m_Args[0]->m_Symbol)) {
        async_let_sym = operand.m_Args[0]->m_Symbol;
    } else if (operand.m_Kind == Expr::Kind::Name && frame.async_lets.contains(operand.m_Symbol)) {
        async_let_sym = operand.m_Symbol;
    }
    const bool is_async_let = async_let_sym >= 0;
    const auto& local = locals.at(st.m_Symbol);
    std::string fast_take, need_poll, done_await;
    if (is_async_let) {
        const auto& al = frame.async_lets.at(async_let_sym);
        fast_take = label();
        need_poll = label();
        done_await = label();
        const auto is_ready =
            fn.icmp(Pred::Eq, fn.load(al.state_slot), fn.integer(types.i8(), "2"));
        fn.br(is_ready, fast_take, need_poll);
        begin(fast_take);
        fn.store(fn.integer(types.i8(), "3"), al.state_slot);
        if (!(st.m_Type.m_Form == Type::Form::Named && st.m_Type.m_Name == "void")) {
            if (memory(st.m_Type)) {
                copy(local.slot, al.res_slot);
            } else {
                fn.store(fn.load(al.res_slot), local.slot);
            }
            if (al.res_live.ptr) {
                fn.store(fn.boolean(false), al.res_live);
            }
        }
        fn.jump(done_await);
        begin(need_poll);
    }
    const size_t k = ++frame.next_state;
    if (k > frame.resumes.size()) {
        fail_internal("internal error: more await states than the transform counted");
        return;
    }
    const bool owned = !operand.m_IsPlace && !is_async_let;
    if (owned) {
        // The child operation lives in its frame slot until it is ready (or the frame drops).
        local_slot(awaited.m_Symbol, operand.m_Type);
        const auto& child = locals.at(awaited.m_Symbol);
        into(operand, child.slot);
        consume(operand);
        if (operand.m_Type.NeedsCleanup()) {
            fn.store(fn.boolean(true), child.live);
        }
        flush_temporaries();
    }
    const auto& resume = frame.resumes[k - 1];
    frame.begun[k - 1] = true;
    fn.jump(resume);
    begin(resume);
    if (options.debug == LoweringOptions::Debug::Full) {
        // A resume enters here from the dispatch switch, past every earlier declaration: the
        // frame locals declared so far are declared again (H1 rule: debuggable after a resume).
        const auto replay = frame.declared;
        for (const auto& variable : replay) {
            const auto [line, column] = source->Position(variable.at);
            sink.debug_variable(variable.name, line, column, *debug_type(variable.type),
                                variable.storage, 0);
        }
    }
    if (!shielded) {
        poll_active_async_lets(async_let_sym);
    }
    const auto child = is_async_let ? locals.at(async_let_sym).slot
                       : owned      ? locals.at(awaited.m_Symbol).slot
                                    : address(operand);
    const auto& poll_fn = *partition.functions.at(awaited.m_LinkName);
    const auto polled = scratch(poll_fn.m_Result);
    const Structure* cx_struct = shielded ? program.LangStruct(LangItem::Context) : nullptr;
    size_t scope_idx = SIZE_MAX;
    size_t shield_idx = SIZE_MAX;
    Type scope_type;
    if (cx_struct) {
        for (size_t i = 0; i < cx_struct->m_Fields.size(); ++i) {
            if (cx_struct->m_Fields[i].m_Name == "scope") {
                scope_idx = i;
                scope_type = cx_struct->m_Fields[i].m_Type;
            } else if (cx_struct->m_Fields[i].m_Name == "shielded_active") {
                shield_idx = i;
            }
        }
    }
    const bool use_shield =
        shielded && cx_struct && scope_idx != SIZE_MAX && shield_idx != SIZE_MAX;
    Addr cx_scope, cx_shield, saved_scope;
    Value prev_shield;
    if (use_shield) {
        const Addr cx_addr = frame_cx_addr(*cx_struct);
        cx_scope = fn.field(cx_addr, scope_idx);
        cx_shield = fn.field(cx_addr, shield_idx);
        saved_scope = scratch(scope_type);
        copy(saved_scope, cx_scope);
        fn.memset0(cx_scope);
        prev_shield = fn.load(cx_shield);
        fn.store(fn.boolean(true), cx_shield);
    }
    call_into_slot(awaited.m_LinkName, {Arg(child.value(types)), Arg(frame.cx)}, polled);
    if (use_shield) {
        if (scope_type.NeedsCleanup()) {
            drop_at(scope_type, cx_scope);
        }
        copy(cx_scope, saved_scope);
    }
    const auto pending =
        fn.icmp(Pred::Eq, fn.load(fn.field(polled, 0)), fn.integer(types.i32(), "1"));
    const auto suspend = label(), ready = label();
    fn.br(pending, suspend, ready);
    begin(suspend);
    if (use_shield) {
        fn.store(fn.boolean(true), cx_shield);
    }
    fn.store(fn.integer(types.i32(), std::to_string(k)), frame.state);
    fn.store(fn.integer(types.i32(), "1"), fn.field(frame.poll_slot, 0));
    async_return();
    begin(ready);
    if (use_shield) {
        fn.store(prev_shield, cx_shield);
    }
    if (is_async_let) {
        fn.store(fn.integer(types.i8(), "3"), frame.async_lets.at(async_let_sym).state_slot);
    }
    if (!(st.m_Type.m_Form == Type::Form::Named && st.m_Type.m_Name == "void")) {
        const auto payload = fn.field(polled, 1, 0);
        if (memory(st.m_Type)) {
            copy(local.slot, payload);
        } else {
            fn.store(fn.load(payload), local.slot);
        }
    }
    if (is_async_let) {
        const auto& al = frame.async_lets.at(async_let_sym);
        if (al.child_type.NeedsCleanup()) {
            const auto& child_local = locals.at(async_let_sym);
            if (child_local.live.ptr) {
                fn.store(fn.boolean(false), child_local.live);
            }
            drop_at(al.child_type, child_local.slot);
        }
        fn.jump(done_await);
        begin(done_await);
    } else if (owned && operand.m_Type.NeedsCleanup()) {
        const auto& done = locals.at(awaited.m_Symbol);
        fn.store(fn.boolean(false), done.live);
        drop_at(operand.m_Type, done.slot);
    }
    if (debug()) {
        debug_variable(st.m_Name, st.m_Span.m_Start, st.m_Type, local.slot.ptr, 0);
    }
    if (st.m_Type.NeedsCleanup()) {
        fn.store(fn.boolean(true), local.live);
        reset_moved(st.m_Symbol);
        scopes.back().push_back(local_resource(st.m_Symbol, st.m_Type));
    }
    flush_temporaries();
}
Addr Backend::frame_cx_addr(const Structure& cx_struct) {
    return Addr::assume(types, async_frame->cx, ir(cx_struct.m_Type));
}
void Backend::emit_async_defers() {
    auto& frame = *async_frame;
    for (const auto& target : frame.async_defer_order) {
        if (!target.defer_stmt || target.continuations.empty()) {
            continue;
        }
        const Stmt& st = *target.defer_stmt;
        const Stmt* inner = st.m_Body.Get();
        if (!inner || inner->m_Kind == Stmt::Kind::Block || !inner->m_Expr ||
            inner->m_Expr->m_Kind != Expr::Kind::Await) {
            continue;
        }
        begin(target.entry_label);
        fn.set_ended(false);
        fn.store(fn.boolean(false), deferred_calls.at(&st).flag);
        auto saved_temps = std::move(owned_temporaries);
        auto saved_pending = std::move(pending_temporaries);
        owned_temporaries.clear();
        pending_temporaries.clear();
        scopes.emplace_back();
        await_binding(*inner, true);
        if (!fn.ended()) {
            cleanup_from(scopes.size() - 1);
        } else {
            fn.set_ended(false);
        }
        scopes.pop_back();
        owned_temporaries = std::move(saved_temps);
        pending_temporaries = std::move(saved_pending);
        std::vector<std::pair<Value, std::string>> cases;
        cases.reserve(target.continuations.size());
        for (const auto& cont : target.continuations) {
            cases.emplace_back(fn.integer(types.i32(), std::to_string(cont.id)), cont.cont_label);
        }
        const auto bad = label();
        fn.switch_(fn.load(frame.defer_cont), bad, cases);
        begin(bad);
        fn.unreachable();
    }
    fn.set_ended(true);
}
void Backend::emit_async_lets() {
    auto& frame = *async_frame;
    for (const int sym : frame.async_let_order) {
        const auto& al = frame.async_lets.at(sym);
        if (al.continuations.empty() || al.drain_entry.empty()) {
            continue;
        }
        begin(al.drain_entry);
        fn.set_ended(false);
        const auto drain_bb = label(), drop_ready_bb = label(), switch_cont = label();
        const auto is_ready =
            fn.icmp(Pred::Eq, fn.load(al.state_slot), fn.integer(types.i8(), "2"));
        fn.br(is_ready, drop_ready_bb, drain_bb);

        begin(drop_ready_bb);
        if (!(al.out_type.m_Form == Type::Form::Named && al.out_type.m_Name == "void") &&
            al.out_type.NeedsCleanup()) {
            if (al.res_live.ptr) {
                fn.store(fn.boolean(false), al.res_live);
            }
            drop_at(al.out_type, al.res_slot);
        }
        fn.store(fn.integer(types.i8(), "3"), al.state_slot);
        fn.jump(switch_cont);

        begin(drain_bb);
        const size_t k = ++frame.next_state;
        if (k > frame.resumes.size()) {
            fail_internal("internal error: more async let drain states than counted");
            return;
        }
        const auto& resume = frame.resumes[k - 1];
        frame.begun[k - 1] = true;
        fn.jump(resume);
        begin(resume);
        if (options.debug == LoweringOptions::Debug::Full) {
            const auto replay = frame.declared;
            for (const auto& variable : replay) {
                const auto [line, column] = source->Position(variable.at);
                sink.debug_variable(variable.name, line, column, *debug_type(variable.type),
                                    variable.storage, 0);
            }
        }
        const Structure* cx_struct =
            (!al.cancel_new_link.empty() && !al.cancel_scope_link.empty() &&
             partition.functions.contains(al.cancel_new_link) &&
             partition.functions.contains(al.cancel_scope_link))
                ? program.LangStruct(LangItem::Context)
                : nullptr;
        size_t scope_idx = SIZE_MAX;
        Type scope_type;
        if (cx_struct) {
            for (size_t i = 0; i < cx_struct->m_Fields.size(); ++i) {
                if (cx_struct->m_Fields[i].m_Name == "scope") {
                    scope_idx = i;
                    scope_type = cx_struct->m_Fields[i].m_Type;
                    break;
                }
            }
        }
        const bool use_cancel_scope = cx_struct && scope_idx != SIZE_MAX;
        Addr cx_scope, saved_scope;
        if (use_cancel_scope) {
            const Addr cx_addr = frame_cx_addr(*cx_struct);
            cx_scope = fn.field(cx_addr, scope_idx);
            saved_scope = scratch(scope_type);
            copy(saved_scope, cx_scope);
            const auto cs_slot = scratch(al.cancel_scope_type);
            call_into_slot(al.cancel_new_link, {}, cs_slot);
            const auto cancelled_scope = scratch(scope_type);
            call_into_slot(al.cancel_scope_link, {Arg(cs_slot.value(types))}, cancelled_scope);
            if (al.cancel_scope_type.NeedsCleanup()) {
                drop_at(al.cancel_scope_type, cs_slot);
            }
            copy(cx_scope, cancelled_scope);
        }
        const auto& poll_fn = *partition.functions.at(al.poll_link);
        const auto polled = scratch(poll_fn.m_Result);
        const auto& child_local = locals.at(sym);
        call_into_slot(al.poll_link, {Arg(child_local.slot.value(types)), Arg(frame.cx)}, polled);
        if (use_cancel_scope) {
            if (scope_type.NeedsCleanup()) {
                drop_at(scope_type, cx_scope);
            }
            copy(cx_scope, saved_scope);
        }
        const auto pending =
            fn.icmp(Pred::Eq, fn.load(fn.field(polled, 0)), fn.integer(types.i32(), "1"));
        const auto suspend = label(), ready = label();
        fn.br(pending, suspend, ready);
        begin(suspend);
        fn.store(fn.integer(types.i32(), std::to_string(k)), frame.state);
        fn.store(fn.integer(types.i32(), "1"), fn.field(frame.poll_slot, 0));
        async_return();
        begin(ready);
        if (!(al.out_type.m_Form == Type::Form::Named && al.out_type.m_Name == "void") &&
            al.out_type.NeedsCleanup()) {
            drop_at(al.out_type, fn.field(polled, 1, 0));
        }
        if (al.child_type.NeedsCleanup() && child_local.live.ptr) {
            fn.store(fn.boolean(false), child_local.live);
            drop_at(al.child_type, child_local.slot);
        }
        fn.store(fn.integer(types.i8(), "3"), al.state_slot);
        fn.jump(switch_cont);

        begin(switch_cont);
        std::vector<std::pair<Value, std::string>> cases;
        cases.reserve(al.continuations.size());
        for (const auto& cont : al.continuations) {
            cases.emplace_back(fn.integer(types.i32(), std::to_string(cont.id)), cont.cont_label);
        }
        const auto bad = label();
        fn.switch_(fn.load(frame.defer_cont), bad, cases);
        begin(bad);
        fn.unreachable();
    }
    fn.set_ended(true);
}
void Backend::drop_async_frame(const Structure& op, const Addr& object) {
    std::vector<const Stmt*> defers;
    if (op.m_AsyncFn && op.m_AsyncFn->m_Body) {
        collect_defers_stmt(*op.m_AsyncFn->m_Body, defers);
    }
    const bool has_defers =
        !defers.empty() && std::any_of(op.m_AsyncSlots.begin(), op.m_AsyncSlots.end(),
                                       [&](const Structure::AsyncSlot& s) {
                                           if (s.m_Symbol > -2 || s.m_Flag == SIZE_MAX) {
                                               return false;
                                           }
                                           const size_t idx = static_cast<size_t>(-2 - s.m_Symbol);
                                           return idx < defers.size() &&
                                                  !is_async_defer(*defers[idx]);
                                       });
    if (has_defers) {
        auto saved_frame = std::move(async_frame);
        auto saved_locals = std::move(locals);
        const auto saved_partial = partial_moves;
        auto saved_deferred = std::move(deferred_calls);
        auto saved_scopes = std::move(scopes);
        auto saved_pending = std::move(pending_temporaries);
        auto saved_temps = std::move(owned_temporaries);
        const bool saved_artificial = in_artificial;
        const bool saved_async_drop = in_async_drop;
        const size_t saved_unit = current_unit;
        Source* const saved_source = source;
        const Addr saved_source_global = source_global;
        auto saved_projections = std::move(projections);
        projections.clear();
        size_t op_unit = SIZE_MAX;
        for (size_t u = 0; u < program.m_Units.size(); ++u) {
            if (program.m_Units[u].get() == op.m_GenericUnit ||
                (!op.m_GenericUnit && program.m_Units[u]->m_Module.m_Name == op.m_ModuleName)) {
                op_unit = u;
                break;
            }
        }
        if (op_unit < program.m_Units.size()) {
            const auto& unit = *program.m_Units[op_unit];
            current_unit = op_unit;
            source = unit.m_Source;
            auto& drop_file = drop_sources[op_unit];
            if (!drop_file) {
                const auto path =
                    RemapSourcePath(unit.m_RuntimePath.empty() ? unit.m_Source->m_Path : unit.m_RuntimePath,
                               options.remap);
                const std::string src_sym = (cgu.std_instances || unit.m_ShippedStd)
                                                ? "@.source.drop." + unit.m_Module.m_Name
                                                : "@.source.drop." + std::to_string(op_unit);
                drop_file =
                    module.global(src_sym, "private unnamed_addr constant",
                                  types.array(path.size() + 1, types.i8()), Init::bytes(path));
            }
            source_global = drop_file;
        }
        async_frame.reset();
        locals.clear();
        deferred_calls.clear();
        scopes.clear();
        pending_temporaries.clear();
        owned_temporaries.clear();
        in_artificial = true;
        in_async_drop = true;
        auto& frame = async_frame.emplace();
        frame.body = op.m_AsyncFn;
        partial_moves = &op.m_AsyncFn->m_PartialMoves;
        for (const auto& slot : op.m_AsyncSlots) {
            if (slot.m_Symbol >= 0) {
                Local local;
                local.slot = fn.field(object, slot.m_Value);
                if (slot.m_Flag != SIZE_MAX) {
                    local.live = fn.field(object, slot.m_Flag);
                }
                frame.slots.emplace(slot.m_Symbol, local);
                locals.emplace(slot.m_Symbol, local);
                if (op.m_Fields[slot.m_Value].m_Type.NeedsCleanup()) {
                    moved_slots(slot.m_Symbol);
                }
            } else if (slot.m_Symbol <= -2 && slot.m_Flag != SIZE_MAX) {
                const size_t idx = static_cast<size_t>(-2 - slot.m_Symbol);
                if (idx < defers.size() && !is_async_defer(*defers[idx])) {
                    deferred_calls.emplace(defers[idx],
                                           DeferredSlot{fn.field(object, slot.m_Flag), {}, {}});
                }
            }
        }
        for (size_t i = op.m_AsyncSlots.size(); i > 0; --i) {
            const auto& slot = op.m_AsyncSlots[i - 1];
            if (slot.m_Symbol <= -2 && slot.m_Flag != SIZE_MAX) {
                const size_t idx = static_cast<size_t>(-2 - slot.m_Symbol);
                if (idx < defers.size()) {
                    if (is_async_defer(*defers[idx])) {
                        fn.store(fn.boolean(false), fn.field(object, slot.m_Flag));
                    } else {
                        cleanup_deferred(*defers[idx]);
                    }
                }
                continue;
            }
            if (slot.m_Flag == SIZE_MAX) {
                continue;
            }
            ResourceSlot resource{fn.field(object, slot.m_Value), fn.field(object, slot.m_Flag),
                                  op.m_Fields[slot.m_Value].m_Type};
            guarded_drop(resource);
        }
        projections = std::move(saved_projections);
        source_global = saved_source_global;
        source = saved_source;
        current_unit = saved_unit;
        in_async_drop = saved_async_drop;
        in_artificial = saved_artificial;
        async_frame = std::move(saved_frame);
        locals = std::move(saved_locals);
        partial_moves = saved_partial;
        deferred_calls = std::move(saved_deferred);
        scopes = std::move(saved_scopes);
        pending_temporaries = std::move(saved_pending);
        owned_temporaries = std::move(saved_temps);
        return;
    }
    for (size_t i = op.m_AsyncSlots.size(); i > 0; --i) {
        const auto& slot = op.m_AsyncSlots[i - 1];
        if (slot.m_Flag == SIZE_MAX || slot.m_Symbol <= -2) {
            continue;
        }
        ResourceSlot resource{fn.field(object, slot.m_Value), fn.field(object, slot.m_Flag),
                              op.m_Fields[slot.m_Value].m_Type};
        guarded_drop(resource);
    }
}
} // namespace Agni::Lowering
