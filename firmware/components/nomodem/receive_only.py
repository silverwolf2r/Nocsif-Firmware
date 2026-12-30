# SPDX-License-Identifier: AGPL-3.0-or-later
"""After the link (platformio.ini, extra_scripts): LTE Mode only receives, and its receiver leaves the flash alone. The build fails
when nomodem's objects hold or call anything that sends on the radio, or that writes flash or settings (NocSif's own code stores the
crystal's error for it). The three transmitter calls it may make switch it off (esp_sdr_rx.c). It is what NoModem's no_tx.cmake and
the watch patch's no_flash_write.cmake did for the separate firmware.
The LoRa chip (sub/) sends when it is told to by a command byte: its driver may not know one of those, and must refuse them."""
import os
import re
import subprocess

OFF_ONLY = {"rom_pbus_xpd_tx_off", "stop_tx_tone", "force_txon_mode"}
SENDS = re.compile(r"tx|dac|80211|sendto|_pa_|esp_wifi_|esp_ble|hci|vhci", re.I)
WRITES = re.compile(r"nvs_|flash|esp_partition|esp_ota", re.I)
LORA_SENDS = {0x83: "SetTx", 0xD1: "SetTxContinuousWave", 0xD2: "SetTxInfinitePreamble", 0x0E: "WriteBuffer", 0x95: "SetPaConfig", 0x8E: "SetTxParams"}
LORA_REFUSES = "if (" + " || ".join(f"c == 0x{c:02X}" for c in LORA_SENDS) + ") return false;"
HARMLESS = {"esp_wifi_bt_power_domain_on", "wifi_module_enable", "gdma_ll_tx_is_desc_fsm_idle"}


def check(nm, archive):
    out = subprocess.run([nm, "-g", archive], capture_output=True, text=True, check=True).stdout
    names = {ln.split()[-1] for ln in out.splitlines() if re.search(r" [A-Za-z] \S+$", ln)}
    if "nomodem_start" not in names:
        return ["nomodem_start is missing: wrong archive?"]
    return sorted(n for n in names if (SENDS.search(n) or WRITES.search(n)) and n not in OFF_ONLY | HARMLESS)


def check_lora(driver):
    with open(driver, encoding="utf-8") as f:
        text = f.read()
    bad = [LORA_SENDS[int(v, 16)] for v in re.findall(r"\bC_\w+ = (0x[0-9A-Fa-f]+)", text) if int(v, 16) in LORA_SENDS]
    if text.count(LORA_REFUSES) != 1:
        bad.append("no refusal of the sending commands in command()")
    if len(re.findall(r"spi_device_\w*(?:trans|start|end)\w*\(", text)) != 1:
        bad.append("another way to the chip than transfer()")
    return bad


def after_link(target, source, env):
    nm = env.subst("$CC").replace("gcc", "nm")
    bad = check(nm, env.subst("$BUILD_DIR/esp-idf/nomodem/libnomodem.a"))
    bad += check_lora(os.path.join(env.subst("$PROJECT_DIR"), "components", "nomodem", "sub", "sub_rx.c"))
    if bad:
        print("receive_only: LTE Mode must not send or write flash, but its code has: " + ", ".join(bad))
        return 1
    print("receive_only: LTE Mode's code has nothing that sends (the LoRa chip included) or writes flash")
    return 0


try:
    Import("env")  # noqa: F821 (PlatformIO's)
    env.AddPostAction("$BUILD_DIR/${PROGNAME}.elf", after_link)  # noqa: F821
except NameError:
    pass
