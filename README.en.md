# USBIP Printer Server for ESP32-S3

[Русская версия](README.md)

A Wi-Fi print server for USB printers on an ESP32-S3 board. The printer is plugged into the board over USB and computers on the network see it as a locally attached USB printer through **USB/IP**. This makes host-based (GDI/CAPT) printers such as the Canon LBP3010, which cannot print through RAW port 9100, usable over the network: the vendor driver talks to the printer in both directions, exactly as with a direct connection.

```
 Windows PC ──┐                        ┌── USB ──► printer
 Windows PC ──┼── Wi-Fi ──► ESP32-S3 ──┤
 Windows PC ──┘  (USB/IP, TCP 3240)    └── status page http://IP/
```

## Status

Tested on real hardware:

- **ESP32-S3 SuperMini** board (4 MB flash, PSRAM not used);
- **Canon LBP3010/LBP3018/LBP3050** (USB `04a9:26da`, CAPT protocol);
- **usbip-win2** client on Windows 11, two laptops at the same time: 11 pages from one and 2 test pages from the other while the first was printing.

Not tested: other printer models, Linux/macOS clients, very long jobs (hundreds of pages) while a second PC waits, more than two PCs, an external USB hub (support is enabled in the configuration but unconfirmed). This is an experimental project.

## Features

- Any printer with a USB Printer-class (07) interface is detected automatically; no VID/PID binding (optional `FILTER_VID`/`FILTER_PID` in `main/usbip.c`).
- Up to 3 PCs stay attached at the same time ("router" mode, see below): no manual detach/attach, no USB connect sounds.
- Status page `http://BOARD_IP/`: who is printing, which PCs are connected, who is waiting.
- Wi-Fi setup at build time (credentials header) or through the board's setup access point.
- Fits in 4 MB flash: the firmware is about 760 KB, the app partition is 2 MB.

## Requirements

- An **ESP32-S3** board with the USB host pins (GPIO19/20) accessible. If the board has a single USB-C connector (like the SuperMini), it becomes the **host port**: connect the printer through a USB-C to USB-A OTG adapter and a normal A–B cable, and power the board separately through its `5V` and `GND` pins.
- A USB printer.
- A USB/IP client: [usbip-win2](https://github.com/vadimgrn/usbip-win2) on Windows.
- [PlatformIO](https://platformio.org/).
- The printer vendor's driver (for the Canon LBP3010: Canon CAPT).

## Build and flash

```bash
git clone https://github.com/alpzoloto-sudo/usbip-printer-server
cd usbip-printer-server
cp main/wifi_credentials.example.h main/wifi_credentials.h   # Windows: copy ... ...
# set WIFI_SSID and WIFI_PASSWORD in main/wifi_credentials.h

pio run -e esp32-s3-mini
```

Flashing (enter download mode: hold **BOOT**, press and release **RESET**, release BOOT):

```bash
pio device list
pio run -e esp32-s3-mini -t upload --upload-port COM5
```

Press **RESET** afterwards. On boards whose only USB-C port is used by the printer, flash before connecting the printer.

Logs (optional): UART0, TX = GPIO43, RX = GPIO44, 115200 baud (USB-UART adapter required).

### Wi-Fi setup

- If `WIFI_SSID` is set in `wifi_credentials.h`, the board connects on first start and stores the credentials in NVS.
- Otherwise (or if the connection fails) the board starts the access point `USBIP-Setup-XXXXXX`. The password is `USBIP` plus the same six characters (the last three bytes of the MAC). **The password is printed on the UART log**, so without a UART adapter it is easier to set the network at build time. Join the AP and open `http://192.168.4.1/wifi`.
- Find the board's IP in your router's client list or in the log, and reserve a fixed address for it.

## Connecting from Windows

1. Install usbip-win2 following its instructions.
2. In the USBip app add the server (board IP, port `3240`) with **Add devices**. The printer appears as bus id `1-1`.
3. Select it and press **Attach**. Tick **Auto**: in usbip-win2 it attaches the device each time the driver loads, so the connection returns after a PC reboot.
4. Install the printer vendor's driver as for any USB printer.

## Several PCs at once

A USB device cannot belong to two computers at the same time, so the board acts as a "router":

- All PCs stay attached. One of them is wired to the real printer ("active"), the others are "parked".
- Status polls from parked PCs are answered from a cache of real printer replies, so Windows shows the printer online everywhere.
- When a parked PC starts a job (CAPT ReserveUnit) or sends an uncached command, it waits until the active PC is idle (no job running, 0.5 s quiet), then the printer moves to it. A running job is never interrupted. Waiting PCs are served in FIFO order.
- While waiting, that PC's write to the printer is simply not completed, like a busy printer. The two-laptop test passed without errors; how the driver behaves on a very long wait is unknown.
- Job boundaries are detected from CAPT packet headers (ReserveUnit `A0 A2`, ReleaseUnit `A9 E0`), verified on Canon. For printers with another protocol the board cannot find job boundaries: check `parser_ok` on `/capt`; switching may then happen between commands rather than between jobs.

## Board pages

| URL | Shows |
| --- | --- |
| `/` | Status: free/printing, connected PCs, waiting queue |
| `/api/queue` | The same as JSON |
| `/capt` | Diagnostics: attach/hand-over events and CAPT commands (periodic status polls are only counted) |
| `/wifi` | Wi-Fi setup (via the board's setup AP) |

## Limitations and security

- Intended for a **trusted LAN**: USB/IP is unencrypted and unauthenticated, as are the HTTP pages. Do not expose the board to the internet.
- The ESP32-S3 USB host is Full-Speed only (12 Mbit/s), and bulk OUT is sent in 64-byte packets (a workaround for a known USB controller issue), so printing can be slower than a direct connection.
- One printer per board; isochronous transfers are not supported.
- Wi-Fi credentials are stored unencrypted in NVS. Never publish `main/wifi_credentials.h`, firmware builds or logs containing passwords.

## Acknowledgements

- [cxandy/esphome-usbip-printer](https://github.com/cxandy/esphome-usbip-printer) (GPL-3.0): ideas and workarounds for the ESP32-S3 USB host (MPS-sized OUT transfers, USB configuration options, descriptor cache) and confirmation that Canon CAPT works over USB/IP.
- [captdriver](https://github.com/ValdikSS/captdriver) (GPL-3.0): CAPT command codes and framing.
- [usbip-win2](https://github.com/vadimgrn/usbip-win2): the Windows USB/IP client.

Created with the verified only on the hardware described above.
