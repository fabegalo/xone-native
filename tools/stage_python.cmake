cmake_minimum_required(VERSION 3.21)
# Python Software Foundation, CPython 3.14.11, Windows embeddable package x64.
set(name python-3.14.11-embed-amd64.zip)
set(sha 52b9775fe08eb7344068fb2ea161482cd78fdccbbe921603271cd60aaaec5964)
file(MAKE_DIRECTORY "${CACHE_DIR}" "${DEST}")
file(DOWNLOAD "https://www.python.org/ftp/python/3.14.11/${name}" "${CACHE_DIR}/${name}"
     EXPECTED_HASH SHA256=${sha} TLS_VERIFY ON TIMEOUT 180)
set(runtime "${DEST}/python")
if(NOT EXISTS "${runtime}/${sha}.ready" OR NOT EXISTS "${runtime}/python.exe"
        OR NOT EXISTS "${runtime}/python314.zip" OR NOT EXISTS "${runtime}/python314._pth")
    file(ARCHIVE_EXTRACT INPUT "${CACHE_DIR}/${name}" DESTINATION "${runtime}")
    # _pth isolates imports from PATH, the registry, the user's site and the current directory.
    file(WRITE "${runtime}/python314._pth" "python314.zip\n.\n..\n")
    file(TOUCH "${runtime}/${sha}.ready")
endif()
foreach(script systemos_shell.py winrt_metadata.py era_runtime.py)
    file(COPY_FILE "${CMAKE_CURRENT_LIST_DIR}/${script}" "${DEST}/${script}" ONLY_IF_DIFFERENT)
endforeach()
