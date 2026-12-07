# Project-owned ncnn dependency discovery (the handwritten-math recognizer).
#
# ncnn is selected as one prebuilt static SDK root holding include/ncnn,
# lib/libncnn.a and lib/cmake/ncnn (the install tree of an ncnn build).  The
# default root is the vendored Windows MinGW build in third_party/ncnn (see its
# README.md); Linux CI points CNOTE_NCNN_ROOT at ncnn's official
# ubuntu-2404 release archive, pinned by digest in .github/dependency-digests.txt.
# The SDK's ncnnConfig.cmake exports the imported target `ncnn`.

if(DEFINED CNOTE_NCNN_MODULE_INCLUDED)
    return()
endif()
set(CNOTE_NCNN_MODULE_INCLUDED TRUE)

set(CNOTE_NCNN_REQUIRED_VERSION "20261020")
get_filename_component(_cnote_ncnn_default_root
    "${CMAKE_CURRENT_LIST_DIR}/../third_party/ncnn" ABSOLUTE)
set(CNOTE_NCNN_ROOT "${_cnote_ncnn_default_root}" CACHE PATH
    "Root of the exact prebuilt ncnn SDK used by cnote")

get_filename_component(_cnote_ncnn_root "${CNOTE_NCNN_ROOT}" ABSOLUTE
    BASE_DIR "${CMAKE_SOURCE_DIR}")
set(_cnote_ncnn_config_dir "${_cnote_ncnn_root}/lib/cmake/ncnn")
if(NOT EXISTS "${_cnote_ncnn_config_dir}/ncnnConfig.cmake")
    message(FATAL_ERROR "ncnn SDK root must contain lib/cmake/ncnn/ncnnConfig.cmake: ${_cnote_ncnn_root}")
endif()

# Check the version the SDK declares before loading it.
file(STRINGS "${_cnote_ncnn_config_dir}/ncnnConfig.cmake" _cnote_ncnn_version_line
    REGEX "^set\\(NCNN_VERSION [0-9]+\\)$")
string(REGEX REPLACE "^set\\(NCNN_VERSION ([0-9]+)\\)$" "\\1" _cnote_ncnn_version "${_cnote_ncnn_version_line}")
if(NOT _cnote_ncnn_version STREQUAL CNOTE_NCNN_REQUIRED_VERSION)
    message(FATAL_ERROR
        "ncnn SDK version '${_cnote_ncnn_version}' is not the required ${CNOTE_NCNN_REQUIRED_VERSION}: ${_cnote_ncnn_root}")
endif()

find_package(ncnn CONFIG REQUIRED PATHS "${_cnote_ncnn_config_dir}" NO_DEFAULT_PATH)
if(NOT TARGET ncnn)
    message(FATAL_ERROR "ncnnConfig.cmake in ${_cnote_ncnn_root} did not define the ncnn target")
endif()

# The SDK links GCC's OpenMP runtime through OpenMP::OpenMP_CXX, which on MinGW
# is libgomp-1.dll.  Link the static libgomp instead, so the recognizer adds no
# runtime DLL to the Windows package.
if(MINGW)
    execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" -print-file-name=libgomp.a
        OUTPUT_VARIABLE _cnote_libgomp
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT IS_ABSOLUTE "${_cnote_libgomp}" OR NOT EXISTS "${_cnote_libgomp}")
        message(FATAL_ERROR "The MinGW compiler has no static OpenMP runtime (libgomp.a)")
    endif()
    set_property(TARGET ncnn PROPERTY INTERFACE_LINK_LIBRARIES "${_cnote_libgomp};Threads::Threads")
endif()
