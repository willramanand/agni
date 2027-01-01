// Run-time binding of the libclang C API for `agni bind-c` (R6a.9, D984). Agni
// never links libclang: bind-c loads the configured absolute libclang path (or
// the absolute path in AGNI_LIBCLANG) on first use. No other subcommand reaches
// this file, so they never load it. The declarations mirror the stable
// clang-c/Index.h ABI (struct layouts + enum values), so the build needs no
// libclang headers.
#pragma once

#include <filesystem>
#include <string>

namespace Agni::BindC
{
// clang-c/Index.h types (layout-compatible subset).
struct CXString
{
    const void* m_Data;
    unsigned m_PrivateFlags;
};
struct CXCursor
{
    int m_Kind;
    int m_Xdata;
    const void* m_Data[3];
};
struct CXType
{
    int m_Kind;
    void* m_Data[2];
};
struct CXSourceLocation
{
    const void* m_PtrData[2];
    unsigned m_IntData;
};
using CXIndex = void*;
using CXTranslationUnit = struct CXTranslationUnitImpl*;
using CXFile = void*;
using CXDiagnostic = void*;
using CXClientData = void*;
using CXEvalResult = void*;
struct CXUnsavedFile
{
    const char* m_Filename;
    const char* m_Contents;
    unsigned long m_Length; // NOLINT(google-runtime-int): clang-c ABI
};
struct CXSourceRange
{
    const void* m_PtrData[2];
    unsigned m_BeginIntData;
    unsigned m_EndIntData;
};
struct CXToken
{
    unsigned m_IntData[4];
    void* m_PtrData;
};
// C ABI enum returned by libclang CXCursorVisitor callbacks.
// NOLINTNEXTLINE(cppcoreguidelines-use-enum-class)
enum CXChildVisitResult
{
    CxChildVisitBreak,
    CxChildVisitContinue,
    CxChildVisitRecurse
};
using CXCursorVisitor = CXChildVisitResult (*)(CXCursor, CXCursor, CXClientData);
using CXInclusionVisitor = void (*)(CXFile, CXSourceLocation*, unsigned, CXClientData);

// Cursor / type kinds and flags used by bind-c (values fixed by the libclang C
// ABI).
inline constexpr int k_CxCursorStructDecl = 2;
inline constexpr int k_CxCursorUnionDecl = 3;
inline constexpr int k_CxCursorEnumDecl = 5;
inline constexpr int k_CxCursorFieldDecl = 6;
inline constexpr int k_CxCursorEnumConstantDecl = 7;
inline constexpr int k_CxCursorFunctionDecl = 8;
inline constexpr int k_CxCursorVarDecl = 9;
inline constexpr int k_CxCursorParmDecl = 10;
inline constexpr int k_CxCursorTypedefDecl = 20;
inline constexpr int k_CxCursorMacroDefinition = 501;
inline constexpr int k_CxCursorMacroExpansion = 502;

inline constexpr int k_CxTypeInvalid = 0;
inline constexpr int k_CxTypeVoid = 2;
inline constexpr int k_CxTypeBool = 3;
inline constexpr int k_CxTypeCharU = 4;
inline constexpr int k_CxTypeUChar = 5;
inline constexpr int k_CxTypeUShort = 8;
inline constexpr int k_CxTypeUInt = 9;
inline constexpr int k_CxTypeULong = 10;
inline constexpr int k_CxTypeULongLong = 11;
inline constexpr int k_CxTypeUInt128 = 12;
inline constexpr int k_CxTypeCharS = 13;
inline constexpr int k_CxTypeSChar = 14;
inline constexpr int k_CxTypeWChar = 15;
inline constexpr int k_CxTypeShort = 16;
inline constexpr int k_CxTypeInt = 17;
inline constexpr int k_CxTypeLong = 18;
inline constexpr int k_CxTypeLongLong = 19;
inline constexpr int k_CxTypeInt128 = 20;
inline constexpr int k_CxTypeFloat = 21;
inline constexpr int k_CxTypeDouble = 22;
inline constexpr int k_CxTypePointer = 101;
inline constexpr int k_CxTypeRecord = 105;
inline constexpr int k_CxTypeEnum = 106;
inline constexpr int k_CxTypeTypedef = 107;
inline constexpr int k_CxTypeFunctionNoProto = 110;
inline constexpr int k_CxTypeFunctionProto = 111;
inline constexpr int k_CxTypeConstantArray = 112;
inline constexpr int k_CxTypeVector = 113;
inline constexpr int k_CxTypeIncompleteArray = 114;
inline constexpr int k_CxTypeElaborated = 119;
inline constexpr int k_CxTypeAttributed = 163;
inline constexpr int k_CxTypeExtVector = 176;

inline constexpr int k_CxCallingConvC = 1;
inline constexpr int k_CxCallingConvX86StdCall = 2;
inline constexpr int k_CxCallingConvX86FastCall = 3;
inline constexpr int k_CxCallingConvWin64 = 10;
inline constexpr int k_CxCallingConvX8664SysV = 11;
inline constexpr int k_CxCallingConvX86VectorCall = 12;

inline constexpr unsigned k_CxTranslationUnitDetailedPreprocessingRecord = 0x01U;
inline constexpr unsigned k_CxTranslationUnitSkipFunctionBodies = 0x40U;
inline constexpr unsigned k_CxTranslationUnitIncludeAttributedTypes = 0x1000U;

inline constexpr int k_CxEvalInt = 1;
inline constexpr int k_CxEvalFloat = 2;

inline constexpr int k_CxDiagnosticError = 3;

struct LibClang
{
// The arguments are a type, a member name, a symbol name and a parameter list:
// none can be parenthesized. NOLINTNEXTLINE(bugprone-macro-parentheses)
#define AGNI_CLANG_FN(result, member, symbol, params) result(*member) params = nullptr;
#include "ffi/bind_c/libclang.inc"
#undef AGNI_CLANG_FN
};

// The table for AGNI_LIBCLANG (absolute path) or the configured libclang path,
// loaded and pinned once. Returns null and sets `error` on failure (missing
// config, non-absolute path, bad identity, OS load error, missing symbol, or
// process-bound mismatch requiring process isolation / worker restart).
auto Libclang(std::string& error) -> const LibClang*;
// Loads and pins the explicit resolved absolute `library` path once. Refuses a
// different library once libclang is process-bound without unloading or reusing
// the wrong library.
auto LibclangFor(const std::filesystem::path& library, std::string& error) -> const LibClang*;
// True once libclang has been pinned in this process. Pure query: never loads it.
[[nodiscard]]
auto IsLibclangProcessBound() -> bool;
// Canonical path of the process-bound libclang library, or empty if none is
// bound yet. Pure query: never loads it.
[[nodiscard]]
auto LoadedLibclangPath() -> std::filesystem::path;
// Checks whether `requestedPath` is compatible with the process-bound libclang
// library. Returns "" when unbound or matching; otherwise returns an explicit
// error requiring process isolation / worker restart. Pure query: never loads it.
[[nodiscard]]
auto CheckLibclangBindingCompatible(const std::filesystem::path& requestedPath) -> std::string;
// The library path libclang() loads (AGNI_LIBCLANG, else the configured one;
// may be empty). R6a.9c: its identity is part of the bind-c cache key, checked
// without loading it.
auto LibclangPath() -> std::filesystem::path;
} // namespace Agni::BindC
