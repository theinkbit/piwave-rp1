#!/bin/bash
set -e
cd "$(dirname "$(realpath "$0")")"
CONFIG=/boot/firmware/config.txt
SOURCE=/usr/src/rp1fm-1.0

if [ "$1" = remove ]; then
  sudo sed -i '/^dtoverlay=rp1fm$/d' "$CONFIG"
  sudo rm -f /boot/firmware/overlays/rp1fm.dtbo
  sudo dkms remove rp1fm/1.0 --all || true
  sudo rm -rf "$SOURCE"
  echo "Removed. Reboot to finish."
  exit
fi

if ! grep -q "Raspberry Pi 5" /proc/device-tree/model; then
  echo "This module is only for the Raspberry Pi 5." >&2
  exit 1
fi
sudo apt-get install -y dkms device-tree-compiler "linux-headers-$(uname -r)"
if sudo dkms status rp1fm/1.0 | grep -q rp1fm; then
  sudo dkms remove rp1fm/1.0 --all
fi
sudo mkdir -p "$SOURCE"
sudo cp Makefile dkms.conf rp1fm.c rp1fm.h rp1fm-overlay.dts "$SOURCE/"
sudo dkms install rp1fm/1.0
make rp1fm.dtbo
sudo cp rp1fm.dtbo /boot/firmware/overlays/
if ! grep -qx "dtoverlay=rp1fm" "$CONFIG"; then
  sudo cp "$CONFIG" "$CONFIG.before-rp1fm"
  printf '\n[all]\ndtoverlay=rp1fm\n' | sudo tee -a "$CONFIG" >/dev/null
fi
echo "Installed. Reboot to load it."
