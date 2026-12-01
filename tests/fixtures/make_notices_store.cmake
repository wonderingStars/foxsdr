# THE FIXTURE PLUGIN STORE of the notices drive scripts (src/slint/tests/drive/notices-*.txt), made from the modules the build made: two catalogues, v1 and
# v2, each an index.json beside the files it names, with the real sha256 of each. A bounded run serves the folder as https://fixtures.invalid/
# (FOXSDR_STORE_FIXTURES, core/store_fixtures.hpp), so the store installs and updates them with no network.
#   v1: "Notice Fixture" 1.0.0 (a legal notice and two declared notices, one waiting), "Notice Fixture Two" 1.0.0 (declared notices, no legal notice),
#       "Settings Form Fixture" 1.0.0 (no notice of any kind)
#   v2: the same, with "Notice Fixture" 2.0.0, whose waiting notice has changed words
# cmake -DOUT=<folder> -DV1=<module> -DV2=<module> -DTWO=<module> -DPLAIN=<module> -P make_notices_store.cmake
set(_legal "ZZLEGAL Receiving these messages is allowed; using or passing on what they say may not be.")

function(row out id name version legal module)
    set(_file "${id}-${version}-abi3-win-x64.dll")
    file(COPY_FILE "${module}" "${OUT}/${ARGN}/${_file}" ONLY_IF_DIFFERENT)
    file(SHA256 "${OUT}/${ARGN}/${_file}" _sha)
    set(${out} "{\"id\":\"${id}\",\"name\":\"${name}\",\"version\":\"${version}\",\"author\":\"FoxSDR tests\",\"licence\":\"MIT\",\"summary\":\"A fixture module.\",\"legalNotice\":\"${legal}\",\"abiVersion\":3,\"platforms\":[{\"os\":\"windows\",\"arch\":\"x64\",\"file\":\"${_file}\",\"url\":\"https://fixtures.invalid/${ARGN}/${_file}\",\"sha256\":\"${_sha}\"}]}" PARENT_SCOPE)
endfunction()

foreach(_set IN ITEMS v1 v2)
    file(MAKE_DIRECTORY "${OUT}/${_set}")
    if(_set STREQUAL "v1")
        row(_a "notice-fixture" "Notice Fixture" "1.0.0" "${_legal}" "${V1}" "${_set}")
    else()
        row(_a "notice-fixture" "Notice Fixture" "2.0.0" "${_legal}" "${V2}" "${_set}")
    endif()
    row(_b "notice-fixture-two" "Notice Fixture Two" "1.0.0" "" "${TWO}" "${_set}")
    row(_c "plain-fixture" "Settings Form Fixture" "1.0.0" "" "${PLAIN}" "${_set}")
    file(WRITE "${OUT}/${_set}/index.json" "{\"schemaVersion\":1,\"plugins\":[${_a},${_b},${_c}]}")
endforeach()
