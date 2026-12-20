#ifndef AGNI_SRC_SEMA_SURFACE_DESCRIBE_H_
#define AGNI_SRC_SEMA_SURFACE_DESCRIBE_H_

#include <cstddef>
#include <expected>
#include <string>

namespace Agni {

struct Program;

struct SplitInterfaceText {
  std::string decl;
  std::string layout;
  std::string borrow_export;
  std::string inline_body;
};

// Spell the four separately invalidated facets in their persisted byte order.
std::expected<SplitInterfaceText, std::string> DescribeInterface(
    const Program& program, size_t unit);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_SURFACE_DESCRIBE_H_
