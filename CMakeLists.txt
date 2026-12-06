cmake_minimum_required(VERSION 3.5...3.29)

set(TARGET_NAME web)
project(${TARGET_NAME})

include_directories(src/include)

# The web UI (HTML/CSS/JS in web/) is compiled into the extension, so the
# server needs no files at run time and no JavaScript toolchain at build time.
file(GLOB WEB_ASSET_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/web/*")
set(WEB_ASSETS_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/web_assets.cpp")
add_custom_command(
  OUTPUT "${WEB_ASSETS_SOURCE}"
  COMMAND
    ${CMAKE_COMMAND} "-DASSET_DIR=${CMAKE_CURRENT_SOURCE_DIR}/web"
    "-DOUTPUT=${WEB_ASSETS_SOURCE}" -P
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_assets.cmake"
  DEPENDS ${WEB_ASSET_FILES} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_assets.cmake"
  COMMENT "Embedding web UI assets")

set(EXTENSION_SOURCES
    src/web_extension.cpp
    src/web_server.cpp
    src/query_runner.cpp
    src/notebook_store.cpp
    src/mcp.cpp
    src/json.cpp
    "${WEB_ASSETS_SOURCE}")

if(COMMAND build_extension_library)
  build_extension_library(${TARGET_NAME} ${EXTENSION_SOURCES})
else()
  build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
  build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})
endif()

install(
  TARGETS ${TARGET_NAME}_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
