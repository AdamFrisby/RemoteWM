#!/usr/bin/env python3
"""Sign a fresh local staging copy only when explicitly invoked with --sign."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

BUNDLE_ID = "org.remotewm.remotewm-host"


def output(*args):
    return subprocess.check_output(args, stderr=subprocess.STDOUT, text=True)


def identity(listing):
    matches = re.findall(r'^\s*\d+\)\s+([a-fA-F0-9]{40})\s+"Apple Development:', listing, re.M)
    if len(matches) != 1:
        raise SystemExit("Expected exactly one valid Apple Development identity.")
    return matches[0]


def requirement(app):
    output("codesign", "--verify", "--deep", "--strict", app)
    info = output("codesign", "-d", "-r-", "--verbose=2", app)
    if "Identifier=" + BUNDLE_ID not in info.splitlines():
        raise SystemExit("Unexpected app identifier.")
    if "Signature=adhoc" in info.splitlines():
        return None
    for line in info.splitlines():
        if line.startswith("designated => ") and "cdhash" not in line:
            return line.removeprefix("designated => ")
    raise SystemExit("Missing stable designated requirement.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path, help="New .app under the project build directory")
    parser.add_argument("--previous", type=Path, help="Earlier certificate-signed stage to compare")
    parser.add_argument("--sign", action="store_true", help="Use the private identity. Default is a read-only check.")
    args = parser.parse_args()
    dest = args.destination.resolve()
    root = Path(__file__).resolve().parents[3] / "build"
    if dest.suffix != ".app" or not dest.is_relative_to(root.resolve()) or args.destination.is_symlink() or dest.exists():
        raise SystemExit("Use an unused staging path under build/.")
    if dest.is_relative_to(args.source.resolve()):
        raise SystemExit("Staging path must be outside the source bundle.")
    signing_id = identity(output("/usr/bin/security", "find-identity", "-v", "-p", "codesigning"))
    installed = Path.home() / "Applications/RemoteWM Host.app"
    baseline = requirement(installed) if installed.exists() else None
    source_req = requirement(args.source)
    prior = requirement(args.previous) if args.previous else None
    if args.previous and not prior:
        raise SystemExit("The previous comparison build must be certificate signed.")
    if not args.sign:
        print("Preflight passed. No private key used or bundle written.")
        return
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        app = Path(tmp) / dest.name
        output("ditto", args.source, app)
        output("codesign", "--force", "--sign", signing_id, "--options", "runtime", "--timestamp=none",
               "--entitlements", Path(__file__).parent / "bundle/remotewm-host.entitlements", app)
        current = requirement(app)
        if not current or any(r and r != current for r in (baseline, prior, source_req)):
            raise SystemExit("Signing requirement changed. Staging refused.")
        app.rename(dest)
    print("Verified certificate-signed stage." if not (baseline or prior) else "Verified matching designated requirements.")


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as error:
        raise SystemExit(f"{Path(error.cmd[0]).name} failed. No stage published.") from None
