# Switch32 USB (FAT/exFAT/NTFS + UASP) and SMB2 storage dependencies:
# - libsmb2 (Ronnie Sahlberg, ITotalJustice Switch port)
# - libntfs-3g (Tuxera, devkitPro Switch patch by Rhys Koedijk & DarkMatterCore)
# - libusbhsfs (DarkMatterCore, ITotalJustice CMake port) + audited UASP
#   transport (Dolphin-NX / NaGaa95 Vita3K-nx)

include(FetchContent)

set(BUILD_SHARED_LIBS OFF)
set(ENABLE_EXAMPLES OFF)
set(ENABLE_LIBKRB5 OFF)
set(ENABLE_GSSAPI OFF)

# --- 1. libsmb2 ---
FetchContent_Declare(vita3k_libsmb2
    GIT_REPOSITORY https://github.com/ITotalJustice/libsmb2.git
    GIT_TAG 867beea093f2863dfddea01945204f724afd6c45)
FetchContent_MakeAvailable(vita3k_libsmb2)
# Use Vista's validated readv/writev in switch_posix_compat.c and avoid an
# AES128_ECB_encrypt symbol clash with other linked crypto libraries.
target_compile_options(smb2 PRIVATE -UNEED_READV -UNEED_WRITEV)
target_compile_definitions(smb2 PRIVATE AES128_ECB_encrypt=smb2_AES128_ECB_encrypt)

# --- 2. libntfs-3g (compiled directly for Switch32 so NTFS USB drives work) ---
FetchContent_Declare(vita3k_ntfs3g
    URL https://tuxera.com/opensource/ntfs-3g_ntfsprogs-2022.10.3.tgz
    URL_HASH SHA256=f20e36ee68074b845e3629e6bced4706ad053804cbaf062fbae60738f854170c
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(vita3k_ntfs3g)

find_package(Git REQUIRED)
# Apply the two devkitPro Switch fixes (ntfs-3g-2022.10.3.patch) idempotently in
# pure CMake so tarball trees work even inside a parent git repository.
set(_ntfs3g_time_h "${vita3k_ntfs3g_SOURCE_DIR}/include/ntfs-3g/ntfstime.h")
file(READ "${_ntfs3g_time_h}" _ntfs3g_time_src)
string(REPLACE "#if !defined(st_mtime) & !defined(__timespec_defined)" "#if !defined(st_mtime)" _ntfs3g_time_patched "${_ntfs3g_time_src}")
if(NOT _ntfs3g_time_patched STREQUAL _ntfs3g_time_src)
    file(WRITE "${_ntfs3g_time_h}" "${_ntfs3g_time_patched}")
endif()
set(_ntfs3g_ioctl_c "${vita3k_ntfs3g_SOURCE_DIR}/libntfs-3g/ioctl.c")
file(READ "${_ntfs3g_ioctl_c}" _ntfs3g_ioctl_src)
string(FIND "${_ntfs3g_ioctl_src}" "#ifdef HAVE_SYSLOG_H" _ntfs3g_has_guard)
if(_ntfs3g_has_guard EQUAL -1)
    string(REPLACE "#include <syslog.h>" "#ifdef HAVE_SYSLOG_H\n#include <syslog.h>\n#endif" _ntfs3g_ioctl_patched "${_ntfs3g_ioctl_src}")
    file(WRITE "${_ntfs3g_ioctl_c}" "${_ntfs3g_ioctl_patched}")
endif()

set(_ntfs3g_gen_inc "${CMAKE_CURRENT_BINARY_DIR}/ntfs3g_inc")
file(MAKE_DIRECTORY "${_ntfs3g_gen_inc}/ntfs-3g")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/ntfs3g_switch32_config.h"
    "${_ntfs3g_gen_inc}/config.h" COPYONLY)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/ntfs3g_switch32_config.h"
    "${_ntfs3g_gen_inc}/ntfs-3g/config.h" COPYONLY)

set(_ntfs3g_sources
    acls.c attrib.c attrlist.c bitmap.c bootsect.c cache.c collate.c compat.c
    compress.c debug.c device.c dir.c ea.c efs.c index.c inode.c ioctl.c
    lcnalloc.c logfile.c logging.c mft.c misc.c mst.c object_id.c realpath.c
    reparse.c runlist.c security.c unistr.c volume.c xattrs.c)
list(TRANSFORM _ntfs3g_sources PREPEND "${vita3k_ntfs3g_SOURCE_DIR}/libntfs-3g/")

add_library(vita3k_ntfs_3g STATIC ${_ntfs3g_sources})
target_compile_definitions(vita3k_ntfs_3g PRIVATE HAVE_CONFIG_H=1)
target_include_directories(vita3k_ntfs_3g
    PRIVATE
        "${_ntfs3g_gen_inc}"
        "${vita3k_ntfs3g_SOURCE_DIR}/include"
        "${vita3k_ntfs3g_SOURCE_DIR}/include/ntfs-3g"
    PUBLIC
        "${_ntfs3g_gen_inc}"
        "${vita3k_ntfs3g_SOURCE_DIR}/include")

# --- 3. libusbhsfs + audited UASP transport (FAT/exFAT/NTFS) ---
set(USBHSFS_GPL OFF CACHE BOOL "" FORCE)
set(USBHSFS_NTFS ON CACHE BOOL "" FORCE)
set(USBHSFS_EXT4 OFF CACHE BOOL "" FORCE)
set(USBHSFS_SXOS_DISABLE ON CACHE BOOL "" FORCE)
set(USBHSFS_EXAMPLES OFF CACHE BOOL "" FORCE)

# Pre-populate the cache variables libusbhsfs/CMakeLists.txt looks up for NTFS
# so it links our Switch32-compiled vita3k_ntfs_3g target instead of searching
# host/64-bit portlibs.
set(ntfs_3g_lib vita3k_ntfs_3g CACHE STRING "" FORCE)
set(ntfs_3g_inc "${vita3k_ntfs3g_SOURCE_DIR}/include" CACHE PATH "" FORCE)

FetchContent_Declare(vita3k_libusbhsfs
    GIT_REPOSITORY https://github.com/ITotalJustice/libusbhsfs.git
    GIT_TAG 625269b7725a6e2a3f2724e8d45b602c1b20ead5)
FetchContent_MakeAvailable(vita3k_libusbhsfs)

set(_uasp_patches
    "${CMAKE_CURRENT_SOURCE_DIR}/libusbhsfs/0001-add-uasp-transport-hooks.patch"
    "${CMAKE_CURRENT_SOURCE_DIR}/libusbhsfs/0002-fallback-to-bot-interface.patch"
    "${CMAKE_CURRENT_SOURCE_DIR}/libusbhsfs/0003-cleanup-after-uasp-reset.patch"
    "${CMAKE_CURRENT_SOURCE_DIR}/libusbhsfs/0004-limit-wait-for-exit-event.patch")
foreach(_uasp_patch IN LISTS _uasp_patches)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -c "safe.directory=${vita3k_libusbhsfs_SOURCE_DIR}"
                apply --ignore-space-change --check "${_uasp_patch}"
        WORKING_DIRECTORY "${vita3k_libusbhsfs_SOURCE_DIR}"
        RESULT_VARIABLE _uasp_check
        OUTPUT_QUIET ERROR_QUIET)
    if(_uasp_check EQUAL 0)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -c "safe.directory=${vita3k_libusbhsfs_SOURCE_DIR}"
                    apply --ignore-space-change "${_uasp_patch}"
            WORKING_DIRECTORY "${vita3k_libusbhsfs_SOURCE_DIR}"
            RESULT_VARIABLE _uasp_res)
        if(NOT _uasp_res EQUAL 0)
            message(FATAL_ERROR "Failed to apply ${_uasp_patch}")
        endif()
    else()
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -c "safe.directory=${vita3k_libusbhsfs_SOURCE_DIR}"
                    apply --ignore-space-change --reverse --check "${_uasp_patch}"
            WORKING_DIRECTORY "${vita3k_libusbhsfs_SOURCE_DIR}"
            RESULT_VARIABLE _uasp_rev
            OUTPUT_QUIET ERROR_QUIET)
        if(NOT _uasp_rev EQUAL 0)
            message(FATAL_ERROR "Pinned libusbhsfs source does not match ${_uasp_patch}")
        endif()
    endif()
endforeach()

target_sources(libusbhsfs PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/libusbhsfs/usbhsfs_uasp.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/libusbhsfs/usbhsfs_uasp.h")
target_include_directories(libusbhsfs PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/libusbhsfs"
    "${vita3k_libusbhsfs_SOURCE_DIR}/source"
    "${_ntfs3g_gen_inc}")
# Keep libusbhsfs' embedded FatFs timestamp hook private from any other FatFs copy.
target_compile_definitions(libusbhsfs PRIVATE get_fattime=usbhsfs_get_fattime)

add_library(vita3k_switch_storage INTERFACE)
target_link_libraries(vita3k_switch_storage INTERFACE smb2 libusbhsfs vita3k_ntfs_3g)
target_include_directories(vita3k_switch_storage INTERFACE
    "${vita3k_libsmb2_SOURCE_DIR}/include"
    "${vita3k_libusbhsfs_SOURCE_DIR}/include")
