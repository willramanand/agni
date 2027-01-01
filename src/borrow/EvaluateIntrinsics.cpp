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

namespace Agni::BorrowInternal
{

auto BorrowChecker::EvaluateCastAndIntrinsics(const Expr& e, State& state) -> Value
{
    // R4d d1: `&T` -> `&I` keeps the operand's loans (the fat ref is the same
    // borrow). d4 slice 3 (D753): `own Env` -> `own Fn(..)` moves its operand
    // in the same way.
    if (e.m_Kind == Expr::Kind::Cast &&
        (e.m_Type.InterfaceReference() || (e.m_Type.m_Form == Type::Form::Owner && e.m_Type.m_Element &&
                                           e.m_Type.m_Element->m_Form == Type::Form::Interface)))
    {
        auto result = Expression(*e.m_Args[0], state);
        if (BorrowAborted())
        {
            return result;
        }
        if (state.Reachable() && e.m_Type.m_Form == Type::Form::MutableReference && e.m_Type.InterfaceReference() &&
            e.m_Type.m_Element->FnInterfaceOnce() && e.m_Args[0]->m_Kind == Expr::Kind::Borrow &&
            !e.m_Args[0]->m_Args.empty() &&
            (e.m_Args[0]->m_Args[0]->m_Kind == Expr::Kind::Name ||
             e.m_Args[0]->m_Args[0]->m_Kind == Expr::Kind::Temporary) &&
            e.m_Args[0]->m_Args[0]->m_Symbol >= 0)
        {
            // L7.4: coercing `&mut f` to `&mut FnOnce(..)` consumes `f`
            // statically while transferring `f`'s carried loans onto the fat
            // reference until called/dropped.
            const int k_Id = e.m_Args[0]->m_Args[0]->m_Symbol;
            if (const auto* local = state.Local(k_Id))
            {
                for (auto reference : local->m_Value.m_References.Check())
                {
                    if (reference.m_At.empty() || reference.m_At[0] != k_CarriedLoans)
                    {
                        reference.m_At.insert(reference.m_At.begin(), k_CarriedLoans);
                    }
                    result.m_References.Add(reference);
                }
                state.LocalMut(k_Id).m_Status = Local::Status::Moved;
                state.LocalMut(k_Id).m_MoveSite = {e.m_Span, false};
                RecordMove(m_Source, e.m_Span, e.m_Args[0]->m_Args[0]->m_Span);
                state.LocalMut(k_Id).m_Value.m_References.Clear();
                result.m_Moves.Insert(k_Id);
            }
        }
        return result;
    }
    Value result = Unknown(e.m_Type);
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
    const bool k_StaticAnnotation = e.m_Kind == Expr::Kind::PointerMethod && (e.m_Text == "reflect_field_annotation" ||
                                                                              e.m_Text == "reflect_variant_annotation");
    if (e.m_Kind == Expr::Kind::PointerMethod && (e.m_Args.empty() || k_StaticAnnotation) && e.m_Type.ContainsBorrow())
    {
        for (const auto& arg : e.m_Args)
        {
            const auto k_Value = Expression(*arg, state);
            if (BorrowAborted())
            {
                return result;
            }
            result.m_Moves.Insert(k_Value.m_Moves.begin(), k_Value.m_Moves.end());
        }
        std::vector<std::pair<Projection, Type::Form>> paths;
        BorrowPaths(e.m_Type, {}, paths);
        if (BorrowAborted())
        {
            return result;
        }
        const Access k_Text{{GlobalRoot(k_StaticTextName), {}}, {}, false, true};
        for (const auto& [k_At, k_Kind] : paths)
        {
            if (k_Kind == Type::Form::MutableReference)
            {
                continue;
            }
            auto output = Borrow(e, k_Text, false, state);
            if (BorrowAborted())
            {
                return result;
            }
            output.m_At = k_At;
            result.m_References.Add(output);
        }
        return result;
    }
    // H2.2c (D574, D660): a raw view borrows its anchor (a reborrow of each
    // of the anchor's loans, like a call's `from` input), else its pointer's
    // own place (scoped like `&p`), so storing or returning it past that
    // source is E0204. H2.3b: `bytes_of[_mut](&v)` borrows its reference
    // operand the same way (an anchor). UA.5: `meta_variant_field[_mut](&e)`
    // borrows `&E` into `&F?` / `&mut F?`.
    const bool k_BytesView = e.m_Kind == Expr::Kind::PointerMethod &&
                             (e.m_Text == "bytes_of" || e.m_Text == "bytes_of_mut" ||
                              e.m_Text == "meta_variant_field" || e.m_Text == "meta_variant_field_mut");
    if (e.m_Kind == Expr::Kind::PointerMethod && (e.m_Text == "meta_variant_is" || e.m_Text == "meta_enum_tag"))
    {
        const auto& arg = *e.m_Args[0];
        const bool k_Reborrow = arg.m_Kind == Expr::Kind::Name && arg.m_Type.m_Form == Type::Form::MutableReference;
        const auto k_Target = Expression(arg, state, k_Reborrow);
        if (BorrowAborted())
        {
            return result;
        }
        result.m_Moves.Insert(k_Target.m_Moves.begin(), k_Target.m_Moves.end());
        return result;
    }
    if (e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == "from_raw_parts_split")
    {
        // DF.3c (D772): the split anchor. The named anchor is read, not moved;
        // the owner stays borrowed (writing it while a view lives is E0202) and
        // a view never outlives the anchor's loans (E0204). Disjointness is the
        // unsafe obligation. HX1.2 (D1001): sibling-group loan. Each view takes
        // a loan below each anchor loan at a split origin of its call site, so
        // views cut from one anchor never conflict with each other (split
        // origins are disjoint), while the anchor itself (`view[0] = 1`, a
        // place at the anchor loan) conflicts with every live view for the
        // views' whole life, not only inside the unsafe block.
        const auto k_Anchor = Expression(*e.m_Args[0], state, true);
        if (BorrowAborted())
        {
            return result;
        }
        result.m_Moves.Insert(k_Anchor.m_Moves.begin(), k_Anchor.m_Moves.end());
        for (size_t i = 1; i < e.m_Args.size(); ++i)
        {
            const auto k_Value = Expression(*e.m_Args[i], state);
            if (BorrowAborted())
            {
                return result;
            }
            result.m_Moves.Insert(k_Value.m_Moves.begin(), k_Value.m_Moves.end());
        }
        if (!state.Reachable())
        {
            return result;
        }
        if (!m_ReturnedOrigins.contains(&e) && m_ReturnedOrigins.size() >= k_SplitOriginSpan - 1)
        { // carried_use_origin
            FailBorrow(m_Source, "E0002", "a function exceeds 2^61 returned-borrow origins", e.m_Span);
            return result;
        }
        const size_t k_Origin = m_ReturnedOrigins.try_emplace(&e, m_ReturnedOrigins.size()).first->second;
        const LoanSet k_AnchorRefs = k_Anchor.m_References.Def();
        for (const auto& reference : k_AnchorRefs)
        {
            // Copy the loan before borrow() can grow and reallocate the loan
            // table.
            const auto k_Loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
            Access place{ReferentPath(k_Loan, reference.m_Loan), reference.m_Permits, ReferentMut(k_Loan),
                         k_AnchorRefs.Size() == 1};
            AddParent(place, reference.m_Loan);
            if (std::find(place.m_Path.m_Fields.begin(), place.m_Path.m_Fields.end(), k_SplitProjection - k_Origin) !=
                place.m_Path.m_Fields.end())
            {
                LostLoopOrigin(e.m_Span, k_Loan.m_Span, true);
                return result;
            }
            place.m_Path.m_Fields.push_back(k_SplitProjection - k_Origin);
            const auto k_Out = Borrow(e, place, ReferentMut(k_Loan), state);
            if (BorrowAborted())
            {
                return result;
            }
            result.m_References.Add(k_Out);
        }
        return result;
    }
    if (e.m_Kind == Expr::Kind::PointerMethod &&
        (k_BytesView || e.m_Text == "from_raw_parts" || e.m_Text == "from_raw_parts_mut"))
    {
        const bool k_Mut =
            e.m_Text == "from_raw_parts_mut" || e.m_Text == "bytes_of_mut" || e.m_Text == "meta_variant_field_mut";
        const bool k_Anchored = k_BytesView || e.m_Args.size() == 3;
        if (k_Anchored)
        {
            // A `&mut` local anchor is reborrowed like a call argument, not
            // moved.
            const auto& arg = *e.m_Args[0];
            const bool k_Reborrow = arg.m_Kind == Expr::Kind::Name && arg.m_Type.m_Form == Type::Form::MutableReference;
            const size_t k_Start = state.Held().size();
            const auto k_Anchor = Expression(arg, state, k_Reborrow);
            if (BorrowAborted())
            {
                return result;
            }
            result.m_Moves.Insert(k_Anchor.m_Moves.begin(), k_Anchor.m_Moves.end());
            const LoanSet k_AnchorRefs = k_Anchor.m_References.Def();
            for (const auto& reference : k_AnchorRefs)
            {
                // Copy the loan before borrow() can grow and reallocate the loan
                // table.
                const auto k_Loan = m_Loans.at(static_cast<size_t>(reference.m_Loan));
                // CX-688: a view over `&mut *p` borrows the anchor's pointee.
                Access place{ReferentPath(k_Loan, reference.m_Loan), reference.m_Permits, ReferentMut(k_Loan),
                             k_AnchorRefs.Size() == 1};
                AddParent(place, reference.m_Loan);
                if (k_Reborrow)
                {
                    place.m_IgnoreLocal = arg.m_Symbol;
                    place.m_HeldLimit = k_Start;
                }
                auto out = Borrow(e, place, k_Mut && place.m_Mut, state);
                if (BorrowAborted())
                {
                    return result;
                }
                if (e.m_Text == "meta_variant_field" || e.m_Text == "meta_variant_field_mut")
                {
                    out.m_At = {k_OptionalPayload};
                }
                result.m_References.Add(out);
            }
        }
        else
        {
            // places() evaluates index operands and borrow() reports a moved-from
            // place
            // (`h.p` after `move h`) as E0201, so the operand is not also run
            // through expression(): that would evaluate `ps[idx(move h)]` twice.
            // RF1.j (D1028): a pointer-method chain borrows its root pointer
            // place; the chain's operands (`p.add(n)`'s n) are plain reads.
            const Expr* root = e.m_Args[0]->m_IsPlace ? e.m_Args[0].Get() : RawViewPointerRoot(*e.m_Args[0]);
            std::vector<const Expr*> links;
            for (const Expr* link = e.m_Args[0].Get(); link != root && link;
                 link = link->m_Args.empty() ? nullptr : link->m_Args[0].Get())
            {
                links.push_back(link);
            }
            const auto k_Paths = Places(root ? *root : *e.m_Args[0], state);
            if (BorrowAborted())
            {
                return result;
            }
            for (auto it = links.rbegin(); it != links.rend(); ++it)
            {
                const Expr* link = *it;
                for (size_t i = 1; i < link->m_Args.size(); ++i)
                {
                    const auto k_Value = Expression(*link->m_Args[i], state);
                    if (BorrowAborted())
                    {
                        return result;
                    }
                    result.m_Moves.Insert(k_Value.m_Moves.begin(), k_Value.m_Moves.end());
                }
            }
            if (state.Reachable())
            {
                for (const auto& place : k_Paths)
                {
                    const auto k_Out = Borrow(e, place, false, state);
                    if (BorrowAborted())
                    {
                        return result;
                    }
                    result.m_References.Add(k_Out);
                }
            }
        }
        // args[0] (anchor or pointer place) is done; the rest are plain values.
        for (size_t i = 1; i < e.m_Args.size(); ++i)
        {
            const auto k_Value = Expression(*e.m_Args[i], state);
            if (BorrowAborted())
            {
                return result;
            }
            result.m_Moves.Insert(k_Value.m_Moves.begin(), k_Value.m_Moves.end());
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
    if (e.m_Kind == Expr::Kind::Cast && e.m_Args.size() == 1 &&
        (e.m_Args[0]->m_Type.StringView() || e.m_Type.StringView()) && e.m_Type.ContainsBorrow() &&
        e.m_Args[0]->m_Type.ContainsBorrow())
    {
        const auto k_Value = Expression(*e.m_Args[0], state);
        result.m_Moves.Insert(k_Value.m_Moves.begin(), k_Value.m_Moves.end());
        const bool k_FromView = e.m_Args[0]->m_Type.StringView();
        for (auto reference : k_Value.m_References.Def())
        {
            if (k_FromView)
            {
                if (reference.m_At.empty() || reference.m_At.front() != 0)
                {
                    continue;
                }
                reference.m_At.erase(reference.m_At.begin());
            }
            else
            {
                reference.m_At.insert(reference.m_At.begin(), 0);
            }
            result.m_References.Add(reference);
        }
        return result;
    }
    // DF.3c: `view.as_ptr()` / `as_mut_ptr()` read the view's address, not
    // its elements: the operand (`*view` after the checker's rewrite) is
    // inspected, not copied, so a view of noncopyable `T` has a data pointer
    // too (was E0205).
    const bool k_Address = e.m_Kind == Expr::Kind::PointerMethod && (e.m_Text == "as_ptr" || e.m_Text == "as_mut_ptr");
    for (const auto& arg : e.m_Args)
    {
        const auto k_Value = Expression(*arg, state, k_Address);
        if (BorrowAborted())
        {
            return result;
        }
        result.m_Moves.Insert(k_Value.m_Moves.begin(), k_Value.m_Moves.end());
    }
    return result;
}

} // namespace Agni::BorrowInternal
