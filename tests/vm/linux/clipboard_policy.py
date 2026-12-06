#!/usr/bin/env python3
"""TEST-ONLY workaround: give every connection profile in an (isolated, stopped) rws-core state a bidirectional
text clipboard policy. `rws endpoint add` creates profiles without `clipboardPolicy`, which reaches the workers as
CLIPBOARD_DIRECTION_DISABLED (see docs/testing/linux-vms.md, Findings). Run only while that core is stopped.

  clipboard_policy.py DATA_DIR/rws.sqlite
"""
import json
import sqlite3
import sys

db = sqlite3.connect(sys.argv[1])
n = 0
for pid, s in db.execute("select profile_id, settings_json from connection_profiles").fetchall():
    o = json.loads(s)
    o["clipboardPolicy"] = {"direction": "CLIPBOARD_DIRECTION_BIDIRECTIONAL", "allowText": True}
    db.execute("update connection_profiles set settings_json=? where profile_id=?", (json.dumps(o), pid))
    n += 1
db.commit()
print(f"clipboardPolicy set on {n} profiles")
