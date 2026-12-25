import json, os, unicodedata, urllib.request

POLL_S = 10
MAX_CHARS = 64
PUNCTUATION = str.maketrans({"\u2018": "'", "\u2019": "'", "\u201c": '"', "\u201d": '"',
                             "\u2013": "-", "\u2014": "-", "\u2026": "...", "\u00d8": "O",
                             "\u00f8": "o", "\u00df": "ss", "\u0141": "L", "\u0142": "l"})


def plain(text):
    text = unicodedata.normalize("NFKD", (text or "").translate(PUNCTUATION))
    return " ".join(text.encode("ascii", "ignore").decode().split())


def describe(data):
    song = data["now_playing"]["song"]
    artist, title = plain(song.get("artist")), plain(song.get("title"))
    text = " - ".join(filter(None, (artist, title)))
    text = text or plain(song.get("text")) or plain(data["station"]["name"])
    live = data.get("live") or {}
    prefix = "Now playing: "
    if live.get("is_live") and plain(live.get("streamer_name")):
        prefix = f"{plain(live['streamer_name'])} live: "
    text = (prefix + text if len(prefix + text) <= MAX_CHARS else text)[:MAX_CHARS]
    return text, artist, title


def load(url):
    with urllib.request.urlopen(url, timeout=10) as r:
        return json.load(r)


def write_text(path, lines):
    with open(path + ".new", "w") as f:
        f.write("\n".join(lines) + "\n")
    os.replace(path + ".new", path)
