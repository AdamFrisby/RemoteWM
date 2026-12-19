#!/usr/bin/env bash
# Keep the complete payload inside a function so a truncated pipe cannot start installation.
install_plasma_host() {
set -euo pipefail
umask 077
ulimit -c 0
/usr/bin/python3 -I - <<'PY'
import fcntl
import hashlib
import ipaddress
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import tarfile
import tempfile
import time

REV = "795fa0108a858bdfbbd1ad461e3b9cc6e06203cf"
SHA = "63cba387db80a5974ca5158284ec6655f91ae50e982b3eaa9d4d8b66f3ea3d9b"
URL = f"https://raw.githubusercontent.com/AdamFrisby/RemoteWM/{REV}/packaging/linux/plasma-host/ubuntu-26.04-amd64.tar.gz"


def require(ok, message):
    if not ok:
        raise SystemExit(message)


def output(*cmd):
    return sp.check_output(cmd, text=True).strip()


def run(*cmd, **kwargs):
    sp.run(cmd, check=True, **kwargs)


def ensure_runtime():
    packages = ["kdialog", "libprotobuf32t64", "qt6-qpa-plugins", "libqt6gui6",
                "libpipewire-0.3-0t64", "libxkbcommon0", "libwayland-client0", "libssl3t64"]
    missing = [pkg for pkg in packages if sp.run(
        ["dpkg-query", "-W", "-f=${db:Status-Status}", pkg], capture_output=True,
        text=True).stdout != "installed"]
    if missing:
        command = ["sudo", "apt-get", "install", "--no-install-recommends", *missing]
        print("Missing runtime packages. Proposed command:", *command, flush=True)
        try:
            with open("/dev/tty", "r") as tty:
                print("Install these packages? [y/N] ", end="", flush=True)
                require(tty.readline().strip().lower() in ("yes", "y"), "Installation cancelled.")
                run(*command, stdin=tty)
        except OSError:
            raise SystemExit("Install the listed packages first and rerun from a local terminal.")


def address():
    routes = json.loads(output("ip", "-j", "-4", "route", "show", "default"))
    default = {r.get("dev") for r in routes}
    networks = [ipaddress.ip_network(n) for n in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")]
    requested = os.getenv("REMOTEWM_LAN_IP")
    choices = set()
    for interface in json.loads(output("ip", "-j", "-4", "addr", "show", "up")):
        for info in interface.get("addr_info", []):
            ip = ipaddress.ip_address(info["local"])
            if any(ip in network for network in networks):
                if str(ip) == requested or (not requested and interface["ifname"] in default):
                    choices.add(str(ip))
    require(len(choices) == 1, "Set REMOTEWM_LAN_IP to one local private IPv4 address and retry.")
    return choices.pop()


def pair():
    # Keep the code out of stdout, argv, the filesystem and the clipboard.
    result = output(companion[0], "enrol-code", *companion[1:], "--scopes", "health,seamless", "--ttl", "600")
    code = result.splitlines()[0].split()[-1]
    require(re.fullmatch(r"[0-9a-fA-F]{4}(-[0-9a-fA-F]{4}){7}", code), "Unexpected code format.")
    text = (f"RemoteWM Host    {ip}:47810\nApplication windows    (health, seamless)\n\n"
            f"{code}\n\nSingle use • expires in 10 minutes\n"
            "On Windows choose Test and enrol, then Add and connect.\n"
            "Only pair a controller you trust with your open windows and input.")
    with os.fdopen(os.memfd_create("remotewm"), "w+b") as stream:
        stream.write(text.encode())
        stream.seek(0)
        fd = stream.fileno()
        try:
            dialog = sp.run(["kdialog", "--title", "RemoteWM pairing", "--textbox",
                             f"/proc/self/fd/{fd}", "620", "270"], pass_fds=(fd,),
                            stdout=sp.DEVNULL, stderr=sp.DEVNULL, timeout=600)
            require(dialog.returncode in (0, 1), "Could not open the pairing dialog.")
        except sp.TimeoutExpired:
            pass


env = os.environ
home = Path.home()
root = home / "RemoteWM"
runtime = Path(env.get("XDG_RUNTIME_DIR", "/nonexistent"))
sock = runtime / "remotewm-seamless.sock"
cfg = root / "live/config.json"
state = root / "private/companion"
marker = root / ".plasma-host"
units = Path(env.get("XDG_CONFIG_HOME") or home / ".config") / "systemd/user"
apps = Path(env.get("XDG_DATA_HOME") or home / ".local/share") / "applications"
agent = "remotewm-wayland-agent"
relay = "remotewm-companion"
services = [agent + ".service", relay + ".service"]
ctl = ["systemctl", "--user"]
companion = [root / "live/bin" / relay, "--config", cfg, "--state-dir", state]
require(os.getuid() != 0, "Run as the signed-in desktop user, without sudo.")
require(re.fullmatch(r"/[a-zA-Z0-9_./-]+", str(home)), "Unsupported home directory path.")
osinfo = platform.freedesktop_os_release()
require((osinfo["ID"], osinfo["VERSION_ID"], platform.machine()) == ("ubuntu", "26.04", "x86_64"),
        "This binary requires Ubuntu/Kubuntu 26.04 amd64.")
require(env.get("XDG_SESSION_TYPE") == "wayland" and "KDE" in env.get("XDG_CURRENT_DESKTOP", "").split(":")
        and env.get("WAYLAND_DISPLAY") and (runtime / env["WAYLAND_DISPLAY"]).is_socket()
        and output("dpkg-query", "-W", "-f=${Version}", "plasma-workspace").split(":")[-1].startswith("6."),
        "Run in a terminal inside a Plasma 6 Wayland session.")
for tool in ("ip", "ss", "systemctl", "curl", "ldd"):
    require(shutil.which(tool), f"Install {tool} first.")
run(*ctl, "is-active", "--quiet", "graphical-session.target")
require(not root.is_symlink(), "Refusing a symlinked deployment root.")
root.mkdir(exist_ok=True)
require(root.stat().st_uid == os.getuid() and not root.stat().st_mode & 0o022,
        "The deployment directory must be owned by you and private from other writers.")
lock = os.open(root, os.O_DIRECTORY)
try:
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
except BlockingIOError:
    raise SystemExit("Close the previous pairing dialog before running the installer again.")
links = {apps / (agent + ".desktop"): root / "live/data/applications" / (agent + ".desktop"),
         units / services[0]: root / "live/config/systemd/user" / services[0],
         units / services[1]: root / "live" / services[1]}
if not marker.exists():
    require(not any(root.iterdir()) and not sock.exists()
            and not any(os.path.lexists(p) for p in links)
            and not (Path(env.get("XDG_STATE_HOME") or home / ".local/state") / relay).exists()
            and not (units.parent.parent / relay).exists(),
            "Existing RemoteWM files detected. Leaving the deployment untouched.")
    ip = address()
    ensure_runtime()
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        work = Path(tmp)
        archive = work / "payload.tar.gz"
        run("curl", "--proto", "=https", "-fsSL", "--retry", "2", URL, "-o", archive)
        with archive.open("rb") as payload:
            digest = hashlib.file_digest(payload, "sha256").hexdigest()
        require(digest == SHA,
                "Bundle checksum mismatch. Nothing installed.")
        stage = work / "live"
        with tarfile.open(archive) as package:
            package.extractall(stage, filter="data")
        for binary in (agent, relay):
            deps = output("ldd", stage / "bin" / binary)
            missing = [line for line in deps.splitlines() if "not found" in line]
            require(not missing, "Missing runtime libraries (see README): " + ", ".join(missing))
        run(stage / "bin" / agent, "install", "--no-start", stdout=sp.DEVNULL,
            env={**env, "XDG_DATA_HOME": str(stage / "data"), "XDG_CONFIG_HOME": str(stage / "config")})
        for rel in ("data/applications/" + agent + ".desktop", "config/systemd/user/" + services[0]):
            file = stage / rel
            file.write_text(file.read_text().replace(str(stage), str(root / "live")))
        unit = stage / services[1]
        text = unit.read_text().replace("@REMOTEWM_BINDIR@", str(root / "live/bin"))
        text = text.replace("remotewm-companion run\n", f"remotewm-companion run --config {cfg} --state-dir {state}\n")
        require(str(state) in text, "Unexpected service template.")
        unit.write_text(text.replace("WantedBy=default.target", "WantedBy=graphical-session.target")
                        .replace("[Unit]", "[Unit]\nPartOf=graphical-session.target"))
        config = {"name": platform.node(), "listen_address": ip, "port": 47810,
                  "seamless": {"agent_unix_socket": str(sock)}}
        (stage / "config.json").write_text(json.dumps(config, indent=2) + "\n")
        run(stage / "bin" / relay, "check-config", "--config", stage / "config.json")
        stage.rename(root / "live")
        marker.write_text(SHA + "\n")
require(shutil.which("kdialog"), "Install kdialog to show a pairing code.")
require(marker.read_text().strip() == SHA, "Different deployment version. No files replaced.")
config = json.loads(cfg.read_text())
ip = config["listen_address"]
require(config["port"] == 47810 and config["seamless"]["agent_unix_socket"] == str(sock),
        "Unexpected port or socket. Kept existing settings.")
for link, target in links.items():
    require(not os.path.lexists(link) or (link.is_symlink() and link.resolve() == target),
            f"Refusing to replace {link}")
state.mkdir(parents=True, exist_ok=True)
run(companion[0], "check-config", *companion[1:])
for link, target in links.items():
    link.parent.mkdir(parents=True, exist_ok=True)
    if not link.is_symlink():
        link.symlink_to(target)
run(*ctl, "daemon-reload")
run(*ctl, "enable", "--now", *services)
for _ in range(50):
    if sock.is_socket() and (state / "cert.pem").is_file() and f"{ip}:47810 " in output("ss", "-Hln4t", "sport = :47810"):
        break
    time.sleep(.2)
else:
    raise SystemExit("Host did not start. Check the user journal.")
for service in services:
    run(*ctl, "is-active", "--quiet", service)
print(f"RemoteWM Host at {ip}:47810 • Application windows • enabled at login", flush=True)
pair()
PY
}
install_plasma_host
