# tuxling-gnss

GNSS service for phones whose receiver is part of a Qualcomm modem. It gives GeoClue the positions as NMEA over a
Unix socket and supplies the receiver with time, a rough position and predicted orbits (XTRA).

The first matching device tree compatible selects a profile under /usr/share/tuxling/gnss/. The OnePlus 6 uses direct QMI for accuracy estimates and stops one second after the last client disconnects. A device without a receiver installs no profile.

## Behaviour

- A connection to the socket starts the service. The receiver is on only while a client is connected, and 10 s after.
- ModemManager owns the session where possible. If it refuses (for example without a SIM) or delivers nothing for 8 s,
  the service starts the session itself over QMI. There is never a second session next to it.
- Sources that others switched on in ModemManager stay on.
- Assistance always goes over a QMI client of its own, since ModemManager offers no XTRA without a SIM.
- Location off (rfkill of a GNSS device or a file from `block-files`): receiver off, clients stay connected and wait.
- After a modem restart the session and the assistance are set up again.

| Assistance | Rule |
|---|---|
| Time | Only if the clock goes back to a time server since the last boot; uncertainty from the kernel, or from the age of the last synchronisation, at least 1 s. Delivered later if the clock is set later. |
| Position | Own last fix (2 km) or `HINT` from GeoClue (at least 10 km), growing by 30 m/s up to 200 km. The smaller error wins. |
| Orbits | Every run hands over the stored file once; new download if less than a day is left. The modem names the servers. |

A position passes only with at least 4 satellites, so an injected position never comes back as a fix. The error in metres
comes from the position report of the modem as `GST`; HDOP is not used.

The service changes no setting that the modem stores: no NMEA mask, no engine lock, no constellations, no deletion of data.

## Installation

| Source | Target | Mode |
|---|---|---|
| `tuxling-gnssd`, `tuxling-gnss-xtra` | `/usr/libexec/tuxling/gnss/` | 0755 |
| `tuxling_gnss/` | `/usr/libexec/tuxling/gnss/tuxling_gnss/` | 0644 |
| `data/tuxling-gnss*.{socket,service,path}` | `/usr/lib/systemd/system/` | 0644 |
| `data/sysusers.conf` | `/usr/lib/sysusers.d/tuxling-gnss.conf` | 0644 |
| `data/polkit.rules` | `/usr/share/polkit-1/rules.d/60-tuxling-gnss.rules` | 0644 |
| `data/geoclue.conf` | `/etc/geoclue/conf.d/90-tuxling-gnss.conf` | 0644 |
| `data/profile.conf` | `/usr/share/tuxling/gnss/profile.conf` | 0644 |

Enable `tuxling-gnss.socket` and `tuxling-gnss-xtra.path`.

Requirements: Python 3.11 or newer, `python3-dbus`, a kernel with QRTR, systemd, polkit, GeoClue with `network-nmea`.
ModemManager is optional. GeoClue takes the accuracy from `GST` and sends `HINT` only with the matching patches.

## Users and paths

| Path | Content | Access |
|---|---|---|
| `/run/tuxling-gnss/nmea.sock` | socket, belongs to the socket unit | root:geoclue 0660 |
| `/run/tuxling-gnss-state/status.json` | state without positions | readable for all |
| `/run/tuxling-gnss-state/xtra-request` | request for a download | readable for all |
| `/run/tuxling-gnss-state/modemmanager-session` | session to switch off after a crash | service |
| `/var/lib/tuxling-gnss/position.json` | last own fix | service only (0600) |
| `/var/cache/tuxling-gnss/xtra` | orbit data | written by the download, readable for all |

`tuxling-gnss` has QRTR and D-Bus, but no network. The polkit rule allows it `Device.Control` and `Location` of
ModemManager; `Device.Control` is what ModemManager demands for switching the receiver.
`tuxling-gnss-xtra` has the network, but neither the modem nor the position.

## Observation

The journal of `tuxling-gnss.service` has, without coordinates:

- `receiver started, session of modemmanager|direct`
- `first position after N s`
- `GNSS assistance time accepted, uncertainty N ms`
- `GNSS assistance position accepted, uncertainty N km`
- `GNSS assistance XTRA accepted=N/M`: N of M parts confirmed one by one, and the modem then reports valid orbit data.
  Without both the line does not appear.

Without stored orbit data the XTRA line follows after the download. Offline or with an unknown time it does not appear.

`status.json` counts the satellites per system as `visible`, `received` (with a signal strength) and `used` (in the fix),
and holds the age (`fetched`), the coverage (`valid-from`, `valid-until`) and the acceptance of the orbit data.
It does not tell which systems the modem is configured for.

## Tests

`PYTHONPATH=../../gnss-qcom/files/usr/libexec/tuxling/gnss python3 -m unittest discover` in this directory; no device and no network needed.
