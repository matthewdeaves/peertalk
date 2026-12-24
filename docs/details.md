# PeerTalk in detail

What to know once your app is talking. The functions themselves are described in
[`include/peertalk.h`](../include/peertalk.h).

## Other PeerTalk programs on the network

They are all found and joined unless each says which it is:
`PT_SetAppID(ctx, "chess 2");` before `PT_StartDiscovery`. Programs with an
identity meet only those with the same one, and are invisible to programs
built with 1.14.1 or older. So set none if you must still meet your own earlier
release. `include/peertalk.h` has the details.

## Connections and messages

- A peer that goes silent is disconnected after 8 s, or 20 s if only its
  reliable link is silent and fast messages still arrive (a lossy Wi-Fi). Call
  `PT_Poll` at least every few seconds, or the other side drops you.
- Don't call `PT_Poll` from inside a callback.
- `PT_Send` with `PT_RELIABLE` returning `PT_OK` means the message is delivered
  or the peer is reported disconnected. The application does not retry or
  acknowledge.
- A new connection from an already connected peer (crossed dials, or a restart)
  replaces the old one and is reported as `PT_OnDisconnected` (error) followed by
  `PT_OnConnected`, because messages queued on the old one are lost.
- `PT_Disconnect` returns at once. What was queued, then the goodbye, is sent
  by later `PT_Poll` calls, for up to 8 s, so keep polling for a moment before
  `PT_Shutdown`.
- A peer that announced it was leaving (`PT_Shutdown` on its side) is reported
  as `PT_QUIT`. Data still unread from it is lost.

## Memory on Classic Mac

PeerTalk allocates everything in `PT_Init` and nothing afterwards. It sizes
itself from `FreeMem()` at that moment, which is what is left of your
application's partition (its `SIZE` resource), not of the machine's memory. It
may take up to 75% of that (the `PeerTalk may take up to` log line, a ceiling),
but takes far less on any but the smallest heaps. The `Mac sizing` log line
estimates what it took. For 7 peers:

| Free heap at `PT_Init` | MacTCP | Open Transport |
|---|---|---|
| under 2.7 MB | 183 KB | 132 KB |
| 2.7 to 10.7 MB | 284 KB | 226 KB |
| 10.7 MB or more | 704 KB | 632 KB |

With under about 250 KB free it also lowers the number of peers. The stack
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

## Upgrading to the release after 1.14.1

Build every machine's program with the same release. Nothing is removed from
the API and the wire format is that of 1.14, but a few results differ:

- `PT_Connect` on a connected peer returns `PT_OK` (was
  `PT_ERR_NOT_CONNECTED`).
- A fast message over 1400 bytes is refused with `PT_ERR_NO_ROOM` (was
  `PT_ERR_SEND_FAILED`), by `PT_Broadcast` even with nobody connected.
- No peer is reported and no connection taken before `PT_StartDiscovery`.
- After `PT_Disconnect` or `PT_DisconnectAll`, auto-mesh on neither machine
  dials the other until its app calls `PT_Connect` or
  `PT_EnableAutoMesh(ctx, 1)` (was redialled within about 2 s).
- A dial made by `PT_EnableAutoMesh` that fails at once now reaches
  `PT_OnError`. Auto-mesh's failures reach it at most once a minute for each
  peer, as does "no room for another peer".
- A failed dial's description says why when the system does ("Connection
  refused" and so on), in place of "TCP connect failed".
- A peer that was never connected stays `PT_PEER_DISCOVERED` after a failed
  dial (was `PT_PEER_DISCONNECTED`).
- A failed `PT_Init` sets the context pointer to `NULL`.
- New: `PT_SetAppID`. A program that does not call it behaves as before.
- A message over 4096 bytes from the other end is refused: the link is
  dropped, or for one that arrives in chunks only the message is. And `PT_OnMessage` ignores types 254 and 255.

Coming from 1.13 or older, read the 1.14.0 release notes too.
