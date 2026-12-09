import contextlib
import os
import socket
import subprocess
import sys
import tempfile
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


def forwarder_args(host, forwarder_port, target_port):
    return ["-f", "--listener-host", host, "--listener-port", str(forwarder_port),
            "--server-host", host, "--server-port", str(target_port), "--pool-size", "1"]


def read_all(stream):
    with stream.makefile("rb") as reader:
        return reader.read()


class IntegrationTests(unittest.TestCase):
    @contextlib.contextmanager
    def daemon(self, args, *, env=None):
        with tempfile.TemporaryFile() as log:
            proc = subprocess.Popen([BINARY, *args], stdout=log, stderr=log, env=env)

            def output():
                return os.pread(log.fileno(), os.fstat(log.fileno()).st_size, 0).decode(
                    errors="replace"
                )

            def wait_for(message, count=1):
                deadline = time.monotonic() + TIMEOUT
                while time.monotonic() < deadline and proc.poll() is None:
                    if output().count(message) >= count:
                        return
                    time.sleep(0.01)
                self.fail(f"Missing {message!r} in program output:\n{output()}")

            try:
                yield wait_for
            finally:
                if proc.poll() is None:
                    proc.terminate()
                try:
                    proc.wait(timeout=TIMEOUT)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                    self.fail(f"Program failed to stop:\n{output()}")
                self.assertEqual(proc.returncode, 0, output())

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
                listener("Ready")

            for contents in (b"\r\n", valid + b"y", valid + b"\nlater data",
                             valid + b"\r\nlater data"):
                with self.subTest(length=len(contents)):
                    key.write_bytes(contents)
                    result = subprocess.run([BINARY, *args], capture_output=True, timeout=TIMEOUT)
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn(b"Secret file", result.stderr)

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
                listener("Ready")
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
                listener("Ready")
                with self.daemon([*fwd_args, "--secret", "wrong-key"]) as wrong_forwarder:
                    wrong_forwarder("Listener rejected authentication")

                with self.daemon([*fwd_args, "--secret", SECRET]) as forwarder:
                    forwarder("Mutual authentication succeeded")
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
                forwarder("Scheduling reconnect")
                with self.daemon([*args, "--secret", SECRET]) as listener:
                    listener("Ready")
                    forwarder("Mutual authentication succeeded")
                    with socket.create_connection((LOOPBACK, client_port), timeout=TIMEOUT) as client:
                        self.assertEqual(client.recv(1), b"")

                    forwarder("Mutual authentication succeeded", count=2)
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
                listener("Ready")
                fwd_args = forwarder_args("::1", forwarder_port, target.getsockname()[1])
                with self.daemon([*fwd_args, "--secret", SECRET]) as forwarder:
                    forwarder("Mutual authentication succeeded")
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


if __name__ == "__main__":
    unittest.main(verbosity=2)
