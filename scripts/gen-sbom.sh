#!/usr/bin/env bash
# Produce a simple SPDX-2.3-style JSON SBOM from third_party/manifest.lock.
#   scripts/gen-sbom.sh [output=build/sbom.spdx.json]
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"; cd "$ROOT"
OUT="${1:-build/sbom.spdx.json}"; mkdir -p "$(dirname "$OUT")"
python3 - "$OUT" <<'PY'
import json, sys, datetime, re
m = json.load(open("third_party/manifest.lock"))
now = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
pk = []
for c in m["components"]:
    pk.append({
        "SPDXID": "SPDXRef-" + re.sub(r"[^A-Za-z0-9.-]", "-", c["name"]),
        "name": c["name"], "versionInfo": c["version"],
        "licenseDeclared": c["license"], "downloadLocation": "NOASSERTION",
        "comment": f"linkage={c['linkage']}; scope={c.get('scope','shipping')}; purpose={c['purpose']}",
    })
doc = {"spdxVersion": "SPDX-2.3", "dataLicense": "CC0-1.0", "SPDXID": "SPDXRef-DOCUMENT",
       "name": "RemoteWorkspaceShell", "documentNamespace": "https://github.com/AdamFrisby/RemoteWM/sbom/" + now,
       "creationInfo": {"created": now, "creators": ["Tool: rws-gen-sbom"]}, "packages": pk}
json.dump(doc, open(sys.argv[1], "w"), indent=2)
print("wrote", sys.argv[1], len(pk), "packages")
PY
