import json, os, re, unicodedata, urllib.request

POLL_S = 10
MAX_CHARS = 64
SONG_FORMAT = "Now playing: {artist} - {title}"
PUNCTUATION = str.maketrans({"\u2018": "'", "\u2019": "'", "\u201c": '"', "\u201d": '"',
                             "\u2013": "-", "\u2014": "-", "\u2026": "...", "\u00d8": "O",
                             "\u00f8": "o", "\u00df": "ss", "\u0141": "L", "\u0142": "l"})


def plain(text):
    text = unicodedata.normalize("NFKD", (text or "").translate(PUNCTUATION))
    return " ".join(text.encode("ascii", "ignore").decode().split())


def song_text(template, artist, title):
    if artist and title:
        text = re.sub(r"\{(artist|title)\}", lambda m: artist if m[1] == "artist" else title, template)
    else:
        known = artist or title
        text = re.sub(r"\{(?:artist|title)\}(?:.*\{(?:artist|title)\})?", lambda m: known, template)
    text = plain(text)
    if len(text) > MAX_CHARS:
        text = " - ".join(filter(None, (artist, title)))
    return text[:MAX_CHARS].strip()


def describe(data):
    song, live = data["now_playing"]["song"], data.get("live") or {}
    artist, title = plain(song.get("artist")), plain(song.get("title"))
    if not artist and not title:
        title = plain(song.get("text")) or plain(data["station"]["name"])
    return artist, title, plain(live.get("streamer_name")) if live.get("is_live") else ""


def load(url):
    with urllib.request.urlopen(url, timeout=10) as r:
        return json.load(r)


def write_text(path, lines):
    with open(path + ".new", "w") as f:
        f.write("\n".join(lines) + "\n")
    os.replace(path + ".new", path)
