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
| `LIBTRACER_MCP_REQUEST_TIMEOUT_MS` | 10000 | the client's per-request deadline |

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
state per connection releases it through `Connection.onClosed`, and checks any endpoint it opens
with `checkHost` against the same `allowedEndpoints` list (adding its own keys to `CONFIG_KEYS`).

Apache-2.0.
