#include "syntax/PathSpans.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

#include "source/Span.hpp"

void CheckPathSpans() {
  const std::string text =
      "\xef\xbb\xbf// module ignored;\r\nmodule /* ignored */ "
      "caf\xc3\xa9::api.io;";
  const auto path = Agni::ModuleDeclarationPath(text);
  const auto word = [&](Agni::Span span) {
    return text.substr(span.m_Start, span.m_End - span.m_Start);
  };
  if (path.size() != 3 || path[0].m_Start != text.find("caf") ||
      word(path[0]) != "caf\xc3\xa9" || word(path[1]) != "api" ||
      word(path[2]) != "io") {
    std::fputs("module path lost byte offsets or separators\n", stderr);
    std::exit(1);
  }
  if (!Agni::ModuleDeclarationPath("fn f() {} module later;").empty() ||
      !Agni::ModuleDeclarationPath("/* unfinished module later;").empty()) {
    std::fputs("a later identifier cannot introduce a module\n", stderr);
    std::exit(1);
  }
  const std::string imports =
      "\"import hidden\" /* import ignored */ import .local::file;";
  const auto selected =
      Agni::KeywordPath(imports, {0, imports.size()}, "import");
  if (selected.size() != 2 || selected[0].m_Start != imports.find("local") ||
      selected[1].m_End != imports.find(';') ||
      Agni::IdentifierSpan(imports, {0, imports.size()}, "hidden").m_End != 0) {
    std::fputs("keyword path included trivia or a literal\n", stderr);
    std::exit(1);
  }
  const std::string member = "receiver /* c */ .\tfield : ";
  const auto after = Agni::MemberAfter(member, member.find(' '));
  const auto before = Agni::IdentifierBefore(member, member.size(), ':');
  if (after.m_Start != member.find("field") || before.m_Start != after.m_Start ||
      before.m_End != after.m_End || after.m_End != after.m_Start + 5 ||
      Agni::IdentifierBefore(member, member.size(), '<').m_End != 0) {
    std::fputs("member boundaries changed\n", stderr);
    std::exit(1);
  }
}
