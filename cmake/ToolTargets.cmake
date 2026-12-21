# Project commands and the generated formatter are installed-tool concerns.
add_library(crux_tool STATIC src/c_source.cpp src/upgrade.cpp src/format/FormatCommand.cpp)

# Package resolution needs manifest adapters, with no formatter generation,
# editor navigation or code generation in its build closure.
add_library(agni_package STATIC
  src/git_source.cpp
  src/package/git/Process.cpp
  src/package/git/SemVer.cpp
  src/package/git/Validation.cpp
  src/registry_source.cpp
  src/package/registry/Auth.cpp
  src/package/registry/Fetch.cpp
  src/package/registry/GzipCodec.cpp
  src/package/registry/HttpClient.cpp
  src/package/registry/Publish.cpp
  src/package/registry/TarArchive.cpp
  src/package/ManifestSection.cpp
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
target_link_libraries(agni_veyl_cache PUBLIC crux_frontend)
target_compile_features(agni_veyl_cache PRIVATE cxx_std_23)
set_target_properties(agni_veyl_cache PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_veyl_cache PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
add_library(agni_veyl_navigation OBJECT src/integrations/veyl/Navigation.cpp)
target_link_libraries(agni_veyl_navigation PUBLIC agni_veyl_cache crux_frontend)
target_compile_features(agni_veyl_navigation PRIVATE cxx_std_23)
set_target_properties(agni_veyl_navigation PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_veyl_navigation PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
target_include_directories(agni_package SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_features(agni_package PRIVATE cxx_std_23)
set_target_properties(agni_package PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_package PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
target_link_libraries(agni_package PUBLIC crux_frontend PRIVATE crux_noop agni_veyl_cache agni_cache_key)
if(WIN32)
  target_link_libraries(agni_package PUBLIC ws2_32 shell32 bcrypt advapi32)
endif()

# The editor uses the checked program, package resolver and published Veyl
# navigation records. No code generation, deployment or SDK is needed.
add_library(agni_lsp STATIC
  src/lsp/diagnostics.cc
  src/lsp/docs.cc
  src/lsp/documents.cc
  src/lsp/DocumentAnalysis.cpp
  src/lsp/DocumentCache.cpp
  src/lsp/features_actions.cc
  src/lsp/ActionsAnalysis.cpp
  src/lsp/ActionsQuickFix.cpp
  src/lsp/ActionsRefactor.cpp
  src/lsp/features_builtins.cc
  src/lsp/features_completion.cc
  src/lsp/CompletionProbes.cpp
  src/lsp/CompletionSlots.cpp
  src/lsp/CompletionCandidates.cpp
  src/lsp/features_format.cc
  src/lsp/features_hierarchy.cc
  src/lsp/features_hints.cc
  src/lsp/features_navigation.cc
  src/lsp/NavigationConformance.cpp
  src/lsp/NavigationGenerics.cpp
  src/lsp/NavigationOwnership.cpp
  src/lsp/NavigationSites.cpp
  src/lsp/features_rename.cc
  src/lsp/features_signature.cc
  src/lsp/features_structure.cc
  src/lsp/features_symbols.cc
  src/lsp/features_systems.cc
  src/lsp/features_tokens.cc
  src/lsp/features_workspace.cc
  src/lsp/internal/formatter.cc
  src/lsp/internal/project_context.cc
  src/lsp/interval_index.cc
  src/lsp/positions.cc
  src/lsp/protocol.cc
  src/lsp/server.cc
  src/lsp/text_scan.cc
  src/lsp/transport.cc
  src/lsp/worker.cc
  src/lsp/workspace.cc
)
target_link_libraries(agni_lsp PUBLIC agni_doc agni_package PRIVATE agni_veyl_navigation)
target_compile_features(agni_lsp PRIVATE cxx_std_23)
set_target_properties(agni_lsp PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_lsp PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

target_link_libraries(crux_tool PUBLIC agni_lsp agni_package)
add_dependencies(crux_tool agni_formatter_objects)
target_include_directories(crux_tool PRIVATE "${AGNI_FMT_DIR}")
target_link_libraries(crux_tool PUBLIC crux_frontend crux_noop crux_codegen agni_formatter)
if(WIN32)
  target_link_libraries(crux_tool PUBLIC ws2_32 shell32)
endif()
target_include_directories(crux_tool SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_features(crux_tool PRIVATE cxx_std_23)
set_target_properties(crux_tool PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(crux_tool PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
set_source_files_properties(
  src/format/FormatCommand.cpp
  src/ffi/bind_c/BindC.cpp
  src/ffi/bind_c/Cache.cpp
  src/ffi/bind_c/Generator.cpp
  src/ffi/bind_c/GeneratorCom.cpp
  src/ffi/bind_c/GeneratorDecls.cpp
  src/ffi/bind_c/GeneratorMacros.cpp
  src/ffi/bind_c/GeneratorTypes.cpp
  src/ffi/bind_c/Libclang.cpp
  src/ffi/bind_c/Manifest.cpp
  src/ffi/bind_c/Options.cpp
  src/ffi/bind_c/Overlay.cpp
  src/ffi/bind_c/Watchdog.cpp
  PROPERTIES COMPILE_OPTIONS "-Wswitch-enum;-Werror")
add_library(agni_veyl_symbols STATIC src/integrations/veyl/SymbolIndex.cpp)
target_link_libraries(agni_veyl_symbols PUBLIC crux_frontend)
target_compile_features(agni_veyl_symbols PRIVATE cxx_std_23)
set_target_properties(agni_veyl_symbols PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_veyl_symbols PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
add_library(agni_veyl_project OBJECT src/integrations/veyl/ProjectBuild.cpp src/integrations/veyl/Deployment.cpp)
target_link_libraries(agni_veyl_project PUBLIC agni_veyl_symbols agni_veyl_cache crux_frontend)
target_include_directories(agni_veyl_project SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_features(agni_veyl_project PRIVATE cxx_std_23)
set_target_properties(agni_veyl_project PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_veyl_project PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
# Route and request parsing stay independent of compiler and integration libraries.
add_library(agni_cli_route STATIC src/cli/command_route.cc src/cli/project_request.cc)
target_include_directories(agni_cli_route PUBLIC src)
target_compile_features(agni_cli_route PRIVATE cxx_std_23)
set_target_properties(agni_cli_route PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni_cli_route PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)
add_executable(agni src/cli/main.cc src/cli/daemon_command.cc src/cli/symbolize_command.cc
  src/cli/relay.cc src/cli/project_options.cc src/cli/project_report.cc
  src/cli/compiler_inputs.cc src/cli/clean_command.cc src/cli/fix_command.cc
  src/cli/program_run.cc
  src/cli/product_publication.cc
  src/cli/compiler_transport.cc
  src/cli/project_build.cc
  src/cli/package_command.cc
  src/cli/unit_test_runner.cc
  src/cli/bench_runner.cc
  src/cli/test_inputs.cc
  src/cli/test_bundle.cc
  src/cli/test_command.cc
  src/cli/manifest_bindings.cc
  src/cli/c_interop.cc
  src/cli/doc_command.cc
  src/cli/project_plan.cc
  src/cli/project_command.cc
  src/cli/terminal_menu.cc src/cli/symbolize_support.cc src/ffi/bind_c/BindC.cpp src/ffi/bind_c/Libclang.cpp src/ffi/bind_c/Manifest.cpp src/ffi/bind_c/Overlay.cpp src/ffi/bind_c/Options.cpp src/ffi/bind_c/Watchdog.cpp src/ffi/bind_c/Cache.cpp src/ffi/bind_c/Generator.cpp src/ffi/bind_c/GeneratorMacros.cpp src/ffi/bind_c/GeneratorTypes.cpp src/ffi/bind_c/GeneratorDecls.cpp src/ffi/bind_c/GeneratorCom.cpp)
target_link_libraries(agni PRIVATE agni_count agni_cache_key crux_tool agni_compiler agni_veyl_export agni_veyl_project agni_cli_route)
target_include_directories(agni SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_features(agni PRIVATE cxx_std_23)
set_target_properties(agni PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(agni PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Wconversion -Wshadow)

if(WIN32)
  # Every executable that runs frontend code reserves main_thread_stack_size (src/stack.hpp,
  # 8 MiB; the Windows default is 1 MiB): the depth guards of a thread not started by
  # run_on_frontend_stack (test drivers, fuzz harnesses, the thread-start fallback) assume it.
  target_link_options(crux_frontend INTERFACE "LINKER:/STACK:8388608")
  foreach(tool IN ITEMS agni agni_bootstrap)
    target_link_options(${tool} PRIVATE "LINKER:/MANIFEST:EMBED"
      "LINKER:/INCLUDE:crux_compiler_identity"
      "LINKER:/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/cruxc.manifest")
    set_property(TARGET ${tool} APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/cruxc.manifest")
  endforeach()
  execute_process(COMMAND "${AGNI_CLANG}" --print-runtime-dir OUTPUT_VARIABLE CLANG_RUNTIME_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
  find_library(CRUX_BUILTINS NAMES clang_rt.builtins-x86_64 HINTS "${CLANG_RUNTIME_DIR}" "${CLANG_RUNTIME_DIR}/../windows" REQUIRED NO_DEFAULT_PATH)
  target_link_libraries(crux_frontend PUBLIC "${CRUX_BUILTINS}")
endif()
