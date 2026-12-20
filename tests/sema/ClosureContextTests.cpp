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

namespace Agni {
namespace {
using testing::Require;
void TestInference() {
  const Type value{"u32"};
  const Type result{"bool"};
  const Type sig = Type::FnInterfaceType("Fn", {value}, result);
  const Type expected = Type::Compose(Type::Form::SharedReference, sig);
  const Type other = Type::FunctionPointer({result}, value);
  const auto context = ClosureContextOf(&expected, &other);
  Require(context.params && context.params->at(0) == value &&
              context.result == result,
          "callback signature overrode expected type");
  const auto partial = Type::FunctionPointer({value}, Type{""});
  const auto combined = ClosureContextOf(&partial, &other);
  Require(combined.params && combined.params->at(0) == value &&
              combined.result == value,
          "missing callback result");
  Function closure;
  closure.m_Closure = true;
  closure.m_Parameters.emplace_back();
  closure.m_Parameters[0].m_Name = "arg";
  closure.m_Parameters[0].m_Type = Type{""};
  closure.m_Result = result;
  Require(ClosureNeedsInference(closure), "omitted parameter ignored");
  Function outer;
  outer.m_Generics.emplace_back();
  outer.m_Generics[0].m_Name = "T";
  Type t{"T"};
  t.m_Form = Type::Form::Parameter;
  const Type generic = Type::FunctionPointer({t}, result);
  Source source;
  Require(FillClosureContext(source, &outer, closure,
                             ClosureContextOf(&generic, nullptr), {}) &&
              closure.m_Generics.at(0).m_Name == "T" &&
              closure.m_Parameters[0].m_Type == t &&
              !ClosureNeedsInference(closure),
          "generic context lost");
  Require(!FillClosureContext(source, nullptr, closure, context, {}) &&
              closure.m_Parameters[0].m_Type == t,
          "explicit type overwritten");
  Function mismatch;
  mismatch.m_Parameters.resize(2);
  mismatch.m_Parameters[0].m_Type = Type{""};
  ClearThreadBail();
  FillClosureContext(source, nullptr, mismatch, context, {1, 3});
  const bool stopped = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(stopped && source.m_Diagnostics.at(0).m_Code == "E0102" &&
              source.m_Diagnostics[0].m_Span.m_Start == 1,
          "arity diagnostic changed");
}
void ExpectRejected(Function& closure, const Type& result,
                    std::string_view rule) {
  Source source;
  source.m_Text = "closure";
  ClearThreadBail();
  ValidateClosureBorrowResult(source, closure, result);
  const bool stopped = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(stopped && source.m_Diagnostics.size() == 1 &&
              source.m_Diagnostics[0].m_Facts &&
              source.m_Diagnostics[0].m_Facts->m_Rule == rule,
          "wrong closure result diagnostic");
}
void TestLoanSources() {
  const Type shared = Type::Compose(Type::Form::SharedReference, Type{"u32"});
  const Type exclusive = Type::Compose(Type::Form::MutableReference, Type{"u32"});
  Function closure;
  closure.m_Span = {0, 7};
  closure.m_Parameters.resize(3);
  closure.m_Parameters[0].m_Name = "$env";
  closure.m_Parameters[0].m_Type = shared;
  closure.m_Parameters[1].m_Name = "left";
  closure.m_Parameters[1].m_Type = shared;
  closure.m_Parameters[2].m_Name = "right";
  closure.m_Parameters[2].m_Type = exclusive;
  Source source;
  ValidateClosureBorrowResult(source, closure, exclusive);
  Require(
      closure.m_BorrowSource == 1 && closure.m_BorrowSourcesMore &&
          *closure.m_BorrowSourcesMore == std::vector<size_t>{2},
      "inference counted environment or ignored additional exclusive source");
  closure.m_BorrowSource.reset();
  closure.m_BorrowSourcesMore.reset();
  closure.m_BorrowFrom = "self";
  ValidateClosureBorrowResult(source, closure, shared);
  Require(closure.m_BorrowSource == 0,
          "explicit self did not name the environment");
  ExpectRejected(closure, exclusive, "borrow.exclusive-input");
  closure.m_BorrowSource.reset();
  closure.m_BorrowFromMore = {"self"};
  ExpectRejected(closure, shared, "borrow.duplicate-input");
  closure.m_BorrowSource.reset();
  closure.m_BorrowFrom = "missing";
  ExpectRejected(closure, shared, "borrow.invalid-input");
  closure.m_BorrowSource.reset();
  closure.m_BorrowFrom.clear();
  closure.m_BorrowFromMore.clear();
  closure.m_Parameters.resize(1);
  ExpectRejected(closure, exclusive, "borrow.missing-input");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestInference();
    Agni::TestLoanSources();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
