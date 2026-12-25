# Next

## Dongle

- **Prove writes on hardware.** Long writes sometimes stalled until macOS gave
  up. Cancelling queued reads before a halt is cleared should fix the recovery,
  but it has only passed the host tests: write a few files, remount, compare.
- **Auto-attach should be a choice.** Today the dongle attaches on boot and
  again after a detach followed by a replug, with no way to say otherwise. It
  belongs on the control page as a checkbox (stored with the rest of the
  config), governing both cases: attach on power-on, and attach when the host
  plugs the board in after a detach.

## Server

- **A dongle that disappears stays "in use" on the server.** Unplug the ESP32
  and the device is still shown as attached; only the socket goes quiet. The
  server has to notice the peer going away (read returns 0, or a write to a
  dead socket) and free the exported device, the same way it does on a proper
  detach.
