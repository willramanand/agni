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
enum : int
{
    CxCursorStructDecl = 2,
    CxCursorUnionDecl = 3,
    CxCursorEnumDecl = 5,
    CxCursorFieldDecl = 6,
    CxCursorEnumConstantDecl = 7,
    CxCursorFunctionDecl = 8,
    CxCursorVarDecl = 9,
    CxCursorParmDecl = 10,
    CxCursorTypedefDecl = 20,
    CxCursorMacroDefinition = 501,
    CxCursorMacroExpansion = 502,
};
enum : int
{
    CxTypeInvalid = 0,
    CxTypeVoid = 2,
    CxTypeBool = 3,
    CxTypeCharU = 4,
    CxTypeUChar = 5,
    CxTypeUShort = 8,
    CxTypeUInt = 9,
    CxTypeULong = 10,
    CxTypeULongLong = 11,
    CxTypeUInt128 = 12,
    CxTypeCharS = 13,
    CxTypeSChar = 14,
    CxTypeWChar = 15,
    CxTypeShort = 16,
    CxTypeInt = 17,
    CxTypeLong = 18,
    CxTypeLongLong = 19,
    CxTypeInt128 = 20,
    CxTypeFloat = 21,
    CxTypeDouble = 22,
    CxTypePointer = 101,
    CxTypeRecord = 105,
    CxTypeEnum = 106,
    CxTypeTypedef = 107,
    CxTypeFunctionNoProto = 110,
    CxTypeFunctionProto = 111,
    CxTypeConstantArray = 112,
    CxTypeVector = 113,
    CxTypeIncompleteArray = 114,
    CxTypeElaborated = 119,
    CxTypeAttributed = 163,
    CxTypeExtVector = 176,
};
enum : int
{
    CxCallingConvC = 1,
    CxCallingConvX86StdCall = 2,
    CxCallingConvX86FastCall = 3,
    CxCallingConvWin64 = 10,
    CxCallingConvX8664SysV = 11,
    CxCallingConvX86VectorCall = 12
};
enum : unsigned
{
    CxTranslationUnitDetailedPreprocessingRecord = 0x01,
    CxTranslationUnitSkipFunctionBodies = 0x40,
    CxTranslationUnitIncludeAttributedTypes = 0x1000,
};
enum : int
{
    CxEvalInt = 1,
    CxEvalFloat = 2
};
enum : int
{
    CxDiagnosticError = 3
};

struct LibClang
{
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
auto Libclang(std::string& error) -> const LibClang*;
// The library path libclang() loads (AGNI_LIBCLANG, else the configured one;
// may be empty). R6a.9c: its identity is part of the bind-c cache key, checked
// without loading it.
auto LibclangPath() -> std::filesystem::path;
} // namespace Agni::BindC
