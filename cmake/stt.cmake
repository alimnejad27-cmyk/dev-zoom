# The speech-to-text program behind the subtitles (tools/stt). The recognition engine and the model come from
# dictor-fa (GPL-3.0-or-later, https://github.com/Nassami1/dictor-fa), fetched at one fixed commit; only the code
# that turns a file into words is built, with cargo. It runs as its own process, so a failure in it cannot take OBS
# down.
include(FetchContent)

set(_stt_dir "${CMAKE_CURRENT_BINARY_DIR}/stt-build")
set(_dictor_dir "${_stt_dir}/dictor-fa")
# SOURCE_SUBDIR names nothing on purpose: the source is only fetched, not added to this build.
FetchContent_Declare(
  dictor_fa
  GIT_REPOSITORY https://github.com/Nassami1/dictor-fa.git
  GIT_TAG 90accb471a1c7d91a79da828f8ffcc7b0185552e
  SOURCE_DIR
  "${_dictor_dir}"
  SOURCE_SUBDIR
  none
)
FetchContent_MakeAvailable(dictor_fa)

find_program(CARGO_EXECUTABLE cargo REQUIRED)

foreach(file Cargo.toml Cargo.lock src/main.rs)
  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/tools/stt/${file}" "${_stt_dir}/stt/${file}" COPYONLY)
endforeach()

# On Windows the Visual C++ runtime is linked in, so the program needs none installed. Naming the target keeps that
# flag away from the helpers cargo builds for itself.
if(WIN32)
  set(_stt_target --target x86_64-pc-windows-msvc)
  set(_stt_env "RUSTFLAGS=-C target-feature=+crt-static")
  set(_stt_out target/x86_64-pc-windows-msvc/release)
else()
  set(_stt_target)
  set(_stt_env)
  set(_stt_out target/release)
endif()
set(_stt_program "${_stt_dir}/stt/${_stt_out}/zoominator-stt${CMAKE_EXECUTABLE_SUFFIX}")
add_custom_command(
  OUTPUT "${_stt_program}"
  COMMAND
    "${CMAKE_COMMAND}" -E env "DICTOR_DIR=${_dictor_dir}" ${_stt_env} "${CARGO_EXECUTABLE}" build --release --locked
    --target-dir target ${_stt_target}
  WORKING_DIRECTORY "${_stt_dir}/stt"
  DEPENDS "${_stt_dir}/stt/Cargo.toml" "${_stt_dir}/stt/Cargo.lock" "${_stt_dir}/stt/src/main.rs"
  COMMENT "Building zoominator-stt"
  VERBATIM
)
add_custom_target(zoominator-stt ALL DEPENDS "${_stt_program}")

set(_stt_data "data/obs-plugins/${CMAKE_PROJECT_NAME}/stt")
install(PROGRAMS "${_stt_program}" DESTINATION "${_stt_data}")
install(
  FILES "${_dictor_dir}/LICENSE" "${_dictor_dir}/NOTICE" "${_dictor_dir}/THIRD_PARTY_LICENSES.md"
  DESTINATION "${_stt_data}"
)
