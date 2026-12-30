# The panic runtime (runtime/panic.c), precompiled per optimization x resource tracing for the
# host target and embedded in agni, so builds need neither a runtime compile nor C headers.
# Built via the parameterized recipe in cmake/RuntimeRecipe.cmake with the pinned clang; never
# the compiler's own (sanitizer / fuzz) flags.
include(cmake/RuntimeRecipe.cmake)
set(AGNI_RUNTIME_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/runtime")
set(AGNI_RUNTIME_INC "${CMAKE_CURRENT_BINARY_DIR}/generated/runtime_objects.inc")
set(AGNI_RUNTIME_INPUTS "")
set(AGNI_RUNTIME_INCLUDES "")
set(AGNI_RUNTIME_VARIANTS "")
set(AGNI_ASAN_OPTIONS_H "")
if(AGNI_RUNTIME_TRIPLE)
  set(agni_recipe_includes "")
  set(agni_recipe_options "")
  if(WIN32)
    set(agni_recipe_includes ${AGNI_HOST_INCLUDE})
    foreach(path IN LISTS AGNI_HOST_INCLUDE)
      if(path)
        list(APPEND AGNI_RUNTIME_INCLUDES -isystem "${path}")
      endif()
    endforeach()
  else()
    list(APPEND agni_recipe_options PIC)
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND agni_recipe_options INCLUDE_TSAN)
  endif()
  if(AGNI_DEV_MINIMAL_RUNTIME)
    list(APPEND agni_recipe_options MINIMAL_DEV)
  endif()
  string(REGEX MATCH "^[0-9]+" agni_runtime_llvm_major "${AGNI_LLVM_VERSION}")
  find_program(AGNI_LLVM_AR NAMES "llvm-ar-${agni_runtime_llvm_major}" llvm-ar HINTS "${AGNI_LLVM_CLANG_DIR}" REQUIRED)
  find_program(AGNI_LLVM_NM NAMES "llvm-nm-${agni_runtime_llvm_major}" llvm-nm HINTS "${AGNI_LLVM_CLANG_DIR}")
  agni_build_target_runtime(
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_DIR "${AGNI_RUNTIME_DIR}"
    TRIPLE "${AGNI_RUNTIME_TRIPLE}"
    CLANG "${AGNI_CLANG}"
    AR "${AGNI_LLVM_AR}"
    SYMBOLIZER "${AGNI_LLVM_SYMBOLIZER}"
    TARGET_INCLUDES ${agni_recipe_includes}
    ${agni_recipe_options}
    OUT_OBJECTS_VAR AGNI_RUNTIME_OBJECTS
    OUT_FILES_VAR AGNI_RUNTIME_OBJECT_FILES
    OUT_INPUTS_VAR agni_recipe_inputs
    OUT_ARCHIVE_VAR AGNI_INT128_ARCHIVE
    OUT_ASAN_OPTIONS_H_VAR AGNI_ASAN_OPTIONS_H
    OUT_VARIANTS_VAR AGNI_RUNTIME_VARIANTS)
  list(APPEND AGNI_RUNTIME_INPUTS ${agni_recipe_inputs})
  add_custom_command(
    OUTPUT "${AGNI_RUNTIME_INC}"
    COMMAND "${CMAKE_COMMAND}" "-DOUTPUT=${AGNI_RUNTIME_INC}" "-DTRIPLE=${AGNI_RUNTIME_TRIPLE}"
            ${AGNI_RUNTIME_OBJECTS} -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_runtime.cmake"
    DEPENDS ${AGNI_RUNTIME_OBJECT_FILES} "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_runtime.cmake"
    COMMENT "Embedding the panic runtime objects"
    VERBATIM)
else()
  file(WRITE "${AGNI_RUNTIME_INC}" "// No native backend on this host: no embedded runtime.\n")
endif()
# H1.3b: the natvis views every Windows debug link embeds in its PDB (D500).
set(AGNI_NATVIS_INC "${CMAKE_CURRENT_BINARY_DIR}/generated/natvis.inc")
set(AGNI_NATVIS_INPUT "${CMAKE_CURRENT_SOURCE_DIR}/runtime/debug/agni.natvis")
list(APPEND AGNI_RUNTIME_INPUTS "${AGNI_NATVIS_INPUT}")
add_custom_command(
  OUTPUT "${AGNI_NATVIS_INC}"
  COMMAND "${CMAKE_COMMAND}" "-DINPUT=${AGNI_NATVIS_INPUT}"
          "-DOUTPUT=${AGNI_NATVIS_INC}" -DNAME=natvis_text -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_text.cmake"
  DEPENDS "${AGNI_NATVIS_INPUT}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_text.cmake"
  COMMENT "Embedding agni.natvis"
  VERBATIM)
add_library(agni_runtime STATIC src/RuntimeEmbed.cpp "${AGNI_RUNTIME_INC}" "${AGNI_NATVIS_INC}")
target_include_directories(agni_runtime PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/generated")
agni_host_core(agni_runtime)
