// Prints what tests/test_layout.py checks against clang: each target's triple and datalayout
// (src/target.cpp), and an LLVM IR body asking LLVM for the alloc size and ABI alignment of a
// corpus of IR types, with IrTypes' own answers as `; expect` lines. Lowering bakes these sizes
// into literal memcpy lengths (fast-builds step 6 (e)), so they must match every datalayout.
#include "ir/Builder.hpp"
#include "Target.hpp"

#include <cstdio>
#include <exception>
#include <string>
#include <vector>

using namespace Agni::Lowering;

auto main() -> int
{
    try
    {
        for (const auto& target : Agni::TargetDescriptions())
        {
            std::printf("target %s %s\n", target.m_LlvmTriple, target.m_LlvmDatalayout);
        }
        IrTypes t;
        const std::vector<IrType> k_Scalars = {t.I1(),         t.I8(),  t.Integer(16), t.I32(), t.I64(),
                                               t.Integer(128), t.F32(), t.F64(),       t.Ptr()};
        std::vector<IrType> corpus = k_Scalars;
        for (const auto k_A : k_Scalars)
        {
            corpus.push_back(t.Array(3, k_A));
            corpus.push_back(t.Literal({t.I1(), k_A}, true)); // optional
            corpus.push_back(t.Literal({t.I8(), k_A, t.I8()}, false));
            corpus.push_back(t.Array(2, t.Literal({k_A, t.I8()}, false)));
            for (const auto k_B : k_Scalars)
            {
                corpus.push_back(t.Literal({k_A, k_B}, false));
                corpus.push_back(t.Literal({t.I8(), t.Literal({k_A, k_B}, false)}, false));
                corpus.push_back(t.Literal({t.I32(), t.Literal({k_A}, false), t.Literal({k_B}, false)}, true));
            }
        }
        // R4c c5: generic struct / enum instances lower to these literals (lowering/types.cpp
        // define_named; test_generic_types pins the IR): Pair<u8, u64>, Pair<u64, u8>,
        // Opt<u8> (tag + one record per variant), Opt<Pair<u8, u64>>, Pair<Opt<u8>, u32>.
        const auto k_PairU8U64 = t.Literal({t.I8(), t.I64()}, false);
        const auto k_OptU8 = t.Literal({t.I32(), t.Literal({t.I8()}, false), t.Literal({}, false)}, true);
        corpus.push_back(k_PairU8U64);
        corpus.push_back(t.Literal({t.I64(), t.I8()}, false));
        corpus.push_back(k_OptU8);
        corpus.push_back(t.Literal({t.I32(), t.Literal({k_PairU8U64}, false), t.Literal({}, false)}, true));
        corpus.push_back(t.Literal({k_OptU8, t.I32()}, false));
        corpus.push_back(t.Literal({}, false));
        corpus.push_back(t.Literal({t.I8(), t.Literal({}, false), t.I64()}, false));
        corpus.push_back(t.Array(0, t.I64()));
        corpus.push_back(t.Array(5, t.Array(3, t.I1())));
        for (size_t i = 0; i < corpus.size(); ++i)
        {
            const auto k_Text = corpus[i].Text();
            std::printf("; expect %zu %llu %llu %s\n", i, static_cast<unsigned long long>(t.AllocSize(corpus[i])),
                        static_cast<unsigned long long>(t.Alignment(corpus[i])), k_Text.c_str());
            std::printf("define i64 @size%zu() {\n  %%p = getelementptr %s, ptr null, i64 1\n"
                        "  %%v = ptrtoint ptr %%p to i64\n  ret i64 %%v\n}\n",
                        i, k_Text.c_str());
            std::printf("define i64 @align%zu() {\n"
                        "  %%p = getelementptr { i8, %s }, ptr null, i64 0, i32 1\n"
                        "  %%v = ptrtoint ptr %%p to i64\n  ret i64 %%v\n}\n",
                        i, k_Text.c_str());
        }
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "layout-probe: %s\n", error.what());
        return 1;
    }
    return 0;
}
