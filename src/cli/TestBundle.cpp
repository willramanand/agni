#include "cli/TestBundle.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "cli/CompilerInputs.hpp"
#include "cli/CompilerTransport.hpp"
#include "cli/ProjectBuild.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/Relay.hpp"
#include "cli/TestInputs.hpp"
#include "model/Annotation.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "package/Features.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "progress.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "support/count/ParseCount.hpp"
#include "support/ToolName.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"

namespace Agni::cli {
namespace {
namespace fs = std::filesystem;
struct StagedTestProgram {
  std::string staged_source;
};

// Analyze a standalone `tests/*.agni` program and, if compatible with
// single-binary test bundling, rewrite it into a self-contained module
// `p<bundle_slot>` exposing `pub fn __agni_prog_main_<bundle_slot>(): i32`.
// Returns nullopt for any file that uses unmangled C exports/externs, `@link`,
// `import c`, `@build::embed_*`, package-local module imports, or non-standard
// `main` signatures so the caller falls back transparently to a per-program
// binary.
std::optional<StagedTestProgram> StageTestProgramForBundle(
    const fs::path& file, size_t bundle_slot, const Agni::BuildConfig& cfg,
    const std::string& import_alias, bool valid_import_alias,
    const std::map<std::string, std::string>& dependencies) {
  const auto read = Agni::ReadBounded(file, size_t{16} * 1024 * 1024);
  if (read.m_Status != Agni::BoundedRead::Status::Ok) {
    return std::nullopt;
  }
  const std::string& text = read.m_Text;
  if (text.find("embed_bytes") != std::string::npos ||
      text.find("embed_text") != std::string::npos) {
    return std::nullopt;
  }
  Agni::Source src{file.generic_string(), text, {}};
  std::vector<Agni::Token> tokens;
  Agni::Module mod;
  std::vector<Agni::Span> inactive;
  if (!Agni::TryLex(src, tokens) || !Agni::TryParseDeclOnly(src, tokens, mod) ||
      !Agni::TrySelectTarget(src, mod, cfg, inactive)) {
    return std::nullopt;
  }

  auto has_link_annotation =
      [](const std::vector<Agni::BuiltinAnnotation>& anns) {
        for (const auto& ann : anns) {
          if (ann.m_Space == "link") {
            return true;
          }
        }
        return false;
      };

  for (const auto& g : mod.m_Globals) {
    if (g.m_CExtern || has_link_annotation(g.m_Annotations)) {
      return std::nullopt;
    }
  }

  for (const auto& imp : mod.m_Imports) {
    if (!imp.m_CHeader.empty()) {
      return std::nullopt;
    }
    const size_t sep = imp.m_Path.find_first_of(".:");
    const std::string root_seg =
        sep == std::string::npos ? imp.m_Path : imp.m_Path.substr(0, sep);
    const bool allowed = root_seg == "std" ||
                         (valid_import_alias && root_seg == import_alias) ||
                         dependencies.contains(root_seg);
    if (!allowed) {
      return std::nullopt;
    }
  }

  const Agni::Function* failing_main_fn = nullptr;
  const Agni::Function* plain_main_fn = nullptr;
  size_t failing_main_count = 0;
  size_t plain_main_count = 0;
  for (const auto& fn : mod.m_Functions) {
    if (fn.m_CAbi == Agni::Function::CAbi::Export ||
        fn.m_CAbi == Agni::Function::CAbi::Extern ||
        has_link_annotation(fn.m_Annotations)) {
      return std::nullopt;
    }
    if (fn.m_Receiver || fn.m_MethodType) {
      continue;
    }
    if (fn.m_Name == "$main") {
      failing_main_fn = &fn;
      ++failing_main_count;
    } else if (fn.m_Name == "main") {
      plain_main_fn = &fn;
      ++plain_main_count;
    }
  }

  bool is_failing = false;
  bool is_void_result = false;
  if (failing_main_count == 1) {
    const auto& fn = *failing_main_fn;
    if (fn.m_Result.m_Form != Agni::Type::Form::Result || !fn.m_Result.m_Element ||
        !fn.m_Parameters.empty() || !fn.m_Generics.empty() || fn.m_AsyncFunction ||
        fn.m_UnsafeFunction || fn.m_CAbi != Agni::Function::CAbi::None ||
        fn.m_NeverResult) {
      return std::nullopt;
    }
    const auto& elem = *fn.m_Result.m_Element;
    if (elem.m_Form == Agni::Type::Form::Named && elem.m_Name == "void") {
      is_void_result = true;
    } else if (elem.m_Form == Agni::Type::Form::Named && elem.m_Name == "i32") {
      is_void_result = false;
    } else {
      return std::nullopt;
    }
    is_failing = true;
  } else if (failing_main_count == 0 && plain_main_count == 1) {
    const auto& fn = *plain_main_fn;
    if (!fn.m_Parameters.empty() || !fn.m_Generics.empty() || fn.m_AsyncFunction ||
        fn.m_UnsafeFunction || fn.m_CAbi != Agni::Function::CAbi::None ||
        fn.m_NeverResult) {
      return std::nullopt;
    }
    if (fn.m_Result.m_Form == Agni::Type::Form::Named && fn.m_Result.m_Name == "void") {
      is_void_result = true;
    } else if (fn.m_Result.m_Form == Agni::Type::Form::Named && fn.m_Result.m_Name == "i32") {
      is_void_result = false;
    } else {
      return std::nullopt;
    }
    is_failing = false;
  } else {
    return std::nullopt;
  }

  auto in_inactive = [&](size_t offset) {
    for (const auto& sp : inactive) {
      if (offset >= sp.m_Start && offset < sp.m_End) {
        return true;
      }
    }
    return false;
  };

  std::optional<Agni::Span> module_decl_span;
  std::string orig_module_name;
  std::optional<Agni::Span> main_name_span;
  size_t main_token_hits = 0;
  int brace_depth = 0;
  for (size_t i = 0; i < tokens.size(); ++i) {
    const auto& tok = tokens[i];
    if (tok.m_Kind == Agni::Token::Kind::Symbol) {
      if (tok.m_Text == "{") {
        ++brace_depth;
      } else if (tok.m_Text == "}") {
        if (brace_depth > 0) {
          --brace_depth;
        }
      }
      continue;
    }
    if (brace_depth != 0 || in_inactive(tok.m_Span.m_Start)) {
      continue;
    }
    if (!module_decl_span && tok.m_Kind == Agni::Token::Kind::Word &&
        tok.m_Text == "module") {
      for (size_t j = i + 1; j < tokens.size(); ++j) {
        if (tokens[j].m_Kind == Agni::Token::Kind::Symbol && tokens[j].m_Text == ";") {
          module_decl_span = Agni::Span{tok.m_Span.m_Start, tokens[j].m_Span.m_End};
          if (j == i + 2 && tokens[i + 1].m_Kind == Agni::Token::Kind::Word) {
            orig_module_name = tokens[i + 1].m_Text;
          }
          i = j;
          break;
        }
      }
      continue;
    }
    if (tok.m_Kind == Agni::Token::Kind::Word && tok.m_Text == "fn" &&
        i + 2 < tokens.size() && tokens[i + 1].m_Kind == Agni::Token::Kind::Word &&
        tokens[i + 1].m_Text == "main" &&
        tokens[i + 2].m_Kind == Agni::Token::Kind::Symbol &&
        tokens[i + 2].m_Text == "(") {
      main_name_span = tokens[i + 1].m_Span;
      ++main_token_hits;
    }
  }
  if (main_token_hits != 1 || !main_name_span ||
      main_name_span->m_Start > text.size() ||
      main_name_span->m_End > text.size() ||
      main_name_span->m_Start >= main_name_span->m_End) {
    return std::nullopt;
  }

  const std::string slot_str = std::to_string(bundle_slot);
  const std::string staged_mod_name = "p" + slot_str;
  std::string mod_header = "module " + staged_mod_name + ";";
  if (is_failing) {
    mod_header += " import std::io as __agni_bundle_io;";
  }

  struct ByteEdit {
    size_t start;
    size_t end;
    std::string replacement;
  };
  std::vector<ByteEdit> edits;
  if (module_decl_span) {
    edits.push_back(
        {module_decl_span->m_Start, module_decl_span->m_End, mod_header});
  } else {
    edits.push_back({0, 0, mod_header + "\n"});
  }
  edits.push_back({main_name_span->m_Start, main_name_span->m_End,
                   "__agni_orig_main_" + slot_str});

  // If the file declared `module <orig>;` (single identifier != "main") and
  // self-qualifies annotations or items as `@<orig>::...` / `<orig>::...`,
  // rewrite `<orig>` -> `p<slot>`.
  bool orig_shadowed_by_import = false;
  if (!orig_module_name.empty() && orig_module_name != "main") {
    for (const auto& imp : mod.m_Imports) {
      if (imp.m_Alias == orig_module_name || imp.m_Path == orig_module_name) {
        orig_shadowed_by_import = true;
        break;
      }
    }
  }
  if (!orig_module_name.empty() && orig_module_name != "main" &&
      !orig_shadowed_by_import) {
    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
      const auto& tok = tokens[i];
      if (tok.m_Kind != Agni::Token::Kind::Word || tok.m_Text != orig_module_name ||
          in_inactive(tok.m_Span.m_Start)) {
        continue;
      }
      if (module_decl_span && tok.m_Span.m_Start >= module_decl_span->m_Start &&
          tok.m_Span.m_End <= module_decl_span->m_End) {
        continue;
      }
      if (tokens[i + 1].m_Kind == Agni::Token::Kind::Symbol &&
          tokens[i + 1].m_Text == "::") {
        const bool preceded_by_sep =
            i > 0 && tokens[i - 1].m_Kind == Agni::Token::Kind::Symbol &&
            (tokens[i - 1].m_Text == "::" || tokens[i - 1].m_Text == ".");
        if (!preceded_by_sep) {
          edits.push_back({tok.m_Span.m_Start, tok.m_Span.m_End, staged_mod_name});
        }
      }
    }
  }

  std::sort(
      edits.begin(), edits.end(),
      [](const ByteEdit& a, const ByteEdit& b) { return a.start < b.start; });
  for (size_t i = 1; i < edits.size(); ++i) {
    if (edits[i].start < edits[i - 1].end) {
      return std::nullopt;
    }
  }

  std::string out;
  out.reserve(text.size() + 320);
  size_t cursor = 0;
  for (const auto& edit : edits) {
    if (edit.start > text.size() || edit.end > text.size() ||
        edit.start < cursor) {
      return std::nullopt;
    }
    out.append(text, cursor, edit.start - cursor);
    out.append(edit.replacement);
    cursor = edit.end;
  }
  out.append(text, cursor, text.size() - cursor);

  out.append("\npub fn __agni_prog_main_" + slot_str + "(): i32 {\n");
  if (is_failing) {
    out.append("    match __agni_orig_main_" + slot_str + "() {\n");
    if (is_void_result) {
      out.append("        ok() => { return 0; },\n");
    } else {
      out.append("        ok(code) => { return code; },\n");
    }
    out.append("        err(e) => {\n");
    out.append(
        "            discard __agni_bundle_io::eprintln($\"error: {e}\");\n");
    out.append("            return 1;\n");
    out.append("        },\n");
    out.append("    }\n");
  } else if (is_void_result) {
    out.append("    __agni_orig_main_" + slot_str + "();\n");
    out.append("    return 0;\n");
  } else {
    out.append("    return __agni_orig_main_" + slot_str + "();\n");
  }
  out.append("}\n");

  return StagedTestProgram{std::move(out)};
}

struct BundleEntry {
  size_t file_idx;
  size_t slot;
  std::string staged_source;
};

std::expected<fs::path, Project::Error> StageBundle(
    const fs::path& root, const fs::path& bundle_dir,
    std::span<const BundleEntry> bundle_entries) {
  const auto inside_bundle = bundle_dir.lexically_relative(root);
  if (!inside_bundle.empty() && (*inside_bundle.begin() == ".agni" ||
                                 *inside_bundle.begin() == ".crux")) {
    if (const auto ok = Agni::TryRequireNoLinks(root, inside_bundle,
                                                "test bundle directory");
        !ok) {
      return std::unexpected(Project::Error("PKG0002", ok.error()));
    }
  }
  std::error_code dir_ec;
  fs::create_directories(bundle_dir, dir_ec);
  if (dir_ec) {
    return std::unexpected(
        Project::Error("PKG0002", "cannot create test bundle directory: " +
                                      dir_ec.message()));
  }
  for (const auto& entry : bundle_entries) {
    if (const auto ok = Agni::cli::WriteGeneratedFileIfChanged(
            bundle_dir / ("p" + std::to_string(entry.slot) + ".agni"),
            entry.staged_source);
        !ok) {
      return std::unexpected(ok.error());
    }
  }
  // Remove stale staged modules from earlier runs with more tests.
  for (fs::directory_iterator it(bundle_dir, dir_ec), end; !dir_ec && it != end;
       it.increment(dir_ec)) {
    const std::string fname = it->path().filename().string();
    if (fname.size() > 6 && fname[0] == 'p' && fname.ends_with(".agni")) {
      const std::string num_str = fname.substr(1, fname.size() - 6);
      if (const auto parsed = Agni::ParseCount(num_str);
          parsed && *parsed >= bundle_entries.size()) {
        std::error_code rm_ec;
        fs::remove(it->path(), rm_ec);
      }
    }
  }
  std::string dispatcher;
  dispatcher.reserve(256 + bundle_entries.size() * 96);
  dispatcher += "module main;\n\n";
  dispatcher += "import std::env;\n";
  dispatcher += "import std::io;\n";
  for (const auto& entry : bundle_entries) {
    dispatcher += "import p" + std::to_string(entry.slot) + ";\n";
  }
  dispatcher += "\nfn main(): i32 {\n";
  dispatcher += "    let args = env::args();\n";
  dispatcher += "    if (args.len() < 2) {\n";
  dispatcher +=
      "        discard io::eprintln(\"agni test bundle: missing "
      "--agni-run-prog=<idx>\");\n";
  dispatcher += "        return 2;\n";
  dispatcher += "    }\n";
  dispatcher += "    let arg = args[1].to_string_lossy();\n";
  for (const auto& entry : bundle_entries) {
    const std::string s = std::to_string(entry.slot);
    dispatcher += "    if (arg == \"--agni-run-prog=";
    dispatcher += s;
    dispatcher += "\") { return p";
    dispatcher += s;
    dispatcher += "::__agni_prog_main_";
    dispatcher += s;
    dispatcher += "(); }\n";
  }
  dispatcher +=
      "    discard io::eprintln(\"agni test bundle: unknown test "
      "program argument\");\n";
  dispatcher += "    return 2;\n";
  dispatcher += "}\n";
  const fs::path main_cx = bundle_dir / "main.agni";
  if (const auto ok = Agni::cli::WriteGeneratedFileIfChanged(main_cx, dispatcher);
      !ok) {
    return std::unexpected(ok.error());
  }

  return main_cx;
}

}  // namespace

std::expected<TestBundle, Project::Error> BuildTestBundle(
    const ProjectBuild& build, const TestPackage& tests,
    const Project::FeatureSets& features,
    const std::filesystem::path& tests_dir,
    std::span<const std::filesystem::path> files, ProjectReport& report) {
  const auto sep_env =
      Agni::TryAgniEnv("SEPARATE_TEST_BINS").value_or(std::nullopt).value_or("");
  const bool separate_test_bins =
      build.options.test.separate_bins || (!sep_env.empty() && sep_env != "0");
  TestBundle bundle;
  bundle.slots.resize(files.size());
  if (separate_test_bins || files.size() < 2) {
    return bundle;
  }
  const auto& own = build.package_graph.m_Packages.at(build.package_graph.m_Entry);
  Agni::BuildConfig test_cfg;
  test_cfg.target = &build.selected;
  test_cfg.profiles =
      build.profile_chain.empty()
          ? std::vector<std::string>{build.options.build.release ? "release"
                                                                 : "dev"}
          : build.profile_chain;
  test_cfg.features_declared = true;
  test_cfg.test_build = true;
  for (const auto& [fname, unused_deps] : own.m_Features) {
    (void)unused_deps;
    test_cfg.declared_features.push_back(fname);
  }
  if (const auto fit = features.find(own.m_Id); fit != features.end()) {
    test_cfg.features.assign(fit->second.begin(), fit->second.end());
  }
  std::vector<BundleEntry> bundle_entries;
  bundle_entries.reserve(files.size());
  for (size_t idx = 0; idx < files.size(); ++idx) {
    const size_t slot = bundle_entries.size();
    if (auto staged =
            StageTestProgramForBundle(files[idx], slot, test_cfg, tests.Alias(),
                                      tests.HasAlias(), own.m_Dependencies)) {
      bundle_entries.push_back({idx, slot, std::move(staged->staged_source)});
    }
  }
  if (bundle_entries.size() < 2) {
    return bundle;
  }
  const fs::path bundle_dir = tests_dir / "_agni_test_bundle";
  const auto main_cx = StageBundle(build.root, bundle_dir, bundle_entries);
  if (!main_cx) {
    return std::unexpected(main_cx.error());
  }
  bundle.executable =
      tests_dir / (own.m_Name + "-prog-bundle" + Agni::cli::kExecutableSuffix);
  auto bundle_graph = tests.GraphFor(*main_cx, bundle_dir);
  auto bundle_res = build.Compile({.graph = bundle_graph,
                                   .active_features = features,
                                   .destination = bundle.executable,
                                   .skip_run = true});
  if (!bundle_res) {
    return std::unexpected(bundle_res.error());
  }
  const int bundle_code = bundle_res->exit_code;
  if (bundle_code == 0) {
    report.phases.insert(report.phases.end(),
                         std::make_move_iterator(bundle_res->phases.begin()),
                         std::make_move_iterator(bundle_res->phases.end()));
    for (const auto& entry : bundle_entries) {
      bundle.slots[entry.file_idx] = entry.slot;
    }
  } else {
    bundle.executable.clear();
    if (build.transport.verbose) {
      const std::lock_guard<std::mutex> lock(build.transport.verbose_mu);
      const Agni::progress::Hold quiet_progress;
      std::cerr << '[' << Agni::k_ToolName << "] test bundle build failed (exit "
                << bundle_code << "); falling back to separate test binaries\n";
      if (bundle_res->compiler) {
        Agni::cli::Relay(std::cerr, bundle_res->compiler->m_Out);
        Agni::cli::Relay(std::cerr, bundle_res->compiler->m_Err);
      }
    }
  }
  return bundle;
}
}  // namespace Agni::cli
