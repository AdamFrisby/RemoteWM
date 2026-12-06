#!/usr/bin/env bash
# Sanity checks for the controller .deb: expected files, executable workers, no GPL library in Depends, unit and
# desktop files valid (when desktop-file-validate / appstreamcli / systemd-analyze are installed).
#   packaging/linux/check-deb.sh remotewm_<v>_amd64.deb
set -euo pipefail
DEB="$1"
fail=0
err() { echo "check-deb: $*" >&2; fail=1; }
contents="$(dpkg-deb -c "$DEB")"
for f in ./usr/bin/remotewm-core ./usr/bin/remotewm-shell ./usr/bin/remotewm \
         ./usr/libexec/remotewm/remotewm-rdp-worker ./usr/libexec/remotewm/remotewm-vnc-worker \
         ./usr/lib/systemd/user/remotewm-core.service ./usr/share/applications/io.remotewm.Shell.desktop \
         ./usr/share/metainfo/io.remotewm.Shell.metainfo.xml ./usr/share/icons/hicolor/scalable/apps/io.remotewm.Shell.svg \
         ./usr/share/remotewm/autostart/io.remotewm.Shell.desktop ./usr/share/doc/remotewm/README.Debian; do
  grep -qF " $f" <<<"$contents" || err "missing $f"
done
depends="$(dpkg-deb -f "$DEB" Depends)"
echo "Depends: $depends"
# No GPL library may be linked into a shipping binary (scripts/check-licenses.sh); FFmpeg builds are checked by name.
if grep -qiE 'libvncclient|libvncserver|libreadline[0-7]|libpostproc|libavfilter' <<<"$depends"; then
  err "a GPL library is in Depends"
fi
grep -q 'libsecret-1' <<<"$depends" || err "libsecret-1 missing from Depends (vault would have no Secret Service sealer)"
grep -q 'libqt6dbus6' <<<"$depends" || err "libqt6dbus6 missing from Depends (portal, tray, lock signals)"
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
dpkg-deb -x "$DEB" "$tmp"
for b in "$tmp"/usr/bin/* "$tmp"/usr/libexec/remotewm/*; do
  [ -x "$b" ] || err "not executable: $b"
  if readelf -d "$b" 2>/dev/null | grep -qE 'R(UN)?PATH'; then err "RPATH left in $b"; fi
done
if command -v desktop-file-validate >/dev/null; then
  desktop-file-validate "$tmp/usr/share/applications/io.remotewm.Shell.desktop" || err "desktop file invalid"
  desktop-file-validate "$tmp/usr/share/remotewm/autostart/io.remotewm.Shell.desktop" || err "autostart file invalid"
else echo "check-deb: desktop-file-validate not installed, skipped"; fi
if command -v appstreamcli >/dev/null; then
  appstreamcli validate --no-net --pedantic "$tmp/usr/share/metainfo/io.remotewm.Shell.metainfo.xml" || err "metainfo invalid"
else echo "check-deb: appstreamcli not installed, skipped"; fi
if command -v systemd-analyze >/dev/null; then
  # Point ExecStart at the extracted binary so verify does not need the package installed.
  sed "s|/usr/bin/remotewm-core|$tmp/usr/bin/remotewm-core|" "$tmp/usr/lib/systemd/user/remotewm-core.service" \
    >"$tmp/remotewm-core.service"
  mkdir -m 0700 -p "$tmp/run"
  out="$(XDG_RUNTIME_DIR="$tmp/run" systemd-analyze --user verify "$tmp/remotewm-core.service" 2>&1 || true)"
  if grep -vE 'Failed to (connect|create)|bus|XDG_RUNTIME_DIR|graphical-session|Documentation=' <<<"$out" | grep -qE '\S'; then
    echo "$out" >&2; err "systemd unit does not verify"
  fi
else echo "check-deb: systemd-analyze not installed, skipped"; fi
[ "$fail" = 0 ] && echo "check-deb: ok ($DEB)" || exit 1
