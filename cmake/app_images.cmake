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

# Copies the FPGA images the app ships into firmware/ next to the core library: the CMake side of
# scripts/app-images.sh, without bash (so it works on Windows too). The list of names is the
# APP_IMAGES="..." line of scripts/app-images.sh; the path of each is its entry in the hash manifest
# src/core/pin_images_manifest.c. The .rbf files are Quartus outputs and not in git: an image that
# is missing from the manifest or not built gives a warning, never an error.
#
# Run at build time (the top-level CMakeLists.txt, POST_BUILD of marvin-core):
#   cmake -DPIN_SOURCE_DIR=<repo> -DPIN_IMAGES_DEST=<dir> -P cmake/app_images.cmake

if(NOT PIN_SOURCE_DIR OR NOT PIN_IMAGES_DEST)
    message(FATAL_ERROR "app_images.cmake: set PIN_SOURCE_DIR and PIN_IMAGES_DEST")
endif()

set(_script ${PIN_SOURCE_DIR}/scripts/app-images.sh)
set(_manifest ${PIN_SOURCE_DIR}/src/core/pin_images_manifest.c)

file(STRINGS ${_script} _line REGEX "^APP_IMAGES=\"[^\"]*\"")
if(NOT _line)
    message(WARNING "app_images.cmake: no APP_IMAGES line in ${_script}: no FPGA images copied")
    return()
endif()
string(REGEX REPLACE "^APP_IMAGES=\"([^\"]*)\".*" "\\1" _names "${_line}")
string(REGEX REPLACE "[ \t]+" ";" _names "${_names}")

if(NOT EXISTS ${_manifest})
    message(WARNING "app_images.cmake: ${_manifest} not found: no FPGA images copied")
    return()
endif()
file(STRINGS ${_manifest} _entries REGEX "PIN_IMAGE_FPGA")

# emptied first: no image that is no longer shipped (or a vendor file of an older build) stays
file(REMOVE_RECURSE ${PIN_IMAGES_DEST})
file(MAKE_DIRECTORY ${PIN_IMAGES_DEST})
foreach(_name IN LISTS _names)
    if(_name STREQUAL "")
        continue()
    endif()
    set(_path "")
    foreach(_e IN LISTS _entries)
        if(_e MATCHES "^[ \t]*{[ \t]*\"${_name}\",[ \t]*PIN_IMAGE_FPGA,[^\"]*\"([^\"]*)\"")
            set(_path ${CMAKE_MATCH_1})
            break()
        endif()
    endforeach()
    if(_path STREQUAL "")
        message(WARNING "FPGA image '${_name}' is not in the manifest: not shipped")
    elseif(NOT EXISTS ${PIN_SOURCE_DIR}/${_path})
        message(WARNING "FPGA image '${_name}' is not built (${_path}; fpga/<image>/build.sh builds it)")
    else()
        file(COPY ${PIN_SOURCE_DIR}/${_path} DESTINATION ${PIN_IMAGES_DEST})
    endif()
endforeach()
