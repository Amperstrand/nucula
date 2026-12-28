# nucula — agent onboarding

Cashu ecash wallet firmware for ESP32 (XIAO-C3/PN7160 card emulation;
M5Stack Atom and M5StickC Plus + MFRC522 readers) plus the host test
rig (`rig/`) that drives the hardware against a LAN micronuts-mint.
Full picture: `rig/README.md`, `docs/ROADMAP-AND-CONTRIBUTION.md`,
rig plan on GitHub issue Amperstrand/nucula#1.

## CI does not run automatically (owner decision, 2026-12-04)

There are **no self-hosted runners** (`bench`, `legion-vm` were removed) and `hil.yml`
is disabled. `fuzz-nightly` runs on GitHub's runners. Tests that need the bench
are run **by hand**, from a bench session.
Do not restart, re-register, repair or re-enable a runner or that workflow — not to
fix a red run, not to get a nightly green. Any CI that ever runs on our hardware again
must be **manually approved AND manually triggered**. GitHub-hosted workflows are
unchanged.

## The ACR1252U wedge — read before touching the reader

**CONFIRMED TRIGGER (instrumented 2026-09-07): rapid sequential CE-data
writes.** The emulated Type 2 memory is NVM-backed, and the firmware's
CCID loop dies on write bursts — `rig/scripts/acr_instrumented.py`
(the reproducer) showed 48-byte writes 1–3 applying fully at ~142 ms
each, write 4 returning a SHORT length echo (36/48 bytes — a silently
partial write, SW still 9000), and write 5 wedging CCID until physical
replug. One write per power cycle never wedged.

The three earlier e2e burns were blamed on `exit_card_emulation` /
mode-switch races — **wrong by coincidence**: all three died at chunk
4–5 of `present_ndef_image`'s old 6×48-byte write loop, whatever
mode-switch commands surrounded it.

The rules (enforced in `Acr1252::present_ndef_image`):

1. quiet auto-polling (`E0 00 00 23 01 00`) and let it settle 1 s
2. **ONE write command** — trimmed at the NDEF terminator (0xFE),
   ≤ 251 data bytes (the Lc is one byte). No chunked write loops, ever
3. read back and verify
4. enter emulation ONCE (`E0 00 00 40 03 01 00 00`)

That is **one CE scenario per power cycle** — after the scenario, replug
before the next. Don't call `exit_card_emulation` (never was the
trigger, but a fresh reader needs no exit and a CE-stuck one needs a
replug anyway), and don't re-add `set_picc_operating_parameter` to CE
flows — neither is proven harmful, both are unproven-free.

Wedged signature: `Pcsc(NotTransacted)` from an escape, then "Reader is
unavailable". None of these revive it (all tried 2026-09-07): pcscd
restart, sysfs `authorized` toggle, `USBDEVFS_RESET` via sudo, USB port
reset, `set_configuration`, the SAM interface. Physical replug only.

Auto-polling is NVM-backed — it survives replugs holding whatever was
last set. `RigGuard::acquire()`'s preflight restores factory polling
(0x8F) for reader-mode tests; any CE flow after a preflight re-quiets
polling first (present_ndef_image does).

Command semantics reference: ACR1552U Series Reference Manual §6.1.15
(same escape family) — the write response echoes the ACTUAL written
length, so a short echo means a partial write even with SW 9000.

## Other rig gotchas (learned the hard way, same day)

- **M5Stick flash: 115200 baud, EXPLICIT --port, daemon stopped.** Three
  traps, all bit sessions in the field (2026-09-12):
  1. The Hades2001 USB-serial bridge flakes at 460800 (`idf.py flash`
     defaults there) — flash at `-b 115200` with raw esptool.
  2. `@flash_args` carries NO port: esptool then defaults to
     `/dev/ttyUSB0` — on this bench that is the **CYD** (QR-rig source
     board). A "hash verified" flash of the wrong board is silent
     damage. Always pass
     `--port /dev/serial/by-id/usb-Hades2001_M5stack_49D6163EBE-if00-port0`.
  3. The bolty-console systemd daemon holds ttyUSB1 open and eats the
     bootloader sync bytes (esptool: "readiness to read but returned no
     data"; killing it just respawns): `sudo systemctl stop
     bolty-console` for the flash window, start it again after.
  Full spell: `sudo systemctl stop bolty-console && cd build-m5stick &&
  esptool.py --chip esp32 -b 115200 --port
  /dev/serial/by-id/usb-Hades2001_M5stack_49D6163EBE-if00-port0
  --before default_reset --after no_reset write_flash "@flash_args"`,
  then DTR/RTS-reset the chip to boot it.
- **M5Stick build env**: the root (untracked) `sdkconfig` pins
  `esp32c3` — building the m5stick target from a clean tree yields a
  C3 image unless overridden:
  `IDF_TARGET=esp32 SDKCONFIG=build-m5stick/sdkconfig
  SDKCONFIG_DEFAULTS='sdkconfig.defaults;sdkconfig.defaults.m5stick'
  idf.py -B build-m5stick build` (move the root sdkconfig aside if -D
  flags alone don't take).
- **Silent console**: if the M5Stick stops answering (usually stuck in
  download mode after a failed flash), force a normal boot over serial:
  `dtr = False`, pulse `rts` True→False (pyserial), then look for the
  boot banner.
- **RC522 latch-up**: a latched RC522 holds SDA LOW and survives ESP32
  reboots — the M5Stick's AXP192 keeps the Grove rail up across resets,
  and SCL clocking (tried 32 and 128 pulses) clears it only
  transiently. The firmware power-cycles the rail via AXP192 EXTEN
  between setup retries (`axp192_grove_power` in `display_st7789.c`).

## Commits / PRs

Branches on Amperstrand/nucula only. Never file PRs or issues upstream
(zeugmaster/nucula) without human review — see
`docs/ROADMAP-AND-CONTRIBUTION.md`. All upstream contact is human-gated:
prepare the draft/evidence in-repo (or a local file) and wait for the
owner's explicit per-item signoff.

**Fork-PR trap (bit us 2026-10-21 — zeugmaster/nucula#10, closed in
16 s):** this repo is a FORK of zeugmaster/nucula, so a bare
`gh pr create` here defaults the PR base to the PARENT repo. ALWAYS
pass the explicit target:

    gh pr create -R Amperstrand/nucula --head <branch>

and read back the repo line in the preview before submitting.


## Lab hardware: one single source of truth (2026-09-28)

All lab hardware — routers, ESP32/STM32 fixtures, switches, power, serial —
is declared in the **private repo `Amperstrand/conwrt-lab`** (`lab.yaml`:
devices, MACs, IPs, topology, VLANs, labgrid places). This project does NOT
own hardware state.

Rules for code and agents in this repo:

1. **Never hardcode device IPs, MACs, or serial-port paths.** Resolve from
   the bench's single source of truth (conwrt-bench ADR-0005 — the
   `CONWRT_LAB` env / lab_registry.py indirection is retired): the
   conwrt-bench registry + labgrid places. This repo's rig endpoints
   (coordinator + mint) resolve per `rig/src/endpoints.rs`: env override >
   live `nucula-rig` place comment > compiled fallback, source reported by
   preflight.
2. **Access hardware through labgrid places** (coordinator `ai-legion:20408`):
   `labgrid-client -p <place> ssh|console|power`. Acquire/release for
   exclusivity during tests.
3. **Flashing/adoption goes through conwrt tooling** (`Amperstrand/conwrt-bench`):
   `scripts/dut_recover.py --from-lab <device-id>` for recovery flashes,
   `scripts/bench_net.py` for bay/VLAN changes. These update the registry.
4. **State changes end with a registry commit** in conwrt-lab — if you changed
   a device (flashed, moved, adopted), lab.yaml must reflect it before you
   walk away.
5. **When surprised, reconcile first**:
   `python3 $CONWRT_BENCH/scripts/lab_registry.py reconcile` detects dead
   devices, switch reboots, and place drift in one command.

Env: `CONWRT_LAB` (this registry checkout) and `CONWRT_BENCH` (conwrt-bench
checkout) are the two paths every hardware-touching tool understands.

## NFC card-emulation gotchas (learned 2026-12-26/27, cashu-nfc-matrix#19)

- **Opening the USB-Serial/JTAG console resets the chip** (rst:0x15). The
  prompt comes in ~3 s (15 s when the firmware waits for WiFi); with an
  https mint configured the PN7160 comes up a few seconds AFTER the prompt
  (keysets are fetched over TLS). Wait for `nfc: PN7160 ready` or poll
  `status` until `nfc` is no longer `off` before `nfc url|request`, or it
  answers `error: NFC not available`.
- **An idle board is a mute Type-4 tag**: it activates for any reader and
  answers nothing (readers hang, a phone logs `NDEF detection timed out` and
  does not retry). Present first, then read (#57).
- **A payer writes NLEN last**: NLEN=0000, the body at offset 2.., then the
  real NLEN. The length first is parsed at once from a half-written buffer
  and the tag drops (#57).
- **Over NFC the wallet takes V3 `cashuA` tokens and refuses V4 `cashuB`**
  (`token decode failed`), although `stickup` emits V4 (#57). Test a payer
  with its real default encoding.
- **The wallet firmware has no OTA slots and no :3232**; flash over USB
  (`esptool write_flash 0x0 bootloader.bin 0x8000 partition-table.bin
  0x30000 nucula.bin` keeps NVS). The labgrid place `ccid-nucula` describes
  the c3-ccid image, not this one.
- **One field, one poller**: with the ACR1252 (or any reader) in the same
  field as the phone, nobody talks. The payer cell that works today is the
  ACR as reader: `cashu-nfc-matrix bench/nucula_acr_read.py` and
  `bench/nucula_acr_pay.py` (21 sat request → V3 token → redeemed, 4.7 s).
