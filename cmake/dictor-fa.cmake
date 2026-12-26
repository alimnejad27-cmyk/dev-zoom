# The speech-to-text program behind the subtitles (GPL-3.0-or-later, https://github.com/Nassami1/dictor-fa).
# It is fetched from one fixed commit, checked, and put inside the plugin's data folder together with its licence
# files. It runs as its own process, so a failure in it cannot take OBS down.
set(_dictor_commit 90accb471a1c7d91a79da828f8ffcc7b0185552e)
set(_dictor_dir "${CMAKE_CURRENT_BINARY_DIR}/dictor-fa")

function(fetch_dictor_file source sha256)
  get_filename_component(name "${source}" NAME)
  file(
    DOWNLOAD "https://raw.githubusercontent.com/Nassami1/dictor-fa/${_dictor_commit}/${source}" "${_dictor_dir}/${name}"
    EXPECTED_HASH SHA256=${sha256}
    TLS_VERIFY ON
  )
  install(FILES "${_dictor_dir}/${name}" DESTINATION "data/obs-plugins/${CMAKE_PROJECT_NAME}/dictor-fa")
endfunction()

fetch_dictor_file(dist/dictor-fa.exe 9ce6987d99ec625c7cf85997e0c41c10d195a84345b10549bdc4dca8a61beec6)
fetch_dictor_file(LICENSE 3972dc9744f6499f0f9b2dbf76696f2ae7ad8af9b23dde66d6af86c9dfb36986)
fetch_dictor_file(NOTICE 2b6bf6f65b3f55685e14766f7d79e9be1c3f6ded8d016e726d722b15356aa69d)
fetch_dictor_file(THIRD_PARTY_LICENSES.md 32a9b39020a44a94d277bdb90998ccf503412bb34897ac8f3862f0d535d48df0)
