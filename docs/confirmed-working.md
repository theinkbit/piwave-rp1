# Confirmed working: 25/12/2026

Tested on a real receiver, with these all working:

- RDS
- Scrolling text
- Stereo
- Clean signal

## Setup

- **Transmitter:** Raspberry Pi 5 Model B Rev 1.1, kernel 6.12.47+rpt-rpi-2712
- **Receiver:** LG speaker with an FM radio
- **Connection:** GPIO4 (pin 7) essentially connected to the speaker's FM antenna
- **Frequency:** 102.8 MHz
- **Mode:** `rp1tx --dma` with the `rp1fm` kernel module, 500,000 updates a second
