# When machines do not see each other

## First, turn the log on

PeerTalk says what is wrong through [clog](https://github.com/matthewdeaves/clog).
Nothing is written until your application has called `clog_init`, so call it
before `PT_Init`:

```c
clog_set_file("MyApp Log");          /* optional, and before clog_init */
clog_init("MyApp", CLOG_LVL_INFO);
```

On Mac OS X and Linux the log goes to stderr unless a file is named. On a
classic Mac it goes to a file, named after `clog_init`'s first argument unless
you name one.

## The network

- **Same subnet.** Machines find each other by UDP broadcast, which routers do
  not pass on. They must be on the same network, with addresses such as
  `x.y.z.1` and `x.y.z.2` for a usual home netmask. Guest Wi-Fi often stops
  devices from talking to each other at all.
- **Ports.** Allow these in, on every machine with a firewall:

| Port | Protocol | Used for |
|---|---|---|
| 7353 | UDP | finding peers |
| 7354 | TCP | connections and reliable messages |
| 7355 | UDP | fast messages |
| 7356 | UDP | debug broadcast, only if you turn it on |

- **Found but never connected** usually means TCP port 7354 is blocked on one
  side, or that neither program called `PT_EnableAutoMesh` or `PT_Connect`.
  `Too many machines: no room for another` means one side has all its links
  taken: a classic Mac links at most 8.
- **Classic Mac.** TCP/IP must be set up and working: MacTCP, or Open Transport
  TCP/IP, with an address on the same network.

## What a healthy start logs

At level INFO, with a second program on the network, these come in this order
(other lines come between them):

```
PeerTalk initialized: name='Anna', max_peers=32
Discovery started
Discovered peer: Ben
TCP connected to Ben
```

The machine that is called logs `Incoming TCP connection from ... accepted`
in place of the last line. A classic Mac logs up to `max_peers=15`, the
machines it can know of, which is more than it can link. Where the log stops
says where to look.

## `PT_Init` or `PT_StartDiscovery` fails

The status says which kind of fault it is, `PT_ErrorString(status)` puts it in
a sentence for the user, and the log has the detail:

| Status | What it means | What to do |
|---|---|---|
| `PT_ERR_NO_MEMORY` | not enough memory | give the program more, or close others |
| `PT_ERR_NO_NETWORK` | classic Mac: no network driver, or no address | look at the TCP/IP control panel |
| `PT_ERR_PORT_TAKEN` | another program has one of the ports | quit the other copy |
| `PT_ERR_ALREADY_RUNNING` | a second `PT_Init` | `PT_Shutdown` the first |
| `PT_ERR_INVALID_ARG` | the name is over 31 bytes, or the identity over 15 | shorten it (bytes, so fewer letters with accents) |
| `PT_ERR_INIT` | anything else | read the log |

On Mac OS X and Linux the log gives the port and the system's reason:

```
Cannot open TCP port 7354: Address already in use (is another PeerTalk program running?)
```

Only one program on a machine can use PeerTalk at a time, so look for a copy
still running. If it is `PT_StartDiscovery` that fails, keep calling `PT_Poll`:
it asks for the port again every 5 s, and `PT_IsListening` turns 1 when it has
it. Or call `PT_Shutdown`: left alone, the program goes on announcing itself.

`PT_OK` from `PT_StartDiscovery` does not mean the network is there. While an
announcement cannot be sent the log says `Could not announce`, at most once a
minute.

## Versions

Build every machine's program with the same PeerTalk release. A machine with
another wire version is ignored, and the log says so, at most once a minute:

```
Ignoring <address>: its wire version is 2, ours is 3; build every peer with the same PeerTalk release
```

## Program identities

Two machines with the right network, ports and versions still never meet if
their identities differ (`PT_SetAppID` in `include/peertalk.h`). The log says
so, once for each machine:

```
Ignoring <address>: it runs another program (its identity is "chess1", ours is ""; see PT_SetAppID)
```

## Connections that drop

Call `PT_Poll` on every pass of the main loop: a machine that stops is dropped
by the others. Long work, a modal dialog or a held mouse button on a classic
Mac can all stop it for long enough.
