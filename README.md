# Pi System Monitor

A system monitor for the Raspberry Pi, written in C from scratch, using the standard library and POSIX sockets. It reads live metrics from `/proc` and `/sys`, serves them as JSON over a hand-built HTTP server, and runs as a Linux daemon.

The goal is to understand what's actually happening at the OS and protocol level: how the kernel exposes hardware state, how HTTP works as a raw byte protocol, and how a long-running C process manages its own lifecycle.

## What it does

- Reads CPU usage, memory usage, CPU core count, max CPU frequency, temperature, system uptime, and Minecraft server status directly from kernel interfaces (`/proc`, `/sys`) and process checks
- Serves these metrics as JSON over a tiny HTTP API, built directly on top of BSD sockets
- Runs as a daemon, detached from any terminal, surviving logout, logging via `syslog`
- Exposed publicly at [pi.nevinadacakmak.com](https://pi.nevinadacakmak.com) via Caddy and port forwarding

## Design

```
main.c        — daemonizing sequence, socket setup, poll loop, request parsing, HTTP responses
metrics.c/h   — reads /proc, /sys, and process state and writes them into a JSON buffer
```

`metrics.c` knows nothing about sockets. `main.c` knows nothing about `/proc` formatting.

**Measuring is separate from serving.** The server measures every 5 seconds and keeps the latest JSON in a cache. A request only copies that cache to the client, so a request costs microseconds no matter how often it is made. CPU usage is computed from the difference between two snapshots, and each snapshot is kept from the previous refresh, so nothing in the measuring code ever sleeps.

The main loop is a single thread built around `poll()` on the listening socket, with the time until the next refresh as its timeout. A refresh and an incoming connection are handled in the same loop, and a steady stream of requests cannot starve the refresh.

## Metrics

| Field | Source | Notes |
| --- | --- | --- |
| CPU usage (%) | `/proc/stat` | Delta between this snapshot and the previous refresh (~5 s window): `(busy_delta / total_delta) * 100` |
| Memory usage | `/proc/meminfo` | `MemTotal` minus `MemAvailable`, in kB, looked up by name |
| CPU core count | `/proc/cpuinfo` | Counts `processor` entries — ARM-compatible, unlike x86 `cpu cores` field |
| Max CPU frequency | `/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq` | In kHz |
| Temperature | `/sys/class/thermal/thermal_zone0/temp` | Millidegrees Celsius ÷ 1000 |
| Uptime | `/proc/uptime` | Seconds since boot |
| Minecraft server status | `docker ps` via `popen` | Container check, not a kernel interface. Only `running`, `stopped` or `unknown` is exposed, never the raw Docker status text |

## Building

Requires `gcc` and `make`.

```
make
```

Produces a `sysmon` binary from `main.c` and `metrics.c`. Both object files are rebuilt when `metrics.h` changes.

```
make clean
```

Removes build artifacts.

## Running

```
./sysmon
```

The process forks, daemonizes, and detaches from the terminal immediately. It listens on `127.0.0.1:8080` only, so it is reachable from the Pi itself (Caddy runs there) and not from the LAN. Startup takes about half a second because the first CPU reading needs two snapshots.

To verify it's running:

```
curl http://localhost:8080/metrics
```

To follow logs:

```
journalctl -f -t pi-sys-monitor
```

To stop it:

```
kill $(pgrep sysmon)
```

`SIGTERM` (and `SIGINT`) triggers a clean shutdown: the signal interrupts `poll()`, the loop exits right away without waiting for another connection, the socket is closed, and `closelog()` is called.

Only errors, startup/shutdown, and 404/400 responses are logged. Successful requests are not logged (the dashboard polls every 5 s). To see every request, change `setlogmask(LOG_UPTO(LOG_INFO))` to `LOG_DEBUG` in `main.c`.

## API

**`GET /metrics`**

Returns a JSON object with the latest metrics (refreshed every 5 seconds):

```json
{
  "numOfCores": 4,
  "memoUtil": 7592204,
  "overallValue": 16351168,
  "maxFreq": 2400000,
  "cpuValue": 1.82,
  "temperature": 48.00,
  "upTime": 2332800.00,
  "McServer": "running"
}
```

| Field | Unit |
| --- | --- |
| `numOfCores` | count |
| `memoUtil`, `overallValue` | kB (used, total) |
| `maxFreq` | kHz |
| `cpuValue` | percent, averaged over the last refresh window |
| `temperature` | °C |
| `upTime` | seconds since boot |
| `McServer` | `running`, `stopped` or `unknown` |

Raw values only — unit conversion and display formatting is left to the frontend.

**Any other path** returns `404 Not Found`. A request whose first line cannot be parsed returns `400 Bad Request`. Both have a small JSON error body.

## Daemon behaviour

On startup, `sysmon`:

1. `fork()` — parent exits, child is re-parented to `init`/`systemd`
2. `setsid()` — child creates a new session, detaches from controlling terminal
3. Redirects `stdin`/`stdout`/`stderr` to `/dev/null`
4. `openlog()` — all logging goes to `syslog` from here
5. `chdir("/")` — releases reference to launch directory
6. Registers `SIGTERM` and `SIGINT` handlers **without** `SA_RESTART`. With it, the kernel restarts an interrupted `accept()` and shutdown would wait for the next connection
7. Creates the listening socket on `127.0.0.1:8080`, takes the first measurement, and enters the `poll()` loop

## Hosting

The Pi is behind a home router (Bell fiber, XGS-PON). Port forwarding on the router sends ports 80 and 443 to the Pi. Caddy on the Pi handles HTTPS termination and TLS certificates automatically via Let's Encrypt.

```
Browser → pi.nevinadacakmak.com → router (port forward) → Pi:443 → Caddy → 127.0.0.1:8080 → sysmon
```

Only ports 80 and 443 are forwarded. Caddy serves the dashboard from static files and proxies only `/metrics` to `sysmon`. The dashboard and the API share one origin, so no CORS header is sent.

## Hardening

- **Loopback only.** `sysmon` binds to `127.0.0.1`, not all interfaces.
- **Cheap requests.** Requests are answered from the cache, so request rate does not turn into measuring work (and does not spawn `docker ps`).
- **Client timeouts.** `SO_RCVTIMEO` and `SO_SNDTIMEO` are 2 seconds, so a client that connects and stays silent cannot block the single-threaded server for longer than that.
- **No SIGPIPE.** `send()` uses `MSG_NOSIGNAL`, so a client that disconnects early cannot kill the daemon.
- **Safe sending.** Headers and body are sent separately in a `send_all` loop. A truncated `snprintf` result is never sent.
- **Bounded parsing.** Only the request line is parsed, with `%15s %255s` into fixed buffers.
- **Clean logs.** Only method and path are logged, with non-printable characters replaced. Headers and cookies are never logged.
- **Less information out.** Docker's status text is reduced to `running` / `stopped` / `unknown`.

Known limitations: the server is single-threaded (a silent local client can hold it for up to 2 s), the user running `sysmon` needs access to Docker for the Minecraft check (Docker group access is effectively root), and the endpoint has no authentication.

## Status

- [x] Core metrics: CPU, memory, cores, max frequency, temperature
- [x] Extended metrics: uptime, Minecraft server status
- [x] HTTP server serving JSON over raw sockets
- [x] Daemon: fork/setsid, signal handling, syslog
- [x] Self-hosted on Pi with Caddy, publicly accessible over HTTPS
- [x] Browser dashboard at pi.nevinadacakmak.com
- [x] Security review and hardening (see above)

## References

- [Beej's Guide to Network Programming](https://beej.us/guide/bgnet/) — socket programming
- [RFC 7230](https://datatracker.ietf.org/doc/html/rfc7230) / MDN — HTTP/1.1 message format
- Stevens, *Advanced Programming in the UNIX Environment* — daemon architecture
- `man 2 fork`, `man 2 setsid`, `man 2 sigaction`, `man 3 syslog`