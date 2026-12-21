#include "lsp/ActionsInternal.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ReviewedEdit.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "lsp/Workspace.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/NameLookup.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::lsp {

void EmitDiagnosticQuickFix(const ActionSink& sink, const Analysis& analysis,
                            const Document& document, const Unit* root,
                            const Diagnostic& diagnostic,
                            const ReviewedFix* facade,
                            std::optional<TextScan>& scan) {
  const auto& source = *analysis.source;
  const auto& text = source.m_Text;
  const auto span = diagnostic.m_Span;

  if (diagnostic.m_Code == "E0310" && root) {
    const Expr* match = nullptr;
    for (const auto& function : root->m_Module.m_Functions) {
      match = MatchAt(function.m_Body.Get(), span);
      if (match) {
        break;
      }
    }
    if (!match || match->m_Args.empty() || match->m_Arms.empty()) {
      return;
    }
    const auto& scrutinee = match->m_Args[0]->m_Type;
    const auto& type = scrutinee.Reference() && scrutinee.m_Element
                           ? *scrutinee.m_Element
                           : scrutinee;
    const auto found = analysis.program->m_Enumerations->find(type.m_Name);
    if (type.m_Form == Type::Form::Result ||
        found == analysis.program->m_Enumerations->end()) {
      return;
    }
    std::set<std::string> covered;
    bool wildcard = false;
    for (const auto& arm : match->m_Arms) {
      wildcard = wildcard || arm->m_Wildcard;
      covered.insert(arm->m_Variant);
    }
    // A value match needs a value per arm: copy a binding-free arm's
    // expression.
    std::string value;
    if (!match->m_StatementMatch) {
      for (const auto& arm : match->m_Arms) {
        if (arm->m_Wildcard || !arm->m_Bindings.empty() || !arm->m_Expr ||
            arm->m_Span.m_End > text.size()) {
          continue;
        }
        const auto arm_text =
            text.substr(arm->m_Span.m_Start, arm->m_Span.m_End - arm->m_Span.m_Start);
        const auto arrow = arm_text.find("=>");
        if (arrow != std::string::npos) {
          auto rest = Trimmed(arm_text.substr(arrow + 2));
          if (rest.ends_with(',')) {
            rest.pop_back();
          }
          value = Trimmed(rest);
        }
        break;
      }
      if (value.empty()) {
        return;
      }
    }
    if (wildcard) {
      return;
    }
    const auto& last = *match->m_Arms.back();
    const auto indent = LineIndent(text, last.m_Span.m_Start);
    std::string inserted;
    size_t missing = 0;
    bool unhandled = false;
    for (const auto& variant : found->second->m_Variants) {
      if (covered.contains('.' + variant.m_Name)) {
        continue;
      }
      ++missing;
      // c-debt-batch5: an owned scrutinee's result-bearing payload field
      // cannot be omitted (E0301), so the arm binds it and discards it
      // explicitly.
      std::vector<std::string> results;
      if (!scrutinee.Reference()) {
        for (const auto& field : variant.m_Fields) {
          if (field.m_Type.ContainsResult()) {
            results.push_back(field.m_Name);
          }
        }
      }
      inserted += '\n' + indent + '.' + variant.m_Name;
      for (size_t i = 0; i < results.size(); ++i) {
        inserted += (i ? ", " : " { ") + results[i];
      }
      inserted += results.empty() ? " => " : " } => ";
      if (!match->m_StatementMatch) {
        unhandled = unhandled || !results.empty();
        inserted += value + ',';
        continue;
      }
      std::string body;
      for (const auto& name : results) {
        body += " discard " + name + ";";
      }
      inserted += body.empty() ? std::string("{}") : "{" + body + " }";
    }
    // A value arm has no statement to discard the payload in: offer nothing
    // rather than an edit that is E0301.
    if (!missing || unhandled) {
      return;
    }
    sink.emit(missing == 1 ? "Add the missing match arm"
                           : "Add the missing match arms",
              source.m_Path, text,
              {{Span{last.m_Span.m_End, last.m_Span.m_End}, std::move(inserted)}},
              true);
  } else if (diagnostic.m_Code == "E0100") {
    // The standard facade is a suggestion. A workspace declaration
    // with the same name is still a valid alternative.
    if (!root || !diagnostic.m_Facts ||
        !PlainIdentifier(diagnostic.m_Facts->m_Place) ||
        !can_import_name(*root, diagnostic.m_Facts->m_Place) ||
        source.m_Text != document.text) {
      return;
    }
    const auto& name = diagnostic.m_Facts->m_Place;
    const auto index = sink.workspace();
    if (!index) {
      return;
    }
    std::set<std::string> paths;
    const auto place = FindImportInsertion(text, analysis.imports);
    if (place.top || place.at > span.m_Start) {
      return;
    }
    std::set<std::string> imported;
    for (const auto& [path, where] : analysis.imports) {
      (void)where;
      // The parser stores dotted paths, including aliased imports.
      imported.insert(DisplayName(path));
    }
    for (const auto& symbol : index->symbols) {
      if (symbol.name != name || !symbol.public_symbol ||
          symbol.module.empty() || symbol.module == root->m_Module.m_Name ||
          !ImportCandidate(*diagnostic.m_Facts, symbol.kind)) {
        continue;
      }
      const auto path = ImportModulePath(symbol.module, symbol.package_entry);
      if (!path) {
        continue;
      }
      const auto item = *path + "::" + name;
      if ((facade &&
           facade->m_Edits.front().second == place.line("import " + item + ';')) ||
          imported.contains(item)) {
        continue;
      }
      paths.insert(item);
      if (paths.size() + (facade ? 1 : 0) >= kMaxImportCandidates) {
        break;
      }
    }
    for (const auto& path : paths) {
      sink.emit("Import " + path, source.m_Path, text,
                {{Span{place.at, place.at}, place.line("import " + path + ';')}},
                !facade && paths.size() == 1);
    }
  } else if (root && diagnostic.m_Facts &&
             (diagnostic.m_Facts->m_Rule ==
                  DiagnosticRules::missing_unsafe.name ||
              diagnostic.m_Facts->m_Rule ==
                  DiagnosticRules::missing_storage_unsafe.name) &&
             source.m_Text == document.text) {
    const auto found = FindStmtInModule(root->m_Module, span, text);
    if (!found || !found->stmt || !found->function ||
        found->function->m_ExpressionBody || found->in_unsafe ||
        UnsafeWrapHidesBinding(*found, analysis.layout.m_Tokens)) {
      return;
    }
    const auto stmt_span = found->stmt->m_Span;
    if (stmt_span.m_Start >= stmt_span.m_End || stmt_span.m_End > text.size()) {
      return;
    }
    const std::string_view stmt_view(text.data() + stmt_span.m_Start,
                                     stmt_span.m_End - stmt_span.m_Start);
    if (stmt_view.starts_with("unsafe") && stmt_view.size() > 6 &&
        !ActionIdentifierChar(stmt_view[6])) {
      return;
    }
    auto before = stmt_span.m_Start;
    while (before > 0 &&
           std::isspace(static_cast<unsigned char>(text[before - 1]))) {
      --before;
    }
    if (before > 0 && text[before - 1] == '{' &&
        KeywordBefore(text, before - 1, "unsafe")) {
      return;
    }
    sink.emit("Wrap statement in 'unsafe { ... }'", source.m_Path, text,
              UnsafeWrapEdits(text, stmt_span), false);
  } else if (diagnostic.m_Facts && root &&
             diagnostic.m_Facts->m_Rule ==
                 DiagnosticRules::ambiguous_function.name) {
    for (const auto& function : root->m_Module.m_Functions) {
      if (function.m_Span.m_Start != span.m_Start ||
          function.m_Span.m_End != span.m_End || !function.m_Body ||
          function.m_Closure || function.m_PartialBody ||
          function.m_Body->m_Span.m_Start > text.size()) {
        continue;
      }
      // Comments before `{` are skipped, so the edit lands after the
      // signature (c-debt-batch1); one scan per request, floored at the
      // function (c-debt-batch2).
      if (!scan) {
        scan = ScanText(text);
      }
      if (scan->truncated) {
        break;
      }
      const auto at = scan->CodeEndBefore(text, function.m_Body->m_Span.m_Start,
                                          function.m_Span.m_Start);
      // A candidate alone gives no evidence of a return path.
      // Offer the complete set of direct inputs as one reviewed choice.
      std::set<size_t> direct;
      for (const auto& origin : diagnostic.m_Facts->m_Origin) {
        if (origin.m_Role == "direct-input") {
          direct.insert(origin.m_Location.m_Bytes.m_Start);
        }
      }
      std::string list;
      size_t listed = 0;
      for (const auto& parameter : function.m_Parameters) {
        if (!parameter.m_Type.ContainsBorrow() ||
            !PlainIdentifier(parameter.m_Name)) {
          continue;
        }
        if (direct.contains(parameter.m_Span.m_Start)) {
          list += (list.empty() ? "" : ", ") + parameter.m_Name;
          ++listed;
        }
      }
      if (!direct.empty() && listed == direct.size()) {
        sink.emit("Return a borrow from '" + list + "'", source.m_Path, text,
                  {{Span{at, at}, " from " + list}}, false);
      }
      break;
    }
  } else if (diagnostic.m_Code == "E0104") {
    const auto found = sink.resolve_at(span.m_Start);
    if (!found || found->m_Kind != SymbolReference::Kind::Local ||
        PathKey(fs::path(found->m_Target)) != PathKey(source.m_Path) ||
        found->m_Declaration.m_Start > text.size()) {
      return;
    }
    auto at = found->m_Declaration.m_Start;
    while (at > 0 && std::isspace(static_cast<unsigned char>(text[at - 1]))) {
      --at;
    }
    if (at < 3 || text.compare(at - 3, 3, "let") != 0 ||
        (at > 3 && ActionIdentifierChar(text[at - 4]))) {
      return;
    }
    // `if let` / `while let` bind patterns, not `let` statements.
    if (KeywordBefore(text, at - 3, "if") ||
        KeywordBefore(text, at - 3, "while")) {
      return;
    }
    sink.emit(
        "Make '" +
            text.substr(found->m_Declaration.m_Start,
                        found->m_Declaration.m_End - found->m_Declaration.m_Start) +
            "' mutable (var)",
        source.m_Path, text, {{Span{at - 3, at}, "var"}}, true);
  } else if (diagnostic.m_Code == "E0108" && root) {
    // D278: a `return` stub of the result type's zero value before the body's
    // `}`; types with no obvious zero get no action.
    for (const auto& function : root->m_Module.m_Functions) {
      if (function.m_Span.m_Start != span.m_Start ||
          function.m_Span.m_End != span.m_End || !function.m_Body) {
        continue;
      }
      const auto& result = function.m_Result;
      std::string value;
      if (result.m_Form == Type::Form::Optional) {
        value = "null";
      } else if (result.m_Form == Type::Form::Named && result.Integer()) {
        value = "0";
      } else if (result.m_Form == Type::Form::Named && result.Floating()) {
        value = "0.0";
      } else if (result.m_Form == Type::Form::Named && result.m_Name == "bool") {
        value = "false";
      }
      auto close = std::min(function.m_Body->m_Span.m_End, text.size());
      while (close > 0 &&
             std::isspace(static_cast<unsigned char>(text[close - 1]))) {
        --close;
      }
      if (value.empty() || close == 0 || text[close - 1] != '}') {
        break;
      }
      --close;  // the `}`
      auto line = close;
      while (line > 0 && (text[line - 1] == ' ' || text[line - 1] == '\t')) {
        --line;
      }
      const bool own_line = line == 0 || text[line - 1] == '\n';
      const auto stub = "return " + value + ";";
      if (own_line) {
        sink.emit("Add a 'return " + value + ";' stub", source.m_Path, text,
                  {{Span{line, line},
                    LineIndent(text, close) + "    " + stub + "\n"}},
                  true);
      } else {
        sink.emit("Add a 'return " + value + ";' stub", source.m_Path, text,
                  {{Span{close, close}, stub + " "}}, true);
      }
      break;
    }
  } else if (diagnostic.m_Code == "E0101" &&
             std::get_if<DuplicateBinding>(diagnostic.m_Subject.get())) {
    // D278: the fix is a choice of name, so the action starts the editor's
    // rename on the binding (`editor.action.rename`, a client command; no
    // `executeCommand` here, D265).
    sink.emit_command("Rename the duplicate name", "editor.action.rename");
  } else if (diagnostic.m_Code == "E0110") {
    // D278: import the module the workspace knows under the written path.
    const auto* missing = std::get_if<MissingModule>(diagnostic.m_Subject.get());
    if (!missing || missing->m_Path.empty() || !root) {
      return;
    }
    const auto index = sink.workspace();
    if (!index) {
      return;
    }
    const auto written = DisplayName(missing->m_Path);
    std::set<std::string> paths;
    for (const auto& symbol : index->symbols) {
      if (symbol.module.empty() || symbol.module == root->m_Module.m_Name) {
        continue;
      }
      const auto path = ImportModulePath(symbol.module, symbol.package_entry);
      if (path && *path == written) {
        paths.insert(*path);
      }
    }
    const auto place = FindImportInsertion(text, analysis.imports);
    for (const auto& path : paths) {
      sink.emit("Import " + path, source.m_Path, text,
                {{Span{place.at, place.at}, place.line("import " + path + ';')}},
                paths.size() == 1);
    }
  } else if (diagnostic.m_Code == "E0311" && span.m_Start < span.m_End) {
    // The arm span runs to its trailing comma; an arm alone on its line(s)
    // takes the whole lines with it.
    auto start = span.m_Start;
    auto end = span.m_End;
    while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) {
      ++end;
    }
    auto line_start = start;
    while (line_start > 0 &&
           (text[line_start - 1] == ' ' || text[line_start - 1] == '\t')) {
      --line_start;
    }
    const bool own_line_before =
        line_start == 0 || text[line_start - 1] == '\n';
    size_t line_after = end;
    // A trailing block comment closed on the same line (`.a => 1, /* why */`)
    // belongs to the arm's line too; one spanning lines stays.
    while (own_line_before && text.compare(line_after, 2, "/*") == 0) {
      const auto close = text.find("*/", line_after + 2);
      if (close == std::string::npos ||
          text.find_first_of("\r\n", line_after) < close) {
        break;
      }
      line_after = close + 2;
      while (line_after < text.size() &&
             (text[line_after] == ' ' || text[line_after] == '\t')) {
        ++line_after;
      }
    }
    // A trailing line comment (`.a => 1, // why`) belongs to the arm's line.
    if (own_line_before && text.compare(line_after, 2, "//") == 0) {
      while (line_after < text.size() && text[line_after] != '\n' &&
             text[line_after] != '\r') {
        ++line_after;
      }
    }
    if (line_after < text.size() && text[line_after] == '\r') {
      ++line_after;
    }
    const bool own_line_after =
        line_after >= text.size() || text[line_after] == '\n';
    if (own_line_before && own_line_after) {
      const std::string_view indent(text.data() + line_start,
                                    start - line_start);
      start = line_start;
      end = std::min(text.size(), line_after + 1);
      // `//` comment lines right above the arm (no blank line between)
      // describe it: they go too (D356). Only lines at the arm's own indent
      // that are not code: a commented-out arm (`// .b => 2,`) or a
      // less-indented note stays (D359).
      while (start > 0) {
        const size_t newline = start - 1;
        size_t begin = newline;
        while (begin > 0 && text[begin - 1] != '\n') {
          --begin;
        }
        size_t first = begin;
        while (first < newline && (text[first] == ' ' || text[first] == '\t')) {
          ++first;
        }
        // c-debt-batch1: a one-line `/* note */` (the whole line) counts too.
        std::string_view content(text.data() + first, newline - first);
        while (!content.empty() &&
               (content.back() == '\r' || content.back() == ' ' ||
                content.back() == '\t')) {
          content.remove_suffix(1);
        }
        const bool block_line = content.size() >= 4 &&
                                content.starts_with("/*") &&
                                content.ends_with("*/") &&
                                content.find("*/") == content.size() - 2;
        if ((!content.starts_with("//") && !block_line) ||
            std::string_view(text.data() + begin, first - begin) != indent ||
            content.find("=>") != std::string_view::npos) {
          break;
        }
        start = begin;
      }
    } else if (own_line_after) {
      // The last arm on a line shared with another arm: the spacing before it
      // goes, so no trailing whitespace is left (D356).
      start = line_start;
    }
    sink.emit("Remove the unreachable match arm", source.m_Path, text,
              {{Span{start, end}, ""}}, true);
  } else if (diagnostic.m_Code == "E0412" && root && analysis.program) {
    const auto* subject =
        std::get_if<MissingRequirement>(diagnostic.m_Subject.get());
    if (!subject) {
      return;
    }
    const auto& name = subject->m_Member;
    // Statement conformances (`u32 impl Hash;`) validate their target
    // spelling so compound / generic / parser-recovered targets get no stub.
    const auto matched =
        std::ranges::find_if(root->m_Module.m_Conformances, [&](const auto& c) {
          return c.m_Span.m_Start <= span.m_Start && span.m_Start < c.m_Span.m_End;
        });
    if (matched == root->m_Module.m_Conformances.end()) {
      return;
    }
    std::string owner;
    if (matched->m_Statement) {
      if (matched->m_TargetSpan.m_Start >= matched->m_TargetSpan.m_End ||
          matched->m_TargetSpan.m_End > text.size()) {
        return;
      }
      // c-debt-batch6/7/8: only a plain or `a::B` path target gets a stub;
      // a compound (`[4]u8`, `&T`) or generic instance (`Holder<u8>`) target
      // gets none.
      auto before = matched->m_TargetSpan.m_Start;
      while (before > 0 && (text[before - 1] == ' ' ||
                            text[before - 1] == '\t' ||
                            text[before - 1] == '\r')) {
        --before;
      }
      const bool item_start =
          before == 0 || text[before - 1] == '\n' || text[before - 1] == ';' ||
          text[before - 1] == '}' ||
          (before >= 2 && text[before - 1] == '/' && text[before - 2] == '*');
      if (!item_start || matched->m_Target.m_Form != Type::Form::Named ||
          (matched->m_Target.m_Args && !matched->m_Target.m_Args->empty())) {
        return;
      }
      for (const char ch : std::string_view(text).substr(
               matched->m_TargetSpan.m_Start,
               matched->m_TargetSpan.m_End - matched->m_TargetSpan.m_Start)) {
        if (ActionIdentifierChar(ch) || ch == ':') {
          owner += ch;
        } else if (!std::isspace(static_cast<unsigned char>(ch))) {
          owner.clear();
          break;
        }
      }
      if (owner.empty()) {
        return;
      }
    } else {
      owner = subject->m_Owner;
      if (!PlainIdentifier(owner)) {
        return;
      }
    }
    // Resolve the checked interface, including imports under an alias.
    const Unit* home = nullptr;
    const Interface* declared = nullptr;
    for (const auto& unit : analysis.program->m_Units) {
      if (unit->m_Module.m_Name != subject->m_Module) {
        continue;
      }
      for (const auto& interface : unit->m_Module.m_Interfaces) {
        if (interface.m_Name == subject->m_InterfaceName) {
          declared = &interface;
          home = unit.get();
          break;
        }
      }
      break;
    }
    if (!declared) {
      return;
    }
    // After the struct / enum whose list holds the item, else after the
    // statement.
    const auto insertion_at = [&]() {
      size_t at = std::string::npos;
      for (const auto& s : root->m_Module.m_Structures) {
        if (s.m_Span.m_Start <= span.m_Start && span.m_End <= s.m_Span.m_End) {
          at = s.m_Span.m_End;
        }
      }
      for (const auto& e : root->m_Module.m_Enumerations) {
        if (e.m_Span.m_Start <= span.m_Start && span.m_End <= e.m_Span.m_End) {
          at = e.m_Span.m_End;
        }
      }
      if (at == std::string::npos) {
        const auto semicolon = text.find(';', span.m_End);
        at = semicolon == std::string::npos ? text.size() : semicolon + 1;
      }
      return at;
    };
    auto member = owner;
    member.append(".").append(name);
    if (subject->m_Kind == MissingRequirement::Kind::AssocType) {
      const bool has_type = std::ranges::any_of(
          declared->m_Types,
          [&](const AssociatedType& r) { return r.m_Name == name; });
      if (!has_type) {
        return;
      }
      const auto at = insertion_at();
      sink.emit("Add `type " + member + "` stub", source.m_Path, text,
                {{Span{at, at}, "\n\ntype " + member + " = i32;"}}, true);
      return;
    }
    if (subject->m_Kind == MissingRequirement::Kind::AssocConst) {
      const AssociatedConst* assoc_const = nullptr;
      for (const auto& r : declared->m_Constants) {
        if (r.m_Name == name) {
          assoc_const = &r;
          break;
        }
      }
      if (!assoc_const) {
        return;
      }
      const auto stub =
          AssocConstStub(*analysis.program, *root, *home, assoc_const->m_Type);
      if (!stub) {
        return;
      }
      const auto at = insertion_at();
      auto declaration = "\n\nconst " + member;
      declaration.append(": ").append(*stub).append(";");
      sink.emit("Add `const " + member + "` stub", source.m_Path, text,
                {{Span{at, at}, std::move(declaration)}}, true);
      return;
    }
    const Function* requirement = nullptr;
    for (const auto& r : declared->m_Requirements) {
      if (r.m_Name == name) {
        requirement = &r;
      }
    }
    if (!requirement) {
      return;
    }
    const auto signature =
        RequirementSignature(*analysis.program, *root, *home, *declared,
                             *matched, *requirement, owner);
    if (!signature) {
      return;
    }
    const auto at = insertion_at();
    sink.emit("Add `fn " + member + "` stub", source.m_Path, text,
              {{Span{at, at}, "\n\n" + *signature + " {\n}"}}, true);
  } else if (diagnostic.m_Code == "E0419" && span.m_Start < span.m_End &&
             span.m_End <= text.size() && text[span.m_Start] == '<' &&
             text[span.m_End - 1] == '>') {
    // IS1 A8 (D727): a generic owner's params are implicit; drop the written
    // `<..>`.
    sink.emit("Remove the owner's parameters", source.m_Path, text,
              {{Span{span.m_Start, span.m_End}, ""}}, true);
  } else if (diagnostic.m_Code == "E0006") {
    sink.emit("Close the block comment", source.m_Path, text,
              {{Span{text.size(), text.size()}, "*/"}}, true);
  } else if (diagnostic.m_Code == "E0111" && analysis.program) {
    const auto* item =
        std::get_if<PrivateDeclaration>(diagnostic.m_Subject.get());
    if (!item || !PlainIdentifier(item->m_Name)) {
      return;
    }
    for (const auto& unit : analysis.program->m_Units) {
      if (unit->m_Module.m_Name != item->m_Module) {
        continue;
      }
      const auto& unit_text = unit->m_Source->m_Text;
      const auto key = PathKey(fs::path(unit->m_Source->m_Path));
      if (item->m_Span.m_Start >= item->m_Span.m_End ||
          item->m_Span.m_End > unit_text.size() ||
          !sink.can_make_public(key, unit_text)) {
        break;
      }
      // Other declarations may share the line. Start at the checked
      // declaration.
      auto at = item->m_Span.m_Start;
      const auto blanks = [&] {
        while (at < unit_text.size() &&
               std::isspace(static_cast<unsigned char>(unit_text[at]))) {
          ++at;
        }
      };
      blanks();
      // `pub` goes after leading annotations (`@target::os("linux") fn f`),
      // never before the `@` (c-debt-batch2). The declaration span starts at
      // its first annotation.
      while (at < item->m_Span.m_End && unit_text[at] == '@') {
        ++at;
        while (at < unit_text.size() &&
               (ActionIdentifierChar(unit_text[at]) || unit_text[at] == ':')) {
          ++at;
        }
        if (at < unit_text.size() && unit_text[at] == '(') {
          size_t depth = 0;
          for (bool quoted = false; at < unit_text.size(); ++at) {
            const char c = unit_text[at];
            if (quoted) {
              if (c == '\\') {
                ++at;
              } else if (c == '"') {
                quoted = false;
              }
            } else if (c == '"') {
              quoted = true;
            } else if (c == '(') {
              ++depth;
            } else if (c == ')' && --depth == 0) {
              ++at;
              break;
            }
          }
        }
        blanks();
      }
      sink.emit("Make '" + item->m_Name + "' public", unit->m_Source->m_Path,
                unit_text, {{Span{at, at}, "pub "}}, true);
      break;
    }
  }
}

}  // namespace Agni::lsp
