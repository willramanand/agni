install(TARGETS agni RUNTIME DESTINATION bin)
install(DIRECTORY "${AGNI_STDLIB_DIR}/" DESTINATION share/agni/stdlib FILES_MATCHING PATTERN "*.agni")
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/agents/" DESTINATION share/agni/agents FILES_MATCHING PATTERN "*.json")
# H1.3b debugger formatters (docs/history.md#toolchain "Debugger formatters").
install(FILES runtime/debug/agni.natvis runtime/debug/agni_lldb.py runtime/debug/agni_gdb.py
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
# looks there, platform/vendor_catalog.cc VendorRootFor). Empty / absent stage = no vendored libs shipped.
set(AGNI_VENDOR_STAGE "${CMAKE_CURRENT_BINARY_DIR}/vendor-stage" CACHE PATH "Staged vendored C libraries")
cmake_path(CONVERT "${AGNI_VENDOR_STAGE}" TO_CMAKE_PATH_LIST AGNI_INSTALL_VENDOR_STAGE NORMALIZE)
install(DIRECTORY "${AGNI_INSTALL_VENDOR_STAGE}/" DESTINATION lib/agni/vendor OPTIONAL)
