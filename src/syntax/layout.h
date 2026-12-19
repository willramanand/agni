#ifndef AGNI_SRC_SYNTAX_LAYOUT_H_
#define AGNI_SRC_SYNTAX_LAYOUT_H_

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

#include "source/span.h"
#include "syntax/token.h"

namespace crux {

struct SyntaxLayout {
  enum Role {
    None,
    Prefix,
    Suffix,
    AngleOpen,
    AngleClose,
    Block,
    Members,
    Enum,
    Match,
    List,
    Control,
    Tight,
    IfArm  // an `if` expression arm: one line when the whole chain fits as
           // values only
  };
  // Logical tokens include parser splits such as nested generic closers and '>
  // ='.
  std::vector<Token> tokens;
  std::vector<std::pair<size_t, Role>> roles;
  // Byte spans of every parsed type path (identifier segments joined by '::').
  std::vector<Span> type_paths = {};
  void mark(size_t byte, Role role) {
    if (roles.empty() || roles.back().first < byte) {
      roles.push_back({byte, role});
      return;
    }
    auto at = std::lower_bound(roles.begin(), roles.end(), byte,
                               [](const auto& entry, size_t position) {
                                 return entry.first < position;
                               });
    if (at != roles.end() && at->first == byte) {
      at->second = role;
    } else {
      roles.insert(at, {byte, role});
    }
  }
  Role role_at(size_t byte) const {
    auto at = std::lower_bound(roles.begin(), roles.end(), byte,
                               [](const auto& entry, size_t position) {
                                 return entry.first < position;
                               });
    return at != roles.end() && at->first == byte ? at->second : None;
  }
};

}  // namespace crux

#endif  // AGNI_SRC_SYNTAX_LAYOUT_H_
