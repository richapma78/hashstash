# Copies the two programs to OUT under the names a hub hands them out by, each
# with a small file that says what it is.
#   cmake -DHS=<hs> -DHSHUB=<hshub> -DOUT=<dir> -P clients.cmake
file(MAKE_DIRECTORY "${OUT}")
execute_process(COMMAND "${HS}" version --json OUTPUT_VARIABLE info RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "could not run ${HS} version --json")
endif()
string(JSON version GET "${info}" version)
string(JSON build GET "${info}" build)
string(JSON platform GET "${info}" platform)
# One file for both kinds of Mac is named for both.
if(platform MATCHES "^macos-")
  execute_process(COMMAND lipo -archs "${HS}" OUTPUT_VARIABLE archs OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(archs MATCHES "arm64" AND archs MATCHES "x86_64")
    set(platform "macos-universal")
  endif()
endif()
foreach(program hs hshub)
  if(program STREQUAL "hs")
    set(from "${HS}")
  else()
    set(from "${HSHUB}")
  endif()
  get_filename_component(ext "${from}" LAST_EXT)
  set(name "${program}-${platform}${ext}")
  configure_file("${from}" "${OUT}/${name}" COPYONLY)
  # A Mac runs a program only if it is signed, at least for no one in particular
  # ("ad hoc"); the linker signs the Apple-processor half only. Sign the whole file.
  if(platform MATCHES "^macos-")
    execute_process(COMMAND codesign --force --sign - "${OUT}/${name}" ERROR_QUIET)
  endif()
  file(WRITE "${OUT}/${name}.json"
    "{\"program\": \"${program}\", \"platform\": \"${platform}\", \"version\": \"${version}\", \"build\": \"${build}\"}\n")
  message(STATUS "clients/${name}  ${version} build ${build}")
endforeach()
