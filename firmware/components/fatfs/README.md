# fatfs (NocSif override): ESP-IDF's FatFs with exFAT on

**Why:** File Share is slow to open on a FAT32 card because Windows reads the card's whole FAT before the
drive opens: 14.7 MB on a 64 GB card with 16 KB clusters (~13 s even with the read-ahead), and 3.8 MB at
best with 64 KB clusters, against a ~1.15 MB/s full-speed USB ceiling. An exFAT volume's mount reads only its
allocation bitmap (~120 KB on 64 GB), so the drive opens about as fast as a USB stick. SDXC cards (>32 GB)
ship as exFAT for the same reason.

**What:** the watch reads cards through FatFs (ChaN), which has supported exFAT since R0.12. ESP-IDF builds it
with `FF_FS_EXFAT 0` hard-coded in `components/fatfs/src/ffconf.h`, and there is no Kconfig switch for it.
That is why LilyGo, Arduino and the IDF examples all say "use FAT32". It is a build setting, not a
hardware limit.

**How:** this component overrides the SDK's `fatfs` but compiles the SDK's own sources from `${IDF_PATH}`.
- `src/ffconf.h` is the SDK's file, with only `FF_FS_EXFAT` set to 1.
- `src/ff.h`, `src/diskio.h` and `Kconfig` are verbatim copies. Every other component reaches `ff.h` through
  here, so all code sees one struct layout.
- `CMakeLists.txt` checks all four against the SDK at configure time. An IDF upgrade that changes them
  fails the build until they are re-synced.

**Consequences:**
- FAT12/16/32 cards still work as before.
- An exFAT card also mounts. `sd format` (`FM_ANY`) now makes exFAT on cards of 32 GiB and up, and FAT32
  below that.
- Firmware WITHOUT this override cannot read an exFAT card: /sd shows as unreadable. The data stays
  intact, because nothing auto-formats (`format_if_mount_failed = false`).

**`src/ffconf.h` = the SDK's file plus two edits.** The configure-time check undoes both and expects a
byte-for-byte match:
1. `FF_FS_EXFAT` is set to 1.
2. `FF_USE_LABEL` is a 0/1 value. The SDK defines it as the bare `CONFIG_FATFS_USE_LABEL`, which is undefined
   when labels are off. FatFs's exFAT code tests it in a C expression (`dir_read`), so the SDK's own config
   cannot build exFAT.

**Build-system notes (PlatformIO):**
- The SDK's `ff.c` gets our config through `--include=src/ffconf.h`, written as one token on purpose. A split
  `-include FILE` loses its path in PlatformIO. `nocsif_fatfs_check.c` fails the build if the forced
  include is missing.
- Every user of `ff.h` is compiled with `-DNOCSIF_FATFS_CONFIG=<hash of ffconf.h>`. SCons (with
  `implicit_cache`) leaves include paths out of the rebuild decision, so this is what makes a warm build
  folder rebuild them when the config changes.
- PlatformIO re-runs CMake only when files like `firmware/CMakeLists.txt` change. **After editing anything
  here, touch `firmware/CMakeLists.txt` (or clean).** Otherwise the hash, and with it the rebuild, doesn't
  happen.

**Re-sync after an IDF upgrade:**
1. Copy `src/ff.h`, `src/diskio.h`, `src/ffconf.h` and `Kconfig` from `${IDF_PATH}/components/fatfs`.
2. Re-apply the two edits to `src/ffconf.h` exactly as `CMakeLists.txt` expects them (tabs included).
