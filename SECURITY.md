# Security

## Reporting a vulnerability

Please report vulnerabilities privately through GitHub's private vulnerability reporting: on the
repository page, open the *Security* tab and choose *Report a vulnerability*. Do not open a public
issue for it. There is no e-mail address for reports. If the *Report a vulnerability* button is
missing, open an issue that asks for a private contact and gives no details of the problem.

Useful in a report: the version or commit, the platform, what an attacker needs (local user,
network access, a crafted file or stream), and a way to reproduce it. A crafted `.svkt` file or a
recorded byte stream that makes the reader, the CLI or the viewer crash is a valid report.

## Supported versions

SVKT is at version 0.x. Only the latest 0.x release gets security fixes; a fix is published as a
new release, not as a patch to older ones.

## Security model

SVKT is a tracing library for use on machines and networks you control. The points below describe
what it protects and what it does not. They hold for the C++ library and the Python client alike
(both have the same defaults).

### The traced process

* With the default `Config::enable_server = true`, the traced process runs a TCP server inside the
  application (in the C++ library the thread `svkt-server`). The stream has **no authentication and no encryption**.
* The server listens on `127.0.0.1` by default (`Config::bind_address`). Listening on the network
  (`"0.0.0.0"` or one interface's address) is an explicit choice of the application. The C++
  library listens on IPv4 only; the Python client also accepts an IPv6 address (`"::"` listens on
  every IPv6 interface, and such a listener is not announced by multicast).
* Discovery: the process writes a registry file on its own machine (`enable_discovery`) and sends
  multicast announcements (`discovery_multicast`, on by default) only on the interfaces the server
  listens on, with TTL 1: with the default loopback bind on loopback only, so nothing is announced
  on the network unless the application also listens there. `discovery_multicast = false` turns
  the announcements off.
* Loopback is not private on a multi-user machine: **any local user** who can connect to the port
  can read the trace. What it carries can contain sensitive data:
  * zone names, arguments, messages and thread names;
  * the source file path and function name of every instrumentation site;
  * the process metrics of the C++ library (`sys.*` counters: memory, CPU time, I/O and more; on
    by default, `Config::metrics_interval_ms`);
  * the system information (OS, CPU, RAM, process name, pid, host name, the library version and
    whatever the application adds with `set_system_info()`);
  * a machine identifier, the clock domain id: on Windows the machine's `MachineGuid` with the
    boot time, on Linux the kernel's boot id. It is also in every announcement.

  A saved `.svkt` file carries all of this too, a Chrome JSON export the names, arguments,
  messages, counters, system information and clock domain id: check before you share one.
  Do not trace secrets, or do not run the server (`enable_server = false`) where other users must
  not see them.
* On Linux the registry directory is `/tmp/svkt-registry`. A producer that creates it makes it
  world-writable and sticky, so producers of all users can register there; a directory that
  already exists is used whoever owns it and whatever its mode (the C++ library only refuses one
  that is not a real directory). A local user who creates it first can therefore delete or replace
  other users' announcements, or keep them out. Announcement files there are readable by every
  local user and tell them the process name, pid, port, host name and clock domain id. The
  producer creates its file exclusively (`O_EXCL`), so a name planted by another user (a symbolic
  link, for example) is never written through. On Windows the registry is under the user's
  `%TEMP%`.

### What a connected peer can make the process do

A peer that connects and sends a valid stream header gets the whole retained trace (a snapshot of
all tiers) and then the live stream. The only requests it can send are:

* `Ping`: answered with `Pong` (used for clock alignment).
* `SetStreamLevel`: changes the minimum level of **its own** stream only. It does not change what
  the process records or what other consumers get.
* `Bye`: closes its connection.
* `SaveRequest`: asks the process to write a snapshot file on its own machine. Allowed by default
  from loopback peers only (`allow_remote_save = true`, `allow_remote_save_from_network = false`).
  When allowed:
  * The file goes into `Config::save_directory`. The default is `%TEMP%\svkt` on Windows and
    `<TMPDIR or /tmp>/svkt-<euid>` on POSIX, created with mode 0700 and refused unless it is a real
    directory owned by the user. A configured directory is used as it is.
  * The peer cannot choose the directory or a path. The process makes the file name from its
    process name, pid, the UTC time and the peer's tag. Of the tag only the characters
    `[A-Za-z0-9_-]` are kept (the C++ library replaces the others with `_`, the Python client
    drops them), at most 48 of them. The format is `.svkt` or Chrome JSON.
  * The file is created exclusively: an existing file is never overwritten.
  * One save at a time, at most one every 5 seconds, and none once the directory holds
    `save_max_files` (default 50) `.svkt` / `.json` files or `save_max_bytes` (default 2 GiB).
    The limits are checked before a save, so the last file can take the directory past
    `save_max_bytes`.
  * The reply tells the peer the full path of the written file.

A peer cannot change the configuration or the recording level, read or write other files, or run
code in the process. Calls the application makes itself (`svkt::save(path)`,
`svkt::export_chrome_json(path)`) write wherever the application says.

Resource use a peer can cause:

* Each connection costs a copy of the retained data while its history is sent (up to the pool
  size) and streaming work on the server thread. At most `max_consumers` (default 4) are served at
  once; one more gets `Busy`, unless a consumer has been silent for more than 5 s, which the new
  connection then replaces. A local user can therefore occupy all consumer slots.
* There is no rate limit on connections: a peer that connects again and again makes the server
  copy the retained data each time (open decision 14 in [docs/STATUS.md](docs/STATUS.md)). The
  copy competes with the application for CPU and memory bandwidth. In the C++ library,
  application threads still do not wait for it beyond the short per-chunk critical sections.
* Each allowed save copies the retained data once more and encodes it in the process, then
  writes it to the save directory until `save_max_files` / `save_max_bytes` is reached (default
  50 files / 2 GiB; a Chrome JSON file can be several times the pool size). The peer cannot delete
  the files: they stay until someone does, and on a `tmpfs` `/tmp` they cost RAM. Lower the limits
  or set `allow_remote_save = false` where that matters.

### Remote access

The intended way to a producer on another machine is an SSH tunnel to its loopback port
([docs/USER_GUIDE.md](docs/USER_GUIDE.md#remote-access), "Remote access"): SSH does the authentication and the encryption, and the producer keeps
its loopback default. To the producer a tunnelled consumer is a loopback peer, so
`allow_remote_save` applies to it.

The tunnel's local end listens on `127.0.0.1` of the consumer machine (a free local port) for as
long as the tunnel runs, and it does not authenticate who connects to it. Every local user of the
consumer machine can use it in that time to read the trace and, with `allow_remote_save`, to
request saves. The same holds for a tunnel set up by hand with `ssh -L`. On a shared consumer
machine, set `allow_remote_save = false` in the producer or do not tunnel from there.

The consumer side (`svkt` CLI, viewer) runs the system's `ssh` client for `ssh://` addresses,
`svkt discover --ssh` and the viewer's remote hosts:

* The host names are the ones the user typed or picked from the viewer's remembered list. User and
  host may contain only letters, digits, `.`, `_` and `-` and must not start with `-`, so they
  cannot be taken as ssh options.
* `ssh` runs with `BatchMode=yes` (it never asks for a password or for an unknown host key) and
  `ControlPath=none`. Accept a host's key once in a terminal first.
* A listing runs a fixed command on the remote machine (a `sh` loop with `od`, or PowerShell) that
  prints its registry directory. Nothing is installed there.
* `SVKT_SSH_COMMAND` (environment) replaces the `ssh` command and its arguments. Whoever can set
  the environment of the CLI or the viewer chooses what they run.

Without SSH, a producer that binds a network address can be read by everybody on that network,
and a multicast announcement can be sent by any host on the local network segment. Use that only
on a network where everybody may read the trace.

### Consumers: untrusted input

The reader library, the CLI and the viewer treat everything they receive as untrusted: streams
from producers, `.svkt` files, multicast announcements, files in the shared registry directory and
the output of an ssh listing.

* The reader must not crash on malformed or truncated input. Its tests feed it corrupted and
  truncated data; a crash is a bug (see "Reporting" above).
* The CLI replaces control characters in producer-supplied text (names, messages, system
  information, error text) before printing it, so a stream or file cannot send escape sequences to
  the terminal. JSON and Chrome export output is escaped as JSON instead.
* Registry files and listings are size-limited when read (4 KiB per announcement).
* A hostile producer can still send a large amount of valid data. `svkt capture` bounds its
  receive queue (`--queue-mb`, default 256 MiB) and the viewer has a memory budget, but neither
  is a defence against a determined attacker.
* Any local user can add a registry file that names any live pid and any port (the reader checks
  only the file name, the contents and that the pid is alive), or take a port of the default range
  (47474 and up) before the real producer, which then moves to the next one. A local entry in the
  list, or `127.0.0.1:<port>`, is therefore no proof of whose process it is.
* A spoofed multicast announcement can make a producer appear in the viewer's list; connecting to
  it connects to the address the announcement came from and the port it names. An announcement that
  carries the consumer machine's own clock domain id is listed as local, still with the address it
  came from.
