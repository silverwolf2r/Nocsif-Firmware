/*
 * NocSif: build-time guard for the fatfs override (see README.md).
 *
 * This file is compiled with exactly the flags of the SDK's ff.c next to it. Nothing is #included above the
 * checks, so _FFCONF_DEFINED can only be set here by the forced "-include src/ffconf.h". If a build system
 * drops that flag, ff.c would silently build WITHOUT exFAT (from the SDK's own ffconf.h) while every other
 * file sees the exFAT struct layout through src/ff.h. Fail loudly instead.
 */
#if !defined(_FFCONF_DEFINED) || !defined(FF_FS_EXFAT) || FF_FS_EXFAT != 1
#error "components/fatfs: the forced -include of src/ffconf.h did not reach the FatFs sources (exFAT would be off in ff.c)"
#endif

#if !defined(NOCSIF_FATFS_CONFIG)
#error "components/fatfs: NOCSIF_FATFS_CONFIG missing - dependents would not rebuild on a FatFs config change"
#endif

#include "ff.h"

#if FF_DEFINED != FFCONF_DEF
#error "components/fatfs: ff.h / ffconf.h revision mismatch"
#endif

/* Referenced nowhere; keeps this translation unit non-empty under -Wpedantic. */
const int nocsif_fatfs_exfat_enabled = FF_FS_EXFAT;
