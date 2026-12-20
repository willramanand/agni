#include "sema/body/ClosureContext.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "sema/body/ClosureBorrows.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestInference()
{
    const Type k_Value{"u32"};
    const Type k_Result{"bool"};
    const Type k_Sig = Type::FnInterfaceType("Fn", {k_Value}, k_Result);
    const Type k_Expected = Type::Compose(Type::Form::SharedReference, k_Sig);
    const Type k_Other = Type::FunctionPointer({k_Result}, k_Value);
    const auto k_Context = ClosureContextOf(&k_Expected, &k_Other);
    Require(k_Context.m_Params && k_Context.m_Params->at(0) == k_Value && k_Context.m_Result == k_Result,
            "callback signature overrode expected type");
    const auto k_Partial = Type::FunctionPointer({k_Value}, Type{""});
    const auto k_Combined = ClosureContextOf(&k_Partial, &k_Other);
    Require(k_Combined.m_Params && k_Combined.m_Params->at(0) == k_Value && k_Combined.m_Result == k_Value,
            "missing callback result");
    Function closure;
    closure.m_Closure = true;
    closure.m_Parameters.emplace_back();
    closure.m_Parameters[0].m_Name = "arg";
    closure.m_Parameters[0].m_Type = Type{""};
    closure.m_Result = k_Result;
    Require(ClosureNeedsInference(closure), "omitted parameter ignored");
    Function outer;
    outer.m_Generics.emplace_back();
    outer.m_Generics[0].m_Name = "T";
    Type t{"T"};
    t.m_Form = Type::Form::Parameter;
    const Type k_Generic = Type::FunctionPointer({t}, k_Result);
    Source source;
    Require(FillClosureContext(source, &outer, closure, ClosureContextOf(&k_Generic, nullptr), {}) &&
                closure.m_Generics.at(0).m_Name == "T" && closure.m_Parameters[0].m_Type == t &&
                !ClosureNeedsInference(closure),
            "generic context lost");
    Require(!FillClosureContext(source, nullptr, closure, k_Context, {}) && closure.m_Parameters[0].m_Type == t,
            "explicit type overwritten");
    Function mismatch;
    mismatch.m_Parameters.resize(2);
    mismatch.m_Parameters[0].m_Type = Type{""};
    ClearThreadBail();
    FillClosureContext(source, nullptr, mismatch, k_Context, {1, 3});
    const bool k_Stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Stopped && source.m_Diagnostics.at(0).m_Code == "E0102" && source.m_Diagnostics[0].m_Span.m_Start == 1,
            "arity diagnostic changed");
}
void ExpectRejected(Function& closure, const Type& result, std::string_view rule)
{
    Source source;
    source.m_Text = "closure";
    ClearThreadBail();
    ValidateClosureBorrowResult(source, closure, result);
    const bool k_Stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Stopped && source.m_Diagnostics.size() == 1 && source.m_Diagnostics[0].m_Facts &&
                source.m_Diagnostics[0].m_Facts->m_Rule == rule,
            "wrong closure result diagnostic");
}
void TestLoanSources()
{
    const Type k_Shared = Type::Compose(Type::Form::SharedReference, Type{"u32"});
    const Type k_Exclusive = Type::Compose(Type::Form::MutableReference, Type{"u32"});
    Function closure;
    closure.m_Span = {0, 7};
    closure.m_Parameters.resize(3);
    closure.m_Parameters[0].m_Name = "$env";
    closure.m_Parameters[0].m_Type = k_Shared;
    closure.m_Parameters[1].m_Name = "left";
    closure.m_Parameters[1].m_Type = k_Shared;
    closure.m_Parameters[2].m_Name = "right";
    closure.m_Parameters[2].m_Type = k_Exclusive;
    Source source;
    ValidateClosureBorrowResult(source, closure, k_Exclusive);
    Require(closure.m_BorrowSource == 1 && closure.m_BorrowSourcesMore &&
                *closure.m_BorrowSourcesMore == std::vector<size_t>{2},
            "inference counted environment or ignored additional exclusive source");
    closure.m_BorrowSource.reset();
    closure.m_BorrowSourcesMore.reset();
    closure.m_BorrowFrom = "self";
    ValidateClosureBorrowResult(source, closure, k_Shared);
    Require(closure.m_BorrowSource == 0, "explicit self did not name the environment");
    ExpectRejected(closure, k_Exclusive, "borrow.exclusive-input");
    closure.m_BorrowSource.reset();
    closure.m_BorrowFromMore = {"self"};
    ExpectRejected(closure, k_Shared, "borrow.duplicate-input");
    closure.m_BorrowSource.reset();
    closure.m_BorrowFrom = "missing";
    ExpectRejected(closure, k_Shared, "borrow.invalid-input");
    closure.m_BorrowSource.reset();
    closure.m_BorrowFrom.clear();
    closure.m_BorrowFromMore.clear();
    closure.m_Parameters.resize(1);
    ExpectRejected(closure, k_Exclusive, "borrow.missing-input");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestInference();
        Agni::TestLoanSources();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
