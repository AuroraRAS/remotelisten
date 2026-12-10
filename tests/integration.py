import contextlib
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


BINARY = sys.argv.pop(1)
LOOPBACK = "127.0.0.1"
SECRET = "integration-test-key"
TIMEOUT = 5


def bind(ip, port=0):
    sock = socket.socket(socket.AF_INET6 if ":" in ip else socket.AF_INET)
    try:
        sock.settimeout(TIMEOUT)
        sock.bind((ip, port))
    except OSError:
        sock.close()
        raise
    return sock


def free_ports(ip):
    with bind(ip) as client, bind(ip) as forwarder:
        return client.getsockname()[1], forwarder.getsockname()[1]


def listener_args(ip, client_port, forwarder_port):
    return ["-l", "--listen-host", ip, "--client-port", str(client_port),
            "--forwarder-port", str(forwarder_port)]


def forwarder_args(host, forwarder_port, target_port, pool_size=1):
    return ["-f", "--listener-host", host, "--listener-port", str(forwarder_port),
            "--server-host", host, "--server-port", str(target_port),
            "--pool-size", str(pool_size)]


def read_all(stream):
    with stream.makefile("rb") as reader:
        return reader.read()


def reset_on_close(stream):
    stream.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))


class Daemon:
    def __init__(self, process, log):
        self.process = process
        self.log = log

    def output(self):
        fd = self.log.fileno()
        return os.pread(fd, os.fstat(fd).st_size, 0).decode(errors="replace")

    def wait_for(self, message, count=1):
        deadline = time.monotonic() + TIMEOUT
        while time.monotonic() < deadline and self.process.poll() is None:
            if self.output().count(message) >= count:
                return
            time.sleep(0.01)
        raise AssertionError(f"Missing {message!r} in program output:\n{self.output()}")

    def rss_kib(self):
        status = Path(f"/proc/{self.process.pid}/status")
        if status.exists():
            for line in status.read_text().splitlines():
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
        return None

    def fd_count(self):
        fds = Path(f"/proc/{self.process.pid}/fd")
        return len(list(fds.iterdir())) if fds.exists() else None


class IntegrationTests(unittest.TestCase):
    @contextlib.contextmanager
    def daemon(self, args, *, env=None):
        with tempfile.TemporaryFile() as log:
            proc = subprocess.Popen([BINARY, *args], stdout=log, stderr=log, env=env)
            daemon = Daemon(proc, log)

            try:
                yield daemon
            finally:
                if proc.poll() is None:
                    proc.terminate()
                try:
                    proc.wait(timeout=TIMEOUT)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                    self.fail(f"Program failed to stop:\n{daemon.output()}")
                self.assertEqual(proc.returncode, 0, daemon.output())

    @contextlib.contextmanager
    def raw_relay(self, ip=LOOPBACK, *, pool_size=1, listener_options=()):
        env = os.environ.copy()
        env.pop("REMOTELISTEN_SECRET", None)
        with bind(ip) as target:
            client_port, forwarder_port = free_ports(ip)
            target.listen()
            args = listener_args(ip, client_port, forwarder_port)
            with self.daemon([*args, "--raw", *listener_options], env=env) as listener:
                listener.wait_for("Ready")
                args = forwarder_args(ip, forwarder_port, target.getsockname()[1], pool_size)
                with self.daemon([*args, "--raw"], env=env) as forwarder:
                    yield target, (ip, client_port), listener, forwarder

    def accept(self, target):
        server, _ = target.accept()
        server.settimeout(TIMEOUT)
        return server

    def test_help_and_secret_file_limits(self):
        help_result = subprocess.run([BINARY, "--help"], capture_output=True, timeout=TIMEOUT)
        self.assertEqual(help_result.returncode, 0)
        self.assertIn(b"Usage", help_result.stdout)

        args = listener_args(LOOPBACK, *free_ports(LOOPBACK))
        with tempfile.TemporaryDirectory() as tmp:
            key = Path(tmp) / "key"
            args += ["--secret-file", str(key)]
            valid = b"x" * 4096
            key.write_bytes(valid + b"\r\n")
            with self.daemon(args) as listener:
                listener.wait_for("Ready")

            for contents in (b"\r\n", valid + b"y", valid + b"\nlater data",
                             valid + b"\r\nlater data"):
                with self.subTest(length=len(contents)):
                    key.write_bytes(contents)
                    result = subprocess.run([BINARY, *args], capture_output=True, timeout=TIMEOUT)
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn(b"Secret file", result.stderr)

    def test_raw_cli_pre_read_limit_validation(self):
        args = listener_args(LOOPBACK, *free_ports(LOOPBACK))
        for options in (["--pre-read-limit", "1"],
                        ["--raw", "--pre-read-limit", "0"],
                        ["--raw", "--pre-read-limit", "262145"]):
            with self.subTest(options=options):
                result = subprocess.run([BINARY, *args, *options], capture_output=True,
                                        timeout=TIMEOUT)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(b"--pre-read-limit", result.stderr)

    def test_hostname_binds_both_ports_to_one_address(self):
        addresses = list(dict.fromkeys(
            result[4][0] for result in socket.getaddrinfo("localhost", None, type=socket.SOCK_STREAM)
        ))
        if len(addresses) < 2:
            self.skipTest("localhost resolves to a single address")
        first, second = addresses[:2]
        try:
            occupied = bind(first)
        except OSError as exc:
            self.skipTest(f"First localhost address unavailable: {exc}")
        with occupied:
            occupied.listen()
            client_port = occupied.getsockname()[1]
            try:
                with bind(second, client_port), bind(second) as free_forwarder:
                    forwarder_port = free_forwarder.getsockname()[1]
            except OSError as exc:
                self.skipTest(f"Second localhost address unavailable: {exc}")

            args = listener_args("localhost", client_port, forwarder_port)
            with self.daemon([*args, "--secret", SECRET]) as listener:
                listener.wait_for("Ready")
                with socket.create_connection((second, client_port), timeout=TIMEOUT):
                    pass
                with socket.create_connection((second, forwarder_port), timeout=TIMEOUT) as fwd:
                    with fwd.makefile("rb") as reader:
                        self.assertEqual(reader.read(4), b"RL01")

    def test_authentication_and_ipv4_streaming(self):
        client_port, forwarder_port = free_ports(LOOPBACK)
        with bind(LOOPBACK) as target:
            target.listen()
            fwd_args = forwarder_args("localhost", forwarder_port, target.getsockname()[1])
            args = listener_args(LOOPBACK, client_port, forwarder_port)
            with self.daemon(args, env={**os.environ, "REMOTELISTEN_SECRET": SECRET}) as listener:
                listener.wait_for("Ready")
                with self.daemon([*fwd_args, "--secret", "wrong-key"]) as wrong_forwarder:
                    wrong_forwarder.wait_for("Listener rejected authentication")

                with self.daemon([*fwd_args, "--secret", SECRET]) as forwarder:
                    forwarder.wait_for("Mutual authentication succeeded")
                    with socket.create_connection((LOOPBACK, client_port), timeout=TIMEOUT) as client:
                        client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 128 * 1024)
                        server, _ = target.accept()
                        with server, ThreadPoolExecutor(max_workers=1) as worker:
                            server.settimeout(TIMEOUT)
                            payload = b"request\x00" * 131072
                            reply = bytes(range(256)) * 32768

                            def serve():
                                request = read_all(server)
                                server.sendall(reply)
                                server.shutdown(socket.SHUT_WR)
                                return request

                            request = worker.submit(serve)
                            client.sendall(payload)
                            client.shutdown(socket.SHUT_WR)
                            time.sleep(0.1)
                            self.assertEqual(read_all(client), reply)
                            self.assertEqual(request.result(), payload)

    def test_forwarder_recovers_from_unavailable_listener_and_target(self):
        client_port, forwarder_port = free_ports(LOOPBACK)
        with bind(LOOPBACK) as target:
            fwd_args = forwarder_args(LOOPBACK, forwarder_port, target.getsockname()[1])
            args = listener_args(LOOPBACK, client_port, forwarder_port)
            with self.daemon([*fwd_args, "--secret", SECRET]) as forwarder:
                forwarder.wait_for("Scheduling reconnect")
                with self.daemon([*args, "--secret", SECRET]) as listener:
                    listener.wait_for("Ready")
                    forwarder.wait_for("Mutual authentication succeeded")
                    with socket.create_connection((LOOPBACK, client_port), timeout=TIMEOUT) as client:
                        self.assertEqual(client.recv(1), b"")

                    forwarder.wait_for("Mutual authentication succeeded", count=2)
                    target.listen()
                    with socket.create_connection((LOOPBACK, client_port), timeout=TIMEOUT) as client:
                        server, _ = target.accept()
                        with server:
                            server.sendall(b"recovered")
                            server.shutdown(socket.SHUT_WR)
                            self.assertEqual(read_all(client), b"recovered")

    def test_ipv6_server_half_closes_first(self):
        try:
            target = bind("::1")
        except OSError as exc:
            self.skipTest(f"IPv6 loopback unavailable: {exc}")
        with target:
            client_port, forwarder_port = free_ports("::1")
            target.listen()
            args = listener_args("::1", client_port, forwarder_port)
            with self.daemon([*args, "--secret", SECRET]) as listener:
                listener.wait_for("Ready")
                fwd_args = forwarder_args("::1", forwarder_port, target.getsockname()[1])
                with self.daemon([*fwd_args, "--secret", SECRET]) as forwarder:
                    forwarder.wait_for("Mutual authentication succeeded")
                    with socket.create_connection(("::1", client_port), timeout=TIMEOUT) as client:
                        server, _ = target.accept()
                        with server:
                            server.settimeout(TIMEOUT)
                            server.sendall(b"greeting")
                            server.shutdown(socket.SHUT_WR)
                            self.assertEqual(read_all(client), b"greeting")
                            client.sendall(b"response")
                            client.shutdown(socket.SHUT_WR)
                            self.assertEqual(read_all(server), b"response")

    def test_raw_server_first_fragmented_greeting_and_early_fin(self):
        with self.raw_relay(listener_options=("--pre-read-limit", "4096")) as relay:
            target, client_addr, listener, _ = relay
            with self.accept(target) as server:
                listener.wait_for("added to idle queue")
                fragments = (b"\x02", b"RL", b"01\x01\x03", bytes(range(256)))
                for fragment in fragments:
                    server.sendall(fragment)
                    time.sleep(0.02)
                server.shutdown(socket.SHUT_WR)
                listener.wait_for("[listener:fwd_idle] Connection read EOF")

                with socket.create_connection(client_addr, timeout=TIMEOUT) as client:
                    self.assertEqual(read_all(client), b"".join(fragments))
                    client.sendall(b"reply\x00\xff")
                    client.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(server), b"reply\x00\xff")

    def test_raw_client_first_then_server_replies_after_fin(self):
        with self.raw_relay() as (target, client_addr, listener, _):
            with self.accept(target) as server:
                listener.wait_for("added to idle queue")
                with socket.create_connection(client_addr, timeout=TIMEOUT) as client:
                    request = b"\x01\x02\x03RL01" + bytes(range(256)) * 1024
                    client.sendall(request)
                    client.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(server), request)
                    server.sendall(b"response")
                    server.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(client), b"response")

    def test_raw_simultaneous_bidirectional_streams(self):
        with self.raw_relay() as (target, client_addr, listener, _):
            with self.accept(target) as server:
                listener.wait_for("added to idle queue")
                with socket.create_connection(client_addr, timeout=TIMEOUT) as client:
                    payload = bytes(range(256)) * 16384
                    reply = payload[::-1]

                    def send(stream, data):
                        stream.sendall(data)
                        stream.shutdown(socket.SHUT_WR)

                    with ThreadPoolExecutor(max_workers=3) as workers:
                        request_writer = workers.submit(send, client, payload)
                        reply_writer = workers.submit(send, server, reply)
                        server_reader = workers.submit(read_all, server)
                        self.assertEqual(read_all(client), reply)
                        self.assertEqual(server_reader.result(), payload)
                        request_writer.result()
                        reply_writer.result()

    def test_raw_large_unidirectional_stream_is_backpressured_before_pairing(self):
        chunk_size = 64 * 1024
        chunk_count = 512

        def chunk(index):
            return index.to_bytes(4, "big") * (chunk_size // 4)

        with self.raw_relay(listener_options=("--pre-read-limit", str(4 * chunk_size))) as relay:
            target, client_addr, listener, forwarder = relay
            with self.accept(target) as server, ThreadPoolExecutor(max_workers=1) as worker:
                listener.wait_for("added to idle queue")
                forwarder.wait_for("Raw relay established")
                before = [daemon.rss_kib() for daemon in (listener, forwarder)]
                server.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 128 * 1024)
                started = threading.Event()

                def send_stream():
                    for index in range(chunk_count):
                        server.sendall(chunk(index))
                        if index == 3:
                            started.set()
                    server.shutdown(socket.SHUT_WR)

                sender = worker.submit(send_stream)
                self.assertTrue(started.wait(TIMEOUT))
                time.sleep(0.25)
                self.assertFalse(sender.done(), "Server drained its 32 MiB stream without a client")
                for daemon, initial in zip((listener, forwarder), before):
                    if initial is not None:
                        self.assertLess(daemon.rss_kib() - initial, 8 * 1024)

                with socket.create_connection(client_addr, timeout=TIMEOUT) as client:
                    with client.makefile("rb") as reader:
                        for index in range(chunk_count):
                            self.assertTrue(reader.read(chunk_size) == chunk(index),
                                            f"Stream corrupted at chunk {index}")
                        self.assertEqual(reader.read(1), b"")
                    client.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(server), b"")
                sender.result()

    def test_raw_listener_wire_fifo_and_max_idle(self):
        client_port, forwarder_port = free_ports(LOOPBACK)
        args = listener_args(LOOPBACK, client_port, forwarder_port)
        with self.daemon([*args, "--raw", "--max-idle", "2",
                          "--pre-read-limit", "3"]) as listener:
            listener.wait_for("Ready")
            fwd_addr = (LOOPBACK, forwarder_port)
            with socket.create_connection(fwd_addr, timeout=TIMEOUT) as first:
                listener.wait_for("added to idle queue")
                with socket.create_connection(fwd_addr, timeout=TIMEOUT) as second:
                    listener.wait_for("added to idle queue", count=2)
                    with socket.create_connection(fwd_addr, timeout=TIMEOUT) as excess:
                        listener.wait_for("Max idle forwarders (2) reached")
                        try:
                            self.assertEqual(excess.recv(1), b"")
                        except ConnectionResetError:
                            pass

                    greetings = (b"\x03RL01\x00", b"\x02RL01\xff")
                    for peer, greeting in zip((first, second), greetings):
                        peer.sendall(greeting)
                        peer.shutdown(socket.SHUT_WR)
                    for peer, greeting in zip((first, second), greetings):
                        with socket.create_connection((LOOPBACK, client_port),
                                                      timeout=TIMEOUT) as client:
                            self.assertEqual(read_all(client), greeting)
                            client.sendall(b"\x01client")
                            client.shutdown(socket.SHUT_WR)
                            self.assertEqual(read_all(peer), b"\x01client")

    def test_raw_forwarder_wire_is_application_bytes_only(self):
        with bind(LOOPBACK) as target, bind(LOOPBACK) as wire:
            target.listen()
            wire.listen()
            args = forwarder_args(LOOPBACK, wire.getsockname()[1], target.getsockname()[1])
            with self.daemon([*args, "--raw"]):
                with self.accept(target) as server, self.accept(wire) as listener:
                    server.sendall(b"\x02RL01\x03\x00")
                    server.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(listener), b"\x02RL01\x03\x00")
                    listener.sendall(b"\x01\x00\xffRL01")
                    listener.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(server), b"\x01\x00\xffRL01")

    def test_raw_server_reset_before_client_assignment(self):
        with self.raw_relay() as (target, client_addr, listener, forwarder):
            with self.accept(target) as server:
                listener.wait_for("added to idle queue")
                server.sendall(b"stale data")
                reset_on_close(server)

            forwarder.wait_for("Scheduling reconnect")
            listener.wait_for("read error")
            with self.accept(target) as replacement:
                listener.wait_for("added to idle queue", count=2)
                with socket.create_connection(client_addr, timeout=TIMEOUT) as client:
                    replacement.sendall(b"fresh data")
                    replacement.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(client), b"fresh data")

    def test_raw_orderly_server_disconnect_before_client_assignment(self):
        with self.raw_relay() as (target, client_addr, listener, _):
            with self.accept(target) as server:
                listener.wait_for("added to idle queue")
                server.sendall(b"last message")

            listener.wait_for("[listener:fwd_idle] Connection read EOF")
            with socket.create_connection(client_addr, timeout=TIMEOUT) as client:
                self.assertEqual(read_all(client), b"last message")
                client.shutdown(socket.SHUT_WR)
            with self.accept(target):
                listener.wait_for("added to idle queue", count=2)

    def test_raw_client_reset_during_server_stream(self):
        with self.raw_relay() as (target, client_addr, listener, forwarder):
            with self.accept(target) as server, ThreadPoolExecutor(max_workers=1) as worker:
                listener.wait_for("added to idle queue")
                server.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 128 * 1024)
                with socket.create_connection(client_addr, timeout=TIMEOUT) as client:
                    def send_stream():
                        chunk = b"x" * (64 * 1024)
                        with self.assertRaises((ConnectionResetError, BrokenPipeError)):
                            for _ in range(512):
                                server.sendall(chunk)

                    sender = worker.submit(send_stream)
                    self.assertEqual(client.recv(1), b"x")
                    reset_on_close(client)

                sender.result()
                forwarder.wait_for("Scheduling reconnect")
                with self.accept(target) as replacement:
                    listener.wait_for("added to idle queue", count=2)
                    with socket.create_connection(client_addr, timeout=TIMEOUT) as probe:
                        probe.sendall(b"new request")
                        probe.shutdown(socket.SHUT_WR)
                        self.assertEqual(read_all(replacement), b"new request")
                        replacement.sendall(b"new response")
                        replacement.shutdown(socket.SHUT_WR)
                        self.assertEqual(read_all(probe), b"new response")

    def test_raw_fixed_pool_capacity_and_repeated_replenishment(self):
        with self.raw_relay(pool_size=2) as (target, client_addr, listener, forwarder):
            with self.accept(target) as server_a, self.accept(target) as server_b:
                listener.wait_for("added to idle queue", count=2)
                forwarder.wait_for("Raw relay established", count=2)
                listener_fds = listener.fd_count()
                forwarder_fds = forwarder.fd_count()
                server_a.sendall(b"a")
                server_b.sendall(b"b")

                with socket.create_connection(client_addr, timeout=TIMEOUT) as client_a, \
                     socket.create_connection(client_addr, timeout=TIMEOUT) as client_b:
                    clients = {client.recv(1): client for client in (client_a, client_b)}
                    self.assertEqual(set(clients), {b"a", b"b"})
                    with socket.create_connection(client_addr, timeout=TIMEOUT) as excess:
                        self.assertEqual(excess.recv(1), b"")
                    target.settimeout(0.25)
                    with self.assertRaises(socket.timeout):
                        target.accept()
                    target.settimeout(TIMEOUT)

                    clients[b"a"].shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(server_a), b"")
                    server_a.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(clients[b"a"]), b"")

                    for index in range(24):
                        with self.accept(target) as replacement:
                            listener.wait_for("added to idle queue", count=index + 3)
                            forwarder.wait_for("Raw relay established", count=index + 3)
                            if listener_fds is not None:
                                self.assertEqual(listener.fd_count(), listener_fds + 1)
                            if forwarder_fds is not None:
                                self.assertEqual(forwarder.fd_count(), forwarder_fds)
                            with socket.create_connection(client_addr, timeout=TIMEOUT) as fresh:
                                data = bytes([index]) * 4096
                                replacement.sendall(data)
                                replacement.shutdown(socket.SHUT_WR)
                                self.assertEqual(read_all(fresh), data)
                                fresh.shutdown(socket.SHUT_WR)
                                self.assertEqual(read_all(replacement), b"")

                    clients[b"b"].sendall(b"still connected")
                    clients[b"b"].shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(server_b), b"still connected")

    def test_raw_recovers_from_target_and_listener_unavailability(self):
        with bind(LOOPBACK) as target:
            client_port, forwarder_port = free_ports(LOOPBACK)
            fwd = forwarder_args(LOOPBACK, forwarder_port, target.getsockname()[1])
            lst = listener_args(LOOPBACK, client_port, forwarder_port)
            with self.daemon([*fwd, "--raw"]) as forwarder:
                forwarder.wait_for("Failed to connect to target server")
                self.assertNotIn("Attempting connection to listener", forwarder.output())

                target.listen()
                with self.accept(target) as server:
                    forwarder.wait_for("failed to connect to listener")
                    with self.assertRaises(ConnectionResetError):
                        server.recv(1)

                def accept_request(listener, sockets, payload):
                    listener.wait_for("added to idle queue")
                    client = sockets.enter_context(socket.create_connection(
                        (LOOPBACK, client_port), timeout=TIMEOUT))
                    client.sendall(payload)
                    # Attempts made while the listener was down can still be in the accept queue.
                    while True:
                        server = sockets.enter_context(self.accept(target))
                        try:
                            with server.makefile("rb") as reader:
                                self.assertEqual(reader.read(len(payload)), payload)
                            return server
                        except ConnectionResetError:
                            server.close()

                with contextlib.ExitStack() as sockets:
                    with self.daemon([*lst, "--raw"]) as listener:
                        server = accept_request(listener, sockets, b"after startup")
                    with self.assertRaises(ConnectionResetError):
                        server.recv(1)
                    with self.daemon([*lst, "--raw"]) as listener:
                        accept_request(listener, sockets, b"after restart")

    @unittest.skipUnless(sys.platform.startswith("linux"), "requires Linux TCP backlog behavior")
    def test_raw_shutdown_cancels_pending_listener_connection(self):
        with bind(LOOPBACK) as target, bind(LOOPBACK) as wire, contextlib.ExitStack() as servers:
            target.listen()
            wire.listen(0)
            # Fill the accept queue so the second dial remains in progress.
            with socket.create_connection(wire.getsockname(), timeout=TIMEOUT):
                args = forwarder_args(LOOPBACK, wire.getsockname()[1], target.getsockname()[1])
                with self.daemon([*args, "--raw"]) as forwarder:
                    server = servers.enter_context(self.accept(target))
                    forwarder.wait_for("Attempting connection to listener")
                    server.settimeout(0.2)
                    with self.assertRaises(socket.timeout):
                        server.recv(1)
                    self.assertNotIn("Raw relay established", forwarder.output())
                server.settimeout(TIMEOUT)
                with self.assertRaises(ConnectionResetError):
                    server.recv(1)

    def test_raw_ipv6(self):
        try:
            with bind("::1"):
                pass
        except OSError as exc:
            self.skipTest(f"IPv6 loopback unavailable: {exc}")

        with self.raw_relay("::1") as (target, client_addr, listener, _):
            with self.accept(target) as server:
                listener.wait_for("added to idle queue")
                with socket.create_connection(client_addr, timeout=TIMEOUT) as client:
                    client.sendall(b"ipv6")
                    client.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(server), b"ipv6")
                    server.sendall(b"okay")
                    server.shutdown(socket.SHUT_WR)
                    self.assertEqual(read_all(client), b"okay")


if __name__ == "__main__":
    unittest.main(verbosity=2)
