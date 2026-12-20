#include "sema/body/closure_context.h"

#include <cstddef>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "checked_module.h"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "sema/body/closure_borrows.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestInference() {
  const Type value{"u32"};
  const Type result{"bool"};
  const Type sig = Type::fn_interface_type("Fn", {value}, result);
  const Type expected = Type::compose(Type::SharedReference, sig);
  const Type other = Type::function_pointer({result}, value);
  const auto context = ClosureContextOf(&expected, &other);
  Require(context.params && context.params->at(0) == value &&
              context.result == result,
          "callback signature overrode expected type");
  const auto partial = Type::function_pointer({value}, Type{""});
  const auto combined = ClosureContextOf(&partial, &other);
  Require(combined.params && combined.params->at(0) == value &&
              combined.result == value,
          "missing callback result");
  Function closure;
  closure.closure = true;
  closure.parameters.emplace_back();
  closure.parameters[0].name = "arg";
  closure.parameters[0].type = Type{""};
  closure.result = result;
  Require(ClosureNeedsInference(closure), "omitted parameter ignored");
  Function outer;
  outer.generics.emplace_back();
  outer.generics[0].name = "T";
  Type t{"T"};
  t.form = Type::Parameter;
  const Type generic = Type::function_pointer({t}, result);
  Source source;
  Require(FillClosureContext(source, &outer, closure,
                             ClosureContextOf(&generic, nullptr), {}) &&
              closure.generics.at(0).name == "T" &&
              closure.parameters[0].type == t &&
              !ClosureNeedsInference(closure),
          "generic context lost");
  Require(!FillClosureContext(source, nullptr, closure, context, {}) &&
              closure.parameters[0].type == t,
          "explicit type overwritten");
  Function mismatch;
  mismatch.parameters.resize(2);
  mismatch.parameters[0].type = Type{""};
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
  const Type shared = Type::compose(Type::SharedReference, Type{"u32"});
  const Type exclusive = Type::compose(Type::MutableReference, Type{"u32"});
  Function closure;
  closure.span = {0, 7};
  closure.parameters.resize(3);
  closure.parameters[0].name = "$env";
  closure.parameters[0].type = shared;
  closure.parameters[1].name = "left";
  closure.parameters[1].type = shared;
  closure.parameters[2].name = "right";
  closure.parameters[2].type = exclusive;
  Source source;
  ValidateClosureBorrowResult(source, closure, exclusive);
  Require(
      closure.borrow_source == 1 && closure.borrow_sources_more &&
          *closure.borrow_sources_more == std::vector<size_t>{2},
      "inference counted environment or ignored additional exclusive source");
  closure.borrow_source.reset();
  closure.borrow_sources_more.reset();
  closure.borrow_from = "self";
  ValidateClosureBorrowResult(source, closure, shared);
  Require(closure.borrow_source == 0,
          "explicit self did not name the environment");
  ExpectRejected(closure, exclusive, "borrow.exclusive-input");
  closure.borrow_source.reset();
  closure.borrow_from_more = {"self"};
  ExpectRejected(closure, shared, "borrow.duplicate-input");
  closure.borrow_source.reset();
  closure.borrow_from = "missing";
  ExpectRejected(closure, shared, "borrow.invalid-input");
  closure.borrow_source.reset();
  closure.borrow_from.clear();
  closure.borrow_from_more.clear();
  closure.parameters.resize(1);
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
