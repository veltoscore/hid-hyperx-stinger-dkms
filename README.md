# hid-hyperx-stinger-dkms

Native Linux kernel HID driver (**DKMS** + upstream `linux-input` 3-patch series) for the **Kingston HyperX Cloud Stinger Core Wireless + 7.1** (`0951:170b`) wireless headset.

## Why this exists
On stock Linux kernels, the `0951:170b` wireless USB dongle binds to `hid-generic`, which only handles the standard volume wheel (`Report ID 0x01`). All vendor-defined HID reports are ignored:
- Battery percentage, voltage, and charging status are completely invisible to Linux / `UPower`.
- Flipping the microphone boom up/down (`Report ID 0x65`, bit 2) mutes the mic in firmware, but never notifies PipeWire / PulseAudio / userspace.
- Powering the headset on/off (`Report ID 0x64`) is not tracked via USB wireless status.
- **Powering on the headset (`01 7f`)** triggers a 1 ms bogus Consumer Control report with VolumeUp, VolumeDown, Mute, and reserved bits all set, spuriously muting desktop audio output until the volume wheel is turned.
- **Powering off the headset** emits a spurious `0x65 0x04` mic-mute report ~430 ms before `POWER_OFF` without sending an unmuted report on the next `POWER_ON`, leaving `KEY_MICMUTE` inverted.

## Features
- **Native Linux `power_supply` (`POWER_SUPPLY_TYPE_BATTERY`):**
  - Exposes `capacity` (0–100%), `voltage_now` (in µV from the headset ADC), `status` (`Discharging`, `Charging`, `Full`, `Unknown`), `capacity_level`, and `online` (`1`/`0`).
  - Automatically detected by `UPower`, GNOME, KDE Plasma, and status bar widgets as an `audio-device`.
- **Smart zero-idle polling:** queries the battery via `SET_FEATURE(0xff)` → `GET_FEATURE(0xff)` every 60 s only while the headset is powered on, wakes immediately on asynchronous `Report ID 0x64` (`0x01` connected / `0x03` disconnected) events, uses 2-miss retry hysteresis, and gates telemetry on `battery_valid` to avoid spurious `0%` / `Critical` notifications on wake.
- **Flip-to-mute (`KEY_MICMUTE`) & firmware glitch filtering:**
  - Maps vendor `Report ID 0x65` (bit `0x04`) to standard Linux `KEY_MICMUTE` events while filtering the spurious `0x65 0x04` mute report emitted ~430 ms before `POWER_OFF`.
  - Suppresses the 1 ms bogus `Report ID 0x01` (`0x7f`) Consumer Control glitch emitted on `POWER_ON` so powering on the headset does not spuriously mute audio output.
- **Clean kernel quality:** compiles with `W=1` (0 errors, 0 warnings), passes `scripts/checkpatch.pl --strict --max-line-length=80` (0 errors, 0 warnings, 0 checks), race-free teardown and `CONFIG_PM` suspend/resume support.

## Tested Hardware & Environment
- **Device:** `0951:170b` Kingston Technology `HyperX Cloud Stinger Core Wireless + 7.1`
- **Kernel:** Linux `7.3` (`x86_64`)
- **Integration:** Verified live with `sysfs` (`/sys/class/power_supply/hyperx_battery_*`), `upower -d`, and PipeWire `KEY_MICMUTE`.

## Installation (DKMS)

Prerequisites: kernel headers matching your running kernel (`linux-headers`), `dkms`, `base-devel`.

```bash
git clone https://github.com/veltoscore/hid-hyperx-stinger-dkms.git
cd hid-hyperx-stinger-dkms

sudo mkdir -p /usr/src/hid-hyperx-stinger-0.2.0
sudo cp -a src/* /usr/src/hid-hyperx-stinger-0.2.0/

sudo dkms add -m hid-hyperx-stinger -v 0.2.0
sudo dkms build -m hid-hyperx-stinger -v 0.2.0
sudo dkms install -m hid-hyperx-stinger -v 0.2.0 --force
sudo depmod -a

sudo modprobe hid-hyperx-stinger
```

Verify battery reporting:
```bash
upower -d | grep -A 15 -i hyperx
```

### Arch Linux (PKGBUILD)
```bash
cd pkgbuild
makepkg -si
```

## Uninstall
```bash
sudo dkms remove hid-hyperx-stinger/0.2.0 --all
sudo rm -rf /usr/src/hid-hyperx-stinger-0.2.0
sudo depmod -a
```

## Upstream Submission
See [UPSTREAM.md](UPSTREAM.md) for the 3-patch `hid/for-next` series in [`patches/`](patches/), `get_maintainer.pl` recipients, and `b4` / `git send-email` submission instructions.

## License
`GPL-2.0-or-later` — extending upstream Linux `drivers/hid/hid-hyperx.c`.
