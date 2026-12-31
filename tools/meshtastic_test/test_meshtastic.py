#!/usr/bin/env python3
"""PC test of firmware/src/meshtastic.c: builds it with zig cc and talks to it as another Meshtastic node would.

The other node is written here from the protocol definitions with Python's `cryptography` AES, so an error in the C
code cannot hide behind the same error in the test. Needs: pip install ziglang cryptography. No watch, no radio.

    python tools/meshtastic_test/test_meshtastic.py
"""
import ctypes as C
import hashlib
import os
import pathlib
import struct
import subprocess
import sys
import tempfile

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

ROOT = pathlib.Path(__file__).resolve().parents[2]
SRC = ROOT / "firmware" / "src"
IDF = pathlib.Path(os.environ.get("IDF_PATH", pathlib.Path.home() / ".platformio/packages/framework-espidf"))
MBED = IDF / "components/mbedtls/mbedtls"
PUBLIC = bytes.fromhex("d4f1bb3a20290759f0bcffabcf4e6901")
ALL = 0xFFFFFFFF
BAD, DUP, ECHO, SEALED, TEXT, NAME, OTHER = range(7)
RECEIVED, QUEUED, SENT, RELAYED, FAILED = range(5)


class Cfg(C.Structure):
    _fields_ = [("preset", C.c_int), ("hops", C.c_int), ("dbm", C.c_int), ("priv_name", C.c_char * 12), ("priv_key", C.c_char * 48)]


class Msg(C.Structure):
    _fields_ = [("seq", C.c_uint32), ("frm", C.c_uint32), ("to", C.c_uint32), ("id", C.c_uint32), ("us", C.c_int64),
                ("rssi", C.c_int16), ("snr_x4", C.c_int8), ("hops", C.c_uint8), ("chan", C.c_uint8), ("state", C.c_uint8),
                ("who", C.c_char * 26), ("text", C.c_char * 234)]


class Stats(C.Structure):
    _fields_ = [(n, C.c_uint32) for n in "rx crc_bad bad dup sealed text names other tx tx_fail relayed".split()] + [
        ("nodes", C.c_int), ("last_us", C.c_int64), ("last_rssi", C.c_int), ("last_snr_x4", C.c_int), ("last_from", C.c_uint32)]


def build(d):
    (d / "cfg.h").write_text("#define MBEDTLS_AES_C\n#define MBEDTLS_SHA256_C\n#define MBEDTLS_PLATFORM_C\n")
    (d / "rnd.c").write_text("#include <stdint.h>\nstatic uint32_t x = 2463534242u;\n"
                             "uint32_t esp_random(void) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; }\n")
    out = d / ("mt.dll" if os.name == "nt" else "mt.so")
    exp = ["-Wl,--export-all-symbols"] if os.name == "nt" else ["-fPIC"]
    subprocess.run([sys.executable, "-m", "ziglang", "cc", "-shared", "-O1", "-Wall", "-Wextra", "-Werror=implicit-function-declaration",
                    "-fsanitize=undefined", "-fsanitize-undefined-trap-on-error", *exp, f'-DMBEDTLS_CONFIG_FILE="{(d / "cfg.h").as_posix()}"',
                    "-I", str(MBED / "include"), "-I", str(MBED / "library"), "-I", str(SRC), str(SRC / "meshtastic.c"), str(d / "rnd.c"),
                    str(MBED / "library/aes.c"), str(MBED / "library/sha256.c"), str(MBED / "library/platform.c"), str(MBED / "library/platform_util.c"), "-o", str(out)], check=True)
    return C.CDLL(str(out))


# ---- the other node ----
def ctr(key, frm, pid, data):
    e = Cipher(algorithms.AES(key), modes.CTR(struct.pack("<QII", pid, frm, 0))).encryptor()
    return e.update(data) + e.finalize()


def xor(b):
    x = 0
    for c in b:
        x ^= c
    return x


def ld(field, b):
    n = len(b)
    return bytes([field << 3 | 2]) + (bytes([n]) if n < 128 else bytes([n & 127 | 128, n >> 7])) + b


def packet(port, pay, frm, pid, to=ALL, name="LongFast", key=PUBLIC, limit=3, start=3, extra=b""):
    data = bytes([8, port]) + ld(2, pay) + extra
    return struct.pack("<IIIBBBB", to, frm, pid, limit | start << 5, xor(name.encode()) ^ xor(key), 0, 0) + ctr(key, frm, pid, data)


def unpack(f, name="LongFast", key=PUBLIC):
    to, frm, pid, flags, h, nxt, rel = struct.unpack("<IIIBBBB", f[:16])
    assert h == xor(name.encode()) ^ xor(key), "channel hash"
    return to, frm, pid, flags, nxt, rel, ctr(key, frm, pid, f[16:])


def main():
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as td:
        run(build(pathlib.Path(td)))


def run(m):
    m.nocsif_mt_freq_us.restype = m.nocsif_mt_freq.restype = C.c_float
    m.nocsif_mt_airtime_ms.restype = m.nocsif_mt_send.restype = m.nocsif_mt_msg_last_seq.restype = C.c_uint32
    m.nocsif_mt_configure.restype = m.nocsif_mt_msg_get.restype = m.nocsif_mt_tx_pending.restype = m.nocsif_mt_tx_due.restype = C.c_bool
    m.nocsif_mt_send.argtypes = [C.c_char_p, C.c_int, C.c_int64]
    m.nocsif_mt_configure.argtypes = [C.POINTER(Cfg), C.c_uint32]
    ME, HER = 0x46EB50AA, 0xA1B2C3D4
    now = [10_000_000]
    checks = 0

    def ok(cond, what):
        nonlocal checks
        checks += 1
        if not cond:
            raise SystemExit(f"FAIL: {what}")

    def rx(f, rssi=-90, snr=24):
        return m.nocsif_mt_rx(bytes(f), len(f), rssi, snr, C.c_int64(now[0]))

    def msg(i=0):
        s = Msg()
        return s if m.nocsif_mt_msg_get(i, C.byref(s)) else None

    def stats():
        s = Stats()
        m.nocsif_mt_stats(C.byref(s))
        return s

    def tx():
        b, n = (C.c_uint8 * 255)(), C.c_int()
        due = m.nocsif_mt_tx_due(C.c_int64(now[0]))
        h = m.nocsif_mt_tx_next(b, C.byref(n), C.c_int64(now[0]))
        ok(due == (h >= 0), "tx_due says what tx_next does")
        return h, bytes(b[:n.value]) if h >= 0 else b""

    # frequencies: 906.875 MHz is the documented US LongFast slot; the rest follows from the same published formula
    for i, (nm, f) in enumerate([("LongFast", 906.875), ("MediumFast", 913.125), ("MediumSlow", 914.875), ("LongMod", 902.6875), ("LongSlow", 905.3125),
                                 ("LongTurbo", 908.75), ("ShortFast", 918.875), ("ShortSlow", 920.625), ("ShortTurbo", 926.75)]):
        ok(abs(m.nocsif_mt_freq_us(i, nm.encode()) - f) < 0.001, f"{nm} frequency")
    ok(680 <= m.nocsif_mt_airtime_ms(0, 56) <= 700, "LongFast airtime of 56 bytes")     # 84.25 symbols of 8.192 ms

    # keys
    key = (C.c_uint8 * 32)()
    ok(m.nocsif_mt_key_parse(b"AQ==", key) == 16 and bytes(key[:16]) == PUBLIC, "AQ== is the public key")
    ok(m.nocsif_mt_key_parse(b"Ag==", key) == 16 and key[15] == PUBLIC[15] + 1, "Ag== is the next one")
    ok(m.nocsif_mt_key_parse(b"AA==", key) == 0, "AA== is no encryption")
    for bad in (b"", b"AQI=", b"!!", b"A" * 60):
        ok(m.nocsif_mt_key_parse(bad, key) == -1, f"bad key {bad}")
    import base64
    b = C.create_string_buffer(48)
    for _ in range(20):
        m.nocsif_mt_key_make(b)
        k = base64.b64decode(b.value, validate=True)
        ok(len(k) == 16 and m.nocsif_mt_key_parse(b.value, key) == 16 and bytes(key[:16]) == k, "made key round trip")
    for words in ("", "blue horse 42", "x" * 47, "caf\u00e9"):
        m.nocsif_mt_key_from_words(words.encode(), b)
        ok(base64.b64decode(b.value, validate=True) == hashlib.sha256(words.encode()).digest()[:16], "key from words")

    # before a setup nothing works and nothing crashes
    ok(rx(packet(1, b"x", HER, 1)) == BAD and m.nocsif_mt_send(b"x", 0, 1) == 0 and tx()[0] == -1, "not configured")

    k256 = bytes(range(32))
    ok(not m.nocsif_mt_configure(Cfg(0, 3, 20, b"Team", b"nonsense!"), ME), "a bad private key is refused")
    ok(m.nocsif_mt_send(b"secret", 1, now[0]) == 0, "... and its channel stays shut")
    ok(m.nocsif_mt_configure(Cfg(0, 3, 20, b"Team", base64.b64encode(k256)), ME), "configure")
    ok(abs(m.nocsif_mt_freq() - 906.875) < 0.001, "configured frequency")

    # receive
    ok(rx(packet(1, "Hi – it’s 5° 👍🏽👍 ok…".encode(), HER, 100, limit=1)) == TEXT, "public text")
    s = msg()
    ok(s.text == b"Hi - it's 5? ? ok..." and s.who == b"!a1b2c3d4" and s.hops == 2 and s.chan == 0 and s.rssi == -90 and s.snr_x4 == 24,
       f"its fields: {s.text} {s.who} {s.hops}")
    ok(rx(packet(1, b"again", HER, 100, limit=0)) == DUP and m.nocsif_mt_msg_count() == 1, "a passed-on copy counts once")
    ok(rx(packet(1, b"private", HER, 101, name="Team", key=k256)) == TEXT and msg().chan == 1 and msg().text == b"private", "AES-256 private text")
    ok(rx(packet(1, b"other", HER, 102, name="Else", key=bytes(16))) == SEALED, "unknown channel")
    twin = bytearray(k256); twin[0] ^= 0x55; twin[1] ^= 0x55                             # same 1-byte hash, other key
    ok(rx(packet(1, b"other", HER, 103, name="Team", key=bytes(twin))) == SEALED, "same hash, wrong key")
    ok(rx(packet(1, b"to somebody", HER, 104, to=0x1234)) == OTHER, "someone else's direct text is not shown")
    ok(rx(packet(1, b"to me", HER, 105, to=ME)) == TEXT and msg().text == b"to me", "direct text to this node")
    ok(rx(packet(1, b"r" * 233, HER, 106)) == TEXT and msg().text == b"r" * 233, "the longest text")
    ok(rx(packet(1, b"reply", HER, 107, extra=b"\x3d\x01\x02\x03\x04\x48\x01")) == TEXT, "text with reply id + bitfield")
    user = ld(1, b"!a1b2c3d4") + ld(2, "Büro Node".encode()) + ld(3, b"BN") + b"\x28\x09" + ld(8, bytes(32))
    ok(rx(packet(4, user, HER, 108)) == NAME and msg().who == b"B?ro Node" and stats().nodes == 1, "a name also lands on earlier texts")
    ok(rx(packet(3, b"\x0d\0\0\0\0", HER, 109)) == OTHER, "position")
    for f in (b"", b"\0" * 16, b"\0" * 40, b"\xff" * 40):
        ok(rx(f) == BAD, "junk frame")
    import random
    r = random.Random(1)
    for i in range(20000):                                                               # noise must neither crash (UBSan) nor become a text
        f = bytearray(r.randbytes(r.randrange(17, 255)))
        if i & 1:
            f[13] = 0x08                                                                 # the public channel's hash: goes through decrypt + decode
        rx(f)
    st = stats()
    ok(st.text < 30, f"noise read as text {st.text} times")

    # send: our name first, then the text; the other node reads both
    m.nocsif_mt_msg_clear()
    ok(m.nocsif_mt_msg_count() == 0 and msg() is None, "clear")
    now[0] += 1_000_000
    seq = m.nocsif_mt_send(b"hello from the watch", 0, now[0])
    ok(seq > 0 and msg().state == QUEUED and msg().who == b"me", "queued")
    h, f = tx()
    to, frm, pid0, flags, nxt, rel, d = unpack(f)
    ok((to, frm, flags, nxt, rel) == (ALL, ME, 3 | 3 << 5, 0, ME & 255) and d[:3] == b"\x08\x04\x12" and b"\x12\x0bNocSif 50aa\x1a\x0450aa\x28\xff\x01\x38\x01" in d
       and b"\x0a\x09!46eb50aa" in d, f"our name packet {d}")
    m.nocsif_mt_tx_result(h, True, C.c_int64(now[0]))
    h, f = tx()
    to, frm, pid, flags, nxt, rel, d = unpack(f)
    ok(d == b"\x08\x01\x12\x14hello from the watch\x48\x00" and flags == (3 | 8 | 3 << 5) and to == ALL and pid not in (0, pid0), f"our text packet {d} {flags}")
    ok(tx()[0] == -1, "one at a time")
    m.nocsif_mt_tx_result(h, True, C.c_int64(now[0]))
    ok(msg().state == SENT and tx()[0] == -1 and m.nocsif_mt_tx_pending(), "sent, waits before the repeat")
    now[0] += 20_000_000
    h, f2 = tx()
    ok(h >= 0 and f2 == f, "the repeat is the same packet")
    m.nocsif_mt_tx_result(h, True, C.c_int64(now[0]))
    back = bytearray(f); back[12] -= 1; back[15] = 0x77
    ok(rx(back) == ECHO and msg().state == RELAYED and not m.nocsif_mt_tx_pending(), "passed on: no more repeats")

    ok(m.nocsif_mt_send(b"psst", 1, now[0]) > 0, "private send")
    h, f = tx(); m.nocsif_mt_tx_result(h, True, C.c_int64(now[0]))                        # the name, once per channel
    ok(unpack(f, "Team", k256)[6][:2] == b"\x08\x04", "name on the private channel")
    for i in range(3):
        h, f = tx()
        ok(h >= 0 and unpack(f, "Team", k256)[6] == b"\x08\x01\x12\x04psst\x48\x00", "private text")
        m.nocsif_mt_tx_result(h, False, C.c_int64(now[0]))
        now[0] += 20_000_000
    ok(msg().state == FAILED and tx()[0] == -1 and not m.nocsif_mt_tx_pending(), "three failures: not sent")

    # direct range only: one try, no acknowledgement asked, zero hops
    ok(m.nocsif_mt_configure(Cfg(0, 0, -9, b"", b""), ME) and m.nocsif_mt_send(b"x", 1, now[0]) == 0, "no private channel")
    ok(m.nocsif_mt_send(b"y" * 400, 0, now[0]) > 0, "long text")
    h, f = tx()
    ok(unpack(f)[3] == 0 and unpack(f)[6][3:5] == b"\xc8\x01" and len(f) == 16 + 5 + 200 + 2, "cut to 200, hops 0")
    m.nocsif_mt_tx_result(h, True, C.c_int64(now[0]))
    ok(msg().state == SENT and not m.nocsif_mt_tx_pending(), "done after one try")
    ok([bool(m.nocsif_mt_send(b"q", 0, now[0])) for _ in range(5)] == [True] * 4 + [False], "queue of four")

    print(f"OK: {checks} checks; 20000 noise frames gave {st.text - 5} texts, {st.sealed} sealed")


if __name__ == "__main__":
    main()
