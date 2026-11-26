"""Test Linux device binding and policy routing in disposable network namespaces."""

import json
import os
import select
import shutil
import socket
import subprocess
import sys

SKIP = 77
REMOTE = "192.0.2.99"
LAN_ADDRESS = "192.0.2.20"
LAN = "mc-lan"
PORT = "32100"


def run(*command, **options):
    return subprocess.run(command, text=True, capture_output=True, timeout=10, **options)


def unavailable(stderr):
    return any(message in stderr for message in ("Operation not permitted", "Permission denied",
                                                 "Operation not supported"))


def checked(*command, **options):
    result = run(*command, **options)
    assert result.returncode == 0, (command, result.stderr)
    return result.stdout


def peer():
    print("namespace ready", flush=True)
    if not sys.stdin.readline():
        return 1
    checked("ip", "addr", "add", f"{REMOTE}/24", "dev", "mc-peer")
    checked("ip", "link", "set", "mc-peer", "up")
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
        receiver.bind((REMOTE, int(PORT)))
        print("receiver ready", flush=True)
        while True:
            packet, source = receiver.recvfrom(4096)
            if len(packet) == 5 and packet[0] == 2:
                receiver.sendto(bytes(12) + b"G", source)


def exercise(probe, gui_test, test):
    check = run("ip", "link", "add", LAN, "type", "veth", "peer", "name", "mc-peer")
    if check.returncode and unavailable(check.stderr):
        print(f"SKIP: veth creation unavailable: {check.stderr.strip()}")
        return SKIP
    assert check.returncode == 0, check.stderr
    checked("ip", "link", "add", "mc-vpn", "type", "veth", "peer", "name", "mc-vpn-peer")
    for interface in (LAN, "mc-vpn", "mc-vpn-peer"):
        checked("ip", "link", "set", interface, "up")
    checked("ip", "addr", "add", "198.51.100.20/32", "dev", LAN)
    checked("ip", "addr", "add", f"{LAN_ADDRESS}/32", "dev", LAN)
    checked("ip", "addr", "add", "203.0.113.10/24", "dev", "mc-vpn")
    checked("ip", "route", "add", "default", "dev", "mc-vpn")
    checked("ip", "route", "add", REMOTE, "dev", LAN, "src", LAN_ADDRESS, "table", "100")
    checked("ip", "rule", "add", "pref", "100", "oif", LAN, "lookup", "100")
    # A source rule also lets reverse-path filtering find the LAN reply route.
    checked("ip", "rule", "add", "pref", "101", "from", LAN_ADDRESS, "lookup", "100")

    with subprocess.Popen(("unshare", "--net", sys.executable, __file__, "--peer"),
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as receiver:
        try:
            assert select.select([receiver.stdout], [], [], 5)[0], "peer namespace did not start"
            assert receiver.stdout.readline().strip() == "namespace ready"
            checked("ip", "link", "set", "mc-peer", "netns", str(receiver.pid))
            receiver.stdin.write("start\n")
            receiver.stdin.flush()
            assert select.select([receiver.stdout], [], [], 5)[0], "peer did not start listening"
            assert receiver.stdout.readline().strip() == "receiver ready"
            automatic = json.loads(checked("ip", "-j", "route", "get", REMOTE))[0]
            explicit = json.loads(checked("ip", "-j", "route", "get", REMOTE, "oif", LAN))[0]
            assert automatic["dev"] == "mc-vpn" and explicit["dev"] == LAN
            assert explicit["prefsrc"] == LAN_ADDRESS

            if test == "firewall":
                rules = ("table inet mistercast_test { chain output { type filter hook output "
                         f'priority 0; policy accept; oifname "{LAN}" ip daddr {REMOTE} '
                         f"udp dport {PORT} drop; }} }}\n")
                nft = run("nft", "-f", "-", input=rules)
                if nft.returncode and unavailable(nft.stderr):
                    print(f"SKIP: nftables unavailable: {nft.stderr.strip()}")
                    return SKIP
                assert nft.returncode == 0, nft.stderr
                blocked = run(probe, REMOTE, LAN)
                assert blocked.returncode == 1 and "firewall" in blocked.stderr, blocked
                checked("nft", "delete", "table", "inet", "mistercast_test")
            else:
                routed = run(probe, REMOTE, "")
                assert routed.returncode == 1, routed
                env = dict(os.environ, QT_QPA_PLATFORM="offscreen", MISTERCAST_TEST_ADAPTER=LAN)
                checked(gui_test, "networkAdapterSelection", env=env)

            source = checked(probe, REMOTE, LAN)
            assert source.startswith(f"{LAN_ADDRESS}:") and source.rstrip().endswith(f"{REMOTE}:{PORT}"), source
            if test == "routing":
                checked("ip", "rule", "add", "pref", "99", "oif", LAN, "prohibit")
                rejected = run(probe, REMOTE, LAN)
                assert rejected.returncode == 1 and "No usable route" in rejected.stderr, rejected
                checked("ip", "rule", "del", "pref", "99")
                checked("ip", "addr", "flush", "dev", LAN)
                no_address = run(probe, REMOTE, LAN)
                assert no_address.returncode == 1 and "no usable IPv4 address" in no_address.stderr, no_address
                checked("ip", "link", "set", LAN, "down")
                down = run(probe, REMOTE, LAN)
                assert down.returncode == 1 and "is down" in down.stderr, down
        finally:
            receiver.terminate()
    return 0


if __name__ == "__main__":
    if sys.argv[1] == "--peer":
        sys.exit(peer())
    if sys.argv[1] == "--inside":
        sys.exit(exercise(*sys.argv[2:]))
    test = sys.argv[-1]
    for program in ("ip", "unshare"):
        if not shutil.which(program):
            print(f"SKIP: {program} unavailable")
            sys.exit(SKIP)
    check = run("unshare", "--user", "--map-root-user", "--net", "ip", "link", "show")
    if check.returncode and unavailable(check.stderr):
        print(f"SKIP: network namespace setup unavailable: {check.stderr.strip()}")
        sys.exit(SKIP)
    assert check.returncode == 0, check.stderr
    if test == "firewall" and not shutil.which("nft"):
        print("SKIP: nft unavailable")
        sys.exit(SKIP)
    result = subprocess.run(("unshare", "--user", "--map-root-user", "--net", sys.executable,
                             __file__, "--inside", *sys.argv[1:]), timeout=25)
    sys.exit(result.returncode)
