#ifndef AGNI_SRC_DIAGNOSTICS_DIAGNOSTIC_H_
#define AGNI_SRC_DIAGNOSTICS_DIAGNOSTIC_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "source/span.h"

namespace crux {

enum class DiagnosticVersion { v11, v12 };
std::optional<DiagnosticVersion> diagnostic_version(std::string_view value);

// These facts survive merging diagnostics from other source files and threads.
struct DiagnosticOrigin {
  std::string role;
  Location location;
  std::string message;
};

// The edits in one alternative belong to one analyzed snapshot, which may
// be an unsaved buffer or a unit already merged into another. Apply together.
struct ReviewedFix {
  std::string title, file, original_sha256;
  std::vector<std::pair<Span, std::string>> edits;
};
struct DiagnosticFacts {
  std::string kind, rule, operation;
  std::string place = {};
  std::vector<DiagnosticOrigin> origin = {};
  std::vector<std::string> notes = {};
  std::vector<ReviewedFix> reviews = {};
};

// Workspace actions use the actual subject of the failed check. These
// identities belong to one analysis, so they do not appear in portable
// diagnostic reports.
struct DuplicateBinding {
  std::string name;
};
struct MissingModule {
  std::string path;
};
struct PrivateDeclaration {
  std::string module, name;
  Span span;
};
struct MissingRequirement {
  enum class Kind { Method, AssocType, AssocConst };
  Kind kind;
  std::string module, interface_name, owner, member;
};
using DiagnosticSubject = std::variant<DuplicateBinding, MissingModule,
                                       PrivateDeclaration, MissingRequirement>;
enum class LintLevel { Off, Info, Warn, Error, Forbid };
struct Diagnostic {
  std::string code, message;
  Span span;
  std::optional<Location> location;
  std::vector<std::pair<Location, std::string>> related = {};
  // Report order on this thread (Source::fail numbers each diagnostic); merges
  // across units keep it, so the first diagnostic is the first one reported
  // (D202).
  std::uint64_t sequence = 0;
  // A machine-applicable rewrite (lint quick fixes, D-C219).
  std::optional<std::string> fix = {};
  std::optional<DiagnosticFacts> facts = {};
  std::shared_ptr<const DiagnosticSubject> subject = {};
  // Some fixes also remove punctuation outside the primary diagnostic.
  Span fix_range = {};
  LintLevel lint_level = LintLevel::Warn;
  Span edit_range(Span primary) const {
    return fix_range.start < fix_range.end ? fix_range : primary;
  }
};

}  // namespace crux

#endif  // AGNI_SRC_DIAGNOSTICS_DIAGNOSTIC_H_
