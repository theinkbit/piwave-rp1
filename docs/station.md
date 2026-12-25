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

## Sound

The audio goes through ffmpeg before the transmitter: a bass control, then a
compressor, pre-emphasis and a limiter. Turning off "Even out loudness" skips
the compressor and limiter.

## If you don't use the DMA module

The transmitter spins on CPU core 3, and other programs can interrupt it. Adding
`isolcpus=3` to the end of the line in `/boot/firmware/cmdline.txt` keeps them
off that core. In our tests it cut the worst stalls from 50 ms to about 0.1 ms.
