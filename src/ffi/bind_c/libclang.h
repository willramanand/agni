// Run-time binding of the libclang C API for `agni bind-c` (R6a.9, D984). Agni
// never links libclang: bind-c loads the configured absolute libclang path (or
// the absolute path in AGNI_LIBCLANG) on first use. No other subcommand reaches
// this file, so they never load it. The declarations mirror the stable
// clang-c/Index.h ABI (struct layouts + enum values), so the build needs no
// libclang headers.
#ifndef AGNI_SRC_FFI_BIND_C_LIBCLANG_H_
#define AGNI_SRC_FFI_BIND_C_LIBCLANG_H_

#include <filesystem>
#include <string>

namespace crux::bind_c {
// clang-c/Index.h types (layout-compatible subset).
struct CXString {
  const void* data;
  unsigned private_flags;
};
struct CXCursor {
  int kind;
  int xdata;
  const void* data[3];
};
struct CXType {
  int kind;
  void* data[2];
};
struct CXSourceLocation {
  const void* ptr_data[2];
  unsigned int_data;
};
using CXIndex = void*;
using CXTranslationUnit = struct CXTranslationUnitImpl*;
using CXFile = void*;
using CXDiagnostic = void*;
using CXClientData = void*;
using CXEvalResult = void*;
struct CXUnsavedFile {
  const char* filename;
  const char* contents;
  unsigned long length;  // NOLINT(google-runtime-int): clang-c ABI
};
struct CXSourceRange {
  const void* ptr_data[2];
  unsigned begin_int_data;
  unsigned end_int_data;
};
struct CXToken {
  unsigned int_data[4];
  void* ptr_data;
};
enum CXChildVisitResult {
  kCxChildVisitBreak,
  kCxChildVisitContinue,
  kCxChildVisitRecurse
};
using CXCursorVisitor = CXChildVisitResult (*)(CXCursor, CXCursor,
                                               CXClientData);
using CXInclusionVisitor = void (*)(CXFile, CXSourceLocation*, unsigned,
                                    CXClientData);

// Cursor / type kinds and flags used by bind-c (values fixed by the libclang C
// ABI).
enum : int {
  kCxCursorStructDecl = 2,
  kCxCursorUnionDecl = 3,
  kCxCursorEnumDecl = 5,
  kCxCursorFieldDecl = 6,
  kCxCursorEnumConstantDecl = 7,
  kCxCursorFunctionDecl = 8,
  kCxCursorVarDecl = 9,
  kCxCursorParmDecl = 10,
  kCxCursorTypedefDecl = 20,
  kCxCursorMacroDefinition = 501,
  kCxCursorMacroExpansion = 502,
};
enum : int {
  kCxTypeInvalid = 0,
  kCxTypeVoid = 2,
  kCxTypeBool = 3,
  kCxTypeCharU = 4,
  kCxTypeUChar = 5,
  kCxTypeUShort = 8,
  kCxTypeUInt = 9,
  kCxTypeULong = 10,
  kCxTypeULongLong = 11,
  kCxTypeUInt128 = 12,
  kCxTypeCharS = 13,
  kCxTypeSChar = 14,
  kCxTypeWChar = 15,
  kCxTypeShort = 16,
  kCxTypeInt = 17,
  kCxTypeLong = 18,
  kCxTypeLongLong = 19,
  kCxTypeInt128 = 20,
  kCxTypeFloat = 21,
  kCxTypeDouble = 22,
  kCxTypePointer = 101,
  kCxTypeRecord = 105,
  kCxTypeEnum = 106,
  kCxTypeTypedef = 107,
  kCxTypeFunctionNoProto = 110,
  kCxTypeFunctionProto = 111,
  kCxTypeConstantArray = 112,
  kCxTypeVector = 113,
  kCxTypeIncompleteArray = 114,
  kCxTypeElaborated = 119,
  kCxTypeAttributed = 163,
  kCxTypeExtVector = 176,
};
enum : int {
  kCxCallingConvC = 1,
  kCxCallingConvX86StdCall = 2,
  kCxCallingConvX86FastCall = 3,
  kCxCallingConvWin64 = 10,
  kCxCallingConvX8664SysV = 11,
  kCxCallingConvX86VectorCall = 12
};
enum : unsigned {
  kCxTranslationUnitDetailedPreprocessingRecord = 0x01,
  kCxTranslationUnitSkipFunctionBodies = 0x40,
  kCxTranslationUnitIncludeAttributedTypes = 0x1000,
};
enum : int { kCxEvalInt = 1, kCxEvalFloat = 2 };
enum : int { kCxDiagnosticError = 3 };

struct LibClang {
// The arguments are a type, a member name and a parameter list: none can be
// parenthesized. NOLINTNEXTLINE(bugprone-macro-parentheses)
#define AGNI_CLANG_FN(result, name, params) result(*name) params = nullptr;
#include "ffi/bind_c/libclang.inc"
#undef AGNI_CLANG_FN
};

// The table for AGNI_LIBCLANG (absolute path) or the configured libclang path,
// loaded once. Returns null and sets `error` ("cannot load libclang <p>: <os
// error>", "libclang <p> lacks <sym>", "libclang is not configured ...") on
// failure.
const LibClang* Libclang(std::string& error);
// The library path libclang() loads (AGNI_LIBCLANG, else the configured one;
// may be empty). R6a.9c: its identity is part of the bind-c cache key, checked
// without loading it.
std::filesystem::path LibclangPath();
}  // namespace crux::bind_c

#endif  // AGNI_SRC_FFI_BIND_C_LIBCLANG_H_
