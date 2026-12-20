#include <llvm-c/Types.h>

#include <cstddef>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>

#include "backend/llvm/llvm_api.h"
#include "backend/llvm/llvm_sink.h"
#include "backend/llvm/ownership.h"
#include "target.hpp"

namespace {
std::string events;

crux::LlvmApi ObserveDisposal() {
  auto api = crux::GetLlvmApi();
  api.LLVMDisposeBuilder = [](LLVMBuilderRef builder) {
    events.push_back('b');
    crux::GetLlvmApi().LLVMDisposeBuilder(builder);
  };
  api.LLVMDisposeModule = [](LLVMModuleRef module) {
    events.push_back('m');
    crux::GetLlvmApi().LLVMDisposeModule(module);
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
  const crux::LlvmModule owner(api);
  try {
    const crux::LlvmSink failed(api, owner.context, "interrupted",
                                crux::host_target(), true);
  } catch (const std::logic_error& e) {
    return std::string_view(e.what()).find("LLVM has no attribute") !=
               std::string_view::npos &&
           events == "bbm";
  }
  return false;
}

bool Transfer() {
  events.clear();
  const auto api = ObserveDisposal();
  {
    crux::LlvmModule owner(api);
    {
      crux::LlvmSink sink(api, owner.context, "transfer", crux::host_target(),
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
