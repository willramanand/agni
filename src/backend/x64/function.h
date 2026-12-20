#ifndef AGNI_SRC_BACKEND_X64_FUNCTION_H_
#define AGNI_SRC_BACKEND_X64_FUNCTION_H_

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>
#include "backend/x64/function_ir.h"
#include "backend/x64/object.h"
#include "lowering/builder.hpp"

namespace crux::x64 {

struct FunctionEnvironment {
    lowering::IrTypes& types;
    const std::vector<ModVal>& module_values;
    const std::unordered_set<std::string>& local_symbols;
    bool is_windows;
    bool debug_lines;
};

struct EncodedFunction {
    std::vector<uint8_t> code;
    std::vector<ObjReloc> relocs;
    std::vector<DbgLineEntry> lines;
};

// Assign stack slots in the function record and return owned machine code.
// All references in the environment are borrowed for this call only.
EncodedFunction EncodeFunction(FastFunc& fn, FunctionEnvironment environment);

}  // namespace crux::x64

#endif  // AGNI_SRC_BACKEND_X64_FUNCTION_H_
