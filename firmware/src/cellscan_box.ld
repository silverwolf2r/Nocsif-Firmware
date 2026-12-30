/* LTE Mode's mailbox (components/nomodem/include/cellscan_box.h) is the top 2 KB of RTC slow RAM, used by address. Nothing else may be
 * linked there. */
ASSERT(_rtc_force_slow_end <= 0x50001800, "RTC slow RAM data reaches LTE Mode's mailbox at 0x50001800 (cellscan_box.h)")
