# PeerTalk in detail

What to know once your app is talking. The functions, and the rules for calling
them (timeouts, delivery, disconnecting, program identities), are in
[`include/peertalk.h`](../include/peertalk.h).

## Memory on Classic Mac

PeerTalk allocates everything in `PT_Init` and nothing afterwards. It sizes
itself from `FreeMem()` at that moment, which is what is left of your
application's partition (its `SIZE` resource), not of the machine's memory. It
may take up to 75% of that (the `PeerTalk may take up to` log line, a ceiling),
but takes far less on any but the smallest heaps. The `Mac sizing` log line
estimates what it took. For 8 links and 15 known peers:

| Free heap at `PT_Init` | MacTCP | Open Transport | of it, each link's send queue |
|---|---|---|---|
| under 2.7 MB | 175 KB | 151 KB | 5.5 KB |
| 2.7 to 10.7 MB | 323 KB | 259 KB | 19 KB |
| 10.7 MB or more | 803 KB | 723 KB | 73 KB |

A link's send queue holds the reliable messages the network has not taken yet;
one it has no room for is refused (`PT_ERR_QUEUE_FULL`) and the link is kept.

What to do with a message that was refused is said once, at `PT_Send` in
[`include/peertalk.h`](../include/peertalk.h).

With under 240 KB free (MacTCP; Open Transport: 208 KB) PeerTalk also lowers
the number of links. A program
that never needs the eighth may configure with `-DPT_MAC_MAX_PEERS=7`. The stack
takes some memory of its own on top (Open Transport per endpoint).

### Quitting on MacTCP

A UDPWrite cannot be aborted, and MacTCP may never finish one: it happened on
an emulated SE with System 6, with no network behind it. What the driver may
still write to must not be freed, so PeerTalk tries to put it where it can be
left behind, in the system heap. Every write goes out on the discovery stream,
so only that stream's memory has to fit:

| Block | Bytes (68000) | System heap |
|---|---|---|
| Writes, releases, discovery receive | 10012 | if it fits |
| Message receive | 9120 | if it fits with 8192 to spare |

An SE with System 6 and 4 MB has about 20,000 bytes free there, not all in one
piece, and the heap does not grow. The first block fits it and the second goes
in the application heap. When a write is stuck at quit, PeerTalk waits 3 s,
leaves the discovery stream open (its port is taken until restart) and quits.

If even the first block does not fit, there is no safe way out while a write is
pending, and `PT_Shutdown` waits for as long as MacTCP takes. The program hears
of this beforehand: `PT_OnError` gives `PT_ERR_SLOW_QUIT`, "No system heap: quitting
may wait for the network", at the first `PT_Poll`. After 10 s of waiting at
quit, PeerTalk writes the volumes' buffers to disk and posts a Notification
Manager alert asking the user to restart the Mac.

## Message rate on a slow Mac

Measured on a real Mac SE (8 MHz 68000, System 6, MacTCP): each UDP datagram
received takes about 15 ms of its time and each one sent about 10 ms, nearly all
of it inside MacTCP. The size (14 or 60 bytes) and the checksum make no
difference. At 20 datagrams a second that is a third of the machine, so put
several things in one datagram and send slow peers fewer of them. Up to 16 can
wait between two calls of `PT_Poll`; beyond that, or beyond 8 KB, they are lost.
On MacTCP few fast datagrams can be on their way out at once: see
`PT_ERR_QUEUE_FULL` at `PT_Send` in [peertalk.h](../include/peertalk.h).

With `PT_Poll` called every 6.5 s on an emulated Mac SE, and every 7 s on Linux,
the links held; at 7.5 s they broke.

### Keep only the newest

Several fast messages of one kind often wait for one `PT_Poll`, and on a slow
Mac only the last is worth the work. There is no setting for that: let the
callback copy the message and return, and act after the poll. A second copy
lands on the first, so the old one costs no work.

```c
#define POS_LEN 3                   /* a number, x, y: a byte each */
static unsigned char g_pos[8][POS_LEN];     /* one for each player */
static unsigned char g_fresh;               /* a bit for each */

static void on_pos(PT_Peer *peer, unsigned char type,
                   const void *data, size_t len, void *user_data)
{
    int i = player_of(peer);        /* yours: PT_GetPeerData serves */

    if (len != POS_LEN)
        return;
    memcpy(g_pos[i], data, POS_LEN); /* data is gone after this returns */
    g_fresh |= 1 << i;
}

static void move_players(PT_Context *ctx)   /* once a turn of the loop */
{
    int i;

    PT_Poll(ctx);
    for (i = 0; i < 8; i++)
        if (g_fresh & (1 << i))
            move_player(i, g_pos[i]);       /* once, however many came */
    g_fresh = 0;
}
```

Send bytes, not a struct: a struct of three characters is 4 bytes on a 68k
Mac and 3 on PowerPC, and a test of its size would drop every message from
the other.

The message itself still costs an SE what it did, nearly all of it in MacTCP.
To spend less than that, send fewer.
A fast message may arrive after a later one: where that matters, number them
and let the callback drop an older one. `examples/classic/main.c` keeps the
text it is sent and draws it after the poll in the same way.

## What PeerTalk's own code costs on a 68000

Counted on a simulated 68000 without wait states; a real SE takes up to a
quarter more. PeerTalk's share only, at 7.83 MHz: MacTCP's work comes on top and is
the larger part of a game's traffic. [testing.md](testing.md#what-peertalks-code-costs-on-a-68000)
says how these were counted.

| With eight peers connected unless it says otherwise | Cycles | ms |
|---|---:|---:|
| `PT_Poll` with nothing to do, no peers | 952 | 0.12 |
| `PT_Poll` with nothing to do, one peer | 1,078 | 0.14 |
| `PT_Poll` with nothing to do | 1,960 | 0.25 |
| `PT_Poll` that sends eight keep-alives (every 2 s when idle) | 43,874 | 5.6 |
| `PT_Poll` with one keep-alive in | 4,094 | 0.52 |
| `PT_Send`, fast, 32 bytes | 2,514 | 0.32 |
| `PT_Send`, reliable, 32 bytes | 4,874 | 0.62 |
| `PT_Send`, fast, 32 bytes to each of eight | 23,606 | 3.0 |
| a fast message in, 32 bytes, to the end of its callback | 2,110 | 0.27 |
| `PT_Poll` with one reliable message of 32 bytes in | 4,430 | 0.57 |
| `PT_Poll` with twenty reliable messages of 8 bytes in one read | 16,636 | 2.1 |
| `PT_Poll` with a hundred reliable messages of 1 byte in one read | 108,158 | 13.8 |

A game of four Macs, each sending every other one a 40-byte fast message ten
times a second and polling every tick, takes this long in PeerTalk:

| In a game of four Macs, and when one comes or goes | ms |
|---|---:|
| a second of a game: PeerTalk's share of it | 32.0 |
| its longest poll | 3.3 |
| a fast message out, 40 bytes, to one | 0.32 |
| a reliable one out | 0.62 |
| the longest join | 1.3 |
| `PT_Disconnect` | 0.55 |
| the poll that finds a peer gone silent | 5.2 |
| `PT_Shutdown` | 2.4 |

What a game should do with this:

- `PT_Init` holds an emulated Mac SE about 1 s (MacTCP's own loading, 0.25 s
  more, comes before it for the first program to use it), `PT_StartDiscovery`
  one tick or two (33 or 50 ms) and `PT_Shutdown` 0.18 s: call `PT_Init` and
  `PT_Shutdown` behind a still screen. Nothing else takes 60 ms.
- MacTCP takes far longer than PeerTalk
  ([Message rate](#message-rate-on-a-slow-mac)). Send fewer messages.
- An empty poll takes 0.72 ms on an emulated SE with nobody there, 0.8 ms with
  discovery on and about 1.1 ms on a real one, nearly all of it MacTCP's.
- If the machines need not all be linked (each talks only to a host), leave
  `PT_EnableAutoMesh` off everywhere and call `PT_Connect` for the host alone.
  Seven idle links may take about 90 ms of each second; one takes a seventh.

## Upgrading to 3.0.0

Who has to change what, in a program written for 2.0.0:

- **A program that uses an old spelling** must use the new one. `PT_PeerName`,
  `PT_PeerAddress` and `PT_LocalAddress` are now `PT_GetPeerName`,
  `PT_GetPeerAddress` and `PT_GetLocalAddress`; `PT_EnableDebugBroadcast` and
  `PT_DisableDebugBroadcast` are now `PT_StartDebugBroadcast` and
  `PT_StopDebugBroadcast`.
- **A program that dials from `PT_OnPeerDiscovered`:** it now runs once for a
  machine, until `PT_OnPeerLost`, and no longer again when a link ends or a dial
  fails. A program that dialled only from there must call
  `PT_EnableAutoMesh(ctx, 1)`, which brings back a link that was cut, or call
  `PT_Connect` again itself after a pause.
- **A program that calls `PT_Broadcast`:** it is gone. Call `PT_Send` for each
  connected peer and use each answer; the loop is in `include/peertalk.h`, after
  `PT_Send`.
- **A program that looks for `PT_ERR_NO_ROOM` after a long message** must look
  for `PT_ERR_TOO_LONG`.
- **Everybody: rebuild every program on the network.** The wire version is 3:
  2.0.0 and 3.0.0 do not see each other, and each logs the other's version.

Also changed:

- **A dropped answer is named.** GCC and clang warn where the status of
  `PT_Init`, `PT_SetAppID`, `PT_StartDiscovery`, `PT_Connect`, `PT_Send`
  or `PT_ServerOpen` is not used. Test it; a `(void)` cast does
  not quiet GCC.
- **`PT_OnPeerDiscovered` comes before `PT_OnConnected`**, also for a caller that
  nobody had heard announce.

New:

- `while (PT_Leave(ctx)) PT_Poll(ctx);` before `PT_Shutdown` sends what is
  queued and a goodbye to everybody, in place of a pause of a guessed length.
  `PT_IsClosing` says whether a link you closed is still sending.
- A muted peer of a Linux server (`peertalk_server.h`) is no longer muted once
  its link has ended.
- [`examples/hello/`](../examples/hello) is a small complete program with its own
  build file.
- **A loop that sleeps in `select`** can call `PT_Wait` instead (Linux and
  Mac OS X). It ends as soon as the network wants a `PT_Poll`.
- **On a classic Mac with System 7 or later** a `WaitNextEvent` sleep now ends
  early when bytes arrive or a link ends. Nothing to change. System 6 has no
  such wake: keep the sleep short there. With 60 ticks for 10, the first
  message after a quiet spell took 665 ms for 249 (median, emulated SE).
