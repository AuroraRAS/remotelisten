# remotelisten

Listen on a remote server and forward incoming TCP connections back to a local/NAT-behind target server using `libuv`.

## Building

Use a C11 compiler and the libuv development files for version 1.33.0 or newer. [libuv documentation](https://docs.libuv.org/en/v1.x/misc.html#c.uv_random)

### CMake
```sh
cmake -S . -B build
cmake --build build
```

Run the regression tests with `(cd build && ctest --output-on-failure)` if Python 3.7 or newer was available when CMake configured the build.

### Direct GCC
```sh
gcc -std=c11 -Wall -Wextra -Wpedantic main.c hmac_sha256.c -luv -o remotelisten
```

## Usage

Authenticated mode is the default. It requires a shared secret on both the listener and forwarder via `--secret <key>`, `--secret-file <path>`, or the `REMOTELISTEN_SECRET` environment variable. IPv4 addresses, IPv6 addresses, and DNS hostnames are supported.

When a listener hostname resolves to multiple addresses, both ports bind to the first address where both are available. The examples use the CMake build output at `./build/remotelisten`.

### Listener Process (`-l`)
```sh
./build/remotelisten -l \
  --listen-ip 0.0.0.0 \
  --client-port 5501 \
  --forwarder-port 5502 \
  --secret "your-shared-secret" \
  --keepalive 15 \
  --max-idle 1024
```

### Forwarder Process (`-f`)
```sh
./build/remotelisten -f \
  --listener-ip 127.0.0.1 \
  --listener-port 5502 \
  --server-ip 127.0.0.1 \
  --server-port 5503 \
  --secret "your-shared-secret" \
  --keepalive 15 \
  --pool-size 4
```

### Raw Mode

Set `--raw` on both processes. Raw Mode uses no shared secret and carries only application bytes between the listener and forwarder.

```sh
./build/remotelisten -l --raw --listen-ip 127.0.0.1 \
  --client-port 5501 --forwarder-port 5502
./build/remotelisten -f --raw --listener-ip 127.0.0.1 --listener-port 5502 \
  --server-ip 127.0.0.1 --server-port 5503 --pool-size 4
```

Each forwarder slot connects to the target server first and then to the listener. In Raw Mode, `--pool-size` caps concurrent client sessions and counts slots that are connecting or waiting for a client as part of the same total. A slot becomes available for reconnection after its two TCP connections close. The listener independently assigns idle forwarders in FIFO order, up to `--max-idle`. It closes new client connections when the queue is empty.

The target must tolerate pre-established TCP connections, delayed consumption, and prolonged periods without application responses. The listener buffers up to `--pre-read-limit` bytes per idle forwarder, then pauses reads so TCP can backpressure the target. Once paired, the client can send data immediately, and the listener forwards the buffered server bytes in order.

TCP FIN closes one direction of a stream. A FIN received before pairing is delivered to the client after any buffered data, while the reverse direction remains available. An orderly target disconnect looks like a half-close over TCP, so that connection may still be assigned to a client. When reads are paused, detection of FIN and reset can be delayed until reads resume. TCP keepalive may detect an unreachable peer over time.

## Options

| Flag | Mode | Description | Default |
| --- | --- | --- | --- |
| `-l` | Listener | Run in listener mode | — |
| `-f` | Forwarder | Run in forwarder mode | — |
| `-h`, `--help` | Both | Show usage and exit | — |
| `--raw` | Both | Relay application bytes without remotelisten authentication or session framing | Off |
| `-s`, `--secret <key>` | Both | Pre-shared authentication key | `REMOTELISTEN_SECRET` |
| `--secret-file <path>` | Both | Read a 1–4096 byte key from a file after stripping a trailing LF, CRLF, or CR | — |
| `-k`, `--keepalive <sec>` | Both | TCP keepalive idle time in seconds (`0` disables) | `15` |
| `--listen-ip`, `--listen-host` | Listener | Bind IP address or hostname | — |
| `--client-port` | Listener | Port accepting client connections | — |
| `--forwarder-port` | Listener | Port accepting forwarder connections | — |
| `--max-idle <N>` | Listener | Maximum queued idle forwarders (`1..4096`) | `1024` |
| `--pre-read-limit <bytes>` | Raw listener | Maximum buffered application data per idle forwarder (`1..262144`) | `65536` |
| `--listener-ip`, `--listener-host` | Forwarder | Listener IP address or hostname | — |
| `--listener-port` | Forwarder | Listener forwarder-port | — |
| `--server-ip`, `--server-host` | Forwarder | Target server IP address or hostname | — |
| `--server-port` | Forwarder | Target server port | — |
| `-p`, `--pool-size <N>` | Forwarder | Idle pool size in authenticated mode, total pool size in Raw Mode (`1..1024`) | `4` |

## Security Note

In authenticated mode, the listener and forwarder authenticate each other using an HMAC-SHA256 challenge and response (`RL01`). Use a high-entropy secret, such as 32 random bytes encoded as hex. `--secret-file` keeps the secret out of command-line arguments.

Raw Mode provides no remotelisten-level peer authentication, payload confidentiality, or cryptographic integrity protection. Use it on a trusted network or over an externally secured network such as WireGuard. In either mode, use an end-to-end encrypted protocol such as TLS or SSH if application payloads require end-to-end protection.
