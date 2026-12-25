#!/usr/bin/env python3
import collections, json, os, select, signal, subprocess, threading, time

import audio
from monitor import Monitor
from nowplaying import POLL_S, SONG_FORMAT, describe, load, song_text, write_text
from settings import MOMENTARY, Settings, programme_code
from web import serve

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SETTINGS = os.path.join(HERE, "settings.json")
RUNTIME = os.environ.get("XDG_RUNTIME_DIR", "/tmp")
RT_FILE = os.path.join(RUNTIME, "piwave-rt.txt")
CONTROL_FILE = os.path.join(RUNTIME, "piwave-control.txt")
METERS_FILE = os.path.join(RUNTIME, "piwave-meters.json")
PORT = int(os.environ.get("PORT", "8080"))

STALL_S = 8
CHECK_MAIN_S = 30
QUIET_DB = -50


def run(*cmd):
    return subprocess.run(cmd, capture_output=True, text=True, stdin=subprocess.DEVNULL)


class Station:
    def __init__(self):
        self.settings = Settings(SETTINGS)
        self.lock = threading.Lock()
        self.changed = threading.Event()
        self.text_changed = threading.Event()
        self.quit = threading.Event()
        self.state, self.since, self.problem = "off", time.time(), ""
        self.events = collections.deque(maxlen=100)
        self.tx = None
        self.source, self.source_problem, self.quiet = "main", "", False
        self.main_failed_at = 0
        self.clock_ok = False
        self.song, self.showing = None, ""
        self.monitor = Monitor()

    def note(self, text):
        print(text, flush=True)
        self.events.appendleft({"time": time.time(), "text": text})

    def set_state(self, state, problem=""):
        if (state, problem) != (self.state, self.problem):
            self.note({"off": "Went off air", "starting": "Going on air", "on air": "On air",
                       "retrying": f"Off air: {problem}"}[state])
            self.since = time.time()
        self.state, self.problem = state, problem

    def now(self):
        with self.lock:
            return dict(self.settings.values)

    def update(self, changes):
        with self.lock:
            changed = self.settings.update(changes)
        if "stream" in changed:
            self.source, self.main_failed_at = "main", 0
        for key in MOMENTARY:
            if key in changed:
                value = self.settings.values[key]
                label = {"mute": "Mute", "tone": "Test tone", "announcement": "Traffic announcement"}[key]
                self.note(f"{label} {'off' if value in (False, 'off') else 'on'}")
        self.changed.set()
        self.text_changed.set()

    @staticmethod
    def uses_dma(s):
        return os.path.exists("/dev/rp1fm") and abs(s["freq"] - 100) > 0.09

    def control(self, s):
        level = min(s["rds_level"], s["deviation"] / 10)
        lines = {
            "dev": s["deviation"], "pilot": s["pilot"], "rds-dev": level,
            "live-gain": s["volume"], "mute": int(s["mute"]),
            "ps": s["name"] or "PIWAVE", "ps-scroll": s["scroll"], "pty": s["pty"], "ptyn": s["type_name"],
            "pi": programme_code(s["region"], s["code"]), "ecc": s["country"] or "0",
            "af": s["frequencies"].replace(" ", ""), "tp": int(s["traffic"] or s["announcement"]),
            "ta": int(s["announcement"]), "speech": int(s["speech"]), "ct": int(s["clock"] and self.clock_ok),
        }
        return [f"{name} {value}" for name, value in lines.items()]

    def start(self, s):
        if run("pgrep", "-u", "root", "-x", "rp1tx").stdout:
            raise RuntimeError("another rp1tx is already transmitting")
        r = run("sudo", "-n", "pinctrl", "set", "4", "a0")
        if r.returncode:
            raise RuntimeError(f"can't set up GPIO 4: {r.stderr.strip()}")
        cmd = ["sudo", "-n", os.path.join(ROOT, "tx", "rp1tx"), "-", "--freq", str(s["freq"]), "--preemph", "0",
               "--rt-file", RT_FILE, "--control", CONTROL_FILE, "--meters", METERS_FILE]
        if s["stereo"]:
            cmd.append("--stereo")
        if self.uses_dma(s):
            cmd.append("--dma")
        tx = subprocess.Popen(cmd, stdin=subprocess.PIPE, bufsize=0)
        tx.stdin.write(audio.WAV_HEADER)
        self.source, self.source_problem = "main", ""
        self.tx = tx

    def stop(self):
        tx, self.tx = self.tx, None
        if tx:
            if tx.poll() is None:
                run("sudo", "-n", "pkill", "-TERM", "-u", "root", "-x", "rp1tx")
            try:
                tx.wait(5)
            except subprocess.TimeoutExpired:
                run("sudo", "-n", "pkill", "-KILL", "-u", "root", "-x", "rp1tx")
            run("sudo", "-n", "python3", os.path.join(ROOT, "tools", "txstop.py"))
            run("sudo", "-n", "pinctrl", "set", "4", "no")

    def transmit_loop(self):
        key, sent, delay, started = None, None, 2, 0
        while not self.quit.is_set():
            self.changed.clear()
            s = self.now()
            wanted = (s["freq"], s["stereo"], self.uses_dma(s)) if s["on_air"] else None
            died = self.tx and self.tx.poll() is not None
            if self.tx and (died or wanted != key):
                self.stop()
            if not wanted:
                self.set_state("off")
                self.changed.wait()
                continue
            lines = self.control(s)
            if lines != sent:
                write_text(CONTROL_FILE, lines)
                sent = lines
            if died:
                delay = 2 if time.time() - started > 60 else min(delay * 2, 30)
                self.set_state("retrying", "the transmitter stopped")
                self.changed.wait(delay)
                continue
            if not self.tx:
                if self.state != "retrying":
                    self.set_state("starting")
                try:
                    self.start(s)
                    key, started = wanted, time.time()
                except (OSError, RuntimeError) as e:
                    self.set_state("retrying", str(e))
                    self.changed.wait(5)
                    continue
            elif self.state != "on air" and self.meters():
                self.set_state("on air")
            self.changed.wait(0.5)
        self.stop()

    def source_lost(self, s, reason):
        if self.source == "main":
            self.main_failed_at = time.time()
            if s["backup"]:
                self.note(f"Main stream: {reason}. Switched to the backup")
                self.source = "backup"
                return
        elif s["backup"]:
            self.note(f"Backup stream: {reason}. Trying the main stream")
            self.source = "main"
        if not self.source_problem:
            self.note(f"No sound: {reason}")
        self.source_problem = reason

    def feed_loop(self):
        source, key, heard, fed, delay, rest = None, None, 0, None, 1, b""

        def close():
            if source:
                source.kill()
                source.wait()

        while not self.quit.is_set():
            tx, s = self.tx, self.now()
            if not tx or tx.poll() is not None:
                close()
                source = key = None
                self.quit.wait(0.1)
                continue
            if tx is not fed:
                fed, begun, primed = tx, time.time(), False
            if self.source == "backup" and not s["backup"]:
                self.source = "main"
            wanted = audio.command(s, s["backup"] if self.source == "backup" else s["stream"])
            if wanted != key:
                close()
                source = subprocess.Popen(wanted, stdout=subprocess.PIPE, stdin=subprocess.DEVNULL, bufsize=0)
                key, heard, rest = wanted, time.time(), b""
            ready = select.select([source.stdout], [], [], 0.25)[0]
            data = source.stdout.read(19200) if ready else None
            if data:
                heard, delay = time.time(), 1
                if self.source_problem:
                    self.source_problem = ""
                    self.note("Sound is back")
                data = rest + data
                whole = len(data) // audio.FRAME * audio.FRAME
                rest = data[whole:]
                primed = True
            elif not primed and time.time() - begun > 4:
                data, whole, primed = bytes(audio.RATE * audio.FRAME * 9 // 4), None, True
            elif data == b"" or time.time() - heard > STALL_S:
                self.source_lost(s, "the stream ended or couldn't be opened" if data == b"" else "nothing is arriving")
                close()
                source = key = None
                self.quit.wait(delay)
                delay = min(delay * 2, 15)
                continue
            if data:
                view = memoryview(data)[:whole]
                try:
                    while view and self.tx is tx:
                        view = view[tx.stdin.write(view):]
                except (BrokenPipeError, ValueError):
                    pass
        close()

    def watch_loop(self):
        quiet_since = checked = None
        while not self.quit.wait(1):
            s, meters = self.now(), self.meters()
            if checked is None or time.time() - checked > 30:
                checked = time.time()
                self.clock_ok = run("timedatectl", "show", "-p", "NTPSynchronized", "--value").stdout.strip() == "yes"
            listening = meters and s["silence"] and s["tone"] == "off" and not self.source_problem
            if not listening or max(meters["left"], meters["right"]) > QUIET_DB:
                quiet_since = None
                if self.quiet:
                    self.quiet = False
                    self.note("Silence ended")
            else:
                quiet_since = quiet_since or time.time()
                if time.time() - quiet_since > s["silence"]:
                    if self.source == "main" and s["backup"]:
                        self.main_failed_at, quiet_since = time.time(), None
                        self.source = "backup"
                        self.note(f"Main stream silent for {s['silence']} seconds. Switched to the backup")
                    elif not self.quiet:
                        self.quiet = True
                        self.note(f"Silent for {s['silence']} seconds")
            if self.source == "backup" and self.tx and time.time() - self.main_failed_at > CHECK_MAIN_S:
                self.main_failed_at = time.time()
                if s["stream"] and audio.is_playing(s["stream"]) and self.source == "backup":
                    self.source = "main"
                    self.note("Main stream is back")

    def meters(self):
        try:
            if not self.tx or time.time() - os.stat(METERS_FILE).st_mtime > 1:
                return None
            with open(METERS_FILE) as f:
                return json.load(f)
        except (OSError, ValueError):
            return None

    def find_song(self, s):
        if s["artist"] or s["title"]:
            self.song = {"artist": s["artist"], "title": s["title"], "art": ""}
            return s["artist"], s["title"], ""
        if not s["nowplaying"]:
            self.song = None
            return None
        data = load(s["nowplaying"])
        song = data["now_playing"]["song"]
        art = song.get("art") or ""
        self.song = {"title": song.get("title") or song.get("text") or "", "artist": song.get("artist") or "",
                     "art": art if art.startswith("https://") else ""}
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
        last, failed = None, False
        while not self.quit.is_set():
            self.text_changed.clear()
            s = self.now()
            try:
                song, failed = self.find_song(s), False
            except Exception as e:
                if not failed:
                    self.note(f"Can't get the song info: {e}")
                song, failed = None, True
            if song or s["show"] == "message" or not s["nowplaying"] or last is None:
                lines = self.radio_text(s, song)
                if lines != last:
                    write_text(RT_FILE, lines)
                    last, self.showing = lines, lines[0]
            self.text_changed.wait(POLL_S)

    def alarms(self, s):
        found = []
        if self.state == "retrying":
            found.append(f"Off air: {self.problem}. Trying again.")
        if self.tx:
            if self.source_problem:
                found.append(f"No sound: {self.source_problem}. Trying again.")
            elif self.source == "backup":
                found.append("The main stream has a problem, so the backup is playing.")
            if self.quiet:
                found.append("The stream is silent.")
            if s["mute"]:
                found.append("The sound is muted.")
            if s["tone"] != "off":
                found.append("The test tone is playing.")
            if s["announcement"]:
                found.append("A traffic announcement is flagged, so car radios may switch to this station.")
        if self.monitor.slowed:
            found.append("The Pi is slowing itself down. Check its cooling and power supply.")
        return found

    def status(self):
        s = self.now()
        return {"state": self.state, "seconds": int(time.time() - self.since), "alarms": self.alarms(s),
                "source": self.source, "showing": self.showing, "song": self.song, "dma": self.uses_dma(s),
                "system": self.monitor.status(), "password": bool(self.settings.password), "settings": s}


def main():
    station = Station()
    stop = threading.Event()
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    signal.signal(signal.SIGINT, lambda *_: stop.set())
    for loop in (station.text_loop, station.watch_loop, station.monitor.loop):
        threading.Thread(target=loop, daemon=True).start()
    serve(station, PORT)
    print(f"control page on port {PORT}", flush=True)
    for _ in range(20):
        if station.showing or stop.wait(0.25):
            break
    workers = [threading.Thread(target=loop) for loop in (station.transmit_loop, station.feed_loop)]
    for w in workers:
        w.start()
    stop.wait()
    station.quit.set()
    station.changed.set()
    for w in workers:
        w.join()


if __name__ == "__main__":
    main()
