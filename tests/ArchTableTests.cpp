// H7.5 slice 4 review: every generated std::arch row is well formed (arch_row_problem over
// both whole tables), and a malformed immediate row refuses instead of throwing or slicing
// another template.
#include "ArchIntrinsics.hpp"

#include <cstdio>
#include <exception>
#include <string>

namespace
{

int g_Failures = 0;

void Expect(bool ok, const std::string& what)
{
    if (!ok)
    {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_Failures;
    }
}

auto ImmRow(std::string_view body, std::string_view values) -> Agni::ArchIntrinsic
{
    return {"x86_64", "_test", "", "M128", "M128,i32", "<4 x float>", "<4 x float>", body, 1, 0, values};
}

auto Run() -> int
{
    for (const char* arch : {"x86_64", "aarch64"})
    {
        size_t rows = 0;
        size_t immediates = 0;
        for (const auto* row : Agni::ArchIntrinsics(arch))
        {
            ++rows;
            immediates += row->m_Imm >= 0 ? 1 : 0;
            const auto k_Problem = Agni::ArchRowProblem(*row);
            Expect(k_Problem.empty(), std::string(arch) + " " + k_Problem);
            // H7 phase-end nit: every accepted immediate gives a whole body (no hole left,
            // ends in one `ret`); the generator window is 256 values.
            for (long long value = row->m_ImmLo; row->m_Imm >= 0 && value < row->m_ImmLo + 256; ++value)
            {
                const auto k_Body = Agni::ArchImmediateBody(*row, value);
                if (k_Body)
                {
                    const auto k_Last = k_Body->rfind('\n');
                    const auto k_Tail = k_Last == std::string::npos ? *k_Body : k_Body->substr(k_Last + 1);
                    Expect(k_Body->find('$') == std::string::npos && k_Tail.starts_with("ret"),
                           std::string(arch) + " " + std::string(row->m_Name) + " value " + std::to_string(value) +
                               ": body shape");
                }
            }
        }
        Expect(rows > 2000 && immediates > 500, std::string(arch) + ": table too small: " + std::to_string(rows) +
                                                    " rows, " + std::to_string(immediates) + " immediate");
    }
    // Well formed: template 1 with hole 0, `$v` the value.
    const auto k_Good = ImmRow("ret $v\n\nshuffle $0, $v", ";1:x");
    Expect(Agni::ArchRowProblem(k_Good).empty(), "good row flagged");
    Expect(Agni::ArchImmediateBody(k_Good, 1) == std::string("shuffle x, 1"), "good row body");
    Expect(!Agni::ArchImmediateBody(k_Good, 0), "refused value accepted");
    Expect(!Agni::ArchImmediateBody(k_Good, 2), "value past the list accepted");
    // Malformed: template past the last, hole past the entry's holes, bad index text.
    for (const auto k_Values : {"2", "1", "1:x;0:y", "x"})
    {
        const auto k_Bad = ImmRow("ret $v\n\nshuffle $0, $1", k_Values);
        Expect(!Agni::ArchRowProblem(k_Bad).empty(), std::string("malformed row not flagged: ") + k_Values);
    }
    Expect(!Agni::ArchImmediateBody(ImmRow("a\n\nb", "2"), 0), "template past the end");
    Expect(!Agni::ArchImmediateBody(ImmRow("op $3", "0:a"), 0), "hole past the end");
    Expect(!Agni::ArchImmediateBody(ImmRow("op $", "0"), 0), "bare $");
    if (g_Failures == 0)
    {
        std::puts("arch-table: ok");
    }
    return g_Failures == 0 ? 0 : 1;
}
} // namespace

// A throw (allocation, a malformed table row) is a clean failure, never an escaped exception
// (clang-tidy bugprone-exception-escape).
auto main() -> int
{
    try
    {
        return Run();
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "arch-table: %s\n", error.what());
    }
    catch (...)
    {
        std::fprintf(stderr, "arch-table: unknown exception\n");
    }
    return 2;
}
