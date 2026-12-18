# USB bridge backend

`bridge` attaches an external process as the calculator's USB peer. CEmu
forwards every USB event to that process over TCP and applies its reply, so a
test can play a device (the calculator is the host) or a host (the calculator
is a device) in any language.

```
usb bridge 127.0.0.1:7777 [args...]        # headless runner
usb_plug_device(argc, {"bridge", "HOST:PORT", args...}, ...)   # core API
```

CEmu connects as a TCP client when the backend is plugged. Each connection
is one plug: `usb disconnect` (or the peer replying `DESTROY`) unplugs and
closes it, and plugging again opens a new connection.

## Exchange

The exchange is strictly synchronous. CEmu sends one event and blocks until
the peer replies with one event, exactly as it calls the built-in backends
(`msd.c`, `dusb.c`). Because emulation is paused while the peer thinks, a run
is deterministic in emulated time.

The reply is the backend's answer: what a built-in backend would leave in
`usb_event_t` before returning. For example:

* `INIT`: set the host flag and speed, reply `NO_EVENT`.
* `TRANSFER_REQUEST` (CEmu is host): reply `TRANSFER_RESPONSE`, with data for IN
  transfers and the accepted length for OUT transfers, or reply
  `TRANSFER_REQUEST` with the `pending` flag set to NAK (retried next frame).
* To act later, reply `TIMER` with a mode and delay. CEmu calls back with a
  `TIMER` event when it expires.
* `DESTROY`: reply `NO_EVENT`. The connection is then closed.

If the connection breaks or a frame is malformed, the backend returns an error,
and CEmu unplugs the device.

## Frame format (version 1)

Each message is a little-endian `u32` byte count followed by that many bytes:
a 20-byte header and an optional payload.

| Offset | Type | Field |
|---|---|---|
| 0 | u8 | event type (`usb_event_type_t` in `device.h`) |
| 1 | u8 | flags: 1 host, 2 deferred, 4 supports_hnp, 8 pending, 16 has_buffer |
| 2 | u8 | speed (`usb_speed_t`) |
| 3 | u8 | protocol version, 1 |
| 4 | u16 | transfer length |
| 6 | u16 | transfer max packet size |
| 8 | u8 | transfer status (`usb_transfer_status_t`) |
| 9 | u8 | device address |
| 10 | u8 | endpoint number |
| 11 | u8 | transfer type (`usb_transfer_type_t`) |
| 12 | u8 | direction, 1 = IN (device to host) |
| 13 | u8 | timer mode (`usb_timer_mode_t`) |
| 14 | u16 | emulator to peer: the host controller's frame index (FRINDEX, 14 bits, in 125 µs microframes; bits 13-3 are the frame number) when the event was sent. Peer to emulator: ignored, send 0 |
| 16 | u32 | timer microseconds, or the argument count for `INIT` |
| 20 | … | payload |

* **Transfer events:** the payload is the transfer buffer. It is present exactly when the `has_buffer`
  flag is set, and a reply without it means a NULL buffer.
* **`INIT`:** the payload is the extra plug arguments, NUL terminated.
* Payloads are at most 0x5000 bytes, the size of the controller's buffer.

The reference peer, with device, hub and host models, lives in the CE
toolchain under `test/usbdrvce/harness/cemu_usb_peer`.

## Platform support

POSIX sockets only. On Windows, plugging the backend fails with `ENOSYS`.
