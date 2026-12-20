#pragma once

#include <string>

namespace Agni {

namespace llvm_internal {
[[noreturn]] void SinkError(const std::string& message);
std::string Unsigiled(const std::string& spelled);
}  // namespace llvm_internal

}  // namespace Agni
