#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "borrow/Check.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/snapshot/SnapshotWriter.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/ModuleSession.hpp"
#include "model/Arena.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "modules/Load.hpp"
#include "sema/CheckProgram.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "Target.hpp"
#include "transform/AsyncTransform.hpp"

using namespace Agni;
namespace Fs = std::filesystem;

static void CheckOrDie(bool cond, const char* msg)
{
    if (!cond)
    {
        std::cerr << "FAIL: " << msg << '\n';
        std::exit(1);
    }
}

static auto HasImportAlias(const Module& m, std::string_view alias) -> bool
{
    for (const auto& imp : m.m_Imports)
    {
        if (imp.m_Alias == alias)
        {
            return true;
        }
    }
    return false;
}

static auto HasClosureFn(const Module& m) -> bool
{
    for (const auto& f : m.m_Functions)
    {
        if (f.m_Closure && f.m_Name.starts_with("$closure"))
        {
            return true;
        }
    }
    return false;
}

auto main() -> int
{
    const Fs::path& stdRoot = ShippedStdRoot();
    CheckOrDie(!stdRoot.empty(), "probe must discover the staged standard library");

    // 1. Regression: `..`/`..=` for/slice must NOT trigger `$Range` or
    // `$RangeInclusive` imports.
    {
        const std::string k_Src = R"(
module regr::ranges;
fn loop_only(xs: Slice<i32>): i32 {
    var acc: i32 = 0;
    for (i in 0..3) { acc = acc + i; }
    let sub = xs[0..=1];
    return acc + sub[0];
}
fn plain_skippable(x: i32): i32 {
    return x + 42;
}
)";
        Source sFull{"ranges_full.agni", k_Src, {}};
        CheckOrDie(sFull.TryValidate(), "ranges full validate clean");
        const Module k_MFull = Parse(sFull, Lex(sFull));
        CheckOrDie(sFull.m_Diagnostics.empty(), "ranges full parse clean");

        Source sDecl{"ranges_decl.agni", k_Src, {}};
        CheckOrDie(sDecl.TryValidate(), "ranges decl validate clean");
        Module mDecl = ParseDeclOnly(sDecl, Lex(sDecl));
        CheckOrDie(sDecl.m_Diagnostics.empty(), "ranges decl parse clean");

        CheckOrDie(!HasImportAlias(k_MFull, "$Range"), "full must not inject $Range");
        CheckOrDie(!HasImportAlias(mDecl, "$Range"), "decl_only must NOT inject spurious $Range on for/slice ..");
        CheckOrDie(!HasImportAlias(k_MFull, "$RangeInclusive"), "full must not inject $RangeInclusive on slice ..=");
        CheckOrDie(!HasImportAlias(mDecl, "$RangeInclusive"),
                   "decl_only must NOT inject spurious $RangeInclusive on slice ..=");

        const Function* loopFn = nullptr;
        Function* skipFn = nullptr;
        for (auto& f : mDecl.m_Functions)
        {
            if (f.m_Name == "loop_only")
            {
                loopFn = &f;
            }
            if (f.m_Name == "plain_skippable")
            {
                skipFn = &f;
            }
        }
        CheckOrDie(loopFn && loopFn->m_LazyBody.m_End == 0, "loop_only with ../..= must fall back cleanly");
        CheckOrDie(skipFn && skipFn->m_LazyBody.m_End != 0, "plain_skippable must skip");
        const AstArenaScope k_Scope(mDecl.m_Arena.get());
        CheckOrDie(ParseLazyBody(sDecl, *skipFn), "plain_skippable lazy reparse");
    }

    // 2. Regression: closure literals `fn(` / `fn[` and interpolated strings
    // `$"..."` must fall back cleanly so `$closureN` lifting is preserved and
    // `ParseLazyBody` never drops closures.
    {
        const std::string k_Src = R"(
module regr::closures;
fn with_closure(x: i32): i32 {
    let f = fn(n: i32): i32 => n + x;
    return f(1);
}
fn with_block_closure(x: i32): i32 {
    let f = fn(n: i32): i32 { return n + x; };
    return f(2);
}
fn with_interp(x: i32): StringView {
    return $"val={x}";
}
struct GenBox<T> { value: T; }
fn GenBox.get(): T { return self.value; }
const fn cadd(a: i32, b: i32): i32 { return a + b; }
struct Foo { x: i32; }
move fn Foo.inc(): i32 { return self.x + 1; }
drop fn Foo(self: &mut Foo) {}
)";
        Source s{"closures.agni", k_Src, {}};
        CheckOrDie(s.TryValidate(), "closures validate clean");
        Module m = ParseDeclOnly(s, Lex(s));
        CheckOrDie(s.m_Diagnostics.empty(), "closures parse clean");
        CheckOrDie(HasClosureFn(m), "decl_only must preserve lifted $closureN functions");
        CheckOrDie(HasImportAlias(m, "$text"), "decl_only must preserve $text import");

        const auto k_FindFn = [&](std::string_view name) -> Function*
        {
            for (auto& f : m.m_Functions)
            {
                if (f.m_Name == name)
                {
                    return &f;
                }
            }
            return nullptr;
        };
        const Function* wCl = k_FindFn("with_closure");
        const Function* wCap = k_FindFn("with_block_closure");
        const Function* wInt = k_FindFn("with_interp");
        const Function* genM = k_FindFn("GenBox.get");
        const Function* cFn = k_FindFn("cadd");
        const Function* fDrop = k_FindFn("$drop.Foo");
        Function* fInc = k_FindFn("Foo.inc");
        CheckOrDie(wCl && wCl->m_LazyBody.m_End == 0, "with_closure must fall back cleanly");
        CheckOrDie(wCap && wCap->m_LazyBody.m_End == 0, "with_capture_closure must fall back cleanly");
        CheckOrDie(wInt && wInt->m_LazyBody.m_End == 0, "with_interp must fall back cleanly");
        CheckOrDie(genM && genM->m_LazyBody.m_End == 0, "GenBox.get must NOT skip");
        CheckOrDie(cFn && cFn->m_LazyBody.m_End == 0, "const fn cadd must NOT skip");
        CheckOrDie(fDrop && fDrop->m_LazyBody.m_End == 0, "drop Foo must NOT skip");
        CheckOrDie(fInc && fInc->m_LazyBody.m_End != 0, "Foo.inc must skip");

        const AstArenaScope k_Scope(m.m_Arena.get());
        CheckOrDie(ParseLazyBody(s, *fInc), "Foo.inc lazy reparse must succeed");
    }

    // 3. Full vs decl_only closure on std::uuid::Uuid: exact module/import
    // parity, 100% lazy-reparse, and SerializeStdSnapshot refusal when any
    // `lazy_body.end != 0`.
    {
        const std::string k_EntryText = "module app::main;\nimport std::uuid::Uuid;\nfn main() { let u = "
                                        "Uuid::nil(); discard u.is_nil(); }\n";
        const TargetDescription k_Target = HostTarget();
        struct BuildConfig const k_Cfg{&k_Target};
        const Fs::path k_AppRoot = Fs::temp_directory_path();

        Source eDecl{"app.agni", k_EntryText, {}};
        CheckOrDie(eDecl.TryValidate(), "decl entry validate clean");
        Module mDeclEntry = Parse(eDecl, Lex(eDecl));
        Program pDecl = LoadProgramDeclOnlyStd(eDecl, std::move(mDeclEntry), k_AppRoot, nullptr, k_Cfg);

        Source eFull{"app.agni", k_EntryText, {}};
        CheckOrDie(eFull.TryValidate(), "full entry validate clean");
        Module mFullEntry = Parse(eFull, Lex(eFull));
        Program pFull = LoadProgram(eFull, std::move(mFullEntry), k_AppRoot, nullptr, k_Cfg);

        CheckOrDie(pFull.m_Units.size() == pDecl.m_Units.size(), "closure unit count mismatch");
        size_t stdTotal = 0;
        size_t stdSkipped = 0;
        size_t stdReparsed = 0;
        for (size_t i = 0; i < pDecl.m_Units.size(); ++i)
        {
            auto& du = *pDecl.m_Units[i];
            const auto& fu = *pFull.m_Units[i];
            CheckOrDie(du.m_Module.m_Name == fu.m_Module.m_Name, "unit name order mismatch");
            CheckOrDie(du.m_Module.m_Imports.size() == fu.m_Module.m_Imports.size(),
                       "decl_only must match full import count per unit (no "
                       "spurious $Range)");
            for (size_t j = 0; j < du.m_Module.m_Imports.size(); ++j)
            {
                CheckOrDie(du.m_Module.m_Imports[j].m_Path == fu.m_Module.m_Imports[j].m_Path &&
                               du.m_Module.m_Imports[j].m_Alias == fu.m_Module.m_Imports[j].m_Alias,
                           "import entry mismatch");
            }
            if (i == 0)
            {
                for (const auto& f : du.m_Module.m_Functions)
                {
                    CheckOrDie(f.m_LazyBody.m_End == 0, "entry unit must not skip bodies");
                }
            }
            else if (du.m_ShippedStd)
            {
                CheckOrDie(du.m_Module.m_Functions.size() == fu.m_Module.m_Functions.size(),
                           "std fn count mismatch (no dropped $closureN)");
                const AstArenaScope k_Scope(du.m_Module.m_Arena.get());
                for (auto& f : du.m_Module.m_Functions)
                {
                    ++stdTotal;
                    if (f.m_LazyBody.m_End != 0)
                    {
                        ++stdSkipped;
                        CheckOrDie(ParseLazyBody(*du.m_Source, f),
                                   "every decl_only skipped std body must reparse cleanly");
                        ++stdReparsed;
                    }
                }
            }
        }
        std::cout << "REGR: uuid_units=" << pDecl.m_Units.size() << " std_fns=" << stdTotal
                  << " std_skipped=" << stdSkipped << " std_reparsed=" << stdReparsed << '\n';
        CheckOrDie(stdSkipped > 100 && stdSkipped == stdReparsed,
                   "expected >100 skipped std bodies with 100% lazy reparse");

        // Prove snapshot refusal specifically targets lazy_body: start from a
        // fully checked, proven-serializable program, mutate only one std
        // function's m_LazyBody, verify the exact refusal reason, then restore.
        ClearThreadBail();
        Check(pFull, true);
        CheckOrDie(!HasThreadBail() && pFull.m_PhasesComplete, "full uuid check must complete cleanly");
        uint64_t borrowWork = 0;
        CheckOrDie(TryCheckBorrows(pFull, borrowWork) && !HasThreadBail() && pFull.m_BorrowsChecked,
                   "full uuid borrow check must complete cleanly");
        AsyncTransform(pFull);
        CheckOrDie(!HasThreadBail(), "full uuid async transform must complete cleanly");

        const Digest k_Secret{};
        const Digest k_Ctx{};
        CheckOrDie(SerializeStdSnapshot(k_Secret, k_Ctx, pFull, stdRoot).has_value(),
                   "checked full std program must serialize before lazy mutation");

        const SnapshotInternal::PtrLookup k_Ptrs = SnapshotInternal::PtrLookup::Build(pFull);
        std::vector<size_t> stdUnitIndices;
        Function* targetFn = nullptr;
        for (size_t i = 1; i < pFull.m_Units.size(); ++i)
        {
            if (pFull.m_Units[i]->m_ShippedStd)
            {
                stdUnitIndices.push_back(i);
                if (!targetFn)
                {
                    for (auto& f : pFull.m_Units[i]->m_Module.m_Functions)
                    {
                        if (!f.m_SummarySkipped && f.m_LazyBody.m_End == 0)
                        {
                            targetFn = &f;
                            break;
                        }
                    }
                }
            }
        }
        CheckOrDie(!stdUnitIndices.empty() && targetFn != nullptr,
                   "expected at least one non-lazy std function to mutate");

        const Span k_SavedLazy = targetFn->m_LazyBody;
        targetFn->m_LazyBody = Span{1, 2};
        std::string failReason;
        const auto k_Refused = SnapshotInternal::SerializeSnapshotImpl(k_Secret, k_Ctx, pFull, stdRoot, k_Ptrs,
                                                                       stdUnitIndices, nullptr, false, &failReason);
        CheckOrDie(!k_Refused.has_value() && failReason == "lazy_or_skipped_fn",
                   "serialize_std_snapshot must refuse lazy_body with lazy_or_skipped_fn");
        CheckOrDie(!SerializeStdSnapshot(k_Secret, k_Ctx, pFull, stdRoot).has_value(),
                   "serialize_std_snapshot must refuse unit with lazy_body");
        targetFn->m_LazyBody = k_SavedLazy;
        CheckOrDie(SerializeStdSnapshot(k_Secret, k_Ctx, pFull, stdRoot).has_value(),
                   "restoring lazy_body must restore serialization");
    }

    std::cout << "L53_REGR_OK\n";
    return 0;
}
