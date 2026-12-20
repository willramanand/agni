# BLAKE3 (fast-builds P1c 14a, D39): vendored C, third_party/blake3/MANIFEST. SIMD sources get
# per-file ISA flags exactly as upstream c/CMakeLists.txt (x86-intrinsics); the runtime dispatcher
# picks the widest one the CPU supports. Other architectures build the portable code only.
if(NOT DEFINED CMAKE_C_COMPILER AND NOT DEFINED ENV{CC})
  set(CMAKE_C_COMPILER "${AGNI_CLANG}")
endif()
enable_language(C)
add_library(crux_blake3 STATIC third_party/blake3/blake3.c third_party/blake3/blake3_dispatch.c
  third_party/blake3/blake3_portable.c)
target_include_directories(crux_blake3 SYSTEM PUBLIC third_party/blake3)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64|x64)$")
  if(CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" OR MSVC)
    set(CRUX_BLAKE3_FLAGS_SSE2 "")
    set(CRUX_BLAKE3_FLAGS_SSE41 "")
    set(CRUX_BLAKE3_FLAGS_AVX2 "/arch:AVX2")
    set(CRUX_BLAKE3_FLAGS_AVX512 "/arch:AVX512")
  else()
    set(CRUX_BLAKE3_FLAGS_SSE2 "-msse2")
    set(CRUX_BLAKE3_FLAGS_SSE41 "-msse4.1")
    set(CRUX_BLAKE3_FLAGS_AVX2 "-mavx2")
    set(CRUX_BLAKE3_FLAGS_AVX512 "-mavx512f -mavx512vl")
  endif()
  target_sources(crux_blake3 PRIVATE third_party/blake3/blake3_sse2.c third_party/blake3/blake3_sse41.c
    third_party/blake3/blake3_avx2.c third_party/blake3/blake3_avx512.c)
  set_source_files_properties(third_party/blake3/blake3_sse2.c PROPERTIES COMPILE_FLAGS "${CRUX_BLAKE3_FLAGS_SSE2}")
  set_source_files_properties(third_party/blake3/blake3_sse41.c PROPERTIES COMPILE_FLAGS "${CRUX_BLAKE3_FLAGS_SSE41}")
  set_source_files_properties(third_party/blake3/blake3_avx2.c PROPERTIES COMPILE_FLAGS "${CRUX_BLAKE3_FLAGS_AVX2}")
  set_source_files_properties(third_party/blake3/blake3_avx512.c PROPERTIES COMPILE_FLAGS "${CRUX_BLAKE3_FLAGS_AVX512}")
else()
  target_compile_definitions(crux_blake3 PRIVATE BLAKE3_USE_NEON=0 BLAKE3_NO_SSE2 BLAKE3_NO_SSE41
    BLAKE3_NO_AVX2 BLAKE3_NO_AVX512)
endif()
find_package(Threads REQUIRED)

# Apply the C++23 profile only after checking the target and its dependencies.
function(agni_host_core target)
  get_target_property(_type ${target} TYPE)
  if(_type STREQUAL "EXECUTABLE")
    target_compile_features(${target} PRIVATE cxx_std_23)
  else()
    target_compile_features(${target} PUBLIC cxx_std_23)
  endif()
  set_target_properties(${target} PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
  target_compile_options(${target} PRIVATE
    -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow -Wswitch-enum -Werror)
endfunction()

add_library(agni_count STATIC src/support/count/ParseCount.cpp)
target_include_directories(agni_count PUBLIC src)
agni_host_core(agni_count)

add_library(agni_abi STATIC src/abi/CallingConvention.cpp)
target_include_directories(agni_abi PUBLIC src)
agni_host_core(agni_abi)

add_library(agni_json_escape STATIC src/support/json_escape/JsonEscape.cpp)
target_include_directories(agni_json_escape PUBLIC src)
agni_host_core(agni_json_escape)

add_library(agni_borrow_options_core STATIC src/borrow/options/BorrowOptions.cpp)
target_include_directories(agni_borrow_options_core PUBLIC src)
agni_host_core(agni_borrow_options_core)

# Small shared value types can be linked and tested without the compiler.
add_library(agni_base STATIC src/base/Digest.cpp src/base/Interner.cpp src/base/Cancellation.cpp)
target_include_directories(agni_base PUBLIC src)
target_link_libraries(agni_base PUBLIC Threads::Threads)
agni_host_core(agni_base)

# The host platform layer has no compiler model or backend dependencies.
add_library(agni_platform STATIC src/platform/FileStat.cpp
  src/platform/CacheLocation.cpp src/platform/Environment.cpp src/platform/InputLimits.cpp src/platform/Files.cpp src/platform/FileLock.cpp
  src/platform/Subprocess.cpp src/platform/ProcessCapture.cpp src/platform/ProcessTuning.cpp src/platform/ToolState.cpp src/platform/VendorCatalog.cpp
  src/platform/Crash.cpp src/platform/FaultLine.cpp src/platform/O1Pipeline.cpp)
target_include_directories(agni_platform PUBLIC src)
target_link_libraries(agni_platform PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
agni_host_core(agni_platform)

add_library(agni_diagnostic_options STATIC
  src/diagnostics/ScanReport.cpp src/diagnostics/SemanticOptions.cpp)
target_include_directories(agni_diagnostic_options PUBLIC src)
target_link_libraries(agni_diagnostic_options PRIVATE agni_platform)
agni_host_core(agni_diagnostic_options)

# The syntax codec needs AST storage and a checksum writer. Arena cloning
# observes stack limits independently of the parser.
add_library(agni_stack STATIC src/stack.cpp src/source/SourceLimits.cpp)
target_include_directories(agni_stack PUBLIC src)
target_link_libraries(agni_stack PRIVATE agni_platform Threads::Threads)
target_compile_features(agni_stack PRIVATE cxx_std_23)
set_target_properties(agni_stack PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_stack PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
set_source_files_properties(src/source/SourceLimits.cpp PROPERTIES COMPILE_OPTIONS "-Wswitch-enum;-Werror")

# Shared scheduling and process-wide job limits are independent of the compiler.
add_library(agni_concurrency STATIC
  src/base/concurrency/WorkerPool.cpp src/base/concurrency/WorkerLimits.cpp
  src/base/concurrency/Jobserver.cpp)
target_include_directories(agni_concurrency PUBLIC src)
target_link_libraries(agni_concurrency PRIVATE agni_count agni_stack agni_base agni_platform Threads::Threads)
agni_host_core(agni_concurrency)

add_library(agni_ast_arena STATIC src/model/Arena.cpp)
target_include_directories(agni_ast_arena PUBLIC src)
target_link_libraries(agni_ast_arena PUBLIC agni_base PRIVATE agni_stack)
agni_host_core(agni_ast_arena)

add_library(agni_cache_key STATIC src/cache/key_file.cc)
target_include_directories(agni_cache_key PUBLIC src)
target_link_libraries(agni_cache_key PRIVATE agni_platform)
target_compile_features(agni_cache_key PUBLIC cxx_std_23)
set_target_properties(agni_cache_key PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_cache_key PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
if(WIN32)
  target_link_libraries(agni_cache_key PUBLIC bcrypt advapi32)
endif()

add_library(agni_cache_hash STATIC src/base/Hash.cpp)
target_include_directories(agni_cache_hash PUBLIC src)
target_link_libraries(agni_cache_hash PUBLIC crux_blake3)
agni_host_core(agni_cache_hash)

add_library(agni_syntax_codec STATIC src/cache/snapshot/syntax_codec.cc
  src/cache/snapshot/syntax_reader.cc src/cache/snapshot/SyntaxReaderTypes.cpp
  src/cache/snapshot/SyntaxReaderExprs.cpp
  src/cache/snapshot/SyntaxReaderFunctions.cpp
  src/cache/snapshot/SyntaxReaderDecls.cpp src/cache/snapshot/syntax_writer.cc
  src/cache/snapshot/SyntaxWriterTypes.cpp
  src/cache/snapshot/SyntaxWriterExprs.cpp
  src/cache/snapshot/SyntaxWriterFunctions.cpp
  src/cache/snapshot/SyntaxWriterDecls.cpp)
target_include_directories(agni_syntax_codec PUBLIC src)
target_link_libraries(agni_syntax_codec PUBLIC agni_ast_arena PRIVATE agni_cache_hash)
target_compile_features(agni_syntax_codec PRIVATE cxx_std_23)
set_target_properties(agni_syntax_codec PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_syntax_codec PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

# Raw program tables and scalar encoding have no checker or driver dependency.
add_library(agni_snapshot_format STATIC src/cache/snapshot/program_tables.cc)
target_include_directories(agni_snapshot_format PUBLIC src)
target_compile_features(agni_snapshot_format PRIVATE cxx_std_23)
set_target_properties(agni_snapshot_format PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_snapshot_format PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

# The shared spelling and builder layer has no driver or backend dependency.
add_library(agni_ir STATIC src/ir/OperandText.cpp src/ir/RecordLayout.cpp
  src/ir/Builder.cpp src/ir/BuilderTypes.cpp src/ir/BuilderModule.cpp
  src/ir/BuilderMemory.cpp src/ir/TextSink.cpp)
target_include_directories(agni_ir PUBLIC src)
target_compile_features(agni_ir PRIVATE cxx_std_23)
set_target_properties(agni_ir PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_ir PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

# Lowering and cache keys share the same visibility and copy decisions.
add_library(agni_partition_policy STATIC src/partition/CrossUnit.cpp)
target_include_directories(agni_partition_policy PUBLIC src)
target_link_libraries(agni_partition_policy PUBLIC agni_base)
target_compile_features(agni_partition_policy PRIVATE cxx_std_23)
set_target_properties(agni_partition_policy PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_partition_policy PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

# Shared JSON values and escaping are independent of editor and model code.
add_library(agni_protocol STATIC src/protocol/Json.cpp)
target_include_directories(agni_protocol PUBLIC src)
target_link_libraries(agni_protocol PUBLIC agni_json_escape)
agni_host_core(agni_protocol)

add_library(crux_frontend STATIC src/source/SourceFile.cpp src/syntax/Literals.cpp src/support/Fingerprint.cpp src/source/ShippedStd.cpp src/diagnostics/Report.cpp src/diagnostics/Recovery.cpp src/modules/PackageSpelling.cpp src/source/PackageSpelling.cpp src/model/Type.cpp src/model/WideConstant.cpp src/diagnostic_render.cpp src/progress.cpp src/cache/summary.cc src/cache/summary_report.cc src/daemon.cpp src/daemon/ClientSession.cpp src/daemon/CompileWorker.cpp src/daemon/ServerLoop.cpp src/daemon/ServerSpawn.cpp src/daemon/Transport.cpp src/daemon/WireProtocol.cpp src/daemon/daemon_cache.cc src/daemon/warm_program.cc src/modules/SourcePlan.cpp src/ir_failure.cpp src/syntax/Parser.cpp src/syntax/ParserCursor.cpp src/syntax/AnnotationParser.cpp src/syntax/Declarations.cpp src/syntax/TypeDeclarations.cpp src/syntax/CallableDeclarations.cpp src/syntax/Types.cpp src/syntax/Expressions.cpp src/syntax/MatchPatterns.cpp src/syntax/PrimaryExpressions.cpp src/syntax/Statements.cpp src/syntax/Lexer.cpp src/syntax/Entry.cpp src/syntax/Annotations.cpp src/ir/TypeShape.cpp src/sema/GpuLayout.cpp src/ffi/CHeader.cpp src/checker.cpp src/const_eval.cpp src/sema/const_eval/Machine.cpp src/sema/const_eval/MetaEval.cpp src/sema/const_eval/SubsetCheck.cpp src/lint.cpp src/lint_policy.cpp src/borrow/Run.cpp src/analysis/BorrowPass.cpp src/borrow/Pinning.cpp src/borrow/PinningContracts.cpp src/borrow/PinningFlow.cpp src/async_transform.cpp src/sema/async/AsyncQueries.cpp src/sema/async/AsyncLifting.cpp src/sema/async/AsyncFrame.cpp src/natvis.cpp src/format/Formatter.cpp src/format/FormatterConfig.cpp src/target.cpp src/syntax/Selection.cpp src/arch_intrinsics.cpp src/resolution.cpp src/borrow/Cfg.cpp src/borrow/CfgBackward.cpp src/borrow/CfgForward.cpp src/borrow/PlaceIndex.cpp src/borrow/Ssa.cpp src/analysis_session.cpp src/diagnostic_index.cpp)
target_sources(crux_frontend PRIVATE src/syntax/PathSpans.cpp)
target_sources(crux_frontend PRIVATE src/driver/module_snapshots.cc)
target_sources(crux_frontend PRIVATE
  src/modules/Discovery.cpp
  src/modules/Prefetch.cpp
  src/modules/ImportCandidates.cpp
  src/modules/EmbeddedInputs.cpp
  src/modules/Paths.cpp
  src/modules/OpenUnit.cpp
  src/modules/Exports.cpp
  src/modules/ImportWalk.cpp)
target_sources(crux_frontend PRIVATE src/driver/module_session.cc)
target_sources(crux_frontend PRIVATE src/analysis/ModuleAdmission.cpp)
target_sources(crux_frontend PRIVATE src/analysis/BodyRecheck.cpp)
target_sources(crux_frontend PRIVATE src/capability_graph.cpp src/sema/capability/FormulaGraph.cpp src/sema/capability/InstanceTraits.cpp src/sema/capability/TemplateFormulas.cpp src/source/FilesystemProbe.cpp)
target_sources(crux_frontend PRIVATE src/borrow/ReceiverViews.cpp)
# A pass captures its switches before launching the first worker.
add_library(agni_borrow_options STATIC src/analysis/BorrowPolicy.cpp)
target_include_directories(agni_borrow_options PUBLIC src)
target_link_libraries(agni_borrow_options PUBLIC agni_borrow_options_core PRIVATE agni_platform)
agni_host_core(agni_borrow_options)
target_link_libraries(crux_frontend PUBLIC agni_borrow_options)
target_sources(crux_frontend PRIVATE src/borrow/Places.cpp)
target_sources(crux_frontend PRIVATE src/borrow/LoanSet.cpp)
target_sources(crux_frontend PRIVATE src/borrow/FlowState.cpp)
target_sources(crux_frontend PRIVATE src/borrow/StaticDefs.cpp)
target_sources(crux_frontend PRIVATE src/borrow/Access.cpp src/borrow/ResultPaths.cpp src/borrow/StoreLoans.cpp src/borrow/ReturnLoans.cpp src/borrow/LocalState.cpp src/borrow/LoanRegions.cpp src/borrow/ScopeExit.cpp src/borrow/StoreValues.cpp src/borrow/Moves.cpp src/borrow/Evaluate.cpp src/borrow/EvaluateCalls.cpp src/borrow/EvaluatePlaces.cpp src/borrow/EvaluateIntrinsics.cpp src/borrow/Transfer.cpp src/borrow/BranchJoin.cpp)
target_sources(crux_frontend PRIVATE src/borrow/Replay.cpp)
target_link_libraries(crux_frontend PRIVATE agni_snapshot_format agni_syntax_codec
  agni_cache_hash agni_ast_arena agni_stack)
target_sources(crux_frontend PRIVATE src/cache/snapshot/pointer_lookup.cc src/cache/snapshot/model_writer.cc src/cache/snapshot/ModelWriterTypes.cpp src/cache/snapshot/ModelWriterExprs.cpp src/cache/snapshot/ModelWriterFunctions.cpp src/cache/snapshot/ModelWriterDecls.cpp src/cache/snapshot/model_reader.cc src/cache/snapshot/ModelReaderTypes.cpp src/cache/snapshot/ModelReaderExprs.cpp src/cache/snapshot/ModelReaderFunctions.cpp src/cache/snapshot/ModelReaderDecls.cpp)
target_sources(crux_frontend PRIVATE src/cache/snapshot/package_surface.cc src/cache/snapshot/PackageSurfaceWrite.cpp src/cache/snapshot/PackageSurfaceDeps.cpp src/cache/snapshot/hydrate.cc src/cache/snapshot/HydrateFixups.cpp src/cache/snapshot/HydrateTables.cpp)
target_sources(crux_frontend PRIVATE src/cache/snapshot/manifest.cc src/cache/snapshot/snapshot_store.cc src/cache/snapshot/snapshot_writer.cc src/cache/snapshot/SnapshotWriterDeps.cpp src/cache/snapshot/SnapshotWriterTables.cpp src/cache/snapshot/SnapshotWriterMerge.cpp src/cache/snapshot/package_store.cc)
target_sources(crux_frontend PRIVATE src/model/TypeIdentity.cpp src/model/TypeDisplay.cpp)
target_sources(crux_frontend PRIVATE src/model/TypeEncoding.cpp src/model/TypeDecoding.cpp)
target_sources(crux_frontend PRIVATE src/cache/products.cc src/cache/stat_index.cc src/cache/object_store.cc src/cache/files.cc src/cache/manifest.cc src/cache/input_manifest.cc)
target_sources(crux_frontend PRIVATE src/cache/cgu_keys.cc src/cache/CguKeysContext.cpp src/cache/instance_verdict.cc src/cache/partition_effects.cc src/cache/partition_memo.cc src/cache/surface_dependencies.cc)
target_sources(crux_frontend PRIVATE src/cache/summary_format.cc src/cache/summary_files.cc)
target_sources(crux_frontend PRIVATE src/cache/stdlib_format.cc)
if(WIN32)
  target_link_libraries(crux_frontend PUBLIC advapi32)
endif()
target_link_libraries(crux_frontend PUBLIC agni_abi agni_ir agni_protocol agni_partition_policy agni_diagnostic_options agni_concurrency agni_base agni_platform Threads::Threads crux_blake3)
if(WIN32)
  target_sources(crux_frontend PRIVATE src/windows_sdk.cpp)
endif()
target_sources(crux_frontend PRIVATE src/sema/surface/Describe.cpp src/sema/surface/DescribeTypes.cpp src/sema/surface/DescribeDecls.cpp)
target_sources(crux_frontend PRIVATE src/sema/surface/Dependencies.cpp)
target_sources(crux_frontend PRIVATE src/sema/surface/Hash.cpp)
target_sources(crux_frontend PRIVATE src/sema/Context.cpp src/sema/DeclarationIndex.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/CSymbols.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/Parameters.cpp)
target_sources(crux_frontend PRIVATE src/sema/NameLookup.cpp src/sema/ImportedSymbols.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/Owner.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/Units.cpp src/sema/passes/Prepare.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/Signatures.cpp)
target_sources(crux_frontend PRIVATE src/sema/incremental/BodyCompatibility.cpp)
target_sources(crux_frontend PRIVATE src/diagnostics/ItemPaths.cpp)
target_sources(crux_frontend PRIVATE src/sema/incremental/RecheckRoot.cpp)
target_sources(crux_frontend PRIVATE src/sema/incremental/StageBodies.cpp)
target_sources(crux_frontend PRIVATE src/sema/check/MatchChecking.cpp src/sema/check/InterfaceCoercion.cpp src/sema/check/GenericCalls.cpp src/sema/check/MethodLookup.cpp src/sema/check/ClosuresAndCoercions.cpp src/sema/check/BuiltinsAndPrimitives.cpp src/sema/check/NumericAndSimd.cpp src/sema/check/MetaAndMemory.cpp src/sema/check/OperatorsAndHints.cpp src/sema/check/ArrayAndAsync.cpp src/sema/check/TypeHints.cpp src/sema/check/Interpolation.cpp src/sema/check/ExpressionChecking.cpp src/sema/check/StatementChecking.cpp src/sema/check/ConstantsAndStatics.cpp src/sema/check/TargetIntrinsics.cpp src/sema/check/BodyScheduling.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/ClosureScan.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/ClosureRewrite.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/NumericLiterals.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/IntegerFolding.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/IntrinsicMethods.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/DeclarationRecovery.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/ErrorWraps.cpp)
target_sources(crux_frontend PRIVATE src/ir/DataLayout.cpp src/ir/ArrayPassing.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/NominalLayout.cpp src/sema/types/FrameLayout.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/Layouts.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/AnnotationDeclarations.cpp)
target_sources(crux_frontend PRIVATE src/sema/MemberLookup.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/Aliases.cpp)
target_sources(crux_frontend PRIVATE src/ir/CheckedShape.cpp src/ir/Reflection.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/CRepresentation.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/CSignatures.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/LanguageItems.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/Declare.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/MarkerDeclarations.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/ConformanceDeclarations.cpp)
target_sources(crux_frontend PRIVATE src/model/BodyEffects.cpp src/model/BodySummaries.cpp src/model/StatementQueries.cpp)
target_sources(crux_frontend PRIVATE src/sema/effects/Record.cpp)
target_sources(crux_frontend PRIVATE src/sema/effects/Replay.cpp src/sema/effects/Decode.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/Schedule.cpp
  src/sema/body/Merge.cpp src/sema/body/TaskPlan.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/Materialize.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/WorkerOutcome.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/WaveDiagnostics.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/Facts.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/ResultPositions.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/ArrayStorage.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/BodySignatures.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/StructuralBounds.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/InstanceBorrows.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/ResultShape.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/VoidResult.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/SettleInstances.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/Instantiate.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/ParameterLookup.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/PlainBounds.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/MarkerBounds.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/BoundDiagnostics.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/EnumBacking.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/InterfaceBounds.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/CallableBounds.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/InstanceBounds.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/BorrowedResults.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/ClosureContext.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/ClosureBorrows.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/Exhaustiveness.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/ClosureScope.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/PatternValues.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/MatchIntervals.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/LocalTypes.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/References.cpp)
target_sources(crux_frontend PRIVATE src/sema/Linear.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/LinearUse.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/Destructure.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/Symbols.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/Completion.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/DeclarationOwner.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/EditorLinks.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/Deprecation.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/SelfTypes.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/Bounds.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/TypeLimits.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/ResolveAlias.cpp)
target_sources(crux_frontend PRIVATE src/sema/Visibility.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/LanguageTypes.cpp)
target_sources(crux_frontend PRIVATE src/sema/LookupDiagnostics.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/LayoutQueries.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/Bindings.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/ConstEvaluation.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/LengthFolding.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/ConstArguments.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/TemplateResolution.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/Simd.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/Resolve.cpp)
target_sources(crux_frontend PRIVATE src/sema/InstanceTypes.cpp)
target_sources(crux_frontend PRIVATE src/sema/AssociatedTypes.cpp)
target_sources(crux_frontend PRIVATE src/sema/types/PromisePadding.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/CapabilityPromises.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/VerdictBypass.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/ConcreteCalls.cpp)
target_sources(crux_frontend PRIVATE src/sema/conformance/Targets.cpp)
target_sources(crux_frontend PRIVATE src/sema/conformance/Requirements.cpp)
target_sources(crux_frontend PRIVATE src/sema/conformance/InterfaceResolution.cpp)
target_sources(crux_frontend PRIVATE src/sema/generics/StorePlan.cpp)
target_sources(crux_frontend PRIVATE src/sema/conformance/DefaultMethods.cpp)
target_sources(crux_frontend PRIVATE src/sema/conformance/AssociatedChecks.cpp)
target_sources(crux_frontend PRIVATE src/sema/body/AsyncOperations.cpp)
target_sources(crux_frontend PRIVATE src/sema/conformance/Rules.cpp)
target_sources(crux_frontend PRIVATE src/sema/conformance/AssociatedConstants.cpp)
target_sources(crux_frontend PRIVATE src/sema/conformance/Registration.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/TemplateSignatures.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/LayoutDirectives.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/NominalSignatures.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/InterfaceSignatures.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/ResultBorrows.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/RuntimeSignatures.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/MethodSignatures.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/FunctionSignatures.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/GlobalSignatures.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/SignatureBounds.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/PackedFields.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/MarkerOverrides.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/DistinctTypes.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/TraitValidation.cpp)
target_sources(crux_frontend PRIVATE src/sema/passes/DeferredAssertions.cpp)
target_sources(crux_frontend PRIVATE src/lint/SourceIndex.cpp)
target_sources(crux_frontend PRIVATE src/lint/IntegerBounds.cpp)
target_sources(crux_frontend PRIVATE src/lint/SafetyComments.cpp)
target_sources(crux_frontend PRIVATE src/lint/LocalUses.cpp)
target_sources(crux_frontend PRIVATE src/lint/UnitRules.cpp)
target_sources(crux_frontend PRIVATE src/lint/UnitDeclarations.cpp)
target_sources(crux_frontend PRIVATE src/lint/DeclarationRules.cpp)
target_sources(crux_frontend PRIVATE src/lint/CallableHygiene.cpp)
target_sources(crux_frontend PRIVATE src/lint/StatementChecks.cpp)
target_include_directories(crux_frontend PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(crux_frontend SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_features(crux_frontend PRIVATE cxx_std_23)
set_target_properties(crux_frontend PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(crux_frontend PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
set_source_files_properties(
  src/source/SourceFile.cpp src/source/ShippedStd.cpp src/source/PackageSpelling.cpp
  src/source/FilesystemProbe.cpp src/diagnostics/Report.cpp src/diagnostics/Recovery.cpp
  src/diagnostics/ItemPaths.cpp src/support/Fingerprint.cpp
  src/format/Formatter.cpp src/format/FormatterConfig.cpp
  src/analysis/BodyRecheck.cpp src/analysis/BorrowPass.cpp src/analysis/ModuleAdmission.cpp
  src/borrow/Access.cpp src/borrow/BranchJoin.cpp src/borrow/Cfg.cpp src/borrow/CfgBackward.cpp
  src/borrow/CfgForward.cpp src/borrow/Evaluate.cpp src/borrow/EvaluateCalls.cpp
  src/borrow/EvaluateIntrinsics.cpp src/borrow/EvaluatePlaces.cpp src/borrow/FlowState.cpp
  src/borrow/LoanRegions.cpp src/borrow/LoanSet.cpp src/borrow/LocalState.cpp src/borrow/Moves.cpp
  src/borrow/Pinning.cpp src/borrow/PinningContracts.cpp src/borrow/PinningFlow.cpp
  src/borrow/PlaceIndex.cpp src/borrow/Places.cpp src/borrow/ReceiverViews.cpp src/borrow/Replay.cpp
  src/borrow/ResultPaths.cpp src/borrow/ReturnLoans.cpp src/borrow/Run.cpp src/borrow/ScopeExit.cpp
  src/borrow/Ssa.cpp src/borrow/StaticDefs.cpp src/borrow/StoreLoans.cpp src/borrow/StoreValues.cpp
  src/borrow/Transfer.cpp
  src/model/BodyEffects.cpp src/model/BodySummaries.cpp src/model/StatementQueries.cpp
  src/model/Type.cpp src/model/TypeDecoding.cpp src/model/TypeDisplay.cpp
  src/model/TypeEncoding.cpp src/model/TypeIdentity.cpp src/model/WideConstant.cpp
  src/modules/Discovery.cpp src/modules/EmbeddedInputs.cpp src/modules/Exports.cpp
  src/modules/ImportCandidates.cpp src/modules/ImportWalk.cpp src/modules/OpenUnit.cpp
  src/modules/PackageSpelling.cpp src/modules/Paths.cpp src/modules/Prefetch.cpp
  src/modules/SourcePlan.cpp
  src/syntax/AnnotationParser.cpp src/syntax/Annotations.cpp src/syntax/CallableDeclarations.cpp
  src/syntax/Declarations.cpp src/syntax/Entry.cpp src/syntax/Expressions.cpp src/syntax/Lexer.cpp
  src/syntax/Literals.cpp src/syntax/MatchPatterns.cpp src/syntax/Parser.cpp
  src/syntax/ParserCursor.cpp src/syntax/PathSpans.cpp src/syntax/PrimaryExpressions.cpp
  src/syntax/Selection.cpp src/syntax/Statements.cpp src/syntax/TypeDeclarations.cpp
  src/syntax/Types.cpp
  src/sema/AssociatedTypes.cpp src/sema/Context.cpp src/sema/DeclarationIndex.cpp
  src/sema/GpuLayout.cpp src/sema/ImportedSymbols.cpp src/sema/InstanceTypes.cpp
  src/sema/Linear.cpp src/sema/LookupDiagnostics.cpp src/sema/MemberLookup.cpp
  src/sema/NameLookup.cpp src/sema/Visibility.cpp src/sema/async/AsyncFrame.cpp
  src/sema/async/AsyncLifting.cpp src/sema/async/AsyncQueries.cpp src/sema/body/AsyncOperations.cpp
  src/sema/body/BorrowedResults.cpp src/sema/body/ClosureBorrows.cpp src/sema/body/ClosureContext.cpp
  src/sema/body/ClosureRewrite.cpp src/sema/body/ClosureScan.cpp src/sema/body/ClosureScope.cpp
  src/sema/body/Completion.cpp src/sema/body/DeclarationOwner.cpp src/sema/body/Destructure.cpp
  src/sema/body/EditorLinks.cpp src/sema/body/Exhaustiveness.cpp src/sema/body/IntegerFolding.cpp
  src/sema/body/IntrinsicMethods.cpp src/sema/body/LinearUse.cpp src/sema/body/LocalTypes.cpp
  src/sema/body/MatchIntervals.cpp src/sema/body/Materialize.cpp src/sema/body/Merge.cpp
  src/sema/body/NumericLiterals.cpp src/sema/body/PatternValues.cpp src/sema/body/References.cpp
  src/sema/body/Schedule.cpp src/sema/body/Symbols.cpp src/sema/body/TaskPlan.cpp
  src/sema/body/WaveDiagnostics.cpp src/sema/body/WorkerOutcome.cpp src/sema/capability/FormulaGraph.cpp
  src/sema/capability/InstanceTraits.cpp src/sema/capability/TemplateFormulas.cpp src/sema/check/ArrayAndAsync.cpp
  src/sema/check/BodyScheduling.cpp src/sema/check/BuiltinsAndPrimitives.cpp src/sema/check/ClosuresAndCoercions.cpp
  src/sema/check/ConstantsAndStatics.cpp src/sema/check/ExpressionChecking.cpp src/sema/check/GenericCalls.cpp
  src/sema/check/InterfaceCoercion.cpp src/sema/check/Interpolation.cpp src/sema/check/MatchChecking.cpp
  src/sema/check/MetaAndMemory.cpp src/sema/check/MethodLookup.cpp src/sema/check/NumericAndSimd.cpp
  src/sema/check/OperatorsAndHints.cpp src/sema/check/StatementChecking.cpp src/sema/check/TargetIntrinsics.cpp
  src/sema/check/TypeHints.cpp src/sema/conformance/AssociatedChecks.cpp src/sema/conformance/AssociatedConstants.cpp
  src/sema/conformance/DefaultMethods.cpp src/sema/conformance/InterfaceResolution.cpp src/sema/conformance/Registration.cpp
  src/sema/conformance/Requirements.cpp src/sema/conformance/Rules.cpp src/sema/conformance/Targets.cpp
  src/sema/const_eval/Machine.cpp src/sema/const_eval/MetaEval.cpp src/sema/const_eval/SubsetCheck.cpp
  src/sema/effects/Decode.cpp src/sema/effects/Record.cpp src/sema/effects/Replay.cpp
  src/sema/generics/Bindings.cpp src/sema/generics/BoundDiagnostics.cpp src/sema/generics/Bounds.cpp
  src/sema/generics/CallableBounds.cpp src/sema/generics/ConcreteCalls.cpp src/sema/generics/ConstArguments.cpp
  src/sema/generics/ConstEvaluation.cpp src/sema/generics/InstanceBorrows.cpp src/sema/generics/InstanceBounds.cpp
  src/sema/generics/Instantiate.cpp src/sema/generics/InterfaceBounds.cpp src/sema/generics/MarkerBounds.cpp
  src/sema/generics/Owner.cpp src/sema/generics/ParameterLookup.cpp src/sema/generics/Parameters.cpp
  src/sema/generics/PlainBounds.cpp src/sema/generics/SelfTypes.cpp src/sema/generics/SettleInstances.cpp
  src/sema/generics/StorePlan.cpp src/sema/generics/StructuralBounds.cpp src/sema/generics/VerdictBypass.cpp
  src/sema/incremental/BodyCompatibility.cpp src/sema/incremental/RecheckRoot.cpp src/sema/incremental/StageBodies.cpp
  src/sema/passes/AnnotationDeclarations.cpp src/sema/passes/BodySignatures.cpp src/sema/passes/CSignatures.cpp
  src/sema/passes/CSymbols.cpp src/sema/passes/CapabilityPromises.cpp src/sema/passes/ConformanceDeclarations.cpp
  src/sema/passes/DeclarationRecovery.cpp src/sema/passes/Declare.cpp src/sema/passes/DeferredAssertions.cpp
  src/sema/passes/Deprecation.cpp src/sema/passes/DistinctTypes.cpp src/sema/passes/ErrorWraps.cpp
  src/sema/passes/FunctionSignatures.cpp src/sema/passes/GlobalSignatures.cpp src/sema/passes/InterfaceSignatures.cpp
  src/sema/passes/LanguageItems.cpp src/sema/passes/LayoutDirectives.cpp src/sema/passes/Layouts.cpp
  src/sema/passes/MarkerDeclarations.cpp src/sema/passes/MarkerOverrides.cpp src/sema/passes/MethodSignatures.cpp
  src/sema/passes/NominalSignatures.cpp src/sema/passes/PackedFields.cpp src/sema/passes/Prepare.cpp
  src/sema/passes/ResultBorrows.cpp src/sema/passes/RuntimeSignatures.cpp src/sema/passes/SignatureBounds.cpp
  src/sema/passes/Signatures.cpp src/sema/passes/TemplateSignatures.cpp src/sema/passes/TraitValidation.cpp
  src/sema/passes/Units.cpp src/sema/surface/Dependencies.cpp src/sema/surface/Describe.cpp
  src/sema/surface/DescribeDecls.cpp src/sema/surface/DescribeTypes.cpp src/sema/surface/Hash.cpp
  src/sema/types/Aliases.cpp src/sema/types/ArrayStorage.cpp src/sema/types/CRepresentation.cpp
  src/sema/types/EnumBacking.cpp src/sema/types/Facts.cpp src/sema/types/FrameLayout.cpp
  src/sema/types/LanguageTypes.cpp src/sema/types/LayoutQueries.cpp src/sema/types/LengthFolding.cpp
  src/sema/types/NominalLayout.cpp src/sema/types/PromisePadding.cpp src/sema/types/Resolve.cpp
  src/sema/types/ResolveAlias.cpp src/sema/types/ResultPositions.cpp src/sema/types/ResultShape.cpp
  src/sema/types/Simd.cpp src/sema/types/TemplateResolution.cpp src/sema/types/TypeLimits.cpp
  src/sema/types/VoidResult.cpp
  PROPERTIES COMPILE_OPTIONS "-Wswitch-enum;-Werror")
# The no-op build check (P1c 15, D70): shared by file and project builds, no LLVM (the worker pool lives in
# crux_frontend since P2 b3: the loader prefetches on it).
add_library(crux_noop STATIC src/noop.cpp src/compiler_identity.cpp)
target_link_libraries(crux_noop PUBLIC crux_frontend PRIVATE agni_cache_key)
target_compile_features(crux_noop PRIVATE cxx_std_23)
set_target_properties(crux_noop PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(crux_noop PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
# Lower checked functions into a typed sink. Both native backends and the
# textual IR path share this producer. The editor only needs the frontend.
add_library(agni_lowering STATIC
  src/lowering/FunctionState.cpp
  src/lowering/Types.cpp
  src/lowering/Abi.cpp
  src/lowering/CAbi.cpp
  src/lowering/Expressions.cpp
  src/lowering/Matching.cpp
  src/lowering/NumericOperations.cpp
  src/lowering/PointerAtomics.cpp
  src/lowering/AggregateCreation.cpp
  src/lowering/References.cpp
  src/lowering/Simd.cpp
  src/lowering/MathFast.cpp
  src/lowering/Arch.cpp
  src/lowering/Statements.cpp
  src/lowering/Async.cpp
  src/lowering/TextEmission.cpp
  src/lowering/SourcePaths.cpp
  src/lowering/CallResolution.cpp
  src/lowering/CopyBudget.cpp
  src/lowering/Definitions.cpp
  src/lowering/ModuleEmission.cpp
  src/lowering/DropHelpers.cpp
  src/lowering/CallThunks.cpp
  src/lowering/DebugTypes.cpp
  src/lowering/api/ErrorTraces.cpp)
target_link_libraries(agni_lowering PUBLIC crux_frontend)
target_compile_features(agni_lowering PRIVATE cxx_std_23)
set_target_properties(agni_lowering PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_lowering PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

# The x64 encoder consumes typed lowering directly. It does not inherit the
# LLVM include directory, linker, or dynamically loaded backend.
add_library(agni_fast_x64 STATIC
  src/backend/x64/Abi.cpp
  src/backend/x64/Arithmetic.cpp
  src/backend/x64/Calls.cpp
  src/backend/x64/Casts.cpp
  src/backend/x64/Codeview.cpp
  src/backend/x64/Coff.cpp
  src/backend/x64/Comparisons.cpp
  src/backend/x64/ControlFlow.cpp
  src/backend/x64/Dwarf.cpp
  src/backend/x64/Elf.cpp
  src/backend/x64/EmitX64.cpp
  src/backend/x64/Frame.cpp
  src/backend/x64/Function.cpp
  src/backend/x64/Globals.cpp
  src/backend/x64/Instructions.cpp
  src/backend/x64/Intrinsics.cpp
  src/backend/x64/Memory.cpp
  src/backend/x64/Sink.cpp
  src/backend/x64/ValueTypes.cpp
  src/backend/x64/Values.cpp)
target_link_libraries(agni_fast_x64 PUBLIC crux_frontend agni_lowering)
target_compile_features(agni_fast_x64 PUBLIC cxx_std_23)
set_target_properties(agni_fast_x64 PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_fast_x64 PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

# Native commands, COFF inspection and verified archive reuse. Both compiler
# entry points and the independent native link tests consume the same archive.
add_library(agni_link STATIC
  src/link/Archive.cpp
  src/link/CacheFiles.cpp
  src/link/CoffInspection.cpp
  src/link/DevDeps.cpp
  src/link/DevIndex.cpp
  src/link/DevPartition.cpp
  src/link/DevRetention.cpp
  src/link/LinkOptions.cpp
  src/link/LinkPlan.cpp
  src/link/Metadata.cpp
  src/link/ResponseFile.cpp
  src/link/StdBundle.cpp
  src/link/ThinLto.cpp
  src/link/VendorNotices.cpp
  src/link/WindowsCtor.cpp)
target_link_libraries(agni_link PUBLIC crux_frontend)
target_compile_features(agni_link PUBLIC cxx_std_23)
set_target_properties(agni_link PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_link PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

# LLVM is loaded at run time. The C headers stay private to the backend,
# its consumers in the compiler driver and the focused backend tests.
add_library(agni_llvm STATIC
  src/backend/llvm/Emit.cpp
  src/backend/llvm/LlvmApi.cpp
  src/backend/llvm/LlvmSink.cpp
  src/backend/llvm/Lower.cpp
  src/backend/llvm/ModuleSections.cpp
  src/backend/llvm/Optimization.cpp
  src/backend/llvm/SinkAttributes.cpp
  src/backend/llvm/SinkCalls.cpp
  src/backend/llvm/SinkCheck.cpp
  src/backend/llvm/SinkDebug.cpp
  src/backend/llvm/SinkDiff.cpp
  src/backend/llvm/SinkEntry.cpp
  src/backend/llvm/SinkFunction.cpp
  src/backend/llvm/SinkMemory.cpp
  src/backend/llvm/SinkResources.cpp
  src/backend/llvm/SinkSupport.cpp
  src/backend/llvm/SinkTypes.cpp
  src/backend/llvm/SinkValues.cpp
  src/backend/llvm/TargetPool.cpp
  src/backend/llvm/Targets.cpp
  src/backend/llvm/Warmup.cpp)
target_link_libraries(agni_llvm PUBLIC crux_frontend agni_lowering)
target_include_directories(agni_llvm SYSTEM PRIVATE third_party/llvm/include)
target_compile_features(agni_llvm PUBLIC cxx_std_23)
set_target_properties(agni_llvm PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_llvm PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

# Specialization and placement share the checked model, without linking
# driver orchestration, storage adapters or backend implementations.
add_library(agni_partition STATIC
  src/partition/AsyncInstance.cpp
  src/partition/CloneExpression.cpp
  src/partition/CloneMatch.cpp
  src/partition/CloneStatement.cpp
  src/partition/ClosureDispatch.cpp
  src/partition/CodegenUnits.cpp
  src/partition/ConcreteExpansion.cpp
  src/partition/CreateInstance.cpp
  src/partition/ExpandingGenerics.cpp
  src/partition/FinishExpression.cpp
  src/partition/InstanceOrigins.cpp
  src/partition/InstancePlan.cpp
  src/partition/InstanceQueries.cpp
  src/partition/InstanceRecheck.cpp
  src/partition/InstanceShards.cpp
  src/partition/InstanceVerdict.cpp
  src/partition/Instantiator.cpp
  src/partition/MemoCapture.cpp
  src/partition/MemoClone.cpp
  src/partition/MemoReplay.cpp
  src/partition/MemoTemplate.cpp
  src/partition/MemoWorkers.cpp
  src/partition/MetaFields.cpp
  src/partition/MetaMethods.cpp
  src/partition/MetaResolution.cpp
  src/partition/MethodResolution.cpp
  src/partition/PanicGraph.cpp
  src/partition/ReachEdges.cpp
  src/partition/Reachability.cpp
  src/partition/Substitution.cpp
  src/partition/VerdictContract.cpp
  src/partition/VerdictDependencies.cpp
  src/partition/VerdictInputs.cpp
  src/partition/VerdictLayout.cpp)
target_include_directories(agni_partition PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(agni_partition PUBLIC crux_frontend)
target_compile_features(agni_partition PRIVATE cxx_std_23)
set_target_properties(agni_partition PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_partition PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

# The driver coordinates persisted verdicts, replay and standard artifacts.
add_library(crux_codegen STATIC
  src/cache/stdlib_cache.cc
  src/cache/stdlib_eligibility.cc
  src/cache/stdlib_files.cc
  src/cache/stdlib_objects.cc
  src/cache/stdlib_summaries.cc
  src/cache/summary_reach.cc
  src/driver/instance_verdict.cc
  src/driver/partition_plan.cc
  src/driver/partition_strategy.cc)
target_include_directories(crux_codegen PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(crux_codegen PUBLIC agni_partition crux_frontend crux_noop ${CMAKE_DL_LIBS} PRIVATE agni_cache_key)
target_compile_features(crux_codegen PRIVATE cxx_std_23)
set_target_properties(crux_codegen PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(crux_codegen PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
add_library(agni_markdown STATIC src/doc/markdown/Markdown.cpp)
target_include_directories(agni_markdown PUBLIC src)
agni_host_core(agni_markdown)

# The frontend exposes checked declarations. Documentation consumes those
# declarations and the shared JSON codec without using any editor services.
add_library(agni_doc STATIC
  src/doc/check.cc
  src/doc/doc_comment.cc
  src/doc/editor.cc
  src/doc/html.cc
  src/doc/json.cc
  src/doc/model.cc
)
target_include_directories(agni_doc PUBLIC src)
target_link_libraries(agni_doc PUBLIC agni_markdown crux_frontend agni_protocol)
target_compile_features(agni_doc PRIVATE cxx_std_23)
set_target_properties(agni_doc PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_doc PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

# Compile the compiler once. A private, build-only entry point compiles the
# formatter before it can be linked into the installed project and file tool.
add_library(agni_compiler OBJECT src/driver/file_session.cc src/driver/file_invocation.cc src/driver/daemon_request.cc src/driver/request_scope.cc src/driver/file_export.cc src/driver/file_request.cc src/driver/file_plan.cc src/driver/build_identity.cc src/driver/information.cc src/driver/link_demands.cc src/driver/link_staging.cc src/driver/output_guard.cc src/driver/identity_record.cc src/driver/link_publication.cc src/driver/native_command.cc src/driver/link_inputs.cc src/driver/shared_dependencies.cc src/driver/link_runtime.cc src/driver/input_publication.cc src/driver/build_metadata.cc src/driver/artifact_publication.cc src/driver/artifact_validation.cc src/driver/cache_state.cc src/driver/emit_batch.cc src/driver/emit_unit.cc src/driver/ir_fault_plan.cc src/driver/partition_inputs.cc src/driver/checked_actions.cc src/driver/file_check.cc src/driver/module_load.cc src/driver/summary_plan.cc src/driver/coff_cache.cc src/driver/snapshot_plan.cc src/driver/warm_store.cc src/driver/warm_recheck.cc src/driver/pinning_report.cc src/driver/llvm_session.cc src/driver/object_build.cc src/driver/output_plan.cc src/driver/dependencies.cc src/driver/noop_probe.cc src/driver/file_attempt.cc src/cli/cli_help.cc src/verify_incremental.cpp)
target_sources(agni_compiler PRIVATE src/driver/panic_gate.cc src/driver/layout_report.cc)
target_include_directories(agni_compiler SYSTEM PRIVATE third_party/llvm/include)
target_link_libraries(agni_compiler PUBLIC agni_count agni_doc crux_frontend crux_codegen agni_lowering agni_llvm agni_fast_x64 agni_link crux_runtime PRIVATE agni_cache_key)
target_compile_features(agni_compiler PRIVATE cxx_std_23)
set_target_properties(agni_compiler PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_compiler PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
# Both entry points support SDK-free model export. The frontend and
# generic compiler objects have no dependency on the concrete provider.
add_library(agni_veyl_export STATIC src/integrations/veyl/model_export.cc)
target_link_libraries(agni_veyl_export PUBLIC crux_frontend)
target_include_directories(agni_veyl_export SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_features(agni_veyl_export PRIVATE cxx_std_23)
set_target_properties(agni_veyl_export PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_veyl_export PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
add_executable(agni_bootstrap src/cli/bootstrap_main.cc)
target_link_libraries(agni_bootstrap PRIVATE agni_compiler agni_veyl_export)
target_compile_features(agni_bootstrap PRIVATE cxx_std_23)
set_target_properties(agni_bootstrap PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_bootstrap PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
