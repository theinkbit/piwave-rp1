import hashlib, hmac, json, os, re, secrets

from nowplaying import MAX_CHARS, plain

DEFAULTS = {
    "on_air": False, "freq": 98.1, "stereo": True, "mute": False, "tone": "off",
    "stream": "", "backup": "", "nowplaying": "", "silence": 30,
    "volume": 0.0, "bass": 0.0, "treble": 0.0, "width": 100, "balance": 0,
    "compression": "medium", "limiter": True, "preemphasis": "auto",
    "deviation": 75, "pilot": 10, "rds_level": 3.0,
    "region": "world", "name": "PIWAVE", "scroll": "smooth", "pty": 10, "type_name": "", "clock": True,
    "code": "", "country": "", "frequencies": "",
    "speech": False, "traffic": False, "announcement": False,
    "show": "song", "text": "", "format": "", "artist": "", "title": "",
}
MOMENTARY = ("mute", "tone", "announcement")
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


def one_of(*options):
    def check(v):
        if v not in options:
            raise ValueError(f"must be one of {', '.join(map(str, options))}")
        return v
    return check


def address(v):
    v = v.strip() if isinstance(v, str) else None
    if v is None or len(v) > 500 or v and not re.fullmatch(r"https?://[^\s/]\S*", v):
        raise ValueError("must start with http:// or https://")
    return v


def country(v):
    v = text(2)(v).upper()
    if v and (v == "00" or not re.fullmatch("[0-9A-F]{2}", v)):
        raise ValueError("must be 2 characters from 0-9 and A-F, like E1")
    return v


def frequencies(v):
    parts = [p for p in re.split(r"[\s,]+", v if isinstance(v, str) else "?") if p]
    try:
        values = [round(float(p), 1) for p in parts]
    except ValueError:
        values = [0]
    if len(values) > 25 or any(not 87.6 <= f <= 107.9 for f in values):
        raise ValueError("must be up to 25 frequencies from 87.6 to 107.9, like 98.4, 101.2")
    return ", ".join(map(str, values))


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


CHECKS = {
    "on_air": flag, "freq": number(87.5, 108), "stereo": flag, "mute": flag,
    "tone": one_of("off", "both", "left", "right"),
    "stream": address, "backup": address, "nowplaying": address, "silence": one_of(0, 10, 30, 60, 120),
    "volume": number(-20, 0), "bass": number(-20, 6), "treble": number(-12, 6),
    "width": number(0, 200, 0), "balance": number(-100, 100, 0),
    "compression": one_of("off", "light", "medium", "strong"), "limiter": flag,
    "preemphasis": one_of("auto", "50", "75", "off"),
    "deviation": number(25, 75, 0), "pilot": number(8, 10), "rds_level": number(1, 7.5),
    "region": one_of("world", "america"), "name": text(8), "scroll": one_of("off", "words", "smooth"),
    "pty": number(0, 31, 0), "type_name": text(8), "clock": flag,
    "code": lambda v: text(4)(v).upper(), "country": country, "frequencies": frequencies,
    "speech": flag, "traffic": flag, "announcement": flag,
    "show": one_of("song", "message", "both"), "text": text(MAX_CHARS), "format": song_format,
    "artist": text(MAX_CHARS), "title": text(MAX_CHARS),
}


def fit_region(s):
    if s["region"] == "america":
        s["freq"] = round(min(107.9, max(87.9, 87.9 + 0.2 * round((s["freq"] - 87.9) / 0.2))), 1)


class Settings:
    def __init__(self, path):
        self.path = path
        self.values = dict(DEFAULTS)
        self.password = ""
        if os.path.exists(path):
            with open(path) as f:
                saved = json.load(f)
            self.password = saved.pop("password", "")
            if saved.get("text"):
                saved.setdefault("show", "message")
            if saved.pop("compressor", True) is False:
                saved.setdefault("compression", "off")
                saved.setdefault("limiter", False)
            self.values.update({k: v for k, v in saved.items() if k in DEFAULTS})
        for key in MOMENTARY:
            self.values[key] = DEFAULTS[key]
        fit_region(self.values)

    def save(self):
        with open(self.path + ".new", "w", opener=lambda p, flags: os.open(p, flags, 0o600)) as f:
            json.dump({**self.values, **({"password": self.password} if self.password else {})}, f, indent=2)
        os.replace(self.path + ".new", self.path)

    def update(self, changes):
        after = dict(self.values)
        for key, value in changes.items():
            if key not in CHECKS:
                raise ValueError(f"{key} is not a setting")
            try:
                after[key] = CHECKS[key](value)
            except ValueError as e:
                raise ValueError(f"{key.replace('_', ' ')} {e}") from None
        try:
            programme_code(after["region"], after["code"])
        except ValueError as e:
            raise ValueError(f"station code {e}") from None
        if after["on_air"] and not after["stream"] and after["tone"] == "off":
            raise ValueError("add a stream first, under Transmitter")
        fit_region(after)
        changed = {k for k in after if after[k] != self.values[k]}
        self.values = after
        if changed:
            self.save()
        return changed

    def set_password(self, password):
        if not isinstance(password, str) or password and not 8 <= len(password) <= 200:
            raise ValueError("the password must be at least 8 characters")
        salt = secrets.token_hex(16)
        self.password = f"{salt}:{self.digest(salt, password)}" if password else ""
        self.save()

    def password_matches(self, password):
        salt, _, wanted = self.password.partition(":")
        return hmac.compare_digest(self.digest(salt, password), wanted)

    @staticmethod
    def digest(salt, password):
        return hashlib.scrypt(password.encode(), salt=bytes.fromhex(salt), n=2 ** 14, r=8, p=1).hex()
