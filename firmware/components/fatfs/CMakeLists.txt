# NocSif: ESP-IDF's `fatfs` component with exFAT switched ON. See README.md.
#
# This overrides the SDK's component of the same name but builds the SDK's OWN sources (ff.c, the 2 MB of
# code-page tables in ffunicode.c, diskio, the VFS glue) straight from ${IDF_PATH}. Only the FatFs config
# header differs: src/ffconf.h is the SDK's file with FF_FS_EXFAT 0 -> 1. ffconf.h has an include guard, so
# forcing ours in first (-include, below) makes the SDK's own copy a no-op inside those sources. Every other
# component reaches "ff.h" through this component's include dirs, i.e. src/ here, whose ff.h includes our
# ffconf.h — so every file that sees FatFs's structs sees the same (exFAT) layout.
#
# The copies here (ff.h, diskio.h, Kconfig, and ffconf.h apart from that one line) must stay byte-identical
# to the SDK's: checked below at configure time, so an IDF upgrade fails loudly instead of mixing versions.
# To re-sync: copy those four files from ${IDF_PATH}/components/fatfs again and re-apply the exFAT line.

idf_build_get_property(target IDF_TARGET)
idf_build_get_property(idf_path IDF_PATH)
set(idf_fatfs "${idf_path}/components/fatfs")

function(nocsif_fatfs_read_normalized path out)
    file(READ "${path}" text)
    string(REPLACE "\r\n" "\n" text "${text}")
    set(${out} "${text}" PARENT_SCOPE)
endfunction()

foreach(f "src/ff.h" "src/diskio.h" "Kconfig")
    nocsif_fatfs_read_normalized("${CMAKE_CURRENT_LIST_DIR}/${f}" ours)
    nocsif_fatfs_read_normalized("${idf_fatfs}/${f}" theirs)
    if(NOT ours STREQUAL theirs)
        message(FATAL_ERROR "components/fatfs/${f} differs from ${idf_fatfs}/${f}: the SDK's FatFs changed. "
                            "Re-sync this override (see components/fatfs/README.md).")
    endif()
endforeach()
# ffconf.h = the SDK's file plus exactly two NocSif edits: undo them and it must match the SDK byte for byte.
#   1. FF_FS_EXFAT 0 -> 1.
#   2. FF_USE_LABEL as a 0/1 value. The SDK defines it as the bare CONFIG_FATFS_USE_LABEL, which is undefined
#      when labels are off; FatFs's exFAT code (dir_read) tests FF_USE_LABEL in a C expression, so the SDK's
#      config cannot build exFAT at all without this.
nocsif_fatfs_read_normalized("${CMAKE_CURRENT_LIST_DIR}/src/ffconf.h" ours)
nocsif_fatfs_read_normalized("${idf_fatfs}/src/ffconf.h" theirs)
set(label_ours "#ifdef CONFIG_FATFS_USE_LABEL\t/* NocSif: 0/1, not a bare CONFIG_ name: exFAT code tests it in C, not #if */\n#define FF_USE_LABEL\t1\n#else\n#define FF_USE_LABEL\t0\n#endif\n")
string(REGEX REPLACE "#define FF_FS_EXFAT\t\t1\t[^\n]*\n" "#define FF_FS_EXFAT\t\t0\n" ours_as_sdk "${ours}")
string(REPLACE "${label_ours}" "#define FF_USE_LABEL\tCONFIG_FATFS_USE_LABEL\n" ours_as_sdk "${ours_as_sdk}")
if(ours_as_sdk STREQUAL ours OR NOT ours_as_sdk STREQUAL theirs)
    message(FATAL_ERROR "components/fatfs/src/ffconf.h is not the SDK's ffconf.h plus the two NocSif edits "
                        "(FF_FS_EXFAT 1, FF_USE_LABEL 0/1). Re-sync this override (see components/fatfs/README.md).")
endif()

string(MD5 ffconf_md5 "${ours}")
string(SUBSTRING "${ffconf_md5}" 0 8 ffconf_id)

set(srcs "nocsif_fatfs_check.c"
         "${idf_fatfs}/diskio/diskio.c"
         "${idf_fatfs}/diskio/diskio_rawflash.c"
         "${idf_fatfs}/diskio/diskio_wl.c"
         "${idf_fatfs}/src/ff.c"
         "${idf_fatfs}/src/ffunicode.c")

set(include_dirs "src" "${idf_fatfs}/diskio")

set(requires "wear_levelling")
set(priv_requires "")

if(${target} STREQUAL "linux")
    list(APPEND srcs "${idf_fatfs}/port/linux/ffsystem.c")
else()
    list(APPEND srcs "${idf_fatfs}/port/freertos/ffsystem.c"
                     "${idf_fatfs}/diskio/diskio_sdmmc.c"
                     "${idf_fatfs}/vfs/vfs_fat.c"
                     "${idf_fatfs}/vfs/vfs_fat_sdmmc.c"
                     "${idf_fatfs}/vfs/vfs_fat_spiflash.c")

    list(APPEND include_dirs "${idf_fatfs}/vfs")

    list(APPEND requires "sdmmc" "esp_driver_sdmmc" "esp_driver_sdspi")

    list(APPEND priv_requires "vfs" "esp_driver_gpio")
endif()

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS ${include_dirs}
                       REQUIRES ${requires}
                       PRIV_REQUIRES ${priv_requires})

# The SDK's ff.c / ffunicode.c include "ff.h" -> "ffconf.h" from their own directory first; pre-including
# ours sets the include guard so that copy is skipped and these sources build with exFAT on, too.
# GCC's one-token "--include=FILE" on purpose: CMake hands "-include FILE" (even as "SHELL:-include FILE") to
# PlatformIO as two compile fragments, PlatformIO parses each fragment on its own, and the bare "-include"
# then loses its argument (the path lands in LIBS). nocsif_fatfs_check.c fails the build if the forced
# include ever goes missing again.
target_compile_options(${COMPONENT_LIB} PRIVATE "--include=${CMAKE_CURRENT_LIST_DIR}/src/ffconf.h")

# Every file that can see ff.h gets this define, so switching FatFs's config changes their compile command.
# PlatformIO builds with SCons' implicit_cache, and SCons leaves include paths out of a file's build signature,
# so without it a warm build dir keeps its old ff.h users (FAT32-only struct layout) next to an exFAT FatFs.
# The value tracks ffconf.h, so any later config change rebuilds them too.
target_compile_definitions(${COMPONENT_LIB} PUBLIC "NOCSIF_FATFS_CONFIG=0x${ffconf_id}")
