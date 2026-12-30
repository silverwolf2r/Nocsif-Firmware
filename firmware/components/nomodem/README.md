# nomodem: the receiver of LTE Mode

The 2G to 5G cell scanner of [NoModem](https://github.com/jonathanmuller/NoModem) as a part of NocSif: it uses the ESP32-S3's own Wi-Fi
radio as a receiver between about 1840 and 2780 MHz, and the LoRa chip for 2G and 3G at 850 and 900 MHz. NocSif's side of it (the boot mode, the screens): `docs/design/lte-mode.md`,
`src/ltemode.h`, `src/apps/lte.c`. What the rest of NocSif may call is in `include/nomodem.h`.

| Folder | |
|---|---|
| `nocsif/` | ours: the scan task and its jobs (`engine.c`), the memory of the mode (`nomodem_mem.c`) |
| `scan/` | NoModem's `apps/cell_scan` with our additions: 5G meter, names of 5G networks, live picture, phone detector |
| `lte20/`, `lte_phy/`, `nr/` | NoModem's 4G and 5G decoders, the receiving parts |
| `old/` | 2G and 3G: where the carriers are, the 2G receiver, what 3G towers broadcast, recordings instead of the radio |
| `sub/` | ours: the LoRa chip (SX1262) as a 2G and 3G receiver below 1 GHz, and what it knows about the watch's crystal |
| `tests/` | for the PC: the baseline of Watch for changes, and its loop in `src/ltewatch.c` |
| `umts/` | NoModem's 3G receiver, the receiving part: the broadcast channel only |
| `esp_sdr/`, `sdr_os/` | the radio layer (esp-sdr), the receiving part |
| `receive_only.py` | fails the build when this code could send (the LoRa chip included), or write flash or settings |

## Where it comes from

NoModem at commit `925daf610e4b`, plus the watch additions that were NocSif's separate scanner firmware before (`firmware/cellscan`, up to
commit `4c978c9`). Changed for life inside NocSif:

- **2G and 3G** (`old/`, `umts/`) come from NoModem and from NocSif's branch `Clankert/lte-features-b7c848` (commits `29b898f`, `0b285d9`), which made
  watch-sized readers of NoModem's for the separate scanner firmware. New here: what makes the streams keep up inside NocSif (`docs/design/lte-mode.md`, "Streams"). Left out: paging and everything else beyond a tower's broadcast.
- **Watch for changes** (`scan/base.c`, `include/base.h`, `tests/base_test.c`) is ours, not NoModem's: written for the separate scanner firmware on that same branch (`29b898f`).
  New here: searches with holes, and searches of other bands, are told apart from "gone"; the loop, the storage and the screen are NocSif's (`src/ltewatch.c`, `src/apps/lte_watch.c`).
- **It only receives.** What sends was taken out, not just left uncalled: transmit filter, DAC playback, encoders, everything that
  renders an uplink signal. `receive_only.py` keeps it that way.
- **Memory.** The separate firmware owned 192 KB of fixed internal RAM. Here two 64 KB banks are left out of the heap, only in LTE Mode's
  boot (`nomodem_mem.c`). Long captures (names of networks) need a third, which is NocSif's heap: while the radio
  writes there (some 16 ms in all), everything else stands still, and what was in it is saved before and put back after (`esp_sdr_rx_span.c`).
- Tables and work areas moved from internal RAM to flash or PSRAM.
- ESP-IDF 5.5 instead of 6.1.
- Left out: the console, the USB receiver for a computer ("PC radio"), NoModem's other apps.

## Licence

NoModem is **AGPL-3.0-or-later** (`LICENSE`), its radio layer esp-sdr GPL-3.0-or-later, the decoders' srsRAN parts AGPL-3.0. This folder stays under
these terms, our changes included. It is linked into NocSif: whoever hands out a NocSif build with it has to offer the
source of the whole firmware under the AGPL. A build for your own watch needs nothing.
