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

namespace Agni::AsyncInternal
{

auto ExpressionAwaits(const Expr& e) -> bool;
auto StatementAwaits(const Stmt& st) -> bool;
auto ArmAwaits(const MatchArm& arm) -> bool;
auto IsDeferAwait(const Stmt& st) -> bool;
auto ExpressionCalls(const Expr& e) -> bool;
void EachSymbol(const Expr& e, const std::function<void(int)>& visit);
void EachSymbol(const Stmt& st, const std::function<void(int)>& visit);
auto NotAcrossAwaitType(const Program& program, const Type& type) -> std::string;
// A frame holding its own operation by value (directly or through a child's frame) has no
// finite size: a recursive `async fn` must box the recursive call.
auto FrameHoldsSelf(const Type& type, const Structure& target, std::set<const Structure*>& open, const Program& program)
    -> bool;

class Transform
{
    Program& m_Program;
    Source& m_Source;
    Function& m_F;
    int m_Next = 0;
    int m_GuardBranchDepth = 0;
    size_t m_Awaits = 0;
    size_t m_TransformDeferDepth = 0;
    bool m_HasDeferAwait = false;
    bool m_HasAsyncLet = false;
    std::unordered_map<int, const Stmt*> m_AsyncLetStmts;
    std::vector<const Stmt*> m_AsyncLetOrder;

    enum class BailKind : uint8_t
    {
        None,
        Stop
    };
    BailKind m_Bail = BailKind::None;

    void RecordStop(Diagnostic&& diagnostic);
    void FailNonthrowing(std::string code, std::string message, Span span);

    // Lifting helpers (AsyncLifting.cpp).
    void Refuse(const std::string& what, Span span);
    static auto Read(const Stmt& binding, Span span) -> E;
    void Suspension(Stmt& st, std::vector<S>& before);
    auto Local(const std::string& name, E value) -> S;
    static auto IfAwaits(const Expr& e) -> bool;
    static auto HoldsAwaitingIf(const Expr& e) -> bool;
    static auto Inert(const Expr& e) -> bool;
    static auto CopiedRead(const Expr& e) -> bool;
    void IfArms(Expr& e, std::vector<S>& before);
    void Lift(E& e, std::vector<S>& before, bool conditional);
    void Nested(S& body);
    void Statement(S& st, std::vector<S>& before);
    void Block(std::vector<S>& statements);

    // Frame collection & suspension checks (AsyncFrame.cpp).
    std::vector<std::pair<int, std::pair<std::string, Type>>> m_Frame;
    std::set<int> m_Seen;
    void Slot(int symbol, const std::string& name, const Type& type);
    struct Conflict
    {
        std::string m_Name;
        const Type* m_Type;
        ThreadMarker m_Marker{};
    };
    std::optional<Conflict> m_Conflict;
    bool m_Transfer = false;
    bool m_Share = false;
    bool m_StackOnly = false;
    struct GuardBinding
    {
        int m_Symbol = -1;
        std::string m_Name;
        Type m_Type;
        std::string m_GuardType;
        size_t m_ScopeDepth = 0;
        int m_BranchDepth = 0;
    };
    std::vector<GuardBinding> m_GuardBindings;
    std::map<int, size_t> m_GuardDeclScope;
    size_t m_GuardScopeDepth = 0;
    size_t m_DeferDepth = 0;
    size_t m_NextDefer = 0;
    void PopGuards(size_t depth);
    void Retain(const std::string& name, const Type& type, int symbol = -1);
    void CheckSuspensionSite(Span span, const Type& opType, const std::string& label, const char* construct);
    void CheckChild(const Expr& e);
    void Collect(const Stmt& st, bool armScope = false);
    void Collect(const Expr& e);

public:
    Transform(Program& program, Source& source, Function& f) : m_Program(program), m_Source(source), m_F(f)
    {
    }
    [[nodiscard]]
    auto Aborted() const noexcept -> bool
    {
        return m_Bail != BailKind::None;
    }
    [[nodiscard]]
    auto CurrentBail() const noexcept -> BailKind
    {
        return m_Bail;
    }
    void ClearBail() noexcept
    {
        m_Bail = BailKind::None;
    }
    void CheckSuspensions(OriginCounters counters);
    void Run(OriginCounters counters);
};

} // namespace Agni::AsyncInternal
