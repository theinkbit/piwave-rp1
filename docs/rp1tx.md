# Transmitter options

`tx/rp1tx` sends a 16-bit WAV file, or a WAV stream on standard input. Build it
with `make`.

```
sudo pinctrl set 4 a0
sudo tx/rp1tx song.wav --freq 102.2 --stereo
ffmpeg -i https://HOST/live.mp3 -f wav - | sudo tx/rp1tx - --freq 102.2 --stereo
```

`play.sh` does the conversion and pin setup for you, and passes any extra
options on. Stopping the transmitter always switches the carrier off.

```
usage: rp1tx <file.wav | -> [options]
  FM transmit a 16-bit PCM WAV (or WAV on stdin) on GPIO4 of a Raspberry Pi 5.
  --freq MHZ        carrier, default 97.3
  --dev KHZ         peak deviation, default 75
  --stereo          stereo multiplex (19 kHz pilot, 38 kHz subcarrier, 15 kHz audio)
  --rate HZ         divider update rate, default 88200, or 456000 with --stereo or RDS
  --ps NAME         RDS station name, up to 8 characters
  --rt TEXT         RDS RadioText, up to 64 characters
  --rt-file FILE    RadioText from the first line of FILE, updated when it changes;
                    lines 2 and 3 can give artist and title for RadioText+
  --ps-scroll MODE  also scroll the RadioText through the station name, for radios
                    that only show the name: smooth (marquee) or words
  --ps-hold N       times to send each scroll step; raise it if the radio ignores
                    or garbles them (default 3 for smooth, 4 for words)
  --pty N           RDS programme type 0-31 (European list: 10 pop, 11 rock), default 0
  --ct              send the clock over RDS every minute (needs the Pi's clock right)
  --ptyn NAME       RDS name for the programme type, up to 8 characters
  --pi HEX          RDS programme code, default 1234
  --ecc HEX         RDS extended country code, such as E1
  --af LIST         other frequencies carrying the station, such as 98.4,101.2
  --tp              station carries traffic announcements
  --ta              traffic announcement on air now
  --speech          mark the programme as speech, not music
  --rds-dev KHZ     RDS peak deviation, default 3, at most 10% of --dev
  --pilot PERCENT   stereo pilot level, default 10
  --order 0-3       MASH noise shaping order; default 3 at >= 88200 Hz, else 1
  --preemph US      pre-emphasis time constant: 50 (default, Europe), 75 (US), 0 = off
  --gain DB         extra gain; peaks past full deviation are clipped. A file is
                    first normalised to its peak, a stream is taken as it comes
  --resample MODE   sinc (default) or linear (matches the Python reference)
  --control FILE    settings to change on air, one "name value" per line, read again
                    when the file changes: dev pilot rds-dev live-gain mute ps
                    ps-scroll ps-hold pty ptyn pi ecc af tp ta speech ct
  --meters FILE     write the audio level and deviation to FILE ten times a second
  --dma             let the rp1fm kernel module time the updates, see kernel/
  --core N          CPU core to spin on without --dma, default 3
  --no-carrier      run the full timing loop but leave the clock output off

for testing, without hardware or root:
  --dump FILE       write the divider words to FILE
  --live            pace a dumped stream in real time, gaps included
  --dump-time SECS  start the RDS clock at this Unix time
```

## Outside Europe

The defaults suit Europe. In North America use `--preemph 75`, and pick `--pty`
from the RBDS list, where the numbers mean different things: 10 is Country, not
Pop.

## Song titles on the radio

`--rt-file` is read again whenever it changes, so another program can update the
display while on air. Line 1 is the text. Lines 2 and 3 are the artist and title.

Many radios only show the 8 character station name. `--ps-scroll smooth` scrolls
the text through it. Radios often ignore a name until they have seen it a few
times, so each step is sent three times. Try a different `--ps-hold` if yours
gets stuck or garbles it.

## Changing settings on air

`--control` names a file with one setting per line. It is read again when it
changes, so write a new file and rename it into place:

```
ps MYRADIO
live-gain -3
mute 0
af 98.4,101.2
```

`dev` can be lowered this way, but not raised above what `--dev` started with.

## Checks

`make -j3 check` tests the generated signal without a radio, root or hardware.
It needs `python3-numpy`.
