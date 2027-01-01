# tuxling-base

The base system of tuxling (Linux with Plasma Mobile, based on Mobian) as Debian packages: everything tuxling adds to
Debian and Mobian that is not a program of its own. Supported phones are the Motorola Moto G60s ("lisbon") and the
OnePlus 6 ("enchilada").

| Package | Content |
|---|---|
| `tuxling-common` | configuration, services and scripts every phone uses: package sources, session, login, SSH, journal, appearance, USB network to the PC, kernel selection and fallback |
| `tuxling-fingerprint` | phones with a fingerprint sensor: PAM rules of lock screen and administrator prompts, comparison of the finger lists |
| `tuxling-lisbon` | Moto G60s: start profiles and themes, sound, modem, GNSS, fingerprint, camera, sensors |
| `tuxling-gnss-qcom` | On-demand GNSS receiver and orbit downloader for Qualcomm phones, selected by enchilada |
| `tuxling-enchilada` | OnePlus 6: sound, sensors, fingerprint, SIM slot, firmware, calibration of the camera modules (from their EEPROMs at the start), voice calibration for calls from the Android on the phone (`update-speech-tuning`; noise suppression with both microphones only with the file `/etc/tuxling/call-two-microphones`), start picture and charger mode in the initramfs |

The packages also carry the package selection of the system: `tuxling-common` depends on the packages of the common
lists (`common/pakete/`), `tuxling-<device>` on `tuxling-common` of the same version and on the packages of its device.
Installing `tuxling-<device>` on a Mobian system therefore pulls in the whole system, and `apt upgrade` keeps it up to
date. Programs of their own (camera app, keyboard, kernel, patched libraries) are separate packages from
[pocket-debs](https://github.com/masterxq/pocket-debs) and the kernel repository.

## Updates on the phone
Every commit on `main` is built by the workflow [ci](.github/workflows/ci.yml) and published to the APT registry
`codeberg.org/tuxling` (suite `testing`, component `main`), all packages of one version in one step. A phone gets
them with `apt update && apt upgrade`.

Not part of these packages, so not updated this way: the boot image with its initramfs (it comes with the kernel
package), the stock data of the device (written by the installer) and what only the image build sets up once
(`devices/<device>/anlegen/`, users).

### Kernel
The kernel installed last is written to the boot partition of the running slot, whatever its name, and runs on trial.
Once the system has started completely and run for five minutes, the trial is over. After three failed starts the
initramfs writes the fallback kernel back and restarts; the phone reports that after the login.

Only a published kernel becomes the fallback: its package brings `/usr/lib/modules/<release>/tuxling-release`, which
tuxling-image adds to the builds of its main branch. A test kernel (pull request, own build, `--add`) runs until the
next kernel is installed and never replaces the fallback. On the first use the running kernel is the fallback,
whatever it is, as there is no other yet.

`tuxling-kernel-select` lists the kernels and chooses one; the newest three packages stay installed. A kernel that
hangs before the root file system is mounted does not reach this code: then the installer repairs the boot partition
from the PC.

What a new phone needs: `/usr/lib/tuxling/kernel-device` (the variables and functions are described at the top of
`tuxling-kernel-select`), a call of `tuxling-kernel-select --start` in its initramfs and
`tuxling-kernel-boot-ok.service` in its preset. Nothing of this depends on the hardware as long as the phone has
Android boot images and partitions named `boot_a` and `boot_b`.

## Layout
```
common/files/               files of tuxling-common, paths as on the phone
common/aussehen/            wallpapers, splash screen and the generator of the pictures
common/paket/               package scripts of tuxling-common
common/pakete/              package lists (dependencies of tuxling-common)
common/fingerprint/         sources, files, dependencies and package scripts of tuxling-fingerprint
common/suite.conf           Debian suite the system is built from
devices/<device>/files/     files of tuxling-<device>
devices/<device>/paket/     package scripts of tuxling-<device>
devices/<device>/pakete/    package lists of the device; ohne.list deselects common packages
devices/<device>/package.sh what the package gets besides files/ (compiles the helper programs)
devices/<device>/initramfs/ initramfs of the boot image (Moto G60s)
devices/<device>/installer/ phone side of the installer image
devices/<device>/anlegen/   files the image build creates once (not in the package)
test/new-image.sh           what survives a new image, with the installer scripts of all phones in a container
```
Configuration is shipped below `/usr`; files that programs only read in `/etc` are shipped in
`/usr/share/tuxling/etc` and linked from `/etc` (`common/files/usr/lib/tuxling/etc-links`), so a file changed by the
user stays and everything else follows the package.

Many names of files, folders and commands are German (`themen`, `profile`, `fingerabdruck`); they are part of
interfaces and stay, as do subcommands and the keys of `key=value` output. Messages are English. Comments refer to
`docs/<topic>.md`: this documentation, the image build and the tests that use the initramfs and the installer folders are part of the tuxling image repository, which is not public yet.

## A phone with a fingerprint sensor
Every touch of the sensor on the locked phone gets a visible answer, with the display on, off or asleep: it unlocks, or
the display goes on and the keypad says why not (PIN needed after a start, not recognized, too many tries, no finger
enrolled, sensor not ready). The lock screen, PowerDevil and `tuxling-fingerprint` do this for all phones. A new phone
has to bring, and is not finished without:
- a driver for fprintd that also reports bad images (too short, not centered), and `tuxling-fingerprint-sync.service.d`
  with its socket and name;
- in the device preset of plasma-mobile `fingerprintReader=true` and `fingerprintTouchFile`: a sysfs attribute with
  `poll()`, readable by the user, that changes on a touch also while nobody asks for a finger;
- a sensor that wakes the phone also while nobody asks for a finger, and not without a touch;
- the udev property `POWERDEVIL_WAKEUP_TYPE=biometric` on its device.

Check on the phone: a touch before the first PIN after a start, after 10 rejected fingers and without an enrolled finger,
a wrong finger and a match; each with the display on, off and asleep. Then sleep without a touch, and the phone in a pocket.

## Build
```sh
./build.sh                      # all packages to out/
./build.sh --device lisbon      # tuxling-common and tuxling-lisbon
```
Needs docker; the build runs in a container of the Debian suite of the phone for arm64 (on a PC through qemu-user
with binfmt). Uncommitted changes need `--draft`. The version of all packages is the time and the id of the commit.

## No vendor files
This repository and its packages contain no files of the phone manufacturers. Firmware, vendor libraries and the
calibration of a device stay on the device; the phone reads them from its own partitions (stock data). Helper
programs that run next to vendor libraries are linked against empty placeholder libraries at build time.

tuxling is an independent project with no connection to Motorola, Lenovo, OnePlus, MediaTek, Qualcomm or Google.
Product names are used only to name the supported phones.

## Risk
These packages configure the start, the modem, the charging and the power management of a phone. They are made for
the two phones named above with the tuxling kernel and come without any warranty: you use them at your own risk.

## License
GPL-3.0-or-later, see [LICENSE](LICENSE).

Three programs are loaded together with libraries of the device manufacturer that are not free software, until
there is a free replacement: `devices/lisbon/gps/lisbon-mnl-host.c`,
`devices/lisbon/fingerabdruck/src/lisbon-fpc-gk.c` and `devices/lisbon/fingerabdruck/src/lisbon-propshim.c`. Each
carries an additional permission under section 7 of the GPL version 3 for this combination.

Other licenses, named in the files themselves:
- `devices/enchilada/files/usr/share/tuxling/ucm2/OnePlus/`: derived from alsa-ucm-conf, BSD-3-Clause ([LICENSES/BSD-3-Clause.txt](LICENSES/BSD-3-Clause.txt))
- `devices/lisbon/files/usr/share/libcamera/configuration.yaml`: CC0-1.0
- wallpapers and splash pictures below `common/aussehen/files/`: CC-BY-SA-4.0
- `common/src/tuxling-screen/screen-*.ttf`: subsets of Noto Sans, OFL-1.1; `stb_truetype.h` there: public domain

Parts of this project were written with the help of AI tools.
