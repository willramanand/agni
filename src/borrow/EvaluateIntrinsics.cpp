#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/Facts.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/Places.hpp"
#include "borrow/Work.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::borrow_internal {

Value BorrowChecker::evaluate_cast_and_intrinsics(const Expr& e,
                                                  State& state) {
  // R4d d1: `&T` -> `&I` keeps the operand's loans (the fat ref is the same
  // borrow). d4 slice 3 (D753): `own Env` -> `own Fn(..)` moves its operand
  // in the same way.
  if (e.kind == Expr::Cast &&
      (e.type.interface_reference() ||
       (e.type.form == Type::Owner && e.type.element &&
        e.type.element->form == Type::Interface))) {
    auto result = expression(*e.args[0], state);
    if (borrow_aborted()) {
      return result;
    }
    if (state.reachable() && e.type.form == Type::MutableReference &&
        e.type.interface_reference() &&
        e.type.element->fn_interface_once() &&
        e.args[0]->kind == Expr::Borrow && !e.args[0]->args.empty() &&
        (e.args[0]->args[0]->kind == Expr::Name ||
         e.args[0]->args[0]->kind == Expr::Temporary) &&
        e.args[0]->args[0]->symbol >= 0) {
      // L7.4: coercing `&mut f` to `&mut FnOnce(..)` consumes `f`
      // statically while transferring `f`'s carried loans onto the fat
      // reference until called/dropped.
      const int id = e.args[0]->args[0]->symbol;
      if (const auto* local = state.local(id)) {
        for (auto reference : local->value.references.check()) {
          if (reference.at.empty() || reference.at[0] != carried_loans) {
            reference.at.insert(reference.at.begin(), carried_loans);
          }
          result.references.add(reference);
        }
        state.local_mut(id).status = Local::Moved;
        state.local_mut(id).move_site = {e.span, false};
        record_move(source, e.span, e.args[0]->args[0]->span);
        state.local_mut(id).value.references.clear();
        result.moves.insert(id);
      }
    }
    return result;
  }
  Value result = unknown(e.type);
  // An operand-less intrinsic with a borrowed result
  // (`reflect::type_name<T>()`, `reflect_descriptor<T>()`: compiler-emitted
  // text) can view only static data: a shared static-text loan like a text
  // literal's (D427) or RF1.c's no-input call result. With no loan, a
  // `from` call on it (`strip(type_name<T>())`) had a loan-less borrowed
  // result, so F3 pruned its `some` edge and the `if let` body went
  // unchecked (a missing `move` there reached lowering as E9000).
  // `reflect_field_annotation<T, A>(index)` /
  // `reflect_variant_annotation<E, A>(tag)` take only a plain index and
  // also return compiler-emitted static data (an annotation value such as
  // `json::typed::Member { name: StringView }`): same loan; the index
  // operand is evaluated like any value.
  const bool static_annotation = e.kind == Expr::PointerMethod &&
                                 (e.text == "reflect_field_annotation" ||
                                  e.text == "reflect_variant_annotation");
  if (e.kind == Expr::PointerMethod &&
      (e.args.empty() || static_annotation) && e.type.contains_borrow()) {
    for (const auto& arg : e.args) {
      auto value = expression(*arg, state);
      if (borrow_aborted()) {
        return result;
      }
      result.moves.insert(value.moves.begin(), value.moves.end());
    }
    std::vector<std::pair<Projection, Type::Form>> paths;
    borrow_paths(e.type, {}, paths);
    if (borrow_aborted()) {
      return result;
    }
    const Access text{{global_root(static_text_name), {}}, {}, false, true};
    for (const auto& [at, kind] : paths) {
      if (kind == Type::MutableReference) {
        continue;
      }
      auto output = borrow(e, text, false, state);
      if (borrow_aborted()) {
        return result;
      }
      output.at = at;
      result.references.add(output);
    }
    return result;
  }
  // H2.2c (D574, D660): a raw view borrows its anchor (a reborrow of each
  // of the anchor's loans, like a call's `from` input), else its pointer's
  // own place (scoped like `&p`), so storing or returning it past that
  // source is E0204. H2.3b: `bytes_of[_mut](&v)` borrows its reference
  // operand the same way (an anchor). UA.5: `meta_variant_field[_mut](&e)`
  // borrows `&E` into `&F?` / `&mut F?`.
  const bool bytes_view =
      e.kind == Expr::PointerMethod &&
      (e.text == "bytes_of" || e.text == "bytes_of_mut" ||
       e.text == "meta_variant_field" ||
       e.text == "meta_variant_field_mut");
  if (e.kind == Expr::PointerMethod && e.text == "meta_variant_is") {
    const auto& arg = *e.args[0];
    const bool reborrow =
        arg.kind == Expr::Name && arg.type.form == Type::MutableReference;
    auto target = expression(arg, state, reborrow);
    result.moves.insert(target.moves.begin(), target.moves.end());
    return result;
  }
  if (e.kind == Expr::PointerMethod && e.text == "from_raw_parts_split") {
    // DF.3c (D772): the split anchor. The named anchor is read, not moved;
    // the owner stays borrowed (writing it while a view lives is E0202) and
    // a view never outlives the anchor's loans (E0204). Disjointness is the
    // unsafe obligation. HX1.2 (D1001): sibling-group loan. Each view takes
    // a loan below each anchor loan at a split origin of its call site, so
    // views cut from one anchor never conflict with each other (split
    // origins are disjoint), while the anchor itself (`view[0] = 1`, a
    // place at the anchor loan) conflicts with every live view for the
    // views' whole life, not only inside the unsafe block.
    auto anchor = expression(*e.args[0], state, true);
    if (borrow_aborted()) {
      return result;
    }
    result.moves.insert(anchor.moves.begin(), anchor.moves.end());
    for (size_t i = 1; i < e.args.size(); ++i) {
      auto value = expression(*e.args[i], state);
      if (borrow_aborted()) {
        return result;
      }
      result.moves.insert(value.moves.begin(), value.moves.end());
    }
    if (!state.reachable()) {
      return result;
    }
    if (!returned_origins.contains(&e) &&
        returned_origins.size() >=
            split_origin_span - 1) {  // carried_use_origin
      fail_borrow(source, "E0002",
                  "a function exceeds 2^61 returned-borrow origins", e.span);
      return result;
    }
    const size_t origin =
        returned_origins.try_emplace(&e, returned_origins.size())
            .first->second;
    const LoanSet anchor_refs = anchor.references.def();
    for (const auto& reference : anchor_refs) {
      // Copy the loan before borrow() can grow and reallocate the loan
      // table.
      const auto loan = loans.at(static_cast<size_t>(reference.loan));
      Access place{referent_path(loan, reference.loan), reference.permits,
                   referent_mut(loan), anchor_refs.size() == 1};
      add_parent(place, reference.loan);
      if (std::find(place.path.fields.begin(), place.path.fields.end(),
                    split_projection - origin) != place.path.fields.end()) {
        lost_loop_origin(e.span, loan.span, true);
        return result;
      }
      place.path.fields.push_back(split_projection - origin);
      const auto out = borrow(e, place, referent_mut(loan), state);
      if (borrow_aborted()) {
        return result;
      }
      result.references.add(out);
    }
    return result;
  }
  if (e.kind == Expr::PointerMethod &&
      (bytes_view || e.text == "from_raw_parts" ||
       e.text == "from_raw_parts_mut")) {
    const bool mut = e.text == "from_raw_parts_mut" ||
                     e.text == "bytes_of_mut" ||
                     e.text == "meta_variant_field_mut";
    const bool anchored = bytes_view || e.args.size() == 3;
    if (anchored) {
      // A `&mut` local anchor is reborrowed like a call argument, not
      // moved.
      const auto& arg = *e.args[0];
      const bool reborrow =
          arg.kind == Expr::Name && arg.type.form == Type::MutableReference;
      const size_t start = state.held().size();
      auto anchor = expression(arg, state, reborrow);
      if (borrow_aborted()) {
        return result;
      }
      result.moves.insert(anchor.moves.begin(), anchor.moves.end());
      const LoanSet anchor_refs = anchor.references.def();
      for (const auto& reference : anchor_refs) {
        // Copy the loan before borrow() can grow and reallocate the loan
        // table.
        const auto loan = loans.at(static_cast<size_t>(reference.loan));
        // CX-688: a view over `&mut *p` borrows the anchor's pointee.
        Access place{referent_path(loan, reference.loan), reference.permits,
                     referent_mut(loan), anchor_refs.size() == 1};
        add_parent(place, reference.loan);
        if (reborrow) {
          place.ignore_local = arg.symbol;
          place.held_limit = start;
        }
        auto out = borrow(e, place, mut && place.mut, state);
        if (borrow_aborted()) {
          return result;
        }
        if (e.text == "meta_variant_field" ||
            e.text == "meta_variant_field_mut") {
          out.at = {optional_payload};
        }
        result.references.add(out);
      }
    } else {
      // places() evaluates index operands and borrow() reports a moved-from
      // place
      // (`h.p` after `move h`) as E0201, so the operand is not also run
      // through expression(): that would evaluate `ps[idx(move h)]` twice.
      // RF1.j (D1028): a pointer-method chain borrows its root pointer
      // place; the chain's operands (`p.add(n)`'s n) are plain reads.
      const Expr* root = e.args[0]->is_place
                             ? e.args[0].get()
                             : raw_view_pointer_root(*e.args[0]);
      for (const Expr* link = e.args[0].get(); link != root && link;
           link = link->args.empty() ? nullptr : link->args[0].get()) {
        for (size_t i = 1; i < link->args.size(); ++i) {
          auto value = expression(*link->args[i], state);
          if (borrow_aborted()) {
            return result;
          }
          result.moves.insert(value.moves.begin(), value.moves.end());
        }
      }
      const auto paths = places(root ? *root : *e.args[0], state);
      if (borrow_aborted()) {
        return result;
      }
      if (state.reachable()) {
        for (const auto& place : paths) {
          const auto out = borrow(e, place, false, state);
          if (borrow_aborted()) {
            return result;
          }
          result.references.add(out);
        }
      }
    }
    // args[0] (anchor or pointer place) is done; the rest are plain values.
    for (size_t i = 1; i < e.args.size(); ++i) {
      auto value = expression(*e.args[i], state);
      if (borrow_aborted()) {
        return result;
      }
      result.moves.insert(value.moves.begin(), value.moves.end());
    }
    return result;
  }
  // D427 / D429: `view.bytes()` (a Cast from StringView to Slice<u8>)
  // borrows the view's bytes, keyed on the view's ORIGIN, never on its
  // type. A text-literal operand -> a shared loan on the static-text root:
  // program lifetime, never written (writes stay E0104 in the checker), no
  // local root, so it outlives every scope and may be returned. Any other
  // view (a bound local, a parameter, `*r`, a temporary) borrows the view's
  // own place: scoped like `&view`, so it never escapes as static.
  // StringView to std source slice 1 (D776): a StringView carries the loans
  // of the bytes it views, so the retypes `view.bytes()` (StringView ->
  // Slice<u8>) and `StringView.from_utf8_unchecked(slice)` (Slice<u8> ->
  // StringView) keep their operand's loans: a literal's static-text loan, a
  // param slice's caller loans. D780: the view is a ref struct `{ data:
  // Slice<u8> }` (D781), so the loans move between the slice's own path and
  // the view's field 0.
  if (e.kind == Expr::Cast && e.args.size() == 1 &&
      (e.args[0]->type.string_view() || e.type.string_view()) &&
      e.type.contains_borrow() && e.args[0]->type.contains_borrow()) {
    auto value = expression(*e.args[0], state);
    result.moves.insert(value.moves.begin(), value.moves.end());
    const bool from_view = e.args[0]->type.string_view();
    for (auto reference : value.references.def()) {
      if (from_view) {
        if (reference.at.empty() || reference.at.front() != 0) {
          continue;
        }
        reference.at.erase(reference.at.begin());
      } else {
        reference.at.insert(reference.at.begin(), 0);
      }
      result.references.add(reference);
    }
    return result;
  }
  // DF.3c: `view.as_ptr()` / `as_mut_ptr()` read the view's address, not
  // its elements: the operand (`*view` after the checker's rewrite) is
  // inspected, not copied, so a view of noncopyable `T` has a data pointer
  // too (was E0205).
  const bool address = e.kind == Expr::PointerMethod &&
                       (e.text == "as_ptr" || e.text == "as_mut_ptr");
  for (const auto& arg : e.args) {
    auto value = expression(*arg, state, address);
    if (borrow_aborted()) {
      return result;
    }
    result.moves.insert(value.moves.begin(), value.moves.end());
  }
  return result;
}

}  // namespace Agni::borrow_internal
