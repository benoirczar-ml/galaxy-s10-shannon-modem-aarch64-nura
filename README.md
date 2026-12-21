# Samsung Galaxy S10 (SM-G973F) – Shannon S5000AP modem on mainline Linux

Experimental port of the Shannon (S5000AP) modem in the Exynos 9820 to mainline Linux,
running under **Nura (formerly postmarketOS)**, kernel 7.4-rc, aarch64.

No Samsung code or binaries are included. The protocols were reconstructed from the modem's
behaviour, the public S10 kernel sources and libsamsung-ipc.

Polish version: [README.pl.md](README.pl.md)

## What works
- CP boot (UDL bootloader, SBD, PIF_INIT_DONE / INIT_END), CP restart without rebooting the
  phone, state dump after a crash.
- RFS (NV, EFS files) served **only from a sandbox copy** – the real EFS partition is never written.
- Samsung IPC: network registration (LTE), signal strength, SIM, IMEI.
- ModemManager through an emulated AT port (`/dev/ttySIPC0`, `ericsson-mbm` plugin):
  - SMS (receive / send, PDU mode)
  - USSD
  - call control (no audio yet)
  - LTE data on `rmnet0` (static IP from the modem), integrated with NetworkManager / GNOME

## What does not work yet
- Call audio (needs an ABOX driver – see `docs/results/07_audio-rozpoznanie.md`).
- Autostart – everything is started by hand (`userspace/cp-modem.sh start`).

## Layout
| directory | contents |
|---|---|
| `kernel/` | modules: `s5000ap-cpif` (mailbox), `-shm` (memory), `-ctrl` (boot/SBD/debugfs), `-link` (SIPC5/SBD, pktproc, `rmnet0-7`), `-iodev` (`/dev/umts_*`), `-attty` (`ttySIPC0` ↔ `/dev/sipc-at`), DT fragment |
| `userspace/` | `cp-modemd.py` (RFS sandbox + IPC client + AT server), `cp-modem.sh` (start/stop/status/data-up/data-down), `cp-boot.sh`, udev rule |
| `tools/re/` | analysis tools (capstone, ECT) |
| `tools/experiments/` | one-off tests (PDP, packets, USSD, calls) |
| `pmaports/` | kernel package APKBUILD with the modules (reference) |
| `docs/` | plan, results of each stage, technical notes (in Polish) |

## Files you need (not in this repository)
Modem firmware (the `radio` image from your own phone), `nv_data.bin` from your own EFS
backup, and the clock table from the bootloader ECT (`tools/re/mkclk.py`). Everyone has to
extract them from their own device. Never commit them – they contain data that identifies
the device.

## Warning
Experimental code. Wrong writes to modem registers can hang the SoC (keep a watchdog enabled).
Make a full backup of your EFS partition before experimenting.

## License
GPL-2.0 – see [LICENSE](LICENSE).

## Support
If this work is useful to you: [buymeacoffee.com/benoirczar](https://buymeacoffee.com/benoirczar)
