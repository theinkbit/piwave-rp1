import collections, shutil, socket, subprocess, time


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
            out = subprocess.run(["vcgencmd", "get_throttled"], capture_output=True, text=True).stdout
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
