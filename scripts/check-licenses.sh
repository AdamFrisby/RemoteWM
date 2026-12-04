#!/usr/bin/env bash
# Licence gate (design 21.5, 49.8, 40.3). Fails if shipping code references or links GPL VNC libraries.
#  1. Source scan: GPL library headers / includes.
#  2. Link scan: with a built tree, no binary under build/*/bin may depend on a GPL library.
#  3. Manifest scan: third_party/manifest.lock must not list GPL entries with linkage other than "process"/"none".
# GPL test servers (Xvnc, x11vnc, xrdp) are allowed ONLY as separate processes in tests.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"; cd "$ROOT"
fail=0
BAD_INC='rfb/rfbclient\.h|rfb/rfb\.h|<rfb/|rfbclient|libvncclient|libvncserver|tigervnc|rfb::|<xrdp|xrdp/'
if grep -rInE --include='*.h' --include='*.hpp' --include='*.cpp' --include='*.cc' --include='*.c' \
     --exclude-dir=build --exclude-dir=.cache --exclude-dir=third_party --exclude-dir=tests --exclude-dir=docs \
     -e "#include.*(${BAD_INC})" apps libs workers tools 2>/dev/null; then
  echo "check-licenses: GPL VNC/RDP header included in shipping source" >&2; fail=1
fi
if grep -rInE --include='CMakeLists.txt' --include='*.cmake' --exclude-dir=build --exclude-dir=.cache \
     -e 'vncclient|vncserver|LibVNC|tigervnc' apps libs workers cmake CMakeLists.txt 2>/dev/null; then
  echo "check-licenses: GPL VNC library referenced by CMake" >&2; fail=1
fi
GPL_SO='libvncclient|libvncserver|libXvnc|libgpl|libreadline\.so\.[0-7]'
for bin in $(find build -type f -perm -u+x \( -path '*/bin/*' -o -name '*.so*' \) 2>/dev/null); do
  if file "$bin" 2>/dev/null | grep -q ELF && ldd "$bin" 2>/dev/null | grep -qE "$GPL_SO"; then
    echo "check-licenses: $bin links a GPL library" >&2; fail=1
  fi
done
if [ -f third_party/manifest.lock ]; then
  python3 - <<'PY' || fail=1
import json, sys
m = json.load(open("third_party/manifest.lock"))
bad = [c["name"] for c in m["components"]
       if "GPL" in c["license"].replace("LGPL", "") and c["linkage"] not in ("process", "none")]
if bad:
    print("check-licenses: GPL components with linkage other than process:", bad, file=sys.stderr); sys.exit(1)
PY
fi
[ "$fail" = 0 ] && echo "check-licenses: ok" || exit 1
