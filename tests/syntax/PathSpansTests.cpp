#include "syntax/PathSpans.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

#include "source/Span.hpp"

void CheckPathSpans()
{
    const std::string k_Text = "\xef\xbb\xbf// module ignored;\r\nmodule /* ignored */ "
                               "caf\xc3\xa9::api.io;";
    const auto k_Path = Agni::ModuleDeclarationPath(k_Text);
    const auto k_Word = [&](Agni::Span span)
    {
        return k_Text.substr(span.m_Start, span.m_End - span.m_Start);
    };
    if (k_Path.size() != 3 || k_Path[0].m_Start != k_Text.find("caf") || k_Word(k_Path[0]) != "caf\xc3\xa9" ||
        k_Word(k_Path[1]) != "api" || k_Word(k_Path[2]) != "io")
    {
        std::fputs("module path lost byte offsets or separators\n", stderr);
        std::exit(1);
    }
    if (!Agni::ModuleDeclarationPath("fn f() {} module later;").empty() ||
        !Agni::ModuleDeclarationPath("/* unfinished module later;").empty())
    {
        std::fputs("a later identifier cannot introduce a module\n", stderr);
        std::exit(1);
    }
    const std::string k_Imports = "\"import hidden\" /* import ignored */ import .local::file;";
    const auto k_Selected = Agni::KeywordPath(k_Imports, {0, k_Imports.size()}, "import");
    if (k_Selected.size() != 2 || k_Selected[0].m_Start != k_Imports.find("local") ||
        k_Selected[1].m_End != k_Imports.find(';') ||
        Agni::IdentifierSpan(k_Imports, {0, k_Imports.size()}, "hidden").m_End != 0)
    {
        std::fputs("keyword path included trivia or a literal\n", stderr);
        std::exit(1);
    }
    const std::string k_Member = "receiver /* c */ .\tfield : ";
    const auto k_After = Agni::MemberAfter(k_Member, k_Member.find(' '));
    const auto k_Before = Agni::IdentifierBefore(k_Member, k_Member.size(), ':');
    if (k_After.m_Start != k_Member.find("field") || k_Before.m_Start != k_After.m_Start ||
        k_Before.m_End != k_After.m_End || k_After.m_End != k_After.m_Start + 5 ||
        Agni::IdentifierBefore(k_Member, k_Member.size(), '<').m_End != 0)
    {
        std::fputs("member boundaries changed\n", stderr);
        std::exit(1);
    }
}
