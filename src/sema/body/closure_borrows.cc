#include "sema/body/closure_borrows.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "sema/body/borrowed_results.h"
#include "source/Span.hpp"

namespace Agni {

void ValidateClosureBorrowResult(Source& s, Function& f, const Type& out) {
  if (ReferencesBorrowing(out)) {
    RecordThreadStop(
        s, diagnostic_rules::make_diagnostic(
               s, diagnostic_rules::closure_reference, f.span,
               "returning a reference to a ref struct is not supported yet",
               "return-from-closure",
               "The checker cannot track a closure result's nested loans. "
               "Return an owned value or a reference to an individual borrowed "
               "field instead.",
               {},
               {{"contract", diagnostic_rules::signature(f),
                 "this closure would return a reference carrying other "
                 "loans"}}));
    return;
  }
  // Only a user parameter (or `self` -> inserted `$env` under `from self`) can
  // supply a closure's returned loan.
  const auto match_name = [&](const std::string& name, size_t i) {
    return name == "self" ? f.parameters[i].name == "$env"
                          : (f.parameters[i].name != "$env" &&
                             f.parameters[i].name == name);
  };
  if (!f.borrow_source) {
    if (!f.borrow_from.empty()) {
      for (size_t i = 0; i < f.parameters.size(); ++i) {
        if (match_name(f.borrow_from, i)) {
          f.borrow_source = i;
          break;
        }
      }
      if (!f.borrow_source ||
          !f.parameters[*f.borrow_source].type.contains_borrow()) {
        RecordThreadStop(
            s,
            diagnostic_rules::make_diagnostic(
                s, diagnostic_rules::borrow_invalid_input, f.span,
                "'from' must name a borrowed input", "declare-source",
                "Name a borrowed parameter that can supply the returned "
                "reference.",
                f.borrow_from,
                {{"declaration",
                  f.borrow_source ? f.parameters[*f.borrow_source].span
                                  : Span{},
                  "this parameter does not carry a borrow"}}));
        return;
      }
      if (!f.borrow_from_more.empty()) {
        auto more = std::make_shared<std::vector<size_t>>();
        for (const auto& name : f.borrow_from_more) {
          std::optional<size_t> index;
          for (size_t i = 0; i < f.parameters.size(); ++i) {
            if (match_name(name, i)) {
              index = i;
              break;
            }
          }
          if (!index || !f.parameters[*index].type.contains_borrow()) {
            RecordThreadStop(
                s,
                diagnostic_rules::make_diagnostic(
                    s, diagnostic_rules::borrow_invalid_input, f.span,
                    "'from' must name a borrowed input", "declare-source",
                    "Name a borrowed parameter that can supply the returned "
                    "reference.",
                    name,
                    {{"declaration", index ? f.parameters[*index].span : Span{},
                      "this parameter does not carry a borrow"}}));
            return;
          }
          if (*index == *f.borrow_source ||
              std::find(more->begin(), more->end(), *index) != more->end()) {
            RecordThreadStop(
                s, diagnostic_rules::make_diagnostic(
                       s, diagnostic_rules::borrow_duplicate_input, f.span,
                       "'from' names an input more than once", "declare-source",
                       "List each borrowed input only once.", name,
                       {{"declaration", f.parameters[*index].span,
                         "this input was already listed"}}));
            return;
          }
          more->push_back(*index);
        }
        f.borrow_sources_more = std::move(more);
      }
    } else {
      std::vector<size_t> more;
      for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& p = f.parameters[i];
        if (p.name != "$env" && p.type.contains_borrow()) {
          if (!f.borrow_source) {
            f.borrow_source = i;
          } else {
            more.push_back(i);
          }
        }
      }
      if (!more.empty()) {
        f.borrow_sources_more =
            std::make_shared<const std::vector<size_t>>(std::move(more));
      }
    }
  }
  if (!f.borrow_source && !static_text_result(out)) {
    RecordThreadStop(
        s, diagnostic_rules::make_diagnostic(
               s, diagnostic_rules::borrow_missing_input, f.span,
               "a returned borrow requires a borrowed input", "declare-result",
               "Return an owned value or borrow from an input that lives long "
               "enough."));
    return;
  }
  bool exclusive_source =
      f.borrow_source &&
      f.parameters[*f.borrow_source].type.contains_mutable_borrow();
  if (f.borrow_sources_more) {
    for (const size_t i : *f.borrow_sources_more) {
      exclusive_source =
          exclusive_source || f.parameters[i].type.contains_mutable_borrow();
    }
  }
  if (out.contains_mutable_borrow() && !exclusive_source) {
    std::string place;
    Span contract_span = f.span;
    const char* contract_msg = "the closure returns a mutable borrow here";
    if (f.borrow_source && *f.borrow_source < f.parameters.size()) {
      const auto& bp = f.parameters[*f.borrow_source];
      place = bp.name;
      contract_span = bp.span;
      contract_msg = "the result borrows from this input";
    }
    RecordThreadStop(
        s, diagnostic_rules::make_diagnostic(
               s, diagnostic_rules::borrow_exclusive_input, f.span,
               "a mutable returned borrow requires an exclusive input",
               "declare-result",
               "Return a shared view for read-only access or borrow "
               "from an exclusive input.",
               std::move(place), {{"contract", contract_span, contract_msg}}));
    return;
  }
}

}  // namespace Agni
