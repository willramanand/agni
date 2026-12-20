#ifndef AGNI_SRC_SYNTAX_LAYOUT_H_
#define AGNI_SRC_SYNTAX_LAYOUT_H_

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

#include "source/Span.hpp"
#include "syntax/token.h"

namespace Agni {

struct SyntaxLayout {
  enum Role {
    kNone,
    kPrefix,
    kSuffix,
    kAngleOpen,
    kAngleClose,
    kBlock,
    kMembers,
    kEnum,
    kMatch,
    kList,
    kControl,
    kTight,
    kIfArm  // an `if` expression arm: one line when the whole chain fits as
            // values only
  };
  // Logical tokens include parser splits such as nested generic closers and '>
  // ='.
  std::vector<Token> tokens;
  std::vector<std::pair<size_t, Role>> roles;
  // Byte spans of every parsed type path (identifier segments joined by '::').
  std::vector<Span> type_paths = {};
  void Mark(size_t byte, Role role) {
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
  Role RoleAt(size_t byte) const {
    auto at = std::lower_bound(roles.begin(), roles.end(), byte,
                               [](const auto& entry, size_t position) {
                                 return entry.first < position;
                               });
    return at != roles.end() && at->first == byte ? at->second : kNone;
  }
};

}  // namespace Agni

#endif  // AGNI_SRC_SYNTAX_LAYOUT_H_
