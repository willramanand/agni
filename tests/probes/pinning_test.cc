#include "borrow/Pinning.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Program.hpp"
#include "modules/Load.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "target.hpp"

namespace fs = std::filesystem;
using namespace Agni;

namespace {

std::optional<std::string> read_text(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) {
    return std::nullopt;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string json_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    switch (c) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x",
                        static_cast<unsigned char>(c));
          out += buf;
        } else {
          out += c;
        }
        break;
    }
  }
  return out;
}

void emit_diag(const Diagnostic& d, bool& first) {
  if (!first) {
    std::cout << ',';
  }
  first = false;
  std::string notes;
  if (d.m_Facts) {
    for (const auto& orig : d.m_Facts->m_Origin) {
      if (!notes.empty()) {
        notes += "; ";
      }
      notes += orig.m_Message;
    }
  }
  for (const auto& rel : d.m_Related) {
    if (!notes.empty()) {
      notes += "; ";
    }
    notes += rel.second;
  }
  std::string loc;
  if (d.m_Location) {
    loc = d.m_Location->m_File + ":" + std::to_string(d.m_Location->m_Start.first);
  }
  std::cout << "{\"code\":\"" << json_escape(d.m_Code) << "\""
            << ",\"severity\":\"error\""
            << ",\"loc\":\"" << json_escape(loc) << "\""
            << ",\"message\":\"" << json_escape(d.m_Message) << "\""
            << ",\"notes\":\"" << json_escape(notes) << "\"}";
}

void Analyze(Source& entry, Program& program, const fs::path& src_path,
             const TargetDescription& target) {
  ClearThreadBail();
    std::vector<Token> toks;
    Module mod;
    if (!TryLex(entry, toks) || !TryParse(entry, toks, mod)) {
      return;
    }
    program = LoadProgram(entry, std::move(mod), src_path.parent_path(),
                          nullptr, target);
    if (HasThreadBail()) {
      ClearThreadBail();
      return;
    }
    Check(program, true);
    if (HasThreadBail()) {
      ClearThreadBail();
      return;
    }
    uint64_t borrow_work = 0;
    if (!TryCheckBorrows(program, borrow_work) || HasThreadBail()) {
      ClearThreadBail();
      return;
    }
    (void)Pinning::CheckPinning(program, entry);
    ClearThreadBail();
}

}  // namespace

static int RunProbe(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "usage: pin_probe [--audit] <file.agni>\n";
    return 2;
  }
  bool run_audit = false;
  fs::path src_path;
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "--audit") {
      run_audit = true;
    } else {
      src_path = fs::path(arg);
    }
  }
  if (src_path.empty()) {
    return 2;
  }

  const auto text = read_text(src_path);
  if (!text) {
    std::fprintf(stderr, "cannot read %s\n", src_path.string().c_str());
    return 1;
  }
  Source entry{src_path.string(), *text, {}};
  const TargetDescription target = host_target();
  Program program;
  Analyze(entry, program, src_path, target);

  std::vector<std::string> audit;
  if (run_audit) {
    audit = Pinning::AuditFixedMutMethods(program);
  }

  bool first_diag = true;
  int error_count = 0;
  std::cout << "{\"diagnostics\":[";
  auto dump_source = [&](const Source* s) {
    if (!s) {
      return;
    }
    for (const auto& d : s->m_Diagnostics) {
      ++error_count;
      emit_diag(d, first_diag);
    }
  };
  if (program.m_Units.empty()) {
    dump_source(&entry);
  } else {
    for (const auto& u : program.m_Units) {
      if (u) {
        dump_source(u->m_Source);
      }
    }
  }
  std::cout << "],\"audit\":[";
  for (size_t i = 0; i < audit.size(); ++i) {
    if (i != 0) {
      std::cout << ',';
    }
    std::cout << "\"" << json_escape(audit[i]) << "\"";
  }
  std::cout << "],\"error_count\":" << error_count << "}\n";
  return error_count == 0 ? 0 : 1;
}

int main(int argc, char** argv) {
  return RunProbe(argc, argv);
}
