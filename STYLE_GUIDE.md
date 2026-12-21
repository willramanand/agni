# Agni C++ Engineering Standard v1.1

**Version 1.1 · Frozen 19 December 2026 · Host compiler, engine, tools and first-party tests**\
**Baseline** C++23 · No C++ exceptions · No RTTI · Checked results · Zero warnings

**Frozen revision 1.1** clarifies semantic names and spacing, checks parameter-name consistency and enforces one declaration per statement where supported. Apply the three files together. Keep adoption separate from behavior changes.

A reviewer should be able to identify the owner of each resource, the cost of an operation, the state left on failure and the code that must rebuild when an interface changes.

| If you are changing… | Start here |
|---|---|
| Names, files or formatting | [1. Source conventions](#1-source-conventions) · [Filename and C checks](#92-check-filenames-and-c-compatibility) |
| Functions, attributes and qualifiers | [1.3 Function declarations and west const](#13-function-declarations-and-west-const) |
| Modern C++ or closed enums | [2.4 Feature policy](#24-modern-c23-defaults) · [2.5 Exhaustive dispatch](#25-exhaust-closed-sets) |
| Compiler outcomes | [3.5 Recovery and scheduling](#35-compiler-outcomes-and-diagnostic-recovery) |
| IDs, allocation or limits | [5.4 Allocation](#54-allocate-by-compiler-lifetime) · [5.5 Budgets](#55-resource-and-complexity-budgets) · [6.5 IDs](#65-strong-identifiers-and-revision-safety) |
| Reproducibility and compatibility | [7.4 Determinism](#74-determinism-is-a-compiler-contract) · [8.3 ABI](#83-api-abi-and-stored-format-compatibility) |
| Build flags or dependencies | [2. Toolchain contract](#2-toolchain-contract) |
| A fallible call, factory or validation path | [3. Results and errors](#3-results-and-errors) · [4. Assertions](#4-assertions) |
| Ownership, buffers or frame loops | [5. Memory and data layout](#5-memory-and-data-layout) |
| Types, views or conversions | [6. Interfaces and safety](#6-interfaces-and-safety) |
| Startup, workers or publication | [7. Lifetime and concurrency](#7-lifetime-and-concurrency) |
| Headers or build speed | [8. Dependency and build costs](#8-dependency-and-build-costs) |
| CI, migration or code review | [9. Enforcement](#9-enforcement) · [10. Agni migration](#10-agni-migration) |

**Must** and **never** define merge requirements. **Prefer** allows a documented alternative. The rules cover first-party C++ compiled into the core. Keep generated files reproducible, vendor code upstream-compatible and external ABI spellings intact. Isolate foreign code behind a narrow adapter. Keep the target language, C runtime and shader source policies separate.

A **hot path** is code executed per frame, simulation tick, draw, entity, token, syntax node or other high-frequency unit, plus work identified by profiling. A helper inherits its caller's hot-path restrictions. Evaluate the whole call chain, including destructors. Record the time, memory and work budgets beside the owner.

The examples use C++23. The complete packet reader builds independently. Other examples are focused excerpts with surrounding engine types or APIs assumed. **Don't** examples deliberately break the rule being explained.

## How to apply version 1.1

**Freeze the contract.** This document governs new and migrated first-party host C++ code. The compiler's own source language is independent of the Agni language it accepts. A completed migration preserves accepted programs, rejected programs, diagnostics, target behavior and external contracts unless a separately approved change says otherwise. The adoption plan in section 10 describes existing code in transition.

**Choose the simplest design that meets the contract.** A useful abstraction removes more complexity than it introduces. Before adding a layer, identify its users, the invariant it protects and the code or dependency it eliminates.

- Keep one implementation of each language rule. Batch compilation, editor queries and incremental compilation consume the same semantic facts. Share type inference, overload resolution and layout calculations across consumers. A backend must not infer missing semantic facts independently.
- Prefer a function, value or narrow record to a new framework. Add an interface for interchangeable behavior or a genuine boundary. Avoid speculative extension points, inheritance solely for reuse, global service locators and parallel wrappers for standard types.
- Introduce an optimization with a workload, a correctness oracle and before-and-after measurements. Preserve a simpler implementation when the observed difference is within noise. Budget build and runtime costs separately.
- Keep formatting, renaming, semantic refactoring and architecture changes in independently reviewable patches. A style migration must never change language semantics, wire values or the supported target set.

**For implementers.** Start with one behavior-preserving slice. Identify inputs, outputs, failure states, owners and affected tests. Leave the previous behavior observable until the replacement passes the same tests. Record unresolved deviations explicitly. Do not silently relax a check to make a patch pass.

## 1. Source conventions

### 1.1 One spelling per role

| Declaration | Required form | Examples |
|---|---|---|
| Namespace, class, struct, union, alias | PascalCase | `Engine::Graphics`, `RenderDevice`, `VertexBuffer`, `SourceId` |
| Enum, scoped enumerator | PascalCase | `ShaderStage::Vertex`, `ResultCode::Success` |
| Concept and type template parameter | PascalCase | `ContiguousBuffer`, `Element` |
| Pure interface | I + PascalCase | `IRenderDevice`, `IDiagnosticSink` |
| Free function, method, factory, accessor | PascalCase | `CreateBuffer()`, `UpdateTransform()`, `GetDeltaTimeSeconds()` |
| Instance field, including a public record field | m_ + PascalCase | `m_DeltaTimeSeconds`, `m_VertexCount`, `m_DeviceHandle` |
| Mutable static data member | s_ + PascalCase | `s_InstanceCount`, `s_DefaultAllocator` |
| Approved mutable namespace variable | g_ + PascalCase | `g_EngineContext`, `g_FrameIndex` |
| Top-level const or constexpr object | k_ + PascalCase | `k_MaxFrameCount`, `k_DefaultBufferSize`, `k_Pi` |
| Mutable local, function or lambda parameter | camelCase | `deltaTimeSeconds`, `bufferSizeBytes`, `outResult` |
| C++ filenames | PascalCase plus lowercase extension | `FrameClock.hpp`, `FrameClock.cpp`, `FrameClockTests.cpp` |
| Macro | ALL_CAPS_WITH_UNDERSCORES | `ENGINE_ASSERT`, `AGNI_ENABLE_TRACING` |

**Resolve overlaps in this order.**

1. Preserve externally required names such as `main`, standard customization points, inherited overrides, exported ABI names and generated bindings. Use a conventionally named wrapper when useful.
2. Function parameters always use camelCase, including `const Device& device`. Enumerators use PascalCase.
3. Every top-level `const` or `constexpr` object takes `k_`, including computed locals, const fields, static constants and namespace constants. A `constexpr` function still uses PascalCase. A `constinit` variable may be mutable.
4. Otherwise use the storage role. A pointer to const data, `const Device* device`, can be reassigned. A const pointer, `Device* const k_Device`, cannot. A reference to const retains its role, as in `const Device& device` or `const Device& m_Device`. Mutable function-local statics are prohibited. Never stack prefixes.

`I` marks a pure behavioral contract with no instance state, pure virtual operations and a suitable virtual destructor. Keep shared implementation bases unprefixed. Prefer descriptive implementations such as `VulkanRenderDevice`. Treat acronyms as words in owned names, for example `GpuBuffer`, `ShaderId` and `ParseJson`.

**Do** make the role visible at the point of use.

```cpp
namespace Engine::Graphics
{
class FrameClock
{
public:
    void Update(float deltaTimeSeconds) noexcept
    {
        m_DeltaTimeSeconds = deltaTimeSeconds;
    }

    [[nodiscard]]
    auto GetDeltaTimeSeconds() const noexcept -> float
    {
        return m_DeltaTimeSeconds;
    }

private:
    float m_DeltaTimeSeconds = 0.0F;
};
} // namespace Engine::Graphics
```

**Don't** change spelling when access switches between public and private, encode pointee types into names or rename a serialized key during a C++ cleanup.

#### Name the role, unit and domain

**Choose a name that still makes sense if the representation changes.** Keep the prefixes in the table above. Do not add Hungarian type codes for pointers, references, integers, floats, booleans, strings, containers or combinations of them. This applies equally to fields, parameters and locals. A change from a pointer to a handle should require a rename only if the meaning changes.

| Intent | Avoid | Prefer |
|---|---|---|
| Current token or parent | `m_pToken`, `pNode` | `m_CurrentToken`, `parentNode` |
| Counts, sizes and positions | `m_nSize`, `nCount`, `offset` | `m_SizeBytes`, `elementCount`, `offsetBytes` |
| Duration or deadline | `m_fDeltaTime`, `fTimeout` | `m_DeltaTimeSeconds`, `timeoutMs` |
| Condition or decision | `m_bReady`, `bNoErrors`, `flag` | `m_IsReady`, `hasErrors`, `shouldRebuild` |
| Source coordinates | `m_Pos`, `column` at an encoding boundary | `m_Utf8ByteOffset`, `utf16CodeUnitOffset`, `displayColumn` |
| Identity across compiler phases | `m_nId`, `id1`, `id2` | `m_RootNodeId`, `resolvedTypeId`, `declaredSymbolId` |
| Two lifetimes in one scope | `m_strSource`, `svSource` | `m_OwnedSource`, `sourceView` |
| Computed immutable value | `k_nSize` | `k_PayloadSizeBytes` |

- Write predicates that read naturally in a condition. Use `Is`, `Has`, `Can`, `Should`, `Requires` or `Was` as appropriate, as in `IsInitialized()`, `m_HasErrors`, `canResolve`, `shouldRebuild`, `requiresValidation` and `wasCancelled`. Prefer `!isReady` to `!isNotReady`.
- Distinguish counts from indices, offsets from lengths and zero-based indices from user-facing line numbers. Document the origin, encoding and range convention at conversion boundaries. Use distinct domain types for interchangeable-looking IDs (§6.5). A suffix alone cannot prevent a type mix-up.
- State units when a scalar could be misread. A type such as `std::chrono::milliseconds` can already make a duration clear. Use `source` when the role is unambiguous. Use `ownedSource` and `sourceView` when the lifetime distinction matters, and document what invalidates the view.
- Keep parameter names identical in declarations and definitions. Use the same domain vocabulary at call sites. Preserve externally mandated names at the boundary. Avoid mechanical prefix stripping, especially for valid words such as `parser`, `node` and `file`.

### 1.2 Layout that survives review

- Start with the Microsoft preset. Use Allman braces for namespaces, types, functions, constructors, lambdas and control blocks. Put each opening brace on a new line, including empty bodies. Brace every conditional and loop. Keep braced value initialization compact.
- Indent four spaces, never tabs. Use LF and a 120-column limit. Keep namespace contents at the surrounding indentation level. Align access labels with the class declaration. Keep one declaration per statement.
- Attach `*` and `&` to the type. Use `Token* currentToken` and `const Source& source`. Avoid alignment that forces unrelated lines to change.
- Prefer guard clauses. Explain why a constraint exists or what invalidates a borrow.

#### Horizontal whitespace

**Keep parentheses tight.** Place one space between a control keyword and its opening parenthesis. Attach the opening parenthesis to a function name. Never pad the inside, including nested calls and empty lists.

| Construct | Do | Don't |
|---|---|---|
| Declaration | `void Update(float deltaTimeSeconds);` | `void Update( float deltaTimeSeconds );` |
| Call and empty list | `Update(deltaTimeSeconds);`, `Reset();` | `Update ( deltaTimeSeconds );`, `Reset( );` |
| Control flow | `if (isReady)`, `while (isRunning)`, `switch (token.m_Kind)` | `if( isReady )`, `while(isRunning)`, `switch ( token.m_Kind )` |
| Loop | `for (int index = 0; index < count; ++index)` | `for( int index=0;index<count;++index )` |
| Range loop | `for (const auto& token : tokens)` | `for ( const auto& token:tokens )` |
| Arguments and indexing | `Visit(tokens[index], context)` | `Visit( tokens[ index ],context )` |
| Templates and casts | `template <typename Type>`, `std::vector<Token>`, `static_cast<int>(value)` | `template<typename Type>`, `std::vector< Token >`, `static_cast<int>( value )` |
| Operators | `isReady = !hasErrors && node->IsValid();` | `isReady=! hasErrors&&node -> IsValid();` |

Separate binary, comparison, logical and assignment operators with spaces. Put one space after a comma. Keep unary operators, member access and scope resolution tight, as in `*token`, `++index`, `token.m_Kind`, `node->GetId()` and `TokenKind::Identifier`. Use parentheses for precedence when helpful.

#### Vertical whitespace and evaluation order

Group statements that perform one step. Separate distinct stages such as validation, acquisition and mutation with one blank line when it helps scanning. Keep a result next to its check. Avoid blank lines at block edges, repeated empty lines and automatic separators between every statement.

**Do** give an intermediate result a meaningful name when it removes nesting. Here the offset is checked before computing a borrowed suffix, and the size check protects both reads.

```cpp
[[nodiscard]]
auto StartsLineComment(std::string_view source, std::size_t utf8ByteOffset) noexcept -> bool
{
    if (utf8ByteOffset >= source.size())
    {
        return false;
    }

    const auto k_Suffix = source.substr(utf8ByteOffset);
    return k_Suffix.size() >= 2 && k_Suffix[0] == '/' && k_Suffix[1] == '/';
}
```

**Don't** evaluate `source.substr(utf8ByteOffset)` before validating the offset, or lift `k_Suffix[1]` above its length check. Preserve short-circuiting, side effects and the order of validation when simplifying conditions. A line break or extra spaces cannot make an unchecked read safe.

### 1.3 Function declarations and west const

**Use explicit trailing returns for ordinary C++ functions that return a value. Keep plain `void` at the front.** This keeps the name easy to find even when the result contains several types. Apply the same rule to declarations and definitions, including operators, overrides and function templates.

| Contract | Signature below any attributes |
|---|---|
| Non-void result | `auto GetCount() const noexcept -> std::size_t;` |
| Borrowed result | `auto GetDevice() const noexcept -> const Device&;` |
| Infallible command | `void Shutdown() noexcept;` |
| Fallible command | `auto Init() noexcept -> DeviceResult<void>;` |
| Assignment | `auto operator=(Device&& other) noexcept -> Device&;` |
| Constructor, destructor, conversion operator | `explicit Device(DeviceId id) noexcept;`, `~Device() noexcept;`, `explicit operator bool() const noexcept;` |
| C declarations and definitions compiled as C | `uint32_t GetRuntimeVersion(void);` |

A result such as `DeviceResult<void>` carries an error alternative. It is a value type and must use a trailing return and `[[nodiscard]]`. Only a function returning plain `void` uses the leading form. A pointer such as `void*` also uses a trailing return.

**Order the declaration from top to bottom.**

1. Put `template <...>` on its own line with a space after `template`. Use concepts for meaningful requirements.
2. Put the leading attribute group on its own line. This includes `[[nodiscard]]` on every fallible operation, factory and other consequential result. When the definition is the only declaration, annotate it there. For a separately declared function, keep the attribute on the declaration visible to callers.
3. For a value-returning function, write applicable specifiers, then `auto`, the name and the parameter list. Follow with member cv-qualifiers, ref-qualifiers, `noexcept`, the arrow and the result type. Place `override`, `final`, `= 0`, `= default` or `= delete` after the result where applicable. Let the formatter wrap long lines.
4. Use explicit results for public APIs. A simple local lambda may infer its return. A private generic helper may use deduction when spelling the exact type would duplicate a dependent expression. Document any reference or lifetime consequences. Never omit the result merely to shorten a signature.

```cpp
template <typename Element>
[[nodiscard]]
constexpr auto GetByteSize(std::span<const Element> elements) noexcept -> std::size_t
{
    return elements.size_bytes();
}
```

**West const.** Place `const` before the base type, including `const auto`, `const Device&`, `std::span<const Vertex>` and `-> const Device&`. Apply the same convention to `volatile` when required. The qualifier on a pointer itself follows the star. A member function's `const` follows the parameter list. Neither changes under west const.

```cpp
// Read-only pointee, reassignable local pointer
const Device* device = FindDevice();

// Fixed pointer, mutable pointee
Device* const k_Target = GetTarget();

// Fixed pointer, read-only pointee
const Device* const k_Source = GetSource();
```

Prefer `inline constexpr` for named constants defined in a header at namespace scope, `static constexpr` for class constants and `inline static` for mutable inline class storage. Keep declaration order intentional. The formatter leaves qualifiers in place.

### 1.4 Filenames and language boundaries

Use **PascalCase filenames with lowercase extensions** for first-party C and C++ code. The extension identifies the language the file must support. This rule applies to tests, private headers and platform-specific implementations as well as public APIs.

| Role | Required name | Example |
|---|---|---|
| C++ implementation | `Name.cpp` | `RenderDevice.cpp` |
| C++ header, including header-only types and templates | `Name.hpp` | `RenderDevice.hpp` |
| C++ test | `NameTests.cpp` | `RenderDeviceTests.cpp` |
| C-compatible header, including a C ABI implemented in C++ | `Name.h` | `Runtime.h` |
| Implementation compiled as C | `Name.c` | `Runtime.c` |

- Match the primary type or responsibility. Pair `RenderDevice.hpp` with `RenderDevice.cpp`. Use `RenderDeviceWindows.cpp` for a platform variant. A header-only component needs no empty implementation file.
- Spell every include exactly as tracked, including case. Use `#include "Graphics/RenderDevice.hpp"` on every platform. Reject `render_device.hpp`, `renderDevice.cpp`, `RenderDevice.HPP`, `.cc`, `.cxx`, `.hh` and `.hxx`. Do not introduce aliases for the same file.
- **Reserve `.h` exclusively for C-compatible headers.** A header that requires namespaces, classes, references, templates, overloads or C++ library types belongs in `.hpp`. Keep C++ convenience wrappers in a separate file such as `RuntimeApi.hpp`. An `extern "C"` block controls linkage and cannot make C++ types usable from C.
- A C ABI may pair `Runtime.h` with `Runtime.cpp`. Include the C header first in the implementation and translate internal types and errors at that boundary. Keep the ABI contract in one header. Never expose `std::expected`, C++ ownership types or unguarded C++ syntax through it.
- Use **`#pragma once`** as the first non-comment directive in every ordinary first-party `.hpp` and C-compatible `.h`. Keep the C language hint above it in `.h` files. Remove the whole-file include macro and its closing directive. Never combine both mechanisms.
- Retain conditional compilation for C linkage, feature probes, SDK selection and platform behavior. In particular, `#ifdef __cplusplus` makes `extern "C"` valid in a shared C and C++ header. It is independent of repeat-inclusion protection.
- Use canonical include paths. Do not depend on aliased paths or duplicate generated copies being recognized as the same file. Agni accepts this widely supported extension for simplicity. It carries no guaranteed speed advantage. An exported header targeting a compiler without support requires a documented portability exception.
- Leave intentionally multi-included `.inc` and `.def` fragments unprotected so each expansion runs. Preserve upstream files and adjust generators at their source.
- Keep upstream headers, standard headers and externally mandated paths intact. `<Windows.h>` and `<d3d12.h>` retain their SDK spellings. Intentional textual fragments such as `.inc` and `.def` stay in the dependency inventory. They are not alternative general-purpose header extensions.

**Example — `Runtime.h`**\
Start a first-party `.h` with the language hint below so clang-format selects its C rules. Keep declarations valid in both languages. Use C headers, explicit parameter lists and guarded C linkage for callable functions.

```c
// clang-format Language: C
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    // NOLINTNEXTLINE(modernize-use-trailing-return-type) -- C ABI requires C syntax.
    uint32_t GetRuntimeVersion(void);

#ifdef __cplusplus
}
#endif
```

When a C++ translation unit includes this header, clang-tidy also visits its C declarations. Keep the targeted exemption immediately above the C declaration. It applies only to the trailing-return rule and only to that line. Leave all other checks active. For the implementation in `Runtime.cpp`, include the header first to inherit C linkage and use ordinary C++ syntax.

```cpp
#include "Runtime.h"

auto GetRuntimeVersion(void) -> uint32_t
{
    return 42U;
}
```

Test each `.h` from a clean C translation unit and again from C++23. Use the owning target's C dialect, defines and include roots. For exported functions, also link and run a C caller against the implementation. Section 9 gives the checks.

## 2. Toolchain contract

### 2.1 One toolchain definition

**This standard targets Clang, LLVM, LLD, clang-format and clang-tidy 23.1.1 together.** Use the existing `AGNI_LLVM_VERSION` as the single LLVM release key. The project toolchain manifest consumed by CMake, host wrappers and CI must resolve all components from that key. Record the exact CMake, build generator, per-host standard library, SDK, sysroot, linker and package identities in the same versioned manifest. Give any platform-specific linker an explicit entry. Avoid independent version literals in build scripts. The values in this document and configuration comments describe the adoption target.

| Decision | Required implementation |
|---|---|
| Resolve | Use explicit paths in the qualified installation. Local overrides must pass the same identity checks. Reject silent PATH fallbacks, missing tools, wrong versions and headers from a different standard library. |
| Verify | Print resolved paths, versions, target triples and effective flags. Check a C++23 compile, link and run on each supported host. For cross builds, use a target runner or a separately recorded target qualification. |
| Enforce | Include code-affecting compiler, library, linker, SDK, flags and generated inputs in build identity. Keep style-tool versions in the quality report. A formatter-only upgrade need not invalidate compiler artifacts unless emitted inputs change. |
| Upgrade | Compare resolved lint checks, format the fixture corpus twice, compile clean and warm, check ABI and behavior, then review build and throughput data. A different patch release is a candidate until qualified. Never silently substitute it in CI. |

The existing host build uses Clang for its wide-integer implementation. Keep that requirement until a tested portability change removes it. GCC and MSVC flags below describe equivalent policies for separately qualified targets and test consumers. C++23 and the library feature probe are mandatory for the migrated **host core**. Freestanding target runtime objects, C ABI headers and separately compiled dependencies retain their own tested profiles.

### 2.2 Compile and link as one tested profile

| Toolchain | Required first-party options |
|---|---|
| GCC or Clang with GNU-style driver | `-std=c++23 -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow -Wswitch-enum -Werror` |
| MSVC with final C++23 mode | `/std:c++23 /permissive- /Zc:__cplusplus /EHs-c- /GR- /W4 /w14061 /w14062 /WX` |

Pin compiler, standard library, SDK, linker and LLVM tools in CI. An older MSVC installation that only supports `/std:c++23preview` needs an explicitly qualified toolset or an upgrade. Use a compile-and-link probe on every supported host. Require `__cpp_lib_expected >= 202211L` after including `<version>` and instantiate `std::expected<void, E>` plus the monadic operations. A dialect flag alone does not prove library support.

**Don't** set global CMake flags, silently fall back to C++20, inherit `/EHsc` from a template, or quiet the build with `/W0` or `-w`.

**Do** attach requirements to each first-party target. This excerpt assumes a target named `EngineCore` and a toolchain configured without conflicting exception flags.

```cmake
target_compile_features(EngineCore PUBLIC cxx_std_23)
set_target_properties(EngineCore PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)

if(MSVC)
    target_compile_options(EngineCore PRIVATE /permissive- /Zc:__cplusplus /EHs-c- /GR- /W4 /w14061 /w14062 /WX)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
    target_compile_options(EngineCore PRIVATE
        -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow -Wswitch-enum -Werror
    )
else()
    message(FATAL_ERROR "Qualify this C++23 toolchain before enabling it")
endif()
```

Use a CMake version that selects the required C++23 dialect for the pinned toolset. Inspect the **effective** compile commands, including precompiled headers, tests, generated consumers, unity variants and custom commands. Verify that `__cpp_exceptions`, `__cpp_rtti`, `_CPPUNWIND` and `_CPPRTTI` are absent for the applicable core compiler. Check the actual switches too. On MSVC the exception options control unwinding and do not reliably prohibit every exception expression. Reject forbidden constructs in source review and AST checks. Never assume a disabled unwind model converts library failures to results.

### 2.3 Prohibited features and replacement choices

| Need | Don't | Do |
|---|---|---|
| Recoverable failure | `throw DecodeFailure{};`, `try`, `catch` | `return std::unexpected(DecodeError::Truncated);` |
| Closed alternatives | `dynamic_cast<Mesh*>(object)` | `std::get_if<Mesh>(&object)` on a `std::variant` |
| Runtime category | `typeid(value)` or guessed downcast | Use a validated enum tag and matching payload, or an exhaustive visitor. |
| Known algorithm family | A runtime lookup to recover a concrete type | Use a constrained template when specialization earns its compile cost. |
| Open behavior | RTTI tests scattered across callers | Call a narrow virtual interface directly. Virtual dispatch does not require RTTI. |

```cpp
// Don't
const auto k_Kind = typeid(resource);

// Do
if (const auto* const k_Mesh = std::get_if<Mesh>(&resource))
{
    Draw(*k_Mesh);
}
```

Avoid unchecked `std::get`. Keep active alternatives valid and transitions nonthrowing. Validate external tags before conversion. Never reinterpret an object based solely on an untrusted integer.

**Foreign boundary.** Prefer a native status-returning API. If a dependency requires throwing C++, isolate it in an independently built adapter with its required unwind model, translate failures inside it and export a no-throw status interface. Use a separate binary boundary where required by the platform. No exceptions cross into the core, callbacks, threads or C ABI. Never share RTTI-dependent class hierarchies across incompatible build modes. Keep standard-library ABI switches consistent across each binary boundary. Do not globally redefine implementation-private STL macros as a shortcut.

### 2.4 Modern C++23 defaults

| Prefer | Apply when |
|---|---|
| `std::expected`, `std::span`, `std::string_view` | Checked operational results and bounded temporary borrows. Never retain a view beyond its storage lifetime. |
| `std::source_location` | Capture the host implementation site of an invariant failure. User diagnostics point to an Agni source range. |
| `std::to_underlying`, `std::in_range`, `std::bit_cast` | Extract an enum representation, check representability of a supported integer conversion or convert compatible object representations. Validate membership and target byte order separately. |
| `std::from_chars` and `std::to_chars` | Locale-independent numeric conversion into provided storage. Check the error code, consumed length and output bound. Apply Agni's literal grammar and target numeric semantics explicitly. |
| `std::array` and `std::variant` | Fixed bounded storage and closed alternatives. Exhaust all variants. |
| Concepts and constrained templates | Express real type requirements. Prefer them to SFINAE and deep substitution chains. |
| Ranges | Use when the pipeline is clearer, the borrow is safe and compile and runtime costs are acceptable. |

Use `consteval` only for a genuine compile-time obligation. Require an architecture decision for coroutines, especially frame allocation, lifetime, cancellation and scheduler integration. Defer C++ modules until dependency scanning, incremental builds, bootstrap and all supported tools have been measured and qualified. Require a specific benefit for metaprogramming and profiling evidence for forced inlining. A language feature's availability is insufficient justification.

### 2.5 Exhaust closed sets

A new token, expression, built-in type, opcode or diagnostic category must expose every pass that needs a decision. Use scoped enums. Spell every case in a complete dispatch. Group labels when behavior is shared. Do not add a catch-all `default` to silence diagnostics. Require `-Wswitch-enum` as an error on the host. The same rule applies to exhaustive visitors. A generic fallback can hide a newly added variant.

```cpp
#include <cstdint>
#include <cstdlib>

namespace Agni::Syntax
{
enum class ExpressionKind : std::uint8_t
{
    Literal,
    Identifier,
    Binary,
    Unary
};

[[nodiscard]]
constexpr auto GetOperandCount(ExpressionKind kind) noexcept -> unsigned
{
    switch (kind)
    {
    case ExpressionKind::Literal:
    case ExpressionKind::Identifier:
        return 0;
    case ExpressionKind::Binary:
        return 2;
    case ExpressionKind::Unary:
        return 1;
    }

    std::abort();
}
} // namespace Agni::Syntax
```

The terminal call illustrates an impossible **internal** state. Production code should invoke a non-returning, nonallocating internal compiler error handler with the offending kind and location. Validate raw file tags, protocol values and plugin data before forming the enum and return a typed failure for unknown input. Never route malformed source or cache bytes to an unreachable assumption. `std::unreachable()` requires an independent proof valid in optimized builds. It cannot implement a runtime check.

For a deliberately partial predicate, prefer explicit comparisons or membership in a named set. For an extensible external protocol, define the unknown-value behavior at its boundary. Any necessary diagnostic exemption must be local and tested. A switch over an integral wire tag may need a rejecting `default`. Keep it separate from the closed internal dispatch.

## 3. Results and errors

### 3.1 Choose the narrowest honest contract

**Mark each recoverable operation in the C++ core with `[[nodiscard]]` and give it an explicit trailing result of `std::expected<T, E>` or a transparent domain alias.** Use `std::expected<void, E>` when success carries no data. Avoid a parallel result framework, conversion macros, throw-on-access wrappers and generic success flags.

| Meaning | Representation |
|---|---|
| Guaranteed computation | `T` or `void` with a truthful `noexcept` contract |
| Predicate | `bool` for a fact such as `IsEmpty()` |
| Absence is an ordinary answer | `std::optional<T>` or a documented nullable borrow |
| Both absence and failure are meaningful | `std::expected<std::optional<T>, E>` |
| Failure with no context needed | A scoped status enum as `E`, containing failure cases only |
| Failure requiring context | Small owning error record with code, stable source ID, byte offset or native code |
| Foreign status, error code or nullable failure pointer | Translate immediately in the adapter. Keep native details that affect recovery. |
| Internal corruption with no safe continuation | Stop safely through the fatal path. Do not return a fabricated success. |

**Prefer a transparent domain alias when several functions share one error type.** Define it once beside that error type. Use the standard spelling directly for a one-off result. Give a domain one name such as `DeviceResult<T>`, `CompileResult<T>` or `ReadResult<T>`. Keep the standard observers, constructors and monadic operations available. Avoid error-erasing aliases and wrapper classes.

```cpp
namespace Engine::Graphics
{
enum class DeviceError
{
    Unavailable,
    OutOfMemory
};

template <typename Value>
using DeviceResult = std::expected<Value, DeviceError>;

class IRenderDevice
{
public:
    virtual ~IRenderDevice() noexcept = default;

    [[nodiscard]]
    virtual auto Init() noexcept -> DeviceResult<void> = 0;

    virtual void Shutdown() noexcept = 0;

    [[nodiscard]]
    virtual auto IsReady() const noexcept -> bool = 0;
};
} // namespace Engine::Graphics
```

**Don't** collapse malformed input, cancellation and file absence into one sentinel. Never rely on `.value()`, even when a check appears nearby. Never use `.value_or(0)` or a default value to hide a failure.

```cpp
// Don't
const auto k_Buffer = CreateBuffer(description).value();
```

**Do** branch before accessing either alternative. Return the original result directly when types already match. Extract move-only values from a mutable result after checking it.

```cpp
// Do, inside a factory returning std::expected<Buffer, DeviceError>
auto result = CreateBuffer(description);
if (!result)
{
    return std::unexpected(std::move(result).error());
}

LabelBuffer(*result, label);
return result;
```

The result remains mutable because labeling changes the resource. `LabelBuffer` here is infallible. A returned named local is eligible for elision or implicit move. Avoid `return std::move(result);`. If extracting a move-only payload for further work, use `auto buffer = std::move(*result);` after the success check. Do not keep references into moved or destroyed results.

- Construct failures with `std::unexpected(error)` or `std::expected<T, E>{std::unexpect, ...}` to build an error in place. Use `return {};` for successful `expected<void, E>`. Return an explicit payload for non-void success. A default-constructed result may represent success.
- Keep errors cheap to move and safe to retain. Never return a view of a local diagnostic buffer. Add context once at each meaningful boundary. Render localized text and log once at the owner that acts on the failure.
- A parser may collect recoverable source diagnostics and return a partial model when that is its declared success contract. Distinguish that from an aborted pass. Record cancellation, resource exhaustion and stale inputs distinctly. Retry only errors known to be transient, within a bounded budget.
- For APIs that modify state, validate first, prepare in local storage and commit once. Specify partial progress if rollback is impossible. A failed factory must leak nothing. A failed publish must preserve the previous known-good output.
- Never discard an error with a void cast, unused binding, empty branch or blanket fallback. A deliberate recovery must preserve observability and specify the policy.

**Translate foreign errors at the boundary.** The native API below returns a status and borrows the bytes only during the call. The first version depends on unwinding. The replacement forces every caller to handle failure and preserves the original status without allocating a string.

```cpp
// Don't
if (NativeWrite(bytes) != NativeStatus::Success)
{
    throw WriteFailure{};
}

// Do
[[nodiscard]]
auto Write(std::span<const std::byte> bytes) noexcept -> std::expected<void, WriteError>
{
    const auto k_Status = NativeWrite(bytes);
    if (k_Status != NativeStatus::Success)
    {
        return std::unexpected(WriteError{WriteCode::NativeFailure, k_Status});
    }
    return {};
}
```

### 3.2 Complete C++23 example

Save the following example as `Packet.hpp` to try it independently. The first octet is a payload length. A payload of length zero is valid for the reader. A command requires a kind byte. This separation keeps bounds checks and application policy in their proper layers.

```cpp
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <version>

#if !defined(__cpp_lib_expected) || __cpp_lib_expected < 202211L
#error "C++23 std::expected with monadic operations is required."
#endif

namespace Engine::Packets
{
enum class ErrorCode
{
    MissingLength,
    Truncated,
    EmptyPayload
};

struct ReadError
{
    ErrorCode m_Code;
    std::size_t m_OffsetBytes;
};

template <typename Value>
using ReadResult = std::expected<Value, ReadError>;

using Bytes = std::span<const std::byte>;

// Reads a one-byte length followed by that many bytes. Trailing data is allowed.
// The returned view borrows the caller's storage. No input is consumed on error.
[[nodiscard]]
inline auto ReadPayload(Bytes input) noexcept -> ReadResult<Bytes>
{
    if (input.empty())
    {
        return std::unexpected(ReadError{ErrorCode::MissingLength, 0});
    }

    const auto k_PayloadSizeBytes = std::to_integer<std::size_t>(input.front());
    const auto k_Body = input.subspan(1);
    if (k_PayloadSizeBytes > k_Body.size())
    {
        return std::unexpected(ReadError{ErrorCode::Truncated, input.size()});
    }

    return k_Body.first(k_PayloadSizeBytes);
}

[[nodiscard]]
inline auto ReadKind(Bytes input) noexcept -> ReadResult<std::byte>
{
    const auto k_Payload = ReadPayload(input);
    if (!k_Payload)
    {
        return std::unexpected(k_Payload.error());
    }

    if (k_Payload->empty())
    {
        return std::unexpected(ReadError{ErrorCode::EmptyPayload, 1});
    }

    return k_Payload->front();
}

[[nodiscard]]
inline auto ValidatePacket(Bytes input) noexcept -> ReadResult<void>
{
    const auto k_Kind = ReadKind(input);
    if (!k_Kind)
    {
        return std::unexpected(k_Kind.error());
    }

    return {};
}
} // namespace Engine::Packets
```

The decoder tests the available count before creating a view. It never adds unchecked offsets, allocates memory or mistakes a zero-valued byte for failure. The error offset points to the first missing byte. A successful view expires when its owner dies or invalidates the storage.

### 3.3 Compose only where the flow stays obvious

| Operation | Use | Constraint |
|---|---|---|
| `and_then` | Chain a fallible step | The callable returns an expected with the same error type. |
| `transform` | Map a success | The callable produces a plain value or void. |
| `transform_error` | Convert the error at a boundary | Keep the success type and meaningful failure context. |
| `or_else` | Perform deliberate recovery | Return an expected with the same success type. Propagate unhandled errors. |

**Don't** use `transform` with a function returning another expected. It creates a nested result. Avoid long chains hiding locks, state changes or retries.

**Do** use a short pipeline for pure steps. This companion translation unit uses the header above.

```cpp
#include "Packet.hpp"

namespace Engine::Packets
{
[[nodiscard]]
auto FirstByte(Bytes payload) noexcept -> ReadResult<std::byte>
{
    if (payload.empty())
    {
        return std::unexpected(ReadError{ErrorCode::EmptyPayload, 1});
    }
    return payload.front();
}

[[nodiscard]]
auto ReadOpcode(Bytes input) noexcept -> ReadResult<unsigned>
{
    return ReadPayload(input).and_then(FirstByte).transform(std::to_integer<unsigned>);
}
} // namespace Engine::Packets
```

Prefer the explicit guard in `ReadKind` when error cases require separate action. For a move-only payload, choose the right value category deliberately. A `const` lvalue cannot transfer ownership. A fallback expression passed to `value_or` is evaluated even on success.

### 3.4 Allocation failure is a separate design decision

`std::expected` transports a failure that the callee can report. It cannot intercept allocation failures, failed library preconditions or termination. For a recoverable memory budget use a bounded, nonthrowing pool or caller-provided storage with a checked acquisition API. Return a specific capacity error **before** changing observable state.

**Don't** wrap `std::make_unique`, `std::vector::reserve` or an allocating string operation in a function returning expected and claim that this makes exhaustion recoverable. Standard allocation APIs can report failure by throwing. A custom standard allocator cannot simply return null in violation of its contract.

**Do** distinguish an application limit from physical exhaustion. Declare an explicit process-fatal policy wherever ordinary allocating STL operations are allowed and exhaustion cannot be recovered. If the subsystem must remain available, redesign it around fallible acquisition or fixed storage. Do not assume a particular no-exception STL failure mode. Test the pinned runtime. Keep the emergency path independent of heap allocation.

### 3.5 Compiler outcomes and diagnostic recovery

**A successful pass may produce diagnostics.** Success means the pass fulfilled its contract. Only the driver can decide whether a complete program may be emitted. A parser that recovered from a missing semicolon can return a usable tree, a recovery marker and a diagnostic. The editor may consume that tree. Code generation must reject a program with blocking diagnostics or unresolved required facts.

| Situation | Representation and required action |
|---|---|
| Valid answer | Return a value or a successful expected. Preserve the input revision. |
| Ordinary absence | Use `std::optional`, a documented nullable borrow or a lookup outcome. A missing cache entry is a miss. |
| Invalid source with recovery | Emit a structured diagnostic and an explicit error node or poisoned semantic fact. Synchronize at a grammar boundary and continue. Suppress dependent cascades without hiding unrelated errors. |
| Deferred resolution | Return a scheduler state such as `Deferred` with a dependency identity. Wake only when facts change. Detect cycles and bound retries. Do not cache an unresolved result as final. |
| Cancellation | Return a distinct cancellation outcome. Join owned tasks, release temporary state and suppress publication. A cancelled edit produces no bogus source diagnostic. |
| Exhausted resource budget | Return a typed limit outcome with phase, limit and measured usage. Produce one bounded report at the responsible boundary. A deterministic language limit may carry an accompanying source diagnostic. |
| Unavailable input, failed I/O or unavailable backend | Use the domain failure type. Preserve native details and the last valid output. |
| Invalid, stale or incompatible cache entry | Invalidate the affected entry and retry from authoritative input within the configured limit. Never treat corrupt cache data as invalid source. |
| Internal invariant violation | Produce an internal compiler error with phase and reproduction context. Discard compromised work. Stop the process if safe isolation cannot be established. |

**Pass contract.** In this excerpt `SyntaxTree` and `DiagnosticCollection` own their data or retain an immutable input snapshot. A returned span cannot refer to a released parser arena.

```cpp
struct ParseOutput
{
    SyntaxTree m_Tree;
    DiagnosticCollection m_Diagnostics;
};

enum class ParseFailure
{
    Cancelled,
    ResourceLimitExceeded,
    SourceUnavailable
};

template <typename Value>
using ParseResult = std::expected<Value, ParseFailure>;

[[nodiscard]]
auto Parse(const SourceText& source, ParseContext& context) noexcept -> ParseResult<ParseOutput>;
```

When a domain needs more than a code, use an owning error record as the error alternative. Preserve stable diagnostic codes, primary and related locations, severity, notes and fix ranges independently of presentation. Use revision-relative byte offsets internally and convert to the negotiated editor position encoding at the protocol boundary. Never apply a fix against a stale revision.

**Recovery must make progress.** Each failed parse step must consume input, move to a distinct recovery state with a bounded retry count, or exit. Test invalid input followed by a valid declaration. Assert that the later declaration is still discoverable, the original diagnostic appears once and a repaired input produces the same answer as a fresh compilation.

**Migration rule.** Never mechanically replace every throw with `std::unexpected`. In particular, distinguish stopping after a diagnostic from cancellation, deferral and cache retry. Inventory cleanup performed by unwinding or restoration guards before changing control flow. Preserve observer restoration, error ordering, worker joins, diagnostic ownership and retry eligibility on every path.

## 4. Assertions

| Tier | Evaluation | Owner and outcome |
|---|---|---|
| `static_assert` | Compile time | Reject an incompatible type, ABI or build assumption. |
| `Assert` via `ENGINE_ASSERT` | Debug only, expression may disappear | Detect a programmer invariant. Stop with the failed expression and location. |
| `Verify` | Exactly once in every build | A `[[nodiscard]]` Boolean check. On false capture bounded context, then the caller must branch to recovery or a fatal stop. |
| Fatal invariant | Every build | Stop before corrupting memory or publishing invalid state. Use a minimal nonallocating report. |

```cpp
// Don't. Required work disappears when assertions are removed.
ENGINE_ASSERT(queue.TryPop(item));

// Do. An empty queue is an ordinary outcome.
if (!queue.TryPop(item))
{
    return;
}
ENGINE_ASSERT(item.IsInitialized());
```

```cpp
// Don't. External input still reaches the access in release builds.
ENGINE_ASSERT(index < vertices.size());
return vertices[index];

// Do. This function returns std::expected<Vertex, MeshError>.
if (!Verify(index < vertices.size()))
{
    return std::unexpected(MeshError::InvalidIndex);
}
return vertices[index];
```

For expected invalid user input, a direct guard usually suffices. Avoid generating unbounded logs. Implement `Verify` as an inline function with `std::source_location::current()` as a default argument if location is needed. Any macro front end must evaluate its argument at most once. Never put acquisition, cleanup, mutation or error propagation inside a debug assertion. Run the same failure fixtures with `NDEBUG` defined.

## 5. Memory and data layout

### 5.1 Establish the owner before allocating

| Resource pattern | Required ownership model |
|---|---|
| Scope-local value | Stack object or fixed-capacity container with a bounded footprint |
| Independent heap lifetime outside hot paths | `std::unique_ptr<T>`, with a matching deleter for foreign resources |
| Frame, request or compiler pass | Explicit arena with an owner, reset point, byte budget and high-water mark |
| Recycled resource | Pool plus move-only lease or index and generation handle |
| Borrowed object | `T&` when required, `T*` when nullable. Never release it. |
| Shared lifetime outside hot paths | Require evidence that single ownership cannot represent the lifetime. Document cycle prevention and destruction thread. |

**Never** use naked `new`, `delete`, `new[]` or `delete[]` in application code. Ban `std::shared_ptr` and reference-count ownership operations throughout hot paths, including copies, weak locks and destruction. Pass a borrow under a guaranteed owner. Pair pool acquisition with the pool's release operation. Never default-delete arena memory.

```cpp
// Don't
auto* command = new Command{};
Submit(*command);
delete command;

// Do, for an infallible synchronous borrow
Command command{};
Submit(command);
```

```cpp
// Don't, per draw
void Draw(std::shared_ptr<Mesh> mesh);

// Do, when submission consumes the data synchronously
void Draw(const Mesh& mesh) noexcept;

// Do, when work outlives the call and a resource table pins the generation
void EnqueueDraw(MeshHandle mesh) noexcept;
```

The last signature assumes admission and lifetime have already been guaranteed. A queue that can fill must return `std::expected<void, QueueError>`. Retire GPU resources only after their completion fence. Validate both index and generation before dereferencing a recycled handle. Define generation wrap behavior.

**Do** pass an explicitly owned allocator to the work that needs it. Here `Acquire` returns a move-only lease whose destructor returns the slot to the pool.

```cpp
[[nodiscard]]
auto Encode(CommandPool& pool, const Mesh& mesh) noexcept -> std::expected<void, PoolError>
{
    auto lease = pool.Acquire();
    if (!lease)
    {
        return std::unexpected(lease.error());
    }

    EncodeSynchronously(lease->Get(), mesh);
    return {};
}
```

Arenas must validate alignment, size and multiplication overflow. Reset only after all borrows and jobs have ended. Either restrict reset-only storage to trivially destructible objects or register and run destructors. Use one scratch arena per worker where possible. Instrument actual upstream allocations. A growing fallback arena violates a fixed budget.

### 5.2 Preallocate before the critical loop

**Don't** grow on demand or call `reserve(size() + 1)` per insertion. Growth can relocate storage and invalidate live borrows.

```cpp
// Don't
for (const auto& draw : draws)
{
    commands.reserve(commands.size() + 1);
    commands.push_back(BuildCommand(draw));
}
```

**Do** reserve once at setup, then preflight each batch. Use `Reserve()` on engine containers and `reserve()` on standard containers. This example uses trivial commands, a prevalidated setup limit and the fatal physical-exhaustion policy described in section 3.4.

```cpp
// Setup, outside the frame loop
commands.reserve(maxCommands);

// Inside a function returning std::expected<void, BatchError>
if (draws.size() > commands.capacity() - commands.size())
{
    return std::unexpected(BatchError::CapacityExceeded);
}

for (const auto& draw : draws)
{
    commands.push_back(BuildCommand(draw));
}
return {};
```

The source and destination must not alias. `BuildCommand` and element construction must be nonallocating and nonthrowing. Reserve covers the outer container only. Check nested strings, callbacks, logging and temporary containers. Never index reserved but unconstructed elements. If the contract includes an independent quota below capacity, check both before appending.

### 5.3 Make the common traversal contiguous

Prefer dense arrays, a sorted vector, a vetted flat hash table or a preallocated slot table. Node-based containers, including `std::list`, `std::forward_list`, `std::map`, `std::set` and node-based hash maps, are prohibited on hot paths unless stable storage, an algorithmic requirement or measured performance justifies a documented exception. Outside hot paths choose the simplest representation meeting lifetime and complexity requirements. Account for rehash cost, iterator stability, allocation behavior and deterministic output order. Never replace a container as a cosmetic change.

```cpp
// Don't
std::map<EntityId, Particle> particles;
std::list<DrawCommand> commands;

// Do, for a position-only integration pass
struct ParticleColumns
{
    std::span<float> m_Positions;
    std::span<const float> m_Velocities;
};

void Integrate(ParticleColumns columns, float deltaTimeSeconds) noexcept
{
    ENGINE_ASSERT(columns.m_Positions.size() == columns.m_Velocities.size());

    for (std::size_t index = 0; index < columns.m_Positions.size(); ++index)
    {
        columns.m_Positions[index] += columns.m_Velocities[index] * deltaTimeSeconds;
    }
}
```

Validate equal lengths, non-overlap and live storage at the trusted construction boundary **in release builds**. The assertion above documents an internal precondition. If callers can supply unvalidated spans, add a release guard returning a typed error before the loop. Prefer a structure of arrays when a pass streams a subset of fields. Keep an array of structures when every operation consumes the whole record. Compare cache misses, vectorization and elapsed time on representative workloads.

### 5.4 Allocate by compiler lifetime

Choose the shortest owner that safely covers the last reader. Name the owner, any backing snapshot, the reset barrier, the byte budget and the exhaustion result in the subsystem contract.

| Data | Owner and storage | Last safe release point |
|---|---|---|
| Temporary evaluation or local formatting | Stack or bounded scratch arena | End of the expression or operation. Copy any escaping payload. |
| Tokens, source slices, syntax nodes | Immutable source snapshot and syntax arena | Last syntax, semantic or editor reader of that revision |
| Types, declarations and semantic facts | Compilation session or explicitly pinned module revision | Last dependent phase, query and diagnostic render |
| Speculative inference bindings and candidate search | Scoped scratch arena with a checkpoint | Roll back discarded candidates. Promote only committed facts to the owning session. |
| Interned strings and symbol IDs | Stable interner storage, separate lookup index | End of the declared interner epoch after readers and thread-local caches stop using it |
| Persistent daemon state | Explicit service owner with a memory ceiling | Eviction or shutdown after dependents drain |
| Incremental trees and summaries | Versioned immutable snapshots or independent serialized data | After replacement, release only when the final reader finishes |
| IR and backend objects | Backend context owned by a code-generation job | After emission and all linked backend work complete |
| Worker-local scratch | Per-worker arena with task checkpoints | After that task's data has been consumed or promoted. Never hand out a borrow across worker reuse. |

- No pointer, view, reference, iterator or allocator-dependent container escapes its owner. A persistent cache must not embed a raw address or a request-local ID without a stable remapping scheme. Make snapshot retention explicit and bounded.
- Validate alignment, capacity, overflow, destruction order and high-water behavior. Reset only after the owner has joined readers or proven quiescence. Exercise cancellation and failure at each checkpoint. Use a debug generation or poison released storage to catch stale access where practical.
- Record reserved, committed, peak and retained bytes, allocation counts and upstream fallback counts per phase and worker. Measure the daemon across edit, fail, repair and eviction cycles. Require retained memory to settle within budget.
- **Interner precedent.** Stable string storage and its lookup index have different jobs. Before changing a sharded map, prove that views survive insertion, rehash and concurrent reads. Test built-in IDs, duplicate spelling, empty spelling, epoch transitions and cache invalidation. Measure contention, lookup throughput and memory before adopting a replacement.

### 5.5 Resource and complexity budgets

Keep defaults in one compilation policy. The request owns counters. A child job charges the parent's aggregate budget, even when it also has a local cap. Every limit needs a unit, named owner, rationale based on representative inputs, explicit exhaustion behavior and tests. No unexplained numeric thresholds scattered through passes.

| Owner | Bound and measure | On exhaustion |
|---|---|---|
| Parser | Recursive depth, recovery steps and token work | End or recover safely before stack exhaustion. Guarantee progress. |
| Type resolver | Nested type depth, dependency edges and repeated visits | Distinguish a detected cycle from a depleted work budget. |
| Specializer | Instantiation depth, total unique instances and attempts | Stop expansion with a bounded instantiation trace. |
| Inference engine | Constraints, candidate visits, solver steps and worklist growth | Roll back speculative state. Never select a different overload as a fallback. |
| Constant evaluator | Steps, recursion, intermediate value size and bytes | Report the operation and limit. Never substitute a guessed constant. |
| Module loader | Import depth, modules, graph edges and traversal work | Terminate boundedly and report a cycle or the exhausted budget. |
| Diagnostic owner | Count, total bytes, related notes and fix payload | Reserve room for one truncation summary. Preserve blocking-error status. |
| Phase allocators and daemon | Temporary bytes, aggregate peak and retained snapshot bytes | Reject before exceeding the quota. Evict only unpinned state. |
| Worker scheduler | Pending jobs, queue bytes and retries | Apply bounded backpressure or reject admission. Never wait on a queue that only the blocked worker can drain. |
| Cache reader | Encoded and decoded bytes, counts, nested depth and total work | Check before allocating. Reject the entry and allow a bounded rebuild. |
| Optimizer | Iterations, transformations, graph growth and elapsed telemetry | Stop only at a verified valid IR boundary. Never skip mandatory semantic checks. |

Use deterministic work units for decisions that affect language results. A time limit or external cancellation may interrupt a request, but cannot silently change its semantic answer. Schedule aggregate charges so worker timing cannot select a different winner or diagnostic. Use overflow-safe arithmetic and balanced depth guards on every exit. Poll cancellation in long loops.

```cpp
#include <cstddef>
#include <expected>

namespace Agni::Analysis
{
enum class LimitError
{
    WorkExhausted
};

// Owned by one task. Parallel schedulers must partition or synchronize charges.
class WorkBudget
{
public:
    explicit WorkBudget(std::size_t units) noexcept : m_Remaining(units)
    {
    }

    [[nodiscard]]
    auto Charge(std::size_t units) noexcept -> std::expected<void, LimitError>
    {
        if (units > m_Remaining)
        {
            return std::unexpected(LimitError::WorkExhausted);
        }

        m_Remaining -= units;
        return {};
    }

private:
    std::size_t m_Remaining;
};
} // namespace Agni::Analysis
```

Test zero, just below the limit, exactly at it, one over, arithmetic extremes and repeated rejection. A failed charge leaves the available balance unchanged. Include many small jobs that collectively exceed the request budget and a successful request immediately after a failed one.

## 6. Interfaces and safety

### 6.1 Use the smallest contract that expresses the operation

```cpp
// Don't
void Upload(const std::vector<Vertex>& vertices, const std::string& label);

// Do
[[nodiscard]]
auto Upload(std::span<const Vertex> vertices, std::string_view label) noexcept -> std::expected<void, UploadError>;
```

Use `std::span<T>` when elements are modified, `std::span<const T>` for a read-only sequence and `std::string_view` for borrowed text. Prefer fixed-extent spans where the count is part of the contract. A view is passed by value. It supplies neither ownership nor a null terminator. Pass a container itself only when the API needs ownership, growth, allocator semantics or a container-specific operation. Name that requirement.

```cpp
// Don't. The returned view dangles.
auto GetLabel() noexcept -> std::string_view
{
    return std::string{"temporary"};
}

// Do. The owner must outlive the view.
[[nodiscard]]
auto GetLabel() const& noexcept -> std::string_view
{
    return m_Label;
}

auto GetLabel() const&& -> std::string_view = delete;
```

Guard against source reallocation, moves, arena resets and asynchronous work. A queued task must retain owned storage or a checked lease through completion. Converting a view back to an owning string may allocate. Prefer a length-aware API at a foreign boundary.

### 6.2 Make invalid construction difficult

**Don't** rely on implicit unit conversions, mutating accessors or uninitialized fields.

```cpp
// Don't
class ByteCount
{
public:
    ByteCount(std::size_t value) : m_Value(value)
    {
    }

    auto GetValue() -> std::size_t
    {
        return m_Value;
    }

private:
    std::size_t m_Value;
};
```

**Do** use `explicit` for single-argument converting constructors, including constructors callable with one argument through defaults. Copy and move constructors follow normal value semantics.

```cpp
class ByteCount
{
public:
    explicit constexpr ByteCount(std::size_t value) noexcept : m_Value(value)
    {
    }

    [[nodiscard]]
    constexpr auto GetValue() const noexcept -> std::size_t
    {
        return m_Value;
    }

private:
    std::size_t m_Value;
};
```

Initialize at declaration or in the member initializer list, in declaration order. Default to const locals and const observing methods. Keep an object mutable when its state changes, a payload must move out or a handle must transfer. Avoid adding const data members just to simulate an immutable API when that disables assignment. Hide mutation behind the owning abstraction.

### 6.3 Move, destroy and create deliberately

Use the Rule of Zero first. Otherwise define or delete the complete set of relevant special members. Destructors, move construction, move assignment, swap and non-failing operations must be nonthrowing. Declare `noexcept` on hand-written operations. Verify generated moves with type traits. If a member could throw on move, redesign the representation instead of forcing a false promise.

```cpp
// Don't. A default move of a raw owning handle copies its value.
DeviceLease(DeviceLease&&) = default;

// Do, in a wrapper whose only state is a unique native handle
DeviceLease(DeviceLease&& other) noexcept : m_Handle(std::exchange(other.m_Handle, k_InvalidHandle))
{
}

auto operator=(DeviceLease&& other) noexcept -> DeviceLease&
{
    if (this != &other)
    {
        Reset();
        m_Handle = std::exchange(other.m_Handle, k_InvalidHandle);
    }
    return *this;
}

DeviceLease(const DeviceLease&) = delete;
auto operator=(const DeviceLease&) -> DeviceLease& = delete;

~DeviceLease() noexcept
{
    Reset();
}
```

`Reset()` must tolerate the invalid handle and release the old resource exactly once. Put the usable-handle constructor behind a checked factory. If finalization can fail, expose an explicit checked `Close()` or `Commit()`. The destructor performs only safe fallback cleanup. `noexcept` describes escaping exceptions. A function can be `noexcept` and return a recoverable error.

```cpp
// Don't
auto CreateBuffer(std::size_t byteCount) -> Buffer;

// Do
[[nodiscard]]
auto CreateBuffer(std::size_t byteCount) noexcept -> std::expected<Buffer, DeviceError>;
```

### 6.4 Validate before arithmetic and casting

Ban C-style casts. A named cast makes intent visible but cannot establish range, alignment or lifetime. Avoid `const_cast`, reinterpretation and unchecked downcasts. Isolate unavoidable low-level representation conversions behind a reviewed interface. Prefer explicit decoding, `std::bit_cast` for appropriate compatible representations and `std::memcpy` for valid byte copies.

```cpp
// Don't
const auto k_Size = (std::uint32_t)byteCount;
if (offset + length <= bytes.size())
{
    Consume(bytes.subspan(offset, length));
}

// Do, with unsigned size_t offsets
if (!std::in_range<std::uint32_t>(byteCount))
{
    return std::unexpected(RangeError::TooLarge);
}
const auto k_Size = static_cast<std::uint32_t>(byteCount);

if (offset > bytes.size() || length > bytes.size() - offset)
{
    return std::unexpected(RangeError::InvalidSlice);
}
Consume(bytes.subspan(offset, length));
```

For nonzero stride, reject `count > budget / stride` before multiplying. Treat a zero stride according to the format contract before division. Validate sign, shift width, alignment and foreign lengths before conversion. Specify byte order, float handling and versioning for persistent data. Never dump a native object layout as a portable wire format.

### 6.5 Strong identifiers and revision safety

Use distinct types for identifiers that share a representation but belong to different domains. Two aliases of `std::uint32_t` can be exchanged accidentally. A pair of small records makes the distinction part of the function signature. Apply this rule to `TypeId`, `SymbolId`, `NodeId`, `ModuleId`, `SourceId`, `ScopeId`, `DeclarationId`, `FunctionId`, `BlockId` and `RegisterId`.

```cpp
#include <compare>
#include <cstdint>
#include <type_traits>

namespace Agni::Model
{
struct TypeId
{
    std::uint32_t m_Value;

    [[nodiscard]]
    constexpr auto operator<=>(const TypeId&) const noexcept = default;
};

struct SymbolId
{
    std::uint32_t m_Value;

    [[nodiscard]]
    constexpr auto operator<=>(const SymbolId&) const noexcept = default;
};

static_assert(sizeof(TypeId) == sizeof(std::uint32_t));
static_assert(std::is_trivially_copyable_v<TypeId>);
static_assert(!std::is_convertible_v<SymbolId, TypeId>);
static_assert(!std::is_convertible_v<std::uint32_t, SymbolId>);
} // namespace Agni::Model
```

- Create IDs through their owning table. Brace construction of raw values belongs in allocation, decoding or narrowly scoped tests. Use a private constructor and checked factory where creation itself must be restricted. No implicit cross-domain or integer conversions and no arithmetic on arbitrary IDs.
- Define absence per domain. Prefer `std::optional<Id>` when absence is meaningful. Document reserved values, capacity, overflow and exhaustion. Preserve existing built-in mappings. In the interner, zero already represents the empty spelling. Never impose a universal invalid zero.
- A strong type prevents mixing domains. It cannot prove that a value belongs to the current table. Pair reusable indexes with an owner identity and generation. Validate both before access. Retire a slot or invalidate all dependent handles before generation wrap. Reject handles from another session or revision.
- Serialize stable keys or explicit, versioned remapping tables. Preserve declared field widths and byte order. Reconstruct references through the receiving owner. Do not accidentally change a public C representation, debug format or cache layout during a strong-type migration.
- Require negative compilation fixtures for swapped IDs and runtime tests for stale generations, cross-session handles, exhaustion and old records. Measure table footprint and traversal cost when adding metadata.

## 7. Lifetime and concurrency

### 7.1 Own startup and teardown

Ban nontrivial global and function-local static construction and destruction, including hidden singletons, registration objects and heap-backed tables. Use `inline constexpr` immutable data. An exceptional mutable global requires constant initialization, trivial teardown, a named owner, a synchronization rule and a narrowly reviewed lint exemption. `constinit` alone proves neither immutability nor trivial destruction.

```cpp
// Don't
RenderDevice g_Device = OpenDefaultDevice();

// Do, with a trivial default state and explicit acquisition
[[nodiscard]]
auto RunEngine(const EngineConfig& config) noexcept -> std::expected<void, EngineError>
{
    EngineSession session{};
    const auto k_Init = session.Init(config);
    if (!k_Init)
    {
        return std::unexpected(k_Init.error());
    }

    const auto k_Run = session.Run();
    session.Shutdown();
    return k_Run;
}
```

Use a lifecycle of **empty → ready → stopping → empty**. Reject invalid transitions. Acquire dependencies in order and roll back partial initialization in reverse. Make `Shutdown()` idempotent and nonthrowing. In this example shutdown cannot fail and the run error is an owning value. If draining or flushing can fail, return an expected from that phase, retain the primary error and report any secondary failure. A scoped owner provides a final safety net on every early return. Never call user code from static initialization.

### 7.2 Keep borrows alive across jobs

```cpp
// Don't. The job can outlive the request.
queue.Enqueue(
    [&request]()
    {
        Process(request);
    });

// Do. Queue admission returns std::expected<void, QueueError>.
return queue.Enqueue(
    [job = std::move(job)]() noexcept
    {
        ProcessOwnedJob(job);
    });
```

The owned job must carry real storage or a pin, not copied views of a dying request. The queue must specify what happens to the job on rejected admission. `ProcessOwnedJob` here delivers completion through an owned channel. Cover cancellation and worker failure exactly once. Use bounded, preallocated job storage in hot paths. Stop admission, cancel, wake waiters, join workers and only then free shared inputs. Never detach work with borrowed state.

- Default to per-request state, immutable snapshots and single-writer ownership. Shared pointers do not protect their pointees.
- Use named RAII locks. Define lock order, wait with a predicate including shutdown and release locks before callbacks, joins, blocking I/O or unknown destructors. Never suspend while holding a lock.
- Use a mutex for multi-field invariants. Document which atomic operation publishes which data. Require a happens-before argument and measurements for weaker ordering or lock-free code. Neither `volatile` nor a generation counter alone synchronizes data.
- Check generation and commit under the same rule. A stale result cannot replace a newer request. Sort observable results by a stable key with a tie-breaker. Never derive output order from worker completion or hash iteration.

### 7.3 Publish complete results only

**Don't** overwrite a live cache or executable during generation. **Do** stage a candidate, check writing and close, then publish through a supported atomic replacement operation. Clean up abandoned staging files. Specify process-crash behavior separately from power-loss durability. Exercise denied writes, full storage, interrupted commits and retry. For compiler output, verify cold, incremental and parallel builds agree on accepted programs, emitted results and diagnostic order.

### 7.4 Determinism is a compiler contract

Given equivalent source inputs, dependencies, target, options, toolchain and controlled environment, Agni must produce equivalent observable results. This holds across worker counts, scheduling, pointer addresses, hash seeds, discovery order, cache state and previous daemon requests. The implementation may choose different internal IDs and schedules only if they do not leak into output.

| Decision | Required rule |
|---|---|
| Diagnostics and fixes | Merge by a documented stable key using logical module and source identities, offsets, code and deterministic tie-breakers. Preserve related-note order. Apply output limits after deterministic selection. |
| Symbol lookup and overload resolution | Follow language-defined scope, visibility and ranking. If equally ranked candidates remain ambiguous, diagnose ambiguity. Never select the first candidate seen. |
| Inference and specialization | Share inference and canonical type identity across batch and editor paths. Key specializations by declaration, normalized arguments and relevant target context. Validate order independence. |
| Import traversal and IR | Preserve meaningful source order. Canonicalize unordered collections at observation boundaries. Use stable traversal, labels, block numbering and emission order. |
| Cache identity | Include semantic inputs, dependency identities, target layout, feature settings, relevant compiler identity and schema. Exclude addresses, timestamps used only for freshness, thread IDs and accidental machine paths. |
| Publication | Commit a complete candidate for the still-current revision. Do not publish a stale or cancelled computation. Record the actual backend and fallback path during comparison. |

**Differential tests are mandatory for affected subsystems.** Use the same fixture and a known-good control. Record inputs, flags, environment, seed, scheduling mode, cache path and outputs. Preserve a failing seed and minimized reproducer. Never normalize away a semantic discrepancy.

| Run A | Run B | Compare |
|---|---|---|
| One worker | Multiple workers with perturbed scheduling | Diagnostics, selected overloads, inferred types, canonical IR and output |
| Cold cache | Warm cache | Semantic outputs, diagnostics and the expected hit or miss path |
| Clean build | Incremental build after a root or dependency edit | Results from the same final input, including invalidation and removed declarations |
| Fresh process | Reused daemon after unrelated work, failure, cancellation and repair | Results, stale-state rejection and retained memory |
| Debug host compiler | Optimized host compiler | Accepted and rejected programs, semantic facts and generated behavior |
| LLVM backend | Fast x64 backend for jointly supported programs | Runtime results, externally visible side effects, calling convention and layout. Confirm that both backends actually executed. |

Require byte-identical outputs for artifacts with a reproducibility promise, with build paths, timestamps, nondeterministic metadata and environment controlled. For cross-backend or intentionally different builds compare the promised behavior. Keep a short list of allowed metadata differences with rationale. A compiler source move may change build identity and cause a valid cold miss. Repeat warm comparisons within the same revision.

## 8. Dependency and build costs

### 8.1 Keep expensive headers private

**Don't** expose platform or graphics headers, native types, vendor macros or a shared umbrella header from a public header.

```cpp
// Don't, in RenderDevice.hpp
#include <Windows.h>
#include <d3d12.h>

ID3D12Device* GetNativeDevice() noexcept;
```

**Do** publish small data contracts. Only implementation files include heavy operating-system, graphics, backend or SDK headers. A narrow value handle usually avoids a heap allocation. A private implementation object is appropriate when object lifetime and isolation justify its cost.

```cpp
// RenderDevice.hpp
#pragma once

#include <cstdint>

namespace Engine::Graphics
{
struct DeviceHandle
{
    std::uint32_t m_Index;
    std::uint32_t m_Generation;
};

[[nodiscard]]
auto IsReady(DeviceHandle device) noexcept -> bool;
} // namespace Engine::Graphics
```

```cpp
// RenderDevice.cpp, built only for the applicable platform
#include "RenderDevice.hpp"

#include <Windows.h>
#include <d3d12.h>
```

- A C++ source includes its matching `.hpp` first, or its `.h` contract when implementing a C API. Include direct dependencies in each header. Compile every ordinary header standalone with real target defines and without PCH or unity support. Start ordinary headers with `#pragma once`. Use canonical paths. Never forward declare standard library types.
- Keep platform-specific code in separate translation units. Forward declare project types only where incomplete types are legal. For `std::unique_ptr<Impl>`, define destruction and operations requiring completeness out of line where `Impl` is complete.
- Prefer ordinary non-template functions in `.cpp` files. Avoid exposing heavy templates through foundation headers. Restrict concepts to meaningful contracts. Use explicit instantiation when supported type sets are finite and measurements justify the extra coordination.
- Keep high-fan-out error types small. Instantiating `std::expected<T, E>` requires suitable complete types. Put stable result records in leaf headers. Keep formatting, filesystem access and rich diagnostic rendering in implementation files.
- Use target-private dependencies by default. Export only actual interface requirements. Forbid cycles and verify both include and link graphs. Keep the compiler frontend independent of the linker, LLVM headers and application frameworks.
- A PCH must contain stable, widely used inputs. Keep heavy platform SDKs out of shared PCHs. Test without PCH and unity builds. Keep modules deferred under section 2.4. Evaluate unity builds, LTO and explicit instantiation independently. Promote them only when clean and incremental measurements support them.

### 8.2 Measure what developers wait for

| Scenario | Record |
|---|---|
| Empty build directory | Wall time, CPU time, peak memory, slowest translation units, link time |
| No-op rebuild | Unexpected generator work or recompiled files |
| Single private implementation edit | Time to runnable executable, affected objects and link work |
| Leaf and shared header edits | Recompiled object count, transitive fan-out, template and parsing cost |
| Representative runtime workload | Median and tail latency, allocations, high-water memory and correctness |

Use the same revision inputs, machine, toolchain, flags, build path policy, jobs and cache state. Separate cold and warm runs. Establish noise, alternate baseline and candidate for at least five paired runs where practical, and retain raw samples. Investigate repeatable regressions beyond baseline noise or a declared budget. For Clang use `-ftime-trace` on affected translation units. Track the cost of building the compiler separately from the speed of compiling user programs. Never trade deterministic output for a faster benchmark.

### 8.3 API, ABI and stored-format compatibility

Separate private compiler implementation from supported interfaces. Before a change, identify the consumers and the compatibility promise. A passing build of the producer alone is insufficient.

| Surface | Protect | Verify |
|---|---|---|
| Internal C++ API | Ownership, lifetime, result, cancellation and dependency direction | Compile direct consumers and standalone headers. Migrate declaration, definition and callers together. |
| Runtime and plugin C ABI | Export names, linkage, calling convention, widths, signedness, alignment, layout, handle lifetime and release function | Compare exports and layout probes for each supported target. Link a previously built consumer where binary compatibility is promised. Test allocation and release across the boundary. |
| CLI, diagnostics and editor | Exit status, option semantics, stable diagnostic codes, locations, JSON fields, protocol versions and cancellation | Run old client and fixture suites. Version intentional breaks and document a migration route. |
| Cache, snapshots and debug data | Schema version, identity, byte order, target layout, stable keys and compatibility direction | Decode old fixtures when promised. Reject unsupported formats before partial hydration. Test corruption, invalidation and rebuilding. |

Keep C++ STL containers, templates, implementation-specific class layouts and exceptions out of exported C contracts. Use opaque handles and explicit lengths. Document who destroys returned data and which thread may use a handle. Never reorder fields, silently renumber published values or repurpose reserved fields without a compatibility decision. Use versioned entry points or negotiated structure sizes for evolving boundaries. Pin exported numerical values explicitly.

### 8.4 Build-time acceptance criteria

Keep include and target dependency graphs acyclic at component boundaries. A general umbrella header, implicit transitive include, private SDK dependency in a shared header or an unmeasured template expansion is grounds for revision. Keep templates in headers only when required. Inline small definitions where visibility is justified, and measure any forced inlining. Record each new dependency's concrete use, build cost, platform implications and removal or isolation strategy.

Use depfiles or compiler dependency scanning to compare fan-out before and after the change. A private implementation edit must not trigger a full rebuild of the host compiler. Track front-end parsing and template instantiation time, changed object counts, peak compiler memory, link time, clean and incremental wall time, no-op behavior, binary size and representative user-project throughput. Establish measured baselines per host and configuration. Assign an owner and regression budget. Investigate a reproducible unexplained increase before merge. Rebuilding one shared public type can legitimately be broad. Report that cost separately from ordinary edits.

## 9. Enforcement

### 9.1 Install the three files together

Place `STYLE_GUIDE.md`, `.clang-format` and `.clang-tidy` at the project root or a complete migration subtree. The two configurations follow the LLVM toolchain lock in section 2.1. The formatter's `Standard: Latest` selects its parser. Build flags and the library probe require C++23. Keep the formatter parser setting distinct from the compiler language flag.

Use a real compilation database generated for the selected target. The following commands illustrate one translation unit. Resolve the executables through the verified toolchain paths. CI must enumerate all owned units, including tests and platform variants.

```sh
clang-format --version
clang-tidy --version
clang-format --style=file --dry-run --Werror Source/Graphics/RenderDevice.hpp Source/Graphics/RenderDevice.cpp
clang-tidy --verify-config --config-file=.clang-tidy
clang-tidy -p Build --config-file=.clang-tidy Source/Graphics/RenderDevice.cpp
```

Use CMake's `CMAKE_EXPORT_COMPILE_COMMANDS=ON` with a supported generator such as Ninja. Require the expected config files to exist and inspect the resolved configuration. Run each rule change against valid and deliberately invalid fixtures. Reject missing commands, unsupported options, an empty selection or silently skipped files. Avoid unattended mass fixes. Changes to generated inputs, `.inc`, `.def`, headers, compiler flags or checks must cover all affected consumers. Fall back to a complete run if dependencies are uncertain.

| Control | Automated coverage | Additional requirement |
|---|---|---|
| Layout | Microsoft preset, Allman, four spaces, left pointer and reference alignment, 120 columns | Check physical line lengths separately for unsplittable literals and comments. Keep a documented exception only when splitting would change meaning. |
| Whitespace | `SpaceBeforeParens: ControlStatements`, `SpacesInParens: Never`, tight brackets and template arguments, at most one empty line | Review logical grouping and the order of guarded operations. Run clang-format separately from clang-tidy. |
| Function layout | `BreakAfterAttributes: Always`, `BreakTemplateDeclarations: Yes`, `SpaceAfterTemplateKeyword: true` and `BreakAfterReturnType: None` in the C++ section | The formatter controls line breaks. It does not convert leading returns to trailing syntax. |
| Hybrid returns | `modernize-use-trailing-return-type` checks eligible non-void functions. Lambda transformations are disabled. | Reject `auto Shutdown() -> void` and unintended deduced public results in review. Keep C declarations valid in C. |
| West const | `QualifierAlignment: Leave` preserves source order. `misc-const-correctness` diagnoses possible additions with automatic changes disabled. | Check qualifier placement by review. When making a local a top-level constant, apply the `k_` naming rule too. |
| Naming | `readability-identifier-naming` uses `CamelCase` for PascalCase and `camelBack` for camelCase, with storage and const categories. | Review interface roles, ABI exemptions, template edge cases and externally named overrides. |
| Semantic names | Hungarian prefix generation is off. `readability-inconsistent-declaration-parameter-name` uses strict comparison for eligible declarations. `readability-isolate-declaration` catches grouped declarations where supported. | A camelCase name such as `pToken` can pass. Review type codes, units, domain roles, positive predicates, macro-generated parameters and ownership claims. |
| Results | Warnings as errors, `[[nodiscard]]`, `bugprone-unused-return-value` and a custom `bugprone-unsafe-functions` pattern for `expected::value` and `optional::value` | Verify guarded access, correct error routing and that all fallible APIs actually use expected. Merely binding a result does not handle it. |
| Safety and cost | Compiler diagnostics and broad analyzer, bugprone and performance families, plus selected Core Guidelines and modernization checks | Review owner lifetime, invalidation, resource pairing, hidden allocation and lock ordering. |
| Exception and RTTI ban | Actual compile flags, feature probes and negative compilation fixtures | Scan first-party ASTs for exception syntax, RTTI and unapproved C-style casts. Verify third-party boundaries. |
| Hot paths | Allocation counters, budget tests and targeted static analysis | Stock tidy cannot classify the full hot call graph or prove that all dependencies are allocation-free. |

The naming check accepts `g_FrameIndex` as a spelling. The global-state check independently rejects mutable globals unless a reviewed exception exists. An allowed name never authorizes a global. Similarly, `google-explicit-constructor` is a single-purpose lint check. The layout baseline remains Microsoft.

**Migration safety.** Apply signature changes separately from whitespace changes. Inspect scope-sensitive names when moving a return type past a parameter list. Qualify shadowed names explicitly. Review every declaration and definition as a pair. Keep C headers under C and C++ compilation tests. Avoid bulk fixes that would change qualified types or the language a header accepts.

**Additional project checks to implement.** Use a typed AST pass for naked allocation and deletion, unapproved hot-path container instantiations through aliases, banned RTTI expressions, statically constructed nontrivial objects and forbidden SDK includes in headers. For core APIs check canonical return types through aliases and require `[[nodiscard]]` on every expected-returning declaration. Use code review to identify operations that should have been fallible. Reject unchecked casts to void and deliberate result sinks. Enforce hot-path constraints with actual allocator instrumentation after warm-up. No YAML file can prove these semantic properties on its own.

### 9.2 Check filenames and C compatibility

The formatter shares the same layout across C and C++ and recognizes matching test filenames. Include sorting stays off. The linter classifies `hpp` and `h` as headers and `cpp` and `c` as implementations. Keep its diagnostic filter broad so a bad filename cannot hide diagnostics. Neither tool enforces path spelling or proves which language a header supports.

**Filename check.** Use the following function in the build's file inventory check. Supply repository-relative paths and roles from first-party target ownership, including headers and tests. Derive the role from the intended contract independently of the extension. Reject unknown roles and missing inventory entries. Include old extensions in discovery so a renamed file cannot silently disappear.

```python
import re
from pathlib import Path


def check_filenames(files):
    patterns = {
        "cpp_source": r"[A-Z][A-Za-z0-9]*\.cpp",
        "cpp_header": r"[A-Z][A-Za-z0-9]*\.hpp",
        "cpp_test": r"[A-Z][A-Za-z0-9]*Tests\.cpp",
        "c_source": r"[A-Z][A-Za-z0-9]*\.c",
        "c_header": r"[A-Z][A-Za-z0-9]*\.h",
    }
    seen = {}
    for path, role in files:
        name = Path(path).name
        if role not in patterns or not re.fullmatch(patterns[role], name):
            raise ValueError(f"Invalid {role} filename {path}")
        key = Path(path).as_posix().casefold()
        previous = seen.setdefault(key, path)
        if previous != path:
            raise ValueError(f"Case collision between {previous} and {path}")
    if not seen:
        raise ValueError("No first-party C or C++ files checked")
```

The check validates the shape of a PascalCase name. Review word boundaries and acronym spelling against the primary declaration, for example `GpuBuffer.hpp`. Check actual tracked paths for case collisions before merging a rename.

**Header checks.** These shell examples use C17 for the C consumer. Run them from a directory containing the examples. The repeated inclusion exercises header protection. It complements the directive check in section 9.6. Production CI should generate equivalent probes for each owned header and configuration without a PCH or unity build.

```sh
printf '#include "Runtime.h"\n#include "Runtime.h"\n' > HeaderProbe.c
gcc -std=c17 -Wall -Wextra -Werror -pedantic-errors -fsyntax-only HeaderProbe.c
g++ -x c++ -std=c++23 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fsyntax-only HeaderProbe.c
printf '#include "Packet.hpp"\n#include "Packet.hpp"\n' > HeaderProbe.cpp
g++ -std=c++23 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fsyntax-only HeaderProbe.cpp
```

A C++-only header named `Runtime.h` must fail the C probe. Test an invalid name such as `packet_reader.hpp` and a wrong role such as `Packet.h` classified as a C++ header. Require both to fail even if their contents happen to compile.

### 9.3 Regression controls for the policy

Keep small positive and negative fixtures for the checks themselves. Reject a tool upgrade that silently loses a diagnostic.

| Fixture | Required outcome |
|---|---|
| Well-named fields and constants in all scopes, plus a const-reference parameter | Naming check passes. Run this check in isolation when testing the spelling of an otherwise disallowed global. |
| Missing storage prefix, wrong first letter after a prefix, lowercase enum value or incorrectly capitalized local | Naming error at the declaration |
| `m_pToken` versus `m_CurrentToken`, and `pToken` versus `currentToken` | Reject the first field by case. Reject the type-coded local during review. |
| Declaration uses `byteCount`, definition uses `elementCount` | Diagnose the mismatch. Confirm the actual unit before renaming either side. |
| Padded calls, conditions, subscripts, templates and repeated empty lines | Match §1.2 after one formatter pass. A second pass must leave identical bytes. |
| Guarded access split into named steps | Test empty, short and out-of-range inputs. Preserve the original access guards. |
| Leading non-void C++ declaration, then the same declaration with an explicit trailing result | The first must trigger the trailing-return check. The second must pass. |
| Leading `void`, special members, conversion operators and a simple inferred lambda | No trailing-return diagnostic |
| Trailing `void`, a deduced public return or east const | Reject in review or a dedicated semantic check. Stock Clang does not fully enforce these rules. |
| Constrained or ordinary template with a leading attribute | The template head and attribute group occupy separate lines after two formatter passes. |
| C-compatible header included by C++ | The linkage declaration remains valid in C and links to its C++ implementation. |
| Ignored value or void expected, including an explicit void cast | Unused-return diagnostic |
| Direct call to the throwing value observer on expected or optional | Unsafe-function diagnostic |
| Unbraced branch, implicit one-argument constructor, C-style conversion or side effect in a debug assertion | A matching diagnostic from the pinned toolchain |
| New project-owned source with no compile command | Coverage failure before lint starts |

Keep checks narrow and explain suppressions. A suppression needs its exact rule, reason, owner and review condition. Never suppress a real correctness defect. Distinguish shipping code, test code, generated files and vendor headers by ownership. Do not use a broad path exemption to hide first-party issues.

### 9.4 Required evidence

| Change | Acceptance test |
|---|---|
| Bug fix | Reproduce before the fix when possible. Keep the smallest regression test. |
| Parser or binary input | Empty, truncated, exact, excessive, malformed, overflow and bounded fuzz cases. Validate error code, offset and unchanged state. |
| Ownership or resource use | Every acquisition failure, move assignment, self-move contract, early return, pool exhaustion, stale handles and exactly-once release. |
| Startup or persistence | Inject failure at each startup stage and publication step. Repeat shutdown and retry. Preserve the last valid output. |
| Parallel or asynchronous work | Deterministically exercise cancellation before, during and after publication. Test blocked shutdown, stale generations and scheduler variation. |
| Optimization or header changes | Compare runtime and build cost against the same baseline. Retain raw evidence. |

Run debug and optimized builds with warnings as errors. A test must still check its assertions under `NDEBUG`. Run AddressSanitizer and UndefinedBehaviorSanitizer on supported hosts with terminating diagnostics. Use a separate ThreadSanitizer build for concurrency. Check leaks on hosts that support them. Preserve the release exception and RTTI policy across test variants. Do not count unsupported or skipped checks as passing. Repeat failures only to investigate them.

### 9.5 Preserve analysis coverage

**Never replace a working safety check with a formatting rule.** Enable `clang-diagnostic-*`, `clang-analyzer-*`, `bugprone-*` and `performance-*` alongside the targeted Core Guidelines, naming and modernization checks. Preserve warnings as errors in owned code. Compiler diagnostics depend on the actual command line. Pass `-Wswitch-enum` to the host build and explicitly to clang-tidy. A leading `-*` must be followed by the intended positive families.

Keep the reviewed exclusions narrow. The following is the v1.1 register. The named owner is a responsibility, to be assigned to a maintainer at adoption. Re-evaluate every entry when upgrading tools or changing the affected subsystem.

| Exclusion | Reason and compensating check | Review owner |
|---|---|---|
| `clang-analyzer-optin.core.EnumCastOutOfRange` | Preserve the existing exception for values outside named enumerators. Require explicit validation at format and ABI boundaries. This exception does not affect exhaustive dispatch. | Serialization and ABI owner |
| `bugprone-easily-swappable-parameters` | Existing exception for same-type parameter groups. Require distinct domain IDs, named records and swapped-argument tests. Reassess as interfaces migrate. | API owner |
| `performance-enum-size` | Representation changes can affect layout and ABI. Require measurement and layout verification before narrowing. | Model and runtime owners |
| `portability-avoid-pragma-once` | Supported toolchains accept the project header policy. Test repeated inclusion and canonical paths. | Build owner |

Two previous blanket exclusions are lifted. Keep `bugprone-signed-bitwise` enabled where available. Review width, sign, shift limits and target semantics in lowering and platform operations. Never change arithmetic mechanically to silence this check. Allow only a local, tested exception approved by the lowering owner.

`bugprone-unchecked-optional-access` is enabled. An optional check cannot prove that a `std::expected` is in the right state. Review each dereference and error access, including through aliases. Add a failed-result test. The existing single-line C declaration exemption for the trailing-return rule remains scoped to C syntax.

**Release gate for the quality tooling.**

1. Run the previous and candidate configurations with the **same pinned binary**, same target and real compilation database. Use `--verify-config`, `--dump-config` and `--list-checks`. Compare resolved check names and options, including diagnostics and header filters. A larger total alone is insufficient. Any lost check needs an approved disposition and a regression fixture.
2. In `scripts/check_cpp.py`, resolve tools through the single manifest. Match consumers by normalized repository-relative path and actual dependencies. Cover `.hpp`, `.h`, templates, generated inputs, `.inc` and `.def`. Preserve old suffixes in discovery until migrated. Include target-specific definitions, tests and custom runtime invocations. Missing or ambiguous dependency information triggers a full scan.
3. Prove that changing a transitive include, generated input or definition table selects the affected units. Prove that two files with the same basename remain distinguishable. Fail incomplete compilation databases and unexpected empty runs. Include positive fixtures and negative fixtures in separate test targets.
4. Run a fixture passing `std::string_view::data()` directly to `std::puts` without a length. Require `bugprone-suspicious-stringview-data-usage`. Run a switch with a missing internal enumerator and a `default`. Require `clang-diagnostic-switch-enum`. Test corrected forms as passing controls.
5. Require the full pinned check in CI. Pre-push checks may be scoped. Keep adoption reporting separate from the final zero-warning gate. Measure analysis wall time and peak memory before selecting parallelism.

### 9.6 Ordinary headers and deliberate repeat inclusion

For first-party `.hpp` and C-compatible `.h` files, verify that `#pragma once` is the first non-comment directive and appears exactly once. Allow a leading license and the `// clang-format Language: C` hint. Reject a second whole-file macro wrapper. Check the source text or preprocessor tokens as well as the repeated-include compile probe. A declaration-only header may compile twice even if its protection is absent.

Test positive fixtures for both languages, malformed or missing pragmas and case-sensitive include resolution. For a deliberately repeated `.inc` or `.def` file, include it twice with different test definitions and assert that both expansions occurred. Do not apply an ordinary header rule to that fragment. The Clang configs preserve the policy. The inventory checker owns enforcement.

## 10. Agni migration

This standard applies to the **host C++ compiler**. It does not change the source language's error model. The following is a migration plan. A file or target is compliant only after its production checks pass.

1. **Freeze the behavioral baseline.** Record compiler and SDK versions, commands, effective flags, supported platforms, diagnostic text and spans, ABI, clean and incremental output, cache behavior, memory and timing. Preserve the formatter bootstrap and existing build identity checks.
2. **Qualify C++23 independently.** Prove the expected feature level and monadic operations in each compiler and standard-library combination. Upgrade incompatible hosts. Separate the standard upgrade from formatting, renames, target moves and exception removal.
3. **Inventory nonlocal exits.** Trace affected owners, cleanup, worker joins, diagnostic emission and publication. Classify each path before replacing it. A deferred task is scheduler state. A missing cache entry can be ordinary absence. Cancellation, exhausted budgets and failed I/O need distinct outcomes.
4. **Convert leaf contracts first.** Start with a bounded reader or cache decoder. Use small domain errors, check every caller, exercise failure injection and compare prior behavior. Convert callers upward. Keep expected values internal to C++ and translate them before crossing the runtime or C ABI.
5. **Remove RTTI dependencies.** Replace casts and type inspection deliberately. Test every alternative and backend dispatch path. Check library build compatibility.
6. **Change one isolated target at a time.** Enable the final no-exception, no-RTTI profile only when its transitive paths and any adapters are ready. Reject incompatible dependencies. The end state has no throwing core target. Never switch all targets first and then mask the resulting failures.
7. **Migrate paths separately from layout and symbols.** Classify each first-party header by its consumers. Preserve C-compatible `.h` contracts and move C++ headers to `.hpp`. Rename C++ implementations to PascalCase `.cpp`. Use an intermediate filename for case-only renames on case-insensitive hosts. Replace whole-file macro guards with `#pragma once` while preserving conditional logic. Update includes, build rules, generators, build identity, install lists and tests in the same path change. Verify no source dropped out of checks. Preserve exported symbols and serialized keys. Run clean and incremental builds on a case-sensitive host. Reformat in a separate patch.
8. **Prove parity before sign-off.** Require clean and incremental builds on the supported Windows and Linux hosts, identical diagnostics for equivalent inputs, stable cancellation and retries, correct cache invalidation, backend and ABI tests, staged installation, sanitizer reports and performance evidence.

### Pilot and rollout

Pilot one leaf with a narrow consumer and a focused test suite, such as a bounded decoder. Keep the existing implementation as the comparison oracle until the pilot passes. Capture header dependencies, clean and warm output, compilation cost, failure behavior and allocation counts. Convert the header, style, C++ dialect, signatures and exception paths in separable changes. Include malformed input, cancellation, repeated use, interrupted publication and forced resource exhaustion. Demonstrate that the checks reject deliberately broken fixtures.

Advance only after clean verification on supported hosts, including the packaged tools. Then migrate foundations, syntax, semantics and inference, caches, backends and drivers in dependency order. Stop the affected change for lost diagnostics, a stale cache hit, an unexpected rebuild, an unaccounted performance regression, lost test coverage or changed program behavior. Preserve unrelated passing work. Record the old-to-new file map, remaining legacy obligations and the evidence for each completed component.

### Standard ownership and changes

**Version 1.1 is frozen.** A new personal preference is insufficient grounds for a rewrite. Treat this guide and its two companion configs as one reviewed standard. If an older proposal specifies conflicting naming, extensions or formatting, use this version. Preserve separately promised ABI and language behavior.

- A local deviation records the exact rule, scope, accountable owner, engineering reason, alternatives considered, impact, compensating test and review or removal condition. Obtain review from the component owner and the relevant build, runtime or language owner. Keep suppressions at the smallest possible scope.
- A standard change requires a short engineering decision with a reproducer, measured cost or compatibility evidence, migration plan, updated checks and fixtures, rollback strategy and effective revision. Review the guide and both configs together. Pin the toolchain used to validate the change.
- Record clarifications separately from normative changes. Version any change that forces source churn or affects compliance. Avoid unrelated repository-wide reformatting or renaming. A tool upgrade must not silently redefine the standard.
- Never approve an exception to conceal a correctness defect, make CI appear green, disable a failing test or silently change language behavior. Track missing automation as implementation work with an owner and exit criterion.

### Review checklist

- [ ] Do names express roles, units and domains without type codes, and do parameter names agree across declarations?
- [ ] Does formatting pass, with meaningful statement groups and all guarded evaluations still in order?
- [ ] Does each abstraction remove complexity, and is the semantic rule implemented once?
- [ ] Are closed enums handled exhaustively, IDs domain-safe and revisions validated?
- [ ] Are recovery, cancellation and exhaustion distinct, deterministic and tested?
- [ ] Are ordinary headers protected with `#pragma once` and intentional repeat-inclusion fragments left unprotected?
- [ ] Was existing diagnostic coverage preserved, including changed-header and generated-input coverage?
- [ ] Can the caller identify ownership, borrow duration and the work performed on the critical path?
- [ ] Do signatures use explicit trailing results, leading `void` for plain commands and west const?
- [ ] Does each recoverable failure carry a typed error to a responsible caller?
- [ ] Are all bounds, conversions, lifetimes and required checks valid in release?
- [ ] Does partial failure leave the published state consistent?
- [ ] Can a stale job, allocator reset or shutdown invalidate work still in use?
- [ ] Are runtime and rebuild costs measured where affected?
- [ ] Do first-party files use PascalCase, `.cpp` and `.hpp` for C++, with every `.h` checked in C and C++?
- [ ] Do the pinned compiler, formatter, linter and tests run on the intended files with no new exemptions?

---

### Technical references

The prefixes, feature restrictions, budget policies and review gates above are project decisions. These references explain the language and tool behavior underlying them.

- [C++ expected observers](https://eel.is/c++draft/expected.object.obs) · [Monadic operations](https://eel.is/c++draft/expected.object.monadic) · [C++23 feature-test values](https://en.cppreference.com/w/cpp/utility/expected.html) · [Vector capacity and allocation failures](https://en.cppreference.com/w/cpp/container/vector/reserve.html)
- [C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines) · [MSVC C++23 toolsets](https://learn.microsoft.com/en-us/cpp/overview/what-s-new-for-msvc?view=msvc-180) · [MSVC exception model](https://learn.microsoft.com/en-us/cpp/build/reference/eh-exception-handling-model) · [MSVC RTTI](https://learn.microsoft.com/en-us/cpp/build/reference/gr-enable-run-time-type-information) · [GCC C++ dialect options](https://gcc.gnu.org/onlinedocs/gcc/C_002b_002b-Dialect-Options.html)
- [Clang formatting](https://clang.llvm.org/docs/ClangFormatStyleOptions.html) · [Clang-tidy file classification](https://clang.llvm.org/extra/clang-tidy/index.html) · [Trailing returns](https://clang.llvm.org/extra/clang-tidy/checks/modernize/use-trailing-return-type.html) · [Const diagnostics](https://clang.llvm.org/extra/clang-tidy/checks/misc/const-correctness.html) · [Identifier naming](https://clang.llvm.org/extra/clang-tidy/checks/readability/identifier-naming.html) · [Unused return values](https://clang.llvm.org/extra/clang-tidy/checks/bugprone/unused-return-value.html) · [Unsafe function patterns](https://clang.llvm.org/extra/clang-tidy/checks/bugprone/unsafe-functions.html) · [Assertion side effects](https://clang.llvm.org/extra/clang-tidy/checks/bugprone/assert-side-effect.html)
- [CMake C++ standard selection](https://cmake.org/cmake/help/latest/prop_tgt/CXX_STANDARD.html) · [Clang compile-time tracing](https://clang.llvm.org/docs/UsersManual.html) · [ASan](https://clang.llvm.org/docs/AddressSanitizer.html) · [UBSan](https://clang.llvm.org/docs/UndefinedBehaviorSanitizer.html) · [TSan](https://clang.llvm.org/docs/ThreadSanitizer.html)
- [MSVC header policy](https://learn.microsoft.com/en-us/cpp/preprocessor/once) · [GCC pragmas](https://gcc.gnu.org/onlinedocs/cpp/Pragmas.html) · [Clang portability guidance](https://clang.llvm.org/extra/clang-tidy/checks/portability/avoid-pragma-once.html) · [Clang switch diagnostics](https://clang.llvm.org/docs/DiagnosticsReference.html#wswitch-enum) · [MSVC switch diagnostics](https://learn.microsoft.com/en-us/cpp/error-messages/compiler-warnings/compiler-warning-level-4-c4061) · [String-view safety check](https://clang.llvm.org/extra/clang-tidy/checks/bugprone/suspicious-stringview-data-usage.html)
- Agni implementation references for migration · [Build profile](https://github.com/willramanand/agni/blob/main/CMakeLists.txt) · [Quality runner](https://github.com/willramanand/agni/blob/main/scripts/check_cpp.py) · [String interner](https://github.com/willramanand/agni/blob/main/src/interner.hpp) · [Diagnostic and cancellation paths](https://github.com/willramanand/agni/blob/main/src/source.cpp)
