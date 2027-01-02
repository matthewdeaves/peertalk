# PeerTalk Architecture

> First drawn by the `/architecture` skill and edited by hand since: when the
> code changes, change this with it.

## System Context

```mermaid
graph TB
    Dev["App Developer<br/><i>Games and chat apps</i>"]
    SDK["<b>PeerTalk SDK</b><br/>LAN peer-to-peer networking<br/>C89, one public header"]
    LAN["LAN<br/><i>Ethernet</i>"]
    Clog["clog<br/><i>Logging library</i>"]

    Dev -->|"links against"| SDK
    SDK -->|"UDP :7353 :7355 :7356<br/>TCP :7354"| LAN
    SDK -.->|"internal"| Clog

    style SDK fill:#1168bd,stroke:#0b4884,color:#fff
    style Dev fill:#08427b,stroke:#052e56,color:#fff
    style LAN fill:#999,stroke:#666,color:#fff
    style Clog fill:#999,stroke:#666,color:#fff
```

## Containers

```mermaid
graph TB
    Dev["App Developer"]

    subgraph SDK ["PeerTalk SDK"]
        API["<b>peertalk.h</b><br/><i>C89</i>"]
        Core["<b>Core Layer</b><br/>Discovery, messaging, memory, debug<br/><i>C89</i>"]
        POSIX["<b>POSIX Backend</b><br/>BSD sockets + select()<br/><i>C89</i>"]
        MacTCP["<b>MacTCP Backend</b><br/>Async PBs + ASR flags<br/><i>C89</i>"]
        OT["<b>OT Backend</b><br/>Endpoints + notifiers<br/><i>C89</i>"]
    end

    Dev --> API
    API --> Core
    Core --> POSIX
    Core --> MacTCP
    Core --> OT

    style Dev fill:#08427b,stroke:#052e56,color:#fff
    style API fill:#1168bd,stroke:#0b4884,color:#fff
    style Core fill:#1168bd,stroke:#0b4884,color:#fff
    style POSIX fill:#1168bd,stroke:#0b4884,color:#fff
    style MacTCP fill:#1168bd,stroke:#0b4884,color:#fff
    style OT fill:#1168bd,stroke:#0b4884,color:#fff
```

## Core Components

```mermaid
graph LR
    subgraph Core ["Core Layer"]
        ptcore["<b>pt_core.c</b><br/><i>Lifecycle, peers, callbacks, debug</i>"]
        disc["<b>pt_discovery.c</b><br/><i>UDP broadcast discovery</i>"]
        msg["<b>pt_messaging.c</b><br/><i>Framing, chunking, routing</i>"]
        mem["<b>pt_memory.c</b><br/><i>Single-block allocator</i>"]
        link["<b>pt_link.c</b><br/><i>Life of a stream or endpoint (Mac backends)</i>"]
        internal["<b>pt_internal.h</b><br/><i>Types, constants, vtable</i>"]
    end

    ptcore --> disc
    ptcore --> msg
    ptcore --> mem
    disc --> internal
    msg --> internal
    link --> internal

    style ptcore fill:#438dd5,stroke:#2e6295,color:#fff
    style disc fill:#438dd5,stroke:#2e6295,color:#fff
    style msg fill:#438dd5,stroke:#2e6295,color:#fff
    style mem fill:#438dd5,stroke:#2e6295,color:#fff
    style link fill:#438dd5,stroke:#2e6295,color:#fff
    style internal fill:#438dd5,stroke:#2e6295,color:#fff
```

## Platform Backends

Besides moving bytes, each platform supplies the heap, buffer sizing and
clock: `pt_posix.c`, and `mac/pt_mac_system.c` shared by MacTCP and Open
Transport. The core's code has no platform branches (`tools/check-layers.sh` checks its
`.c` files); `pt_internal.h` has them for what each platform keeps in a peer.

A TCP stream or endpoint has one life on both Mac transports, and `pt_link.c`
owns it: free, listening, dialing, accepting, open, parting (closing with no
owner) and broken. Only `pt_link_to` changes the state, from one table of
allowed moves, and each classic test fails on any other. POSIX keeps no pool:
a live link is the peer's socket, a parting one its place in `closing[]`.

```mermaid
graph TB
    subgraph POSIX ["POSIX"]
        p1["Sockets<br/><i>UDP :7353/:7355, TCP :7354</i>"]
        p2["select() loop<br/><i>Non-blocking poll</i>"]
        p3["Connections<br/><i>Connect/accept per peer</i>"]
    end

    subgraph MacTCP ["MacTCP"]
        m1["TCP Streams<br/><i>9 async: 8 links and a listener<br/>two sends in flight</i>"]
        m2["ASR Callbacks<br/><i>Interrupt-safe flags</i>"]
        m3["UDP Streams<br/><i>Async read + return</i>"]
    end

    subgraph OT ["Open Transport"]
        o1["TCP Endpoints<br/><i>links + 1 (9 at most) + tilisten</i>"]
        o2["Notifiers<br/><i>OTAtomic* flags</i>"]
        o3["UDP Endpoints<br/><i>OTRcvUData drain</i>"]
    end

    style p1 fill:#438dd5,stroke:#2e6295,color:#fff
    style p2 fill:#438dd5,stroke:#2e6295,color:#fff
    style p3 fill:#438dd5,stroke:#2e6295,color:#fff
    style m1 fill:#438dd5,stroke:#2e6295,color:#fff
    style m2 fill:#438dd5,stroke:#2e6295,color:#fff
    style m3 fill:#438dd5,stroke:#2e6295,color:#fff
    style o1 fill:#438dd5,stroke:#2e6295,color:#fff
    style o2 fill:#438dd5,stroke:#2e6295,color:#fff
    style o3 fill:#438dd5,stroke:#2e6295,color:#fff
```

## Deployment

```mermaid
graph LR
    subgraph macse ["Mac SE — 68000 8MHz, 4MB"]
        macse_app["68k MacTCP build"]
    end

    subgraph p6200 ["Performa 6200 — PPC 603, 40MB"]
        p6200_app["PPC MacTCP build"]
    end

    subgraph p6400 ["Performa 6400 — PPC 603e, 48MB"]
        p6400_app["PPC OT build"]
    end

    subgraph linux ["Linux — x86_64"]
        linux_app["POSIX build"]
    end

    macse_app <-->|"Ethernet"| linux_app
    p6200_app <-->|"Ethernet"| linux_app
    p6400_app <-->|"Ethernet"| linux_app
    macse_app <-->|"Ethernet"| p6400_app
    p6200_app <-->|"Ethernet"| p6400_app
    macse_app <-->|"Ethernet"| p6200_app

    style macse_app fill:#438dd5,stroke:#2e6295,color:#fff
    style p6200_app fill:#438dd5,stroke:#2e6295,color:#fff
    style p6400_app fill:#438dd5,stroke:#2e6295,color:#fff
    style linux_app fill:#438dd5,stroke:#2e6295,color:#fff
```

## Wire Protocol

```mermaid
graph LR
    subgraph wire ["Wire Protocol v3"]
        disc["<b>Discovery</b><br/>UDP :7353<br/><i>7B hdr + name (and app identity), every 2s</i>"]
        tcp["<b>TCP Frame</b><br/>TCP :7354<br/><i>4B hdr + payload</i>"]
        chunk["<b>TCP Chunk</b><br/>TCP :7354<br/><i>8B hdr + seq/total</i>"]
        udp["<b>UDP Fast</b><br/>UDP :7355<br/><i>3B hdr, max 1400B</i>"]
    end

    disc -->|"then connect"| tcp
    tcp -->|"if large"| chunk

    style disc fill:#438dd5,stroke:#2e6295,color:#fff
    style tcp fill:#438dd5,stroke:#2e6295,color:#fff
    style chunk fill:#438dd5,stroke:#2e6295,color:#fff
    style udp fill:#438dd5,stroke:#2e6295,color:#fff
```

The sixth byte of the discovery header, after the magic and the version, is a flag: announce, leave, or full. The seventh is the sender's run number. **Full** is an ordinary announcement, broadcast as a call is refused for want of a link, just before the close; a dial that fails after it reads `PT_ERR_NO_ROOM`. It is one datagram: lost or late, the dial fails like any other (`PT_ERR_DIAL_FAILED`).

The **run number** is one byte, never 0, taken from the clock at `PT_Init`. A leave is obeyed only if it carries the number of the run last heard announcing from that address, so a leave that the network held up does not end the link of a program that has since started again. A caller nobody has heard announce has no number, and any leave from its address ends it. Two runs can share a number (one in 255); a late leave is then obeyed.

## Discovery and Connection Sequence

```mermaid
sequenceDiagram
    participant A as Peer A (lower IP)
    participant LAN as LAN :7353
    participant B as Peer B (higher IP)

    Note over A,B: Discovery Phase (every 2s)
    A->>LAN: UDP broadcast (PTLK + v3 + "PeerA")
    LAN->>B: Discovery packet
    B->>B: Create peer record, fire on_discovered
    B->>LAN: UDP broadcast (PTLK + v3 + "PeerB")
    LAN->>A: Discovery packet
    A->>A: Create peer record, fire on_discovered

    Note over A,B: Both apps call PT_Connect
    A->>B: TCP SYN to :7354
    B->>A: TCP SYN to :7354

    Note over A,B: Tiebreaker (lower IP wins as initiator)
    B->>B: local_ip > peer_ip → cancel outgoing
    B->>B: Accept incoming from A
    A->>A: Outgoing completes

    A->>B: hello (the dialler's name)
    B->>B: PT_OnConnected fires
    B->>A: keep-alive, at once
    A->>A: PT_OnConnected fires
```

The dialler tells its application only once it has heard the far end. A link that ends before that is a failed dial, and auto-mesh waits 2, 4, 8 ... 60 s before the next to that peer.

### Automatic full-mesh (`PT_EnableAutoMesh`)

The sequence above is the primitive: the app decides when to `PT_Connect`, and
the tiebreaker resolves a simultaneous dial. A full-mesh app (every peer
connected to every other) does not want to manage that by hand. Calling
`PT_EnableAutoMesh(ctx, 1)` once makes PeerTalk maintain the mesh itself: each
`PT_Poll`, a throttled sweep (`pt_mesh_dial_sweep`, 2 s retry interval) dials
every discovered peer this node is the designated initiator for — the one with
the lower IP (`PT_ShouldInitiate`, `local_ip < peer_ip`). Each pair is
therefore dialed from **one side** at first, so two peers do not normally dial
each other at once (the tiebreaker above settles it when they do), and a
dropped link is re-dialed automatically, so the mesh self-heals. If no link
has come after 10 s, the higher IP dials too (the lower one may be unable to
reach it), and a dial that has been pending for 4 s then gives way to the
incoming one.
In that case an app may see `PT_OnError` for a dial it did not ask for, and, if
both dials get through, a link reported `PT_OnDisconnected`
(`PT_DISCONNECT_ERROR`) and at once `PT_OnConnected` again for the same peer;
what was queued on the first link is lost. It is opt-in and composes with
the primitive — an app wanting a star/host topology leaves it off and calls
`PT_Connect` itself. This is the topology layer any full-mesh LAN app needs:
the SDK owns *who is connected to whom*; the app owns *when to act and who is
who*.

## Message Send/Receive Sequence

```mermaid
sequenceDiagram
    participant App as App
    participant Core as PT_Send
    participant Plat as Platform
    participant Net as Network
    participant RPlat as Remote Platform
    participant RCore as Remote Core
    participant RApp as Remote App

    App->>Core: PT_Send(ctx, peer, type, data, len)
    Core->>Core: Check message_types[type]

    alt PT_RELIABLE (TCP)
        alt len <= send_buf - 4
            Core->>Core: Build 4B header
            Core->>Plat: tcp_send (single frame)
        else len > send_buf (chunked)
            loop Each chunk
                Core->>Core: Build 8B chunk header (seq/total)
                Core->>Plat: tcp_send (chunk frame)
            end
        end
        Plat->>Net: TCP :7354
    else PT_FAST (UDP)
        Core->>Core: Build 3B header
        Core->>Plat: udp_send
        Plat->>Net: UDP :7355
    end

    Net->>RPlat: Data arrives
    RPlat->>RCore: process_tcp_data / process_udp_data
    RCore->>RCore: Parse header, reassemble if chunked
    RCore->>RApp: on_message callback
```

## Init Memory Layout

```mermaid
graph LR
    subgraph block ["Single Allocation Block"]
        pa["Peers Array<br/><i>N x sizeof(Peer)</i>"]
        subgraph peer0 ["Per-Peer Buffers (x N)"]
            tr["tcp_recv<br/><i>4,100 - 8,192</i>"]
            ts["tcp_send (MacTCP only)<br/><i>1,024 - 4,096</i>"]
            rb["reassembly<br/><i>4,096</i>"]
            tq["send queue<br/><i>5,632 - 74,752</i>"]
        end
    end

    pa --> peer0

    style pa fill:#1168bd,stroke:#0b4884,color:#fff
    style tr fill:#438dd5,stroke:#2e6295,color:#fff
    style ts fill:#438dd5,stroke:#2e6295,color:#fff
    style rb fill:#438dd5,stroke:#2e6295,color:#fff
    style tq fill:#438dd5,stroke:#2e6295,color:#fff
```

**Sizing**: On Classic Mac, `FreeMem() x 75%` determines the budget. Buffer sizes scale with available memory (3 tiers; the figures for each are in [docs/details.md](docs/details.md#memory-on-classic-mac)). On Classic Mac at most 8 links (8 players and a server; `-DPT_MAC_MAX_PEERS=7` builds with fewer and saves one link's memory for each) and 15 known peers, each a record of under 200 bytes; a link takes its buffers from the pool when it is made. Each link has a send queue (the backlog, plus 1/8, plus 1 KB) holding reliable frames until the transport accepts them; a message it has no room for is refused (`PT_ERR_QUEUE_FULL`) and the link is kept. Zero malloc after init.

## Chunking and Reassembly Sequence

```mermaid
sequenceDiagram
    participant S as Sender
    participant N as TCP :7354
    participant R as Receiver

    Note over S: Message too large for send buffer
    S->>S: total = ceil(len / max_chunk_payload)

    S->>N: Chunk [seq=0, total=4] + payload
    N->>R: Frame arrives
    R->>R: seq=0: init reassembly, record stride

    S->>N: Chunk [seq=1, total=4] + payload
    N->>R: Frame arrives
    R->>R: Copy to buf[1 x stride]

    S->>N: Chunk [seq=2, total=4] + payload
    N->>R: Frame arrives
    R->>R: Copy to buf[2 x stride]

    S->>N: Chunk [seq=3, total=4] + payload (last, may be smaller)
    N->>R: Frame arrives
    R->>R: received == total → deliver to callback

    Note over R: A partial message is dropped with its connection,<br/>or alone (link kept) on a chunk out of sequence or too large
```

## Poll Cycle

```mermaid
graph TB
    poll["<b>PT_Poll(ctx)</b>"]
    time["Update current_time"]
    disc{"Discovery<br/>timer expired?"}
    bcast["Broadcast UDP :7353<br/>(every 2s)"]
    plat["<b>Platform next_event()</b><br/>Check sockets/streams/endpoints"]
    events["Process events:<br/>discovery_receive<br/>process_tcp_data<br/>process_udp_data<br/>handle_disconnect"]
    sec{"New second<br/>since the last look?"}
    dt{"Discovery<br/>timeout? (15s)"}
    dtact["Fire PT_OnPeerLost"]
    ct{"Connect<br/>timeout? (15s)"}
    ctact["Abort, fire error"]
    tt{"TCP inactive?<br/>(8s)"}
    ttact["Disconnect (TIMEOUT)"]
    done["Return"]

    poll --> time --> disc
    disc -->|yes| bcast --> plat
    disc -->|no| plat
    plat --> events --> sec
    sec -->|yes| dt
    sec -->|no| done
    dt -->|yes| dtact --> ct
    dt -->|no| ct
    ct -->|yes| ctact --> tt
    ct -->|no| tt
    tt -->|yes| ttact --> done
    tt -->|no| done

    style poll fill:#1168bd,stroke:#0b4884,color:#fff
    style plat fill:#1168bd,stroke:#0b4884,color:#fff
    style events fill:#438dd5,stroke:#2e6295,color:#fff
    style done fill:#1168bd,stroke:#0b4884,color:#fff
```

## Which program is it (PT_SetAppID)

Every PeerTalk program uses the same ports, so without this two different games on one network join each other. The identity travels only in the discovery announcement:

| | Bytes after the 7-byte header |
|---|---|
| No identity | name, NUL |
| With identity | NUL, identity, NUL, name, NUL |

- **Why the empty string first.** A name is never empty, so a first byte of NUL says that an identity follows.
- **Another identity** (or none, to a program that has one) is treated as that address having left, and the address is remembered (16 of them) so that a connection from it is refused.
- **Nothing on TCP.** Saying the identity on the connection would mean holding every link back until it had spoken, on all three backends, to cover only a program that started within the last 2 s and is dialled by one with stale news of its address. That case is described in the header.
- **A string, set by its own call**, rather than a new argument to `PT_Init`: existing programs compile as they are. A version, if wanted, is part of the string.

## Trust boundary and sender identity

PeerTalk is a transport for many kinds of application, so it deliberately knows nothing about what a message means. The split is:

| PeerTalk guarantees | The application is responsible for |
|---|---|
| Every `PT_MessageCallback` receives the `PT_Peer *` the message arrived from. TCP messages are attributed by the connection; UDP messages by the source IP of a currently connected peer (`pt_messaging_process_udp_data`), and datagrams from unknown or unconnected addresses are dropped. | Whether the sender is allowed to say what the payload says: which player, piece or user it names, who may start a game, who is the authority. |
| Framing, length and type are validated before a callback runs (`payload_len` against the datagram, reassembly bounds). | Validating the payload contents: lengths of its own structs, indices, ranges. |
| A stable peer rank (`PT_GetPeerRank`), the same on every machine, regardless of CPU byte order. | Turning peers into application identities (player slots, seats, nicknames) and deciding what happens when ranks change as peers come and go. |

Non-goals, on purpose: authentication, encryption and anti-spoofing. UDP attribution by source IP stops accidents and casual mischief on a trusted LAN, not a determined spoofer, and two hosts behind one NAT address look like one peer. These are out of scope for the target machines and for the three reference applications (Constitution I, IV, IX).

If an application needs to reject a peer that claims another peer's identity, that check lives in the application's message handlers, using the `peer` argument it is already given. FuseBots does this in its rules: a machine may speak only for the slots it owns, and senders are matched by peer address. A change here is justified only if at least two of the reference apps need the same generic help, and then it should stay generic (for example, a way to get a peer from a message), never an application concept.

**Never oneself.** No peer is made at an address that is no machine's (0.0.0.0, 127/8, multicast, a broadcast address) or one of this host's own, from any interface, whether from an announcement or a call (`pt_ip_may_be_peer`). Nothing is announced while the host has no address: Open Transport can be up before TCP/IP has one, and an announcement sent then comes back from 0.0.0.0.

## Known issues

- **Shutdown ordering.** `PT_Shutdown` broadcasts a UDP leave and closes TCP abruptly. A partner normally reports the leave as `PT_QUIT`, whether its link then ends by reset, abort or close: every backend reads UDP before the connections, and MacTCP and Open Transport act only on an end seen before that read. The MacTCP backend waits, 6 ticks at most, for that datagram to be sent before it resets the streams. The leave is one datagram; if it is lost the end is reported as `PT_DISCONNECT_ERROR`. It releases the connection on hearing the leave, so TCP data it has not yet read is lost. An app whose last messages must arrive calls `PT_DisconnectAll` and keeps polling before `PT_Shutdown`.
- **Closing.** `PT_Disconnect` closes in the background on every backend: the stream, endpoint or socket is kept until the queued bytes and goodbye are sent and, on MacTCP and Open Transport, the peer has closed too (TCPClose, `OTSndOrderlyDisconnect`), for at most 8 s. Then it is reset. A new link with the same peer takes the queue over and ends the old one sooner (`PT_Connect` waits for it first), as does a shortage of slots on the Mac; Open Transport endpoints without orderly release are reset at once. A reset can cost the peer data it has not yet read.
- **Discovery stopped on both sides.** After `PT_StopAnnouncing` on both ends, a link cut for more than 15 s does not come back: neither side announces, so the peer records expire. It returns when one of them calls `PT_StartDiscovery` again.
- **Cross builds and hardware.** What has and has not been run on real Macs is
  listed in [docs/testing.md](docs/testing.md).

## Asked for, not built

Bytes of the application's own in the announcement, so that a program can show
what a machine offers before connecting to it (`PT_SetNotice`): it took about
650 bytes of 68000 code, and the code budget does not have them. It can come
later without a new wire version, because a receiver reads an announcement as
far as the name and ignores what follows.

Small messages put into one datagram: PeerTalk would have to hold every message
back until the next `PT_Poll`, and a program can put them into one message
itself. One broadcast datagram for a message to everybody: it reaches machines that are
not linked, and each pays to throw it away. Only the newest of a type: PeerTalk
would need room for one of each type from each peer, and a number in the
message does it for the program. A lasting name of a machine, or a word that it
will be busy: a program can send either as a message once linked.

A call that sends to everybody (2.0.0 had `PT_Broadcast`): none of the programs
built on PeerTalk called it. Each keeps, for each peer, what was refused and
sends it later, and that is a loop of `PT_Send` with each answer used.
The loop builds the same datagram once for each peer, about 1.5 ms more for a
round of eight on an SE: if a game of eight ever shows that in its picture rate,
here is the place.

Auto-mesh for one peer (`PT_WantPeer`) and the round trip time to a peer
(`PT_PeerDelay`): no program calls either yet. The keep-alive keeps six zero
bytes, which is room for the stamps a round trip would take.

## Layering

`peertalk.h` exposes no clog type or macro. The core includes no MacTCP, Open Transport or socket header. Backends move bytes and report events; they build no discovery packets and set no message policy. They do hand received datagrams and accepted connections to the core's `pt_discovery_receive`, `pt_messaging_process_udp_data` and `pt_handle_incoming_connection`. `tools/check-layers.sh` checks this from the includes and call names. The `health` target of `CMakeLists.txt` (also a stage of `tools/static-analysis.sh`) keeps functions within complexity, length and parameter limits and fails on dead or duplicated code.
