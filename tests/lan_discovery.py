"""LAN discovery, explicit URL clone and MCP integration using disposable stores.

python tests/lan_discovery.py path/to/hs.exe path/to/hshub.exe
No firewall changes or administrator prompts. No deployed stores are opened.
"""
import contextlib
import json
import os
from pathlib import Path
import socket
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

HS, HUB = (str(Path(p).resolve()) for p in sys.argv[1:3])
ENV = {k: v for k, v in os.environ.items() if not k.startswith("HS_")}
FLAGS = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
HTTP = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def port(kind):
    with socket.socket(socket.AF_INET, kind) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def run(binary, *args, cwd=None, env=ENV, ok=True):
    result = subprocess.run([binary, *map(str, args)], cwd=cwd, env=env, text=True,
                            capture_output=True, timeout=15, creationflags=FLAGS)
    if ok:
        assert result.returncode == 0, result.stderr
    return result


def discover(udp, bare=False):
    args = [] if bare else ["discover"]
    return json.loads(run(HS, *args, "--discovery-port", udp, "--wait-ms", 700, "--json").stdout)["hubs"]


@contextlib.contextmanager
def server(root, tcp, udp, *args, env=ENV):
    with (root / f"server-{tcp}.log").open("w+") as log:
        process = subprocess.Popen([HUB, "serve", "--root", str(root / "hub"), "--port", str(tcp),
                                    "--discovery-port", str(udp), "--no-firewall", *args],
                                   env=env, stdout=log, stderr=log, creationflags=FLAGS)
        try:
            for _ in range(100):
                if process.poll() is not None:
                    log.seek(0)
                    raise AssertionError(log.read())
                try:
                    with HTTP.open(f"http://127.0.0.1:{tcp}/api/projects", timeout=.2):
                        break
                except urllib.error.HTTPError as error:
                    if error.code == 401:
                        break
                except (OSError, urllib.error.URLError):
                    pass
                time.sleep(.05)
            else:
                raise AssertionError("server did not become ready")
            yield process
        finally:
            process.terminate()
            process.wait(timeout=10)


def fake_advertisements():
    """Two distinct advertised hubs, duplicates, malformed replies and hostile metadata."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        udp = sock.getsockname()[1]
        sock.settimeout(.1)
        stop = threading.Event()
        failures = []

        def reply():
            while not stop.is_set():
                try:
                    raw, sender = sock.recvfrom(2048)
                except socket.timeout:
                    continue
                query = json.loads(raw)
                if set(query) != {"service", "version", "nonce"}:
                    failures.append("discovery leaked extra data")
                base = {"service": "hashstash-hub", "version": 1, "nonce": query["nonce"],
                        "hostname": "test-pc", "port": 12345, "instance": "a" * 32,
                        "token_required": False, "url": "http://outside.example/ignored"}
                sock.sendto(b"not JSON", sender)
                sock.sendto(b"x" * 1100, sender)
                for value in [dict(base, nonce="b" * 32), dict(base, port=70000),
                              dict(base, hostname="bad\ninjected"), base, base,
                              dict(base, port=12346, instance="b" * 32)]:
                    sock.sendto(json.dumps(value).encode(), sender)

        thread = threading.Thread(target=reply)
        thread.start()
        try:
            env = dict(ENV, HS_TOKEN="must-not-leak", HS_WORK_KEY="must-not-leak")
            hubs = json.loads(run(HS, "discover", "--discovery-port", udp, "--wait-ms", 700,
                                  "--json", env=env).stdout)["hubs"]
            assert len(hubs) == 2, hubs
            assert {h["url"] for h in hubs} == {"http://127.0.0.1:12345", "http://127.0.0.1:12346"}
            assert not failures, failures
        finally:
            stop.set()
            thread.join(timeout=2)


def announced(tcp):
    """Hubs a plain hs discover finds on this HTTP port. The test hub's discovery port is
    not the default one, so only multicast DNS can find it."""
    hubs = json.loads(run(HS, "discover", "--wait-ms", 1500, "--json").stdout)["hubs"]
    return [h for h in hubs if h["port"] == tcp]


def multicast_loops_back():
    """Whether this machine delivers its own multicast back to itself. A sandbox, or
    on macOS a process without Local Network permission (such as a CI runner's
    service), may not; mDNS cannot work there, so it cannot be tested there."""
    group = "224.0.0.251"
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as rx, \
                socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as tx:
            rx.bind(("", 0))
            rx.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP,
                          struct.pack("4s4s", socket.inet_aton(group), socket.inet_aton("0.0.0.0")))
            rx.settimeout(1)
            tx.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 1)
            tx.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
            tx.sendto(b"hashstash-probe", (group, rx.getsockname()[1]))
            return rx.recvfrom(64)[0] == b"hashstash-probe"
    except OSError:
        return False


def mdns_discovery(root, tcp, udp):
    if not multicast_loops_back():
        print("SKIP: this machine does not deliver multicast to itself, so mDNS cannot be tested here")
        return
    with server(root, tcp, udp, "--name", "mdns-test") as process:
        log = (root / f"server-{tcp}.log").read_text()
        if "mDNS: not available" in log:
            print("SKIP: multicast DNS is not available on this machine")
            return
        found = announced(tcp)
        # One hub, one row: a machine with several network adapters (a virtual switch,
        # Ethernet and Wi-Fi) hears it on each, and its other addresses go in other_urls.
        assert len(found) == 1, found
        assert found[0]["hostname"] == "mdns-test", found
        assert found[0]["mdns_name"] == f"Hashstash hub on mdns-test (port {tcp})", found
        assert found[0]["url"] not in found[0]["other_urls"], found
        for url in [found[0]["url"], *found[0]["other_urls"]]:
            with HTTP.open(url + "/api/projects", timeout=3) as reply:
                assert json.load(reply)["projects"] == ["demo"]
    with server(root, tcp, udp, "--name", "mdns-test", "--no-mdns"):
        assert announced(tcp) == [], "--no-mdns must not announce"
    with server(root, tcp, udp, "--name", "mdns-test", env=dict(ENV, HS_HUB_NO_MDNS="1")):
        assert announced(tcp) == [], "HS_HUB_NO_MDNS must not announce"


def main():
    fake_advertisements()
    with tempfile.TemporaryDirectory(prefix="hs_lan_") as directory:
        root = Path(directory)
        run(HUB, "create", "demo", "--root", root / "hub")
        tcp, udp = port(socket.SOCK_STREAM), port(socket.SOCK_DGRAM)
        with server(root, tcp, udp, "--name", "lan-test"):
            hubs = discover(udp, bare=True)
            assert len(hubs) == 1, hubs
            hub = hubs[0]
            assert hub["hostname"] == "lan-test" and hub["port"] == tcp
            assert isinstance(hub["other_urls"], list) and hub["url"] not in hub["other_urls"], hub
            assert hub["mcp_url_template"] == hub["url"] + "/mcp/{project}"
            with HTTP.open(hub["projects_url"], timeout=3) as reply:
                assert json.load(reply)["projects"] == ["demo"]
            # Explicit URL clone never depends on discovery or modifies another origin.
            run(HS, "clone", f"http://127.0.0.1:{tcp}/demo", root / "clone")
            assert f"http://127.0.0.1:{tcp}/demo" in run(HS, "remote", cwd=root / "clone").stdout
            run(HS, "pull", cwd=root / "clone")
            request = urllib.request.Request(f"http://127.0.0.1:{tcp}/mcp/demo",
                json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                            "params": {"protocolVersion": "2025-06-18", "capabilities": {},
                                       "clientInfo": {"name": "lan-test", "version": "1"}}}).encode(),
                {"Content-Type": "application/json"})
            with HTTP.open(request, timeout=3) as reply:
                assert "serverInfo" in json.load(reply)["result"]
            # Advertising must fail cleanly if the discovery port is already in use.
            failed = run(HUB, "serve", "--root", root / "collision", "--port", port(socket.SOCK_STREAM),
                         "--discovery-port", udp, "--no-firewall", ok=False)
            assert failed.returncode != 0 and "discovery UDP port" in failed.stderr
        assert discover(udp) == []
        mdns_discovery(root, tcp, udp)
        with server(root, tcp, udp, "--host", "127.0.0.1"):
            assert discover(udp) == []
        with server(root, tcp, udp, "--no-discovery"):
            assert discover(udp) == []
        with server(root, tcp, udp, "--token", "test-token", env=dict(ENV, HS_HUB_NAME="env-name")):
            hubs = discover(udp)
            assert hubs[0]["hostname"] == "env-name" and hubs[0]["token_required"]
            try:
                HTTP.open(f"http://127.0.0.1:{tcp}/api/projects")
                raise AssertionError("token protection was bypassed")
            except urllib.error.HTTPError as error:
                assert error.code == 401
        for args in [("--port", "70000"), ("--port", "7420bad"), ("--name", "bad/name")]:
            assert run(HUB, "serve", "--root", root / "invalid", "--no-firewall", *args, ok=False).returncode != 0
        if os.name == "nt":
            import ctypes
            if not ctypes.windll.shell32.IsUserAnAdmin():
                # A fresh path cannot reuse a previous allow rule. Do not show UAC.
                isolated = root / "firewall-check.exe"
                shutil.copy2(HUB, isolated)
                failed = run(str(isolated), "serve", "--root", root / "denied", "--no-elevate", ok=False)
                assert failed.returncode != 0 and "firewall setup failed" in failed.stderr, failed
                assert not (root / "denied").exists(), "permission failure must precede store/listener startup"
    print("PASS: LAN discovery, multicast DNS, multiple advertisements, malformed replies, startup overrides, URL clone/pull and MCP")


if __name__ == "__main__":
    main()
