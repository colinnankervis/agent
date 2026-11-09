AI agent
========

The plane host and the worker live in the agent repository. When
`agent=yes` gamed spawns `agenthost` and reaps it. That
child does not map the shared memory of a simulation and communication
pair.

`agentworker` reaches a game as a client of that game's communication
daemon. It is not a child of communication. The plane host is a child
of gamed. gamed inserts the agent
row and writes
`/home/gamed/<config_name>/agent/<agent_name>.key`, mode 0400.
The file is three lines:

    key=<64 lowercase hex digits of the raw 32 bytes>
    host=<core.hosts.address of the pair host>
    port=<published port>

`host` is `core.hosts.address` for `catalog.host_id`, the pair host.
`port` is the game's published port. The game keeps
that port across stop, failure, and a later start, so the file
stays the address the communication daemon will bind. A family
uses the same path with the family name, and login
type `PROTO_LOGIN_AGENT_FAMILY`. The worker's C layer reads that
file, connects to `host` and `port` on the LAN, sends login type
`PROTO_LOGIN_AGENT` for a script that exists once, or type
`PROTO_LOGIN_AGENT_FAMILY` for a script loaded more than once,
and then speaks the view protocol.
One worker opens one socket per slot. A family key may be
presented on many of those sockets. This repository does not
spawn the roster. The plane host does
not log in and does not open that socket. The communication
daemon is the process that reads the shared memory.

The process record lives in the agent repository. Two programs
remain there: `agenthost` and `agentworker`.

The permanent key is SHA-256 of the 32 raw bytes, stored as 64
lowercase hex characters in that game's `agent.key_hash`. The
agent is not registered in `core`. A later options file may be
`<agent_name>.conf` beside the key file. gamed does not
write that options file. gamed writes the key file.

This file is the boundary. It is not the agent design.
