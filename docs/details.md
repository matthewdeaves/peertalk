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
Only three fast datagrams can be on their way out at once: one more is dropped
(`PT_ERR_QUEUE_FULL`), so a fast `PT_Broadcast` to more than three peers may
miss some of them.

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

The message itself still costs what it did: about 15 ms of an SE to receive,
of which PeerTalk's own code is 0.27 ms. To spend less than that, send fewer.
A fast message may arrive after a later one: where that matters, number them
and let the callback drop an older one. `examples/classic/main.c` keeps the
text it is sent and draws it after the poll in the same way.

## What PeerTalk's own code costs on a 68000

PeerTalk's share only, on a 7.83 MHz 68000: MacTCP's work comes on top and is
the larger part of a game's traffic. [testing.md](testing.md#what-peertalks-code-costs-on-a-68000)
says how these were counted.

| With eight peers connected unless it says otherwise | Cycles | ms |
|---|---:|---:|
| `PT_Poll` with nothing to do, no peers | 952 | 0.12 |
| `PT_Poll` with nothing to do, one peer | 1,078 | 0.14 |
| `PT_Poll` with nothing to do | 1,960 | 0.25 |
| `PT_Poll` that sends eight keep-alives (every 2 s when idle) | 44,398 | 5.7 |
| `PT_Poll` with one keep-alive in | 4,132 | 0.53 |
| `PT_Send`, fast, 32 bytes | 2,514 | 0.32 |
| `PT_Send`, reliable, 32 bytes | 4,874 | 0.62 |
| `PT_Broadcast`, fast, 32 bytes to eight | 11,946 | 1.5 |
| a fast message in, 32 bytes, to the end of its callback | 2,110 | 0.27 |
| `PT_Poll` with one reliable message of 32 bytes in | 4,430 | 0.57 |
| `PT_Poll` with twenty reliable messages of 8 bytes in one read | 16,636 | 2.1 |
| `PT_Poll` with a hundred reliable messages of 1 byte in one read | 108,158 | 13.8 |

A game of four Macs, each sending every other one a 40-byte fast message ten
times a second and polling every tick, takes this long in PeerTalk:

| In a game of four Macs, and when one comes or goes | ms |
|---|---:|
| a second of a game: PeerTalk's share of it | 28.2 |
| its longest poll | 3.3 |
| a fast message out, 40 bytes, to one | 0.32 |
| a reliable one out | 0.62 |
| the longest join | 1.2 |
| `PT_Disconnect` | 0.56 |
| the poll that finds a peer gone silent | 5.2 |
| `PT_Shutdown` | 2.4 |

What a game should do with this:

- `PT_Init` holds a Mac SE about 1.1 s and `PT_Shutdown` 0.18 s: call them
  behind a still screen. Nothing else takes 60 ms.
- MacTCP takes far longer than PeerTalk: about 10 ms of a real SE to send a
  datagram and 15 ms to receive one. Send fewer messages.
- An empty poll takes about 1.1 ms on a real SE, nearly all of it MacTCP's.
- If the machines need not all be linked (each talks only to a host), leave
  `PT_EnableAutoMesh` off everywhere and call `PT_Connect` for the host alone.
  Seven idle links may take about 90 ms of each second; one takes a seventh.

## Upgrading to 2.0.0

The release after 1.14.1 is 2.0.0 because a call is gone, the message callback has
another shape and a full send queue no longer drops the link (below). All the
machines in a game need 2.0.0.

What a game gains:

- On an Open Transport Mac a player can quit and start again at once. Up to
  1.14.1, a program that had disconnected and then quit left its port taken, and
  the next start failed.
- The others are told that a player has left, not that the link broke: each
  linked machine is told straight, as well as by broadcast. A real Mac SE heard
  30 of 30 quits of an Open Transport Mac as left, and 30 of 30 of a MacTCP one.
  With the broadcast alone, in an earlier build, it was 0 of 10 and 2 of 10.
- PeerTalk and clog are optimised also where your project does not ask for it.
  Without, a 68000 took nearly twice as long in them.
- A busy moment no longer costs the link: a full send queue refuses the send.
- The game hears of another machine once it is really there, with its name.
- A Mac with no link free says so, and is dialled again later.
- A failed start says why, in words a player can read (`PT_ErrorString`).
- A Linux server can be several programs on one machine.

Two limits of that "left". A leave is a UDP datagram and can be lost. It also
carries nothing that says which run sent it, so one delayed past a quit and a
restart would end the new link: the latest seen arrived 0.4 s after a quit, and
the quickest a Mac was back and linked was 0.9 s. A MacTCP machine sends three
straight leaves at a time, so with more links some hear the broadcast only.

Change these names in your program:

| 1.x | 2.0.0 |
|---|---|
| `PT_StopDiscovery` | `PT_StopAnnouncing`: the same call, named for what it does |
| `PT_SendUDPBroadcast` | removed: send through a socket of your own, or with `PT_Broadcast` to reach the other players |

Every call that reads something is now named `PT_Get...`. The names 1.x had,
`PT_PeerName`, `PT_PeerAddress` and `PT_LocalAddress`, still compile: the header
turns them into `PT_GetPeerName` and so on.

### Moving from 1.x: the message callback

The callback is now told the message type. A function used for one type has to
take the new argument; one used for many no longer needs the type passed to it
as `user_data`.

Before:

```c
static void on_message(PT_Peer *peer, const void *data, size_t len,
                       void *user_data)
{
    handle((unsigned char)(long)user_data, peer, data, len);
}

PT_OnMessage(ctx, MSG_MOVE, on_message, (void *)(long)MSG_MOVE);
```

After:

```c
static void on_message(PT_Peer *peer, unsigned char type, const void *data,
                       size_t len, void *user_data)
{
    handle(type, peer, data, len);
}

PT_OnMessage(ctx, MSG_MOVE, on_message, NULL);
```

Change every message callback. One left in the old form no longer compiles:
`PT_OnMessage` reports "called object is not a function" (clang: "called object
type 'void *' is not a function"), after a warning about the pointer types. A
cast to `PT_MessageCallback` hides the fault, so do not add one.

What you keep about each machine can hang on its peer, with `PT_SetPeerData`
and `PT_GetPeerData`, in place of a table of your own searched by pointer.

New:

- `PT_SetAppID`. A program that does not call it behaves as before.
- `PT_ErrorString`, a plain sentence for any status.
- `peertalk_server.h` and the CMake target `peertalk_server` (Linux), for a
  server that is several programs on one machine, one context each. A program
  that included `pt_posix.c` to do this includes that header instead, and
  `PT_OnOtherApp` is declared there (`pt_other_app.h` is gone).
- `PT_GetPeerIP` and `PT_GetLocalIP`, the addresses as numbers.
  `PT_GetLocalIP(ctx, peer)` is this machine's address as that peer sees it.
- `PT_SetPeerData` and `PT_GetPeerData`, a pointer of the program's own on a peer.
- `PT_StartDebugBroadcast` and `PT_StopDebugBroadcast`. The old names,
  `PT_EnableDebugBroadcast` and `PT_DisableDebugBroadcast`, still work.

Results that differ:

- A send the queue has no room for returns `PT_ERR_QUEUE_FULL` and keeps the
  link (1.x dropped it). Look at what `PT_Send` and `PT_Broadcast` return: send
  again after a `PT_Poll`. A fast datagram or a broadcast there is no room for
  says the same, on every system. `PT_ERR_SEND_FAILED` now means only that the
  link is broken or there is no network.
- A dial that fails is `PT_ERR_DIAL_FAILED`, from `PT_Connect` and in
  `PT_OnError` (was `PT_ERR_SEND_FAILED`).
- On a classic Mac where `PT_Shutdown` may wait for the network, `PT_OnError`
  says so with `PT_ERR_SLOW_QUIT` at the first `PT_Poll`.
- `PT_Init` and `PT_StartDiscovery` say what stopped them: `PT_ERR_NO_MEMORY`,
  `PT_ERR_NO_NETWORK`, `PT_ERR_PORT_TAKEN` or `PT_ERR_ALREADY_RUNNING`, and
  `PT_ERR_INIT` for any other cause. A program that looked for `PT_ERR_INIT`
  alone should now look for any status but `PT_OK`.
- With no network, `PT_GetLocalAddress` is "" (POSIX gave "127.0.0.1").
- `PT_GetLocalAddress` is the address the peers see, which is not the default
  route's when that leads through a VPN.
- `PT_Connect` on a connected peer returns `PT_OK` (was
  `PT_ERR_NOT_CONNECTED`).
- A fast message over 1400 bytes is refused with `PT_ERR_NO_ROOM` (was
  `PT_ERR_SEND_FAILED`), by `PT_Broadcast` even with nobody connected.
- No peer is reported and no connection taken before `PT_StartDiscovery`.
- A dial has succeeded only once the far end is heard on the link. One that
  is taken and dropped without a word, by a full Mac for one, gives
  `PT_OnError` (`PT_ERR_NO_ROOM` if it said it is full) and no connect or
  disconnect callback, and auto-mesh dials it again after 2, 4, 8 ... 60 s.
  Against a 1.x peer `PT_OnConnected` can come up to 2 s later than before.
- A peer that dials before it is heard has its name in `PT_OnConnected`: it
  sends its name first on the link. A 1.x peer sends none, so
  `PT_OnConnected` waits for his first frame and shows "" for his name.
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
- `PT_Poll` called from inside a callback does nothing but log an error.
- A message over 4096 bytes from the other end is refused: the link is
  dropped, or for one that arrives in chunks only the message is. And
  `PT_OnMessage` ignores types 254 and 255.

Coming from 1.13 or older, read the 1.14.0 release notes too.
