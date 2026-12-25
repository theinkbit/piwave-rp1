# The DMA module

The source is [`kernel/rp1fm.c`](../kernel/rp1fm.c), about 400 lines. The device
tree overlay that gives it a DMA channel is
[`kernel/rp1fm-overlay.dts`](../kernel/rp1fm-overlay.dts).

## Is it safe?

We don't know for certain. What we can say:

- It has run on one Raspberry Pi 5 with kernel 6.12.47, for a short time, without
  a crash or any effect on USB or Ethernet.
- It uses the kernel's own DMA driver, and timer registers described in the
  [RP1 datasheet](https://datasheets.raspberrypi.com/rp1/rp1-peripherals.pdf).
- It also writes to some clock and timer registers directly, without the kernel
  knowing. Anything else using GPCLK0 or the DMA0 tick will clash with it.
- RP1 also runs USB, Ethernet and GPIO. A fault there could take those down until
  you reboot.
- It has not been reviewed by a kernel developer.

It switches the carrier off when the transmitter exits, including after a crash
of the program.

## How it works

RP1 has a tick generator meant for pacing DMA. It divides a 50 MHz clock by up to
511. Each tick lets the DMA controller copy one 32-bit value from memory to the
clock divider's fraction register.

`rp1tx --dma` fills a ring of 65,536 values through `/dev/rp1fm`. The module
follows the DMA position every 8 ms and overwrites values that have been sent, so
a late program gives silence and not a repeat of old audio.

## Two problems worth knowing about

**The cyclic DMA mode pauses.** The `dw-axi-dmac` driver stops at the end of every
period and waits for an interrupt to continue. That cost about 11 ticks every
10 ms, enough to break RDS. The module queues a chain of 4,096 passes round the
ring instead, which runs for about 9 minutes without stopping.

**The source fetch was too large.** With 16-byte aligned memory the controller
refilled its buffer too late and missed ticks. Offsetting the ring by 4 bytes
makes the driver choose smaller fetches.

| | Update rate error |
|---|---|
| Cyclic mode | about 2,700 ppm slow |
| Chained | about 1,000 ppm slow |
| Chained, offset by 4 bytes | about 37 ppm slow |

The last figure includes the Pi's own clock error. A few ticks a second may still
be missed.

## Limits

- `--rate` must divide 50 MHz exactly. The default is 500,000.
- It can't transmit within about 75 kHz of 100.0 MHz, where the whole-number part
  of the divider changes. The station switches to CPU timing there.
- One program can use it at a time.

## Installing

`kernel/install.sh` builds the module with DKMS, so it is rebuilt after kernel
updates, and adds `dtoverlay=rp1fm` to `/boot/firmware/config.txt` after making a
backup. `kernel/install.sh remove` undoes this.

The build, the overlay and automatic loading have been tested, but not yet a full
reboot with the module installed. If the Pi has trouble starting, delete the
`dtoverlay=rp1fm` line from `config.txt` on the SD card using another computer.
