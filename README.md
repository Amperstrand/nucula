# nucula

Nucula is the firmware for [Nucula Board](https://github.com/zeugmaster/nucula-board).
It runs on the ESP32-C3 and provides a Cashu wallet, NFC, and a USB serial console.

## Build and flash

Use ESP-IDF 5.5.1 with its environment activated.

```sh
git submodule update --init --recursive
cp main/wifi_config.example.h main/wifi_config.h
```

Edit `main/wifi_config.h` with your Wi-Fi credentials. This file stays local.

```sh
idf.py build
idf.py -p /dev/cu.usbmodem101 flash monitor
```

Replace the port as needed. Exit the monitor with `Ctrl+]`.
Use `help` to list console commands and `status` to check the device.
Do not erase flash on a device holding funds: NVS stores the wallet seed and proofs.

## Console commands

### NFC (PN7160 card emulation)

- `nfc` — show NFC state, what message is loaded, and seconds remaining in the 120 s window
- `nfc request <amount> [u=<unit>]` — present a NUT-18 payment request for 120 s
- `nfc url <https-url>` — present a single NDEF URI record (`https://` only) for 120 s; requires no Wi-Fi and no wallet seed
- `nfc ndef <hex>` — validate and present a complete raw NDEF message (hex bytes, whitespace allowed, max 4094 bytes) for 120 s; invalid input is refused and leaves the previous message active
- `nfc stop` — stop the active NFC session and clear the NDEF file (SELECT returns `6A82`)

### Wallet and diagnostics

- `status`, `balance`, `unit [<name>]`, `receive <token>`, `mint [list|add <url>|remove <idx>|info]`, `invoice <amount> [u=|m=|w=]`, `claim <quote_id> [m=|w=]`, `melt <request> [u=|m=|a=|w=]`, `stickup`
- `seed [show|generate|restore|wipe]`
- `keypad scan`, `i2cscan [sda scl]`, `i2crecover <clocks>`, `wstat`, `heap`, `tasks`, `log <e|w|i|d> [tag]`, `bench`, `selftest`, `reboot`, `help`

## Rev-A prototypes

`main` contains the firmware used for Rev-A bring-up. The display is held off;
the keyboard can remain disconnected. With a battery attached, tap RESET after
reconnecting USB if the serial port does not appear.

The verified firmware image is recorded in [docs/rev-a-firmware.json](docs/rev-a-firmware.json).
