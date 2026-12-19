cmake_minimum_required(VERSION 3.25)
project(Agni VERSION 0.9.0 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(AGNI_LLVM_VERSION "23.1.1" CACHE STRING "Tested LLVM release")
find_program(AGNI_CLANG NAMES clang clang.exe HINTS "C:/Program Files/LLVM/bin" REQUIRED)
execute_process(COMMAND "${AGNI_CLANG}" --version OUTPUT_VARIABLE CLANG_VERSION RESULT_VARIABLE CLANG_RESULT)
string(REGEX MATCH "clang version ([0-9]+\\.[0-9]+\\.[0-9]+)([ \r\n]|$)" CLANG_VERSION_MATCH "${CLANG_VERSION}")
if(NOT CLANG_RESULT EQUAL 0 OR NOT CMAKE_MATCH_1 STREQUAL AGNI_LLVM_VERSION)
  message(FATAL_ERROR "Agni requires LLVM/Clang ${AGNI_LLVM_VERSION}: ${CLANG_VERSION}")
endif()
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "Bootstrap compiler currently requires Clang (128-bit constant checking)")
endif()
set(AGNI_HOST_INCLUDE "$ENV{INCLUDE}" CACHE STRING "Configured Windows SDK include paths")
set(AGNI_HOST_LIB "$ENV{LIB}" CACHE STRING "Configured Windows SDK library paths")
set(CRUX_SELECTED_LLD "" CACHE INTERNAL "Matching optional Linux LLD linker" FORCE)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  get_filename_component(CRUX_LLVM_BIN "${AGNI_CLANG}" DIRECTORY)
  find_program(AGNI_LLD NAMES ld.lld-23 ld.lld HINTS "${CRUX_LLVM_BIN}")
  if(AGNI_LLD)
    execute_process(COMMAND "${AGNI_LLD}" --version OUTPUT_VARIABLE LLD_VERSION RESULT_VARIABLE LLD_RESULT)
    string(REGEX MATCH "LLD ([0-9]+\\.[0-9]+\\.[0-9]+)" LLD_VERSION_MATCH "${LLD_VERSION}")
    if(LLD_RESULT EQUAL 0 AND CMAKE_MATCH_1 STREQUAL AGNI_LLVM_VERSION)
      set(CRUX_SELECTED_LLD "${AGNI_LLD}" CACHE INTERNAL "Matching optional Linux LLD linker" FORCE)
    else()
      message(STATUS "Matching LLD unavailable; retaining the system linker: ${LLD_VERSION}")
    endif()
  endif()
endif()
# The LLVM shared library agni loads at run time (fast-builds P1b D19); never linked. Not found:
# "" and the first use reports "cannot load LLVM library".
get_filename_component(CRUX_LLVM_CLANG_DIR "${AGNI_CLANG}" DIRECTORY)
# find_* caches its result: drop a library found for another clang before searching again. A
# fresh configure has no record yet, so a user -DAGNI_LLVM_LIBRARY value is kept.
if(DEFINED CRUX_LLVM_LIBRARY_FOR_CLANG AND NOT "${AGNI_CLANG}" STREQUAL "${CRUX_LLVM_LIBRARY_FOR_CLANG}")
  unset(AGNI_LLVM_LIBRARY CACHE)
endif()
if(WIN32)
  find_file(AGNI_LLVM_LIBRARY NAMES LLVM-C.dll HINTS "${CRUX_LLVM_CLANG_DIR}" NO_DEFAULT_PATH)
else()
  find_library(AGNI_LLVM_LIBRARY NAMES LLVM-23 HINTS /usr/lib/llvm-23/lib "${CRUX_LLVM_CLANG_DIR}/../lib" NO_DEFAULT_PATH)
endif()
if(NOT AGNI_LLVM_LIBRARY)
  set(AGNI_LLVM_LIBRARY "")
  message(STATUS "No LLVM shared library found; in-process LLVM is unavailable")
endif()
set(CRUX_LLVM_LIBRARY_FOR_CLANG "${AGNI_CLANG}" CACHE INTERNAL "clang the AGNI_LLVM_LIBRARY search ran for")
# R6a.9 (D984): libclang, loaded at run time by `agni bind-c` only; never linked. Not found: ""
# and bind-c reports "cannot load libclang".
if(DEFINED CRUX_LIBCLANG_LIBRARY_FOR_CLANG AND NOT "${AGNI_CLANG}" STREQUAL "${CRUX_LIBCLANG_LIBRARY_FOR_CLANG}")
  unset(AGNI_LIBCLANG_LIBRARY CACHE)
endif()
if(WIN32)
  find_file(AGNI_LIBCLANG_LIBRARY NAMES libclang.dll HINTS "${CRUX_LLVM_CLANG_DIR}" NO_DEFAULT_PATH)
else()
  find_library(AGNI_LIBCLANG_LIBRARY NAMES clang-23 clang HINTS /usr/lib/llvm-23/lib "${CRUX_LLVM_CLANG_DIR}/../lib" NO_DEFAULT_PATH)
  if(NOT AGNI_LIBCLANG_LIBRARY)
    # RF1.h (F-003): no unversioned -dev symlink -> the versioned soname (libclang-23.so.23).
    include(scripts/find_libclang.cmake)
    crux_find_versioned_libclang(crux_versioned_libclang /usr/lib/llvm-23/lib "${CRUX_LLVM_CLANG_DIR}/../lib")
    if(crux_versioned_libclang)
      set(AGNI_LIBCLANG_LIBRARY "${crux_versioned_libclang}" CACHE FILEPATH "libclang agni bind-c loads" FORCE)
    endif()
  endif()
endif()
if(NOT AGNI_LIBCLANG_LIBRARY)
  set(AGNI_LIBCLANG_LIBRARY "")
  message(STATUS "No libclang found; agni bind-c is unavailable")
endif()
set(CRUX_LIBCLANG_LIBRARY_FOR_CLANG "${AGNI_CLANG}" CACHE INTERNAL "clang the AGNI_LIBCLANG_LIBRARY search ran for")
include(scripts/link_command.cmake)
option(AGNI_SANITIZE "Instrument everything with ASan + UBSan (Linux Clang)" OFF)
option(AGNI_FUZZ "Build libFuzzer frontend harnesses (Linux Clang; implies AGNI_SANITIZE)" OFF)
set(CRUX_SANITIZERS_ENABLED OFF)
if(AGNI_SANITIZE OR AGNI_FUZZ)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "AGNI_SANITIZE/AGNI_FUZZ are supported on Linux only")
  endif()
  set(CRUX_SANITIZERS_ENABLED ON)
  # Any UB report aborts, so ctest and libFuzzer see it as a failure.
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()
# P1c 13 (G10): data races in the parallel lowering + codegen pool. TSan cannot share a process
# with ASan, so it is its own build (scripts/build-linux.sh --tsan). LLVM-C is loaded uninstrumented:
# its own accesses are invisible to TSan, its pthread locks are intercepted.
option(AGNI_SANITIZE_THREAD "Instrument everything with TSan (Linux Clang; excludes AGNI_SANITIZE / AGNI_FUZZ)" OFF)
if(AGNI_SANITIZE_THREAD)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "AGNI_SANITIZE_THREAD is supported on Linux only")
  endif()
  if(CRUX_SANITIZERS_ENABLED)
    message(FATAL_ERROR "AGNI_SANITIZE_THREAD excludes AGNI_SANITIZE and AGNI_FUZZ")
  endif()
  set(CRUX_SANITIZERS_ENABLED thread)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()
if(AGNI_FUZZ)
  add_compile_options(-fsanitize=fuzzer-no-link)
  # toml++ internal asserts abort (not _Exit) so libFuzzer writes the crash-* reproducer.
  add_compile_definitions(CRUX_TOML_ASSERT_ABORT)
endif()
# H1.6 (D85, D514): llvm-symbolizer beside the configured clang; `agni symbolize` spawns it by
# argv and the ASan variants bake it (below).
get_filename_component(CRUX_SYMBOLIZER_HINT "${AGNI_CLANG}" DIRECTORY)
find_program(AGNI_LLVM_SYMBOLIZER NAMES llvm-symbolizer-23 llvm-symbolizer HINTS "${CRUX_SYMBOLIZER_HINT}")
# R2 step 4 (D549): the compiler-shipped Crux std package (stdlib/std/...).
set(CRUX_STDLIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/stdlib")
configure_file(src/config.hpp.in generated/config.hpp @ONLY)
# The panic runtime (runtime/panic.c), precompiled per optimization x resource tracing for the
# host target and embedded in agni, so builds need neither a runtime compile nor C headers.
# Built with the pinned clang and exactly the flags the runtime always had; never the
# compiler's own (sanitizer / fuzz) flags.
set(CRUX_RUNTIME_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/runtime")
set(CRUX_RUNTIME_INC "${CMAKE_CURRENT_BINARY_DIR}/generated/runtime_objects.inc")
set(CRUX_RUNTIME_INPUTS "")
if(CRUX_RUNTIME_TRIPLE)
  set(CRUX_RUNTIME_INCLUDES "")
  if(WIN32)
    foreach(path IN LISTS AGNI_HOST_INCLUDE)
      if(path)
        list(APPEND CRUX_RUNTIME_INCLUDES -isystem "${path}")
      endif()
    endforeach()
  endif()
  set(CRUX_RUNTIME_OBJECTS "")
  # H1.5 slice 5c (D514): off Windows the ASan variants name the toolchain's llvm-symbolizer in
  # __asan_default_options, so a plain run's report names Crux file:line without
  # ASAN_SYMBOLIZER_PATH. Security: the ASan runtime executes this path, so only an absolute
  # configured path is baked in (never a name looked up on PATH at run time); `*-NOTFOUND`,
  # relative or quote / backslash paths bake nothing. Windows symbolizes through dbghelp.
  set(CRUX_ASAN_OPTIONS_H "${CRUX_RUNTIME_DIR}/crux_asan_options.h")
  set(CRUX_ASAN_OPTIONS_TEXT "// Generated by CMakeLists.txt (H1.5 slice 5c, D514).\n")
  set(CRUX_BAKED_SYMBOLIZER "")
  if(NOT WIN32 AND AGNI_LLVM_SYMBOLIZER AND IS_ABSOLUTE "${AGNI_LLVM_SYMBOLIZER}"
     AND NOT AGNI_LLVM_SYMBOLIZER MATCHES "[\"'\\\\]")
    set(CRUX_BAKED_SYMBOLIZER "${AGNI_LLVM_SYMBOLIZER}")
    string(APPEND CRUX_ASAN_OPTIONS_TEXT "#define CRUX_ASAN_SYMBOLIZER \"${CRUX_BAKED_SYMBOLIZER}\"\n")
  endif()
  file(WRITE "${CRUX_ASAN_OPTIONS_H}.tmp" "${CRUX_ASAN_OPTIONS_TEXT}")
  configure_file("${CRUX_ASAN_OPTIONS_H}.tmp" "${CRUX_ASAN_OPTIONS_H}" COPYONLY)
  # H1.5 (D509): *_ASAN variants for --sanitize=address (same flags + -fsanitize=address).
  # R8.2 slice 2 (D883): Linux hosts add *_TSAN variants for --sanitize=thread (-fsanitize=thread),
  # so races inside the runtime C (stdout buffer, panic path) are seen too.
  set(CRUX_RUNTIME_VARIANTS O0 O0_TRACE O2 O2_TRACE O0_ASAN O0_TRACE_ASAN O2_ASAN O2_TRACE_ASAN)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND CRUX_RUNTIME_VARIANTS O0_TSAN O0_TRACE_TSAN O2_TSAN O2_TRACE_TSAN)
    list(APPEND CRUX_RUNTIME_OBJECTS "-DTSAN=1")
  endif()
  set(panic_inputs runtime/panic.c runtime/args.c runtime/stdout.c runtime/cpu.c runtime/crash.c)
  list(APPEND CRUX_RUNTIME_INPUTS ${panic_inputs})
  foreach(variant IN LISTS CRUX_RUNTIME_VARIANTS)
    string(REGEX MATCH "^O[02]" level "${variant}")
    set(trace 0)
    if(variant MATCHES "TRACE")
      set(trace 1)
    endif()
    set(sanitize "")
    if(variant MATCHES "ASAN")
      set(sanitize -fsanitize=address -include "${CRUX_ASAN_OPTIONS_H}")
    elseif(variant MATCHES "TSAN")
      set(sanitize -fsanitize=thread)
    endif()
    set(object "${CRUX_RUNTIME_DIR}/panic-${variant}.o")
    add_custom_command(
      OUTPUT "${object}"
      COMMAND "${AGNI_CLANG}" -target "${CRUX_RUNTIME_TRIPLE}" "-${level}" -ffunction-sections
              -fdata-sections -c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/panic.c" ${CRUX_RUNTIME_INCLUDES}
              "-DCRUX_TRACE_RESOURCES=${trace}" ${sanitize} -MD -MF "${object}.d" -o "${object}"
      DEPENDS ${panic_inputs} "${CRUX_ASAN_OPTIONS_H}"
      DEPFILE "${object}.d"
      COMMENT "Precompiling the panic runtime (${variant})"
      VERBATIM)
    list(APPEND CRUX_RUNTIME_OBJECTS "-D${variant}=${object}")
    list(APPEND CRUX_RUNTIME_OBJECT_FILES "${object}")
  endforeach()
  # R1d step 2 (D45, D50, D531): the 128-bit libcall helpers (__divti3, __udivti3,
  # __modti3, __umodti3, __fix*ti, __float*ti*) from the vendored compiler-rt builtins
  # (third_party/compiler-rt, Apache-2.0 WITH LLVM-exception, MANIFEST pins source 6dfe1677).
  # One -O2 object per source (their static impl names collide, so no unity build), archived:
  # the linker pulls only the members a program references, so programs without 128-bit
  # division or float conversion link nothing extra. Built from the in-tree copy only; nothing
  # is fetched at build time. H7.2 adds the f16 / bf16 conversions (built with _Float16 / __bf16,
  # passed in XMM: the ABI LLVM calls them with) and names the archive builtins.a.
  find_program(AGNI_LLVM_AR NAMES llvm-ar-23 llvm-ar HINTS "${CRUX_LLVM_CLANG_DIR}" REQUIRED)
  set(CRUX_BUILTINS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/compiler-rt/builtins")
  set(CRUX_INT128_SOURCES udivmodti4 clzti2 divti3 modti3 udivti3 umodti3 fixdfti fixsfti fixunsdfti
                          fixunssfti floattidf floattisf floatuntidf floatuntisf
                          extendhfsf2 truncsfhf2 truncdfhf2 truncsfbf2 truncdfbf2)
  set(CRUX_INT128_MEMBERS "")
  foreach(helper IN LISTS CRUX_INT128_SOURCES)
    set(member "${CRUX_RUNTIME_DIR}/int128/${helper}.o")
    set(builtin "${CRUX_BUILTINS_DIR}/${helper}.c")
    list(APPEND CRUX_RUNTIME_INPUTS "${builtin}")
    add_custom_command(
      OUTPUT "${member}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${CRUX_RUNTIME_DIR}/int128"
      COMMAND "${AGNI_CLANG}" -target "${CRUX_RUNTIME_TRIPLE}" -O2 -ffreestanding -fno-builtin
              -DCOMPILER_RT_HAS_FLOAT16 -DCOMPILER_RT_HAS_BFLOAT16
              -ffunction-sections -fdata-sections -c "${builtin}"
              ${CRUX_RUNTIME_INCLUDES} -MD -MF "${member}.d" -o "${member}"
      DEPENDS "${builtin}"
      DEPFILE "${member}.d"
      COMMENT "Precompiling the int128 helper ${helper}"
      VERBATIM)
    list(APPEND CRUX_INT128_MEMBERS "${member}")
  endforeach()
  # H7.7 (D-H7.10, D920): the correctly-rounded math functions behind the f32 / f64
  # methods, from the vendored LLVM libc (third_party/llvm-libc, MANIFEST pins source 6dfe1677).
  # One -O2 object per function (runtime/math.cpp), symbol crux_math_<name>, archived into
  # builtins.a with the int128 helpers: lazy, so programs without math link none of it. Built
  # freestanding with the libc OS / errno / fenv / assert layers configured away
  # (scripts/vendor_llvm_headers.py LIBC_MATH_FLAGS, same flags); kind = runtime/math.cpp signature.
  set(CRUX_LIBC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/llvm-libc")
  set(CRUX_CORE_MATH_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/core-math/src/binary64")
  set(CRUX_MATH_FUNCTIONS
      cbrtf:1 hypotf:2 expf:1 exp2f:1 expm1f:1 logf:1 log2f:1 log10f:1 log1pf:1 powf:2
      sinf:1 cosf:1 tanf:1 sincosf:5 asinf:1 acosf:1 atanf:1 atan2f:2
      sinhf:1 coshf:1 tanhf:1 asinhf:1 acoshf:1 atanhf:1
      cbrt:3 hypot:4 exp:3 exp2:3 expm1:3 log:3 log2:3 log10:3 log1p:3 pow:4
      sin:3 cos:3 tan:3 sincos:6 asin:3 acos:3 atan:3 atan2:4
      sinh:7 cosh:7 tanh:7 asinh:7 acosh:7 atanh:7 fmaf:8 fma:9)
  foreach(entry IN LISTS CRUX_MATH_FUNCTIONS)
    string(REPLACE ":" ";" parts "${entry}")
    list(GET parts 0 name)
    list(GET parts 1 kind)
    # Kind 7 (H7.7f, D930): f64 hyperbolics LLVM libc lacks, from vendored CORE-MATH
    # (third_party/core-math, MIT; scripts/vendor_core_math.py), entry cr_<name> renamed.
    set(header -include "shared/math/${name}.h")
    set(header_file "${CRUX_LIBC_DIR}/shared/math/${name}.h")
    if(kind EQUAL 7)
      set(header "-I${CRUX_CORE_MATH_DIR}/${name}" "-Dcr_${name}=crux_math_${name}")
      set(header_file "${CRUX_CORE_MATH_DIR}/${name}/${name}.c")
    elseif(kind EQUAL 8 OR kind EQUAL 9)
      # D931: the software fma behind `mul_add` below the FMA feature (no shared/math header).
      set(header "")
      set(header_file "${CRUX_LIBC_DIR}/src/__support/FPUtil/generic/FMA.h")
    endif()
    set(member "${CRUX_RUNTIME_DIR}/math/crux_math_${name}.o")
    set(math_inputs "${CMAKE_CURRENT_SOURCE_DIR}/runtime/math.cpp" "${header_file}")
    list(APPEND CRUX_RUNTIME_INPUTS ${math_inputs})
    add_custom_command(
      OUTPUT "${member}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${CRUX_RUNTIME_DIR}/math"
      COMMAND "${AGNI_CLANG}" -x c++ -target "${CRUX_RUNTIME_TRIPLE}" -std=c++17 -O2 -ffreestanding
              -nostdinc++ -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-math-errno -ffp-contract=off -U__linux__
              -U__APPLE__ -U__MACH__ -DLIBC_FULL_BUILD -DLIBC_ERRNO_MODE=LIBC_ERRNO_MODE_UNDEFINED
              -DLIBC_COPT_USE_C_ASSERT "-DLIBC_ASSERT(x)=" -DLIBC_NAMESPACE=__crux_libc -DLIBC_MATH=0x2C
              "-I${CRUX_LIBC_DIR}" "-I${CRUX_LIBC_DIR}/include" ${header}
              "-DCRUX_MATH_NAME=${name}" "-DCRUX_MATH_KIND=${kind}" -ffunction-sections -fdata-sections
              -c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/math.cpp" -MD -MF "${member}.d" -o "${member}"
      DEPENDS ${math_inputs}
      DEPFILE "${member}.d"
      COMMENT "Precompiling crux_math_${name}"
      VERBATIM)
    list(APPEND CRUX_INT128_MEMBERS "${member}")
  endforeach()
  # VG5 (pay for what you use): the OS CSPRNG (runtime/os_random.c) as its own lazy member, so
  # only programs referencing crux_rt_os_random pull it and (Windows) its bcrypt directive.
  set(member "${CRUX_RUNTIME_DIR}/os_random.o")
  set(random_input "${CMAKE_CURRENT_SOURCE_DIR}/runtime/os_random.c")
  list(APPEND CRUX_RUNTIME_INPUTS "${random_input}")
  add_custom_command(
    OUTPUT "${member}"
    COMMAND "${AGNI_CLANG}" -target "${CRUX_RUNTIME_TRIPLE}" -O2 -ffreestanding -fno-builtin
            -ffunction-sections -fdata-sections -c "${random_input}"
            ${CRUX_RUNTIME_INCLUDES} -MD -MF "${member}.d" -o "${member}"
    DEPENDS "${random_input}"
    DEPFILE "${member}.d"
    COMMENT "Precompiling the OS random source"
    VERBATIM)
  list(APPEND CRUX_INT128_MEMBERS "${member}")
  set(CRUX_INT128_ARCHIVE "${CRUX_RUNTIME_DIR}/builtins.a")
  add_custom_command(
    OUTPUT "${CRUX_INT128_ARCHIVE}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${CRUX_INT128_ARCHIVE}"
    COMMAND "${AGNI_LLVM_AR}" rcsD "${CRUX_INT128_ARCHIVE}" ${CRUX_INT128_MEMBERS}
    DEPENDS ${CRUX_INT128_MEMBERS}
    COMMENT "Archiving the int128 helpers and math functions"
    VERBATIM)
  list(APPEND CRUX_RUNTIME_OBJECTS "-DINT128=${CRUX_INT128_ARCHIVE}")
  list(APPEND CRUX_RUNTIME_OBJECT_FILES "${CRUX_INT128_ARCHIVE}")
  find_program(AGNI_LLVM_NM NAMES llvm-nm-23 llvm-nm HINTS "${CRUX_LLVM_CLANG_DIR}")
  add_custom_command(
    OUTPUT "${CRUX_RUNTIME_INC}"
    COMMAND "${CMAKE_COMMAND}" "-DOUTPUT=${CRUX_RUNTIME_INC}" "-DTRIPLE=${CRUX_RUNTIME_TRIPLE}"
            ${CRUX_RUNTIME_OBJECTS} -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_runtime.cmake"
    DEPENDS ${CRUX_RUNTIME_OBJECT_FILES} "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_runtime.cmake"
    COMMENT "Embedding the panic runtime objects"
    VERBATIM)
else()
  file(WRITE "${CRUX_RUNTIME_INC}" "// No native backend on this host: no embedded runtime.\n")
endif()
# H1.3b: the natvis views every Windows debug link embeds in its PDB (D500).
set(CRUX_NATVIS_INC "${CMAKE_CURRENT_BINARY_DIR}/generated/natvis.inc")
set(CRUX_NATVIS_INPUT "${CMAKE_CURRENT_SOURCE_DIR}/runtime/debug/crux.natvis")
list(APPEND CRUX_RUNTIME_INPUTS "${CRUX_NATVIS_INPUT}")
add_custom_command(
  OUTPUT "${CRUX_NATVIS_INC}"
  COMMAND "${CMAKE_COMMAND}" "-DINPUT=${CRUX_NATVIS_INPUT}"
          "-DOUTPUT=${CRUX_NATVIS_INC}" -DNAME=natvis_text -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_text.cmake"
  DEPENDS "${CRUX_NATVIS_INPUT}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_text.cmake"
  COMMENT "Embedding crux.natvis"
  VERBATIM)
add_library(crux_runtime STATIC src/runtime_embed.cpp "${CRUX_RUNTIME_INC}" "${CRUX_NATVIS_INC}")
target_include_directories(crux_runtime PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_options(crux_runtime PRIVATE -Wall -Wextra -Wconversion -Wshadow)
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
if(WIN32)
  target_link_libraries(crux_blake3 PUBLIC bcrypt advapi32)
endif()
add_library(crux_frontend STATIC src/interner.cpp src/arena.cpp src/source.cpp src/diagnostic_render.cpp src/progress.cpp src/hash.cpp src/build_cache.cpp src/summary.cpp src/std_snapshot.cpp src/daemon.cpp src/daemon_cache.cpp src/ast_codec.cpp src/file_system.cpp src/process_capture.cpp src/source_plan.cpp src/ir_failure.cpp src/parser.cpp src/annotations.cpp src/layout.cpp src/c_header.cpp src/modules.cpp src/checker.cpp src/const_eval.cpp src/lint.cpp src/lint_policy.cpp src/borrowing.cpp src/pinning.cpp src/async_transform.cpp src/lowering/builder.cpp src/lowering/text_sink.cpp src/lowering/ir.cpp src/lowering/types.cpp src/lowering/abi.cpp src/lowering/c_abi.cpp src/lowering/expressions.cpp src/lowering/simd.cpp src/lowering/math_fast.cpp src/lowering/arch.cpp src/lowering/statements.cpp src/lowering/async.cpp src/lowering/module.cpp src/lowering/debug_types.cpp src/natvis.cpp src/formatter.cpp src/formatter_config.cpp src/target.cpp src/arch_intrinsics.cpp src/stack.cpp src/process_tuning.cpp src/crash.cpp src/resolution.cpp src/borrow_cfg.cpp src/borrow_place.cpp src/borrow_ssa.cpp src/analysis_session.cpp src/doc/doc_comment.cpp src/doc/check.cpp src/doc/model.cpp src/doc/json.cpp src/doc/markdown.cpp src/doc/html.cpp src/doc/editor.cpp src/lsp_json.cpp src/diagnostic_index.cpp src/codegen/pool.cpp)
find_package(Threads REQUIRED)
target_sources(crux_frontend PRIVATE src/capability_graph.cpp)
target_sources(crux_frontend PRIVATE src/veyl_export.cpp)
target_link_libraries(crux_frontend PUBLIC Threads::Threads crux_blake3)
if(WIN32)
  target_sources(crux_frontend PRIVATE src/windows_sdk.cpp)
endif()
target_include_directories(crux_frontend PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(crux_frontend SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_options(crux_frontend PRIVATE -Wall -Wextra -Wconversion -Wshadow)
# The no-op build check (P1c 15, D70): shared by file and project builds, no LLVM (the worker pool lives in
# crux_frontend since P2 b3: the loader prefetches on it).
add_library(crux_noop STATIC src/noop.cpp src/compiler_identity.cpp)
target_link_libraries(crux_noop PUBLIC crux_frontend ${CMAKE_DL_LIBS})
target_compile_options(crux_noop PRIVATE -Wall -Wextra -Wconversion -Wshadow)
# In-process LLVM (fast-builds P1b): headers vendored in third_party/llvm, library loaded at run time.
add_library(crux_codegen STATIC src/codegen/llvm_api.cpp src/codegen/link.cpp src/codegen/lto.cpp src/codegen/emit.cpp src/codegen/llvm_sink.cpp src/codegen/fast_x64.cpp src/codegen/sink_check.cpp src/codegen/cgu.cpp src/codegen/instances.cpp src/codegen/reachability.cpp src/codegen/panic_gate.cpp src/stdlib_cache.cpp)
target_include_directories(crux_codegen PUBLIC src "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(crux_codegen SYSTEM PUBLIC third_party/llvm/include)
target_link_libraries(crux_codegen PUBLIC crux_frontend crux_noop ${CMAKE_DL_LIBS})
target_compile_options(crux_codegen PRIVATE -Wall -Wextra -Wconversion -Wshadow)
# Compile the compiler once. A private, build-only entry point compiles the
# formatter before it can be linked into the installed project and file tool.
add_library(agni_compiler OBJECT src/main.cpp src/cli_help.cpp src/verify_incremental.cpp)
target_link_libraries(agni_compiler PUBLIC crux_frontend crux_codegen crux_runtime)
target_compile_options(agni_compiler PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_executable(agni_bootstrap src/bootstrap.cpp)
target_link_libraries(agni_bootstrap PRIVATE agni_compiler)

set(AGNI_FMT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/tools/fmt-cx")
file(GLOB AGNI_FORMATTER_SOURCES CONFIGURE_DEPENDS "${AGNI_FMT_ROOT}/*.agni")
set(AGNI_FMT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/formatter/$<CONFIG>")
set(AGNI_FMT_ARCHIVE "${CMAKE_STATIC_LIBRARY_PREFIX}agni_fmt${CMAKE_STATIC_LIBRARY_SUFFIX}")
add_custom_command(
  OUTPUT "${AGNI_FMT_DIR}/${AGNI_FMT_ARCHIVE}" "${AGNI_FMT_DIR}/agni_fmt.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${AGNI_FMT_DIR}"
  COMMAND agni_bootstrap build "${AGNI_FMT_ROOT}/lib.agni" --lib static --no-daemon
          --cache-root "${AGNI_FMT_DIR}/cache"
          "$<$<NOT:$<CONFIG:Debug>>:--release>" --emit-header "${AGNI_FMT_DIR}/agni_fmt.h"
          --emit-deps "${AGNI_FMT_DIR}/agni_fmt.d"
          -o "${AGNI_FMT_DIR}/${AGNI_FMT_ARCHIVE}"
  DEPENDS agni_bootstrap ${AGNI_FORMATTER_SOURCES}
  DEPFILE "${AGNI_FMT_DIR}/agni_fmt.d"
  COMMENT "Compiling the embedded Agni formatter" VERBATIM COMMAND_EXPAND_LISTS)
add_custom_target(agni_formatter_objects DEPENDS "${AGNI_FMT_DIR}/${AGNI_FMT_ARCHIVE}" "${AGNI_FMT_DIR}/agni_fmt.h")
add_library(agni_formatter STATIC IMPORTED)
if(CMAKE_CONFIGURATION_TYPES)
  foreach(config IN LISTS CMAKE_CONFIGURATION_TYPES)
    string(TOUPPER "${config}" upper)
    set_property(TARGET agni_formatter PROPERTY "IMPORTED_LOCATION_${upper}"
      "${CMAKE_CURRENT_BINARY_DIR}/generated/formatter/${config}/${AGNI_FMT_ARCHIVE}")
  endforeach()
else()
  set_property(TARGET agni_formatter PROPERTY IMPORTED_LOCATION
    "${CMAKE_CURRENT_BINARY_DIR}/generated/formatter/${CMAKE_BUILD_TYPE}/${AGNI_FMT_ARCHIVE}")
endif()

# The agni tool minus its main(): the project driver, formatter and language server, shared
# with the LSP fuzz harness (tests/fuzz/fuzz_lsp.cpp).
add_library(crux_tool STATIC src/project.cpp src/c_source.cpp src/git_source.cpp src/registry_source.cpp src/upgrade.cpp src/format_main.cpp
  src/lsp/diagnostics.cpp src/lsp/docs.cpp src/lsp/documents.cpp src/lsp/features_completion.cpp src/lsp/features_format.cpp
  src/lsp/features_navigation.cpp src/lsp/features_signature.cpp src/lsp/features_systems.cpp src/lsp/features_structure.cpp src/lsp/features_builtins.cpp
  src/lsp/features_symbols.cpp src/lsp/interval_index.cpp src/lsp/positions.cpp src/lsp/protocol.cpp src/lsp/server.cpp
  src/lsp/text_scan.cpp src/lsp/transport.cpp src/lsp/worker.cpp src/lsp/features_workspace.cpp src/lsp/features_rename.cpp src/lsp/features_tokens.cpp src/lsp/features_hints.cpp src/lsp/features_actions.cpp src/lsp/features_hierarchy.cpp
  src/lsp/workspace.cpp src/veyl_project.cpp src/veyl_symbols.cpp src/veyl_navigation.cpp)
add_dependencies(crux_tool agni_formatter_objects)
target_include_directories(crux_tool PRIVATE "${AGNI_FMT_DIR}")
target_link_libraries(crux_tool PUBLIC crux_frontend crux_noop crux_codegen agni_formatter)
if(WIN32)
  target_link_libraries(crux_tool PUBLIC ws2_32 shell32)
endif()
target_include_directories(crux_tool SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_options(crux_tool PRIVATE -Wall -Wextra -Wconversion -Wshadow)
add_executable(agni src/project_main.cpp src/terminal_menu.cpp src/project_symbolize.cpp src/bind_c/bind_c.cpp src/bind_c/libclang.cpp src/bind_c/manifest.cpp src/bind_c/overlay.cpp)
target_link_libraries(agni PRIVATE crux_tool agni_compiler)
target_include_directories(agni SYSTEM PRIVATE third_party/tomlplusplus)
target_compile_options(agni PRIVATE -Wall -Wextra -Wconversion -Wshadow)
install(TARGETS agni RUNTIME DESTINATION bin)
install(DIRECTORY "${CRUX_STDLIB_DIR}/" DESTINATION share/agni/stdlib FILES_MATCHING PATTERN "*.agni")
# H1.3b debugger formatters (docs/history.md#toolchain "Debugger formatters").
install(FILES runtime/debug/crux.natvis runtime/debug/crux_lldb.py runtime/debug/crux_gdb.py
  DESTINATION share/agni/debug)
install(FILES third_party/tomlplusplus/LICENSE third_party/tomlplusplus/NOTICE.md DESTINATION share/licenses/agni/tomlplusplus)
install(FILES third_party/llvm/LICENSE.TXT DESTINATION share/licenses/agni RENAME LICENSE-LLVM.txt)
# R1d audit (b): compiler-rt's LICENSE.TXT adds the legacy UIUC / MIT terms to the LLVM one; the
# int128.a helpers built from it are embedded in agni and linked into every program.
install(FILES third_party/compiler-rt/LICENSE.TXT DESTINATION share/licenses/agni RENAME LICENSE-compiler-rt.txt)
install(FILES third_party/llvm-libc/LICENSE.TXT DESTINATION share/licenses/agni RENAME LICENSE-llvm-libc.txt)
# H7.7f: the CORE-MATH (MIT) hyperbolics in builtins.a are linked into programs that call them.
install(FILES third_party/core-math/LICENSE DESTINATION share/licenses/agni RENAME LICENSE-CORE-MATH.txt)
install(FILES third_party/blake3/LICENSE_A2 DESTINATION share/licenses/agni RENAME LICENSE-BLAKE3.txt)
# Vendored C (history.md#vendored-c step 6, D-C32): `scripts/vendor_c.py stage <lib> --into` this dir lays
# out <lib>/{archives, ARCHIVES, DEPS, NOTICE.txt}; installed as lib/agni/vendor/<lib>/ (agni
# looks there, link.cpp vendor_root_for). Empty / absent stage = no vendored libs shipped.
set(AGNI_VENDOR_STAGE "${CMAKE_CURRENT_BINARY_DIR}/vendor-stage" CACHE PATH "Staged vendored C libraries")
cmake_path(CONVERT "${AGNI_VENDOR_STAGE}" TO_CMAKE_PATH_LIST AGNI_INSTALL_VENDOR_STAGE NORMALIZE)
install(DIRECTORY "${AGNI_INSTALL_VENDOR_STAGE}/" DESTINATION lib/agni/vendor OPTIONAL)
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
include(scripts/compiler_identity.cmake)
include(CTest)
if(BUILD_TESTING OR AGNI_FUZZ)
  # One harness per frontend stage. With AGNI_FUZZ these are libFuzzer binaries; otherwise a
  # replay main runs them over examples/ as a portable crash regression (fuzz-replay-*).
  set(CRUX_FUZZ_STAGES lexer parser checker borrow formatter borrowdiff)
  set(CRUX_FUZZ_STAGE_INDEX 0)
  foreach(stage IN LISTS CRUX_FUZZ_STAGES)
    add_executable(crux-fuzz-${stage} tests/fuzz/fuzz_frontend.cpp)
    target_link_libraries(crux-fuzz-${stage} PRIVATE crux_frontend)
    target_compile_definitions(crux-fuzz-${stage} PRIVATE CRUX_FUZZ_STAGE=${CRUX_FUZZ_STAGE_INDEX})
    target_compile_options(crux-fuzz-${stage} PRIVATE -Wall -Wextra -Wconversion -Wshadow)
    if(AGNI_FUZZ)
      target_compile_definitions(crux-fuzz-${stage} PRIVATE CRUX_LIBFUZZER)
      target_link_options(crux-fuzz-${stage} PRIVATE -fsanitize=fuzzer)
    elseif(BUILD_TESTING)
      add_test(NAME fuzz-replay-${stage} COMMAND crux-fuzz-${stage} "${CMAKE_CURRENT_SOURCE_DIR}/examples"
               "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/regressions"
               "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/text"
               "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/r4")
      set_tests_properties(fuzz-replay-${stage} PROPERTIES LABELS fast)
    endif()
    math(EXPR CRUX_FUZZ_STAGE_INDEX "${CRUX_FUZZ_STAGE_INDEX} + 1")
  endforeach()
  if(BUILD_TESTING AND NOT AGNI_FUZZ)
    # sp6j (D424): the borrow differential sees a sparse-only fault (E9000 on every accepted body).
    add_test(NAME fuzz-borrowdiff-fault COMMAND crux-fuzz-borrowdiff "${CMAKE_CURRENT_SOURCE_DIR}/examples")
    set_tests_properties(fuzz-borrowdiff-fault PROPERTIES LABELS fast
      ENVIRONMENT AGNI_INTERNAL_BORROW_SPARSE_FAULT=1
      PASS_REGULAR_EXPRESSION "borrow differential: sparse != dense oracle")
  endif()
  # Build cache manifest parser (P1c 14c): the manifest is untrusted input from the cache dir.
  add_executable(crux-fuzz-manifest tests/fuzz/fuzz_manifest.cpp)
  target_link_libraries(crux-fuzz-manifest PRIVATE crux_frontend)
  target_compile_options(crux-fuzz-manifest PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  if(AGNI_FUZZ)
    target_compile_definitions(crux-fuzz-manifest PRIVATE CRUX_LIBFUZZER)
    target_link_options(crux-fuzz-manifest PRIVATE -fsanitize=fuzzer)
  elseif(BUILD_TESTING)
    add_test(NAME fuzz-replay-manifest COMMAND crux-fuzz-manifest
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/manifest")
    set_tests_properties(fuzz-replay-manifest PROPERTIES LABELS fast)
  endif()
  # Module summary reader (P2 b4 slice 2): the summary + size sidecar are untrusted cache input.
  add_executable(crux-fuzz-summary tests/fuzz/fuzz_summary.cpp)
  target_link_libraries(crux-fuzz-summary PRIVATE crux_frontend)
  target_compile_options(crux-fuzz-summary PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  if(AGNI_FUZZ)
    target_compile_definitions(crux-fuzz-summary PRIVATE CRUX_LIBFUZZER)
    target_link_options(crux-fuzz-summary PRIVATE -fsanitize=fuzzer)
  elseif(BUILD_TESTING)
    add_test(NAME fuzz-replay-summary COMMAND crux-fuzz-summary
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/summary")
    set_tests_properties(fuzz-replay-summary PROPERTIES LABELS fast)
  endif()
  # UTF-8 scalar operations (R2 phase end): src/utf8.h vs an independent Table 3-7 walk; every
  # source file and char literal goes through it.
  add_executable(crux-fuzz-utf8 tests/fuzz/fuzz_utf8.cpp)
  target_link_libraries(crux-fuzz-utf8 PRIVATE crux_frontend)
  target_compile_options(crux-fuzz-utf8 PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  if(AGNI_FUZZ)
    target_compile_definitions(crux-fuzz-utf8 PRIVATE CRUX_LIBFUZZER)
    target_link_options(crux-fuzz-utf8 PRIVATE -fsanitize=fuzzer)
  elseif(BUILD_TESTING)
    add_test(NAME fuzz-replay-utf8 COMMAND crux-fuzz-utf8
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/utf8")
    set_tests_properties(fuzz-replay-utf8 PROPERTIES LABELS fast)
  endif()
  # Panic-trace log parser (H1.6b): logs, images and symbolizer output fed to `agni symbolize`.
  add_executable(crux-fuzz-symbolize tests/fuzz/fuzz_symbolize.cpp src/project_symbolize.cpp)
  target_link_libraries(crux-fuzz-symbolize PRIVATE crux_tool)
  target_compile_options(crux-fuzz-symbolize PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  if(AGNI_FUZZ)
    target_compile_definitions(crux-fuzz-symbolize PRIVATE CRUX_LIBFUZZER)
    target_link_options(crux-fuzz-symbolize PRIVATE -fsanitize=fuzzer)
  elseif(BUILD_TESTING)
    add_test(NAME fuzz-replay-symbolize COMMAND crux-fuzz-symbolize
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/h1")
    set_tests_properties(fuzz-replay-symbolize PROPERTIES LABELS fast)
  endif()
  # Project metadata (HX1.7): agni.toml, agni.lock, agni-fmt.toml and the source plan.
  add_executable(crux-fuzz-config tests/fuzz/fuzz_config.cpp)
  target_link_libraries(crux-fuzz-config PRIVATE crux_tool)
  target_compile_options(crux-fuzz-config PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  if(AGNI_FUZZ)
    target_compile_definitions(crux-fuzz-config PRIVATE CRUX_LIBFUZZER)
    target_link_options(crux-fuzz-config PRIVATE -fsanitize=fuzzer)
  elseif(BUILD_TESTING)
    add_test(NAME fuzz-replay-config COMMAND crux-fuzz-config
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/toml"
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/config")
    set_tests_properties(fuzz-replay-config PROPERTIES LABELS fast)
  endif()
  # Language server sessions (history.md#editor-tooling-r3 R3c.8): raw framed streams and decoded edit /
  # request sequences; the replay runs the committed corpus.
  add_executable(crux-fuzz-lsp tests/fuzz/fuzz_lsp.cpp)
  target_link_libraries(crux-fuzz-lsp PRIVATE crux_tool)
  target_compile_options(crux-fuzz-lsp PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  if(AGNI_FUZZ)
    target_compile_definitions(crux-fuzz-lsp PRIVATE CRUX_LIBFUZZER)
    target_link_options(crux-fuzz-lsp PRIVATE -fsanitize=fuzzer)
  else()
    add_test(NAME fuzz-replay-lsp COMMAND crux-fuzz-lsp "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/lsp")
    set_tests_properties(fuzz-replay-lsp PROPERTIES LABELS fast TIMEOUT 300)
  endif()
  if(BUILD_TESTING AND NOT AGNI_FUZZ)
    # Harness self-test: a formatter self-check failure (F0001) must fail the replay.
    add_executable(crux-fuzz-formatter-inject tests/fuzz/fuzz_frontend.cpp)
    target_link_libraries(crux-fuzz-formatter-inject PRIVATE crux_frontend)
    target_compile_definitions(crux-fuzz-formatter-inject PRIVATE CRUX_FUZZ_STAGE=4
                               CRUX_FUZZ_INJECT_F0001)
    add_test(NAME fuzz-formatter-self-check COMMAND crux-fuzz-formatter-inject
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/regressions")
    set_tests_properties(fuzz-formatter-self-check PROPERTIES LABELS fast
                         PASS_REGULAR_EXPRESSION "formatter self-check failed: injected"
                         # Printed only when the replay ran to the end instead of failing.
                         FAIL_REGULAR_EXPRESSION "replayed [0-9]+ inputs")
  endif()
endif()
if(BUILD_TESTING)
  find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
  add_executable(crux-type-tests tests/type_parser.cpp src/interner.cpp src/arena.cpp src/source.cpp src/diagnostic_render.cpp src/diagnostic_index.cpp src/progress.cpp src/hash.cpp src/file_system.cpp src/parser.cpp src/annotations.cpp src/target.cpp src/stack.cpp src/process_tuning.cpp)
  target_include_directories(crux-type-tests PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated")
  target_link_libraries(crux-type-tests PRIVATE Threads::Threads crux_blake3)
  target_compile_options(crux-type-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  if(WIN32)
    target_link_options(crux-type-tests PRIVATE "LINKER:/STACK:8388608")
    target_link_libraries(crux-type-tests PRIVATE "${CRUX_BUILTINS}")
  endif()
  add_test(NAME type-parser COMMAND crux-type-tests)
  add_executable(veyl-symbol-tests tests/veyl_symbols.cpp)
  target_link_libraries(veyl-symbol-tests PRIVATE crux_tool crux_frontend)
  if(WIN32)
    target_link_libraries(veyl-symbol-tests PRIVATE "${CRUX_BUILTINS}")
  endif()
  add_test(NAME veyl-symbols COMMAND veyl-symbol-tests "${CMAKE_CURRENT_BINARY_DIR}/veyl-symbol-work")
  set_tests_properties(veyl-symbols PROPERTIES LABELS fast)
  add_executable(crux-capability-tests tests/capability_graph.cpp)
  target_link_libraries(crux-capability-tests PRIVATE crux_frontend)
  target_compile_options(crux-capability-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME capability-graph COMMAND crux-capability-tests)
  set_tests_properties(capability-graph PROPERTIES LABELS fast)
  add_test(NAME late-capabilities COMMAND "${Python3_EXECUTABLE}" -I
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_late_capabilities.py" "$<TARGET_FILE:agni>")
  set_tests_properties(late-capabilities PROPERTIES LABELS fast TIMEOUT 300)
  add_executable(crux-doc-tests tests/doc_comment.cpp src/lsp/docs.cpp)
  target_link_libraries(crux-doc-tests PRIVATE crux_frontend)
  target_compile_options(crux-doc-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME doc-comment COMMAND crux-doc-tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/doc/basic.agni")
  add_executable(crux-resolution-tests tests/resolution_spans.cpp)
  target_link_libraries(crux-resolution-tests PRIVATE crux_frontend)
  target_compile_options(crux-resolution-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME resolution-spans COMMAND crux-resolution-tests)
  add_executable(crux-doc-markdown-tests tests/doc_markdown.cpp)
  target_link_libraries(crux-doc-markdown-tests PRIVATE crux_frontend)
  target_compile_options(crux-doc-markdown-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME doc-markdown COMMAND crux-doc-markdown-tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/doc/markdown_cases.json")
  add_executable(crux-utf8-tests tests/utf8.cpp)
  target_include_directories(crux-utf8-tests PRIVATE src)
  target_compile_options(crux-utf8-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME utf8-core COMMAND crux-utf8-tests)
  add_executable(crux-borrow-regions-tests tests/borrow_regions.cpp)
  target_include_directories(crux-borrow-regions-tests PRIVATE src)
  target_compile_options(crux-borrow-regions-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME borrow-regions COMMAND crux-borrow-regions-tests)
  add_executable(crux-lsp-index-tests tests/lsp_interval_index.cpp src/lsp/interval_index.cpp)
  target_include_directories(crux-lsp-index-tests PRIVATE src)
  target_compile_options(crux-lsp-index-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME lsp-interval-index COMMAND crux-lsp-index-tests)
  add_executable(crux-lsp-reviewed-edit-tests tests/lsp_reviewed_edit.cpp)
  target_link_libraries(crux-lsp-reviewed-edit-tests PRIVATE crux_frontend)
  target_compile_options(crux-lsp-reviewed-edit-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME lsp-reviewed-edit COMMAND crux-lsp-reviewed-edit-tests)
  set_tests_properties(lsp-reviewed-edit PROPERTIES LABELS fast)
  add_executable(crux-utf8-probe tests/utf8_probe.cpp)
  target_include_directories(crux-utf8-probe PRIVATE src)
  target_compile_options(crux-utf8-probe PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME utf8-oracle COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_utf8.py" "$<TARGET_FILE:crux-utf8-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-utf8-work")
  # S1 slice 1 (history.md#crux-fmt-s1): Agni formatter lexer (tools/fmt-cx) vs the C++ token stream.
  add_executable(crux-lex-probe tests/lex_probe.cpp)
  target_link_libraries(crux-lex-probe PRIVATE crux_frontend)
  target_compile_options(crux-lex-probe PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME fmt-cx-lexer COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fmt_cx.py" "$<TARGET_FILE:agni>" "$<TARGET_FILE:crux-lex-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-fmt-cx-work")
  # T2 (D-T2.2): PROCESSORS 4 = ctest -j weight for a test with its own pool; the pools keep their own sizes
  # (fmt-cx: all CPUs, borrow-model / borrow-diff: 8 / 4): capping fmt-cx at 4 workers made G2 slower.
  set_tests_properties(fmt-cx-lexer PROPERTIES LABELS fast PROCESSORS 4)
  # S1 slice 3: Agni formatter layout parser (declarations) vs the C++ SyntaxLayout roles.
  add_test(NAME fmt-cx-layout COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fmt_cx.py" --layout "$<TARGET_FILE:agni>" "$<TARGET_FILE:crux-lex-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-fmt-cx-layout-work")
  set_tests_properties(fmt-cx-layout PROPERTIES LABELS fast PROCESSORS 4)
  # S1 slices 5-8: `fmt-cx` output bytes vs `agni fmt` (corpus x option sets), CLI behavior, and the
  # seeded fuzz differential over the crux-fuzz-formatter seeds.
  add_test(NAME fmt-cx-render COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fmt_cx.py" --render "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-fmt-cx-render-work")
  set_tests_properties(fmt-cx-render PROPERTIES LABELS fast PROCESSORS 4)
  add_test(NAME fmt-cx-cli COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fmt_cx.py" --cli "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-fmt-cx-cli-work")
  set_tests_properties(fmt-cx-cli PROPERTIES LABELS fast)
  add_test(NAME fmt-cx-fuzz COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fmt_cx.py" --fuzz "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-fmt-cx-fuzz-work")
  set_tests_properties(fmt-cx-fuzz PROPERTIES LABELS fast PROCESSORS 4)
  # D-C263: run the integrated formatter from the staged single-tool installation.
  set(agni_stage_args)
  if(AGNI_LLVM_LIBRARY AND AGNI_LIBCLANG_LIBRARY AND (WIN32 OR CRUX_SELECTED_LLD))
    list(APPEND agni_stage_args --native)
  endif()
  add_test(NAME stage-install COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/stage_install.py" "${CMAKE_COMMAND}" "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/test-stage-install" --config "$<CONFIG>" ${agni_stage_args})
  set_tests_properties(stage-install PROPERTIES LABELS fast)
  if(agni_stage_args)
    set_property(TEST stage-install PROPERTY ENVIRONMENT
      "AGNI_LLVM_LIBRARY=${AGNI_LLVM_LIBRARY}" "AGNI_LIBCLANG=${AGNI_LIBCLANG_LIBRARY}" "AGNI_CLANG=${AGNI_CLANG}")
    if(CRUX_SELECTED_LLD)
      set_property(TEST stage-install APPEND PROPERTY ENVIRONMENT "AGNI_LLD=${CRUX_SELECTED_LLD}")
    endif()
    foreach(tool IN ITEMS AGNI_LLVM_AR AGNI_LLVM_SYMBOLIZER)
      if(${tool})
        set_property(TEST stage-install APPEND PROPERTY ENVIRONMENT "${tool}=${${tool}}")
      endif()
    endforeach()
  endif()
  # L4: @build::embed accepts, package-escape refusals, cache invalidation (history.md#core-ergonomics section 4).
  add_test(NAME embed COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_embed.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-embed-work")
  set_tests_properties(embed PROPERTIES LABELS fast)
  add_executable(crux-target-tests tests/target_model.cpp)
  target_link_libraries(crux-target-tests PRIVATE crux_noop)
  target_compile_options(crux-target-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME target-model COMMAND crux-target-tests)
  # Cancellation polls in recover() and the loader (D212, R3c.1 carry).
  add_executable(crux-cancel-tests tests/analysis_cancel.cpp)
  target_link_libraries(crux-cancel-tests PRIVATE crux_frontend)
  target_compile_options(crux-cancel-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME analysis-cancel COMMAND crux-cancel-tests)
  add_executable(crux-arena-interner-tests tests/arena_interner.cpp)
  target_link_libraries(crux-arena-interner-tests PRIVATE crux_frontend)
  target_compile_options(crux-arena-interner-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME arena-interner COMMAND crux-arena-interner-tests)
  set_tests_properties(arena-interner PROPERTIES LABELS fast)
  # H7.5 slice 4 review: every generated std::arch row well formed, malformed rows refuse.
  add_executable(crux-arch-table-tests tests/arch_table.cpp)
  target_link_libraries(crux-arch-table-tests PRIVATE crux_frontend)
  target_compile_options(crux-arch-table-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME arch-table COMMAND crux-arch-table-tests)
  # BLAKE3 vectors, streaming, cache secret, deep interface hash (fast-builds P1c 14a).
  add_executable(crux-hash-tests tests/hash.cpp)
  target_link_libraries(crux-hash-tests PRIVATE crux_frontend crux_codegen crux_noop)
  target_compile_options(crux-hash-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME hash COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hash.py"
    "$<TARGET_FILE:crux-hash-tests>" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/test-hash-work")
  add_executable(crux-ast-codec-tests src/ast_codec.cpp)
  target_compile_definitions(crux-ast-codec-tests PRIVATE CRUX_AST_CODEC_SELFTEST)
  target_link_libraries(crux-ast-codec-tests PRIVATE crux_frontend crux_noop)
  target_compile_options(crux-ast-codec-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  # target.cpp datalayouts vs clang, IrTypes sizes vs LLVM under each (fast-builds step 6).
  add_executable(crux-layout-probe tests/layout_probe.cpp)
  target_link_libraries(crux-layout-probe PRIVATE crux_frontend)
  target_compile_options(crux-layout-probe PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME layout-vs-llvm COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_layout.py"
    "$<TARGET_FILE:crux-layout-probe>" "${AGNI_CLANG}" "${CMAKE_CURRENT_BINARY_DIR}/test-layout-work")
  # GE.0 game-dev ergonomics corpus (docs/history.md#game-ergonomics): Agni fixtures build + run,
  # natural.cx still fails with its recorded code, C twins syntax-checked.
  add_test(NAME ergonomics-corpus COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ergonomics.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-ergonomics-work" "${AGNI_CLANG}")
  set_tests_properties(ergonomics-corpus PROPERTIES LABELS fast)
  # L-DX.10 checks the language review scenarios without executing their programs.
  add_test(NAME ergonomics-scenarios COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_scenarios.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-scenarios-work")
  set_tests_properties(ergonomics-scenarios PROPERTIES LABELS fast)
  add_test(NAME ergonomics-s09-lowering COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_scenarios.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-s09-work" --lower-s09)
  set_tests_properties(ergonomics-s09-lowering PROPERTIES LABELS fast)
  # R4d d5 dogfood (docs/history.md#r4-foundations d5): history.md#generics-borrowing paper code
  # as programs, each built O0 + O2, run, stdout checked against tests/r4_paper/<name>.expected.
  add_test(NAME r4-paper COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_r4_paper.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-r4-paper-work")
  set_tests_properties(r4-paper PROPERTIES LABELS fast)
  # H1.1 debug info (tests/test_debugger.py): code equal none vs lines, remap, lldb in fast;
  # gdb / cdb under label debugger-ext (D292: gates.ps1 G11, excluded from G3 / G4; missing = FAIL).
  get_filename_component(CRUX_DEBUG_LLVM_BIN "${AGNI_CLANG}" DIRECTORY)
  find_program(AGNI_LLDB NAMES lldb-23 lldb HINTS "${CRUX_DEBUG_LLVM_BIN}")
  foreach(mode code remap corpus names lldb lldb-vars lldb-enums lldb-arrays lldb-async lldb-formatters natvis)
    add_test(NAME debug-info-${mode} COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_debugger.py"
      "$<TARGET_FILE:agni>" "${CRUX_DEBUG_LLVM_BIN}" "${CMAKE_CURRENT_BINARY_DIR}/test-debug-${mode}" ${mode} "${AGNI_LLDB}")
    set_tests_properties(debug-info-${mode} PROPERTIES LABELS fast TIMEOUT 300)
  endforeach()
  if(WIN32)
    add_test(NAME debug-info-pdb COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_debugger.py"
      "$<TARGET_FILE:agni>" "${CRUX_DEBUG_LLVM_BIN}" "${CMAKE_CURRENT_BINARY_DIR}/test-debug-pdb" pdb)
    set_tests_properties(debug-info-pdb PROPERTIES LABELS fast TIMEOUT 300)
    find_program(CRUX_CDB NAMES cdb HINTS "C:/Program Files (x86)/Windows Kits/10/Debuggers/x64")
    set(CRUX_EXT_DEBUGGER cdb)
    set(CRUX_EXT_DEBUGGER_PATH "${CRUX_CDB}")
  else()
    find_program(CRUX_GDB NAMES gdb)
    set(CRUX_EXT_DEBUGGER gdb)
    set(CRUX_EXT_DEBUGGER_PATH "${CRUX_GDB}")
  endif()
  add_test(NAME aggregate-lifetimes COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_aggregate_lifetimes.py" "$<TARGET_FILE:agni>")
  set_tests_properties(aggregate-lifetimes PROPERTIES LABELS fast TIMEOUT 300)
  # H1.5 slices 5a (Windows) + 5b (Linux): --sanitize=address (D84 report, D510 PATH DLL, D509
  # slot, D508 errors). The ASan report symbolizes with the llvm-symbolizer path baked into the
  # ASan runtime variants (D514; empty argument = none baked).
  add_test(NAME sanitize-address COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_sanitizers.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-sanitize-address" "${CRUX_BAKED_SYMBOLIZER}")
  set_tests_properties(sanitize-address PROPERTIES LABELS fast TIMEOUT 300)
  # R8.2 (D-R8.11): --sanitize=thread on Linux (race reported, std thread + atomics clean, 10 s
  # stress, WORK/STOP ends it early); E0816 where the host has no TSan runtime.
  add_test(NAME sanitize-thread COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tsan.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-sanitize-thread")
  set_tests_properties(sanitize-thread PROPERTIES LABELS fast TIMEOUT 300)
  # H1.5 slice 5d: fuzzer sets (D81 sancov, D83 shim, D516 target key; libFuzzer runs N).
  add_test(NAME sanitize-fuzzer COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fuzzer.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-sanitize-fuzzer")
  set_tests_properties(sanitize-fuzzer PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME debug-info-${CRUX_EXT_DEBUGGER} COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_debugger.py"
    "$<TARGET_FILE:agni>" "${CRUX_DEBUG_LLVM_BIN}" "${CMAKE_CURRENT_BINARY_DIR}/test-debug-ext" ${CRUX_EXT_DEBUGGER} "${CRUX_EXT_DEBUGGER_PATH}")
  set_tests_properties(debug-info-${CRUX_EXT_DEBUGGER} PROPERTIES LABELS debugger-ext TIMEOUT 300)
  add_executable(crux-ir-failure-tests tests/ir_failure.cpp)
  target_link_libraries(crux-ir-failure-tests PRIVATE crux_frontend)
  target_compile_options(crux-ir-failure-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME ir-failure COMMAND crux-ir-failure-tests "${CMAKE_CURRENT_BINARY_DIR}/test-ir-failure")
  add_executable(crux-ir-builder-tests tests/ir_builder.cpp)
  target_link_libraries(crux-ir-builder-tests PRIVATE crux_frontend)
  target_compile_options(crux-ir-builder-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME ir-builder COMMAND crux-ir-builder-tests)
  add_executable(crux-llvm-smoke tests/llvm_smoke.cpp)
  target_link_libraries(crux-llvm-smoke PRIVATE crux_frontend crux_codegen)
  target_compile_options(crux-llvm-smoke PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME llvm-smoke COMMAND crux-llvm-smoke)
  # TextSink vs LlvmSink per op group, and the D22 sink_mismatch normalisation (P1b 10a-2).
  add_executable(crux-llvm-sink-tests tests/llvm_sink.cpp)
  target_link_libraries(crux-llvm-sink-tests PRIVATE crux_frontend crux_codegen)
  target_compile_options(crux-llvm-sink-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME llvm-sink COMMAND crux-llvm-sink-tests)
  add_executable(crux-capture-tests tests/process_capture.cpp)
  target_link_libraries(crux-capture-tests PRIVATE crux_frontend)
  target_compile_options(crux-capture-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME process-capture COMMAND crux-capture-tests)
  if(WIN32 AND NOT AGNI_FUZZ)
    # Each executable running frontend code reserves the 8 MiB main stack (src/stack.hpp).
    set(CRUX_STACK_CHECKED agni_bootstrap agni crux-fuzz-formatter-inject crux-type-tests crux-target-tests
        crux-ast-codec-tests crux-ir-failure-tests crux-ir-builder-tests crux-llvm-smoke crux-llvm-sink-tests crux-layout-probe)
    foreach(stage IN LISTS CRUX_FUZZ_STAGES)
      list(APPEND CRUX_STACK_CHECKED crux-fuzz-${stage})
    endforeach()
    list(TRANSFORM CRUX_STACK_CHECKED REPLACE "(.+)" "$<TARGET_FILE:\\1>")
    add_test(NAME stack-reserve COMMAND "${Python3_EXECUTABLE}"
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_stack_reserve.py" ${CRUX_STACK_CHECKED})
    set_tests_properties(stack-reserve PROPERTIES LABELS fast)
  endif()
  add_test(NAME lowering-escapes COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_lowering_escapes.py" "${CMAKE_CURRENT_SOURCE_DIR}/src/lowering")
  add_test(NAME lowering-escapes-selftest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lowering_escapes.py")
  add_test(NAME cpp-source-tests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cpp_source.py")
  add_test(NAME arch-generator-schema COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_arch_generator.py")
  add_test(NAME compiler-graph-tests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler_graph.py")
  set_tests_properties(lowering-escapes-selftest cpp-source-tests arch-generator-schema compiler-graph-tests PROPERTIES LABELS fast)
  # Vendored LLVM C API headers match third_party/llvm/MANIFEST (fast-builds P1b 8a, D20).
  add_test(NAME llvm-vendor COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/vendor_llvm_headers.py"
    --check "${CMAKE_CURRENT_SOURCE_DIR}/third_party/llvm")
  # R1d step 2: the vendored compiler-rt builtins match their MANIFEST (sha256 + source pin).
  add_test(NAME compiler-rt-vendor COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/vendor_llvm_headers.py"
    --check "${CMAKE_CURRENT_SOURCE_DIR}/third_party/compiler-rt")
  # H7.7: the vendored LLVM libc math closure matches its MANIFEST (sha256 + source pin).
  add_test(NAME llvm-libc-vendor COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/vendor_llvm_headers.py"
    --check "${CMAKE_CURRENT_SOURCE_DIR}/third_party/llvm-libc")
  # H7.7f: the vendored CORE-MATH hyperbolics match their MANIFEST (sha256, patch, source pin).
  add_test(NAME core-math-vendor COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/vendor_core_math.py"
    --check "${CMAKE_CURRENT_SOURCE_DIR}/third_party/core-math")
  # The check ties the MANIFEST to FUNCTIONS: a .c deleted with its MANIFEST line fails.
  add_test(NAME core-math-vendor-check COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_core_math.py")
  set_tests_properties(core-math-vendor-check PROPERTIES LABELS fast)
  # H7.7 stop rule: every crux_math_* archive member links without libc (errno / TLS / libm).
  if(CRUX_INT128_ARCHIVE AND AGNI_LLVM_NM)
    add_test(NAME math-archive COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_math_archive.py"
      "${AGNI_LLVM_NM}" "${CRUX_INT128_ARCHIVE}")
    set_tests_properties(math-archive PROPERTIES LABELS fast)
  endif()
  # Vendored C pipeline (history.md#vendored-c step 1): fast = MANIFEST + license check; vendor-zlib-ng =
  # cold fetch (network) + warm offline build + sha / hostile-archive refusals + C smoke.
  add_test(NAME vendor-zlib-ng-check COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/vendor_c.py"
    --check zlib-ng --cache "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-zlib-ng-check PROPERTIES LABELS fast)
  add_test(NAME vendor-stage COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_stage_vendors.py")
  set_tests_properties(vendor-stage PROPERTIES LABELS fast)
  add_test(NAME vendor-zlib-ng COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_c.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-zlib-ng")
  set_tests_properties(vendor-zlib-ng PROPERTIES LABELS "vendor;network" TIMEOUT 600
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # Clash gate (history.md#vendored-c step 3): host's own unprefixed zlib-ng + vendored archive + two Crux units.
  add_test(NAME vendor-clash COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_clash.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-clash" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-clash PROPERTIES LABELS "vendor;network" TIMEOUT 600
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # Reproducibility (history.md#vendored-c step 7, D-C41): two cold zlib-ng builds + agni links -> same bytes.
  add_test(NAME vendor-repro COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_repro.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-repro" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-repro PROPERTIES LABELS "vendor;network" TIMEOUT 900
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # Same, archives only, for aws-lc (NASM asm path) + the net libs: ~2 min of cold builds -> slow.
  # The curl recipe still depends on the Windows configuration.
  set(crux_vendor_net_libs nghttp2)
  if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND crux_vendor_net_libs c-ares)
  endif()
  if(WIN32)
    list(APPEND crux_vendor_net_libs curl)
  endif()
  set(CRUX_VENDOR_REPRO_NET aws-lc ${crux_vendor_net_libs})
  add_test(NAME vendor-repro-net COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_repro.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-repro-net" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache"
    ${CRUX_VENDOR_REPRO_NET})
  set_tests_properties(vendor-repro-net PROPERTIES LABELS "vendor;network;slow" TIMEOUT 1200
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # AWS-LC (history.md#vendored-c step 4): libcrypto build + symbol check + C smoke + OpenSSL-named host stub clash.
  add_test(NAME vendor-aws-lc-check COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/vendor_c.py"
    --check aws-lc --cache "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-aws-lc-check PROPERTIES LABELS fast)
  # D-C24 relaxed C++ check on small COFF + ELF archives (directives, namespace matcher, runtime refs).
  add_test(NAME vendor-cxx-check COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_cxx_check.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-cxx-check")
  set_tests_properties(vendor-cxx-check PROPERTIES LABELS "fast;vendor"
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  add_test(NAME vendor-aws-lc COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_aws_lc.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-aws-lc" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-aws-lc PROPERTIES LABELS "vendor;network" TIMEOUT 900
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # Step 4 slice 2: upstream crypto_test + ssl_test (C++ + googletest, test-only) against the archives.
  add_test(NAME vendor-aws-lc-upstream COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_aws_lc_upstream.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-aws-lc-upstream" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-aws-lc-upstream PROPERTIES LABELS "vendor;network" TIMEOUT 1800
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # Step 5: nghttp2 + c-ares + curl (build, --check-symbols, offline smoke, clash with plain API names).
  foreach(lib nghttp2 c-ares curl lz4 zstd blake3 argon2 ngtcp2 sqlite llhttp)
    add_test(NAME vendor-${lib}-check COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/vendor_c.py"
      --check ${lib} --cache "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
    set_tests_properties(vendor-${lib}-check PROPERTIES LABELS fast)
  endforeach()
  add_test(NAME vendor-lz4 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_lz4.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-lz4" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-lz4 PROPERTIES LABELS "vendor;network" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  add_test(NAME vendor-zstd COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_zstd.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-zstd" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-zstd PROPERTIES LABELS "vendor;network" TIMEOUT 600
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  add_test(NAME vendor-blake3 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_blake3.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-blake3" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-blake3 PROPERTIES LABELS "vendor;network" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  add_test(NAME vendor-argon2 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_argon2.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-argon2" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-argon2 PROPERTIES LABELS "vendor;network" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  add_test(NAME vendor-ngtcp2 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_ngtcp2.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-ngtcp2" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-ngtcp2 PROPERTIES LABELS "vendor;network" TIMEOUT 600
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  add_test(NAME vendor-sqlite COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_sqlite.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-sqlite" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-sqlite PROPERTIES LABELS "vendor;network" TIMEOUT 600
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  add_test(NAME vendor-llhttp COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_llhttp.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-llhttp" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-llhttp PROPERTIES LABELS "vendor;network" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  add_test(NAME vendor-bindings COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_bindings.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-bindings" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-bindings PROPERTIES LABELS "vendor;network" TIMEOUT 900
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  foreach(lib IN LISTS crux_vendor_net_libs)
    add_test(NAME vendor-${lib} COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_net.py"
      ${lib} "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-${lib}" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
    set_tests_properties(vendor-${lib} PROPERTIES LABELS "vendor;network" TIMEOUT 600
      ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  endforeach()
  # Vendored C step 6 slice 1 (D-C32): link inputs (closure, order, each once) + notices.
  add_executable(crux-vendor-link-tests tests/vendor_link.cpp)
  target_link_libraries(crux-vendor-link-tests PRIVATE crux_codegen crux_frontend)
  target_compile_options(crux-vendor-link-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME vendor-link COMMAND crux-vendor-link-tests "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-link")
  set_tests_properties(vendor-link PROPERTIES LABELS "fast;vendor")
  # Step 6 slice 2 (D-C35): agni link wiring end to end (fixture module + fake vendor root).
  add_test(NAME vendor-cruxc-link COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_cruxc_link.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-cruxc-link")
  set_tests_properties(vendor-cruxc-link PROPERTIES LABELS "fast;vendor" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # R6a.1: every C scalar both directions vs clang C, O0 + O2, ext attrs vs clang IR.
  add_test(NAME c-scalar-twins COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_scalars.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-scalar-twins")
  set_tests_properties(c-scalar-twins PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # R6a.6: c struct / c union / i128 by value, generated shape matrix both directions vs clang C,
  # O0 + O2, signature shapes vs clang IR (the probe: every x86_64 target); AArch64 E0609 refusals.
  add_test(NAME c-struct-twins COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_structs.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-struct-twins" "$<TARGET_FILE:crux-c-abi-probe>")
  set_tests_properties(c-struct-twins PROPERTIES LABELS "fast;interop" TIMEOUT 600
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # R6a.7: `extern C fn(T): R` pointers both ways vs clang C (C calls Crux exports with a void*
  # context, Crux calls C through returned pointers; records by value), O0 + O2.
  add_test(NAME c-callback-twins COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_callbacks.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-callback-twins")
  set_tests_properties(c-callback-twins PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # H6.1: `extern sysv64 / win64 / efiapi / vectorcall fn` both ways vs clang C (scalars, small-int
  # extension, records, body-form callbacks), O0 with the sink check + O2.
  add_test(NAME c-abi-twins COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_abis.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-abi-twins")
  set_tests_properties(c-abi-twins PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # Rhift H2-4 / H2-5 (D572, D573, D578): mapped-memory views + proc-address casts vs clang C.
  add_test(NAME c-foreign-twins COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_foreign.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-foreign-twins")
  set_tests_properties(c-foreign-twins PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # H9.1b (D-C67): C variadic calls (printf / snprintf, va_list callees, N7 / N8) vs clang C,
  # O0 + O2, stdout byte-compared.
  add_test(NAME c-variadic-twins COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_variadics.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-variadic-twins")
  set_tests_properties(c-variadic-twins PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # RF2.a1 (history.md#library-output): --lib shared / static vs clang C hosts, exports exact, O0 + O2.
  add_test(NAME library-output COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_library_output.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-library-output")
  set_tests_properties(library-output PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG}")
  # RF2.b1: --emit-header vs strict C11 / C++17 clang hosts, layout asserts, E0614 refusals.
  add_test(NAME c-header COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_header.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-header")
  set_tests_properties(c-header PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG}")
  # H9.2a: std::dylib load / call / close of a ctest-built DLL / .so + search-path mitigations.
  add_test(NAME std-dylib COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_dylib.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-std-dylib")
  set_tests_properties(std-dylib PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG}")
  # H9.3c (D-C72, D-C75): std::os::windows::com Com<T> / HResult vs a clang C counter object (N21-N24),
  # O0 + O2; Windows: std::os::windows::ole CoCreateInstance of the WIC factory.
  add_test(NAME std-com COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_com.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-std-com")
  set_tests_properties(std-com PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # R6a.2b: std::io::write_all over an always-short write (+ EINTR on Linux) via a C fault shim.
  add_test(NAME std-os-fault COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/std_os/test_fault_shim.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-std-os-fault")
  set_tests_properties(std-os-fault PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # R6a.7 slice 4: `extern C let / var` vs clang C globals (static object; Windows: a test DLL's
  # data through `@link::dllimport`), O0 + O2.
  add_test(NAME c-data-twins COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_data.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-data-twins")
  set_tests_properties(c-data-twins PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # H4.2b: one Atomic<u32> hammered by Crux fetch_add + a C `_Atomic` CAS thread.
  add_test(NAME c-atomic-twins COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_atomics.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-atomic-twins")
  set_tests_properties(c-atomic-twins PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # H4.4 + R8.2 slice 2: litmus MP / SB / LB / CoRR / IRIW + SB rel/acq control on a C-twin
  # thread driver and on Crux threads (+ TSan on Linux); <= 10 s per test, stop file.
  add_test(NAME litmus COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_litmus.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-litmus")
  set_tests_properties(litmus PROPERTIES LABELS "fast;interop;threads" TIMEOUT 600
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # R6a.9a: `agni bind-c` fixture -> golden, golden runs against C, D985 refusals, libclang
  # absent. Only where configure found libclang.
  if(AGNI_LIBCLANG_LIBRARY)
    add_test(NAME bind-c COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/bind_c/test_bind_c.py"
      "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-bind-c")
    set_tests_properties(bind-c PROPERTIES LABELS "fast;interop" TIMEOUT 300
      ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR};CRUX_TEST_LIBCLANG=${AGNI_LIBCLANG_LIBRARY}")
    # RF2.b2: the `--emit-header` header read back by bind-c = the source declarations + layouts;
    # `_Static_assert` guard on a drifted header / `-fpack-struct` host.
    add_test(NAME c-header-roundtrip COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_header_roundtrip.py"
      "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-header-roundtrip")
    set_tests_properties(c-header-roundtrip PROPERTIES LABELS "fast;interop" TIMEOUT 300
      ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
    # R6a.9e: `agni.toml` `[c-import.*]` -> build-time bind-c into `.agni/c-import`, check / LSP
    # from the cache only, and one reject per D985 manifest mitigation.
    add_test(NAME c-import COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/bind_c/test_c_import.py"
      "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-import")
    set_tests_properties(c-import PROPERTIES LABELS "fast;interop" TIMEOUT 300)
    # H9.3a: SAL + vk.xml + hand overlay contracts (N27-N29) and the untrusted-input bounds of
    # the overlay TOML and vk.xml readers.
    add_test(NAME bind-c-overlay COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/bind_c/test_bind_overlay.py"
      "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-bind-c-overlay")
    set_tests_properties(bind-c-overlay PROPERTIES LABELS "fast;interop" TIMEOUT 300)
    # H9.3b (D-C71): `bind-c --com` golden + generated wrappers vs a C++ (MSVC member ABI) twin,
    # O0 + O2 on Windows; non-Windows --com refusal everywhere.
    add_test(NAME bind-c-com COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/bind_c/test_bind_com.py"
      "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-bind-c-com")
    set_tests_properties(bind-c-com PROPERTIES LABELS "fast;interop" TIMEOUT 300
      ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
    # R6a.9d: real SDK headers found on the host (Vulkan via $VULKAN_SDK, Win32, xcb on
    # Linux), check + layout parity + Win32 / vkCreateInstance run; a missing SDK is a SKIP.
    add_test(NAME bind-c-sdk COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/bind_c/test_bind_c_sdk.py"
      "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-bind-c-sdk")
    set_tests_properties(bind-c-sdk PROPERTIES LABELS "interop" TIMEOUT 900
      ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
    # H9.3b/c (N10-N12, N21): `bind-c --com` over the host's d3d12.h / dxgi1_4.h / wincodec.h,
    # then D3D12 on WARP (GetAdapterLuid, 56 B GetDesc) + WIC PNG decode, O0 + O2; SKIP without
    # a Windows SDK.
    add_test(NAME bind-c-com-sdk COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/bind_c/test_bind_com_sdk.py"
      "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-bind-c-com-sdk")
    set_tests_properties(bind-c-com-sdk PROPERTIES LABELS "interop" TIMEOUT 900
      ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  endif()
  # R6a.1 fix: the C ABI extension attributes of all six targets vs clang's IR (no linking, so
  # the targets this host cannot build are covered too).
  add_executable(crux-c-abi-probe tests/c_abi_probe.cpp)
  target_link_libraries(crux-c-abi-probe PRIVATE crux_frontend crux_codegen)
  target_compile_options(crux-c-abi-probe PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME c-abi-ir COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_scalars.py"
    --ir-only "$<TARGET_FILE:crux-c-abi-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-abi-ir")
  set_tests_properties(c-abi-ir PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # H9.1b (D-C67): variadic call shapes of all six targets vs clang IR (N9).
  add_test(NAME c-variadic-ir COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_variadics.py"
    --ir-only "$<TARGET_FILE:crux-c-abi-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-variadic-ir")
  set_tests_properties(c-variadic-ir PROPERTIES LABELS "fast;interop" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # Step 6c slice 1 (D-C39): hello world links only `main` from Crux, size <= its C twin on the
  # same link line, unused vendored functions dropped (with and without debug info).
  add_test(NAME link-size COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_link_size.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-link-size")
  set_tests_properties(link-size PROPERTIES LABELS "fast;vendor" TIMEOUT 300
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  # Install tree: stage zlib-ng (built from the cache) + cmake --install a scratch prefix.
  add_test(NAME vendor-install COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_install.py"
    "${CMAKE_COMMAND}" "${CMAKE_CURRENT_BINARY_DIR}" "${AGNI_VENDOR_STAGE}" "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-install"
    "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  # This test replaces the shared zlib-ng stage. No other test may link during the replacement.
  set_tests_properties(vendor-install PROPERTIES LABELS "vendor;network" TIMEOUT 600 RUN_SERIAL ON
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
  add_executable(crux-runtime-embed-tests tests/runtime_embed.cpp)
  target_link_libraries(crux-runtime-embed-tests PRIVATE crux_runtime crux_frontend)
  target_compile_options(crux-runtime-embed-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME runtime-embed COMMAND crux-runtime-embed-tests)
  add_test(NAME build-id COMMAND "${CMAKE_COMMAND}"
           "-DSCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_id.cmake"
           "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/test-build-id"
           -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/build_id_test.cmake")
  if(CMAKE_GENERATOR STREQUAL "Ninja")
    add_test(NAME build-id-inputs COMMAND "${Python3_EXECUTABLE}" -I
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_build_identity.py" "${CMAKE_MAKE_PROGRAM}"
      "${CMAKE_CURRENT_BINARY_DIR}" "$<IF:$<VERSION_LESS:${CMAKE_VERSION},3.29>,legacy,modern>")
    set_tests_properties(build-id-inputs PROPERTIES LABELS fast)
  endif()
  add_test(NAME find-libclang COMMAND "${CMAKE_COMMAND}"
           "-DSCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/scripts/find_libclang.cmake"
           "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/test-find-libclang"
           -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/find_libclang_test.cmake")
  add_custom_target(format-check COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_cpp.py" --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --format-only VERBATIM)
  # Resolve generated includes through the build graph before launching Clang.
  add_custom_target(quality-inputs DEPENDS ${CRUX_BUILD_ID_HEADERS} "${CRUX_RUNTIME_INC}" "${CRUX_NATVIS_INC}")
  add_dependencies(quality-inputs agni_formatter_objects)
  foreach(gate IN ITEMS tidy quality)
    set(gate_args)
    if(gate STREQUAL "tidy")
      list(APPEND gate_args --tidy-only)
    endif()
    add_custom_target(${gate}
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_cpp.py"
        --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --config "$<CONFIG>"
        --coverage-report "${CMAKE_CURRENT_BINARY_DIR}/${gate}-coverage-$<CONFIG>.json"
        ${gate_args} VERBATIM)
    add_dependencies(${gate} quality-inputs)
  endforeach()
  # T2 (history.md#gate-speed-t1 `### T2`, D-T2.2): the suite runs as ctest shards (CRUX_TEST_SHARD=i/n, every test
  # exactly once), each with CRUX_SUITE_SHARD_JOBS workers and PROCESSORS to match, so `ctest -j` packs them
  # beside the other tests instead of one 8-worker test that holds every slot (G3 was 576 s + 951 s serial).
  set(CRUX_SUITE_SHARD_JOBS 2)
  # Outer hang bound only (each test keeps its own SCALE-d guard): 1500 s default killed conformance-5 at
  # 1504 s on a 100%-busy host, 2 workers (D-T2.8). The old one-test suite had 8 workers under the same 1500.
  set(CRUX_SUITE_SHARD_TIMEOUT 3000)
  # Full suites report every failure (no stop at the first failing worker); the fast smoke keeps failfast.
  foreach(shard RANGE 5)
    add_test(NAME conformance-${shard} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-work-${shard}")
    set_tests_properties(conformance-${shard} PROPERTIES PROCESSORS ${CRUX_SUITE_SHARD_JOBS} TIMEOUT ${CRUX_SUITE_SHARD_TIMEOUT}
      ENVIRONMENT "CRUX_TEST_NO_FAILFAST=1;CRUX_TEST_SHARD=${shard}/6;CRUX_TEST_JOBS=${CRUX_SUITE_SHARD_JOBS}")
  endforeach()
  # Programmer's manual doc-tests (docs/history.md#manual): every ```crux block in docs/manual/*.md is
  # checked / run with this build tree's agni, so a chapter that drifts from the compiler fails here. The
  # self-test shows the runner reports a drifted block (fixtures in tests/manual_fixtures).
  # T2 (D-T2.3): 4 chapter shards (CRUX_TEST_SHARD=i/n, every chapter once; G2 long pole was 235 s).
  foreach(shard RANGE 3)
    add_test(NAME manual-doctest-${shard} COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_manual.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-manual-work-${shard}")
    set_tests_properties(manual-doctest-${shard} PROPERTIES LABELS fast ENVIRONMENT CRUX_TEST_SHARD=${shard}/4)
  endforeach()
  add_test(NAME manual-doctest-selftest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_manual_selftest.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-manual-selftest-work")
  set_tests_properties(manual-doctest-selftest PROPERTIES LABELS fast)
  # AX (D-C250): the agent cheat sheet docs/agents/agni-for-agents.md runs through the same runner.
  add_test(NAME agents-doctest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_manual.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-agents-work" --docs "${CMAKE_CURRENT_SOURCE_DIR}/docs/agents")
  set_tests_properties(agents-doctest PROPERTIES LABELS fast)
  # Relative Markdown links + backticked docs/ paths resolve; docs/archive/ exempt (history.md#docs-consolidation).
  add_test(NAME doc-links COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_doc_links.py" "${CMAKE_CURRENT_SOURCE_DIR}")
  set_tests_properties(doc-links PROPERTIES LABELS fast)
  add_test(NAME doc-links-selftest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_doc_links.py" "${CMAKE_CURRENT_BINARY_DIR}/test-doc-links-work")
  set_tests_properties(doc-links-selftest PROPERTIES LABELS fast)
  # Source archives have no Git objects. History verification is an optional authoring check.
  add_test(NAME doc-rationale COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_rationale.py")
  add_test(NAME doc-rationale-selftest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_rationale.py")
  set_tests_properties(doc-rationale doc-rationale-selftest PROPERTIES LABELS fast)
  # The registry feeds the compiler, language server and manual chapter 13.
  add_test(NAME diagnostic-registry COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_diagnostic_registry.py")
  set_tests_properties(diagnostic-registry PROPERTIES LABELS fast)
  add_test(NAME diagnostics-a7 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_diagnostics_a7.py" "$<TARGET_FILE:agni>")
  set_tests_properties(diagnostics-a7 PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME diagnostics-parity COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_diagnostic_parity.py" "$<TARGET_FILE:agni>")
  set_tests_properties(diagnostics-parity PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME lang-item-inventory COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lang_item_inventory.py")
  set_tests_properties(lang-item-inventory PROPERTIES LABELS fast)
  add_test(NAME diagnostic-index COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_explain.py" "$<TARGET_FILE:agni>")
  set_tests_properties(diagnostic-index PROPERTIES LABELS fast)
  # L0.4: lexer / parser fixtures (tests/syntax_fixtures/) against their recorded diagnostics.
  add_test(NAME syntax-fixtures COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_syntax_fixtures.py" "$<TARGET_FILE:agni>")
  set_tests_properties(syntax-fixtures PROPERTIES LABELS fast)
  # AX (D-C250): docs/std-index.md (every `pub` std item) in sync with stdlib/.
  add_test(NAME std-index COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_std_index.py" --check)
  add_test(NAME std-index-imports COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gen_std_index.py")
  set_tests_properties(std-index std-index-imports PROPERTIES LABELS fast)
  # H1 debug-info unit checks: remap_path (D294).
  add_executable(crux-debug-unit-tests tests/debug_unit.cpp)
  target_link_libraries(crux-debug-unit-tests PRIVATE crux_frontend)
  target_compile_options(crux-debug-unit-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME debug-unit COMMAND crux-debug-unit-tests)
  set_tests_properties(debug-unit PROPERTIES LABELS fast)
  add_executable(crux-diagnostic-index-tests tests/diagnostic_index.cpp)
  target_link_libraries(crux-diagnostic-index-tests PRIVATE crux_frontend)
  target_compile_options(crux-diagnostic-index-tests PRIVATE -Wall -Wextra -Wconversion -Wshadow)
  add_test(NAME diagnostic-index-links COMMAND crux-diagnostic-index-tests)
  set_tests_properties(diagnostic-index-links PROPERTIES LABELS fast)
  # Static manual site (scripts/build_manual.py): builds to a temp dir, every chapter page exists, no dangling links.
  add_test(NAME manual-site COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_manual_site.py")
  set_tests_properties(manual-site PROPERTIES LABELS fast)
  # Differential fuzz of src/doc/markdown.cpp vs scripts/build_manual.py (seeded, D334): a short
  # fixed-count smoke in the fast tier, a time-capped run (different seed) in the slow tier. The smoke
  # fails when a loaded host lets fewer than 100 cases run before its deadline; the slow run prints its count.
  add_test(NAME doc-markdown-diff-smoke COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/doc_markdown_diff.py" "$<TARGET_FILE:crux-doc-markdown-tests>" --cases 500 --seconds 30 --min-cases 100)
  set_tests_properties(doc-markdown-diff-smoke PROPERTIES LABELS fast)
  add_test(NAME doc-markdown-diff COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/doc_markdown_diff.py" "$<TARGET_FILE:crux-doc-markdown-tests>" --seconds 20 --seed 7)
  set_tests_properties(doc-markdown-diff PROPERTIES LABELS slow TIMEOUT 180)
  # API doc site (docs/history.md#crux-doc step 6): pages exist, parse, no dangling link.
  add_test(NAME doc-site COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_doc_site.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-doc-site-work")
  set_tests_properties(doc-site PROPERTIES LABELS fast)
  # std docs (history.md#crux-doc step 8): `agni doc` on the std tree (doc errors fail) + its @examples run.
  add_test(NAME doc-examples-std COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_doc_examples_std.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-doc-examples-std-work")
  set_tests_properties(doc-examples-std PROPERTIES LABELS fast)
  # The suite again with every IR build also lowered through the LlvmSink and compared with the
  # TextSink text (fast-builds P1b 10b, D22): a disagreement fails the build with E9000. Full, not
  # fast; a standing gate after the in-process switch too.
  # T2 (D-T2.2): 8 shards like conformance-*.
  foreach(shard RANGE 7)
    add_test(NAME ir-sink-equivalence-${shard} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-sink-work-${shard}")
    set_tests_properties(ir-sink-equivalence-${shard} PROPERTIES LABELS sink PROCESSORS ${CRUX_SUITE_SHARD_JOBS}
      TIMEOUT ${CRUX_SUITE_SHARD_TIMEOUT} ENVIRONMENT "AGNI_INTERNAL_SINK_CHECK=1;CRUX_TEST_NO_FAILFAST=1;CRUX_TEST_SHARD=${shard}/8;CRUX_TEST_JOBS=${CRUX_SUITE_SHARD_JOBS}")
  endforeach()
  # Borrow-checker loops needing 261+ fixpoint rounds (two minutes in Debug): its own test so
  # it runs beside conformance instead of lengthening it, and stays out of the fast subset.
  add_test(NAME loop-rounds COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-loop-rounds-work"
    CompilerTests.test_loop_rounds_above_old_cap)
  set_tests_properties(loop-rounds PROPERTIES LABELS slow ENVIRONMENT CRUX_SLOW_TESTS=1
                       FAIL_REGULAR_EXPRESSION "skipped")
  # P2 a2: one-body rebuild CPU 100k -> 1M <= 11x (the 0.3.13 -> 0.4 frontend creep was superlinear).
  add_test(NAME frontend-scaling COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_frontend_scaling.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-frontend-scaling-work")
  # Label perf-target, not slow: known red (~16x, D-P2.14) until a2b, so G3 / G4 / G10 exclude it; a2b moves it
  # back to slow once it passes. Run it with `ctest -L perf-target`.
  set_tests_properties(frontend-scaling PROPERTIES LABELS perf-target TIMEOUT 3600)
  # D106 linear gate at S1 sizes (the fast tier runs test_borrow_scaling at small n), plus the
  # D449 1 MB ceiling refusal (the fast tier pins the ceiling at 266 KB).
  add_test(NAME borrow-scaling COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-scaling-work"
    CompilerTests.test_borrow_scaling_slow CompilerTests.test_borrow_work_ceiling_slow)
  set_tests_properties(borrow-scaling PROPERTIES LABELS slow ENVIRONMENT CRUX_SLOW_TESTS=1
                       FAIL_REGULAR_EXPRESSION "skipped")
  # Conformance runs with AGNI_STD_CACHE=off; this lane reruns the std thread / jobs / sync tests
  # against one shared std cache, so all but the first build hydrate std from `std.cxmod` (generic
  # closure envs in std generics broke only there). CRUX_TEST_EXPECT_STD_SNAPSHOT makes every
  # build prove a snapshot hit (tests/test_compiler.py invoke); the STRICT switch fails a publish
  # that drops a std instance. G5.0: std async fns are in the snapshot too, so the async tests
  # here lower hydrated std operation types / polls. ~3.5 min serial.
  add_test(NAME std-snapshot-threads COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-std-snapshot-work"
    CompilerTests.test_std_thread_start CompilerTests.test_std_thread_scope CompilerTests.test_std_thread_builder
    CompilerTests.test_std_thread_panic_serialized CompilerTests.test_std_jobs_scope CompilerTests.test_std_sync
    CompilerTests.test_std_sync_rwlock_and_once CompilerTests.test_async_local_executor
    CompilerTests.test_async_await_generic_operation_instance CompilerTests.test_async_generic_fn
    CompilerTests.test_net_async_tcp_connect_cancel)
  set_tests_properties(std-snapshot-threads PROPERTIES TIMEOUT 600 ENVIRONMENT
    "AGNI_STD_CACHE=${CMAKE_CURRENT_BINARY_DIR}/test-std-snapshot-work/std-cache;AGNI_STD_SNAPSHOT=on;CRUX_TEST_EXPECT_STD_SNAPSHOT=1;AGNI_INTERNAL_STD_SNAPSHOT_STRICT=1;CRUX_TEST_NO_FAILFAST=1")
  # project-tool and lsp run as ctest shards (tests/ctest_shard.py, CRUX_TEST_SHARD=i/n): together every
  # test exactly once, in parallel under ctest -j (history.md#gate-speed-t1 ### 8).
  set(CRUX_FAST_SHARDS "")
  foreach(shard RANGE 2)
    add_test(NAME project-tool-${shard} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_project.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-project-work-${shard}")
    # TIMEOUT = fixed outer bound for a true hang; inner waits scale with host load (tests/host_timing.py).
    # CRUX_TEST_SANITIZERS: the sets the link capture configured (capabilities must match).
    # AGNI_CLANG: vendor_c.find_tool finds llvm-nm next to it (Linux ships only llvm-nm-23 on PATH).
    list(JOIN CRUX_HOST_SANITIZERS " " crux_test_sanitizers)
    # These tests also copy agni away from the build tree. A relocated binary
    # needs the same explicit native tools as the staged installation.
    set_tests_properties(project-tool-${shard} PROPERTIES TIMEOUT 600
      ENVIRONMENT "CRUX_TEST_SHARD=${shard}/3;CRUX_TEST_SANITIZERS=${crux_test_sanitizers}")
    if(agni_stage_args)
      get_property(project_native_tools TEST stage-install PROPERTY ENVIRONMENT)
      set_property(TEST project-tool-${shard} APPEND PROPERTY ENVIRONMENT ${project_native_tools})
    else()
      set_property(TEST project-tool-${shard} APPEND PROPERTY ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG}")
    endif()
    list(APPEND CRUX_FAST_SHARDS project-tool-${shard})
  endforeach()
  add_test(NAME formatter COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_formatter.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-formatter-work")
  foreach(shard RANGE 3)
    add_test(NAME lsp-${shard} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-work-${shard}")
    set_tests_properties(lsp-${shard} PROPERTIES TIMEOUT 300 ENVIRONMENT CRUX_TEST_SHARD=${shard}/4)
    list(APPEND CRUX_FAST_SHARDS lsp-${shard})
  endforeach()
  # C bench 8: the real bounds.hpp semantic token cap (200000), ~10 s Debug -> full tier only.
  add_test(NAME lsp-semantic-cap COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-semantic-cap-work"
    LspTests.test_semantic_tokens_cut_at_the_real_cap)
  set_tests_properties(lsp-semantic-cap PROPERTIES LABELS slow TIMEOUT 300 ENVIRONMENT CRUX_SLOW_TESTS=1
                       FAIL_REGULAR_EXPRESSION "skipped")
  # C bench 8b: rename over the real max_rename_edits cap (100001 sites), ~8 s Debug -> full tier.
  add_test(NAME lsp-rename-cap COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-rename-cap-work"
    LspTests.test_rename_over_the_edit_cap_is_refused_whole)
  set_tests_properties(lsp-rename-cap PROPERTIES LABELS slow TIMEOUT 300 ENVIRONMENT CRUX_SLOW_TESTS=1
                       FAIL_REGULAR_EXPRESSION "skipped")
  add_test(NAME lsp-bench COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp_bench.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-bench-work")
  set_tests_properties(lsp-bench PROPERTIES TIMEOUT 300)
  # Root recheck equivalence (R3c.2, D241-D244): seeded edit sequences, each edit's analysis
  # equal to a fresh full one; non-import edits recheck one unit. Fast tier: 50 sequences (plus the
  # fixed bounded / cancelled cases); lsp-incremental-full (not "fast": G3 full ctest, phase ends)
  # runs the full 300 (history.md#gate-speed-t1 ### 8).
  add_test(NAME lsp-incremental COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp_incremental.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-incremental-work" --sequences 50)
  set_tests_properties(lsp-incremental PROPERTIES TIMEOUT 300)
  add_test(NAME lsp-incremental-full COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lsp_incremental.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-lsp-incremental-full-work" --sequences 300)
  set_tests_properties(lsp-incremental-full PROPERTIES TIMEOUT 600)
  # Editor grammars (Tree-sitter + TextMate) parse the syntax corpus without ERROR nodes (R3 D219).
  # Missing npm dependencies (`npm ci` in editors/tree-sitter-agni and editors/vscode) make the
  # script exit 77: CTest reports a skip (unvalidated), never a pass.
  add_test(NAME editor-grammars COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-editor-grammars.py" --vscode --skip-if-unavailable)
  set_tests_properties(editor-grammars PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
  # Zed extension.toml grammar / language-server names match the language configs and the
  # Tree-sitter grammar name (R3b.7b; stdlib only, so it never skips).
  add_test(NAME editor-manifests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_editor_manifests.py")
  set_tests_properties(editor-manifests PROPERTIES LABELS fast)
  add_test(NAME agni-migration COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_agni_migration.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-agni-migration-work")
  set_tests_properties(agni-migration PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME migrate-fixit COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_migrate_fixit.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-migrate-fixit-work")
  set_tests_properties(migrate-fixit PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME lc4a-containers COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc4a_containers.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(lc4a-containers PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME stringview-eq COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_stringview_eq.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(stringview-eq PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME l4-5-manifest COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_5_manifest.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l4-5-manifest-work")
  set_tests_properties(l4-5-manifest PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME l4-6-sqluuid-snapshot COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_6_sqluuid_snapshot.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l4-6-sqluuid-snapshot-work")
  set_tests_properties(l4-6-sqluuid-snapshot PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME l4-7-xpkg-inline COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_7_xpkg_inline.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l4-7-xpkg-inline-work")
  set_tests_properties(l4-7-xpkg-inline PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME veyl-model-export COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_veyl_export.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(veyl-model-export PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME veyl-project COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_veyl_project.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(veyl-project PROPERTIES LABELS integration TIMEOUT 600 SKIP_RETURN_CODE 77)
  add_test(NAME l0-4-daemon-ast COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l0_4_daemon_ast.py"
    "$<TARGET_FILE:crux-ast-codec-tests>" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l0-4-daemon-ast-work")
  set_tests_properties(l0-4-daemon-ast PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME l5-0-comdat COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_0_comdat.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l5-0-comdat-work")
  set_tests_properties(l5-0-comdat PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME l10-2-block-on COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_2_block_on.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l10-2-block-on PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l10-6a-combinators COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_6a_combinators.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l10-6a-combinators PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l5-1b-link-demand COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_1b_link_demand.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l5-1b-link-demand-work")
  set_tests_properties(l5-1b-link-demand PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME ld035-bufwriter COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ld035_bufwriter.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(ld035-bufwriter PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l10-1-async-diag COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_1_async_diag.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l10-1-async-diag-work")
  set_tests_properties(l10-1-async-diag PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME l9-3-backend-matrix COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l9_3_backend_matrix.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l9-3-backend-matrix-work")
  set_tests_properties(l9-3-backend-matrix PROPERTIES LABELS fast TIMEOUT 240)
  add_test(NAME lc3-lc6 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc3_lc6.py")
  set_tests_properties(lc3-lc6 PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
  add_test(NAME l7-12-surface COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_12_surface.py")
  set_tests_properties(l7-12-surface PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
  add_test(NAME l1-4-emit-deps COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l1_4_emit_deps.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l1-4-emit-deps-work")
  set_tests_properties(l1-4-emit-deps PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME ld033-error-trace COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ld033_error_trace.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-ld033-error-trace-work")
  set_tests_properties(ld033-error-trace PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME l5-4-contract-cards COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_4_contract_cards.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l5-4-contract-cards PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME l8-2-discard-lint COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l8_2_discard_lint.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l8-2-discard-lint-work")
  set_tests_properties(l8-2-discard-lint PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME l8-1-papercuts COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l8_1_papercuts.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l8-1-papercuts PROPERTIES LABELS fast TIMEOUT 180)
  add_test(NAME l4-2-effect-replay COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_2_effect_replay.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-l4-2-effect-replay-work")
  set_tests_properties(l4-2-effect-replay PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l5-1a-import-hygiene COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_1a_import_hygiene.py")
  set_tests_properties(l5-1a-import-hygiene PROPERTIES LABELS fast TIMEOUT 180
    ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
  add_test(NAME l5-2-export-index COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_2_export_index.py")
  set_tests_properties(l5-2-export-index PROPERTIES LABELS fast TIMEOUT 240
    ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
  add_test(NAME l5-3-decl-only-std COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_3_decl_only_std.py")
  set_tests_properties(l5-3-decl-only-std PROPERTIES LABELS fast TIMEOUT 240
    ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
  add_test(NAME l7-6-cleanup-hovers COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_6_cleanup_and_hovers.py")
  set_tests_properties(l7-6-cleanup-hovers PROPERTIES LABELS fast TIMEOUT 240
    ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
  add_test(NAME l10-3-task-cx COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_3_task_cx.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l10-3-task-cx PROPERTIES LABELS fast TIMEOUT 240)
  add_test(NAME l10-7-cancellation COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_7_cancellation.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l10-7-cancellation PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l10-6c-group-local COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_6c_group_local.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l10-6c-group-local PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l10-9-not-across-await COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_9_not_across_await.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l10-9-not-across-await PROPERTIES LABELS fast TIMEOUT 240)
  add_test(NAME ld039-borrowed-errors COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ld039_borrowed_errors.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(ld039-borrowed-errors PROPERTIES LABELS fast TIMEOUT 240)
  add_test(NAME l10-11-runtime COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_11_runtime.py")
  set_tests_properties(l10-11-runtime PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
  add_test(NAME l7-3-closure-typing COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_3_closure_typing.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l7-3-closure-typing PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l7-4-l7-7-fnonce-defer COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_4_l7_7_fnonce_defer.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l7-4-l7-7-fnonce-defer PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l7-5-result-adapters COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_5_result_adapters.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l7-5-result-adapters PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l5-6-consolidation COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_6_consolidation.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l5-6-consolidation PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME lc4-safety-lint COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc4_safety_lint.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(lc4-safety-lint PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l7-8-l7-11-ldx4 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_8_l7_11_ldx4.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l7-8-l7-11-ldx4 PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l4-2b-partition-memo COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_2b_partition_memo.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l4-2b-partition-memo PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l-own-7-from-lint COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_own_7_from_lint.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l-own-7-from-lint PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l7-10-callable-hygiene COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_10_callable_hygiene.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l7-10-callable-hygiene PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l5-5-naming COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_5_naming.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l5-5-naming PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l4-3-instance-verdict-cache COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_3_instance_verdict_cache.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l4-3-instance-verdict-cache PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME lc7-d-bucket COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc7_d_bucket.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(lc7-d-bucket PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME lc8-interior-mut COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc8_interior_mut.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(lc8-interior-mut PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l-own-7-union-default COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_own_7_union_default.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l-own-7-union-default PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l10-5-async-borrow-defer COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_5_async_borrow_defer.py")
  set_tests_properties(l10-5-async-borrow-defer PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
  add_test(NAME l10-4-pin-parser COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_4_pin_parser.py")
  set_tests_properties(l10-4-pin-parser PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
  add_test(NAME l10-4-pinning-matrix COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_4_pinning_matrix.py")
  set_tests_properties(l10-4-pinning-matrix PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
  add_test(NAME l10-8-defer-await COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_8_defer_await.py")
  set_tests_properties(l10-8-defer-await PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
  add_test(NAME lc5-sealed-contracts COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc5_sealed_contracts.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(lc5-sealed-contracts PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l-dx-7-l7-2-stdlib COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_dx_7_l7_2_stdlib.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l-dx-7-l7-2-stdlib PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l5-7-driver-decoupling COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l5_7_driver_decoupling.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l5-7-driver-decoupling PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME lc7-const-constructors COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lc7_const_constructors.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(lc7-const-constructors PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l-dx-3-derived-ops COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_dx_3_derived_ops.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l-dx-3-derived-ops PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l-dx-6-own-interface-any COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_dx_6_own_interface_any.py")
  set_tests_properties(l-dx-6-own-interface-any PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
  add_test(NAME l10-6b-async-let COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_6b_async_let.py")
  set_tests_properties(l10-6b-async-let PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
  add_test(NAME l7-9-ffi-callback COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_9_ffi_callback.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l7-9-ffi-callback PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l7-10-callable-fails COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_10_callable_fails.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l7-10-callable-fails PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l4-10-body-result COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_10_body_result.py")
  set_tests_properties(l4-10-body-result PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
  add_test(NAME l4-9-pkg-snapshot COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_9_pkg_snapshot.py")
  set_tests_properties(l4-9-pkg-snapshot PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
  add_test(NAME l10-8-tls-close-notify COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_8_tls_close_notify.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l10-8-tls-close-notify PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l10-10-parser COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_10_parser.py")
  set_tests_properties(l10-10-parser PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
  add_test(NAME l10-10-async-ergonomics COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l10_10_async_ergonomics.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l10-10-async-ergonomics PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l4-4-split-surface COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l4_4_split_surface.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l4-4-split-surface PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l-own-8-receiver-view COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_own_8_receiver_view.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l-own-8-receiver-view PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l-own-5-borrowedness COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_own_5_borrowedness.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l-own-5-borrowedness PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l-own-6-borrowed-generics COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_own_6_borrowed_generics.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l-own-6-borrowed-generics PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l-dx-7-exclusive-for COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l_dx_7_exclusive_for.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l-dx-7-exclusive-for PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME l7-2-deref COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_l7_2_deref.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(l7-2-deref PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME g0-14-16-2-6-std COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g0_14_g0_16_g2_6_std.py")
  set_tests_properties(g0-14-16-2-6-std PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_CLI=$<TARGET_FILE:agni>")
  add_test(NAME g2-7-data-formats COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g2_7_data_formats.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(g2-7-data-formats PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME g5-1-http-core COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g5_1_http_core.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(g5-1-http-core PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME g5-1-async-server COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g5_1_async_server.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(g5-1-async-server PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME g0-3-c-import COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g0_3_c_import.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(g0-3-c-import PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME g0-3-c-import-project COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g0_3_c_import_project.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(g0-3-c-import-project PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME g0-3-vendor-bindings COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_g0_3_vendor_bindings.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(g0-3-vendor-bindings PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME registry-cli COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_registry_cli.py")
  set_tests_properties(registry-cli PROPERTIES LABELS fast TIMEOUT 300
    ENVIRONMENT "AGNI_BUILD_DIR=$<TARGET_FILE_DIR:agni>")
  # Exercise the shipped command, including the native console or pseudoterminal.
  foreach(suite IN ITEMS check_help check_diagnostics check_graph_warnings test_source_resolution)
    add_test(NAME agni-${suite} COMMAND "${Python3_EXECUTABLE}" -I
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/${suite}.py" "$<TARGET_FILE:agni>")
    set_tests_properties(agni-${suite} PROPERTIES LABELS fast TIMEOUT 300)
  endforeach()
  if(WIN32)
    set(terminal_test test_terminal_console.py)
  else()
    set(terminal_test test_terminal_pty.py)
  endif()
  add_test(NAME agni-terminal COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/${terminal_test}" "$<TARGET_FILE:agni>")
  set_tests_properties(agni-terminal PROPERTIES LABELS fast TIMEOUT 180)
  foreach(suite IN ITEMS test_release_payload test_install_payload)
    add_test(NAME agni-${suite} COMMAND "${Python3_EXECUTABLE}" -I
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/${suite}.py")
    set_tests_properties(agni-${suite} PROPERTIES LABELS fast TIMEOUT 180)
  endforeach()
  add_test(NAME agni-upgrade COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_upgrade.py" "$<TARGET_FILE:agni>")
  set_tests_properties(agni-upgrade PROPERTIES LABELS fast TIMEOUT 120)
  add_test(NAME p1-deferred-static-assert COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_p1_deferred_static_assert.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(p1-deferred-static-assert PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME fable-std-ergonomics COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fable_std_ergonomics.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(fable-std-ergonomics PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME fable-std-clone COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fable_std_clone.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(fable-std-clone PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME fable-std-display COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fable_std_display.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(fable-std-display PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME fable-lang-ergonomics-1 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fable_lang_ergonomics_1.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(fable-lang-ergonomics-1 PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME g0-compiler-batch2-bugs COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler_batch2_bugs.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(g0-compiler-batch2-bugs PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME fable-lang-ergonomics-3 COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_fable_lang_ergonomics_3.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(fable-lang-ergonomics-3 PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME as03-dead-surface COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_as03_dead_surface.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-as03-work")
  set_tests_properties(as03-dead-surface PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME as04-lint-and-fix COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_as04_lint_and_fix.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-as04-work")
  set_tests_properties(as04-lint-and-fix PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME lint-restrictions COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lint_restrictions.py" "$<TARGET_FILE:agni>")
  add_test(NAME project-policy COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_project_policy.py" "$<TARGET_FILE:agni>")
  add_test(NAME lint-idioms COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lint_idioms.py" "$<TARGET_FILE:agni>")
  add_test(NAME first-party-audit COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_first_party_audit.py")
  set_tests_properties(first-party-audit PROPERTIES LABELS fast)
  add_test(NAME first-party COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_first_party.py" "$<TARGET_FILE:agni>")
  set_tests_properties(lint-restrictions project-policy lint-idioms first-party PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME std-policy COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_std_policy.py" "$<TARGET_FILE:agni>")
  set_tests_properties(std-policy PROPERTIES LABELS slow TIMEOUT 1800 RUN_SERIAL TRUE)
  add_test(NAME std-qpack-static COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_std_qpack_static.py" "$<TARGET_FILE:agni>")
  set_tests_properties(std-qpack-static PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME as06-package-consumers COMMAND "${CMAKE_COMMAND}" -E env AGNI_TEST_NO_LOCALDB=1
    "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-as06-work"
    CompilerTests.test_package_benchmark_builds CompilerTests.test_sql_live_fixture_builds
    CompilerTests.test_std_sql_prepared_cursor_pool_savepoint CompilerTests.test_std_sql_tx_failure_semantics
    CompilerTests.test_std_sql_exec_args CompilerTests.test_std_sql_connection_not_share
    CompilerTests.test_std_sql_pool_lifecycle_and_recovery CompilerTests.test_std_sql_query_args_and_transaction_closure
    CompilerTests.test_std_sql_odbc_localdb_tx CompilerTests.test_std_sql_odbc_localdb_unicode_cache
    CompilerTests.test_std_sql_odbc_localdb_error_model CompilerTests.test_std_sql_odbc_localdb_row_ref)
  set_tests_properties(as06-package-consumers PROPERTIES LABELS fast TIMEOUT 1200)
  add_test(NAME as07-empty-slice COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_as07_empty_slice.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-as07-work")
  set_tests_properties(as07-empty-slice PROPERTIES LABELS fast TIMEOUT 300)
  add_test(NAME as11-params-regression COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_as11_params_regression.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-as11-work")
  set_tests_properties(as11-params-regression PROPERTIES LABELS fast TIMEOUT 300)
  # Benchmark project generator (docs/history.md#fast-builds step 1): 10 builds, so not "fast".
  # The C twin links with plain clang, so it gets the configured SDK paths ("|"-joined: a CMake
  # list would split into separate arguments; prefixed so an empty value is never dropped) and
  # passes without a vcvars shell.
  string(REPLACE ";" "|" CRUX_GEN_TEST_INCLUDE "${AGNI_HOST_INCLUDE}")
  string(REPLACE ";" "|" CRUX_GEN_TEST_LIB "${AGNI_HOST_LIB}")
  # Reference twins (step 2): optional toolchains; a missing one is reported and skipped.
  find_program(CRUX_BENCH_CARGO cargo)
  find_program(CRUX_BENCH_GO go)
  find_program(CRUX_BENCH_C3C c3c HINTS "C:/Program Files/c3")
  set(CRUX_BENCH_NINJA "")
  if(CMAKE_GENERATOR MATCHES "Ninja")
    set(CRUX_BENCH_NINJA "${CMAKE_MAKE_PROGRAM}")
  endif()
  set(CRUX_BENCH_TOOLS "ninja=${CRUX_BENCH_NINJA}" "cargo=$<$<BOOL:${CRUX_BENCH_CARGO}>:${CRUX_BENCH_CARGO}>"
    "go=$<$<BOOL:${CRUX_BENCH_GO}>:${CRUX_BENCH_GO}>" "c3c=$<$<BOOL:${CRUX_BENCH_C3C}>:${CRUX_BENCH_C3C}>")
  add_test(NAME gen-project COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gen_project.py" "$<TARGET_FILE:agni>" "${AGNI_CLANG}" "${CMAKE_CURRENT_BINARY_DIR}/test-gen-work" "include=${CRUX_GEN_TEST_INCLUDE}" "lib=${CRUX_GEN_TEST_LIB}" ${CRUX_BENCH_TOOLS})
  add_test(NAME host-lease COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_host_lease.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-host-lease-work")
  # P2 a2: harness children (agni fmt) die with the harness (orphans from a killed G2).
  add_test(NAME job-guard COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_job_guard.py")
  add_test(NAME check-cpp-tests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_check_cpp.py"
    "${CMAKE_CURRENT_BINARY_DIR}/test-check-cpp-work")
  # T2 (D-T2.2, D-T2.3): ctest shard selection covers every test / manual chapter exactly once.
  add_test(NAME ctest-shards COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ctest_shard.py")
  set_tests_properties(ctest-shards PROPERTIES LABELS fast TIMEOUT 60)
  add_test(NAME bench-units COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bench_units.py")
  add_test(NAME bench-incremental-harness COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/everyday/test_incremental.py")
  set_tests_properties(bench-incremental-harness PROPERTIES LABELS fast TIMEOUT 60)
  # gates.ps1 ext4 mirror (T1.2, D90): content compare + delete guard (containment, no symlinks, build*/ kept).
  add_test(NAME wsl-mirror COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wsl_mirror.py")
  # C batch 13: a relative WORK arg never lands in the caller's CWD (tests/work_dir.py).
  add_test(NAME features-inventory COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_features.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-features-work")
  set_tests_properties(features-inventory PROPERTIES LABELS fast TIMEOUT 600)
  if(NOT AGNI_LIBCLANG_LIBRARY)
    set_tests_properties(features-inventory PROPERTIES ENVIRONMENT "CRUX_TEST_NO_LIBCLANG=1")
  endif()
  add_test(NAME work-dirs COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_work_dirs.py")
  set_tests_properties(work-dirs PROPERTIES LABELS fast TIMEOUT 300)
  # gates.ps1 Get-TimeoutScale + host_timing.py scale_for_busy (G2 load flake, D337); only where pwsh is.
  find_program(AGNI_PWSH NAMES pwsh)
  if(AGNI_PWSH)
    add_test(NAME gates-timeout-scale COMMAND "${AGNI_PWSH}" -NoProfile -File
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gates_timeout_scale.ps1" "${Python3_EXECUTABLE}")
    set_tests_properties(gates-timeout-scale PROPERTIES LABELS fast TIMEOUT 60)
    # T2 (D-T2.5): heavy-gate slots serialize two holders, a bounded wait ends CONTENDED, a killed holder frees.
    add_test(NAME heavy-gate-lock COMMAND "${AGNI_PWSH}" -NoProfile -File
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_heavy_gate_lock.ps1" "${CMAKE_CURRENT_BINARY_DIR}/test-heavy-gate-lock-work")
    set_tests_properties(heavy-gate-lock PROPERTIES LABELS fast TIMEOUT 180)
  endif()
  # benchmark_runtime.py struct_step: the kernel loop must call step once per iteration (live
  # -O2 build + an inlined mutant that must fail).
  add_test(NAME runtime-struct-step COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_runtime_struct_step.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-runtime-struct-step-work")
  # Build benchmark end to end at 10k, one sample, O0 (the Debug agni as both A and B): every
  # scenario, every available twin, exits checked. Minutes, so not "fast".
  add_test(NAME bench-builds COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/benchmark_builds.py"
    --agni "$<TARGET_FILE:agni>" --baseline-agni "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/test-bench-work"
    --out "${CMAKE_CURRENT_BINARY_DIR}/test-bench-work/result.json" --label test --sizes 10k --opts O0 --samples 1
    --clang "${AGNI_CLANG}" "--ninja=${CRUX_BENCH_NINJA}" "--cargo=$<$<BOOL:${CRUX_BENCH_CARGO}>:${CRUX_BENCH_CARGO}>"
    "--go=$<$<BOOL:${CRUX_BENCH_GO}>:${CRUX_BENCH_GO}>" "--c3c=$<$<BOOL:${CRUX_BENCH_C3C}>:${CRUX_BENCH_C3C}>"
    "--include=${CRUX_GEN_TEST_INCLUDE}" "--lib=${CRUX_GEN_TEST_LIB}" --check
    --lease "${CMAKE_CURRENT_BINARY_DIR}/test-bench-work/host-lease.json" --lease-owner ctest)
  # Perf counter gate (fast-builds step 3): exact `--timings` counters of the 10k project (cold,
  # no-op, one-body) vs benchmarks/perf-gate/expected.json, ~5 s Debug. Label perf-gate:
  # .githooks/pre-push runs it after the core smoke set (C++ tier). The timed A/B part is not a ctest
  # (phase ends / by hand: scripts/perf_gate.py --timed).
  add_test(NAME perf-gate COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/perf_gate.py"
    --agni "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/perf-gate-work")
  set_tests_properties(perf-gate PROPERTIES LABELS perf-gate)
  # Differential incremental-build fuzz (P1c 16): the committed regressions, then 10 seeded
  # sequences on a small generated project, incremental vs clean after every op. The 500-sequence
  # 10k run is a phase-end job (scripts/incremental_fuzz.py, log under tests/fuzz/incremental/).
  add_test(NAME incremental-fuzz-smoke COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/incremental_fuzz.py"
    --agni "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/incremental-fuzz-work"
    --replay "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/incremental/regressions.json"
    --sequences 10 --max-ops 4 --lines 1500 --modules 5 --flags --reexport --static --conform --annotations)
  set_tests_properties(incremental-fuzz-smoke PROPERTIES LABELS fast)
  # Replay semantics with a stubbed build: a regression replays under its recorded max_ops and ops.
  add_test(NAME incremental-fuzz-replay COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_incremental_fuzz.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/incremental-fuzz-replay-work")
  set_tests_properties(incremental-fuzz-replay PROPERTIES LABELS fast)
  # The gate's own tests: drift / corrupt fixtures, slow-hook parse, slowed candidate (timed, no
  # lease), clean counter pass. ~1 min. The timed A/A pass + seeded 10% slowdown (~5 min) is always
  # skipped here; perf-gate-timed (label perf-timed) runs it only with CRUX_TIMED_TESTS=1 (phase
  # ends). Exact CPU time, paired: no host lease, any load (D194).
  add_test(NAME perf-gate-tests COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_gate.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-perf-gate-work")
  set_tests_properties(perf-gate-tests PROPERTIES ENVIRONMENT CRUX_TIMED_TESTS=0)
  add_test(NAME perf-gate-timed COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_gate.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-perf-gate-timed-work" EndToEnd.test_timed_gate_passes_clean)
  set_tests_properties(perf-gate-timed PROPERTIES LABELS perf-timed
    SKIP_REGULAR_EXPRESSION "skipped 'CRUX_TIMED_TESTS=1 not set")
  # Perf architecture tracks 1-4: single-binary test harness, fast-x64 coverage, daemon RAM cache, sig-only + ThinLTO cache.
  add_test(NAME perf-single-binary-test COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_single_binary_test.py")
  set_tests_properties(perf-single-binary-test PROPERTIES LABELS fast ENVIRONMENT "AGNI_BIN=$<TARGET_FILE:agni>")
  add_test(NAME perf-fast-x64 COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_fast_x64.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-perf-fast-x64-work")
  set_tests_properties(perf-fast-x64 PROPERTIES LABELS fast)
  add_test(NAME perf-daemon-warm COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_daemon_warm.py"
    "$<TARGET_FILE:agni>")
  set_tests_properties(perf-daemon-warm PROPERTIES LABELS fast)
  add_test(NAME perf-incremental-sig COMMAND "${Python3_EXECUTABLE}" -I
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_perf_incremental_sig.py")
  set_tests_properties(perf-incremental-sig PROPERTIES LABELS fast ENVIRONMENT "AGNI_BUILD_DIR=${CMAKE_CURRENT_BINARY_DIR}")
  # Reference borrow model differential (history.md#r4-foundations R4a a2, D108): seeded core-subset
  # programs, Python model vs `agni check`. unsound (compiler accepts, model rejects) = 0;
  # imprecise / over-strict <= tests/borrow_model/baseline.json. Fast: 300 seeds; slow: 20k.
  add_test(NAME borrow-model COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_borrow_model.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-model-work" --tier fast)
  set_tests_properties(borrow-model PROPERTIES LABELS fast PROCESSORS 4)
  # R4a+ sp1 harness (history.md#borrow-sparse): AGNI_INTERNAL_BORROW_LOG hook, tests/borrow_diff.py, borrow_shapes.py,
  # scripts/borrow_bench.py.
  add_test(NAME borrow-harness COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_borrow_harness.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-harness-work")
  set_tests_properties(borrow-harness PROPERTIES LABELS fast)
  # R4a+ sp6b (history.md#borrow-sparse): same binary, dense engine (AGNI_INTERNAL_BORROW_DENSE=1) vs the opt-in
  # sp6 engine (the default since sp6j) over the borrow_diff corpora; any hard difference fails.
  # Fast = the fast model tier; slow = the model's slow tier (like borrow-model-slow).
  add_test(NAME borrow-diff COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/borrow_diff.py"
    --oracle "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-diff-work" --tier fast --jobs 4)
  set_tests_properties(borrow-diff PROPERTIES LABELS fast TIMEOUT 1200 PROCESSORS 4)
  add_test(NAME borrow-diff-slow COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/borrow_diff.py"
    --oracle "$<TARGET_FILE:agni>" --work "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-diff-slow-work" --tier slow --jobs 4)
  set_tests_properties(borrow-diff-slow PROPERTIES LABELS slow TIMEOUT 3600 PROCESSORS 4)
  add_test(NAME borrow-model-slow COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_borrow_model.py"
    "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-borrow-model-slow-work" --tier slow)
  set_tests_properties(borrow-model-slow PROPERTIES LABELS slow TIMEOUT 1800 PROCESSORS 4)
  # A few end-to-end compiles (codegen, link, run, diagnostics, cache) for the pre-push subset.
  # CONFIGURATIONS Fast keeps it out of a plain ctest run (conformance already covers these);
  # only `ctest -C Fast -L fast` (scripts/gates.ps1 G2) runs it.
  # T2 (D-T2.3): 3 shards (CRUX_TEST_SHARD=i/n over the listed names, each once; G2 pole was 150 s).
  set(CRUX_SMOKE_SHARDS "")
  foreach(shard RANGE 2)
  add_test(NAME conformance-smoke-${shard} CONFIGURATIONS Fast COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-smoke-work-${shard}"
    CompilerTests.test_scalar_programs CompilerTests.test_negative_cases CompilerTests.test_doc_checks CompilerTests.test_doc_json CompilerTests.test_runtime_checks
    CompilerTests.test_grouped_failure_contracts CompilerTests.test_doc_interface_signatures CompilerTests.test_std_decoder_mask_and_decimal_writer
    CompilerTests.test_local_module_execution CompilerTests.test_cache_invalidation
    CompilerTests.test_aggregate_copy_semantics CompilerTests.test_aggregate_branch_values
    CompilerTests.test_aggregate_ir_gate CompilerTests.test_aggregate_scratch_reuse
    CompilerTests.test_borrow_work_counter CompilerTests.test_std_sources_check_as_root
    CompilerTests.test_std_arraylist_differential CompilerTests.test_std_string_lossy_differential)
  # R5.4b / R5.5b: the ArrayList (10^5 sequences) and String lossy (10^6 inputs) differentials
  # run in full in the conformance run, fewer here.
  set_tests_properties(conformance-smoke-${shard} PROPERTIES ENVIRONMENT
    "CRUX_ARRAYLIST_SEQUENCES=2000;CRUX_LOSSY_INPUTS=5000;CRUX_TEST_SHARD=${shard}/3")
  list(APPEND CRUX_SMOKE_SHARDS conformance-smoke-${shard})
  endforeach()
  # D115 / D466: the generic instance tests again with every instance rechecked (substitution
  # complete + borrow check of the substituted body).
  add_test(NAME generic-recheck COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_compiler.py" "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-generic-recheck-work"
    CompilerTests.test_generic_instances_lowered CompilerTests.test_generic_instances_cleanup
    CompilerTests.test_generic_instance_foreign_impl CompilerTests.test_generic_instance_cache
    CompilerTests.test_generic_instance_impl_bound)
  set_tests_properties(generic-recheck PROPERTIES ENVIRONMENT AGNI_INTERNAL_RECHECK_INSTANCES=1)
  # "fast" = everything but the full conformance run; scripts/gates.ps1 G2 runs ctest -C Fast -L fast.
  set_tests_properties(type-parser doc-comment resolution-spans doc-markdown utf8-core utf8-oracle target-model analysis-cancel arch-table hash layout-vs-llvm ir-failure ir-builder llvm-smoke llvm-sink process-capture lowering-escapes llvm-vendor compiler-rt-vendor llvm-libc-vendor core-math-vendor runtime-embed build-id find-libclang ${CRUX_FAST_SHARDS}
    formatter borrow-regions lsp-interval-index lsp-bench lsp-incremental editor-grammars ${CRUX_SMOKE_SHARDS} generic-recheck host-lease job-guard check-cpp-tests bench-units wsl-mirror runtime-struct-step PROPERTIES LABELS fast)
  # Phase 3/4B harness isolation: default AGNI_STD_CACHE=off on every ctest so tests never read
  # or pollute the user's global stdlib cache (tests exercising StdlibCache set an explicit
  # scratch AGNI_STD_CACHE per subprocess). APPEND keeps each test's own ENVIRONMENT.
  get_property(crux_all_tests DIRECTORY PROPERTY TESTS)
  # std-snapshot-threads sets its own scratch AGNI_STD_CACHE (an appended =off would win).
  set(crux_std_cache_off_tests ${crux_all_tests})
  list(REMOVE_ITEM crux_std_cache_off_tests std-snapshot-threads)
  set_property(TEST ${crux_std_cache_off_tests} APPEND PROPERTY ENVIRONMENT AGNI_STD_CACHE=off)
  # D152: TSan runs every compile ~3-10x slower and unevenly by phase, so tests scale their absolute CPU-time
  # bounds by this factor and gate scaling by work units instead of CPU ratios. Unset (= 1) in every other
  # build: no bound moves outside the sanitizer build. APPEND keeps each test's own ENVIRONMENT.
  if(AGNI_SANITIZE_THREAD)
    set_property(TEST ${crux_all_tests} APPEND PROPERTY ENVIRONMENT CRUX_SANITIZER_CPU_FACTOR=3)
  endif()
  # T2 (D-T2.7): ctest -j starts tests in descending COST. Its measured history (Testing/Temporary/
  # CTestCostData.txt) is empty in every fresh worktree build, so without a hint the long suites start in
  # test-number order and the tail of G3 is one long test running alone. Seconds from a contended -j 8 G3
  # (history.md#gate-speed-t1 `### T2`); only the order matters, history replaces them after a full run.
  set(crux_test_costs
    conformance-0 800 conformance-1 800 conformance-2 800 conformance-3 800 conformance-4 800 conformance-5 800
    ir-sink-equivalence-0 600 ir-sink-equivalence-1 600 ir-sink-equivalence-2 600 ir-sink-equivalence-3 600
    ir-sink-equivalence-4 600 ir-sink-equivalence-5 600 ir-sink-equivalence-6 600 ir-sink-equivalence-7 600
    borrow-diff-slow 870 gen-project 535 lsp-incremental-full 500 vendor-repro-net 430
    vendor-aws-lc-upstream 370 bench-builds 350 borrow-harness 270 fmt-cx-layout 270 vendor-curl 265
    project-tool-2 230 borrow-model-slow 200 bind-c-sdk 185
    # G2 (fast) poles: the smoke shards finished last in a -j 8 G2 without hints.
    borrow-harness 150 c-struct-twins 120 conformance-smoke-0 120 conformance-smoke-1 120 conformance-smoke-2 120
    manual-doctest-0 100 manual-doctest-1 100 manual-doctest-2 100 manual-doctest-3 100 fmt-cx-render 100)
  while(crux_test_costs)
    list(POP_FRONT crux_test_costs crux_cost_name crux_cost_seconds)
    if(TEST ${crux_cost_name})
      set_tests_properties(${crux_cost_name} PROPERTIES COST ${crux_cost_seconds})
    endif()
  endwhile()
  # T2 (D-T2.9): tests whose check reads the machine itself run alone under ctest -j: litmus needs its
  # threads on CPUs at once (IRIW >= 20000 rounds in its time box), borrow-scaling compares CPU of two
  # sizes (6.56 > 6 with the small side at the 0.05 s floor), lsp-rename-cap waits on a 100000-edit rename.
  # Each failed once in a -j 8 G3 beside the suite shards; alone (9 / 17 / 21 s serial) they keep the
  # same checks.
  foreach(crux_alone litmus borrow-scaling lsp-rename-cap)
    if(TEST ${crux_alone})
      set_tests_properties(${crux_alone} PROPERTIES RUN_SERIAL ON)
    endif()
  endforeach()
endif()
