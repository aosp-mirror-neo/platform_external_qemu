# Copyright 2023 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with
# the License. You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the
# specific language governing permissions and limitations under the License.
# This contains a set of functions to make working with different targets a lot easier. The idea is that you can now set
# properties that define your lib/executable through variables that follow the following naming conventions
#
if(INCLUDE_SYMBOLS_CMAKE)
  return()
endif()

set(INCLUDE_SYMBOLS_CMAKE 1)

if(POLICY CMP0116)
  cmake_policy(SET CMP0116 NEW)
endif()

# This function uploads and processes symbols for Android applications.
# Parameters: - TARGET: The name of the target library. - DIRECTORY: The
# directory to locally store the symbols.
#
# The following are optional:
#
# * KEY_FILE: The file that holds the API key to use for uploading symbols.
# * URI: The URI of the server to upload the symbols to.
function(android_upload_symbols)
  if(POLICY CMP0116)
    cmake_policy(SET CMP0116 NEW)
  endif()
  if (OPTION_ASAN)
    message(STATUS "Santizer is enabled. Skipping symbol upload")
    return()
  endif()

  if (IN_CROSS_COMPILE)
        message(STATUS "Not uploading symbols when cross compiling.")
        return()
  endif()

  # Parse arguments
  set(options)
  set(oneValueArgs TARGET KEY_FILE DIRECTORY URI)
  cmake_parse_arguments(symbols "${options}" "${oneValueArgs}"
                        "${multiValueArgs}" ${ARGN})

  if(NOT symbols_DIRECTORY)
    message(
      STATUS "No output specificied, not creating symbols for ${symbols_TARGET}"
    )
    return()
  endif()

  # Check for cross compilation, without Rosetta.
  if(CROSSCOMPILE AND NOT (APPLE AND DARWIN_X86_64))
    message(
      STATUS
        "Unable to create symbols when cross compiling ${symbols_TARGET}, host: ${ANDROID_HOST_TAG}, target: ${ANDROID_TARGET_TAG}"
    )
    return()
  endif()

  # Make sure we have a python executable (should already be set.)
  if(NOT Python_EXECUTABLE)
    message(WARNING "No python interpreter set! Finding default.")
    find_package(Python COMPONENTS Interpreter)
    set(Python_EXECUTABLE ${PYTHON_EXECUTABLE})
  endif()

  # Make sure we have dump_syms and sym_upload available, otherwise we will need
  # to add the target.
  if(NOT TARGET breakpad_common)
    message("Importing breakpad. [${INCLUDE_BREAKPAD_CMAKE}]")
    add_subdirectory("${ANDROID_QEMU2_TOP_DIR}/android/third_party/breakpad"
                     symbols-cross-breakpad)
  endif()

  # Configure the upload command. upload_symbols.py runs sym_upload, retries
  # failed runs and reads the key from the key file, so the key is not part of
  # the build command.
  set(DEST "${symbols_DIRECTORY}/${symbols_TARGET}.sym")
  if(NOT symbols_KEY_FILE OR NOT symbols_URI)
    set(UPLOAD_CMD echo "Not uploading symbols.")
  else()
    get_filename_component(
      BREAKPAD_DIR "${ANDROID_QEMU2_TOP_DIR}/../google-breakpad" ABSOLUTE)
    set(UPLOAD_SYMBOLS_SCRIPT "${BREAKPAD_DIR}/symbol_tools/upload_symbols.py")
    if(NOT EXISTS "${UPLOAD_SYMBOLS_SCRIPT}")
      message(
        FATAL_ERROR
          "Cannot upload symbols: ${UPLOAD_SYMBOLS_SCRIPT} is missing. "
          "Sync external/google-breakpad to a revision that has "
          "symbol_tools/upload_symbols.py, or configure with "
          "-DOPTION_CRASHUPLOAD=NONE to build without uploading symbols.")
    endif()
    set(UPLOAD_CMD
        "${Python_EXECUTABLE}"
        "${UPLOAD_SYMBOLS_SCRIPT}"
        "--sym-upload"
        "$<TARGET_FILE:sym_upload>"
        "--server"
        "${symbols_URI}"
        "--key-file"
        "${symbols_KEY_FILE}"
        "${DEST}")
  endif()

  if(APPLE)
    add_custom_command(
      TARGET ${symbols_TARGET}
      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory ${symbols_DIRECTORY}
      COMMAND dump_syms -d -m "$<TARGET_FILE:${symbols_TARGET}>" > ${DEST}
      COMMAND ${UPLOAD_CMD}
      COMMAND
        "${Python_EXECUTABLE}"
        "${ANDROID_QEMU2_TOP_DIR}/android/build/python/aemu/symbol_processor.py"
        "-o" "${symbols_DIRECTORY}" "${DEST}"
      COMMENT "Processing symbols for ${symbols_TARGET}"
      VERBATIM)
    add_dependencies(${symbols_TARGET} sym_upload dump_syms)
  else()
    add_custom_command(
      TARGET ${symbols_TARGET}
      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory ${symbols_DIRECTORY}
      COMMAND dump_syms "$<TARGET_FILE:${symbols_TARGET}>" > ${DEST}
      COMMAND ${UPLOAD_CMD}
      COMMAND
        "${Python_EXECUTABLE}"
        "${ANDROID_QEMU2_TOP_DIR}/android/build/python/aemu/symbol_processor.py"
        "-o" "${symbols_DIRECTORY}" "${DEST}"
      COMMENT "Processing symbols for ${symbols_TARGET}"
      VERBATIM)
    add_dependencies(${symbols_TARGET} sym_upload dump_syms)
  endif()
endfunction()
