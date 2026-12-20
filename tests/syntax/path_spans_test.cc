#include "syntax/path_spans.h"

#include <stdexcept>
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
    throw std::runtime_error("module path lost byte offsets or separators");
  }
  if (!Agni::ModuleDeclarationPath("fn f() {} module later;").empty() ||
      !Agni::ModuleDeclarationPath("/* unfinished module later;").empty()) {
    throw std::runtime_error("a later identifier cannot introduce a module");
  }
  const std::string imports =
      "\"import hidden\" /* import ignored */ import .local::file;";
  const auto selected =
      Agni::KeywordPath(imports, {0, imports.size()}, "import");
  if (selected.size() != 2 || selected[0].m_Start != imports.find("local") ||
      selected[1].m_End != imports.find(';') ||
      Agni::IdentifierSpan(imports, {0, imports.size()}, "hidden").m_End != 0) {
    throw std::runtime_error("keyword path included trivia or a literal");
  }
  const std::string member = "receiver /* c */ .\tfield : ";
  const auto after = Agni::MemberAfter(member, member.find(' '));
  const auto before = Agni::IdentifierBefore(member, member.size(), ':');
  if (after.m_Start != member.find("field") || before.m_Start != after.m_Start ||
      before.m_End != after.m_End || after.m_End != after.m_Start + 5 ||
      Agni::IdentifierBefore(member, member.size(), '<').m_End != 0) {
    throw std::runtime_error("member boundaries changed");
  }
}
