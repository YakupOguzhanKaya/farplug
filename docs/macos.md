# macOS notes

The macOS client is different from the Linux and Windows clients: macOS has no
USB/IP driver, and a virtual USB controller needs an entitlement only Apple
grants. So instead of moving USB traffic through the kernel, the mac client
talks to the supported devices itself.

## What works

- **Serial adapters** (CDC-ACM, CP210x, CH34x, FTDI; most Zigbee and Z-Wave
  sticks) become a port linked at `/var/run/farplug/serial/<id>`. The baud
  rate works as usual, and DTR and RTS stay on, so boards that reset on a DTR
  toggle, like some Arduinos, do not reset.
- **Keyboards and mice** type and move the pointer from the menu-bar app. Apps
  see input events, not a device, so vendor tools and raw-input games do not
  see it.
- Anything else is refused with a message saying so.

## Permissions and layout

- The menu-bar app asks once for the Accessibility permission (System Settings
  > Privacy & Security > Accessibility).
- The agent runs as a system LaunchDaemon because macOS asks programs that use
  the local network for permission, and root daemons are exempt.
- The installer puts `farplug.app` (window and menu-bar icon) in Applications,
  or in `~/Applications` when `/Applications` is not writable.

Not yet tested on a Mac.
