# Submitting Upstream to Linux `hid/for-next`

The `patches/` directory contains a clean, bisectable v5 3-patch series formatted against `hid/for-next` (`drivers/hid/hid-hyperx.c`, `drivers/hid/hid-ids.h`, `drivers/hid/Kconfig`):

1. [`patches/0000-cover-letter.patch`](patches/0000-cover-letter.patch) — v5 series overview, changelog from v1–v4, and hardware test report.
2. [`patches/0001-HID-hyperx-prepare-driver-for-additional-HyperX-audi.patch`](patches/0001-HID-hyperx-prepare-driver-for-additional-HyperX-audi.patch) — pure preparatory refactor (`hyperx_emit_micmute()` helper and `driver_data` device dispatch, no functional change for HyperX QuadCast 2).
3. [`patches/0002-HID-hyperx-add-HyperX-Cloud-Stinger-Core-Wireless-7..patch`](patches/0002-HID-hyperx-add-HyperX-Cloud-Stinger-Core-Wireless-7..patch) — Kingston HyperX Cloud Stinger Core Wireless + 7.1 (`0951:170b`) flip-to-mute (`KEY_MICMUTE`), wireless link status (`usb_set_wireless_status()` after `hid_hw_open()`), deadline-guarded `mute_work` cancellation, and firmware power-off mute / power-on Consumer Control glitch filtering.
4. [`patches/0003-HID-hyperx-add-battery-reporting-for-Cloud-Stinger-C.patch`](patches/0003-HID-hyperx-add-battery-reporting-for-Cloud-Stinger-C.patch) — `POWER_SUPPLY_TYPE_BATTERY` reporting via Report ID `0xff` feature polling, `power_gen` & `battery_valid` synchronization, bounded discovery & disconnect retries, zero-voltage gating, and hardened `CONFIG_PM` suspend/resume/autosuspend support.

## Verification Checklist
- Every patch in the series compiles independently with **0 errors and 0 warnings** under `W=1`.
- Checked with `scripts/checkpatch.pl --strict --max-line-length=80`: **0 errors, 0 warnings, 0 checks**.
- `b4 prep --auto-to-cc` and `b4 prep --check`: **Success: 3, Warning: 0, Error: 0**, all preflight checks passing.

## Maintainers & Mailing List (`scripts/get_maintainer.pl`)
- **Maintainers (`To:`):**
  - `Jiri Kosina <jikos@kernel.org>` (HID CORE LAYER)
  - `Benjamin Tissoires <bentiss@kernel.org>` (HID CORE LAYER)
  - `Benjamin Blume <benjaminblume@posteo.de>` (HID HYPERX DRIVER)
- **List (`Cc:`):**
  - `linux-input@vger.kernel.org`

## Option 1: Sending with `b4` Web Relay (no SMTP required)
Ideal when using webmail providers without direct SMTP (such as Proton Mail Free):

```bash
git clone --depth=50 https://git.kernel.org/pub/scm/linux/kernel/git/hid/hid.git -b for-next
cd hid
b4 prep -n hid-hyperx-stinger
git am /path/to/hid-hyperx-stinger-dkms/patches/0001-*.patch \
       /path/to/hid-hyperx-stinger-dkms/patches/0002-*.patch \
       /path/to/hid-hyperx-stinger-dkms/patches/0003-*.patch

b4 prep --auto-to-cc
b4 prep --check

# Register web-relay token once, then dry-run before sending
b4 send --web-auth-new
b4 send --dry-run -o /tmp/b4-out
b4 send
```

## Option 2: Sending with `git send-email` (SMTP)
Always inspect headers with `--dry-run` first:

```bash
git send-email --dry-run \
  --to="Jiri Kosina <jikos@kernel.org>" \
  --to="Benjamin Tissoires <bentiss@kernel.org>" \
  --to="Benjamin Blume <benjaminblume@posteo.de>" \
  --cc="linux-input@vger.kernel.org" \
  patches/0000-cover-letter.patch \
  patches/0001-HID-hyperx-prepare-driver-for-additional-HyperX-audi.patch \
  patches/0002-HID-hyperx-add-HyperX-Cloud-Stinger-Core-Wireless-7..patch \
  patches/0003-HID-hyperx-add-battery-reporting-for-Cloud-Stinger-C.patch
```
