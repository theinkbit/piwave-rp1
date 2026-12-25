import re, subprocess

RATE = 48000
FRAME = 4
WAV_HEADER = (b"RIFF\xff\xff\xff\xffWAVEfmt \x10\0\0\0\x01\0\x02\0" + RATE.to_bytes(4, "little")
              + (RATE * FRAME).to_bytes(4, "little") + b"\x04\0\x10\0data\xff\xff\xff\xff")
COMPRESSION = {
    "light": "threshold=-18dB:ratio=2:attack=20:release=300:knee=6:makeup=3dB",
    "medium": "threshold=-22dB:ratio=3:attack=15:release=250:knee=6:makeup=7dB",
    "strong": "threshold=-26dB:ratio=5:attack=8:release=150:knee=6:makeup=11dB",
}
PREEMPHASIS = {"world": "50", "america": "75"}


def mix(width, balance):
    same, other = (1 + width / 100) / 2, (1 - width / 100) / 2
    left, right = min(1, 1 - balance / 100), min(1, 1 + balance / 100)
    return (f"pan=stereo|c0={left * same:.4f}*c0+{left * other:.4f}*c1"
            f"|c1={right * other:.4f}*c0+{right * same:.4f}*c1").replace("+-", "-")


def filters(s):
    chain = [f"aresample={RATE}", "aformat=channel_layouts=stereo", "highpass=f=30"]
    if s["bass"]:
        chain.append(f"lowshelf=g={s['bass']}:f=200")
    if s["treble"]:
        chain.append(f"highshelf=g={s['treble']}:f=5000")
    if s["width"] != 100 or s["balance"]:
        chain.append(mix(s["width"], s["balance"]))
    if s["compression"] != "off":
        chain.append("acompressor=" + COMPRESSION[s["compression"]])
    if not s["limiter"]:
        chain.append("volume=-6dB")
    time_constant = PREEMPHASIS[s["region"]] if s["preemphasis"] == "auto" else s["preemphasis"]
    if time_constant != "off":
        chain.append(f"aemphasis=mode=production:type={time_constant}kf")
    if s["limiter"]:
        chain.append("alimiter=limit=0.95:attack=4:release=60:level=0")
    return ",".join(chain)


def reader(url):
    if not re.match("https?://", url):
        return ["-i", url]
    return ["-rw_timeout", "10000000", "-protocol_whitelist", "http,https,tcp,tls,crypto", "-i", url]


def command(s, url):
    if s["tone"] != "off":
        left, right = s["tone"] != "right", s["tone"] != "left"
        wave = "0.5*sin(2*PI*1000*t)"
        source = ["-re", "-f", "lavfi", "-i", f"aevalsrc={wave if left else 0}|{wave if right else 0}:s={RATE}"]
    else:
        source = [*reader(url), "-vn", "-af", filters(s)]
    return ["ffmpeg", "-v", "error", "-nostdin", *source, "-ar", str(RATE), "-ac", "2", "-f", "s16le", "-"]


def is_playing(url):
    try:
        out = subprocess.run(["ffmpeg", "-v", "info", "-nostdin", *reader(url), "-t", "5", "-vn",
                              "-af", "volumedetect", "-f", "null", "-"],
                             capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=20).stderr
    except subprocess.TimeoutExpired:
        return False
    peak = re.search(r"max_volume: (-?[\d.]+) dB", out)
    return bool(peak) and float(peak[1]) > -50
