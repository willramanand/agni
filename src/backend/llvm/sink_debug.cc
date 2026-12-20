#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/Types.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend/llvm/llvm_sink.h"
#include "lowering/api/options.h"
#include "lowering/builder.hpp"
#include "lowering/sink.hpp"
#include "support/tool_name.h"

namespace crux {

using lowering::Ref;

void LlvmSink::EnableDebug(LoweringOptions::Debug level) {
  if (level == LoweringOptions::Debug::None) {
    return;
  }
  // Lines and full share line tables until H1.2 adds types + variables (full =
  // Full kind).
  di_kind_ = level == LoweringOptions::Debug::Full
                 ? LLVMDWARFEmissionFull
                 : LLVMDWARFEmissionLineTablesOnly;
  resources_.di = api_.LLVMCreateDIBuilder(resources_.module);
  auto* i32 = api_.LLVMIntTypeInContext(context_, 32);
  const auto flag = [&](const char* key, unsigned long long value) {
    api_.LLVMAddModuleFlag(
        resources_.module, LLVMModuleFlagBehaviorWarning, key, std::strlen(key),
        api_.LLVMValueAsMetadata(api_.LLVMConstInt(i32, value, 0)));
  };
  // D287: clang's flags, all Warning (the C enum has no Max; Agni never
  // IR-links).
  if (codeview_) {
    flag("CodeView", 1);
    flag("CodeViewGHash", 1);
  } else {
    flag("Dwarf Version", 5);
  }
  flag("Debug Info Version", api_.LLVMDebugMetadataVersion());
}
void LlvmSink::debug_file(const std::string& directory,
                          const std::string& file) {
  if (!resources_.di) {
    return;
  }
  auto& found = di_files_[{directory, file}];
  if (!found) {
    found =
        api_.LLVMDIBuilderCreateFile(resources_.di, file.data(), file.size(),
                                     directory.data(), directory.size());
  }
  di_file_ = found;
  if (!di_unit_) {
    // One compile unit per module (CGU), named after its first file.
    static constexpr std::string_view kProducer = tool_name;
    di_unit_ = api_.LLVMDIBuilderCreateCompileUnit(
        resources_.di, LLVMDWARFSourceLanguageC11, di_file_, kProducer.data(),
        kProducer.size(), 0, "", 0, 0, "", 0, di_kind_, 0, 0, 0, "", 0, "", 0);
    di_subroutine_ = api_.LLVMDIBuilderCreateSubroutineType(
        resources_.di, di_file_, nullptr, 0, LLVMDIFlagZero);
  }
}
void LlvmSink::debug_function(const std::string& name,
                              const std::string& link_name, size_t line,
                              const lowering::DebugSignature& signature) {
  if (!resources_.di || !di_file_ || !current_) {
    return;
  }
  // H1.2c (D293): return type (null = void) then the parameters; empty (lines)
  // = `void ()`.
  auto* subroutine = di_subroutine_;
  if (!signature.empty()) {
    std::vector<LLVMMetadataRef> described;
    described.reserve(signature.size());
    for (const auto& type : signature) {
      described.push_back(type ? BuildDebugType(*type) : nullptr);
    }
    subroutine = api_.LLVMDIBuilderCreateSubroutineType(
        resources_.di, di_file_, described.data(),
        static_cast<unsigned>(described.size()), LLVMDIFlagZero);
  }
  const auto at = static_cast<unsigned>(line);
  auto* subprogram = api_.LLVMDIBuilderCreateFunction(
      resources_.di, di_file_, name.data(), name.size(), link_name.data(),
      link_name.size(), di_file_, at, subroutine, 0, 1, at,
      LLVMDIFlagPrototyped, 0);
  api_.LLVMSetSubprogram(current_, subprogram);
  di_scopes_.assign(1, subprogram);
  frame_location_ = api_.LLVMDIBuilderCreateDebugLocation(context_, at, 0,
                                                          subprogram, nullptr);
  api_.LLVMSetCurrentDebugLocation2(resources_.frame_builder, frame_location_);
  location(line, 1);
}
void LlvmSink::ArtificialSubprogram(LLVMValueRef function,
                                    const std::string& link_name) {
  if (!resources_.di || !di_file_) {
    return;
  }
  auto* subprogram = api_.LLVMDIBuilderCreateFunction(
      resources_.di, di_file_, link_name.data(), link_name.size(),
      link_name.data(), link_name.size(), di_file_, 0, di_subroutine_, 0, 1, 0,
      static_cast<LLVMDIFlags>(LLVMDIFlagArtificial | LLVMDIFlagPrototyped), 0);
  api_.LLVMSetSubprogram(function, subprogram);
  di_scopes_.assign(1, subprogram);
  di_line_ = di_column_ = 0;
  frame_location_ = api_.LLVMDIBuilderCreateDebugLocation(context_, 0, 0,
                                                          subprogram, nullptr);
  api_.LLVMSetCurrentDebugLocation2(resources_.frame_builder, frame_location_);
  api_.LLVMSetCurrentDebugLocation2(resources_.builder, frame_location_);
}
void LlvmSink::debug_artificial(const std::string& link_name) {
  if (current_) {
    ArtificialSubprogram(current_, link_name);
  }
}
LLVMMetadataRef LlvmSink::BuildDebugType(const lowering::DebugType& type) {
  using lowering::DebugType;
  if (auto found = di_types_.find(type.key); found != di_types_.end()) {
    return found->second;
  }
  LLVMMetadataRef made = nullptr;
  // DWARF base type encodings (DW_ATE_*); u8 stays unsigned so it prints as a
  // number.
  const auto basic = [&](unsigned encoding) {
    return api_.LLVMDIBuilderCreateBasicType(resources_.di, type.name.data(),
                                             type.name.size(), type.size_bits,
                                             encoding, LLVMDIFlagZero);
  };
  switch (type.kind) {
    case DebugType::Signed:
      made = basic(0x05);
      break;
    case DebugType::Unsigned:
      made = basic(0x07);
      break;
    case DebugType::Boolean:
      made = basic(0x02);
      break;
    case DebugType::Float:
      made = basic(0x04);
      break;
    case DebugType::Character:
      made = basic(0x10);  // DW_ATE_UTF: a Unicode scalar value
      break;
    case DebugType::Reference:
      if (codeview_) {
        // The C API's reference type carries no size, and CodeView reads size
        // != 64 as a 32-bit near pointer (VS / cdb / WinDbg would read 4
        // bytes): a sized pointer named
        // `&T` / `&mut T`, as rustc does.
        made = api_.LLVMDIBuilderCreatePointerType(
            resources_.di, BuildDebugType(*type.target), type.size_bits,
            type.align_bits, 0, type.name.data(), type.name.size());
      } else {
        // DW_TAG_reference_type for `&T` and `&mut T` (both non-null,
        // auto-dereferenced).
        made = api_.LLVMDIBuilderCreateReferenceType(
            resources_.di, 0x10, BuildDebugType(*type.target));
      }
      break;
    case DebugType::Typedef:
      made = api_.LLVMDIBuilderCreateTypedef(
          resources_.di, BuildDebugType(*type.target), type.name.data(),
          type.name.size(), di_file_, 0, di_file_, 0);
      break;
    case DebugType::Pointer:
      made = api_.LLVMDIBuilderCreatePointerType(
          resources_.di, BuildDebugType(*type.target), type.size_bits,
          type.align_bits, 0, type.name.data(), type.name.size());
      break;
    case DebugType::Enumeration: {
      std::vector<LLVMMetadataRef> enumerators;
      enumerators.reserve(type.enumerators.size());
      const LLVMBool is_unsigned = type.enum_signed ? 0 : 1;
      for (const auto& [name, number] : type.enumerators) {
        enumerators.push_back(api_.LLVMDIBuilderCreateEnumerator(
            resources_.di, name.data(), name.size(), number, is_unsigned));
      }
      const std::string underlying = std::string(type.enum_signed ? "i" : "u") +
                                     std::to_string(type.size_bits);
      made = api_.LLVMDIBuilderCreateEnumerationType(
          resources_.di, di_file_, type.name.data(), type.name.size(), di_file_,
          0, type.size_bits, type.align_bits, enumerators.data(),
          static_cast<unsigned>(enumerators.size()),
          api_.LLVMDIBuilderCreateBasicType(
              resources_.di, underlying.data(), underlying.size(),
              type.size_bits, type.enum_signed ? 0x05 : 0x07, LLVMDIFlagZero));
      break;
    }
    case DebugType::Array: {
      auto* subrange = api_.LLVMDIBuilderGetOrCreateSubrange(
          resources_.di, 0, static_cast<int64_t>(type.count));
      made = api_.LLVMDIBuilderCreateArrayType(
          resources_.di, type.size_bits, type.align_bits,
          BuildDebugType(*type.target), &subrange, 1);
      break;
    }
    case DebugType::Forward: {
      if (di_open_.count(type.key) == 0) {
        // Not inside its definition (a cached `own T` reused later): describe
        // it in full.
        return BuildDebugType(*type.definition);
      }
      if (auto found = di_forwards_.find(type.key);
          found != di_forwards_.end()) {
        return found->second;
      }
      // DW_TAG_structure_type forward declaration, replaced once the composite
      // is built.
      auto* forward = api_.LLVMDIBuilderCreateReplaceableCompositeType(
          resources_.di, 0x13, type.name.data(), type.name.size(), di_file_,
          di_file_, 0, 0, type.size_bits, type.align_bits, LLVMDIFlagZero,
          type.key.data(), type.key.size());
      di_forwards_.emplace(type.key, forward);
      return forward;
    }
    case DebugType::Struct:
    case DebugType::Opaque: {
      di_open_.insert(type.key);
      std::vector<LLVMMetadataRef> members;
      members.reserve(type.members.size());
      for (const auto& member : type.members) {
        if (member.bit_size != 0) {
          // H3.3a: DW_TAG_member with DW_AT_bit_size / CodeView LF_BITFIELD.
          members.push_back(api_.LLVMDIBuilderCreateBitFieldMemberType(
              resources_.di, di_file_, member.name.data(), member.name.size(),
              di_file_, 0, member.bit_size, member.offset_bits,
              member.storage_offset_bits, LLVMDIFlagZero,
              BuildDebugType(*member.type)));
          continue;
        }
        members.push_back(api_.LLVMDIBuilderCreateMemberType(
            resources_.di, di_file_, member.name.data(), member.name.size(),
            di_file_, 0, member.type->size_bits, member.type->align_bits,
            member.offset_bits, LLVMDIFlagZero, BuildDebugType(*member.type)));
      }
      made = api_.LLVMDIBuilderCreateStructType(
          resources_.di, di_file_, type.name.data(), type.name.size(), di_file_,
          0, type.size_bits, type.align_bits, LLVMDIFlagZero, nullptr,
          members.data(), static_cast<unsigned>(members.size()), 0, nullptr,
          type.key.data(), type.key.size());
      di_open_.erase(type.key);
      if (auto forward = di_forwards_.find(type.key);
          forward != di_forwards_.end()) {
        api_.LLVMMetadataReplaceAllUsesWith(forward->second, made);
        di_forwards_.erase(forward);
      }
      break;
    }
  }
  di_types_.emplace(type.key, made);
  return made;
}
void LlvmSink::debug_variable(const std::string& name, size_t line,
                              size_t column, const lowering::DebugType& type,
                              lowering::Ref storage, unsigned argument) {
  if (!resources_.di || di_scopes_.empty() ||
      di_kind_ != LLVMDWARFEmissionFull) {
    return;
  }
  auto* block = api_.LLVMGetInsertBlock(resources_.builder);
  if (!block) {
    return;
  }
  const auto at = static_cast<unsigned>(line);
  auto* scope = argument ? di_scopes_.front() : di_scopes_.back();
  auto* described = BuildDebugType(type);
  // CodeView: an aggregate parameter not 1, 2, 4 or 8 bytes is by reference in
  // the MSVC ABI, so cdb reads a param S_LOCAL of that type as the hidden
  // pointer and dereferences our copy's bytes. Agni spills the value into a
  // frame slot: describe it as a local there.
  const bool aggregate = type.kind == lowering::DebugType::Struct ||
                         type.kind == lowering::DebugType::Array ||
                         type.kind == lowering::DebugType::Typedef ||
                         type.kind == lowering::DebugType::Forward;
  const auto bits = type.size_bits;
  if (codeview_ && aggregate && bits != 8 && bits != 16 && bits != 32 &&
      bits != 64) {
    argument = 0;
  }
  auto* variable =
      argument ? api_.LLVMDIBuilderCreateParameterVariable(
                     resources_.di, scope, name.data(), name.size(), argument,
                     di_file_, at, described, 1, LLVMDIFlagZero)
               : api_.LLVMDIBuilderCreateAutoVariable(
                     resources_.di, scope, name.data(), name.size(), di_file_,
                     at, described, 1, LLVMDIFlagZero, 0);
  auto* location = api_.LLVMDIBuilderCreateDebugLocation(
      context_, at, static_cast<unsigned>(column), scope, nullptr);
  api_.LLVMDIBuilderInsertDeclareRecordAtEnd(
      resources_.di, ValueOf(storage), variable,
      api_.LLVMDIBuilderCreateExpression(resources_.di, nullptr, 0), location,
      block);
}
void LlvmSink::ApplyLocation() {
  if (di_scopes_.empty() || di_line_ == 0) {
    return;
  }
  api_.LLVMSetCurrentDebugLocation2(
      resources_.builder,
      api_.LLVMDIBuilderCreateDebugLocation(context_, di_line_, di_column_,
                                            di_scopes_.back(), nullptr));
}
void LlvmSink::location(size_t line, size_t column) {
  di_line_ = static_cast<unsigned>(line);
  // CodeView: no columns on instruction locations (clang-cl's -gno-column-info
  // default). A column change starts a new line record, and cdb reads two
  // records of one line as an ambiguous `bp file:line` (e.g. a check's branch
  // and the `ret` both on line 4).
  di_column_ = codeview_ ? 0 : static_cast<unsigned>(column);
  ApplyLocation();
}
void LlvmSink::scope_open(size_t line, size_t column) {
  if (di_scopes_.empty()) {
    return;
  }
  di_scopes_.push_back(api_.LLVMDIBuilderCreateLexicalBlock(
      resources_.di, di_scopes_.back(), di_file_, static_cast<unsigned>(line),
      static_cast<unsigned>(column)));
  ApplyLocation();
}
void LlvmSink::scope_close() {
  if (di_scopes_.size() > 1) {
    di_scopes_.pop_back();
    ApplyLocation();
  }
}

}  // namespace crux
