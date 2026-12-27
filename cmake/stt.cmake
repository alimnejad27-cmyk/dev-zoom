# The speech-to-text program behind the subtitles (tools/stt). The recognizer and its models are tinyasr
# (GPL-3.0-or-later, https://github.com/dkaraush/tinyasr), fetched at one fixed commit and built with cargo. It runs
# as its own process, so a failure in it cannot take OBS down.
find_package(Git REQUIRED)

set(_stt_dir "${CMAKE_CURRENT_BINARY_DIR}/stt-build")
set(_tinyasr_dir "${_stt_dir}/tinyasr")
set(_tinyasr_commit 39021c5372df3d311c9968583c60331e03ab097b)

# The repository holds models for 75 languages (gigabytes), so only the files used here are downloaded. A git commit
# names its content, so what is checked out cannot differ from what was pinned.
set(_tinyasr_stamp "${_tinyasr_dir}/.fetched-models2-${_tinyasr_commit}")
if(NOT EXISTS "${_tinyasr_stamp}")
  file(REMOVE_RECURSE "${_tinyasr_dir}")
  file(MAKE_DIRECTORY "${_tinyasr_dir}")
  function(tinyasr_git)
    execute_process(COMMAND "${GIT_EXECUTABLE}" ${ARGN} WORKING_DIRECTORY "${_tinyasr_dir}" COMMAND_ERROR_IS_FATAL ANY)
  endfunction()
  tinyasr_git(init --quiet)
  tinyasr_git(remote add origin https://github.com/dkaraush/tinyasr.git)
  tinyasr_git(sparse-checkout set --no-cone /Cargo.toml /LICENSE /README.md /src/ /models/fa.tzf.gz /models/en-fa.tzf.gz
              /models/silero_vad.onnx.gz
  )
  tinyasr_git(fetch --quiet --depth 1 --filter=blob:none origin ${_tinyasr_commit})
  tinyasr_git(checkout --quiet FETCH_HEAD)
  file(TOUCH "${_tinyasr_stamp}")
endif()

find_program(CARGO_EXECUTABLE cargo REQUIRED)

foreach(file Cargo.toml Cargo.lock src/main.rs src/resample.rs)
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
    "${CMAKE_COMMAND}" -E env "TINYASR_DIR=${_tinyasr_dir}" ${_stt_env} "${CARGO_EXECUTABLE}" build --release --locked
    --target-dir target ${_stt_target}
  WORKING_DIRECTORY "${_stt_dir}/stt"
  DEPENDS
    "${_stt_dir}/stt/Cargo.toml"
    "${_stt_dir}/stt/Cargo.lock"
    "${_stt_dir}/stt/src/main.rs"
    "${_stt_dir}/stt/src/resample.rs"
  COMMENT "Building zoominator-stt"
  VERBATIM
)
add_custom_target(zoominator-stt ALL DEPENDS "${_stt_program}")

set(_stt_data "data/obs-plugins/${CMAKE_PROJECT_NAME}/stt")
install(PROGRAMS "${_stt_program}" DESTINATION "${_stt_data}")
install(FILES "${_tinyasr_dir}/LICENSE" "${CMAKE_CURRENT_SOURCE_DIR}/tools/stt/NOTICE.txt" DESTINATION "${_stt_data}")
