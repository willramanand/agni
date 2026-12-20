#include "syntax/path_spans.h"

#include <stdexcept>
#include <string>

#include "source/span.h"

void CheckPathSpans() {
  const std::string text =
      "\xef\xbb\xbf// module ignored;\r\nmodule /* ignored */ "
      "caf\xc3\xa9::api.io;";
  const auto path = crux::module_declaration_path(text);
  const auto word = [&](crux::Span span) {
    return text.substr(span.start, span.end - span.start);
  };
  if (path.size() != 3 || path[0].start != text.find("caf") ||
      word(path[0]) != "caf\xc3\xa9" || word(path[1]) != "api" ||
      word(path[2]) != "io") {
    throw std::runtime_error("module path lost byte offsets or separators");
  }
  if (!crux::module_declaration_path("fn f() {} module later;").empty() ||
      !crux::module_declaration_path("/* unfinished module later;").empty()) {
    throw std::runtime_error("a later identifier cannot introduce a module");
  }
  const std::string imports =
      "\"import hidden\" /* import ignored */ import .local::file;";
  const auto selected =
      crux::keyword_path(imports, {0, imports.size()}, "import");
  if (selected.size() != 2 || selected[0].start != imports.find("local") ||
      selected[1].end != imports.find(';') ||
      crux::identifier_span(imports, {0, imports.size()}, "hidden").end != 0) {
    throw std::runtime_error("keyword path included trivia or a literal");
  }
  const std::string member = "receiver /* c */ .\tfield : ";
  const auto after = crux::member_after(member, member.find(' '));
  const auto before = crux::identifier_before(member, member.size(), ':');
  if (after.start != member.find("field") || before.start != after.start ||
      before.end != after.end || after.end != after.start + 5 ||
      crux::identifier_before(member, member.size(), '<').end != 0) {
    throw std::runtime_error("member boundaries changed");
  }
}
