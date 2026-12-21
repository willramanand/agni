set(AGNI_FMT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/tools/fmt-cx")
file(GLOB AGNI_FORMATTER_SOURCES CONFIGURE_DEPENDS "${AGNI_FMT_ROOT}/*.agni")
set(AGNI_FMT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/formatter/$<CONFIG>")
set(AGNI_FMT_ARCHIVE "${CMAKE_STATIC_LIBRARY_PREFIX}agni_fmt${CMAKE_STATIC_LIBRARY_SUFFIX}")
add_custom_command(
  OUTPUT "${AGNI_FMT_DIR}/${AGNI_FMT_ARCHIVE}" "${AGNI_FMT_DIR}/agni_fmt.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${AGNI_FMT_DIR}"
  COMMAND agni_bootstrap build "${AGNI_FMT_ROOT}/lib.agni" --lib static --no-daemon --language=2026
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
