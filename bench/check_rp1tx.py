#!/usr/bin/env python3
import importlib.util, os, struct, subprocess, sys, tempfile, time, types, wave
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "tx", "rp1tx")
PLL = 200_000_000


def load_script(name):
    spec = importlib.util.spec_from_file_location(name, os.path.join(ROOT, "tx", name + ".py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


ref = load_script("rp1mashdithertx")
rds = load_script("rp1rdstx")


def write_wav(path, x, rate, channels=1):
    pcm = np.clip(np.rint(x * 32767), -32768, 32767).astype("<i2")
    if channels > 1:
        pcm = np.repeat(pcm, channels)
    with wave.open(path, "wb") as w:
        w.setnchannels(channels)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm.tobytes())


def ref_words(path, freq, rate, order):
    x, in_rate = ref.load_wav(path)
    args = types.SimpleNamespace(freq=freq, dev=75.0, rate=rate, order=order,
                                 tpdf=False)
    di, df, const_int, _, di_first = ref.build_table(x, in_rate, args)
    hi = np.full(len(df), di_first, dtype=np.uint64) if const_int else di.astype(np.uint64)
    return ((hi << np.uint64(16)) | (df.astype(np.uint64) >> np.uint64(16))).astype(np.uint32)


def c_words(src, freq, rate, order, extra=(), stdin=None):
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, "words.bin")
        cmd = [BIN, src, "--freq", str(freq), "--rate", str(rate),
               "--order", str(order), "--dump", out, *extra]
        r = subprocess.run(cmd, input=stdin, capture_output=True)
        if r.returncode != 0:
            sys.exit(f"FAIL: {' '.join(cmd)} exited {r.returncode}\n"
                     f"{r.stderr.decode()}{r.stdout.decode()}")
        return np.fromfile(out, dtype="<u4")


def check_bit_exact(tmp):
    rng = np.random.default_rng(7)
    t48 = np.arange(48000 * 3) / 48000
    music = sum(0.2 * np.sin(2 * np.pi * f0 * t48 + rng.uniform(0, 7))
                for f0 in (220, 997, 3100, 7040, 12500))
    music_wav = os.path.join(tmp, "music48k.wav")
    write_wav(music_wav, music, 48000, channels=2)
    tone_wav = os.path.join(tmp, "tone44k.wav")
    write_wav(tone_wav, 0.5 * np.sin(2 * np.pi * 1000 * np.arange(44100 * 3) / 44100), 44100)
    cases = [(tone_wav, 102.2, 88200, 3),
             (music_wav, 97.3, 88200, 0), (music_wav, 97.3, 88200, 1),
             (music_wav, 97.3, 88200, 2), (music_wav, 97.3, 88200, 3),
             (music_wav, 107.9, 44100, 1), (music_wav, 99.9, 228000, 3)]
    ok = True
    for path, freq, rate, order in cases:
        want = ref_words(path, freq, rate, order)
        got = c_words(path, freq, rate, order, extra=("--preemph", "0", "--resample", "linear"))
        same = len(want) == len(got) and bool(np.array_equal(want, got))
        detail = ""
        if not same:
            ok = False
            if len(want) != len(got):
                detail = f" (length {len(got)} vs {len(want)})"
            else:
                bad = np.flatnonzero(want != got)
                detail = f" ({len(bad)} words differ, first at {bad[0]})"
        print(f"{'ok  ' if same else 'FAIL'} bit-exact {os.path.basename(path)} "
              f"{freq} MHz {rate} Hz order {order}: {len(want)} words{detail}")
    return ok


def streamed_wav(x, rate, channels=1):
    pcm = np.rint(x * 32767).astype("<i2").tobytes()
    hdr = b"RIFF" + struct.pack("<I", 0xFFFFFFFF) + b"WAVE"
    hdr += b"fmt " + struct.pack("<IHHIIHH", 16, 1, channels, rate,
                                 rate * 2 * channels, 2 * channels, 16)
    hdr += b"LIST" + struct.pack("<I", 4) + b"INFO"
    hdr += b"data" + struct.pack("<I", 0xFFFFFFFF)
    return hdr + pcm


def tone_deviation(f_tone, preemph, freq=100.0, rate=88200):
    t = np.arange(44100 * 2) / 44100
    wav = streamed_wav(0.05 * np.sin(2 * np.pi * f_tone * t), 44100)
    words = c_words("-", freq, rate, 0, extra=("--preemph", str(preemph)),
                    stdin=wav).astype(np.float64)
    hz = PLL * 65536.0 / words - freq * 1e6
    hz = hz[rate // 2: rate // 2 + rate]
    n = np.arange(len(hz)) / rate
    return 2 * abs(np.mean(hz * np.exp(-2j * np.pi * f_tone * n)))


def check_preemphasis():
    ok = True
    for tau in (50, 75):
        lift = 20 * np.log10(tone_deviation(10000, tau) / tone_deviation(1000, tau))
        w = 2 * np.pi * tau * 1e-6
        want = 10 * np.log10((1 + (w * 10000) ** 2) / (1 + (w * 1000) ** 2))
        good = abs(lift - want) < 0.4
        ok &= good
        print(f"{'ok  ' if good else 'FAIL'} pre-emphasis {tau} us: 10 kHz is "
              f"{lift:+.2f} dB over 1 kHz (expected {want:+.2f})")
    flat = 20 * np.log10(tone_deviation(10000, 0) / tone_deviation(1000, 0))
    good = abs(flat) < 0.4
    ok &= good
    print(f"{'ok  ' if good else 'FAIL'} pre-emphasis off: 10 kHz is "
          f"{flat:+.2f} dB over 1 kHz (expected flat)")
    return ok


def stereo_decode(left, right, fs_in=48000, rate=228000):
    wav = streamed_wav(np.column_stack([left, right]).ravel(), fs_in, channels=2)
    words = c_words("-", 100.0, rate, 1, extra=("--preemph", "0", "--stereo"),
                    stdin=wav).astype(np.float64)
    hz = PLL * 65536.0 / words - 100e6
    hz = hz[rate // 2: rate // 2 + rate]
    n = np.arange(len(hz)) / rate
    pilot = 2 * np.mean(hz * np.exp(-2j * np.pi * 19000 * n))
    phase = np.angle(pilot * 1j)
    sub = np.sin(2 * (2 * np.pi * 19000 * n + phase))
    at_1k = np.exp(-2j * np.pi * 1000 * n)
    mid = 2 * np.mean(hz * at_1k)
    side = 2 * np.mean(2 * hz * sub * at_1k)
    return abs(pilot), abs(mid + side), abs(mid - side)


def check_stereo():
    t = np.arange(48000 * 2) / 48000
    tone = 0.5 * np.sin(2 * np.pi * 1000 * t)
    want_l = 0.9 * 0.95 * 0.5 * 75000
    ok = True

    pilot, l, r = stereo_decode(tone, np.zeros_like(t))
    sep = 20 * np.log10(max(r, 1e-9) / l)
    for name, good, text in (
            ("pilot level", abs(pilot / 7500 - 1) < 0.03, f"{pilot:.0f} Hz (expected 7500)"),
            ("left level", abs(l / want_l - 1) < 0.03, f"{l:.0f} Hz (expected {want_l:.0f})"),
            ("separation", sep < -40, f"right is {sep:.1f} dB below left (need under -40)")):
        ok &= good
        print(f"{'ok  ' if good else 'FAIL'} stereo {name}: {text}")

    hf = 0.5 * np.sin(2 * np.pi * 19000 * t)
    pilot, _, _ = stereo_decode(hf, hf)
    good = abs(pilot / 7500 - 1) < 0.03
    ok &= good
    print(f"{'ok  ' if good else 'FAIL'} stereo 15 kHz filter: pilot is {pilot:.0f} Hz "
          f"with a 19 kHz tone in the audio (expected 7500)")
    return ok


def rds_decode(hz, rate, names=None, repeats=1, groups=None):
    if rate % 2375:
        at = np.arange(int(len(hz) * 456000 / rate)) * rate / 456000
        hz, rate = np.interp(at, np.arange(len(hz)), hz), 456000
    n = np.arange(len(hz)) / rate
    whole = len(hz) // rate * rate
    pilot = np.mean((hz * np.exp(-2j * np.pi * 19000 * n))[:whole])
    phase = np.angle(pilot * 1j)
    base = hz * np.sin(3 * (2 * np.pi * 19000 * n + phase))
    spb = int(rate / 1187.5)
    acc = np.concatenate([[0], np.cumsum(base)])
    half = spb // 2

    def soft(off):
        a = np.arange(off, len(base) - spb, spb)
        return 2 * acc[a + half] - acc[a] - acc[a + spb]

    off = max(range(0, spb, 4), key=lambda o: np.mean(np.abs(soft(o))))
    d = (soft(off) < 0).astype(int)
    bits = d[1:] ^ d[:-1]

    def block(i, k):
        v = int("".join(map(str, bits[i:i + 26])), 2)
        data, chk = v >> 10, v & 0x3FF
        return data if (rds.crc10(data) ^ chk) == rds.OFFSET_WORDS[k] else None

    start = next((i for i in range(len(bits) - 104)
                  if all(block(i + 26 * k, k) is not None for k in range(4))), None)
    if start is None:
        return 0, 0, None, "", ""
    good = bad = 0
    heard = []
    ps, rt, pi = [" "] * 8, [" "] * 64, None
    for g in range(start, len(bits) - 104, 104):
        b = [block(g + 26 * k, k) for k in range(4)]
        good += sum(v is not None for v in b)
        bad += sum(v is None for v in b)
        if None in b:
            continue
        pi = b[0]
        if groups is not None:
            groups.append(b)
        if b[1] >> 11 == 0:
            i = 2 * (b[1] & 3)
            ps[i:i + 2] = chr(b[3] >> 8), chr(b[3] & 255)
            if i == 6 and names is not None:
                heard = (heard + ["".join(ps)])[-repeats:]
                if heard == ["".join(ps)] * repeats and names[-1:] != heard[-1:]:
                    names.append(heard[-1])
        elif b[1] >> 11 == 4:
            i = 4 * (b[1] & 15)
            rt[i:i + 4] = [chr(c) for v in b[2:] for c in (v >> 8, v & 255)]
    return good, bad, pi, "".join(ps), "".join(rt).split("\r")[0].rstrip()


def check_rds():
    return check_rds_at(456000) & check_rds_at(500000, "--dma")


def check_rds_at(rate, *mode):
    secs = 5
    t = np.arange(48000 * secs) / 48000
    left, right = 0.9 * np.sin(2 * np.pi * 1000 * t), 0.9 * np.sin(2 * np.pi * 14000 * t)
    wav = streamed_wav(np.column_stack([left, right]).ravel(), 48000, channels=2)
    words = c_words("-", 102.8, rate, 1, stdin=wav, extra=(
        "--preemph", "0", "--stereo", "--ps", "TESTFM", "--rt", "Hello from the Pi",
        "--pi", "1234", *mode)).astype(np.float64)
    hz = PLL * 65536.0 / words - 102.8e6
    good, bad, pi, ps, rt = rds_decode(hz[rate // 10:], rate)
    ok = True
    for name, passed, text in (
            ("blocks", good > 180 and bad == 0, f"{good} good, {bad} bad"),
            ("PI", pi == 0x1234, f"{pi if pi is None else hex(pi)}"),
            ("station name", ps == "TESTFM  ", repr(ps)),
            ("RadioText", rt == "Hello from the Pi", repr(rt)),
            ("total deviation", np.max(np.abs(hz)) < 77000,
             f"{np.max(np.abs(hz)):.0f} Hz peak with loud stereo audio (limit 75000 + rounding)")):
        ok &= passed
        print(f"{'ok  ' if passed else 'FAIL'} RDS at {rate} Hz, {name}: {text}")
    return ok


def check_extras():
    rate = 228000
    noon = 1798200000
    with tempfile.TemporaryDirectory() as d:
        txt = os.path.join(d, "rt.txt")
        with open(txt, "w") as f:
            f.write("Now playing: Some Artist - A Title\nSome Artist\nA Title\n")
        os.environ["TZ"] = "Europe/Paris"
        words = c_words("-", 102.8, rate, 1, stdin=streamed_wav(np.zeros(48000 * 12), 48000),
                        extra=("--ps", "TESTFM", "--rt-file", txt, "--pty", "10", "--ct",
                               "--tp", "--ta", "--speech", "--ecc", "E1", "--ptyn", "NEW BASS",
                               "--af", "98.4,101.2,107.9",
                               "--dump-time", str(noon - 5))).astype(np.float64)
    groups = []
    hz = PLL * 65536.0 / words - 102.8e6
    _, bad, _, _, rt = rds_decode(hz, rate, groups=groups)
    kinds = [b[1] >> 11 for b in groups]
    ok = True

    clock = [(i, b) for i, b in enumerate(groups) if b[1] >> 11 == 8]
    good = len(clock) == 1
    if good:
        i, (_, b2, b3, b4) = clock[0]
        mjd = (b2 & 3) << 15 | b3 >> 1
        hour, minute, offset = (b3 & 1) << 4 | b4 >> 12, b4 >> 6 & 63, b4 & 63
        at = i * 104 / 1187.5
        good = (mjd - 40587) * 86400 == noon - 43200 and (hour, minute, offset) == (12, 0, 2) \
            and 4.8 < at < 5.3
    tags = {}
    for _, b2, b3, b4 in (b for b in groups if b[1] >> 11 == 22):
        for kind, start, length in (((b2 & 7) << 3 | b3 >> 13, b3 >> 7 & 63, b3 >> 1 & 63),
                                    ((b3 & 1) << 5 | b4 >> 11, b4 >> 5 & 63, b4 & 31)):
            tags[kind] = rt[start:start + length + 1]
    announced = any(b[1] >> 11 == 6 and b[1] & 31 == 22 and b[3] == 0x4BD7 for b in groups)
    named = {b[1] & 1: "".join(chr(v >> 8) + chr(v & 255) for v in b[2:]) for b in groups if b[1] >> 11 == 20}
    basic = [b for b in groups if b[1] >> 11 == 0]
    others = {c for b in basic for c in (b[2] >> 8, b[2] & 255)}
    for name, passed, text in (
            ("flags", all(b[1] >> 10 & 1 for b in groups) and all(b[1] >> 3 & 3 == 2 for b in basic),
             "traffic station, announcement on, speech"),
            ("country", any(b[1] >> 11 == 2 and b[2] == 0xE1 for b in groups), "E1"),
            ("type name", named == {0: "NEW ", 1: "BASS"}, str(named)),
            ("other frequencies", others == {227, 109, 137, 204}, str(others)),
            ("programme type", all(b[1] >> 5 & 31 == 10 for b in groups), "10 in every group"),
            ("clock", good, "sent once, on the minute, UTC with a +1 h offset"),
            ("RadioText+", announced and tags == {1: "A Title", 4: "Some Artist"}, str(tags)),
            ("block errors", bad == 0, f"{bad} in {len(kinds)} groups")):
        ok &= passed
        print(f"{'ok  ' if passed else 'FAIL'} RDS {name}: {text}")
    return ok


def check_scroll():
    rate, text = 228000, "Hello from the Pi"
    wav = streamed_wav(np.zeros(48000 * 26), 48000)
    strip = "TESTFM   " + text + "  TESTFM  "
    want = {"words": [n.ljust(8) for n in ("TESTFM", "Hello", "from the", "Pi", "TESTFM")],
            "smooth": [strip[i:i + 8] for i in range(0, len(strip) - 7, 2)]}
    ok = True
    for mode, expected in want.items():
        words = c_words("-", 102.8, rate, 1, stdin=wav, extra=(
            "--stereo", "--ps", "TESTFM", "--rt", text, "--ps-scroll", mode)).astype(np.float64)
        names = []
        _, bad, _, _, rt = rds_decode(PLL * 65536.0 / words - 102.8e6, rate, names, repeats=3)
        passed = names[:len(expected)] == expected and bad == 0 and rt == text
        ok &= passed
        print(f"{'ok  ' if passed else 'FAIL'} RDS {mode} scrolling: {len(names)} name updates, "
              f"{bad} bad blocks{'' if passed else f', got {names}'}")
    return ok


def check_live():
    rate = 228000
    t = np.arange(48000 * 7) / 48000
    x = 0.3 * np.sin(2 * np.pi * 1000 * t)
    wav = streamed_wav(np.column_stack([x, x]).ravel(), 48000, channels=2)
    cut = len(wav) * 3 // 7 // 4 * 4
    with tempfile.TemporaryDirectory() as d:
        out, txt, control = (os.path.join(d, name) for name in ("words.bin", "rt.txt", "control"))
        with open(control, "w") as f:
            f.write("ps FIRST\npilot 8\n")
        with open(txt, "w") as f:
            f.write("A longer first song title\n")
        p = subprocess.Popen([BIN, "-", "--freq", "102.8", "--rate", str(rate), "--order", "1",
                              "--stereo", "--ps", "TESTFM", "--rt-file", txt, "--live",
                              "--control", control,
                              "--dump", out], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL)
        try:
            p.stdin.write(wav[:cut])
            p.stdin.flush()
            time.sleep(5)
            with open(txt, "w") as f:
                f.write("Second song\n")
            with open(control, "w") as f:
                f.write("ps SECOND\npilot 10\nmute 1\n")
            p.stdin.write(wav[cut:])
            p.stdin.close()
        except BrokenPipeError:
            pass
        if p.wait() != 0:
            print("FAIL live stream: rp1tx exited with an error")
            return False
        words = np.fromfile(out, dtype="<u4").astype(np.float64)
    hz = PLL * 65536.0 / words - 102.8e6
    secs = len(hz) / rate
    good, bad, _, _, _ = rds_decode(hz, rate)
    first = rds_decode(hz[:3 * rate], rate)[4]
    last = rds_decode(hz[-3 * rate:], rate)[4]
    names = [rds_decode(part, rate)[3].strip() for part in (hz[:3 * rate], hz[-3 * rate:])]

    def tone(part, freq):
        n = np.arange(rate)
        return 2 * abs(np.mean((part[:rate] - np.mean(part[:rate])) * np.exp(-2j * np.pi * freq * n / rate)))

    pilots = [round(tone(part, 19000) / 750, 1) for part in (hz[:rate], hz[-rate:])]
    sound = [round(tone(part, 1000)) for part in (hz[:rate], hz[-rate:])]
    ok = True
    for name, passed, text in (
            ("stall", secs > 8 and good > 300 and bad == 0,
             f"{secs:.1f} s sent from 7 s of audio, RDS blocks {good} good, {bad} bad"),
            ("name", names == ["FIRST", "SECOND"], str(names)),
            ("pilot", pilots == [8.0, 10.0], f"{pilots} percent"),
            ("mute", sound[0] > 10000 and sound[1] < 20, f"1 kHz tone {sound} Hz deviation"),
            ("text before", first == "A longer first song title", repr(first)),
            ("text after", last == "Second song", repr(last))):
        ok &= passed
        print(f"{'ok  ' if passed else 'FAIL'} live {name}: {text}")
    return ok


def check_exact():
    with tempfile.TemporaryDirectory() as tmp:
        return check_bit_exact(tmp)


def check_region():
    sys.path.insert(0, os.path.join(ROOT, "station"))
    from settings import programme_code
    wanted = {"KGTB": "21C7", "WKTI": "7106", "KZZZ": "54A7", "KAAB": "A101", "KAAA": "AFA1"}
    got = {call: programme_code("america", call) for call in wanted}
    ok = got == wanted
    print(f"{'ok  ' if ok else 'FAIL'} North American call signs: {got}")
    return ok


CHECKS = {"exact": check_exact, "preemph": check_preemphasis, "stereo": check_stereo,
          "rds": check_rds, "extras": check_extras, "scroll": check_scroll, "live": check_live,
          "region": check_region}


def main():
    if not os.access(BIN, os.X_OK):
        sys.exit(f"FAIL: {BIN} not built. Run `make` first.")
    names = sys.argv[1:] or list(CHECKS)
    if set(names) - set(CHECKS):
        sys.exit(f"usage: check_rp1tx.py [{' | '.join(CHECKS)}] ...")
    ok = all([CHECKS[name]() for name in names])
    print(f"{'ALL OK' if ok else 'FAILED'}: {' '.join(names)}")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
