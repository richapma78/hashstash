cmake_minimum_required(VERSION 3.20)
# macOS: the oldest system the programs run on, unless the caller says otherwise
# (it has to be set before project()). For one build that runs on both Apple
# and Intel Macs: -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"
if(NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET AND NOT DEFINED ENV{MACOSX_DEPLOYMENT_TARGET})
  set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Oldest macOS the programs run on")
endif()
project(hashstash VERSION 0.2.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Where "cmake --install" puts the programs when nothing else is asked for:
# /opt/hashstash on macOS and Linux (bin/ in it goes on the PATH, see docs/INSTALL.md).
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT AND NOT WIN32)
  set(CMAKE_INSTALL_PREFIX "/opt/hashstash" CACHE PATH "Where cmake --install puts hashstash" FORCE)
endif()
# Where a hub says the source can be cloned from, for a machine it has no build for.
set(HS_SOURCE_URL "https://github.com/richapma78/hashstash.git" CACHE STRING "Where this source is published")
# Tells two builds of one release apart (hs version; a hub compares clients by it).
if(NOT HS_BUILD_STAMP)
  string(TIMESTAMP HS_BUILD_STAMP_NOW "%Y%m%d.%H%M" UTC)
else()
  set(HS_BUILD_STAMP_NOW "${HS_BUILD_STAMP}")
endif()

include(cmake/deps.cmake)

# The help pages: everything in docs/ goes into the programs (web/help.h).
file(GLOB HS_DOC_PATHS CONFIGURE_DEPENDS docs/*.md docs/*.html docs/*.css)
set(HS_DOC_NAMES "")
foreach(doc ${HS_DOC_PATHS})
  get_filename_component(doc_name ${doc} NAME)
  list(APPEND HS_DOC_NAMES ${doc_name})
endforeach()
list(SORT HS_DOC_NAMES)
string(REPLACE ";" "|" HS_DOC_ARG "${HS_DOC_NAMES}")
set(HS_HELP_DOCS_CPP ${CMAKE_CURRENT_BINARY_DIR}/generated/help_docs.cpp)
add_custom_command(OUTPUT ${HS_HELP_DOCS_CPP}
  COMMAND ${CMAKE_COMMAND} -DOUT=${HS_HELP_DOCS_CPP} -DDOCS_DIR=${CMAKE_CURRENT_SOURCE_DIR}/docs
          "-DFILES=${HS_DOC_ARG}" -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_docs.cmake
  DEPENDS ${HS_DOC_PATHS} cmake/embed_docs.cmake
  COMMENT "Putting docs/ into the help pages" VERBATIM)

# ---- core library -----------------------------------------------------------
file(GLOB_RECURSE HS_LIB_SOURCES CONFIGURE_DEPENDS
  src/core/*.cpp src/lang/*.cpp src/ops/*.cpp src/mcp/*.cpp src/hub/*.cpp src/web/*.cpp)
add_library(hashstash STATIC ${HS_LIB_SOURCES} ${HS_HELP_DOCS_CPP})
set_source_files_properties(src/core/version.cpp PROPERTIES COMPILE_DEFINITIONS HS_BUILD_STAMP="${HS_BUILD_STAMP_NOW}")
target_include_directories(hashstash PUBLIC src)
target_link_libraries(hashstash PUBLIC hs_sqlite hs_blake3 hs_treesitter hs_json hs_httplib)
target_compile_definitions(hashstash PUBLIC HS_VERSION="${PROJECT_VERSION}")
if(MSVC)
  target_compile_options(hashstash PRIVATE /W4 /utf-8)
else()
  target_compile_options(hashstash PRIVATE -Wall -Wextra)
endif()
if(WIN32)
  target_link_libraries(hashstash PUBLIC ws2_32 iphlpapi ole32 oleaut32 uuid shell32 mpr)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(hashstash PUBLIC Threads::Threads)
endif()

# ---- programs ---------------------------------------------------------------
add_executable(hs src/cli/main.cpp)
target_link_libraries(hs PRIVATE hashstash)
if(MINGW)
  target_link_options(hs PRIVATE -static)
endif()

add_executable(hshub src/server/main.cpp)
target_link_libraries(hshub PRIVATE hashstash)
target_compile_definitions(hshub PRIVATE HS_SOURCE_URL="${HS_SOURCE_URL}")
if(MINGW)
  target_link_options(hshub PRIVATE -static)
endif()

# ---- installing and handing out --------------------------------------------
# cmake --install <build dir>            the programs into <prefix>/bin
include(GNUInstallDirs)
install(TARGETS hs hshub RUNTIME DESTINATION bin)
install(FILES LICENSE.md LICENSING.md DESTINATION share/hashstash)
install(DIRECTORY docs/ DESTINATION share/hashstash/docs FILES_MATCHING PATTERN "*.md")
if(APPLE)
  # The published source carries no executable bits: set them here.
  install(DIRECTORY tools/macos/ DESTINATION share/hashstash/macos
    FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
endif()
# cmake --build <build dir> --target clients
#   <build dir>/clients/<program>-<platform>[.exe] and <file>.json for each: what a hub
#   on another system needs in its "clients" folder to hand this build out (hub/dist.h).
add_custom_target(clients
  COMMAND ${CMAKE_COMMAND} -DHS=$<TARGET_FILE:hs> -DHSHUB=$<TARGET_FILE:hshub>
          -DOUT=${CMAKE_CURRENT_BINARY_DIR}/clients -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/clients.cmake
  DEPENDS hs hshub
  COMMENT "Naming the programs for a hub's clients folder" VERBATIM)

# ---- tests ------------------------------------------------------------------
enable_testing()
file(GLOB HS_TEST_SOURCES CONFIGURE_DEPENDS tests/*.cpp)
list(FILTER HS_TEST_SOURCES EXCLUDE REGEX "/test_lan\\.cpp$")
list(FILTER HS_TEST_SOURCES EXCLUDE REGEX "/test_source_browser\\.cpp$")
list(FILTER HS_TEST_SOURCES EXCLUDE REGEX "/test_platform\\.cpp$")
add_executable(hs_tests ${HS_TEST_SOURCES})
target_link_libraries(hs_tests PRIVATE hashstash)
target_compile_definitions(hs_tests PRIVATE HS_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
if(MINGW)
  target_link_options(hs_tests PRIVATE -static)
endif()
add_test(NAME unit COMMAND hs_tests)

add_executable(hs_lan_tests tests/test_lan.cpp)
target_link_libraries(hs_lan_tests PRIVATE hashstash)
if(MINGW)
  target_link_options(hs_lan_tests PRIVATE -static)
endif()
add_test(NAME lan_policy COMMAND hs_lan_tests)
add_executable(hs_source_browser_tests tests/test_source_browser.cpp)
target_link_libraries(hs_source_browser_tests PRIVATE hashstash)
if(MINGW)
  target_link_options(hs_source_browser_tests PRIVATE -static)
endif()
add_test(NAME source_browser COMMAND hs_source_browser_tests)
add_executable(hs_platform_tests tests/test_platform.cpp)
target_link_libraries(hs_platform_tests PRIVATE hashstash)
if(MINGW)
  target_link_options(hs_platform_tests PRIVATE -static)
endif()
add_test(NAME platform COMMAND hs_platform_tests)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  add_test(NAME lan_discovery COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/lan_discovery.py $<TARGET_FILE:hs> $<TARGET_FILE:hshub>)
  set_tests_properties(lan_discovery PROPERTIES TIMEOUT 60)
endif()
