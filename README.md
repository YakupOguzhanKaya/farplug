<p align="center">
  <img src="docs/banner.svg" width="880" alt="farplug — USB is a short cable. farplug makes it as long as your network.">
</p>

<p align="center">
  <a href="https://github.com/YakupOguzhanKaya/farplug/releases/latest"><img src="https://img.shields.io/github/v/release/YakupOguzhanKaya/farplug" alt="latest release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/YakupOguzhanKaya/farplug" alt="MIT licence"></a>
  <img src="https://img.shields.io/badge/server-Linux-informational" alt="server on Linux">
  <img src="https://img.shields.io/badge/client-Linux%20%7C%20macOS%20%7C%20Windows-informational" alt="clients on Linux, macOS, Windows">
</p>

<p align="center">
  <img src="docs/screenshot.png" width="720" alt="farplug's window: a server named garage with an attached Zigbee stick and a note">
</p>

<p align="center"><sub>farplug-gui: one server, one stick, note included.</sub></p>

Plug the dongles into the Linux box that stays on, then use them from the
laptop, the desktop, or the machine in the garage — as if they were plugged in
there. A shared device is a real one: `lsusb` lists it, and the client's own
drivers handle it. The Zigbee stick stays next to Home Assistant; you stay on
the sofa.

farplug speaks the standard [USB/IP] protocol, so the kernel moves the traffic
(`usbip-host` on the server, `vhci_hcd` on the client), and it adds what the
stock `usbip` tools leave to you:

- **Pick devices by VID/PID/serial or port**, not bus number, and export them
  under a name you choose (`zigbee`, `printer`).
- **Hotplug on the server.** A listed device is exported when plugged in, and
  again after a replug or reboot. Unlisted devices are never touched.
- **Clients reconnect on their own** through server restarts, network drops
  and replugs.

Stopping `farplugd` stops sharing: devices go back to the server, clients
disconnect, and re-attach when it is back.

[USB/IP]: https://docs.kernel.org/usb/usbip_protocol.html

## Status

| | Server | Client |
|---|---|---|
| 🐧 Linux | ✅ working | ✅ working |
| 🪟 Windows | — | 🧪 written, not yet tested (x64 and ARM64, uses [usbip-win2] 0.9.8.1) |
| 🍎 macOS | — | 🧪 serial adapters and keyboards/mice only, not yet tested on a Mac |
| 📟 ESP32-S3 | 🧪 written, not yet run on hardware (see [firmware](firmware/)) | 🧪 dongle: a USB stick mounts on macOS, long writes not yet proven |

macOS has no USB/IP driver, so the mac client drives the devices it supports
itself, with an Accessibility permission for keyboards and mice. What works
and how is in [docs/macos.md](docs/macos.md).

[usbip-win2]: https://github.com/vadimgrn/usbip-win2

## Install

Prebuilt static binaries, no Rust toolchain required.

**Server** (Linux x86-64 or arm64):

```sh
curl -fsSL https://raw.githubusercontent.com/YakupOguzhanKaya/farplug/master/install/install-server.sh | sh
```

**Client** (Linux x86-64/arm64, macOS):

```sh
curl -fsSL https://raw.githubusercontent.com/YakupOguzhanKaya/farplug/master/install/install-client.sh | sh
```

**Client on Windows** (x64 or ARM64): the line above works from Git Bash.
Otherwise, in PowerShell:

```powershell
irm https://raw.githubusercontent.com/YakupOguzhanKaya/farplug/master/install/install-client.ps1 | iex
```

The Windows client installs per user into `%LOCALAPPDATA%\Programs\farplug`,
adds `farplug` to your `PATH`, starts the tray icon at every login, and
installs the [usbip-win2] driver if it is missing (one administrator
approval). There is no service on Windows: the agent runs in your session, and
the GUI starts it when needed.

Both sides need the USB/IP kernel modules: `usbip-host` on the server,
`vhci-hcd` on the client. Most distros ship them; on Debian or Ubuntu cloud
images they are in `linux-modules-extra-$(uname -r)`.

The installers use systemd; without it, run `sudo farplugd --config
/etc/farplug/config.toml` on the server and `sudo farplug agent` on the client
yourself. The server listens on TCP 3240 by default; installers check `ufw`
and `firewalld` and print the rule to add, but do not change it.

### Uninstall

One script removes whatever is installed — server, client, agent and tray
icon — on Linux, macOS and Windows. Devices are detached or given back first,
and config and saved servers/devices stay unless you pass `--purge`:

```sh
curl -fsSL https://raw.githubusercontent.com/YakupOguzhanKaya/farplug/master/install/uninstall.sh | sh
curl -fsSL .../install/uninstall.sh | sh -s -- --purge
```

In PowerShell, `uninstall.ps1` does the same (`-Purge` to wipe saved data). The
usbip-win2 driver stays; remove it under Settings > Apps. The installers' own
`--uninstall` flags still work.

## Use

On the server:

```sh
sudo farplugd add      # pick plugged-in devices to export
sudo farplugd check    # what each config entry matches
```

On a client, the agent owns the attachments: it keeps devices attached through
disconnects and re-attaches them after a reboot, until you detach them.

![farplug --server garage list, attach zigbee, and status, in a terminal](docs/demo.gif)

<sub>`list` → `attach` → `status`, for real.</sub>

```sh
farplug discover                   # servers announcing themselves over mDNS
farplug --server usbgw.local list
farplug --server usbgw.local attach zigbee
farplug status                     # what the agent keeps attached
farplug detach zigbee              # or: farplug detach --all
farplug alias usbgw.local garage   # then: farplug --server garage list
farplug note zigbee "Zigbee coordinator for HA"   # local note
farplug tag zigbee home lab                       # local tags
```

Without `--server`, a device id must belong to exactly one server. Notes and
tags live in the agent's `state.json`, are never sent to the server, and
survive detach, reconnect and reboot. The GUI shows them too, with a **Note…**
button per device.

`farplug-gui` lists servers and devices, with an Attach/Detach button per
device; `--tray` adds a tray icon with a checkbox per device, colored green
when attached, amber while reconnecting, grey when idle. The tray starts at
login on Linux and Windows desktops, and on Linux needs a StatusNotifierItem
panel (Waybar, KDE, XFCE, or GNOME with AppIndicator).

> [!NOTE]
> The GUI and tray are only a remote: closing them leaves devices attached.

On Linux, members of the `farplug` group control the agent without `sudo`; the
client installer adds you. `farplug attach --foreground` attaches without the
agent, until Ctrl-C, which needs root.

The stock tools also work against the server:
`usbip attach -r usbgw.local -b zigbee`.

## Server configuration

`farplugd add` writes entries to `/etc/farplug/config.toml`. You can also edit
it by hand; `config.example.toml` documents every option.

```toml
listen = "[::]:3240"

[device.zigbee]
label = "SMLIGHT SLZB-07"
vid = "10c4"
pid = "ea60"
serial = "0001"
```

- Every matcher you set must match; if several devices match one entry, none
  is exported. Use `port = "1-1.4"` for identical devices without a serial.
- `export_all = true` exports everything plugged in under a generated id, with
  `exclude` for ports or USB ids to leave alone. Hubs, network adapters and
  storage are never exported this way.

Changes apply while the server runs: unchanged exports stay connected, removed
ones go back to the host, and an invalid edit is ignored with a warning in
`journalctl -u farplugd`. A changed `listen` address needs a restart.
`sudo farplugd release zigbee` gives a device back to the server's drivers
without editing the config.

## Troubleshooting

- **Nothing connects?** Check the server firewall allows TCP 3240.
- **Client cannot attach?** `farplug check` reports whether the driver is
  installed and loaded.
- **Anything else?** `farplug diag` prints versions, the agent's view, how each
  server resolves, and why devices are retrying (attempts, backoff, last
  error). `farplugd diag` shows the config and what each device is doing.
- **Logs:** `journalctl -u farplugd` (server), `journalctl -u farplug-agent`
  (Linux client), `/Library/Logs/farplug-agent.log` (macOS).
- Desktop notifications can be turned off with `FARPLUG_NOTIFY=0`.

## Known limits

> [!WARNING]
> **No encryption or authentication**, by design. It is meant for a trusted
> home network; use Tailscale or WireGuard to reach it from elsewhere. Do not
> expose port 3240 to the internet.

- **One client per device.** A second import is refused while it is in use.
- **Hubs are never exported**, only the devices behind them.

## Build and test

```sh
cargo build --release      # target/release/farplugd, target/release/farplug
cargo test
tests/run-e2e.sh           # end-to-end, in a privileged Docker container
```

The end-to-end test needs Docker's Linux VM (`vhci_hcd`, `usbip-host`); binding
to real hardware needs a real Linux machine. `tests/gui-screenshot.sh` and
`tests/tray-sni.sh` check the GUI and tray in the same container. Releases are
cut by pushing a tag: `git tag v0.4.0 && git push origin v0.4.0`.

## Licence

MIT. See [LICENSE](LICENSE).

<p align="center"><sub>No cloud, no accounts. Just USB/IP and a shell prompt.</sub></p>
