#!/usr/bin/env python3
"""RemoteWM soak / robustness harness (driver of scripts/soak.sh; docs/testing/soak.md).

Runs an isolated remotewm-core (+ an offscreen remotewm-shell) against three docker endpoints of its own for N hours,
injects faults on a schedule and records:
  samples.csv   every SAMPLE_S: per-endpoint session state, core / shell / worker RSS and open fds, worker count
  faults.csv    per fault: kind, target, start, end, recovered (bool), reconnect time (s, from the end of the fault
                until every endpoint is connected again), notes
  summary.json / summary.md   totals, reconnect p50 / p95 / max per fault kind, stuck states, growth per hour
Logs of core / shell / fake-login1 and, for each stuck state, a `remotewm diagnostics collect` bundle are kept.
"""
import argparse
import csv
import json
import os
import shutil
import signal
import statistics
import subprocess
import sys
import time

PASSWORD = "rwstest1"  # fixed password of the remotewm-endpoints test image (tests/integration/endpoints)
SAMPLE_S = 10
RECOVERY_LIMIT_S = 240  # not connected again this long after a fault ended: a stuck state
CONNECTED = {"Live", "Background", "Output paused", "Stale"}  # shell labels of a connected session

ENDPOINTS = [
    # name, image command, protocol, host port, native port, extra CLI flags
    ("soak-vnc", "vnc-linux", "vnc", 25901, 5901,
     ["--mode", "console-mirror", "--allow-unencrypted", "--option", "seamless_agent=tcp:25951"]),
    ("soak-xrdp", "rdp-xrdp", "rdp", 25389, 3389, ["--mode", "session", "--username", "rws"]),
    ("soak-shadow", "rdp-shadow", "rdp", 25390, 3389, ["--mode", "session", "--username", "rws"]),
]
EXTRA_PORTS = {"soak-vnc": [(25951, 5950)]}
SOAK_NET, SOAK_SUBNET = "remotewm-soak", "172.31.77"


def now():
    return time.monotonic()


class Soak:
    def __init__(self, a):
        self.a = a
        self.bin = a.bin
        stamp = time.strftime("%Y%m%d-%H%M%S")
        self.out = a.out or f"/mnt/data/RemoteWM/soak/{stamp}"
        os.makedirs(self.out, exist_ok=True)
        self.state = os.path.join(self.out, "state")
        os.makedirs(self.state, exist_ok=True)
        rt = os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
        self.runtime = os.path.join(rt, f"remotewm-soak-{stamp}")
        os.makedirs(self.runtime, mode=0o700, exist_ok=True)
        self.env = dict(os.environ, REMOTEWM_RUNTIME_DIR=self.runtime, QT_QPA_PLATFORM="offscreen",
                        LC_ALL="C.UTF-8")
        self.core = self.shell = self.login1 = self.bus = None
        self.shell_in = None
        self.faults = []
        self.samples = []
        self.t0 = now()
        self.fault_cycle = 0
        self.logf = open(os.path.join(self.out, "soak.log"), "a", buffering=1)

    # ------------------------------------------------------------------ helpers
    def log(self, msg):
        line = f"[{time.strftime('%H:%M:%S')} +{now() - self.t0:7.0f}s] {msg}"
        print(line, flush=True)
        self.logf.write(line + "\n")

    def cli(self, *args, stdin=None, check=False, timeout=30):
        p = subprocess.run([os.path.join(self.bin, "remotewm"), *args], input=stdin, capture_output=True, text=True,
                           env=self.env, timeout=timeout)
        if check and p.returncode != 0:
            raise RuntimeError(f"remotewm {' '.join(args)}: {p.stderr.strip()[:300]}")
        return p

    def cli_json(self, *args):
        try:
            p = self.cli(*args, "--json", timeout=20)
            return json.loads(p.stdout) if p.returncode == 0 and p.stdout.strip() else None
        except (subprocess.TimeoutExpired, json.JSONDecodeError):
            return None

    def docker(self, *args, check=True):
        return subprocess.run(["docker", *args], capture_output=True, text=True, check=check)

    # ------------------------------------------------------------------ setup
    def start_endpoints(self):
        # A network of its own with fixed addresses: `docker restart` (the reboot fault) keeps the address, as a
        # real machine with a DHCP reservation or a static address would (the default bridge reassigns them).
        if self.docker("network", "inspect", SOAK_NET, check=False).returncode != 0:
            self.docker("network", "create", "--subnet", SOAK_SUBNET + ".0/24", "--label", "remotewm-soak=1", SOAK_NET)
        for i, (name, cmd, _proto, port, native, _flags) in enumerate(ENDPOINTS):
            cname = f"remotewm-{name}"
            self.docker("rm", "-f", cname, check=False)
            ports = ["-p", f"127.0.0.1:{port}:{native}"]
            for hp, cp in EXTRA_PORTS.get(name, []):
                ports += ["-p", f"127.0.0.1:{hp}:{cp}"]
            vol = []
            agent = os.path.join(self.bin, "remotewm-seamless-agent")
            if os.path.exists(agent):
                # The agent under both names: remotewm-endpoints images built before the RemoteWM rename look for
                # /opt/rws-seamless/rws-seamless-agent.
                adir = os.path.join(self.state, "agent")
                os.makedirs(adir, exist_ok=True)
                for n in ("remotewm-seamless-agent", "rws-seamless-agent"):
                    shutil.copy2(agent, os.path.join(adir, n))
                vol = ["-v", f"{adir}:/opt/remotewm-seamless:ro", "-v", f"{adir}:/opt/rws-seamless:ro"]
            self.docker("run", "-d", "--name", cname, "--init", "--shm-size", "256m", "--hostname", name,
                        "--network", SOAK_NET, "--ip", f"{SOAK_SUBNET}.{10 + i}", "--label", "remotewm-soak=1",
                        *ports, *vol, "remotewm-endpoints", cmd)
        for name, _cmd, _proto, port, _n, _f in ENDPOINTS:
            self.wait_port(port, 60)
        # The controller talks to the containers' own addresses on the docker bridge, not the published ports: those
        # go through docker-proxy, whose host-side TCP connection stays healthy whatever happens in the container's
        # network namespace, so a blip there would never reach the worker's socket.
        self.addr = {}
        for name, *_ in ENDPOINTS:
            ip = self.docker("inspect", "-f", "{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}",
                             f"remotewm-{name}").stdout.strip()
            self.addr[name] = ip or "127.0.0.1"
        self.log("endpoints up: " + ", ".join(f"{n} ({self.addr[n]})" for n in self.addr))

    def wait_port(self, port, limit):
        import socket
        end = now() + limit
        while now() < end:
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=1):
                    return True
            except OSError:
                time.sleep(0.5)
        return False

    def start_bus(self):
        # Private bus standing in for the system bus (logind) and the session bus (screensaver).
        conf = os.path.join(self.state, "bus.conf")
        with open(conf, "w") as f:
            f.write(f"""<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><type>session</type><listen>unix:path={self.runtime}/bus</listen>
<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/></policy>
</busconfig>""")
        self.bus = subprocess.Popen(["dbus-daemon", f"--config-file={conf}", "--nofork", "--nopidfile"],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(50):
            if os.path.exists(f"{self.runtime}/bus"):
                break
            time.sleep(0.1)
        addr = f"unix:path={self.runtime}/bus"
        self.env["DBUS_SESSION_BUS_ADDRESS"] = addr
        self.env["DBUS_SYSTEM_BUS_ADDRESS"] = addr
        fake = os.path.join(self.bin, "remotewm-fake-login1")
        if not os.path.exists(fake):
            self.log("remotewm-fake-login1 not built: suspend/resume faults disabled")
            return
        self.login1 = subprocess.Popen([fake], stdin=subprocess.PIPE, text=True, env=self.env,
                                       stdout=open(os.path.join(self.out, "login1.log"), "a"),
                                       stderr=subprocess.STDOUT)
        time.sleep(1)

    def start_core(self):
        log = open(os.path.join(self.out, "core.log"), "a")
        self.core = subprocess.Popen(
            [os.path.join(self.bin, "remotewm-core"), "--data-dir", self.state, "--vault-sealer", "insecure-dev-file",
             "--worker-dir", self.bin],
            env=self.env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        for _ in range(100):
            if self.cli("status").returncode == 0:
                return True
            time.sleep(0.1)
        raise RuntimeError("remotewm-core did not come up")

    def start_shell(self):
        if self.a.no_shell:
            return
        log = open(os.path.join(self.out, "shell.log"), "a")
        self.shell = subprocess.Popen(
            [os.path.join(self.bin, "remotewm-shell"), "--mode", "tiles", "--size", "1600x900", "--new-instance",
             "--no-tray", "--config", os.path.join(self.state, "shell.json"), "--script", "-"],
            env=self.env, stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT, text=True,
            start_new_session=True)
        self.shell_in = self.shell.stdin

    def add_endpoints(self):
        for name, _cmd, proto, port, native, flags in ENDPOINTS:
            direct = self.addr.get(name, "127.0.0.1") != "127.0.0.1"
            # (the seamless agent locator is a loopback port: it stays on the published port)
            if self.cli("endpoint", "show", name).returncode != 0:
                self.cli("endpoint", "add", "--name", name, "--protocol", proto, "--host",
                         self.addr.get(name, "127.0.0.1"), "--port", str(native if direct else port), "--os", "linux",
                         "--trust-zone", "lab", *flags, check=True)
                self.cli("credential", "set", name, "--password-stdin", stdin=PASSWORD + "\n", check=True)
            self.cli("endpoint", "connect", name)
        self.trust_pending(30)

    def trust_once(self):
        # TOFU for the self-signed RDP servers: the fingerprint core observed is trusted (test fixture).
        trusted = 0
        for name, *_ in ENDPOINTS:
            show = self.cli("endpoint", "show", name).stdout
            for line in show.splitlines():
                if line.startswith("identity awaiting review:"):
                    fp = line.split(":", 1)[1].split()[0]
                    self.cli("endpoint", "trust", name, fp)
                    trusted += 1
        return trusted

    def trust_pending(self, limit):
        end = now() + limit
        while now() < end:
            if self.trust_once() == 0 and self.all_connected():
                return True
            time.sleep(2)
        return self.all_connected()

    # ------------------------------------------------------------------ observation
    def session_states(self):
        # Per-endpoint state labels as the shell shows them (its `state` script step), else core's reachability.
        out = {}
        if self.shell_in and self.shell and self.shell.poll() is None:
            self.state_seq = getattr(self, "state_seq", 0) + 1
            tag = f"s{self.state_seq}"
            try:
                self.shell_in.write(f"state {tag}\n")
                self.shell_in.flush()
                log = os.path.join(self.out, "shell.log")
                end = now() + 3
                while now() < end:
                    with open(log, "rb") as f:
                        f.seek(max(0, os.path.getsize(log) - 400000))
                        for line in f.read().decode("utf-8", "replace").splitlines():
                            if line.startswith(f"STATE {tag} "):
                                st = json.loads(line[len(f"STATE {tag} "):])
                                for e in st.get("endpoints", []):
                                    out[e.get("name")] = e.get("state", "")
                                return out
                    time.sleep(0.2)
            except (BrokenPipeError, OSError, json.JSONDecodeError):
                pass
        for e in self.cli_json("endpoint", "list") or []:
            if isinstance(e, dict):
                out[e.get("name")] = e.get("reachability", "")
        return out

    def connected_count(self):
        st = self.cli_json("status")
        return st.get("connected_session_count", 0) if isinstance(st, dict) else 0

    def all_connected(self, states=None):
        return self.connected_count() >= len(ENDPOINTS)

    @staticmethod
    def proc_stats(pid):
        try:
            rss = 0
            with open(f"/proc/{pid}/status") as f:
                for line in f:
                    if line.startswith("VmRSS:"):
                        rss = int(line.split()[1])
            fds = len(os.listdir(f"/proc/{pid}/fd"))
            return rss, fds
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            return 0, 0

    def workers(self):
        out = []
        if not self.core:
            return out
        try:
            kids = open(f"/proc/{self.core.pid}/task/{self.core.pid}/children").read().split()
        except FileNotFoundError:
            return out
        for k in kids:
            try:
                name = open(f"/proc/{k}/comm").read().strip()
            except FileNotFoundError:
                continue
            out.append((int(k), name))
        return out

    def sample(self):
        states = self.session_states()
        core = self.proc_stats(self.core.pid) if self.core else (0, 0)
        shell = self.proc_stats(self.shell.pid) if self.shell else (0, 0)
        w = [self.proc_stats(pid) for pid, _ in self.workers()]
        row = {"t": round(now() - self.t0, 1), "connected": self.connected_count(),
               "core_rss_kb": core[0], "core_fds": core[1],
               "shell_rss_kb": shell[0], "shell_fds": shell[1], "workers": len(w),
               "workers_rss_kb": sum(x[0] for x in w), "workers_fds": sum(x[1] for x in w)}
        for n, *_ in ENDPOINTS:
            row[n] = states.get(n, "none")
        self.samples.append(row)
        return row

    # ------------------------------------------------------------------ faults
    def blip(self, name, seconds):
        cname = f"remotewm-{name}"
        tc = ["docker", "run", "--rm", "--net", f"container:{cname}", "--cap-add", "NET_ADMIN", "remotewm-dev"]
        subprocess.run(tc + ["tc", "qdisc", "add", "dev", "eth0", "root", "netem", "loss", "100%"],
                       capture_output=True)
        time.sleep(seconds)
        subprocess.run(tc + ["tc", "qdisc", "del", "dev", "eth0", "root"], capture_output=True)

    def reboot(self, name):
        self.docker("restart", "-t", "2", f"remotewm-{name}", check=False)

    def suspend(self, seconds):
        if not self.login1:
            return "no fake logind"
        self.login1.stdin.write("sleep\n")
        self.login1.stdin.flush()
        # The network is gone while the machine sleeps: every endpoint unreachable.
        procs = []
        for name, *_ in ENDPOINTS:
            tc = ["docker", "run", "--rm", "--net", f"container:remotewm-{name}", "--cap-add", "NET_ADMIN",
                  "remotewm-dev", "tc", "qdisc", "add", "dev", "eth0", "root", "netem", "loss", "100%"]
            procs.append(subprocess.Popen(tc, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        for p in procs:
            p.wait()
        time.sleep(seconds)
        for name, *_ in ENDPOINTS:
            subprocess.run(["docker", "run", "--rm", "--net", f"container:remotewm-{name}", "--cap-add",
                            "NET_ADMIN", "remotewm-dev", "tc", "qdisc", "del", "dev", "eth0", "root"],
                           capture_output=True)
        self.login1.stdin.write("resume\n")
        self.login1.stdin.flush()
        return ""

    def agent_restart(self):
        r = self.docker("exec", "remotewm-soak-vnc", "pkill", "-f", "seamless-agent --listen", check=False)
        return "agent killed" if r.returncode == 0 else "no agent running"

    def worker_crash(self):
        w = self.workers()
        if not w:
            return "no worker"
        pid, name = w[self.fault_cycle % len(w)]
        os.kill(pid, signal.SIGKILL)
        return f"SIGKILL {name}"

    def core_restart(self):
        os.killpg(self.core.pid, signal.SIGKILL)  # core and its workers, like a crash of the unit
        self.core.wait()
        time.sleep(2)  # RestartSec=2
        self.start_core()
        return "core killed and restarted"

    def run_fault(self):
        kinds = ["blip-short", "reboot", "blip-long", "worker-crash", "suspend", "agent-restart", "blip-short",
                 "core-restart"]
        kind = kinds[self.fault_cycle % len(kinds)]
        target = ENDPOINTS[self.fault_cycle % len(ENDPOINTS)][0]
        self.fault_cycle += 1
        start = now()
        note = ""
        self.log(f"fault {kind} {target if kind in ('blip-short', 'blip-long', 'reboot') else ''}")
        if kind == "blip-short":
            self.blip(target, 15)
        elif kind == "blip-long":
            self.blip(target, 75)
        elif kind == "reboot":
            self.reboot(target)
        elif kind == "suspend":
            note = self.suspend(45)
            target = "all"
        elif kind == "agent-restart":
            note = self.agent_restart()
            target = "soak-vnc"
        elif kind == "worker-crash":
            note = self.worker_crash()
        elif kind == "core-restart":
            note = self.core_restart()
            target = "controller"
        end = now()
        # Recovery: every endpoint connected again.
        rec = None
        deadline = end + RECOVERY_LIMIT_S
        retrusted = 0
        while now() < deadline:
            if self.all_connected():
                rec = now() - end
                break
            # The endpoint containers make a new self-signed certificate on every start: after a reboot the
            # changed identity is re-trusted the way the user would after reviewing it (a fixture artefact; any
            # other fault must not change an identity, so it is not done there).
            if kind == "reboot":
                retrusted += self.trust_once()
            self.sample()
            time.sleep(1)
        if retrusted:
            note = (note + "; " if note else "") + "identity re-trusted (fixture certificate regenerated)"
        states = self.session_states()
        f = {"kind": kind, "target": target, "start_s": round(start - self.t0, 1), "duration_s": round(end - start, 1),
             "recovered": rec is not None, "reconnect_s": round(rec, 1) if rec is not None else "",
             "states_after": json.dumps(states), "note": note}
        self.faults.append(f)
        self.log(f"  -> {'recovered in %.1f s' % rec if rec is not None else 'STUCK: ' + json.dumps(states)}")
        if rec is None:
            self.capture_stuck(len(self.faults))
            # Give it a push so one stuck endpoint does not poison every later measurement.
            for n, *_ in ENDPOINTS:
                if states.get(n, "") not in CONNECTED:
                    self.cli("endpoint", "connect", n)
            self.trust_pending(60)

    def capture_stuck(self, idx):
        path = os.path.join(self.out, f"stuck-{idx}.zip")
        self.cli("diagnostics", "collect", "--output", path, "--include-names", timeout=60)
        if self.shell_in:
            try:
                self.shell_in.write(f"state stuck-{idx}\n")
                self.shell_in.flush()
            except BrokenPipeError:
                pass

    # ------------------------------------------------------------------ run
    def run(self):
        self.log(f"soak: {self.a.hours} h, faults every {self.a.fault_interval} s, out {self.out}")
        self.start_endpoints()
        self.start_bus()
        self.start_core()
        self.add_endpoints()
        self.start_shell()
        time.sleep(5)
        self.log("baseline: " + json.dumps(self.sample()))
        end = self.t0 + self.a.hours * 3600
        next_fault = now() + self.a.fault_interval
        last_state = now()
        while now() < end:
            if now() >= next_fault:
                self.run_fault()
                next_fault = now() + self.a.fault_interval
            row = self.sample()
            if self.shell_in and now() - last_state > 300:
                try:
                    self.shell_in.write("state periodic\n")
                    self.shell_in.flush()
                except BrokenPipeError:
                    self.log("shell gone")
                    self.shell_in = None
                last_state = now()
            if int(row["t"]) % 600 < SAMPLE_S:
                self.log("sample: " + json.dumps(row))
            if self.core.poll() is not None:
                self.log(f"remotewm-core exited unexpectedly ({self.core.returncode}); restarting")
                self.faults.append({"kind": "core-exit", "target": "controller", "start_s": row["t"],
                                    "duration_s": 0, "recovered": False, "reconnect_s": "", "states_after": "",
                                    "note": f"exit {self.core.returncode}"})
                self.start_core()
            time.sleep(SAMPLE_S)
        self.finish()

    def finish(self):
        with open(os.path.join(self.out, "samples.csv"), "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=list(self.samples[0].keys()))
            w.writeheader()
            w.writerows(self.samples)
        if self.faults:
            with open(os.path.join(self.out, "faults.csv"), "w", newline="") as f:
                w = csv.DictWriter(f, fieldnames=list(self.faults[0].keys()))
                w.writeheader()
                w.writerows(self.faults)
        summary = self.summarise()
        with open(os.path.join(self.out, "summary.json"), "w") as f:
            json.dump(summary, f, indent=2)
        md = self.markdown(summary)
        with open(os.path.join(self.out, "summary.md"), "w") as f:
            f.write(md)
        print(md)

    def summarise(self):
        by = {}
        for f in self.faults:
            by.setdefault(f["kind"], []).append(f)
        kinds = {}
        for k, fs in by.items():
            rec = sorted(f["reconnect_s"] for f in fs if f["recovered"])
            kinds[k] = {"count": len(fs), "stuck": sum(1 for f in fs if not f["recovered"]),
                        "p50_s": statistics.median(rec) if rec else None,
                        "p95_s": rec[min(len(rec) - 1, int(0.95 * len(rec)))] if rec else None,
                        "max_s": rec[-1] if rec else None}

        def growth(key):
            # Compare the median of the first and the last 10 % of samples (after a 5 min warm-up).
            xs = [s for s in self.samples if s["t"] > 300] or self.samples
            n = max(1, len(xs) // 10)
            a = statistics.median(s[key] for s in xs[:n])
            b = statistics.median(s[key] for s in xs[-n:])
            hours = max(1e-6, (xs[-1]["t"] - xs[0]["t"]) / 3600)
            return {"start": a, "end": b, "max": max(s[key] for s in xs), "per_hour": round((b - a) / hours, 1)}

        return {"hours": round((self.samples[-1]["t"]) / 3600, 2), "samples": len(self.samples),
                "faults": len(self.faults), "stuck": sum(1 for f in self.faults if not f["recovered"]),
                "by_kind": kinds,
                "core_rss_kb": growth("core_rss_kb"), "core_fds": growth("core_fds"),
                "shell_rss_kb": growth("shell_rss_kb") if not self.a.no_shell else None,
                "shell_fds": growth("shell_fds") if not self.a.no_shell else None,
                "workers_rss_kb": growth("workers_rss_kb"), "workers_fds": growth("workers_fds")}

    def markdown(self, s):
        lines = [f"# Soak run {os.path.basename(self.out)}", "",
                 f"{s['hours']} h, {s['samples']} samples, {s['faults']} faults, {s['stuck']} stuck", "",
                 "| Fault | Count | Stuck | Reconnect p50 | p95 | max |", "|---|---|---|---|---|---|"]
        for k, v in sorted(s["by_kind"].items()):
            fmt = lambda x: "–" if x is None else f"{x:.1f} s"
            lines.append(f"| {k} | {v['count']} | {v['stuck']} | {fmt(v['p50_s'])} | {fmt(v['p95_s'])} | {fmt(v['max_s'])} |")
        lines += ["", "| Process | Start | End | Max | Growth / h |", "|---|---|---|---|---|"]
        for key in ("core_rss_kb", "core_fds", "shell_rss_kb", "shell_fds", "workers_rss_kb", "workers_fds"):
            v = s.get(key)
            if v:
                lines.append(f"| {key} | {v['start']} | {v['end']} | {v['max']} | {v['per_hour']} |")
        return "\n".join(lines) + "\n"

    def cleanup(self):
        for p in (self.shell, self.core, self.login1, self.bus):
            if p and p.poll() is None:
                try:
                    os.killpg(p.pid, signal.SIGTERM) if p in (self.shell, self.core) else p.terminate()
                except (ProcessLookupError, PermissionError):
                    p.terminate()
        time.sleep(1)
        if not self.a.keep:
            for name, *_ in ENDPOINTS:
                self.docker("rm", "-f", f"remotewm-{name}", check=False)
        shutil.rmtree(self.runtime, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", required=True)
    ap.add_argument("--hours", type=float, default=2.0)
    ap.add_argument("--fault-interval", type=int, default=240)
    ap.add_argument("--out", default="")
    ap.add_argument("--bin", default=os.environ.get("REMOTEWM_SOAK_BIN", "/mnt/data/RemoteWM/build/kdectl/bin"))
    ap.add_argument("--no-shell", action="store_true")
    ap.add_argument("--keep", action="store_true", help="keep the endpoint containers afterwards")
    a = ap.parse_args()
    s = Soak(a)
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    try:
        s.run()
    except KeyboardInterrupt:
        s.log("interrupted")
        if s.samples:
            s.finish()
    finally:
        s.cleanup()


if __name__ == "__main__":
    main()
