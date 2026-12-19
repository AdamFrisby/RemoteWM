"""Exercise the piped installer using real binaries and an isolated desktop boundary."""
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import sys

here = Path(__file__).resolve().parent
assert (here.parents[2] / "i").read_bytes() == (here / "install.sh").read_bytes(), "Root installer differs"
online = len(sys.argv) == 2
installer = (Path(sys.argv[1]) if online else here / "install.sh").read_bytes()
with tempfile.TemporaryDirectory() as directory:
    home = Path(directory)
    root = home / "RemoteWM"
    state = root / "private/companion"
    runtime = home / "run"
    runtime.mkdir()
    env = dict(HOME=directory, PATH=f"{home}:/usr/bin:/usr/sbin", XDG_RUNTIME_DIR=str(runtime),
               XDG_SESSION_TYPE="wayland", XDG_CURRENT_DESKTOP="KDE", WAYLAND_DISPLAY="wayland-test",
               ARCHIVE=str(here / "ubuntu-26.04-amd64.tar.gz"))
    for filename in ("wayland-test", "remotewm-seamless.sock"):
        with socket.socket(socket.AF_UNIX) as s:
            s.bind(str(runtime / (filename + ".mock")))

    def stub(command, body):
        path = home / command
        path.write_text("#!/bin/bash\nset -eu\n" + body)
        path.chmod(0o700)

    stub("ip", """case "$*" in
    *route*) echo '[{"dev":"eth0"}]' ;;
    *) echo '[{"ifname":"eth0","addr_info":[{"local":"192.168.4.2"}]}]' ;;
    esac""")
    stub("ss", 'echo "LISTEN 0 16 192.168.4.2:47810 0.0.0.0:*"')
    if online:
        env["ARCHIVE"] = "github"
    stub("curl", 'if [[ $ARCHIVE == github ]]; then exec /usr/bin/curl "$@"; fi; cp "$ARCHIVE" "${!#}"')
    stub("sudo", "exit 99")
    stub("systemctl", """
    if [[ $2 == enable ]]; then
      [[ "$*" == "--user enable --now remotewm-wayland-agent.service remotewm-companion.service" ]]
      cd "$HOME/RemoteWM"
      live/bin/remotewm-companion fingerprint --config live/config.json --state-dir private/companion >/dev/null
      if [[ -S "$XDG_RUNTIME_DIR/remotewm-seamless.sock.mock" ]]; then
        mv "$XDG_RUNTIME_DIR/remotewm-seamless.sock.mock" "$XDG_RUNTIME_DIR/remotewm-seamless.sock"
      fi
    fi""")
    stub("kdialog", """
    [[ $3 == --textbox && $4 == /proc/self/fd/* ]]
    grep -Eq '^[0-9a-fA-F]{4}(-[0-9a-fA-F]{4}){7}$' "$4"
    echo shown >> "$HOME/dialogs"
    """)
    (runtime / "wayland-test.mock").rename(runtime / "wayland-test")

    def install(error=None, **changes):
        result = subprocess.run(["bash"], input=installer, env={**env, **changes}, capture_output=True)
        if error:
            assert result.returncode and error.encode() in result.stderr, result.stderr
        else:
            assert result.returncode == 0, result.stderr
        assert b"Enrolment code" not in result.stdout + result.stderr

    install("Plasma 6", XDG_SESSION_TYPE="x11")
    install("checksum mismatch", ARCHIVE="/dev/null")
    assert not list(root.iterdir())
    (root / "unmanaged").touch()
    install("Leaving the deployment untouched")
    (root / "unmanaged").unlink()
    install()
    cfg = root / "live/config.json"
    config = json.loads(cfg.read_text())
    assert config["listen_address"] == "192.168.4.2"
    config["name"] = "custom"
    cfg.write_text(json.dumps(config))
    files = [state / name for name in ("key.pem", "cert.pem", "companion_id")] + [cfg]
    before = [file.read_bytes() for file in files]
    assert all(file.stat().st_mode & 0o077 == 0 for file in files)
    for service in ("remotewm-wayland-agent", "remotewm-companion"):
        unit = home / ".config/systemd/user" / (service + ".service")
        assert f"ExecStart={root}/live/bin/{service} run" in unit.read_text()
        assert "WantedBy=graphical-session.target" in unit.read_text()
    desktop = home / ".local/share/applications/remotewm-wayland-agent.desktop"
    assert f"Exec={root}/live/bin/remotewm-wayland-agent" in desktop.read_text()
    install(ARCHIVE="/dev/null")
    assert before == [file.read_bytes() for file in files]
    assert (home / "dialogs").read_text().splitlines() == ["shown", "shown"]
    assert len(json.loads((state / "pending_enrolments.json").read_text())["pending"]) == 2
    print("PASS: unsupported desktop, bad digest, conflict, install, permissions, identity, settings and re-pair")
