# PeerTalk in detail

What to know once your app is talking. The functions themselves are described in
[`include/peertalk.h`](../include/peertalk.h).

## Connections and messages

- A peer that goes silent is disconnected after 8 s, or 20 s if only its
  reliable link is silent and fast messages still arrive (a lossy Wi-Fi). Call
  `PT_Poll` at least every few seconds, or the other side drops you.
- Don't call `PT_Poll` from inside a callback.
- `PT_Send` with `PT_RELIABLE` returning `PT_OK` means the message is delivered
  or the peer is reported disconnected. The application does not retry or
  acknowledge.
- A new connection from an already connected peer (crossed dials, or a restart)
  replaces the old one and is reported as `on_disconnected` (error) followed by
  `on_connected`, because messages queued on the old one are lost.
- `PT_Disconnect` returns at once. What was queued, then the goodbye, is sent
  by later `PT_Poll` calls, for up to 8 s, so keep polling for a moment before
  `PT_Shutdown`.
- A peer that announced it was leaving (`PT_Shutdown` on its side) is reported
  as `PT_QUIT`. Data still unread from it is lost.

## Memory on Classic Mac

PeerTalk allocates everything in `PT_Init` and nothing afterwards. It sizes
itself from `FreeMem()` at that moment: it may take up to 75% of it (the
`PeerTalk may take up to` log line, a ceiling), but takes far less on any but
the smallest heaps. The `Mac sizing` log line estimates what it took. For 7
peers, roughly:

| Free heap at `PT_Init` | MacTCP | Open Transport |
|---|---|---|
| under 2 MB | 190 KB | 110 KB |
| 2 to 8 MB (a 4 MB SE) | 300 KB | 210 KB |
| 8 MB or more | 730 KB | 620 KB |

With very little free memory it also lowers the number of peers. The stack
takes some memory of its own on top (Open Transport per endpoint).

Allocate the memory your app must have before calling `PT_Init`, so that
PeerTalk sizes itself from what is left.

On MacTCP the UDP buffers are in the system heap. If the app quits while
the driver still holds a UDP write (a few seconds are allowed for it), that
stream and up to 24 KB are left behind until restart, not freed under it.
Should the system heap be full they come from the application heap, and
quitting then waits for the write however long it takes.

## Message rate on a slow Mac

Measured on a real Mac SE (8 MHz 68000, System 6, MacTCP): each UDP datagram
received takes about 15 ms of its time and each one sent about 10 ms, nearly all
of it inside MacTCP. The size (14 or 60 bytes) and the checksum make no
difference. At 20 datagrams a second that is a third of the machine, so put
several things in one datagram and send slow peers fewer of them. Up to 16 can
wait between two calls of `PT_Poll`; beyond that, or beyond 8 KB, they are lost.

## Upgrading to 1.14

- Upgrade every node together. A link is now kept alive every 2 s and dropped
  after 8 s of silence, so an older peer is timed out, and so is an app that
  stops calling `PT_Poll` for more than 8 s.
- The largest reliable message is `PT_MAX_MESSAGE_SIZE`, 4096 bytes, between
  any two peers. Up to 1.13 it was 64 KB where memory allowed; `PT_Send` and
  `PT_Broadcast` now refuse a longer one with `PT_ERR_NO_ROOM`. Split large
  data yourself.
- `PT_Disconnect` returns at once and sends what is queued in the background;
  keep calling `PT_Poll` for a moment before `PT_Shutdown`.
- If both ends call `PT_StopDiscovery` and the link is then cut for more than
  15 s, they do not find each other again until one calls `PT_StartDiscovery`.
