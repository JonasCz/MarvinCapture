# Pinnacle Studio 500-USB open driver
# Copyright (C) 2026 Jonas Cz.
#
# This program is free software: you can redistribute it and/or modify it
# under the terms of the GNU Affero General Public License as published by
# the Free Software Foundation, either version 3 of the License, or (at your
# option) any later version.
#
# This program is distributed in the hope that it will be useful, but WITHOUT
# ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
# FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
# for more details.
#
# You should have received a copy of the GNU Affero General Public License
# along with this program. If not, see <https://www.gnu.org/licenses/>.

# The FPGA images MarvinCapture ships, without bash (works on Windows too); scripts/app-images.sh
# is the shell front end. The names are the APP_IMAGES="..." (every platform) and
# APP_IMAGES_PHONE="..." (Android) lines of scripts/app-images.sh; the file and SHA-256 of each come
# from the hash manifest src/core/marvin_images_manifest.c. The shipped .rbf files (and their .rbf.lint)
# are tracked in git at their build path fpga/<design>/out/ (docs/building.md "FPGA images").
#
#   cmake -DMARVIN_SOURCE_DIR=<repo> -DMARVIN_IMAGES_DEST=<dir> [-DMARVIN_IMAGES_PHONE=ON] -P cmake/app_images.cmake
#       copy the shipped images into <dir> (emptied first); one that is missing or differs from the
#       manifest gives a warning (a development tree mid-rebuild), not an error. Run by the top-level
#       CMakeLists.txt after marvin-core is linked (firmware/ next to it).
#   cmake -DMARVIN_SOURCE_DIR=<repo> -DMARVIN_IMAGES_VERIFY=<dir> [-DMARVIN_IMAGES_PHONE=ON] -P cmake/app_images.cmake
#       for packagers: fails unless <dir> holds exactly the shipped images (*.rbf), each one byte-identical
#       to what the manifest lists.
#   cmake -DMARVIN_SOURCE_DIR=<repo> -DMARVIN_IMAGES_CHECK_SOURCE=ON -P cmake/app_images.cmake
#       for ctest (app_images_shipped): every shipped image is in the tree with its .rbf.lint and matches
#       the manifest, and the two lists match the core's mode table (src/core/marvin_hw_mode.c: the image
#       of every mode; phones: the modes with the phone column set).

if(NOT MARVIN_SOURCE_DIR)
    message(FATAL_ERROR "app_images.cmake: set MARVIN_SOURCE_DIR")
endif()

set(_script ${MARVIN_SOURCE_DIR}/scripts/app-images.sh)
set(_manifest ${MARVIN_SOURCE_DIR}/src/core/marvin_images_manifest.c)

function(_marvin_list_line var name)
    file(STRINGS ${_script} _line REGEX "^${name}=\"[^\"]*\"")
    if(NOT _line)
        message(FATAL_ERROR "app_images.cmake: no ${name}=\"...\" line in ${_script}")
    endif()
    string(REGEX REPLACE "^${name}=\"([^\"]*)\".*" "\\1" _names "${_line}")
    string(STRIP "${_names}" _names)
    string(REGEX REPLACE "[ \t]+" ";" _names "${_names}")
    set(${var} ${_names} PARENT_SCOPE)
endfunction()

_marvin_list_line(_all APP_IMAGES)
_marvin_list_line(_phone APP_IMAGES_PHONE)
if(MARVIN_IMAGES_PHONE)
    set(_names ${_phone})
else()
    set(_names ${_all})
endif()

if(NOT EXISTS ${_manifest})
    message(FATAL_ERROR "app_images.cmake: ${_manifest} not found")
endif()
file(READ ${_manifest} _mtext)

# _marvin_entry(name file_var hash_var): the manifest's file and SHA-256 of an FPGA image ("" if absent)
function(_marvin_entry name file_var hash_var)
    set(_re "\\{ \"${name}\", MARVIN_IMAGE_FPGA, 0x[0-9a-fA-F]+, \"([^\"]*)\", [0-9]+u,[ \t\r\n]*\"([0-9a-f]+)\"")
    if(_mtext MATCHES "${_re}")
        set(${file_var} ${CMAKE_MATCH_1} PARENT_SCOPE)
        set(${hash_var} ${CMAKE_MATCH_2} PARENT_SCOPE)
    else()
        set(${file_var} "" PARENT_SCOPE)
        set(${hash_var} "" PARENT_SCOPE)
    endif()
endfunction()

# ---------------------------------------------------------------- verify a packager's directory
if(MARVIN_IMAGES_VERIFY)
    set(_errors "")
    foreach(_n IN LISTS _names)
        _marvin_entry(${_n} _file _hash)
        if(_file STREQUAL "")
            list(APPEND _errors "${_n}: not in the manifest")
            continue()
        endif()
        get_filename_component(_base ${_file} NAME)
        set(_p ${MARVIN_IMAGES_VERIFY}/${_base})
        if(NOT EXISTS ${_p})
            list(APPEND _errors "${_n}: ${_base} is missing")
            continue()
        endif()
        file(SHA256 ${_p} _h)
        if(NOT _h STREQUAL _hash)
            list(APPEND _errors "${_n}: ${_base} is not the image the manifest lists")
        endif()
        list(APPEND _want ${_base})
    endforeach()
    file(GLOB _have RELATIVE ${MARVIN_IMAGES_VERIFY} ${MARVIN_IMAGES_VERIFY}/*.rbf)
    foreach(_h IN LISTS _have)
        list(FIND _want ${_h} _i)
        if(_i LESS 0)
            list(APPEND _errors "${_h}: not a shipped image")
        endif()
    endforeach()
    if(_errors)
        list(JOIN _errors "\n  " _e)
        message(FATAL_ERROR "FPGA images in ${MARVIN_IMAGES_VERIFY}:\n  ${_e}")
    endif()
    list(JOIN _names " " _shown)
    message(STATUS "FPGA images in ${MARVIN_IMAGES_VERIFY}: ${_shown} (all match the manifest)")
    return()
endif()

# ---------------------------------------------------------------- the tree (ctest)
if(MARVIN_IMAGES_CHECK_SOURCE)
    set(_errors "")
    foreach(_n IN LISTS _all)
        _marvin_entry(${_n} _file _hash)
        if(_file STREQUAL "")
            list(APPEND _errors "${_n}: not in the manifest")
            continue()
        endif()
        if(NOT EXISTS ${MARVIN_SOURCE_DIR}/${_file})
            list(APPEND _errors "${_n}: ${_file} is missing (it is tracked in git: restore it, or rebuild it with fpga/<design>/build.sh)")
            continue()
        endif()
        if(NOT EXISTS ${MARVIN_SOURCE_DIR}/${_file}.lint)
            list(APPEND _errors "${_n}: ${_file}.lint is missing")
        endif()
        file(SHA256 ${MARVIN_SOURCE_DIR}/${_file} _h)
        if(NOT _h STREQUAL _hash)
            list(APPEND _errors "${_n}: ${_file} differs from the manifest (python3 -I scripts/images-manifest.py, then commit both)")
        endif()
    endforeach()
    # the core's mode table: { MARVIN_HW_MODE_X, "name", "image", analog_out, reserved, fw1394, phone, alt }
    file(STRINGS ${MARVIN_SOURCE_DIR}/src/core/marvin_hw_mode.c _rows REGEX "^[ \t]*\\{ MARVIN_HW_MODE_[A-Z]+,")
    set(_mode_all "")
    set(_mode_phone "")
    foreach(_r IN LISTS _rows)
        if(_r MATCHES "\\{ MARVIN_HW_MODE_[A-Z]+, *\"[^\"]*\", *\"([^\"]*)\", *[0-9]+, *[0-9]+, *[0-9]+, *([0-9]+),")
            list(APPEND _mode_all ${CMAKE_MATCH_1})
            if(CMAKE_MATCH_2 STREQUAL "1")
                list(APPEND _mode_phone ${CMAKE_MATCH_1})
            endif()
        endif()
    endforeach()
    foreach(_pair "_all;_mode_all;APP_IMAGES" "_phone;_mode_phone;APP_IMAGES_PHONE")
        list(GET _pair 0 _a)
        list(GET _pair 1 _b)
        list(GET _pair 2 _what)
        set(_x ${${_a}})
        set(_y ${${_b}})
        list(SORT _x)
        list(SORT _y)
        list(REMOVE_DUPLICATES _y)
        if(NOT "${_x}" STREQUAL "${_y}")
            list(APPEND _errors "${_what} in scripts/app-images.sh is '${_x}', the mode table (src/core/marvin_hw_mode.c) gives '${_y}'")
        endif()
    endforeach()
    if(NOT _mode_all)
        list(APPEND _errors "no mode rows found in src/core/marvin_hw_mode.c")
    endif()
    if(_errors)
        list(JOIN _errors "\n  " _e)
        message(FATAL_ERROR "shipped FPGA images:\n  ${_e}")
    endif()
    list(JOIN _all " " _shown)
    message(STATUS "shipped FPGA images present and listed: ${_shown}")
    return()
endif()

# ---------------------------------------------------------------- copy (the build)
if(NOT MARVIN_IMAGES_DEST)
    message(FATAL_ERROR "app_images.cmake: set MARVIN_IMAGES_DEST, MARVIN_IMAGES_VERIFY or MARVIN_IMAGES_CHECK_SOURCE")
endif()
# emptied first: no image that is no longer shipped stays
file(REMOVE_RECURSE ${MARVIN_IMAGES_DEST})
file(MAKE_DIRECTORY ${MARVIN_IMAGES_DEST})
foreach(_n IN LISTS _names)
    _marvin_entry(${_n} _file _hash)
    if(_file STREQUAL "")
        message(WARNING "FPGA image '${_n}' is not in the manifest: not copied")
    elseif(NOT EXISTS ${MARVIN_SOURCE_DIR}/${_file})
        message(WARNING "FPGA image '${_n}' is missing (${_file}; tracked in git, fpga/<design>/build.sh rebuilds it)")
    else()
        file(SHA256 ${MARVIN_SOURCE_DIR}/${_file} _h)
        if(NOT _h STREQUAL _hash)
            message(WARNING "FPGA image '${_n}' (${_file}) differs from the manifest: the core will refuse it "
                            "(python3 -I scripts/images-manifest.py after a rebuild)")
        endif()
        file(COPY ${MARVIN_SOURCE_DIR}/${_file} DESTINATION ${MARVIN_IMAGES_DEST})
    endif()
endforeach()
