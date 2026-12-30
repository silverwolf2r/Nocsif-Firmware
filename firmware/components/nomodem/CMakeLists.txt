# nomodem: NoModem's receive-only 4G/5G cell scanner as a part of NocSif (README.md: where it comes from, what was left out).
# AGPL-3.0-or-later (LICENSE); esp_sdr/ is GPL-3.0-or-later.
set(phy_o2 crc sequence cbsegm tc_interl_lte ra dft_pruned turbo)
set(phy_os system_info vecstub phy_worker cell_regs)
set(phy)
foreach(f ${phy_o2} ${phy_os} dl_rar)
  list(APPEND phy "lte_phy/${f}.c")
endforeach()
set(phy_asm lte_phy/fft_sc16.S lte_phy/pie_rotate.S lte_phy/pie_vit.S lte_phy/turbo_pie.S)
set(lte20 lte20/lte20_front.c lte20/lte20_pdcch.c lte20/lte20_pdsch.c lte20/lte20_rx.c)
set(nr nr/nr_code.c nr/nr_dl.c)
set(math scan/pss.c scan/wide.c scan/sss.c scan/synth.c scan/nr.c scan/nr_si.c scan/live_dsp.c scan/phone_dsp.c)
# 2G and 3G. umts/k9_pie.S and k9_tab.h were made by NoModem's gen_k9.py.
set(old old/gsm.c old/spec.c old/narrow.c umts/wcdma.c umts/wcdma_rx.c sub/gsm_bits.c sub/umts_bits.c)
set(old_asm old/narrow_pie.S umts/wcdma_lean16.S umts/k9_pie.S)
set(plain old/old_scan.c old/umts_si.c old/play.c sub/sub_rx.c sub/sub_scan.c scan/scan.c scan/sib1.c scan/nr_scan.c scan/live.c scan/base.c nocsif/engine.c nocsif/nomodem_mem.c
    esp_sdr/esp_sdr.c esp_sdr/esp_sdr_rx.c esp_sdr/esp_sdr_rx_span.c esp_sdr/esp_sdr_fill.S sdr_os/sdr_os.c)

idf_component_register(
    SRCS ${phy} ${phy_asm} ${lte20} lte20/lte20_pie.S ${nr} nr/nr_pie.S ${math} ${old} ${old_asm} ${plain}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "nocsif" "scan" "sdr_os/include" "esp_sdr" "esp_sdr/include" "esp_sdr/upstream" "lte_phy" "lte_phy/include"
                      "lte20" "lte20/include" "nr" "nr/include" "old" "umts" "sub"
    LDFRAGMENTS "linker.lf"
    REQUIRES freertos
    PRIV_REQUIRES esp_phy esp_wifi esp_hw_support esp_system esp_timer esp_rom heap soc hal log xtensa esp_driver_spi esp_driver_gpio)

# As NoModem builds them.
target_compile_definitions(${COMPONENT_LIB} PRIVATE CONFIG_LTE_PHY_ANY_CELL=1 _GNU_SOURCE WCDMA_IN_FLASH=1 WCDMA_SEARCH_RATIO=4.3f)
target_compile_options(${COMPONENT_LIB} PRIVATE -fno-strict-aliasing -Wno-format -Wno-unused-function -Wno-unused-variable)
foreach(f ${phy_o2})
  set_source_files_properties("lte_phy/${f}.c" PROPERTIES COMPILE_OPTIONS "-O2;-include;${CMAKE_CURRENT_LIST_DIR}/sdr_os/include/sdr_builtins.h")
endforeach()
foreach(f ${phy_os})
  set_source_files_properties("lte_phy/${f}.c" PROPERTIES COMPILE_OPTIONS "-Os;-include;${CMAKE_CURRENT_LIST_DIR}/sdr_os/include/sdr_builtins.h")
endforeach()
set_source_files_properties(lte_phy/dl_rar.c PROPERTIES COMPILE_OPTIONS "-O3;-include;${CMAKE_CURRENT_LIST_DIR}/sdr_os/include/sdr_builtins.h")
set_source_files_properties(${lte20} PROPERTIES COMPILE_OPTIONS "-O2;-fcx-limited-range;-fno-math-errno")
set_source_files_properties(${nr} ${math} ${old} PROPERTIES COMPILE_OPTIONS "-O2;-ffast-math")
set_source_files_properties(scan/pss.c PROPERTIES COMPILE_DEFINITIONS CS_REF_LEN=NR_PSS_LEN)
set_source_files_properties(${plain} PROPERTIES COMPILE_OPTIONS "-Os")

# force_rx_gain() and force_txon_mode() are in IDF's RF test library, which IDF links only for its RF test builds.
idf_build_get_property(idf_path IDF_PATH)
target_link_libraries(${COMPONENT_LIB} INTERFACE "${idf_path}/components/esp_phy/lib/esp32s3/librftest.a")
# receive_only.py (platformio.ini, extra_scripts) fails the build when this code could send.
