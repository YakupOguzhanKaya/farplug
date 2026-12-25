# farplug on the ESP32-S3

A farplug server that runs on a board instead of a Linux box. Plug a USB device
into the board and the existing client attaches it over Wi-Fi:

```sh
farplug --server 192.168.2.50 attach usb
```

No client changes: the firmware speaks USB/IP, exports whatever is plugged in
under the fixed busid `usb`, and lets the client's own driver handle the device.
A printer, a flash drive and a serial adapter all take the same path — the
firmware forwards URBs and never looks at classes or filesystems.

## Why the fixed busid

`vhci_hcd` on the client attaches to a busid. Since this server has one port,
it always exports `usb`, so swapping the printer for a stick does not change
anything the client has configured. When nothing is plugged in, the device list
is empty and the client retries.

## Layout

| Path | What it is |
|---|---|
| `components/usbip/usbip_proto.[ch]` | The USB/IP wire format. No ESP-IDF includes. |
| `components/usbip/session.[ch]` | Server side: device list, import, then URBs. |
| `components/usbip/client.[ch]` | Client side, used by the dongle. |
| `components/usbip/descriptors.[ch]` | Parsing and endpoint rewriting for descriptor mirroring. |
| `esp32/main/usbdev.c` | `usb_host`: enumeration, interface claiming, URBs. |
| `esp32/main/net.c` | Wi-Fi station and the listening socket. |
| `dongle/main/` | The dongle firmware (issue #42). |
| `esp32/host_test/` | The same protocol code built for Linux, with a fake device, so it can be tested against the real `usbip` tools. |

## Testing without hardware

```sh
cd esp32/host_test
make check        # wire-format checks
make e2e          # server session: descriptors, bulk, pending reads, unlink, busy, unplug
make e2e-dongle   # client side, the module the Mac dongle will use
make e2e-mirror   # the dongle's pump: a read waiting while a write goes through
make e2e-absent   # unplugged board: empty device list, refused import
make e2e-asan     # all of the above under ASan and UBSan
make              # then: ./mock_device & usbip list -r 127.0.0.1
```

`make e2e-dongle` is the interesting one for issue #42: it drives the exact
sequence the dongle firmware will — list, import, then control and bulk URBs.
`firmware/check.sh` runs all of it, and builds both firmwares when ESP-IDF is
exported; CI runs the same script on every push.

## Building the firmware

Needs ESP-IDF v5.5 or newer.

```sh
. $IDF_PATH/export.sh
idf.py set-target esp32s3
idf.py menuconfig      # farplug -> Wi-Fi network name and password
idf.py build flash monitor
```

A clean build of this tree on IDF v5.5 produces a ~900 KB image with no
warnings, on either profile. The Wi-Fi network and password come from
`menuconfig` (`main/Kconfig.projbuild`); nothing is compiled into the source.

`menuconfig` values live in `main/Kconfig.projbuild`.

Two memory profiles ship with the tree. The server is built for the N16R8;
the dongle, which is a USB device and needs only one port, for the Super Mini.

| Board | Profile | Build |
|---|---|---|
| Dev board with WROOM-1 N16R8 (16 MB flash, 8 MB octal PSRAM, two USB-C) | default | `idf.py build` |
| ESP32-S3 Super Mini (4 MB flash, 2 MB quad PSRAM) | `sdkconfig.defaults.supermini` | `idf.py -DSDKCONFIG_DEFAULTS="sdkconfig.defaults.supermini" build` |

The N16R8 keeps a console while the device is attached, because its UART and
USB ports are separate. On the Super Mini the single port is the host, and the
console goes with it.

## Wiring

On the N16R8, flash and watch the console on the UART port and plug the device
into the native USB port. Many of these boards only take 5 V *in* on that
port; some have a solder jumper that also sends it out. Without one, feed the
device's VBUS from the board's `5V` pin, or nothing enumerates.

On a board like the Super Mini, the single USB-C port is the USB host: flash
first, then plug the device in through a USB-C OTG adapter (male C to female A)
and power the board from its `5V` pin. The USB-C side needs that adapter's CC
resistor — the S3 has no USB-C role logic, so a plain C-to-C cable into a C-only
device will leave it unpowered.

VBUS for the device comes from the 5 V rail, not from the ESP32's pins. A stick
draws little; a 2.5" spinning drive wants 500 mA plus.

## Dongle (issue #42)

`dongle/` is a second firmware: the board is a USB *device* that mirrors a
remote device, for hosts that have no USB/IP driver — macOS, Windows without
usbip-win2, ChromeOS. It is not a host, so the S3's single USB controller is
enough.

```sh
cd dongle
. $IDF_PATH/export.sh
idf.py set-target esp32s3
idf.py menuconfig      # farplug dongle -> default server and device
idf.py build flash monitor
```

### Setup, without a terminal or an IP

A board with no Wi-Fi saved comes up as a **USB network adapter** instead of a
mirrored device. The host gets an address from a DHCP server on the board (no
hotspot, no router, nothing to look up) and the page is at:

    http://192.168.4.1/

Pick the network from the scan list, type the password, save. The board stores
it in NVS and reboots into normal mode. `forget` on the same page erases it and
returns to setup mode, which is the way back in if the network changed. On this
board the USB network card appears as `usb0` on Linux and "Espressif Device" /
NCM on macOS.

Wi-Fi lives in NVS and wins over `farplug dongle -> Wi-Fi` in menuconfig, which
is only a first-boot default. Set it empty to ship a board that asks to be set
up. If the saved credentials stop working, the dongle tries for a minute and
then falls back to setup mode on its own rather than going silent.

### Control over Wi-Fi

```sh
curl http://<dongle>/status
curl -X POST 'http://<dongle>/config?server=192.168.2.144&device=printer'
curl http://<dongle>/attach          # present the device to this host
curl http://<dongle>/detach          # take it away again; the server frees it
curl http://<dongle>/scan            # nearby networks, as JSON
curl -X POST 'http://<dongle>/wifi?ssid=...&pass=...'   # save and reboot
curl -X POST http://<dongle>/wifi-forget                # erase, back to setup
curl -X POST 'http://<dongle>/config?server=&device='    # forget both, detach
```

An empty value clears the stored one: the dongle detaches the device, and with
no server set it simply waits instead of dialing a name that is not there. The
compiled-in defaults for server and device are empty for the same reason: a new
board should not come up pointing at somebody's LAN.

Open `http://<dongle>/` in a browser for the same controls as a page: Wi-Fi
network and password, server and device fields, attach/detach, forget. It is
served from static strings in `http.c`, so it costs no RAM beyond the response.

`GET /log` returns the last few kilobytes of log, which is the only way to read
it once the mirrored device owns the USB port. The console and the gadget are
the same port on a single-port board: while `HOLD_ATTACH` in `bridge.c` is 1 the
bridge reads the descriptors and then waits, so `attach` on the console (or
`GET /attach`) is what finally presents the device — that is how a gadget that
fails to enumerate is debugged without going blind. `detach` uninstalls the
gadget and ends the session, and the bridge waits for the next `attach`;
changing the config does the same thing and then attaches the new device.

A panic is written to the `coredump` partition, so it can be read back with no
console at all:

```sh
esptool.py --chip esp32s3 --port /dev/ttyACM0 read_flash 0x310000 0x10000 core.bin
esp-coredump info_corefile -c core.bin -t raw build/farplug_dongle.elf
```

Current state: Wi-Fi, NVS config, the HTTP API, the client half of the
protocol, and the gadget's descriptor path — the dongle lists the server's
devices, imports the one it was told to, reads the device, configuration and
string descriptors, rewrites the endpoints it will serve, and installs them
into TinyUSB so the host enumerates the remote device.

Class and vendor control requests are forwarded too, in both directions, so
an MSC's GET_MAX_LUN, a printer's soft reset or a serial adapter's baud rate
reach the real device and its answer comes back.

Data moves without waiting on itself: each bulk IN endpoint keeps up to 24
reads open at the device, one device packet each, writes go out while they
wait, and replies are taken by a reader task in whatever order they come.
Writes are gathered, because a faster device behind a Linux server would take a
64-byte packet as the end of a transfer; for mass storage the length comes from
the command itself. A stall from the device stalls the host's endpoint. When
the host clears it, the reads still queued are cancelled first, since Linux
refuses to reset an endpoint that has any. If the server goes away, the gadget
detaches and the dongle reconnects.

Class requests aside, the protocol handles isochronous replies: a transfer's
per-packet descriptors are read after the payload so the connection stays
aligned, and the mirror passes them on. What is missing is the machinery that
would *produce* them — the ESP32 server has no isochronous path in `usb_host`
and refuses such URBs with `-ENOTSUP` rather than pretending (issue #43).

On hardware, a SuperSpeed USB stick behind a Linux server mounts on macOS
through the dongle, reading at about 400 KB/s and writing at about 250 KB/s.
macOS gives a volume 20 seconds to mount and reads the whole FAT in that time,
so a large FAT32 volume only just makes it.

## Updating a board that is somewhere else

The server firmware announces itself over mDNS as `_farplug._tcp`, so
`farplug discover` finds it. It also carries its own OTA endpoint, because a
board next to a printer is not always easy to reach with a cable:

```sh
curl http://<board>/version
curl --data-binary @build/farplug_esp32.bin http://<board>/update
```

The image goes to the next OTA slot and the board restarts by itself. The
partition table keeps two app slots (`TWO_OTA_LARGE`, 1700 KB each).
There is no authentication on that port, exactly like USB/IP: trusted LAN only.

## Limits

- One device, one client at a time. A second client is refused while the first
  is attached.
- Full speed only: the S3 has no high-speed USB PHY. Expect roughly 400 KB/s.
- 2.4 GHz Wi-Fi only.
- No authentication, like farplug itself: port 3240 belongs on a trusted LAN.
- Up to seven transfers run at once on the server: six of 4 KB and one large
  one for disk and print blocks. Transfers beyond that wait for a free slot.
- `usb_host` cannot reset a data toggle, so after SET_CONFIGURATION,
  SET_INTERFACE or CLEAR_FEATURE(ENDPOINT_HALT) the server releases and
  claims the affected interface again, which starts its pipes afresh.
