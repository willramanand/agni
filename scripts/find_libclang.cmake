# RF1.h (F-003): a distro libclang package without its -dev symlink ships only versioned sonames
# (Ubuntu 24.04 llvm-23: libclang-23.so.23 and libclang-23.so.1, no libclang-23.so), which
# find_library never matches. agni_find_versioned_libclang(<out> <dir>...) looks for them by
# exact name; <out> is the first one found or "" (agni bind-c dlopens the path at run time).
function(agni_find_versioned_libclang out)
  # find_file skips the search when the result variable is already set (also one inherited from
  # the caller's scope), so it gets a private name, cleared first.
  unset(agni_libclang_soname)
  find_file(agni_libclang_soname NAMES libclang-23.so.23 libclang-23.so.1 libclang.so.23 libclang.so.1
            HINTS ${ARGN} NO_DEFAULT_PATH NO_CACHE)
  if(NOT agni_libclang_soname)
    set(agni_libclang_soname "")
  endif()
  set(${out} "${agni_libclang_soname}" PARENT_SCOPE)
endfunction()
