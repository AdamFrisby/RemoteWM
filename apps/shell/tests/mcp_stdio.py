"""Exercise the MCP stdio process, real shell/core and two isolated X11 file drop peers."""

import base64
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile
import time


def wait_for(check, description, timeout=12):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(0.1)
    raise TimeoutError(description)


def exercise(root, binaries, stack):
    env = dict(os.environ, HOME=str(root), REMOTEWM_RUNTIME_DIR=str(root),
               REMOTEWM_CORE_SOCKET=str(root / "core.sock"), XDG_DATA_HOME=str(root),
               XDG_CONFIG_HOME=str(root), XDG_CACHE_HOME=str(root), XDG_RUNTIME_DIR=str(root),
               QT_QPA_PLATFORM="offscreen", LIBGL_ALWAYS_SOFTWARE="1", QT_QUICK_BACKEND="software",
               DBUS_SESSION_BUS_ADDRESS=f"unix:path={root}/no-bus")

    def start(*args, environment=env):
        proc = subprocess.Popen(args, env=environment, stdin=subprocess.PIPE, stdout=subprocess.PIPE)

        def stop():
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            proc.stdin.close()
            proc.stdout.close()

        stack.callback(stop)
        return proc

    def cli(*args):
        return json.loads(subprocess.check_output([binaries / "remotewm", "--json", *args], env=env, timeout=8))

    def desktop(slot, role, *files):
        xvfb = start("Xvfb", "-displayfd", "1", "-screen", "0", "1280x800x24", "-nolisten", "tcp")
        display = xvfb.stdout.readline().strip().decode()
        assert display.isdecimal()
        remote = dict(env, DISPLAY=":" + display, QT_QPA_PLATFORM="xcb", REMOTEWM_AGENT_NO_LAZY="1",
                      REMOTEWM_AGENT_STAGING_DIR=str(root / f"staging-{slot}"))
        wm = start("openbox", environment=remote)
        time.sleep(0.6)
        assert wm.poll() is None
        sock = root / f"agent-{slot}.sock"
        start(binaries / "remotewm-seamless-agent", "--listen-unix", sock, environment=remote)
        wait_for(sock.exists, "seamless agent")
        start(binaries / f"remotewm-dnd-{role}", role, root / f"{role}.report", *files, environment=remote)
        return cli("endpoint", "add", "--alias", role, "--host", "127.0.0.1", "--protocol", "vnc",
                   "--allow-unencrypted", "--slot", str(slot), "--trust-zone", "personal",
                   "--option", f"seamless_agent=unix:{sock}")["id"]

    (root / "remotewm-vnc-worker").symlink_to(binaries / "remotewm-mock-worker")
    start(binaries / "remotewm-core", "--data-dir", root / "data", "--worker-dir", root,
          "--vault-sealer", "insecure-dev-file")
    wait_for((root / "core.sock").exists, "core")
    sample = root / "sample.bin"
    sample.write_bytes(os.urandom(300001))
    source = desktop(1, "source", sample)
    target = desktop(2, "target")
    # A running core alone must never grant access. Reject incomplete or unsafe startup grants.
    disabled = subprocess.run([binaries / "remotewm", "mcp"], env=env, input=b"", capture_output=True, timeout=5)
    assert disabled.returncode != 0 and not disabled.stdout
    for flags in (["--agent-control"], ["--agent-endpoint", "bad-id"],
                  ["--agent-endpoint", source, "--agent-share", root],
                  ["--agent-endpoint", source, "--agent-transfers", "--agent-share", "/"]):
        invalid = subprocess.run([binaries / "remotewm-shell", "--new-instance", *flags], env=env, timeout=5)
        assert invalid.returncode == 2, flags
    share = root / "shared"
    share.mkdir()
    upload = share / "upload.txt"
    upload.write_bytes(b"controller upload")
    settings = root / "settings.json"
    settings.write_text('{"onboarding":{"done_version":1}}')
    start(binaries / "remotewm-shell", "--new-instance", "--no-tray", "--mode", "desktop",
          "--agent-endpoint", source, "--agent-endpoint", target, "--agent-control", "--agent-transfers",
          "--agent-share", share, "--config", settings)
    wait_for((root / "core.sock.agents").exists, "agent socket")
    mcp = start(binaries / "remotewm", "mcp")
    counter = 0

    def rpc(method, params=None, notification=False):
        nonlocal counter
        msg = {"jsonrpc": "2.0", "method": method, "params": params or {}}
        if not notification:
            counter += 1
            msg["id"] = counter
        mcp.stdin.write(json.dumps(msg).encode() + b"\n")
        mcp.stdin.flush()
        if notification:
            return
        assert select.select([mcp.stdout], [], [], 10)[0], method
        response = json.loads(mcp.stdout.readline())
        assert response["id"] == counter and "result" in response, response
        return response["result"]

    def tool(name, **args):
        reply = rpc("tools/call", {"name": name, "arguments": args})
        assert not reply.get("isError"), (name, reply)
        return reply["structuredContent"]

    def window(endpoint):
        return next((w for w in tool("windows", endpoint=endpoint)["windows"]
                     if w.get("pixelSource") == "surface"), None)

    def completed(operation):
        result = tool("transfers", operation=operation)
        rows = result.get("transfers")
        if not rows:
            return
        transfer = rows[0]
        assert transfer["state"] not in ("failed", "refused", "cancelled"), transfer
        if transfer["state"] == "complete":
            return transfer

    rpc("initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                       "clientInfo": {"name": "test", "version": "1"}})
    rpc("notifications/initialized", notification=True)
    assert "fetch_files" in {t["name"] for t in rpc("tools/list")["tools"]}
    def ready():
        response = rpc("tools/call", {"name": "machines"})
        return len(response.get("structuredContent", {}).get("machines", [])) == 2

    wait_for(ready, "endpoint list")
    for endpoint in (source, target):
        tool("connect", endpoint=endpoint)
    src = wait_for(lambda: window(source), "source window")
    dst = wait_for(lambda: window(target), "target window")
    for machine in tool("machines")["machines"]:
        assert machine["fileDropRoute"] == "agent" and machine["canDragOut"], machine
    tool("window", target=src["target"], action="focus")
    wait_for(lambda: window(source)["inputReady"], "source focus")
    shot = {"name": "screenshot", "arguments": {"target": src["target"]}}
    image = wait_for(lambda: rpc("tools/call", shot).get("content", [])[1:], "PNG frame")
    assert base64.b64decode(image[0]["data"]).startswith(b"\x89PNG")
    tool("pointer", target=src["target"], action="move", x=20, y=20)
    tool("key", target=src["target"], chord="Ctrl+A")
    tool("type_text", target=src["target"], text="test")
    fetched = tool("fetch_files", target=src["target"], x=60, y=60, toX=src["width"] - 2, toY=60)
    incoming = wait_for(lambda: completed(fetched["operation"]), "receive files")
    assert Path(incoming["localPaths"][0]).read_bytes() == sample.read_bytes()
    relay = tool("relay_files", transfer=incoming["id"], target=dst["target"], x=50, y=40)
    wait_for(lambda: completed(relay["operation"]), "relay files")
    report = root / "target.report"
    digest = hashlib.sha256(sample.read_bytes()).hexdigest()
    wait_for(lambda: report.exists() and digest in report.read_text(), "file digest at destination")
    sent = tool("send_files", path=upload.name, target=dst["target"], x=40, y=40)
    wait_for(lambda: completed(sent["operation"]), "controller upload")
    upload_digest = hashlib.sha256(upload.read_bytes()).hexdigest()
    wait_for(lambda: report.exists() and upload_digest in report.read_text(), "controller upload digest")
    cli("security", "shield")
    wait_for(lambda: rpc("tools/call", shot).get("isError"), "shield")
    mcp.stdin.close()
    assert mcp.wait(timeout=4) == 0


if __name__ == "__main__":
    directory = Path(sys.argv[1]).resolve()
    for executable in ("Xvfb", "openbox", "remotewm-seamless-agent", "remotewm-dnd-source", "remotewm-dnd-target"):
        path = directory / executable if executable.startswith("remotewm-") else shutil.which(executable)
        if not path or not os.access(path, os.X_OK):
            print("Missing test dependency", executable)
            sys.exit(77)
    with tempfile.TemporaryDirectory(prefix="rwm-") as tmp, ExitStack() as processes:
        exercise(Path(tmp), directory, processes)
