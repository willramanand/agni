#include "backend/llvm/ModuleSections.hpp"

#include <llvm-c/Comdat.h>
#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <cstddef>
#include <string>
#include <vector>

#include "backend/llvm/LlvmApi.hpp"
#include "target/ObjectFormat.hpp"

namespace Agni {

namespace llvm_internal {
// Vendored C 6c slice 2 (D-C40): the C API target machine has no
// FunctionSections setter, so a CGU's functions shared one `.text` and the
// linker kept every function of a CGU any of them reached (unused std / Agni
// functions survived in O0 builds). Each defined function gets a section of its
// own, as clang -ffunction-sections emits it: COFF = a `nodeduplicate` COMDAT
// keyed by the function (IMAGE_COMDAT_SELECT_NODUPLICATES, what /Gy emits), so
// /OPT:REF can drop it; ELF = `.text.<name>` + the same COMDAT (below), so
// --gc-sections can. Functions with a comdat (drop helpers, sanitizer ctors) or
// a section keep theirs; private functions have no COFF symbol to key a COMDAT
// and stay in `.text` (internal ones are COMDAT leaders like clang's statics).
// Mach-O: nothing to do; `.subsections_via_symbols` (LLVM's default there)
// already lets ld64 -dead_strip drop each function, and a `.text.<name>`
// section is a fatal "segment,section" specifier error.
void FunctionSections(const LlvmApi& api, LLVMModuleRef module,
                      ObjectFormat format) {
  if (format == ObjectFormat::MachO) {
    return;
  }
  const bool coff = format == ObjectFormat::Coff;
  for (LLVMValueRef fn = api.LLVMGetFirstFunction(module); fn;
       fn = api.LLVMGetNextFunction(fn)) {
    if (api.LLVMIsDeclaration(fn) || api.LLVMGetComdat(fn)) {
      continue;
    }
    const char* section = api.LLVMGetSection(fn);
    if (section && *section) {
      continue;
    }
    size_t length = 0;
    const char* name = api.LLVMGetValueName2(fn, &length);
    if (!name || length == 0) {
      continue;
    }
    const std::string spelled(name, length);
    if (!coff) {
      api.LLVMSetSection(fn, (".text." + spelled).c_str());
    }
    if (api.LLVMGetLinkage(fn) == LLVMPrivateLinkage) {
      continue;
    }
    // P2 a7: on ELF too, the nodeduplicate COMDAT (a zero-flag section group)
    // is what moves a function's switch jump table out of the CGU's shared
    // `.rodata` into a `.rodata.<name>` of the function's group (LLVM keys a
    // unique jump-table section on FunctionSections or a comdat, never on an
    // explicit section). Without it the one `.rodata` pointed into every switch
    // function of the CGU, so a live jump table kept them all: with a3's
    // per-module O2 CGUs the unused std.fs write / remove / atomic code
    // survived --gc-sections.
    LLVMComdatRef comdat = api.LLVMGetOrInsertComdat(module, spelled.c_str());
    api.LLVMSetComdatSelectionKind(comdat,
                                   LLVMNoDeduplicateComdatSelectionKind);
    api.LLVMSetComdat(fn, comdat);
  }
}
// H1.5 slice 5d (D517): the C API target machine leaves UseInitArray off (clang
// turns it on), so on ELF `llvm.global_ctors` would lower to `.ctors.N`, which
// glibc never runs: the sanitizer module ctors (sancov counter / PC table
// registration, asan globals) were dead. Each entry becomes a pointer in
// `.init_array[.prio]` (what UseInitArray emits) and the list is dropped. The
// slot joins the comdat of the entry's key (operand 2), as UseInitArray does:
// the sancov / asan ctors sit in a same-named `comdat any` in every object, so
// the linker keeps one group, and a slot outside it would point into a
// discarded section from the second object on.
void CtorsToInitArray(const LlvmApi& api, LLVMModuleRef module) {
  LLVMValueRef ctors = api.LLVMGetNamedGlobal(module, "llvm.global_ctors");
  if (!ctors) {
    return;
  }
  LLVMValueRef list = api.LLVMGetInitializer(ctors);
  const int count = list ? api.LLVMGetNumOperands(list) : 0;
  auto* context = api.LLVMGetModuleContext(module);
  auto* pointer = api.LLVMPointerTypeInContext(context, 0);
  std::vector<LLVMValueRef> slots;
  for (int i = 0; i < count; ++i) {
    LLVMValueRef entry = api.LLVMGetOperand(list, static_cast<unsigned>(i));
    const auto priority =
        api.LLVMConstIntGetZExtValue(api.LLVMGetOperand(entry, 0));
    const std::string section = priority == 65535
                                    ? ".init_array"
                                    : ".init_array." + std::to_string(priority);
    auto* slot = api.LLVMAddGlobal(
        module, pointer, ("crux.init_array." + std::to_string(i)).c_str());
    api.LLVMSetInitializer(slot, api.LLVMGetOperand(entry, 1));
    api.LLVMSetLinkage(slot, LLVMInternalLinkage);
    api.LLVMSetSection(slot, section.c_str());
    api.LLVMSetAlignment(slot, 8);
    // Only a function / global carries a comdat (null, alias or constant-expr
    // keys assert).
    LLVMValueRef key = api.LLVMGetOperand(entry, 2);
    if (api.LLVMIsAGlobalObject(key)) {
      if (LLVMComdatRef comdat = api.LLVMGetComdat(key)) {
        api.LLVMSetComdat(slot, comdat);
      }
    }
    slots.push_back(slot);
  }
  api.LLVMDeleteGlobal(ctors);
  // Unreferenced internal slots: pin them in `llvm.compiler.used` (merged with
  // the passes' own entries) so no later pass or the backend may drop them.
  std::vector<LLVMValueRef> used;
  if (LLVMValueRef old = api.LLVMGetNamedGlobal(module, "llvm.compiler.used")) {
    if (LLVMValueRef init = api.LLVMGetInitializer(old)) {
      const int n = api.LLVMGetNumOperands(init);
      for (int i = 0; i < n; ++i) {
        used.push_back(api.LLVMGetOperand(init, static_cast<unsigned>(i)));
      }
    }
    api.LLVMDeleteGlobal(old);
  }
  used.insert(used.end(), slots.begin(), slots.end());
  if (used.empty()) {
    return;
  }
  auto* array_type = api.LLVMArrayType2(pointer, used.size());
  auto* list_global =
      api.LLVMAddGlobal(module, array_type, "llvm.compiler.used");
  api.LLVMSetInitializer(
      list_global, api.LLVMConstArray2(pointer, used.data(), used.size()));
  api.LLVMSetLinkage(list_global, LLVMAppendingLinkage);
  api.LLVMSetSection(list_global, "llvm.metadata");
}
}  // namespace llvm_internal

}  // namespace Agni
