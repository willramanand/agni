#pragma once

#include "base/OriginWork.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni::async_internal {

bool expression_awaits(const Expr& e);
bool statement_awaits(const Stmt& st);
bool arm_awaits(const MatchArm& arm);
bool is_defer_await(const Stmt& st);
bool expression_calls(const Expr& e);
void each_symbol(const Expr& e, const std::function<void(int)>& visit);
void each_symbol(const Stmt& st, const std::function<void(int)>& visit);
std::string not_across_await_type(const Program& program, const Type& type);
// A frame holding its own operation by value (directly or through a child's frame) has no
// finite size: a recursive `async fn` must box the recursive call.
bool frame_holds_self(const Type& type, const Structure& target,
                      std::set<const Structure*>& open, const Program& program);

class Transform {
    Program& program;
    Source& source;
    Function& f;
    int next = 0;
    size_t awaits = 0;
    size_t transform_defer_depth = 0;
    bool has_defer_await = false;
    bool has_async_let = false;
    std::unordered_map<int, const Stmt*> async_let_stmts;
    std::vector<const Stmt*> async_let_order;

    enum class BailKind : uint8_t { kNone, kStop };
    BailKind bail_ = BailKind::kNone;

    void record_stop(Diagnostic&& diagnostic);
    void fail_nonthrowing(std::string code, std::string message, Span span);

    // Lifting helpers (AsyncLifting.cpp).
    void refuse(const std::string& what, Span span);
    static E read(const Stmt& binding, Span span);
    void suspension(Stmt& st, std::vector<S>& before);
    S local(const std::string& name, E value);
    static bool if_awaits(const Expr& e);
    static bool holds_awaiting_if(const Expr& e);
    static bool inert(const Expr& e);
    static bool copied_read(const Expr& e);
    void if_arms(Expr& e, std::vector<S>& before);
    void lift(E& e, std::vector<S>& before, bool conditional);
    void nested(S& body);
    void statement(S& st, std::vector<S>& before);
    void block(std::vector<S>& statements);

    // Frame collection & suspension checks (AsyncFrame.cpp).
    std::vector<std::pair<int, std::pair<std::string, Type>>> frame;
    std::set<int> seen;
    void slot(int symbol, const std::string& name, const Type& type);
    struct Conflict {
        std::string name;
        const Type* type;
        ThreadMarker marker;
    };
    std::optional<Conflict> conflict;
    bool transfer = false;
    bool share = false;
    struct GuardBinding {
        int symbol = -1;
        std::string name;
        Type type;
        std::string guard_type;
        size_t scope_depth = 0;
        int branch_depth = 0;
    };
    std::vector<GuardBinding> guard_bindings;
    std::map<int, size_t> guard_decl_scope;
    size_t guard_scope_depth = 0;
    int guard_branch_depth = 0;
    size_t defer_depth = 0;
    size_t next_defer = 0;
    void pop_guards(size_t depth);
    void retain(const std::string& name, const Type& type, int symbol = -1);
    void check_suspension_site(Span span, const Type& op_type, const std::string& label,
                               const char* construct);
    void check_child(const Expr& e);
    void collect(const Stmt& st, bool arm_scope = false);
    void collect(const Expr& e);

  public:
    Transform(Program& program, Source& source, Function& f)
        : program(program), source(source), f(f) {}
    bool aborted() const noexcept { return bail_ != BailKind::kNone; }
    BailKind bail_kind() const noexcept { return bail_; }
    void clear_bail() noexcept { bail_ = BailKind::kNone; }
    void check_suspensions(OriginCounters counters);
    void run(OriginCounters counters);
};

}  // namespace Agni::async_internal
