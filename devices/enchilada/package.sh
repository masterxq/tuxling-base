# SPDX-License-Identifier: GPL-3.0-or-later
# Package tuxling-enchilada (OnePlus 6, SDM845), read by build/packages.sh: files/ only, no helper programs.
DEVICE_NAME="OnePlus 6 (enchilada)"
DEVICE_ARCH=all
# A modem object per SIM (60-enchilada-modem.rules) needs the plugin qcom-soc of pocket-debs
DEVICE_FIELDS="Breaks: modemmanager (<< 1.24.2-2+pd19)"
device_build() { :; }
device_package() { :; }
