# SPDX-License-Identifier: GPL-3.0-or-later
find_package(PkgConfig REQUIRED)
pkg_check_modules(DAV1D REQUIRED IMPORTED_TARGET dav1d>=1.0)
pkg_check_modules(VORBIS REQUIRED IMPORTED_TARGET vorbis ogg)

include("${CMAKE_CURRENT_LIST_DIR}/media_sources.cmake")
add_library(nxrt_media STATIC ${nxrt_media_sources})
target_compile_definitions(nxrt_media PRIVATE NXRT_HAVE_DAV1D=1 NXRT_HAVE_VORBIS=1 NXRT_HAVE_LIBVPX=0)
target_link_libraries(nxrt_media PUBLIC nxrt_loader PRIVATE PkgConfig::DAV1D PkgConfig::VORBIS)
