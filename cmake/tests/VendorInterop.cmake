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
# H7.7 stop rule: every agni_math_* archive member links without libc (errno / TLS / libm).
if(AGNI_INT128_ARCHIVE AND AGNI_LLVM_NM)
  add_test(NAME math-archive COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_math_archive.py"
    "${AGNI_LLVM_NM}" "${AGNI_INT128_ARCHIVE}")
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
set(agni_vendor_net_libs nghttp2)
if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
  list(APPEND agni_vendor_net_libs c-ares)
endif()
if(WIN32)
  list(APPEND agni_vendor_net_libs curl)
endif()
set(AGNI_VENDOR_REPRO_NET aws-lc ${agni_vendor_net_libs})
add_test(NAME vendor-repro-net COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_repro.py"
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-repro-net" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache"
  ${AGNI_VENDOR_REPRO_NET})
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
add_test(NAME vendor-aws-lc-pqc COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_aws_lc_pqc.py"
  "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-aws-lc-pqc" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
set_tests_properties(vendor-aws-lc-pqc PROPERTIES LABELS "vendor;network" TIMEOUT 900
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
foreach(lib IN LISTS agni_vendor_net_libs)
  add_test(NAME vendor-${lib} COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/vendor/test_vendor_net.py"
    ${lib} "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-${lib}" "${CMAKE_CURRENT_BINARY_DIR}/vendor-cache")
  set_tests_properties(vendor-${lib} PROPERTIES LABELS "vendor;network" TIMEOUT 600
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
endforeach()
# Vendored C step 6 slice 1 (D-C32): link inputs (closure, order, each once) + notices.
add_executable(agni-link-demand-tests tests/probes/LinkDemandsTests.cpp src/driver/LinkDemands.cpp)
target_link_libraries(agni-link-demand-tests PRIVATE agni_frontend)
agni_host_core(agni-link-demand-tests)
add_test(NAME link-demands COMMAND agni-link-demand-tests)
set_tests_properties(link-demands PROPERTIES LABELS "fast;vendor" ENVIRONMENT "AGNI_INTERNAL_VENDOR_LINKS=")

add_executable(agni-vendor-link-tests tests/VendorLinkTests.cpp)
target_link_libraries(agni-vendor-link-tests PRIVATE agni_link)
agni_host_core(agni-vendor-link-tests)
add_test(NAME vendor-link COMMAND agni-vendor-link-tests "${CMAKE_CURRENT_BINARY_DIR}/test-vendor-link")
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
  "$<TARGET_FILE:agni>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-struct-twins" "$<TARGET_FILE:agni-c-abi-probe>")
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
    ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR};AGNI_TEST_LIBCLANG=${AGNI_LIBCLANG_LIBRARY}")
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
add_executable(agni-c-abi-probe tests/CAbiProbeTests.cpp)
target_link_libraries(agni-c-abi-probe PRIVATE agni_frontend agni_codegen agni_lowering)
agni_host_core(agni-c-abi-probe)
add_test(NAME c-abi-ir COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_scalars.py"
  --ir-only "$<TARGET_FILE:agni-c-abi-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-abi-ir")
set_tests_properties(c-abi-ir PROPERTIES LABELS "fast;interop" TIMEOUT 300
  ENVIRONMENT "AGNI_CLANG=${AGNI_CLANG};AGNI_LLVM_AR=${AGNI_LLVM_AR}")
# H9.1b (D-C67): variadic call shapes of all six targets vs clang IR (N9).
add_test(NAME c-variadic-ir COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/tests/interop_twins/test_c_variadics.py"
  --ir-only "$<TARGET_FILE:agni-c-abi-probe>" "${CMAKE_CURRENT_BINARY_DIR}/test-c-variadic-ir")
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
