# Connection recovery and failure modes

An inlet keeps a TCP connection to one outlet. That connection can break: the sending program
crashes and restarts, a cable is pulled, a laptop changes networks. liblsl can often repair the
connection on its own. This page explains how that works (part 1) and lists the failure modes
that remain, with what to do about each (part 2).

For general firewall and network troubleshooting, see the main LSL documentation:
{doc}`lsl:info/network-connectivity`. For how streams are found, see
[stream discovery](discovery.md). For the TCP data connection itself, see
[data transport](streamfeed.md). Settings named below are described in
[configuration](../guide/configuration.md).

## Part 1: how inlet recovery works

### Terms

- **UID**: a random ID that an outlet gets when it is created. A restarted outlet gets a new UID,
  even if it has the same name and source ID. See `src/tcp_server.cpp` (constructor, `reset_uid`).
- **source_id**: an optional ID that the application sets on its `stream_info`. It should
  identify the data source (for example a device serial number) and stay the same across
  restarts.
- **Recovery**: finding the stream again on the network and reconnecting to its (possibly new)
  address and ports.
- **Lost**: the inlet has given up. Every later call fails with `lost_error`.

All of the logic lives in `src/inlet_connection.cpp`. The data, metadata and clock receivers of
an inlet (`src/data_receiver.cpp`, `src/info_receiver.cpp`, `src/time_receiver.cpp`) share one
`inlet_connection`.

### When recovery is enabled

The constructor of `inlet_connection` decides this once:

| How the inlet was created | Recovery |
|---|---|
| From a resolved `stream_info`, `recover=true`, non-empty source_id | Enabled |
| From a resolved `stream_info`, `recover=true`, empty source_id | Disabled, with the warning *"can't be recovered automatically if its provider crashes because it doesn't have a unique source ID"* |
| From a resolved `stream_info`, `recover=false` | Disabled |
| From a hand-made `stream_info` (no address) | Always enabled, whatever `recover` says |

### How an inlet notices a broken connection

There are two paths.

1. **An error on the connection.** The data thread (`data_receiver::data_thread`) and the
   metadata thread (`info_receiver::info_thread`) call `try_recover_from_error` when:
   - the socket reports an error (connection refused, reset or closed, or timed out because the
     other side stopped answering TCP keep-alive probes; these are off by default, see
     `TCPKeepAliveIdle` in the configuration);
   - the outlet answers the handshake with `404`, which means the address no longer serves the
     UID the inlet asked for (logged as *"likely outdated"*);
   - the UID in the handshake reply does not match;
   - parsing or format checks fail (logged as *"Stream transmission broke off ... re-connecting"*).

   After each attempt the data thread waits 500 ms before it connects again. `close_stream()`
   interrupts this wait.

2. **The watchdog.** A connection can also go quiet without any error. If recovery is enabled,
   `inlet_connection::engage` starts a watchdog thread (`watchdog_thread`). Every
   `WatchdogCheckInterval` seconds (default 15) it checks two things: is any receive thread of
   this inlet running, and has no data arrived for more than `WatchdogTimeThreshold` seconds
   (default 15)? If both are true it calls `try_recover`. The data thread refreshes the receive
   time for every sample on streams up to 16 Hz, and for every 16th sample on faster streams.

   If the stream's current UID is still found on the network, `try_recover` keeps the endpoint.
   What happens next depends on the stream's nominal rate (`reconnect_if_stalled`):
   - **Irregular rate** (for example a marker stream): nothing changes, because silence is
     normal. On a sparse marker stream the watchdog just sends a discovery query every 15 to 30
     seconds.
   - **Regular rate**: the outlet is still running, so a regular stream that stays silent means
     the data connection probably died without an error (see failure mode 4). If no data has
     arrived by the time the resolve finishes, the watchdog logs *"No data from stream '...' for
     over ... s although it is still online; the connection is probably dead, reconnecting..."*
     and closes the data connection. The data thread then reconnects to the same address. For
     streams slower than 10 samples per `WatchdogTimeThreshold`, the silence must also last at
     least 10 sample intervals, and the log message names the threshold that was applied.

     The watchdog can't tell a dead connection from an outlet that is merely paused (a device
     app that creates its outlet before it starts acquiring, an unplugged device whose outlet
     stays up). So it reconnects **once per silence episode**: after a stall reconnect it waits
     until a sample has arrived (or `open_stream()` starts a new transmission) before it
     reconnects again. A paused outlet therefore costs one reconnect, about
     `WatchdogTimeThreshold` + 1 s into the pause, and after that only the usual discovery
     query on every check. Samples pushed while that reconnect is in progress (about 1.5 s) go to
     the old connection and are lost; samples pushed later arrive as normal. If the network is
     still down when the data thread reconnects, the connection attempt fails through the normal
     error path.

### What `try_recover` does

1. It takes the inlet's recovery lock, so only one recovery runs per inlet at a time.
2. It builds a query from the original `stream_info`: `channel_count` and `channel_format`
   always, plus `name`, `type` and `source_id` when they are not empty. The query does **not**
   include the host name, session ID or sampling rate. Recovery can therefore move the inlet to a
   matching stream on another computer.
3. It runs a one-shot resolve (`resolver_impl::resolve_oneshot`) that needs at least one result,
   has **no timeout**, and collects replies for at least 1 s. It blocks until a matching stream
   appears or the resolve is cancelled.
4. It compares the results with the current UID:
   - **Current UID found**: the outlet is still there. The endpoint stays the same. The watchdog
     may still reconnect a silent regular-rate stream (see above).
   - **Exactly one other match**: the inlet adopts its address and ports, cancels all open
     connections of this inlet (so blocked reads wake up), and calls the recovery callbacks. The
     data thread then reconnects to the new address.
   - **Several matches**: liblsl will not guess. It logs *"Found multiple streams with name='...'
     and source_id='...'. Cannot recover unless all but one are closed."* and tries again, with
     at least 5 s per attempt, forever.
5. Unexpected errors are logged as *"A recovery attempt encountered an unexpected error"*. The
   inlet is not marked lost; the next connection error or watchdog tick tries again.

When the data thread starts a recovery, it passes its close flag. `close_stream()` (and inlet
destruction) can then interrupt both the wait for the recovery lock and the resolve.

```mermaid
stateDiagram-v2
    [*] --> Connected
    Connected --> Broken: connection error
    Connected --> Check: watchdog finds no recent data
    Broken --> Lost: recovery disabled
    Broken --> Check: recovery enabled
    Check --> Resolving: try_recover
    Resolving --> Resolving: no match yet (no timeout)
    Resolving --> Connected: current UID still present
    Resolving --> Reconnect: current UID present, regular-rate stream still silent (once per silence)
    Resolving --> Resolving: several matches (warn, retry)
    Resolving --> Reconnect: exactly one new match
    Reconnect --> Connected: reconnect (new or same endpoint)
    Lost --> [*]: lost_error on every call
```

### What `lost_error` means

`lost_error` means this inlet is finished. It is raised only when recovery is disabled and a
connection error happens: `try_recover_from_error` sets the lost flag, wakes all waiting calls,
and throws. After that, `pull_sample`, `pull_chunk`, `open_stream`, `info` and
`time_correction` all fail with `lost_error`. To continue, resolve the stream again and create a
new inlet.

An inlet with recovery enabled never raises `lost_error`. While it recovers, `pull_sample`
simply returns no sample when its timeout expires.

### What `recover=false` does

- No watchdog thread is started.
- The first connection error makes the inlet lost.
- A connection that dies without an error is not detected (see failure mode 4 below).

Use it when your application wants to handle a lost source itself, for example by asking the
user which stream to use next.

### Inlets from a hand-made `stream_info`

You can create an inlet from a `stream_info` that you built yourself instead of one returned by
a resolver. It must have at least one of name, type or source_id, a non-zero channel count, and a
channel format; otherwise the constructor throws `invalid_argument`. The inlet starts with a dummy
address (`127.0.0.1` / `::1`, port 49999). The first connection attempt fails, which starts a
recovery, and the recovery resolve finds the real stream. Recovery is always on for such an
inlet. Because the query includes the channel count and format, they must match the outlet
exactly. If several streams match, the inlet waits forever with the "multiple streams" warning.

### What changes after a recovery

- **Samples sent during the outage are lost.** The outlet creates a new send queue for each
  connection (`src/tcp_server.cpp`, `new_consumer` in the handshake), so the new connection
  starts with new samples only. Samples already in the inlet's buffer are kept.
- **Clock offset is reset.** The clock receiver switches to the new address, drops its offset,
  and `was_clock_reset()` returns true once. The next `time_correction()` waits for a fresh
  estimate. See [time synchronization](time_sync.md).
- **`info()` is not refreshed.** The full metadata is fetched once per inlet. After a recovery it
  still describes the old outlet instance (old UID, possibly old host).

## Part 2: known failure modes

Each entry lists the symptom, the cause in the code, and what to do. All were checked against
the current `dev` branch.

### 1. The stream is visible, but the inlet fails with `lost_error`

**Cause.** Recovery is disabled because the stream has an empty source_id (or `recover=false`).
A common trigger: the outlet restarted and got a new UID, but the inlet was built from a
`stream_info` resolved earlier. The restarted outlet often binds the same ports, so the inlet
reaches it, gets `404` (`data_receiver::data_thread`), and `try_recover_from_error` declares the
stream lost.

**What to do.** Give every outlet a stable, unique source_id. Or catch `lost_error`, resolve
again, and create a new inlet.

### 2. After the sender restarts, the inlet stalls with no error

**Cause.** More than one stream matches the recovery query, usually because several outlets
share a name and source_id (copied example code, a program started twice). `try_recover`
refuses to pick one and retries forever. The log shows *"Found multiple streams ... Cannot
recover unless all but one are closed."*

**What to do.** Make source_ids unique per data source. Close the duplicates. If several
instances are intended, give each a different source_id, or none (which disables recovery).

### 3. The inlet never recovers; the log shows "Invalid query"

**Cause.** Before the fix (see the table below), `try_recover` and resolve-by-property put
name, type and source_id between single quotes without escaping. A value that contains `'`
produced an invalid query. The resolver rejected it, `try_recover` logged *"A recovery attempt
encountered an unexpected error"*, and the data thread retried every 500 ms without success.

**What to do.** Update the inlet side. The query is built by the inlet and only evaluated by the
outlet, so outlets on older versions answer the fixed queries. With an older inlet, do not use
`'` in stream names, types or source_ids.

### 4. After a network interruption the inlet stays silent, but the stream is still listed

**Cause.** The read on the data connection has no timeout of its own. If the connection dies
without the operating system reporting an error (a "half-open" connection, for example after the
sender's computer loses power, a cable is pulled, or a Wi-Fi or NAT entry drops), the read waits
for data that never comes. Two mechanisms can end that wait:

- **The watchdog**, for **regular-rate** streams with recovery enabled. It reconnects a stream
  that delivers no data while its UID is still online, once per silence episode (see "How an inlet
  notices a broken connection"). This takes up to `WatchdogTimeThreshold` +
  `WatchdogCheckInterval`, plus about 3 s for two resolves and the reconnect back-off (about 33 s
  at most with the defaults).
- **TCP keep-alive**, for every stream, but **off by default**. With `TCPKeepAliveIdle` set, the
  operating system notices that the other computer no longer answers after `TCPKeepAliveIdle +
  TCPKeepAliveInterval * TCPKeepAliveCount` seconds (30 with `TCPKeepAliveIdle = 10`), and the
  read fails. The inlet then reconnects, or is lost if recovery is disabled.

So by default, **irregular-rate** streams, where silence can be normal, and inlets with **recovery
disabled** can still wait forever. Keep-alive covers them, unless the other computer still answers
but no data arrives: liblsl can't tell that from normal silence.

Keep-alive is off because it also ends connections that a network dropout only interrupts. Without
it, TCP can deliver the samples that were sent during the dropout once the network is back. With
it, a dropout longer than the time above ends the connection, and those samples are lost. A
reconnect by the watchdog loses them too.

**What to do.** For irregular-rate streams, or with recovery disabled, set `TCPKeepAliveIdle` if
noticing a dead connection matters more than getting late samples. For regular streams, lower
`WatchdogTimeThreshold` and `WatchdogCheckInterval` if 30 s is too long. Keep the threshold well
above the longest normal gap between samples: above 16 Hz the receive time is only refreshed every
16th sample, and an outlet that pushes chunks less often than the threshold looks stalled between
chunks, so a low threshold can reconnect a working bursty stream. Otherwise watch for missing data
in your application (use pull timeouts). When the stream goes silent but is still listed, call
`close_stream()` and then `open_stream()` (or pull again), which opens a new connection, or
recreate the inlet.

### 5. Recovery waits forever when discovery is broken

**Cause.** The recovery resolve has no timeout (`try_recover` passes `FOREVER`). Recovery uses
the same discovery as everything else, so a firewall, a wrong `ResolveScope`, or a missing
`KnownPeers` entry stops recovery as well. The inlet does not raise `lost_error`; pulls just time
out. This can happen even when the TCP data port is reachable, if UDP discovery traffic is
blocked.

**What to do.** Fix discovery first (see [stream discovery](discovery.md) and
{doc}`lsl:info/network-connectivity`). Use pull timeouts to detect the stall.

### 6. Some streams are not found with `KnownPeers` or `ResolveScope=machine`

**Cause.** Unicast discovery (`KnownPeers` and the machine addresses such as `127.0.0.1`) sends
queries to ports `BasePort` to `BasePort + PortRange - 1` (16572 to 16603 by default), where each
outlet has its own service socket (`src/resolver_impl.cpp`, `resolver_impl` constructor). Each
outlet takes one UDP port in that range per IP version, so two with IPv4 and IPv6. Resolvers also
bind their reply socket in the same range while a query runs (`src/resolve_attempt_udp.cpp`).
When the range is full and `AllowRandomPorts` is true (the default), a new outlet takes a random
port (`src/socket_utils.cpp`, `bind_port_in_range_`) and logs a warning (*"UDP service port ... is
outside the configured port range"*; versions before 1.18 log nothing). Peers that use unicast
discovery never query that port. For streams on the same machine, the only remaining path is the
shared multicast port (16571). A unicast query to that port reaches just one of the sockets bound
there, so only one such stream answers.

**What to do.** Increase `PortRange` on all computers involved: the querying side probes the
range from its own configuration. Close programs that hold outlets you no longer need. Set
`AllowRandomPorts=false` to get an error ("All local ports were found occupied") instead of an
outlet that cannot be found.

### 7. Discovery finds nothing on the network, and nothing is logged

**Cause.** The send completion handler in `resolve_attempt_udp::send_next_query` ignores send
errors without logging them. If the operating system refuses to send discovery packets (for
example a program that has not been granted local network access on macOS), discovery silently
finds only local streams, or none.

**What to do.** Check operating system privacy and firewall settings for the program that
creates the inlet, not just for the terminal it was started from. Test with a packet capture as
described in {doc}`lsl:info/network-connectivity`.

### 8. Gaps in the data with no error

**Cause.** The outlet's per-connection send queue and the inlet's receive queue both drop the
oldest sample when they are full (`src/consumer_queue.h`, `push_sample`). Nothing counts or logs
the drops. The inlet's queue holds `max_buflen` seconds of data (times the nominal rate, or
times 100 for irregular streams, at least one sample). The outlet's queue is the smaller of that
and the outlet's own buffer size. Recoveries add gaps too (see "What changes after a recovery").

**What to do.** Pull often enough, and size `max_buflen` on both ends for the longest pause you
expect. Detect gaps from timestamps, or send a sample counter as a channel.

### 9. Data arrives, but clock sync fails or pulls time out

**Cause.** Clock offsets are measured with UDP packets to the outlet's service port
(`src/time_receiver.cpp`). If a firewall on the sending computer allows the TCP data port but
blocks UDP, no offset is ever measured, and `time_correction()` times out. With the
`proc_clocksync` post-processing flag, the pull that queries the offset waits up to 5 s and then
fails the same way. After a recovery the offset is reset, so this can also start later.

**What to do.** Allow inbound UDP on the `BasePort` range on the sending computer.

### Fixed since the 2026-06 analysis

These problems were found in the same analysis and are fixed. Releases are the first tag that
contains the fix.

| Problem | Fix | Release |
|---|---|---|
| Stateful firewalls dropped discovery replies, because queries left from a different socket than the one that received the replies ("works only with the firewall off") | #278: queries are sent from the reply socket (`src/resolve_attempt_udp.cpp`) | 1.18 (beta 1) |
| With `ResolveScope=machine` or `127.0.0.1`, only one local stream was found, and which one changed between restarts | #282: machine addresses are also probed across the port range (`src/resolver_impl.cpp`) | 1.18 (beta 1) |
| A multicast interface that cannot be used (VPN, Docker, VirtualBox, Hyper-V) aborted discovery, and could terminate the program through a continuous resolver | #283: a bad interface is logged and skipped; the continuous resolver catches errors and keeps running | 1.18 (beta 1) |
| `close_stream()` could block while the inlet was recovering, and reopening a closed inlet was unsafe | #299: close interrupts the recovery wait, the back-off and pending `open_stream()` calls | 1.18 (beta 3) |
| Destroying an outlet leaked its IO context, buffers and sample factory (#312) | #313 | 1.18 (beta 6) |
| Destroying an outlet with connected inlets could leave transfer threads running past its IO threads | #316 | 1.18 (beta 6) |
| A regular-rate inlet stalled forever after its data connection died silently while the outlet stayed online (#326) | The watchdog reconnects a silent regular-rate stream whose UID is still online, once per silence episode (`inlet_connection::reconnect_if_stalled`) | not released yet |
| A data connection that died without an error left the inlet silent forever (failure mode 4) | Optional TCP keep-alive on data connections, off by default (`TCPKeepAliveIdle`, `src/socket_utils.cpp`) | not released yet |
| A name, type or source_id containing `'` made resolve-by-property and recovery fail with "Invalid query" (failure mode 3, #325) | Values are quoted as XPath literals that can hold any character (`xpath_literal()` in `src/util/strfuns.cpp`) | not released yet |

Failure mode 6 above is what remains of the #282 problem: it no longer happens while every outlet
has a port inside the range.
