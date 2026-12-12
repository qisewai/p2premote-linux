"""Run the installed host helper in private mount, user and network namespaces."""
import json
import os
from pathlib import Path
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def enter_namespace(binary, directory, gui):
    unshare = ["unshare", "--map-root-user", "--mount", "--net", "--propagation", "private"]
    if (not gui.is_relative_to("/usr/local") or not shutil.which("unshare")
            or subprocess.run(unshare + ["true"]).returncode):
        return 77
    directory = Path(directory)
    host = directory / binary.name
    shutil.copy2(binary, host)
    (directory / "lib").symlink_to(binary.parent / "lib")
    units = directory / "units"
    units.mkdir(mode=0o755)
    units.chmod(0o755)
    unit = "p2premote-host.service"
    shutil.copyfile(binary.parent / unit, units / unit)
    (units / unit).chmod(0o644)
    ctl = directory / "systemctl"
    ctl.write_text("""#!/bin/sh
set -eu
printf '%s\n' "$1" >> /run/systemctl-actions
case "$1" in
daemon-reload) exit 0 ;;
is-enabled) test -e "/run/$3.enabled" ;;
is-active) test -e "/run/$3.active" || exit 3 ;;
enable) touch "/run/$3.enabled" ;;
start|restart) test ! -e /run/fail-start && touch "/run/$3.active" ;;
disable) test ! -e /run/fail-stop || exit 1
         rm -f "/run/$3.enabled"; if test "$2" = --now; then rm -f "/run/$3.active"; fi ;;
stop) rm -f "/run/$3.active" ;;
*) exit 1 ;;
esac
""")
    ctl.chmod(0o755)
    setup = """
        mount -t tmpfs tmpfs /etc
        mount -t tmpfs tmpfs /run
        mount -t tmpfs tmpfs /var/lib
        mount -t tmpfs tmpfs /usr/local
        mkdir -p /run/lock /run/systemd/seats /etc/systemd/system
        printf 'ACTIVE=test\nACTIVE_UID=0\n' > /run/systemd/seats/seat0
        install -D -m 0755 /usr/bin/python3 "$4"
        mount --bind "$1" /usr/bin/systemctl
        ip link set lo up
        exec "$4" "$2" --inside "$3" "$4"
    """
    return subprocess.run(unshare + ["sh", "-ec", setup, "test", str(ctl), __file__, str(host), str(gui)],
                          env=dict(os.environ, TEST_PARENT_MNT=os.readlink("/proc/self/ns/mnt"),
                                   TEST_PARENT_NET=os.readlink("/proc/self/ns/net"))).returncode


def start_client(gui):
    client = subprocess.Popen([gui, __file__, "--client"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
    assert client.stdout.readline() == b"ready\n"
    return client


def exercise(host, gui):
    config = Path("/etc/p2premote")
    units = Path("/etc/systemd/system")
    def run(command, payload="", success=True):
        rc = subprocess.run([host, command], input=payload.encode()).returncode
        assert (rc == 0) == success, (command, rc)

    server = socket.socket()
    server.bind(("127.0.0.1", 0))
    server.listen()
    server.settimeout(4)
    device = "D" * 24
    cloud = json.dumps(dict(server=f"http://127.0.0.1:{server.getsockname()[1]}", user="test",
                            password="test-fixture", installationId="I" * 43, deviceId=device))

    # A failing second step must restore a clean installation.
    Path("/run/fail-start").touch()
    run("--install-host-service", "port-forward=disabled\n" + cloud, success=False)
    assert not list(units.iterdir()) and not list(config.iterdir())
    assert not list(Path("/run").glob("*.enabled"))
    Path("/run/fail-start").unlink()

    run("--install-host-service", "port-forward=disabled\n" + cloud)
    assert (config / "port-forward.disabled").exists()
    run("--enable-port-forward")
    assert not (config / "port-forward.disabled").exists()
    run("--disable-port-forward")
    assert (config / "port-forward.disabled").exists()
    assert (config / "host.enabled").exists() and not (config / "host.unattended").exists()
    before = (config / "cloud-host.conf").read_bytes()
    run("--enable-service", "43888\nfixture-code\n")
    lan = (config / "host.conf").read_bytes()
    # An old unattended preference must not start a listener.
    (config / "host.unattended").touch()
    encoder_preference = config / "host.hardware-encoding"
    assert not encoder_preference.exists()
    systemctl_actions = Path("/run/systemctl-actions")
    host_actions = systemctl_actions.read_bytes()
    run("--enable-hardware-encoding")
    assert encoder_preference.read_bytes() == b"1\n"
    run("--disable-hardware-encoding")
    assert not encoder_preference.exists()
    run("--enable-hardware-encoding")
    assert systemctl_actions.read_bytes() == host_actions

    # The service stays dormant until the verified GUI starts and discards a
    # pending login if that GUI exits before the server answers.
    code_file = config / "connection-code.conf"
    expires_at = int(time.time()) + 6
    initial_code = f"fixture-code\n{expires_at}\n"
    run("--set-connection-code", initial_code)
    env = dict(os.environ, LOGS_DIRECTORY=str(host.parent), NO_PROXY="127.0.0.1")
    status = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    status.bind("/run/notify")
    status.settimeout(4)
    env["NOTIFY_SOCKET"] = "/run/notify"
    process = subprocess.Popen([host, "--system-service"], env=env)
    client = None

    def wait_for_state(state):
        while state not in status.recv(1024):
            pass

    def assert_no_login(message):
        server.settimeout(0.8)
        try:
            sock, _ = server.accept()
        except TimeoutError:
            return
        finally:
            server.settimeout(4)
        sock.close()
        raise AssertionError(message)

    try:
        wait_for_state(b"cloud=standby:")
        assert code_file.read_text() == initial_code
        assert_no_login("legacy unattended marker started a network connection")
        client = start_client(gui)
        with server.accept()[0] as login:
            assert b"POST /api/v2/login" in login.recv(4096)
            wait_for_state(b"cloud=login:")
            client.stdin.close()
            assert client.wait(timeout=3) == 0
            wait_for_state(b"cloud=standby:")
            result = json.dumps(dict(accessToken="A"*43, currentDeviceId=device, iceServers=[])).encode()
            try:
                login.sendall(b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                              + str(len(result)).encode() + b"\r\n\r\n" + result)
            except (BrokenPipeError, ConnectionResetError):
                pass
        assert_no_login("standby reopened a network connection")
        client = start_client(gui)
        with server.accept()[0] as fresh:
            assert b"POST /api/v2/login" in fresh.recv(4096)
            deadline = time.monotonic() + 8
            while code_file.read_text() == initial_code and time.monotonic() < deadline:
                time.sleep(0.05)
            code, expiry = code_file.read_text().splitlines()
            assert len(code) == 16 and code != "fixture-code"
            assert int(expiry) > expires_at + 23 * 60 * 60
            assert code_file.stat().st_mode & 0o777 == 0o600
            expected = f"{expiry} {code}\n".encode()
            while time.monotonic() < deadline:
                if select.select([client.stdout], [], [], 0.5)[0] and client.stdout.readline() == expected:
                    break
            else:
                raise AssertionError("running client did not receive the renewed code")
            # Renewing the code leaves the in-progress cloud login connected.
            if select.select([fresh], [], [], 0.2)[0]:
                assert fresh.recv(1, socket.MSG_PEEK), "renewal closed the cloud connection"
    finally:
        if client is not None and client.poll() is None:
            client.terminate()
            client.wait(timeout=3)
        process.terminate()
        process.wait(timeout=5)
        status.close()
        server.close()

    assert (config / "cloud-host.conf").read_bytes() == before
    assert (config / "host.conf").read_bytes() == lan
    Path("/run/fail-stop").touch()
    run("--uninstall-host-service", success=False)
    assert (config / "host.inactive").exists() and (config / "host.enabled").exists()
    assert (config / "cloud-host.conf").read_bytes() == before and len(list(units.iterdir())) == 1
    Path("/run/fail-stop").unlink()
    run("--uninstall-host-service")
    run("--uninstall-host-service")
    assert not config.exists() and not list(units.iterdir())

    # A systemd unit without explicit consent cannot authorize reception.
    config.mkdir(mode=0o700)
    Path("/run/p2premote-host.service.enabled").touch()
    run("--disable-service", success=False)
    run("--enable-hardware-encoding", success=False)
    run("--install-host-service", success=False)
    assert not (config / "host.enabled").exists() and not (config / "host.unattended").exists()
    assert not encoder_preference.exists()


if __name__ == "__main__":
    if sys.argv[1] == "--client":
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
            listener.bind(f"\0p2premote-client-{os.getuid()}")
            listener.listen()
            print("ready", flush=True)
            if listener not in select.select([listener, sys.stdin], [], [])[0]:
                sys.exit(0)
            with listener.accept()[0] as lease:
                while lease in select.select([lease, sys.stdin], [], [])[0]:
                    data = lease.recv(128)
                    if not data:
                        break
                    sys.stdout.buffer.write(data)
                    sys.stdout.buffer.flush()
    elif sys.argv[1] == "--inside":
        host = Path(sys.argv[2])
        if (os.geteuid() != 0 or not os.path.samefile("/usr/bin/systemctl", host.parent / "systemctl")
                or os.readlink("/proc/self/ns/mnt") == os.environ["TEST_PARENT_MNT"]
                or os.readlink("/proc/self/ns/net") == os.environ["TEST_PARENT_NET"]):
            sys.exit("service test requires its private namespaces and systemctl fixture")
        exercise(host, Path(sys.argv[3]))
    else:
        with tempfile.TemporaryDirectory(prefix="p2premote-host-test-") as tmp:
            sys.exit(enter_namespace(Path(sys.argv[1]).resolve(), tmp, Path(sys.argv[2])))
