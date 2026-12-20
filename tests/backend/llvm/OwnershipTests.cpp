#include "backend/llvm/Ownership.hpp"

#include <llvm-c/Error.h>
#include <llvm-c/Types.h>

#include <cstddef>
#include <cstring>
#include <iostream>
#include <string>
#include <type_traits>

#include "backend/llvm/LlvmApi.hpp"

namespace {
using Agni::LlvmApi;
using Agni::LlvmBuffer;
using Agni::LlvmModule;

static_assert(!std::is_copy_constructible_v<LlvmModule>);
static_assert(!std::is_move_constructible_v<LlvmBuffer>);
static_assert(
    !std::is_copy_assignable_v<Agni::OwnedLlvm<char*, void (*)(char*)>>);

struct Interrupted {};
std::string events;
char diagnostic[] = "test message";

// Never dereference these opaque handles. Only the matching callbacks see them.
int context;
int module;
int buffer;

LlvmApi TestTable() {
  LlvmApi api;
  api.LLVMContextCreate = [] {
    events += 'C';
    return reinterpret_cast<LLVMContextRef>(&context);
  };
  api.LLVMContextDispose = [](LLVMContextRef ptr) {
    events += ptr == reinterpret_cast<LLVMContextRef>(&context) ? 'c' : '?';
  };
  api.LLVMDisposeModule = [](LLVMModuleRef ptr) {
    events += ptr == reinterpret_cast<LLVMModuleRef>(&module) ? 'm' : '?';
  };
  api.LLVMCreateMemoryBufferWithMemoryRangeCopy =
      [](const char* data, std::size_t count, const char* name) {
        events += count == 3 && std::memcmp(data, "a\0b", 3) == 0 &&
                          std::strcmp(name, "sample") == 0
                      ? 'B'
                      : '?';
        return reinterpret_cast<LLVMMemoryBufferRef>(&buffer);
      };
  api.LLVMDisposeMemoryBuffer = [](LLVMMemoryBufferRef ptr) {
    events += ptr == reinterpret_cast<LLVMMemoryBufferRef>(&buffer) ? 'b' : '?';
  };
  api.LLVMDisposeMessage = [](char* ptr) {
    events += ptr == diagnostic ? 'd' : '?';
  };
  api.LLVMGetErrorMessage = [](LLVMErrorRef) { return diagnostic; };
  api.LLVMDisposeErrorMessage = [](char* ptr) {
    events += ptr == diagnostic ? 'e' : '?';
  };
  return api;
}
}  // namespace

int main() {
  const auto api = TestTable();
  {
    const LlvmModule empty(api);
  }
  try {
    LlvmModule built(api);
    built.module = reinterpret_cast<LLVMModuleRef>(&module);
    const LlvmBuffer input(api, std::string("a\0b", 3), "sample");
    throw Interrupted{};
  } catch (const Interrupted&) {
  }
  if (Agni::TakeLlvmMessage(api, diagnostic) != diagnostic ||
      Agni::TakeLlvmMessage(api, nullptr) != "unknown LLVM error" ||
      Agni::TakeLlvmMessage(api, nullptr, "no diagnostic") != "no diagnostic" ||
      !Agni::TakeLlvmMessage(api, nullptr, "").empty() ||
      Agni::TakePassError(api, nullptr, "fallback") != diagnostic ||
      events != "CcCBbmcde") {
    std::cerr << "Unexpected LLVM ownership events " << events << '\n';
    return 1;
  }
}
