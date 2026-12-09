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

Both the listener and forwarder require a shared authentication secret via `--secret <key>`, `--secret-file <path>`, or the `REMOTELISTEN_SECRET` environment variable. IPv4 addresses, IPv6 addresses, and DNS hostnames are supported.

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

## Options

| Flag | Mode | Description | Default |
| --- | --- | --- | --- |
| `-l` | Listener | Run in listener mode | — |
| `-f` | Forwarder | Run in forwarder mode | — |
| `-h`, `--help` | Both | Show usage and exit | — |
| `-s`, `--secret <key>` | Both | Pre-shared authentication key | `REMOTELISTEN_SECRET` |
| `--secret-file <path>` | Both | Read a 1–4096 byte key from a file after stripping a trailing LF, CRLF, or CR | — |
| `-k`, `--keepalive <sec>` | Both | TCP keepalive idle time in seconds (`0` disables) | `15` |
| `--listen-ip`, `--listen-host` | Listener | Bind IP address or hostname | — |
| `--client-port` | Listener | Port accepting client connections | — |
| `--forwarder-port` | Listener | Port accepting forwarder connections | — |
| `--max-idle <N>` | Listener | Maximum queued idle forwarders (`1..4096`) | `1024` |
| `--listener-ip`, `--listener-host` | Forwarder | Listener IP address or hostname | — |
| `--listener-port` | Forwarder | Listener forwarder-port | — |
| `--server-ip`, `--server-host` | Forwarder | Target server IP address or hostname | — |
| `--server-port` | Forwarder | Target server port | — |
| `-p`, `--pool-size <N>` | Forwarder | Idle connection pool size (`1..1024`) | `4` |

## Security Note

The listener and forwarder authenticate each other using an HMAC-SHA256 challenge and response (`RL01`). Use a high-entropy secret, such as 32 random bytes encoded as hex. `--secret-file` keeps the secret out of command-line arguments.

Application payloads travel over raw TCP. Use an end-to-end encrypted protocol such as TLS or SSH, or an encrypted tunnel such as WireGuard, for payload confidentiality and integrity.
