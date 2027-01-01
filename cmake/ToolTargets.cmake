# Project commands and the generated formatter are installed-tool concerns.
add_library(agni_tool STATIC src/CSource.cpp src/Upgrade.cpp src/format/FormatCommand.cpp)

# Package resolution needs manifest adapters, with no formatter generation,
# editor navigation or code generation in its build closure.
add_library(agni_package STATIC
  src/GitSource.cpp
  src/package/git/Process.cpp
  src/package/git/SemVer.cpp
  src/package/git/Validation.cpp
  src/RegistrySource.cpp
  src/package/registry/Auth.cpp
  src/package/registry/Fetch.cpp
  src/package/registry/GzipCodec.cpp
  src/package/registry/HttpClient.cpp
  src/package/registry/NativeHttp.cpp
  src/package/registry/Publish.cpp
  src/package/registry/TarArchive.cpp
  src/package/ManifestSection.cpp
  src/package/AccessPolicy.cpp
  src/package/Add.cpp
  src/package/CImportTable.cpp
  src/package/CImports.cpp
  src/package/CInteropTable.cpp
  src/package/CSourceLock.cpp
  src/package/CSourceTable.cpp
  src/package/CoffRuntime.cpp
  src/package/Diagnostic.cpp
  src/package/Document.cpp
  src/package/Features.cpp
  src/package/GraphChecks.cpp
  src/package/LinkInputs.cpp
  src/package/LockFormat.cpp
  src/package/LockWriter.cpp
  src/package/Manifest.cpp
  src/package/ManifestPathOptions.cpp
  src/package/Paths.cpp
  src/package/Pins.cpp
  src/package/Resolve.cpp
  src/package/ResolveFresh.cpp
  src/package/ResolveLocked.cpp
  src/package/SourceWalk.cpp
  src/package/Workspace.cpp
)
# Project and editor consumers read settings and published revisions only.
# Keep process execution, generation and deployment in the installed tool.
add_library(agni_veyl_cache OBJECT src/integrations/veyl/Manifest.cpp src/integrations/veyl/Cache.cpp)
target_include_directories(agni_veyl_cache SYSTEM PRIVATE third_party/tomlplusplus)
target_link_libraries(agni_veyl_cache PUBLIC agni_frontend)
agni_host_core(agni_veyl_cache)
add_library(agni_veyl_navigation OBJECT src/integrations/veyl/Navigation.cpp)
target_link_libraries(agni_veyl_navigation PUBLIC agni_veyl_cache agni_frontend)
agni_host_core(agni_veyl_navigation)
target_include_directories(agni_package SYSTEM PRIVATE third_party/tomlplusplus)
agni_host_core(agni_package)
target_link_libraries(agni_package PUBLIC agni_frontend PRIVATE agni_noop agni_veyl_cache agni_cache_key)
if(WIN32)
  target_link_libraries(agni_package PUBLIC ws2_32 shell32 bcrypt advapi32 winhttp)
endif()

# The editor uses the checked program, package resolver and published Veyl
# navigation records. No code generation, deployment or SDK is needed.
add_library(agni_lsp STATIC
  src/lsp/Diagnostics.cpp
  src/lsp/Docs.cpp
  src/lsp/Documents.cpp
  src/lsp/DocumentAnalysis.cpp
  src/lsp/DocumentCache.cpp
  src/lsp/FeaturesActions.cpp
  src/lsp/ActionsAnalysis.cpp
  src/lsp/ActionsQuickFix.cpp
  src/lsp/ActionsRefactor.cpp
  src/lsp/FeaturesBuiltins.cpp
  src/lsp/FeaturesCompletion.cpp
  src/lsp/CompletionProbes.cpp
  src/lsp/CompletionSlots.cpp
  src/lsp/CompletionCandidates.cpp
  src/lsp/FeaturesFormat.cpp
  src/lsp/FeaturesHierarchy.cpp
  src/lsp/FeaturesTypeHierarchy.cpp
  src/lsp/FeaturesCodeLens.cpp
  src/lsp/FeaturesHints.cpp
  src/lsp/FeaturesNavigation.cpp
  src/lsp/NavigationConformance.cpp
  src/lsp/NavigationGenerics.cpp
  src/lsp/NavigationOwnership.cpp
  src/lsp/NavigationSites.cpp
  src/lsp/FeaturesRename.cpp
  src/lsp/FeaturesSignature.cpp
  src/lsp/FeaturesStructure.cpp
  src/lsp/FeaturesSymbols.cpp
  src/lsp/FeaturesSystems.cpp
  src/lsp/FeaturesTokens.cpp
  src/lsp/FeaturesWorkspace.cpp
  src/lsp/internal/Formatter.cpp
  src/lsp/internal/ProjectContext.cpp
  src/lsp/IntervalIndex.cpp
  src/lsp/Positions.cpp
  src/lsp/Protocol.cpp
  src/lsp/Server.cpp
  src/lsp/TextScan.cpp
  src/lsp/Transport.cpp
  src/lsp/Worker.cpp
  src/lsp/Workspace.cpp
  src/lsp/WorkspaceCache.cpp
  src/lsp/WorkspaceEdit.cpp
  src/lsp/storage/CheckedDependencies.cpp
  src/lsp/storage/IndexStorage.cpp
)
target_link_libraries(agni_lsp PUBLIC agni_doc agni_package PRIVATE agni_veyl_navigation agni_cache_key)
agni_host_core(agni_lsp)

target_link_libraries(agni_tool PUBLIC agni_lsp agni_package)
add_dependencies(agni_tool agni_formatter_objects)
target_include_directories(agni_tool PRIVATE "${AGNI_FMT_DIR}")
target_link_libraries(agni_tool PUBLIC agni_frontend agni_noop agni_codegen agni_toolchain agni_formatter)
if(WIN32)
  target_link_libraries(agni_tool PUBLIC ws2_32 shell32)
endif()
target_include_directories(agni_tool SYSTEM PRIVATE third_party/tomlplusplus)
agni_host_core(agni_tool)
add_library(agni_veyl_symbols STATIC src/integrations/veyl/SymbolIndex.cpp)
target_link_libraries(agni_veyl_symbols PUBLIC agni_frontend)
agni_host_core(agni_veyl_symbols)
add_library(agni_veyl_project OBJECT src/integrations/veyl/ProjectBuild.cpp src/integrations/veyl/Deployment.cpp)
target_link_libraries(agni_veyl_project PUBLIC agni_veyl_symbols agni_veyl_cache agni_frontend)
target_include_directories(agni_veyl_project SYSTEM PRIVATE third_party/tomlplusplus)
agni_host_core(agni_veyl_project)
# Offline agent guidance, packaged examples and structured diagnostic explanations.
add_library(agni_query STATIC
  src/query/QueryJson.cpp
  src/query/LanguageSelect.cpp
  src/query/Bundle.cpp
  src/query/GuideCommand.cpp
  src/query/ExamplesCommand.cpp
  src/query/ExplainJson.cpp
  src/query/SymbolModel.cpp
  src/query/SymbolExtract.cpp
  src/query/SymbolSearch.cpp
  src/query/ApiCommand.cpp
  src/query/SearchCommand.cpp
  src/query/ProjectQuery.cpp
  src/query/ContextCommand.cpp
)
target_link_libraries(agni_query PUBLIC agni_doc agni_package agni_frontend)
target_include_directories(agni_query SYSTEM PRIVATE third_party/tomlplusplus)
agni_host_core(agni_query)
# Route and request parsing stay independent of compiler and integration libraries.
add_library(agni_cli_route STATIC src/cli/CommandRoute.cpp src/cli/ProjectRequest.cpp)
target_include_directories(agni_cli_route PUBLIC src)
agni_host_core(agni_cli_route)
add_executable(agni src/cli/Main.cpp src/cli/DaemonCommand.cpp src/cli/SymbolizeCommand.cpp
  src/cli/Relay.cpp src/cli/ProjectOptions.cpp src/cli/ProjectReport.cpp
  src/cli/CompilerInputs.cpp src/cli/CleanCommand.cpp src/cli/FixCommand.cpp
  src/cli/ProgramRun.cpp
  src/cli/ProductPublication.cpp
  src/cli/CompilerTransport.cpp
  src/cli/ProjectBuild.cpp
  src/cli/PackageCommand.cpp
  src/cli/UnitTestRunner.cpp
  src/cli/BenchRunner.cpp
  src/cli/TestInputs.cpp
  src/cli/TestBundle.cpp
  src/cli/TestImpact.cpp
  src/cli/TestCommand.cpp
  src/cli/CoverageReport.cpp
  src/cli/InspectCommand.cpp
  src/cli/AuditCommand.cpp
  src/cli/DebugProbeCommand.cpp
  src/cli/ManifestBindings.cpp
  src/cli/CInterop.cpp
  src/cli/DocCommand.cpp
  src/cli/ProjectPlan.cpp
  src/cli/ProjectCommand.cpp
  src/cli/TerminalMenu.cpp src/cli/SymbolizeSupport.cpp src/ffi/bind_c/BindC.cpp src/ffi/bind_c/Libclang.cpp src/ffi/bind_c/Manifest.cpp src/ffi/bind_c/Overlay.cpp src/ffi/bind_c/Options.cpp src/ffi/bind_c/Watchdog.cpp src/ffi/bind_c/Cache.cpp src/ffi/bind_c/Generator.cpp src/ffi/bind_c/GeneratorMacros.cpp src/ffi/bind_c/GeneratorTypes.cpp src/ffi/bind_c/GeneratorDecls.cpp src/ffi/bind_c/GeneratorCom.cpp)
target_link_libraries(agni PRIVATE agni_count agni_cache_key agni_tool agni_compiler agni_toolchain agni_veyl_export agni_veyl_project agni_cli_route agni_query)
target_include_directories(agni SYSTEM PRIVATE third_party/tomlplusplus)
agni_host_core(agni)

if(WIN32)
  # Every executable that runs frontend code reserves main_thread_stack_size (src/Stack.hpp,
  # 8 MiB; the Windows default is 1 MiB): the depth guards of a thread not started by
  # run_on_frontend_stack (test drivers, fuzz harnesses, the thread-start fallback) assume it.
  target_link_options(agni_frontend INTERFACE "LINKER:/STACK:8388608")
  foreach(tool IN ITEMS agni agni_bootstrap)
    target_link_options(${tool} PRIVATE "LINKER:/MANIFEST:EMBED"
      "LINKER:/INCLUDE:agni_compiler_identity"
      "LINKER:/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/agni.manifest")
    set_property(TARGET ${tool} APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/agni.manifest")
  endforeach()
  execute_process(COMMAND "${AGNI_CLANG}" --print-runtime-dir OUTPUT_VARIABLE CLANG_RUNTIME_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
  find_library(AGNI_BUILTINS NAMES clang_rt.builtins-x86_64 HINTS "${CLANG_RUNTIME_DIR}" "${CLANG_RUNTIME_DIR}/../windows" REQUIRED NO_DEFAULT_PATH)
  target_link_libraries(agni_frontend PUBLIC "${AGNI_BUILTINS}")
endif()
