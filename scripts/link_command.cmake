# Configure-time native link command (docs/history.md#fast-builds "Runtime + link").
# Agni spawns the linker directly instead of the clang driver: the driver's own `-###` line
# for a placeholder link is captured once here, so the library list, CRT objects and search
# paths are exactly what the driver would pass. At build time Agni replaces the placeholder
# input with its objects and the placeholder output with the staged executable.
#
# Sets AGNI_RUNTIME_TRIPLE (empty: no native backend on this host), AGNI_LINKER and
# AGNI_LINK_ARGUMENTS_CXX (C++ initializer text for src/config.hpp.in).
set(AGNI_RUNTIME_TRIPLE "")
set(AGNI_LINKER "")
set(AGNI_LINK_ARGUMENTS_CXX "")
set(AGNI_HAS_HOST_LIB 0)
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" agni_host_processor)
if(NOT agni_host_processor MATCHES "^(amd64|x86_64)$")
  message(STATUS "No native Crux backend for ${CMAKE_SYSTEM_PROCESSOR}; check-only compiler")
  return()
endif()
set(agni_link_input "agni-link-input.o")
if(WIN32)
  set(AGNI_RUNTIME_TRIPLE "x86_64-pc-windows-msvc")
  set(agni_link_output "agni-link-output.exe")
  # 8 MiB main stack, the Linux/macOS default: values up to the 1 MiB storage limit live in
  # frames. Overflow still faults on the guard page (__chkstk probes).
  # Vendored C step 6c (D-C39): dead sections out, also in /DEBUG builds. An explicit /OPT:REF
  # overrides the /OPT:NOREF that /DEBUG implies, and lld-link turns ICF on with it; /OPT:ICF
  # states that, so the line no longer depends on the implied default.
  set(agni_link_flags -fuse-ld=lld "-Wl,/OPT:REF" "-Wl,/OPT:ICF" "-Wl,/STACK:8388608"
      "-Wl,/Brepro")
  foreach(path IN LISTS AGNI_HOST_LIB)
    if(path)
      list(APPEND agni_link_flags "-L${path}")
      set(AGNI_HAS_HOST_LIB 1)
    endif()
  endforeach()
  # LIB set: the driver adds no SDK paths of its own (lld-link would read LIB); the -L list
  # above names them explicitly, so Agni started outside a vcvars shell links the same.
  set(agni_link_environment "LIB=${AGNI_HOST_LIB}")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(AGNI_RUNTIME_TRIPLE "x86_64-unknown-linux-gnu")
  set(agni_link_output "agni-link-output")
  set(agni_link_flags "-Wl,--gc-sections")
  if(AGNI_SELECTED_LLD)
    # D-C39: safe ICF (ld.lld only) folds just the sections the objects' address-significance
    # tables say are never compared by address (Crux objects carry none yet: never folded).
    list(APPEND agni_link_flags "--ld-path=${AGNI_SELECTED_LLD}" "-Wl,--icf=safe")
  endif()
  set(agni_link_environment "AGNI_LINK_CAPTURE=1")
else()
  message(STATUS "No native Crux backend for ${CMAKE_SYSTEM_NAME}; check-only compiler")
  return()
endif()
set(agni_capture_dir "${CMAKE_CURRENT_BINARY_DIR}/link-capture")
file(MAKE_DIRECTORY "${agni_capture_dir}")
file(TOUCH "${agni_capture_dir}/${agni_link_input}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "${agni_link_environment}"
          "${AGNI_CLANG}" "-###" -target "${AGNI_RUNTIME_TRIPLE}" ${agni_link_flags}
          "${agni_link_input}" -o "${agni_link_output}"
  WORKING_DIRECTORY "${agni_capture_dir}"
  OUTPUT_VARIABLE agni_capture_out ERROR_VARIABLE agni_capture_err RESULT_VARIABLE agni_capture_result)
if(NOT agni_capture_result EQUAL 0)
  message(FATAL_ERROR "clang -### link capture failed: ${agni_capture_err}")
endif()
string(REPLACE "\r" "" agni_capture_text "${agni_capture_out}\n${agni_capture_err}")
string(REPLACE ";" "<semicolon>" agni_capture_text "${agni_capture_text}")
string(REPLACE "\n" ";" agni_capture_lines "${agni_capture_text}")
set(agni_link_line "")
foreach(line IN LISTS agni_capture_lines)
  if(line MATCHES "\"${agni_link_input}\"")
    if(agni_link_line)
      message(FATAL_ERROR "clang -### printed more than one link line:\n${agni_capture_err}")
    endif()
    set(agni_link_line "${line}")
  endif()
endforeach()
if(NOT agni_link_line)
  message(FATAL_ERROR "clang -### printed no link line:\n${agni_capture_err}")
endif()
if(agni_link_line MATCHES "<semicolon>")
  message(FATAL_ERROR "link line contains ';' (unsupported in a configured path):\n${agni_link_line}")
endif()
string(REGEX MATCHALL "\"([^\"\\\\]|\\\\.)*\"" agni_link_tokens "${agni_link_line}")
set(agni_link_arguments "")
set(agni_inputs 0)
set(agni_outputs 0)
set(agni_first TRUE)
foreach(token IN LISTS agni_link_tokens)
  string(REGEX REPLACE "^\"(.*)\"$" "\\1" token "${token}")
  # clang -### escapes `"`, `\` and `$` (llvm::sys::printArg) with a backslash: drop each one.
  string(REGEX REPLACE "\\\\(.)" "\\1" token "${token}")
  if(agni_first)
    set(agni_first FALSE)
    file(TO_CMAKE_PATH "${token}" AGNI_LINKER)
    if(WIN32 AND NOT AGNI_LINKER MATCHES "\\.[Ee][Xx][Ee]$")
      string(APPEND AGNI_LINKER ".exe")
    endif()
    continue()
  endif()
  # Search paths must not depend on the build's working directory.
  if(token MATCHES "^[-/][Ll][Ii][Bb][Pp][Aa][Tt][Hh]:(.*)$")
    if(NOT IS_ABSOLUTE "${CMAKE_MATCH_1}")
      message(STATUS "Link capture: dropped relative ${token}")
      continue()
    endif()
  endif()
  if(token STREQUAL agni_link_input)
    math(EXPR agni_inputs "${agni_inputs} + 1")
  endif()
  if(token MATCHES "${agni_link_output}$")
    math(EXPR agni_outputs "${agni_outputs} + 1")
  endif()
  string(APPEND AGNI_LINK_ARGUMENTS_CXX "R\"crux(${token})crux\", ")
endforeach()
if(NOT agni_inputs EQUAL 1 OR NOT agni_outputs EQUAL 1)
  message(FATAL_ERROR "link capture: expected one input and one output placeholder:\n${agni_link_line}")
endif()
# H1.5 (D82, D510): each sanitizer set's driver line (`-fsanitize=<set>`), kept as the arguments
# it adds to the plain line, in the driver's order, appended by Agni for `--sanitize=<set>`.
# Windows: runtime import libs + thunks; `-debug` / `-incremental:no` are dropped (Agni's --debug
# level owns /DEBUG); the ASan DLL path is the import lib's directory, absolute: Agni copies it
# beside the output. Linux (slice 5b, D512): the static runtime archives (--whole-archive), the
# --dynamic-list and the runtime's libraries, all absolute, nothing copied. A token the plain
# line already holds is dropped (`--no-as-needed`: the plain line ends in that state, so the
# appended libs see it too). Slice 5d (D516): `fuzzer` adds libFuzzer (whole archive, its own
# `main`; static CRT on Windows like the plain line's libcmt), `address,fuzzer` both runtimes.
# A set whose runtime file is missing gets no line (E0816 at build, absent from capabilities).
function(agni_capture_sanitizer flag out_args)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env "${agni_link_environment}"
            "${AGNI_CLANG}" "-###" -target "${AGNI_RUNTIME_TRIPLE}" ${agni_link_flags}
            "-fsanitize=${flag}" "${agni_link_input}" -o "${agni_link_output}"
    WORKING_DIRECTORY "${agni_capture_dir}"
    OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE result)
  set(${out_args} "" PARENT_SCOPE)
  if(NOT result EQUAL 0)
    message(STATUS "Link capture: clang -### -fsanitize=${flag} failed; --sanitize=${flag} off")
    return()
  endif()
  string(REPLACE "\r" "" text "${out}\n${err}")
  string(REPLACE ";" "<semicolon>" text "${text}")
  string(REPLACE "\n" ";" lines "${text}")
  set(line "")
  foreach(candidate IN LISTS lines)
    if(candidate MATCHES "\"${agni_link_input}\"")
      set(line "${candidate}")
    endif()
  endforeach()
  string(REGEX MATCHALL "\"([^\"\\\\]|\\\\.)*\"" tokens "${line}")
  set(args "")
  set(asan_dll "")
  set(asan_archive "")
  set(fuzzer_archive "")
  set(tsan_archive "")
  foreach(token IN LISTS tokens)
    if(token IN_LIST agni_link_tokens)
      continue()
    endif()
    string(REGEX REPLACE "^\"(.*)\"$" "\\1" token "${token}")
    string(REGEX REPLACE "\\\\(.)" "\\1" token "${token}")
    if(token MATCHES "^[-/]([Dd][Ee][Bb][Uu][Gg]|[Ii][Nn][Cc][Rr][Ee][Mm][Ee][Nn][Tt][Aa][Ll])")
      continue()
    endif()
    if(token MATCHES "clang_rt\\.asan_dynamic-x86_64\\.lib$")
      get_filename_component(dir "${token}" DIRECTORY)
      file(TO_CMAKE_PATH "${dir}/clang_rt.asan_dynamic-x86_64.dll" asan_dll)
    endif()
    # Ubuntu suffixes the archive name. Upstream puts the target in the directory.
    if(token MATCHES "libclang_rt\\.asan(-x86_64)?\\.a$")
      set(asan_archive "${token}")
    endif()
    if(token MATCHES "libclang_rt\\.tsan(-x86_64)?\\.a$")
      set(tsan_archive "${token}")
    endif()
    if(token MATCHES "^(-wholearchive:)?(.*(lib)?clang_rt\\.fuzzer(-x86_64)?\\.(lib|a))$")
      set(fuzzer_archive "${CMAKE_MATCH_2}")
    endif()
    string(APPEND args "R\"crux(${token})crux\", ")
  endforeach()
  if(flag MATCHES "address")
    if(WIN32)
      if(NOT asan_dll OR NOT IS_ABSOLUTE "${asan_dll}" OR NOT EXISTS "${asan_dll}")
        message(STATUS "Link capture: no ASan runtime DLL (${asan_dll}); --sanitize=${flag} off")
        return()
      endif()
      set(AGNI_ASAN_DLL "${asan_dll}" PARENT_SCOPE)
    elseif(NOT asan_archive OR NOT IS_ABSOLUTE "${asan_archive}" OR NOT EXISTS "${asan_archive}")
      message(STATUS "Link capture: no ASan runtime archive (${asan_archive}); --sanitize=${flag} off")
      return()
    endif()
  endif()
  if(flag STREQUAL "thread" AND
     (NOT tsan_archive OR NOT IS_ABSOLUTE "${tsan_archive}" OR NOT EXISTS "${tsan_archive}"))
    message(STATUS "Link capture: no TSan runtime archive (${tsan_archive}); --sanitize=thread off")
    return()
  endif()
  if(flag MATCHES "fuzzer" AND
     (NOT fuzzer_archive OR NOT IS_ABSOLUTE "${fuzzer_archive}" OR NOT EXISTS "${fuzzer_archive}"))
    message(STATUS "Link capture: no libFuzzer archive (${fuzzer_archive}); --sanitize=${flag} off")
    return()
  endif()
  set(${out_args} "${args}" PARENT_SCOPE)
  list(APPEND AGNI_HOST_SANITIZERS "${flag}")
  set(AGNI_HOST_SANITIZERS "${AGNI_HOST_SANITIZERS}" PARENT_SCOPE)
endfunction()
set(AGNI_ASAN_DLL "")
set(AGNI_HOST_SANITIZERS "")
agni_capture_sanitizer(address AGNI_LINK_ASAN_ARGUMENTS_CXX)
if(WIN32)
  # D516: on COFF the SanitizerCoverage section bounds (`__start___sancov_cntrs`, ...) come from
  # the ASan / UBSan runtime thunks, not libFuzzer: plain `-fsanitize=fuzzer` does not link
  # (clang's driver line fails the same way). Windows fuzzes with address,fuzzer only.
  set(AGNI_LINK_FUZZER_ARGUMENTS_CXX "")
  message(STATUS "Link capture: --sanitize=fuzzer off on Windows (use address,fuzzer)")
else()
  agni_capture_sanitizer(fuzzer AGNI_LINK_FUZZER_ARGUMENTS_CXX)
endif()
agni_capture_sanitizer("address,fuzzer" AGNI_LINK_ASAN_FUZZER_ARGUMENTS_CXX)
# R8.2 (D-R8.11): TSan for Crux programs on Linux only (LLVM ships no Windows TSan runtime);
# the static runtime archive like ASan's (D512).
if(WIN32 OR APPLE)
  set(AGNI_LINK_TSAN_ARGUMENTS_CXX "")
else()
  agni_capture_sanitizer(thread AGNI_LINK_TSAN_ARGUMENTS_CXX)
endif()
# RF2.a1 (history.md#library-output): the driver's `-shared` line, whole (same linker), for `--lib shared`.
# Windows: `-dll` + the DLL CRT entry; the driver's own `-implib:` is dropped (Agni names the
# import library). Linux: `-shared`, PIC crt objects. Empty = shared libraries unavailable.
set(AGNI_LINK_SHARED_ARGUMENTS_CXX "")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env "${agni_link_environment}"
          "${AGNI_CLANG}" "-###" -target "${AGNI_RUNTIME_TRIPLE}" ${agni_link_flags} -shared
          "${agni_link_input}" -o "${agni_link_output}"
  WORKING_DIRECTORY "${agni_capture_dir}"
  OUTPUT_VARIABLE agni_shared_out ERROR_VARIABLE agni_shared_err RESULT_VARIABLE agni_shared_result)
if(agni_shared_result EQUAL 0)
  string(REPLACE "\r" "" agni_shared_text "${agni_shared_out}\n${agni_shared_err}")
  string(REPLACE ";" "<semicolon>" agni_shared_text "${agni_shared_text}")
  string(REPLACE "\n" ";" agni_shared_lines "${agni_shared_text}")
  set(agni_shared_line "")
  foreach(line IN LISTS agni_shared_lines)
    if(line MATCHES "\"${agni_link_input}\"")
      set(agni_shared_line "${line}")
    endif()
  endforeach()
  string(REGEX MATCHALL "\"([^\"\\\\]|\\\\.)*\"" agni_shared_tokens "${agni_shared_line}")
  set(agni_shared_first TRUE)
  foreach(token IN LISTS agni_shared_tokens)
    string(REGEX REPLACE "^\"(.*)\"$" "\\1" token "${token}")
    string(REGEX REPLACE "\\\\(.)" "\\1" token "${token}")
    if(agni_shared_first)
      set(agni_shared_first FALSE)
      continue()
    endif()
    if(token MATCHES "^[-/][Ll][Ii][Bb][Pp][Aa][Tt][Hh]:(.*)$")
      if(NOT IS_ABSOLUTE "${CMAKE_MATCH_1}")
        continue()
      endif()
    endif()
    if(token MATCHES "^[-/][Ii][Mm][Pp][Ll][Ii][Bb]:")
      continue()
    endif()
    string(APPEND AGNI_LINK_SHARED_ARGUMENTS_CXX "R\"crux(${token})crux\", ")
  endforeach()
else()
  message(STATUS "Link capture: clang -### -shared failed; --lib shared off")
endif()
# RF2.a1: static libraries. Windows: lld-link's own `/lib` mode (llvm-lib); Linux: llvm-ar
# beside clang / the selected ld.lld. Empty = static libraries unavailable.
set(AGNI_ARCHIVER "")
if(WIN32)
  set(AGNI_ARCHIVER "${AGNI_LINKER}")
else()
  get_filename_component(agni_clang_dir "${AGNI_CLANG}" DIRECTORY)
  set(agni_archiver_hints "${agni_clang_dir}")
  if(AGNI_SELECTED_LLD)
    get_filename_component(agni_lld_dir "${AGNI_SELECTED_LLD}" DIRECTORY)
    list(APPEND agni_archiver_hints "${agni_lld_dir}")
  endif()
  string(REGEX MATCH "^[0-9]+" agni_llvm_major "${AGNI_LLVM_VERSION}")
  find_program(AGNI_LLVM_AR NAMES "llvm-ar-${agni_llvm_major}" llvm-ar HINTS ${agni_archiver_hints}
               NO_CACHE)
  if(AGNI_LLVM_AR)
    set(AGNI_ARCHIVER "${AGNI_LLVM_AR}")
  else()
    message(STATUS "Link capture: no llvm-ar; --lib static off")
  endif()
endif()
if(NOT EXISTS "${AGNI_LINKER}")
  message(FATAL_ERROR "link capture: linker ${AGNI_LINKER} does not exist")
endif()
if(WIN32)
  execute_process(COMMAND "${AGNI_LINKER}" --version OUTPUT_VARIABLE agni_linker_version
                  RESULT_VARIABLE agni_linker_result)
  if(NOT agni_linker_result EQUAL 0 OR NOT agni_linker_version MATCHES "LLD ${AGNI_LLVM_VERSION}")
    message(FATAL_ERROR "Crux requires lld-link ${AGNI_LLVM_VERSION}: ${agni_linker_version}")
  endif()
endif()
message(STATUS "Native link: ${AGNI_LINKER}")
