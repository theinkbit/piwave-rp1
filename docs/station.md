# Running a station

`station/station.py` keeps a stream on air. It restarts the stream if it drops,
and serves a control page on port 8080.

![Control page](control-page.png)

## Set it up

The service expects the project in `~/piwave-rp1` and passwordless sudo.

Create `station/settings.json`:

```json
{
  "stream": "https://HOST/live.mp3",
  "nowplaying": "https://HOST/api/nowplaying/STATION",
  "freq": 102.2,
  "name": "MYRADIO"
}
```

- `stream` is anything ffmpeg can open.
- `nowplaying` is optional. It reads the AzuraCast API and puts the current song
  on the radio's display.

Then install and start it:

```
mkdir -p ~/.config/systemd/user
cp station/piwave-station.service ~/.config/systemd/user/
systemctl --user enable --now piwave-station
loginctl enable-linger
```

The last line starts the station at boot without logging in. It goes on air by
itself, so have the cable connected before you power up. To stop using it, run
`systemctl --user disable --now piwave-station`.

## The control page

Open `http://<your Pi's address>:8080`. You can change the frequency, sound and
radio display, or go off air. The sidebar shows how the Pi is doing.

There is no password, so anyone on your network can use it. Don't expose it to
the internet. The stream and now playing addresses can only be changed in
`settings.json`.

## Radio text

These change on air without interrupting the sound:

- **Show**: the current song, your own message, or both in turn. They swap every
  60 seconds, or every 20 with scrolling off.
- **Song format**: how the song line is worded. Use `{artist}` and `{title}`, for
  example `{title} by {artist}`. If it comes to more than 64 characters, only
  the artist and title are sent.
- **Artist** and **Title**: fill these in to replace what the stream says. They
  stay until you clear them.

Radios with RadioText+ get the artist and title as separate tags, so they can
show them in their own places.

## Region

RDS and FM sound are not the same everywhere. **Region** on the control page sets
these together:

| | Most countries | North America |
|---|---|---|
| Standard | RDS | RBDS |
| Programme types | European list | North American list |
| Pre-emphasis | 50 microseconds | 75 microseconds |
| Frequencies | 87.5 to 108, every 0.1 MHz | 87.9 to 107.9, every 0.2 MHz |
| Station code | 4 characters, such as `C201` | Call sign, such as `KABC`, or 4 characters |

South Korea is the main exception: it uses 75 microseconds, so high notes will
sound slightly dull there.

The station code (PI) is how radios tell stations apart, so pick one that no
station near you uses. In most countries the first character stands for the
country. In North America it is worked out from the call sign, using the method
in the NRSC-4-B standard.

## Sound

The audio goes through ffmpeg before the transmitter: a bass control, then a
compressor, pre-emphasis and a limiter. Turning off "Even out loudness" skips
the compressor and limiter.

## If you don't use the DMA module

The transmitter spins on CPU core 3, and other programs can interrupt it. Adding
`isolcpus=3` to the end of the line in `/boot/firmware/cmdline.txt` keeps them
off that core. In our tests it cut the worst stalls from 50 ms to about 0.1 ms.
