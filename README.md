# piwave-rp1

An FM radio station from a Raspberry Pi 5, using one GPIO pin and no radio
hardware. It does stereo, RDS (station name, song titles, clock) and streams,
and has a control page you can open on your phone, with level meters, sound
processing, a backup stream and full RDS settings.

It only works on the Raspberry Pi 5.

## Before you start

- **Use a cable, not an antenna.** Broadcasting on FM without a licence is
  illegal in most countries, including the UK. The pin also puts out signals
  well outside the FM band.
- **Protect the pin.** Connect GPIO4 (pin 7) to your radio's antenna input
  through a small capacitor of about 1 nF, and connect ground to ground. Some
  car radios and amplified antenna sockets carry 12 V, which would kill the Pi.

## Quick start

```
sudo apt install git make gcc ffmpeg python3
git clone https://github.com/theinkbit/piwave-rp1
cd piwave-rp1
./play.sh tone 102.2
```

Tune a radio to 102.2 and you should hear a tone. Then try a song:

```
./play.sh song.flac 102.2 --stereo --ps MYRADIO --rt "Hello from my Pi"
```

To run a station from a stream, with the control page, see
[docs/station.md](docs/station.md).

## The DMA module (optional)

On its own, the transmitter keeps one CPU core completely busy. The `rp1fm`
kernel module hands the timing to the Pi's DMA hardware instead.

| | Without | With |
|---|---|---|
| CPU use | 100% of one core | about 7% of one core |
| Timing | CPU, can be interrupted | hardware |

**It is experimental, and we can't promise it won't cause problems.** It has
worked without a crash so far, but only on one Pi 5, one kernel version and for
a short time. It controls the chip that also runs USB and Ethernet, so a fault
could freeze those or crash the Pi. Save your work before trying it.

```
./kernel/install.sh          # then reboot
./kernel/install.sh remove   # to undo it, then reboot
```

Add `--dma` to use it with `play.sh`. The station uses it by itself when it's
installed. More in [docs/dma-module.md](docs/dma-module.md).

## Confirmed working

Tested on 25/12/2026 with a real FM receiver: RDS, scrolling text, stereo and a
clean signal. See [docs/confirmed-working.md](docs/confirmed-working.md).

## Where things are

| | |
|---|---|
| [`tx/rp1tx.c`](tx/rp1tx.c) | The transmitter |
| [`kernel/rp1fm.c`](kernel/rp1fm.c) | The DMA kernel module |
| [`station/`](station) | The station service and control page |
| [`bench/check_rp1tx.py`](bench/check_rp1tx.py) | Checks that need no hardware |
| [`tx/`](tx), [`bench/`](bench), [`tools/`](tools) | The original Python transmitters and tests |

## Documentation

- [Running a station](docs/station.md)
- [Transmitter options](docs/rp1tx.md)
- [How it works](docs/how-it-works.md)
- [The DMA module](docs/dma-module.md)

## Credits

Built on [notcpu/piwave-rp1](https://github.com/notcpu/piwave-rp1), which worked
out how to do this on the Pi 5. Its README has the original research, register
map, frequency tests and credits. The technique comes from
[PiFmRds](https://github.com/ChristopheJacquet/PiFmRds). The control page uses
the Hanken Grotesk font, under the
[SIL Open Font License](station/hanken-grotesk-OFL.txt).
