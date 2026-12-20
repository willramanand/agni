#include <llvm-c/Types.h>

#include <cstddef>
#include <cstdio>
#include <exception>
#include <string>
#include <string_view>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/Ownership.hpp"
#include "target.hpp"

namespace {
std::string events;

Agni::LlvmApi ObserveDisposal() {
  auto api = Agni::GetLlvmApi();
  api.LLVMDisposeBuilder = [](LLVMBuilderRef builder) {
    events.push_back('b');
    Agni::GetLlvmApi().LLVMDisposeBuilder(builder);
  };
  api.LLVMDisposeModule = [](LLVMModuleRef module) {
    events.push_back('m');
    Agni::GetLlvmApi().LLVMDisposeModule(module);
  };
  return api;
}

bool InterruptedConstruction() {
  events.clear();
  auto api = ObserveDisposal();
  // A missing runtime attribute fails after both instruction builders exist.
  api.LLVMGetEnumAttributeKindForName = [](const char*, std::size_t) {
    return 0U;
  };
  std::string err;
  {
    const Agni::LlvmModule owner(api);
    const Agni::LlvmSink failed(api, owner.context, "interrupted",
                                Agni::host_target(), true);
    err = failed.Error();
  }
  return err.find("LLVM has no attribute") != std::string_view::npos &&
         events == "bbm";
}

bool Transfer() {
  events.clear();
  const auto api = ObserveDisposal();
  {
    Agni::LlvmModule owner(api);
    {
      Agni::LlvmSink sink(api, owner.context, "transfer", Agni::host_target(),
                          true);
      owner.module = sink.TakeModule();
    }
    if (!owner.module || events != "bb") {
      return false;
    }
  }
  return events == "bbm";
}
}  // namespace

int main() {
  try {
    if (!InterruptedConstruction()) {
      std::fprintf(stderr,
                   "interrupted construction released '%s', expected 'bbm'\n",
                   events.c_str());
      return 1;
    }
    if (!Transfer()) {
      std::fprintf(stderr, "transferred module disposal order '%s'\n",
                   events.c_str());
      return 1;
    }
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
