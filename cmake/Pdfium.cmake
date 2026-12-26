# Provides a `pdfium::pdfium` IMPORTED target: Google's PDFium, the engine
# Trailer renders, searches and reads PDF text with (src/pdf/).
#
# Binaries come from bblanchon/pdfium-binaries, published on NuGet as
# bblanchon.PDFium.{Linux,macOS,Win32}. NuGet rather than the project's
# GitHub release tarballs because api.nuget.org is reachable from the cloud
# sessions and CI alike (ONNX Runtime comes from the same host there). Each
# package is pinned by SHA-256 and holds headers plus a shared library per
# CPU.
#
# Set -DTRAILER_PDFIUM_ROOT=<dir> to use another build instead: either an
# extracted NuGet package (build/native/include/pdfium, runtimes/<rid>/native)
# or a plain prefix (include/, lib/, and bin/ on Windows).

set(TRAILER_PDFIUM_VERSION "162.0.8230")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_pdfium_pkg "bblanchon.PDFium.Linux")
    set(_pdfium_sha256 "08f82f4063c4d872aa496ee4c75f8adbc1e993a4711b1a7cbeb9d342b9c55e5a")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
        set(_pdfium_rid "linux-arm64")
    else()
        set(_pdfium_rid "linux-x64")
    endif()
    set(_pdfium_lib_name "libpdfium.so")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(_pdfium_pkg "bblanchon.PDFium.macOS")
    set(_pdfium_sha256 "9b970432b1841316756c099bf3d7943c4b25636396dd5e3d2a4e5fb5ccfb95b7")
    if(CMAKE_OSX_ARCHITECTURES MATCHES "x86_64" OR
       (NOT CMAKE_OSX_ARCHITECTURES AND NOT CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64"))
        set(_pdfium_rid "osx-x64")
    else()
        set(_pdfium_rid "osx-arm64")
    endif()
    set(_pdfium_lib_name "libpdfium.dylib")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(_pdfium_pkg "bblanchon.PDFium.Win32")
    set(_pdfium_sha256 "2830b386da622df8cbe96af09ad9b9c30edc6b4e4f58e1d6436fe8f4f8e97694")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|arm64|aarch64")
        set(_pdfium_rid "win-arm64")
    else()
        set(_pdfium_rid "win-x64")
    endif()
    set(_pdfium_lib_name "pdfium.dll")
else()
    message(FATAL_ERROR "No PDFium binary for ${CMAKE_SYSTEM_NAME}; set TRAILER_PDFIUM_ROOT.")
endif()

if(TRAILER_PDFIUM_ROOT)
    set(_pdfium_root "${TRAILER_PDFIUM_ROOT}")
else()
    string(TOLOWER "${_pdfium_pkg}" _pdfium_pkg_lc)
    set(_pdfium_root "${CMAKE_BINARY_DIR}/_deps/pdfium-${TRAILER_PDFIUM_VERSION}")
    set(_pdfium_nupkg "${CMAKE_BINARY_DIR}/_deps/${_pdfium_pkg_lc}.${TRAILER_PDFIUM_VERSION}.nupkg")
    if(NOT EXISTS "${_pdfium_root}/build/native/include/pdfium/fpdfview.h")
        file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/_deps")
        if(DEFINED ENV{TRAILER_PDFIUM_NUPKG} AND EXISTS "$ENV{TRAILER_PDFIUM_NUPKG}")
            # A package fetched ahead of time (scripts/session-setup.sh).
            # Still checked against the pinned hash below.
            file(COPY_FILE "$ENV{TRAILER_PDFIUM_NUPKG}" "${_pdfium_nupkg}")
        else()
            file(DOWNLOAD
                "https://api.nuget.org/v3-flatcontainer/${_pdfium_pkg_lc}/${TRAILER_PDFIUM_VERSION}/${_pdfium_pkg_lc}.${TRAILER_PDFIUM_VERSION}.nupkg"
                "${_pdfium_nupkg}"
                EXPECTED_HASH SHA256=${_pdfium_sha256}
                STATUS _pdfium_status)
            list(GET _pdfium_status 0 _pdfium_rc)
            if(NOT _pdfium_rc EQUAL 0)
                message(FATAL_ERROR "Downloading PDFium failed: ${_pdfium_status}")
            endif()
        endif()
        file(SHA256 "${_pdfium_nupkg}" _pdfium_got)
        if(NOT _pdfium_got STREQUAL _pdfium_sha256)
            message(FATAL_ERROR "PDFium package hash ${_pdfium_got} != pinned ${_pdfium_sha256}")
        endif()
        file(ARCHIVE_EXTRACT INPUT "${_pdfium_nupkg}" DESTINATION "${_pdfium_root}")
    endif()
endif()

# Accept both layouts described at the top.
if(EXISTS "${_pdfium_root}/build/native/include/pdfium/fpdfview.h")
    set(_pdfium_include "${_pdfium_root}/build/native/include/pdfium")
    set(_pdfium_runtime "${_pdfium_root}/runtimes/${_pdfium_rid}/native/${_pdfium_lib_name}")
    set(_pdfium_implib "${_pdfium_root}/build/native/lib/${_pdfium_rid}/pdfium.dll.lib")
elseif(EXISTS "${_pdfium_root}/include/fpdfview.h")
    set(_pdfium_include "${_pdfium_root}/include")
    if(WIN32)
        set(_pdfium_runtime "${_pdfium_root}/bin/${_pdfium_lib_name}")
        set(_pdfium_implib "${_pdfium_root}/lib/pdfium.dll.lib")
    else()
        set(_pdfium_runtime "${_pdfium_root}/lib/${_pdfium_lib_name}")
    endif()
else()
    message(FATAL_ERROR "PDFium headers not found under ${_pdfium_root}")
endif()
if(NOT EXISTS "${_pdfium_runtime}")
    message(FATAL_ERROR "PDFium library not found at ${_pdfium_runtime}")
endif()

add_library(pdfium::pdfium SHARED IMPORTED GLOBAL)
set_target_properties(pdfium::pdfium PROPERTIES
    IMPORTED_LOCATION "${_pdfium_runtime}"
    INTERFACE_INCLUDE_DIRECTORIES "${_pdfium_include}")
if(WIN32)
    # MSVC links through the import library; MinGW's linker links the DLL
    # directly, so the import library is only required for MSVC.
    if(MSVC)
        set_target_properties(pdfium::pdfium PROPERTIES IMPORTED_IMPLIB "${_pdfium_implib}")
    else()
        set_target_properties(pdfium::pdfium PROPERTIES IMPORTED_IMPLIB "${_pdfium_runtime}")
    endif()
elseif(APPLE)
    # The dylib's install name is @rpath/libpdfium.dylib; saying so lets CMake
    # put its folder on the build RPATH.
    set_target_properties(pdfium::pdfium PROPERTIES IMPORTED_SONAME "@rpath/libpdfium.dylib")
endif()
set(TRAILER_PDFIUM_LIBRARY "${_pdfium_runtime}" CACHE INTERNAL "PDFium shared library")
# The Linux packagers add this folder to ldd's search path when bundling.
get_filename_component(_pdfium_libdir "${_pdfium_runtime}" DIRECTORY)
file(WRITE "${CMAKE_BINARY_DIR}/pdfium-library-dir.txt" "${_pdfium_libdir}\n")
message(STATUS "PDFium ${TRAILER_PDFIUM_VERSION}: ${_pdfium_runtime}")

# Windows needs the DLL beside the executable (no RPATH there). The macOS app
# bundle carries the dylib in Contents/Frameworks, where macdeployqt and the
# loader (@executable_path/../Frameworks on the RPATH) find it. Linux builds
# use the build RPATH; the .deb and .rpm bundlers copy the library.
function(trailer_deploy_pdfium target)
    if(WIN32)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${TRAILER_PDFIUM_LIBRARY}" "$<TARGET_FILE_DIR:${target}>")
    elseif(APPLE)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_BUNDLE_CONTENT_DIR:${target}>/Frameworks"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${TRAILER_PDFIUM_LIBRARY}" "$<TARGET_BUNDLE_CONTENT_DIR:${target}>/Frameworks/")
        set_property(TARGET ${target} APPEND PROPERTY BUILD_RPATH "@executable_path/../Frameworks")
        set_property(TARGET ${target} APPEND PROPERTY INSTALL_RPATH "@executable_path/../Frameworks")
    endif()
endfunction()
