# How it works

## The carrier

GPIO4 can output a clock called GPCLK0. On the Pi 5 it comes from the RP1 chip,
which divides a 200 MHz clock by a number with 16 fractional bits. Dividing by
about 1.95 gives 102.8 MHz, which is in the FM band.

FM carries sound in the frequency, so changing that number slightly, hundreds of
thousands of times a second, is enough to send audio. The registers are reached
through RP1's PCI address space, with no kernel driver needed.

## The signal

For each update, the transmitter:

1. Resamples the audio with a 64-tap windowed sinc filter.
2. Adds left plus right, and left minus right on a 38 kHz subcarrier.
3. Adds the 19 kHz stereo pilot.
4. Adds RDS on a 57 kHz subcarrier, at 1187.5 bits a second.
5. Turns the result into a frequency, then a divider value.

All the subcarriers come from the same phase, so they stay locked together.

## Noise shaping

One step of the divider is about 800 Hz at 102.8 MHz, which is coarse enough to
hear. A third-order MASH modulator pushes the rounding error up to frequencies
the radio filters out. In simulation, raising the update rate from 228 to 456 kHz
lowered the noise in the stereo difference signal by about 20 dB.

## Timing

Updates have to be evenly spaced. By default the program watches the clock on one
CPU core at realtime priority, at 456,000 updates a second for stereo. Linux
can't sleep for 2 microseconds, so the core is always busy, even though only
about 6% of that time is real work.

The [DMA module](dma-module.md) lets hardware do the waiting.

## Streams

Live audio is buffered for about 2 seconds, and playback speed is trimmed by up
to 0.1% to follow the source's clock. If the source stalls, the audio fades to
silence while the pilot and RDS carry on.

## Limits

- 4 to 199 MHz is accepted, but only the FM band makes sense.
- The pin outputs a square wave, so there are strong harmonics at 3 and 5 times
  the frequency.
- RDS text is plain ASCII.
