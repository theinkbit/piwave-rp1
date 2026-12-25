# Running a station

`station/station.py` keeps a stream on air and serves a control page on port 8080.

![Overview](control-page.png)

## Set it up

The service expects the project in `~/piwave-rp1` and passwordless sudo.

```
mkdir -p ~/.config/systemd/user
cp station/piwave-station.service ~/.config/systemd/user/
systemctl --user enable --now piwave-station
loginctl enable-linger
```

Open `http://<your Pi's address>:8080`, add your stream under **Transmitter**,
pick a frequency and press **Go on air**. A new station starts off air.

The last command starts the station at boot without logging in. If it was on air
before, it goes back on air by itself, so have the cable connected before you
power up. To stop using it, run `systemctl --user disable --now piwave-station`.

## What interrupts the sound

Most changes happen on air. Changing the frequency or switching between stereo
and mono takes the station off air for a few seconds. Sound settings take about
three seconds to be heard.

## Overview

Levels, what is playing, any problems, and the last few events. The modulation
meter is the total deviation, which should stay at or below 75 kHz.

## Sound

Presets, volume, bass, treble, stereo width and balance. **Even out loudness** is
a compressor. The **limiter** catches peaks after pre-emphasis. Without it the
sound is 6 dB quieter, to leave room for them.

## RDS

- **Region** sets the standard, see below.
- **Type name** replaces the name of the programme type on some radios.
- **Show** picks the current song, your message, or both in turn. They swap every
  60 seconds, or every 20 with scrolling off.
- **Song format** is how the song line is worded, using `{artist}` and `{title}`.
  If it comes to more than 64 characters, only the artist and title are sent.
- **Artist** and **Title** replace what the stream says until you clear them.
  Radios with RadioText+ get them as separate tags.
- **Station code** (PI) is how radios tell stations apart, so pick one that no
  station near you uses. In most countries the first character stands for the
  country, and the **country code** (ECC) says which country that is.
- **Other frequencies** (AF) tells radios where else to find the same station.
- **Traffic news on air now** makes many car radios switch to the station. It
  turns off when the service restarts, as do mute and the test tone.

### Regions

| | Most countries | North America |
|---|---|---|
| Standard | RDS | RBDS |
| Programme types | European list | North American list |
| Pre-emphasis | 50 microseconds | 75 microseconds |
| Frequencies | 87.5 to 108, every 0.1 MHz | 87.9 to 107.9, every 0.2 MHz |
| Station code | 4 characters, such as `C201` | Call sign, such as `KABC`, or 4 characters |

South Korea uses 75 microseconds with the first column's other settings, so set
**Pre-emphasis** under Transmitter by hand there. North American codes are worked
out from the call sign, using the method in the NRSC-4-B standard.

## Transmitter

- **Backup stream** takes over when the main one stops or stays silent for longer
  than the **silence alarm**. The main stream is checked every 30 seconds and
  comes back by itself. The carrier and RDS stay on throughout.
- **Song info** reads the AzuraCast API: `https://HOST/api/nowplaying/STATION`.
- **Deviation**, **stereo pilot** and **RDS** set how much of the signal each part
  uses. RDS is held to a tenth of the deviation.
- **Test tone** is 1 kHz at half level, on both sides or one.

There is no power control. The pin has no proper way to set its output level.

## System

How the Pi is doing, the event log, and a password for the page. Any user name
works with the password. The page isn't encrypted, so don't expose it to the
internet. If you forget the password, stop the service, delete the `password`
line from `station/settings.json` and start it again.

## If you don't use the DMA module

The transmitter spins on CPU core 3, and other programs can interrupt it. Adding
`isolcpus=3` to the end of the line in `/boot/firmware/cmdline.txt` keeps them
off that core. In our tests it cut the worst stalls from 50 ms to about 0.1 ms.
