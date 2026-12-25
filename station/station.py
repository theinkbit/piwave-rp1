#!/usr/bin/env python3
import collections, ipaddress, json, os, re, shutil, signal, socket, subprocess, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
from nowplaying import MAX_CHARS, POLL_S, SONG_FORMAT, describe, load, plain, song_text, write_text

SETTINGS = os.path.join(HERE, "settings.json")
RT_FILE = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/tmp"), "piwave-rt.txt")
PORT = int(os.environ.get("PORT", "8080"))

DEFAULTS = {
    "stream": "http://localhost:7233/live.mp3", "nowplaying": "",
    "on_air": True, "freq": 102.8, "stereo": True,
    "bass": 0.0, "volume": 0.0, "compressor": True,
    "name": "PIWAVE", "text": "", "scroll": "smooth", "pty": 10, "clock": True,
    "region": "world", "code": "",
    "show": "song", "format": "", "artist": "", "title": "",
}
TEXT_SETTINGS = {"show", "text", "format", "artist", "title"}
PREEMPHASIS_US = {"world": 50, "america": 75}
DEFAULT_CODE = "1234"


def number(low, high, digits=1):
    def check(v):
        if isinstance(v, bool) or not isinstance(v, (int, float)) or not low <= v <= high:
            raise ValueError(f"must be between {low} and {high}")
        return round(v, digits) if digits else int(v)
    return check


def flag(v):
    if not isinstance(v, bool):
        raise ValueError("must be on or off")
    return v


def text(limit):
    def check(v):
        if not isinstance(v, str):
            raise ValueError("must be text")
        return plain(v)[:limit].strip()
    return check


def song_format(v):
    v = text(MAX_CHARS)(v)
    if v and "{artist}" not in v and "{title}" not in v:
        raise ValueError("must include {artist} or {title}")
    return v


def programme_code(region, code):
    code = code or DEFAULT_CODE
    if region == "america" and re.fullmatch("[KW][A-Z]{3}", code):
        a, b, c = (ord(letter) - ord("A") for letter in code[1:])
        code = f"{(4096 if code[0] == 'K' else 21672) + a * 676 + b * 26 + c:04X}"
        if code[1] == "0":
            code = f"A{code[0]}{code[2:]}"
        if code[2:] == "00":
            code = f"AF{code[:2]}"
    if not re.fullmatch("[1-9A-F][0-9A-F]{3}", code):
        raise ValueError("must be a call sign like KABC, or 4 characters from 0-9 and A-F" if region == "america"
                         else "must be 4 characters from 0-9 and A-F, not starting with 0")
    return code


def fit_region(s):
    if s["region"] == "america":
        s["freq"] = round(min(107.9, max(87.9, 87.9 + 0.2 * round((s["freq"] - 87.9) / 0.2))), 1)


def one_of(*options):
    def check(v):
        if v not in options:
            raise ValueError(f"must be one of {', '.join(options)}")
        return v
    return check


EDITABLE = {
    "on_air": flag, "freq": number(87.5, 108), "stereo": flag,
    "bass": number(-20, 6), "volume": number(-20, 0), "compressor": flag,
    "name": text(8), "text": text(MAX_CHARS), "scroll": one_of("off", "words", "smooth"),
    "pty": number(0, 31, 0), "clock": flag,
    "region": one_of(*PREEMPHASIS_US), "code": lambda v: text(4)(v).upper(),
    "show": one_of("song", "message", "both"), "format": song_format,
    "artist": text(MAX_CHARS), "title": text(MAX_CHARS),
}


def log(msg):
    print(msg, flush=True)


def run(*cmd):
    return subprocess.run(cmd, capture_output=True, text=True, stdin=subprocess.DEVNULL)


class Monitor:
    INTERVAL = 2

    def __init__(self):
        self.cores = []
        self.cpu = collections.deque(maxlen=60)
        self.temp = collections.deque(maxlen=60)
        self.slowed = False

    @staticmethod
    def read_cpu():
        times = []
        with open("/proc/stat") as f:
            for line in f:
                if line.startswith("cpu"):
                    t = [int(n) for n in line.split()[1:9]]
                    times.append((sum(t), t[3] + t[4]))
        return times

    @staticmethod
    def read_temp():
        try:
            with open("/sys/class/thermal/thermal_zone0/temp") as f:
                return round(int(f.read()) / 1000, 1)
        except OSError:
            return None

    @staticmethod
    def read_slowed():
        try:
            out = run("vcgencmd", "get_throttled").stdout
            return bool(int(out.split("=")[1], 16) & 0xF)
        except (OSError, IndexError, ValueError):
            return False

    def loop(self):
        before, count = self.read_cpu(), 0
        while True:
            time.sleep(self.INTERVAL)
            now = self.read_cpu()
            busy = [round(100 * (1 - (n[1] - b[1]) / max(1, n[0] - b[0]))) for b, n in zip(before, now)]
            before = now
            self.cores = [min(100, max(0, b)) for b in busy[1:]]
            self.cpu.append(min(100, max(0, busy[0])))
            self.temp.append(self.read_temp())
            if count % 5 == 0:
                self.slowed = self.read_slowed()
            count += 1

    def status(self):
        with open("/proc/meminfo") as f:
            mem = {k: int(v.split()[0]) * 1024 for k, v in (line.split(":") for line in f)}
        with open("/proc/uptime") as f:
            uptime = int(float(f.read().split()[0]))
        disk = shutil.disk_usage("/")
        return {"cores": self.cores, "cpu": list(self.cpu), "temp": list(self.temp), "slowed": self.slowed,
                "memory": [mem["MemTotal"] - mem["MemAvailable"], mem["MemTotal"]],
                "disk": [disk.used, disk.total], "uptime": uptime, "host": socket.gethostname()}


class Station:
    def __init__(self):
        self.settings = dict(DEFAULTS)
        if os.path.exists(SETTINGS):
            with open(SETTINGS) as f:
                loaded = json.load(f)
            if loaded.get("text"):
                loaded.setdefault("show", "message")
            self.settings.update(loaded)
        fit_region(self.settings)
        self.lock = threading.Lock()
        self.changed = threading.Event()
        self.text_changed = threading.Event()
        self.quit = threading.Event()
        self.state, self.since, self.problem, self.showing = "starting", time.time(), "", ""
        self.song = None
        self.monitor = Monitor()

    def set_state(self, state, problem=""):
        if (state, problem) != (self.state, self.problem):
            log(f"{state}{': ' + problem if problem else ''}")
            self.since = time.time()
        self.state, self.problem = state, problem

    def update(self, changes):
        clean = {}
        for key, value in changes.items():
            if key not in EDITABLE:
                raise ValueError(f"{key} can't be changed here")
            try:
                clean[key] = EDITABLE[key](value)
            except ValueError as e:
                raise ValueError(f"{key} {e}") from None
        with self.lock:
            before = dict(self.settings)
            after = {**before, **clean}
            try:
                programme_code(after["region"], after["code"])
            except ValueError as e:
                raise ValueError(f"station code {e}") from None
            fit_region(after)
            self.settings.update(after)
            with open(SETTINGS + ".new", "w") as f:
                json.dump(self.settings, f, indent=2)
            os.replace(SETTINGS + ".new", SETTINGS)
            differs = {k for k in after if before.get(k) != after[k]}
        if differs & (TEXT_SETTINGS | {"name", "scroll"}):
            self.text_changed.set()
        if differs - TEXT_SETTINGS:
            self.changed.set()


    def commands(self, s):
        preemphasis = PREEMPHASIS_US[s["region"]]
        chain = ["highpass=f=30", f"lowshelf=g={s['bass']}:f=200"]
        tx = ["sudo", "-n", os.path.join(ROOT, "tx", "rp1tx"), "-", "--freq", str(s["freq"]),
              "--ps", s["name"] or "PIWAVE", "--rt-file", RT_FILE, "--pty", str(s["pty"]),
              "--pi", programme_code(s["region"], s["code"])]
        if s["compressor"]:
            chain += ["acompressor=threshold=-22dB:ratio=3:attack=15:release=250:knee=6:makeup=7dB",
                      f"aemphasis=mode=production:type={preemphasis}kf",
                      "alimiter=limit=0.95:attack=4:release=60:level=0"]
            tx += ["--preemph", "0", "--gain", str(s["volume"])]
        else:
            tx += ["--preemph", str(preemphasis), "--gain", str(s["volume"] - 6)]
        if s["stereo"]:
            tx.append("--stereo")
        if self.uses_dma(s):
            tx.append("--dma")
        if s["scroll"] != "off":
            tx += ["--ps-scroll", s["scroll"]]
        if s["clock"] and self.clock_is_set():
            tx.append("--ct")
        ffmpeg = ["ffmpeg", "-v", "error", "-nostdin", "-rw_timeout", "15000000", "-i", s["stream"],
                  "-vn", "-af", ",".join(chain), "-ac", "2", "-f", "wav", "-"]
        return ffmpeg, tx

    @staticmethod
    def uses_dma(s):
        return os.path.exists("/dev/rp1fm") and abs(s["freq"] - 100) > 0.09

    def clock_is_set(self):
        for _ in range(10):
            if run("timedatectl", "show", "-p", "NTPSynchronized", "--value").stdout.strip() == "yes":
                return True
            if self.quit.wait(1):
                break
        log("the Pi's clock isn't synchronised yet, so RDS clock is off this time")
        return False

    def carrier_off(self):
        run("sudo", "-n", "python3", os.path.join(ROOT, "tools", "txstop.py"))
        run("sudo", "-n", "pinctrl", "set", "4", "no")

    def play(self, s):
        if run("pgrep", "-u", "root", "-x", "rp1tx").stdout:
            return "another rp1tx is already transmitting"
        ffmpeg_cmd, tx_cmd = self.commands(s)
        r = run("sudo", "-n", "pinctrl", "set", "4", "a0")
        if r.returncode:
            return f"can't set up GPIO 4: {r.stderr.strip()}"
        source = subprocess.Popen(ffmpeg_cmd, stdout=subprocess.PIPE, stdin=subprocess.DEVNULL)
        tx = subprocess.Popen(tx_cmd, stdin=source.stdout)
        source.stdout.close()
        started = time.time()
        problem = ""
        try:
            while not (self.changed.is_set() or self.quit.is_set()):
                if tx.poll() is not None:
                    problem = "the stream ended" if tx.returncode == 0 else "the transmitter stopped"
                    break
                if time.time() - started > 4:
                    self.set_state("on air")
                self.changed.wait(0.5)
        finally:
            if tx.poll() is None:
                run("sudo", "-n", "pkill", "-TERM", "-u", "root", "-x", "rp1tx")
            try:
                tx.wait(5)
            except subprocess.TimeoutExpired:
                run("sudo", "-n", "pkill", "-KILL", "-u", "root", "-x", "rp1tx")
            source.kill()
            source.wait()
            self.carrier_off()
        return problem

    def transmit_loop(self):
        delay = 2
        while not self.quit.is_set():
            self.changed.clear()
            with self.lock:
                s = dict(self.settings)
            if not s["on_air"]:
                self.set_state("off")
                self.changed.wait()
                continue
            if self.state != "retrying":
                self.set_state("starting")
            began = time.time()
            try:
                problem = self.play(s)
            except Exception as e:
                problem = str(e)
            if problem:
                delay = 2 if time.time() - began > 60 else min(delay * 2, 30)
                self.set_state("retrying", problem)
                self.changed.wait(delay)

    def find_song(self, s):
        if s["artist"] or s["title"]:
            self.song = {"artist": s["artist"], "title": s["title"], "art": ""}
            return s["artist"], s["title"], ""
        if not s["nowplaying"]:
            self.song = None
            return None
        data = load(s["nowplaying"])
        self.song = self.describe_song(data)
        return describe(data)

    def radio_text(self, s, song):
        turn = 20 if s["scroll"] == "off" else 60
        message = s["show"] == "message" or s["show"] == "both" and s["text"] and time.time() // turn % 2
        if message or not song:
            return s["text"] or s["name"], "", ""
        artist, title, dj = song
        template = s["format"] or (f"{dj} live: {{artist}} - {{title}}" if dj else SONG_FORMAT)
        return song_text(template, artist, title), artist, title

    def text_loop(self):
        last = None
        while not self.quit.is_set():
            self.text_changed.clear()
            with self.lock:
                s = dict(self.settings)
            try:
                song = self.find_song(s)
            except Exception as e:
                log(f"now playing: {e}")
                song = None
            if song or s["show"] == "message" or not s["nowplaying"] or last is None:
                lines = self.radio_text(s, song)
                if lines != last:
                    write_text(RT_FILE, lines)
                    log(f"text: {lines[0]}")
                    last, self.showing = lines, lines[0]
            self.text_changed.wait(POLL_S)

    @staticmethod
    def describe_song(data):
        song = data["now_playing"]["song"]
        art = song.get("art") or ""
        return {"title": song.get("title") or song.get("text") or "", "artist": song.get("artist") or "",
                "art": art if art.startswith("https://") else ""}

    def status(self):
        return {"state": self.state, "problem": self.problem, "seconds": int(time.time() - self.since),
                "showing": self.showing, "song": self.song, "system": self.monitor.status(), "dma": self.uses_dma(self.settings),
                "settings": {k: self.settings[k] for k in EDITABLE}}


class Page(BaseHTTPRequestHandler):
    station = None

    def allowed_host(self):
        host = re.sub(r":\d+$", "", self.headers.get("Host", "")).strip("[]").lower()
        name = socket.gethostname().lower()
        if host in ("localhost", name, name + ".local"):
            return True
        try:
            ipaddress.ip_address(host)
            return True
        except ValueError:
            return False

    def answer(self, code, body, kind="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Frame-Options", "DENY")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if not self.allowed_host():
            self.answer(403, {"error": "unknown host name"})
        elif self.path == "/":
            with open(os.path.join(HERE, "page.html"), "rb") as f:
                self.answer(200, f.read(), "text/html; charset=utf-8")
        elif self.path == "/hanken-grotesk.woff2":
            with open(os.path.join(HERE, "hanken-grotesk.woff2"), "rb") as f:
                self.answer(200, f.read(), "font/woff2")
        elif self.path == "/status":
            self.answer(200, self.station.status())
        else:
            self.answer(404, {"error": "not found"})

    def do_POST(self):
        size = int(self.headers.get("Content-Length") or 0)
        if not self.allowed_host() or self.headers.get("Content-Type") != "application/json":
            self.answer(403, {"error": "not allowed"})
        elif self.path != "/settings" or not 0 < size <= 4096:
            self.answer(400, {"error": "bad request"})
        else:
            try:
                changes = json.loads(self.rfile.read(size))
                if not isinstance(changes, dict):
                    raise ValueError("expected settings")
                self.station.update(changes)
                self.answer(200, self.station.status())
            except ValueError as e:
                self.answer(400, {"error": str(e)})

    def log_message(self, *args):
        pass


def main():
    station = Station()
    Page.station = station
    server = ThreadingHTTPServer(("0.0.0.0", PORT), Page)
    server.daemon_threads = True

    def stop(*_):
        station.quit.set()
        station.changed.set()
        station.text_changed.set()

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    threading.Thread(target=station.text_loop, daemon=True).start()
    threading.Thread(target=station.monitor.loop, daemon=True).start()
    log(f"control page on port {PORT}")
    for _ in range(20):
        if station.showing or station.quit.wait(0.25):
            break
    station.transmit_loop()
    station.set_state("off")


if __name__ == "__main__":
    main()
