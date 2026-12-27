# ws_fan_bench: what a WebSocket fan-out costs an ESP32-C6

The board serves one strip, `/strip`, over its WebSocket server on Wi-Fi. Followers on a host dial in and subscribe. The board writes 64 B, 1 KiB, 4 KiB and 16 KiB values back to back, 10 s per size, round after round, and prints one row per phase. This is the measurement for [#3353](https://github.com/avatarsd-llc/libtracer/issues/3353) (lwIP: send large frames by reference).

The board is the server and the followers dial in, so no follower address is in the image. The server is flat: every follower's subscribe names the same return route and installs one edge, so each write reaches every session through one broadcast and one shared egress frame. That is the case sending by reference is for.

## What the board prints

| Column | What it is |
| --- | --- |
| `size` | The payload size of the phase |
| `writes`, `writes/s` | The board's writes to `/strip` in the phase. `/strip` is a SAMPLE, so a session that falls behind keeps the newest frame |
| `heap_min` | The lowest free heap during the phase, sampled after every write |
| `heap_min_boot` | ESP-IDF's minimum free heap since boot |
| `egress_peak` | The peak bytes the server's egress blocks held (its `memory.io` source) |
| `lwip_held_peak` | The peak bytes lwIP held unacknowledged on the server's connections, summed (`snd_lbb - lastack`) |
| `copy_B/f`, `ref_B/f` | Bytes `tcp_write` took by copy and by reference on the server's connections, per write (`-Wl,--wrap=tcp_write`, by the call's flags). With `LWIP_NETIF_TX_SINGLE_PBUF=1` every write copies. lwIP's `TCP_OVERSIZE` step may still copy the first bytes of a no-copy write into the room left in the previous unsent pbuf; those bytes count under `ref_B/f` |
| `chained_tx` | Wi-Fi transmits of a chained pbuf. The driver flattens each one with a full-size allocation and copy |
| `out_errmem` | Wi-Fi transmits the driver refused with `ERR_MEM` |
| `dropped_tx` | The server's counted sheds |

The followers print what they received, per size: frames per follower, frames per second, and the gap between consecutive frames (p50, p99). The board and the host share no clock, so the gap is the receive cadence, not a one-way latency.

## One task

`app_main`'s task publishes and drives the wait module: it polls the module between writes (`run_once(0)`), the single-core shape of ADR-0087 §3. It yields one tick a second, so the idle task runs and its watchdog stays on: a watchdog print in a run is a finding. An earlier build published from `app_main` (priority 1) while a thread of its own (priority 5) drove the module, and it stalled within a fraction of a second on the board. The publisher was preempted inside a write while it held a session's writer role. The driver keeps write interest armed while another thread holds that role, and its adapter refires a writable session on every pass. On one core the higher-priority driver then never yielded back to the publisher. The host reproduction is 852,216 wait passes in 300 ms with the role held elsewhere, against 14 idle. Publishing from the module's own task cannot hit it.

## Joining Wi-Fi

The board joins with the station config stored in NVS and retries every failed attempt. Every 30 s without an address it prints `ws_fan_bench: ERROR Wi-Fi join timed out after N s (last disconnect reason R), still retrying`, where R is ESP-IDF's `wifi_err_reason_t` code. No line names the network.

## What to expect

- **Before (lwIP's socket layer, `LWIP_NETIF_TX_SINGLE_PBUF=1`).** `copy_B/f` is about the number of followers times the frame size: lwIP copies each frame once per session and holds the copy until that peer acknowledges it. `ref_B/f` is 0. `lwip_held_peak` grows with the followers.
- **By reference (#3353).** `copy_B/f` drops to about 0 and `ref_B/f` takes its place, and `lwip_held_peak` counts bytes of the one shared block, not N copies. On ESP-IDF Wi-Fi the saving is the payload bytes held until ACK, not a copy per send. A by-reference segment reaches the driver as a header pbuf chained to the data, and wlanif flattens every chain, retransmits included, with one transient full-size allocation and copy per session. `chained_tx` counts those, and `out_errmem` counts the ones that failed under low heap. See the [esp-idf integration README](../../README.md#why-the-websocket-server-copies-each-payload-into-lwip).

## The images

Built by the `esp-idf` workflow's image build (`-f batch`), each with its SOURCE file and SHA256SUMS:

| Image | Source | What it checks |
| --- | --- | --- |
| `ws-fan-before` | this example on main, before #3353 | the baseline: lwIP's copies per session and the bytes it holds |
| `ws-fan-head-off` | the #3353 branch, policy off (the default) | A/A: the same numbers as `ws-fan-before`, so the change costs nothing when off |

A by-reference image comes once the lwip-raw block serves ESP-IDF's sockets with core locking ([#3354](https://github.com/avatarsd-llc/libtracer/issues/3354)). Until then the chip's sockets go through lwIP's socket layer, which copies whatever it is given. That image builds with `LIBTRACER_SEND_BY_REF_MIN` set and the workflow's `lwipopts_tx_single_pbuf_0` input, since ESP-IDF v6.0 sets `LWIP_NETIF_TX_SINGLE_PBUF` to 1 unconditionally.

## Running it

1. Store the station config on the board once, with any tool that writes it to NVS. The image never writes or erases NVS and carries no credential. Flash only what `flash_args` lists: the bootloader at 0x0, the partition table at 0x8000, the app at 0x10000. NVS at 0x9000 is untouched.
2. Watch the console at 115200 baud. The board prints `ws_fan_bench: Wi-Fi joined, ip A.B.C.D, followers dial ws://A.B.C.D:47380/` and then the CSV header.
3. On a host on the board's own subnet, start the followers before the round you want to read, and let them run a full round (40 s) or more:

   ```sh
   pip install websockets
   python3 tools/ws_fan_followers.py ws://A.B.C.D:47380/ --followers 4 --seconds 120
   ```

4. Read the board's rows from a round that ran with all four followers connected, together with the followers' table.
