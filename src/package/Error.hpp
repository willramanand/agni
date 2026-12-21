#pragma once

#include <stdexcept>
#include <string>
#include <utility>

namespace Agni::project {

struct Error : std::runtime_error {
  std::string code;
  Error(std::string code, const std::string& message)
      : std::runtime_error(message), code(std::move(code)) {}
};

}  // namespace Agni::project
