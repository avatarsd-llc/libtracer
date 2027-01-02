# @avatarsd-llc/libtracer-mcp

An [MCP](https://modelcontextprotocol.io) server that reads, writes and measures any
[libtracer](https://github.com/avatarsd-llc/libtracer) graph. It speaks MCP over stdio and
reaches nodes through `@avatarsd-llc/libtracer-client` over WebSocket
(`@avatarsd-llc/libtracer-ws`). It has no protocol code of its own: each tool is one client
call, or a counted run of them for `probe` and `burst`.

```sh
npx @avatarsd-llc/libtracer-mcp --config mcp.json                 # read-only
npx @avatarsd-llc/libtracer-mcp --config mcp.json --allow-write   # also write, subscribe, probe and burst
```

`mcp.json` is the operator's policy: the hosts `connect` may dial.

```json
{ "allowedEndpoints": ["192.168.1.40:9000", "10.42.0.0/16", "bench.local", "127.0.0.1:9000"] }
```

An MCP client configuration, for example:

```json
{
  "mcpServers": {
    "libtracer": { "command": "npx", "args": ["-y", "@avatarsd-llc/libtracer-mcp", "--config", "/etc/libtracer/mcp.json"] }
  }
}
```

[SKILL.md](SKILL.md) is the agent skill that ships with the package: when to use each tool,
a worked example per tool, and the safety rules.

## Tools

Every tool but `connect` takes `connection`, the name given at `connect`.

| Tool | Does | Writes |
|---|---|---|
| `connect` | open a named connection to a node (`ws://` or `wss://`) | no |
| `list` | the children of a path (`:children[]`) | no |
| `read` | a value, or a field: `:schema`, `:acl`, `:settings`, `:subscribers[]`, `:identity`, `:stats.<seam>` | no |
| `write` | a typed value to a vertex or a writable field; the type comes from the argument or the `:schema` intent document | yes |
| `subscribe` / `unsubscribe` | create or clear a subscription | yes |
| `collect` | what a subscription received since the last call, and how many were dropped | no |
| `describe` | the `:schema` and `:acl` of a path, each as the node answered | no |
| `stats` | one statistics seam of the node (`:stats.<class>.<name>`) | no |
| `probe` | round-trip latency: N writes (or reads) of S bytes, one at a time | yes |
| `burst` | N writes per size at a required rate over a window, one row per size, with optional delivery counting | yes |

## Rules

- **Read-only by default.** The tools marked "writes" are refused by the server unless it was
  started with `--allow-write` (or `LIBTRACER_MCP_ALLOW_WRITE=1`). The graph's ACL still
  applies: the server connects under its own identity and gets only that identity's rights.
- **Bounded.** Each subscription buffers a fixed number of values and bytes, drops the oldest
  when full and counts the drops. A buffered value is kept as its bounded rendering, charged at
  that rendering's size; the frame is not retained. A rendering holds at most a fixed number of
  TLVs and descends a fixed depth, and marks what it cut. An inbound WebSocket message over the frame cap closes its
  link, and no compression is negotiated. A tool result over the result cap is replaced by a
  `truncated` marker, and `collect` returns only what fits, leaving the rest buffered.
  Connections, subscriptions per connection (a `burst` return path counts), and the `probe` /
  `burst` counts, sizes, rate, window and bytes in flight are capped; the number of runs, their
  rate and their bytes in flight are shared by every run in progress, and both tools take a
  required rate. Each cap is reserved before a call does anything, so
  parallel calls cannot exceed it together. Closing a connection clears its subscriptions, and
  a cancelled `probe` or `burst` stops writing at once.
- **Faithful.** A node's refusal is returned with its code, name and `tr::` path, as the node
  sent it; nothing is retried or hidden. Each error names its source: `node`, `server` (a cap
  or the write flag) or `client` (a local deadline or a closed link).
- **Allowlisted endpoints.** `connect` dials only endpoints listed under `allowedEndpoints` in
  the `--config` file. Each entry is one of:
  - a bare host: a name (case-insensitive, never resolved), an IPv4 address, or an IPv6 address
    (`::1` or `[::1]`). It allows **every port** on that host;
  - `host:port`, or `[v6]:port` for IPv6 (`127.0.0.1:9000`, `[::1]:9000`): that host on that one
    port only. A URL with no port is checked on its scheme's default, 80 for `ws://` and 443 for
    `wss://`;
  - a CIDR block (`10.42.0.0/16`, `fd00::/8`): every address in it, on every port. A block takes
    no port.

  The check is on the URL's literal host: a listed name is trusted with whatever address its
  resolver returns, and an address or block admits only URLs spelled with an address. Loopback
  is not free: list `127.0.0.1:<port>` to reach a local node. With no `--config`, nothing is
  reachable. The file is read strictly:
  an unknown key stops the server at start, so a misspelt setting never goes unnoticed.
- **No secrets in arguments.** The server reads no credentials; a URL carrying a user or
  password is refused.
- **WebSocket only, for now.** `connect` takes `ws://` and `wss://`. A Noise link needs a
  Noise client in the TypeScript transport, which comes later with
  [#2297](https://github.com/avatarsd-llc/libtracer/issues/2297).
- **Independent connections.** Each connection has its own link and client, so a slow or
  refused one never blocks another.

## Configuration

Caps are server settings, read from the environment at start. A request over one is refused,
not clipped. A cap that would switch its bound off is refused at start: every byte cap must be
at least 1 and under 2^31, and every count cap at least 1.

| Variable | Default | Bounds |
|---|---|---|
| `LIBTRACER_MCP_MAX_CONNECTIONS` | 4 | open connections |
| `LIBTRACER_MCP_MAX_SUBSCRIPTIONS` | 8 | subscriptions per connection |
| `LIBTRACER_MCP_SUBSCRIPTION_BUFFER` | 256 | values buffered per subscription |
| `LIBTRACER_MCP_SUBSCRIPTION_BUFFER_BYTES` | 1048576 | payload bytes buffered per subscription |
| `LIBTRACER_MCP_MAX_RENDER_BYTES` | 4096 | payload bytes rendered per TLV |
| `LIBTRACER_MCP_MAX_RENDER_NODES` | 4096 | TLVs rendered per value |
| `LIBTRACER_MCP_MAX_RENDER_DEPTH` | 32 | structured levels rendered per value (at most 256) |
| `LIBTRACER_MCP_MAX_RESULT_BYTES` | 262144 | bytes of one tool result's JSON |
| `LIBTRACER_MCP_MAX_INBOUND_FRAME_BYTES` | 262144 | one inbound WebSocket message |
| `LIBTRACER_MCP_MAX_COUNT` | 1000 | `probe` / `burst` operations per run (per size) |
| `LIBTRACER_MCP_MAX_SIZE` | 16384 | payload bytes |
| `LIBTRACER_MCP_MAX_SIZES` | 8 | sizes in one `burst` |
| `LIBTRACER_MCP_MAX_RATE` | 1000 | `burst` messages per second, summed over runs in progress |
| `LIBTRACER_MCP_MAX_DURATION_S` | 10 | window per run (per size), seconds |
| `LIBTRACER_MCP_MAX_IN_FLIGHT_BYTES` | 65536 | `probe` / `burst` bytes written and not yet answered, summed over runs in progress |
| `LIBTRACER_MCP_MAX_CONCURRENT_RUNS` | 4 | `probe` / `burst` runs in progress at once |
| `LIBTRACER_MCP_WARMUP_SAMPLES` | 5 | first samples reported apart as warm-up |
| `LIBTRACER_MCP_REQUEST_TIMEOUT_MS` | 10000 | the per-request deadline: each client call is sent with an `AbortSignal.timeout` of this length |
| `LIBTRACER_MCP_MAX_BRIDGES_PER_CONNECTION` | 4 | stream bridges per connection |
| `LIBTRACER_MCP_MAX_BRIDGES` | 8 | stream bridges in the whole server |
| `LIBTRACER_MCP_BRIDGE_QUEUE` | 64 | values a bridge holds (queued out, unanswered in) |
| `LIBTRACER_MCP_BRIDGE_QUEUE_BYTES` | 4194304 | payload bytes a bridge holds the same way |
| `LIBTRACER_MCP_MAX_BRIDGE_BYTES` | 16777216 | the server's bridge byte budget; each bridge reserves its queue bytes |
| `LIBTRACER_MCP_MAX_FRAME_BYTES` | 1048576 | bytes in one bridged value (an out-bridge's values are also bounded by the link's `LIBTRACER_MCP_MAX_INBOUND_FRAME_BYTES`) |
| `LIBTRACER_MCP_MAX_LAUNCHES` | 2 | launched processes at once |
| `LIBTRACER_MCP_LAUNCH_TIMEOUT_S` | 60 | longest run, seconds; then its process group is killed |
| `LIBTRACER_MCP_CAPTURE_BYTES` | 16384 | stdout and stderr tail kept per run, each |

## Stream bridges and launched processes

High-rate data (camera frames, lidar scans, IMU streams) should not go through tool calls.
A **stream bridge** moves a vertex's values to or from a byte endpoint inside the server, so
the bytes never pass through the agent: `bridge_open` / `bridge_close` / `bridge_stats`. (A launched
program's stdout and stderr tails, bounded, are returned by `run_status` by design; put a
program's data on a bridge.)

- **Directions:** `out` subscribes to a path and writes each value to the endpoint; `in` reads
  the endpoint and writes each value to a path. Both need `--allow-write`, and the graph ACL
  applies.
- **Endpoints:** `unix:<name>` and `fifo:<name>` are names (no `/`) in the server's bridge
  folder, `<workdir>/.bridges`, which the server creates at start, pins, and checks is still
  the same directory before every open, connect and unlink; the sandbox sees it read-only.
  `tcp:<host>:<port>` and `udp:<host>:<port>` take `mode` `listen` (one peer) or `connect`.
  The host and port must be on `allowedEndpoints`, loopback included, as for `connect`: a
  `host:port` entry opens that port only (list `127.0.0.1:5000`, not `127.0.0.1`, to open one
  local port), a bare host or CIDR every port. A non-loopback host also needs `--allow-remote`.
- **Framing:** `raw` (payloads back to back; `frameBytes` cuts an in-stream into fixed-size
  values), `length` (u32 LE length, then the payload; the default) or `timestamped` (u32 LE
  length, u64 LE capture time from the value's absolute timestamp or 0, u64 LE host receive
  time from `process.hrtime.bigint()`, then the payload).
- **Bounded:** an out-bridge holds `LIBTRACER_MCP_BRIDGE_QUEUE` values and
  `LIBTRACER_MCP_BRIDGE_QUEUE_BYTES` bytes for a slow reader and drops the oldest, counted. An
  in-bridge holds that many writes and bytes unanswered and pauses its stream past either; a
  datagram source drops instead, counted. Every bridge reserves its queue bytes from the
  server-wide `LIBTRACER_MCP_MAX_BRIDGE_BYTES` before anything opens. The node's `BACKPRESSURE` is
  counted, never retried. A received payload is written to the endpoint as the client's view,
  with no copy in the bridge.

`run_open` / `run_stop` / `run_status` launch a program, with `--allow-launch` and a config
file. Its stdin can be fed by an out-bridge and its stdout can feed an in-bridge, so
`gst-launch-1.0 -q videotestsrc ! … ! fdsink` feeds a vertex with no manual plumbing. The
guard rails:

- Only a program on the config's `programs` list, by absolute path or base name. Arguments are
  argv, never a shell; one carrying a shell metacharacter (any of `;` `&` `|` `` ` `` `$` `<` `>` `*` `?` `~` `\` `'` `"`, or a control character) is refused. A program's `argPattern` must match each whole argument. For every `gst-*` tool, `--gst-*` options are refused (they load plugins and set paths); give `gst-inspect-1.0` the pattern `[a-z0-9_-]+`, so it takes element and plugin names and never a file.
- A program, `python` or `bwrap` that lies inside the writable workdir is refused at start.
- The working folder and the whole environment come from the config. Nothing of the server's
  own environment is passed on.
- A timeout (at most `LIBTRACER_MCP_LAUNCH_TIMEOUT_S`), a cap on concurrent runs
  (`LIBTRACER_MCP_MAX_LAUNCHES`), and a bounded stdout/stderr tail with the dropped bytes
  counted. On stop and timeout the whole process group is killed, and so is every run's group
  on each server exit path (its input ending, SIGINT, SIGTERM, SIGHUP, process exit). A run
  ends when its program exits, even if something it started still holds its output; the
  pipes are closed two seconds later, and its slot is free at once. Once the program has been
  reaped its group is never signalled again, since its id can be reused.
- A run dies with a server that is itself killed (SIGKILL): the sandbox dies with its parent,
  and without it, on Linux, the program runs under `setpriv --pdeathsig KILL`. Where setpriv is
  missing (macOS, a minimal image), nothing does; `run_status` names which (`orphanGuard`).
- **The setsid limit.** Without the sandbox, a process a program starts in a session of its
  own (setsid) has left the group: stop, timeout, the program's exit and a killed server do not
  reach it. And once a program has exited by itself, what it left running in its own group is
  not killed either: after the reap its group id may be reused, so nothing is signalled. Under
  the sandbox both end with the sandbox's pid namespace in every one of those cases.
- Every launch and every refusal is logged to stderr and returned by `run_status`, with the
  argv, the exit status and the duration.
- **No network under the sandbox.** Under the sandbox a launched program never gets the
  network, with `--allow-remote` too: remote streams come in and go out only through bridges,
  which check `allowedEndpoints`. Without the sandbox only GStreamer pipelines are kept off
  it (network elements are refused by name); another program is not.
  Under bubblewrap (`bwrap`) every namespace is unshared, the network included, in every mode;
  the system folders are read-only, only the program file itself is bound (not its folder),
  `/tmp` is fresh, `$HOME` is absent, the working folder is the only writable place and its
  bridge folder is read-only. Without the sandbox nothing keeps a non-GStreamer program off the
  network, so `--allow-launch` with `--allow-remote` refuses to start unless the sandbox works.
  `sandbox: "require"` refuses to start without it; otherwise the server says so at startup
  and in `run_status`.
- A `gst-launch-1.0` pipeline is parsed first by GStreamer's own parser (`gst-check.py`, with
  `gst_parse_launchv`, the same call `gst-launch-1.0` makes) and refused, by name, before it
  runs, unless each of the following holds:
  - every end is a bridge end (`fdsrc` fd 0 or `fdsink` fd 1 on a bridged stdio, `-q` when
    stdout is bridged), an allowed source (default `videotestsrc`, `audiotestsrc`) or an
    allowed sink (default `fakesink`), and at least one end is a bridge;
  - every other element is on the element list (default: converters, scalers, coders,
    (de)muxers, parsers, `queue`, `tee` and caps filters);
  - no network element (`udpsrc`, `udpsink`, `tcp*`, `souphttp*`, `rtsp*`, `webrtc*`, `srt*`,
    `rist*`, `rtmp*`, `uri*`, `playbin`, …) appears: each is refused by name, with the bridge
    to use instead;
  - file elements' paths (`location`, `queue2`'s `temp-template`, …) resolve inside the working
    folder, after `..` and symbolic links;
  - no property classed refused (`option-string`, whose keys can name files) or outward
    (`location`, `uri`, `host`, `address`, `path`, `file`, `device`, `server`, …), and no
    unclassified property of any kind but a number, a boolean or an enum (a string, a string
    list, a structure, an object such as a nested element description) holds other than what a
    fresh instance of the same element holds, however the pipeline spelt its name. Untouched,
    it is accepted, so an encoder with an unused `stats-file` still runs. The qtmux family's own
    `faststart-file` is accepted only in the form the element gives it; a property that cannot
    be read is refused unless classified safe; a write-only property is refused when the
    pipeline text assigns it. `child::name=` and `@preset=` are refused.
    Two audit tests fail CI if a default element has an unclassified string property, or if
    any default element, untouched between bridge ends, is refused.

  The check needs GLib 2.64 or newer (it refuses below that) and GStreamer 1.x with the
  Python bindings (`python3-gi`, `gir1.2-gstreamer-1.0`); CI runs GStreamer 1.24.

  Only `-e` and `-q` are accepted as options, and only in front of the pipeline (a value
  starting with `-` is written glued, `num-buffers=-1`); every text rule reads exactly the
  arguments the parser gets. The checker loads the plugins of the allowed
  factories, then drops every other factory from GStreamer's registry before it parses, so the
  parser builds only allowed factories; a refusal names the element and the rule, never what
  a path resolved to. Adding an element to the `gst` lists vouches for it: the checks cover
  its properties, not what it does with them once it runs.

**Capturing a stream from a remote node.** The remote node's pipeline ends in
`udpsink host=<this host> port=5004`; here, list `<remote host>` and `127.0.0.1:5004` (or the
interface you bind) in `allowedEndpoints` and open `bridge_open {direction: "in", endpoint:
"udp:0.0.0.0:5004", framing: "raw"}` onto a vertex (a bind on a non-loopback address also
needs `--allow-remote`). A local pipeline then reads that vertex through its bridge source:
`run_open {program: "gst-launch-1.0", args: ["-q", "fdsrc", "!", …], stdin: {connection, path,
framing: "raw"}}`. Sending works the other way round: `… ! fdsink` on stdout, then an out-bridge
to `udp:<remote>:<port>`. CI runs this recipe end to end (`test/interop.test.mjs`).

The config file (`--config <file>`), every key optional:

```json
{
  "allowedEndpoints": ["192.0.2.0/24", "camera-1.lan"],
  "workdir": "/srv/agent-work",
  "programs": [{ "path": "/usr/bin/gst-launch-1.0" }, { "path": "/opt/slam/bin/slam", "argPattern": "^[A-Za-z0-9_.=/-]+$" }],
  "env": { "GST_DEBUG": "1" },
  "sandbox": "auto",
  "gst": { "elements": ["queue", "videoconvert"], "sources": ["videotestsrc"], "sinks": ["fakesink"] }
}
```

`libtracer-pipe`, in the same package, is the same bridge on stdio, for shell pipelines:

```sh
libtracer-pipe sub ws://127.0.0.1:9000 /camera/frame | gst-launch-1.0 fdsrc ! …
… ! fdsink | libtracer-pipe pub ws://127.0.0.1:9000 /display/frame --framing raw --frame-bytes 460800
```

`sub` takes `--count N` and `--latch`; both take `--framing`. Its counters go to stderr as one
JSON line on exit. CI runs `libtracer-pipe sub` into `gst-launch-1.0 fdsrc ! fakesink` and
checks the message count (`test/interop.test.mjs`).

## Timing

`probe` and `burst` time with the host's monotonic clock (`process.hrtime.bigint()`) and name
it in each result. A span runs from just before the request is encoded to the callback that
settles it, so it includes the host's event loop, the client, the WebSocket stack, the
network both ways and the remote node's processing. The first K samples are reported as
warm-up, apart from the rest. Each `burst` row also carries a `RESULT` line in the C++ bench's
column order (`cpp/bench/bench_common.hpp`).

## Embedding and extending

`LibtracerMcpServer` takes a `ServerConfig` (the write flag, the caps and a dial function) and
answers JSON-RPC messages; `serveStdio` runs it on a stream pair. `register(tool)` adds a tool
that reaches the same named connections (`ConnectionRegistry`) and caps; a module that holds
state per connection releases it through `Connection.onClosed`, one that holds state beyond a
connection releases it through `LibtracerMcpServer.onClose`, and every module checks any
endpoint it opens with `checkHost` against the same `allowedEndpoints` list (adding its own keys
to `CONFIG_KEYS`). `registerStreamTools` adds the six stream tools this way.

Apache-2.0.
