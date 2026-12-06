#!/usr/bin/env bash
# First-boot provisioning of a RemoteWM Linux desktop test VM (run as root by cloud-init; see scripts/linuxvm.sh).
#   rws-provision.sh <kde|gnome|xfce> <user>
# Installs the desktop, sets up autologin into the graphical session, disables sleep/lock/screensaver and
# installs (but does not enable) the DE's built-in remote access server. Progress lines "RWS: ..." go to the
# serial console, which the host follows; the final line is RWS-PROVISION-DONE. No secrets are handled here.
set -uo pipefail
VM="$1"; U="$2"; H="/home/$U"
exec > >(tee -a /var/log/rws-provision.log) 2>&1
say() { echo "RWS: $*"; echo "RWS: $*" >/dev/ttyS0 2>/dev/null || true; }
fail() { say "FAILED: $*"; echo "RWS-PROVISION-FAILED" >/dev/ttyS0; exit 1; }
export DEBIAN_FRONTEND=noninteractive
APT=(apt-get -y -q -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold)

say "provisioning $VM for user $U ($(. /etc/os-release; echo "$PRETTY_NAME"))"
# Keep the package manager free for our installs and later tests.
systemctl disable --now unattended-upgrades.service apt-daily.timer apt-daily-upgrade.timer 2>/dev/null || true
systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target suspend-then-hibernate.target

for i in 1 2 3; do "${APT[@]}" update && break; sleep 10; done
say "apt update done"

common=(linux-image-generic qemu-guest-agent socat xdotool xclip wl-clipboard x11-utils x11-xserver-utils
        pulseaudio-utils sound-theme-freedesktop python3 tigervnc-tools
        libxcb-composite0 libxcb-damage0 libxcb-xfixes0 libxcb-shm0 libxcb-xtest0 zlib1g)
case "$VM" in
  kde)   de=(kubuntu-desktop krdp kate) ;;
  gnome) de=(ubuntu-desktop-minimal gnome-remote-desktop gnome-text-editor) ;;
  xfce)  de=(xubuntu-core xrdp xorgxrdp x11vnc mousepad thunar xfce4-terminal) ;;
  *) fail "unknown vm $VM" ;;
esac
# Install what exists (a missing optional package must not abort the whole desktop).
want=()
for p in "${common[@]}" "${de[@]}"; do
  if apt-cache show "$p" >/dev/null 2>&1; then want+=("$p"); else say "package $p not available, skipped"; fi
done
say "installing ${#want[@]} packages: ${want[*]}"
t0=$SECONDS
for i in 1 2 3; do "${APT[@]}" install "${want[@]}" && break; say "apt install attempt $i failed, retrying"; sleep 20; done
dpkg -s "${de[0]}" >/dev/null 2>&1 || fail "${de[0]} not installed"
say "packages installed in $(( (SECONDS - t0) / 60 )) min"
# xrdp also needs the cert group; harmless elsewhere.
getent group ssl-cert >/dev/null && usermod -aG ssl-cert xrdp 2>/dev/null || true

# Nothing should pop up or lock during tests.
"${APT[@]}" purge light-locker xfce4-screensaver gnome-initial-setup plasma-welcome update-notifier 2>/dev/null || true
install -d -o "$U" -g "$U" "$H/.config" "$H/.config/autostart"

case "$VM" in
  kde)
    install -d /etc/sddm.conf.d
    sess=plasma
    [ -f /usr/share/wayland-sessions/plasma.desktop ] || sess="$(basename "$(ls /usr/share/wayland-sessions/*.desktop | head -1)" .desktop)"
    printf '[Autologin]\nUser=%s\nSession=%s\nRelogin=false\n' "$U" "$sess" >/etc/sddm.conf.d/50-rws-autologin.conf
    say "sddm autologin -> $U, session $sess (wayland)"
    cat >"$H/.config/kscreenlockerrc" <<'EOF'
[Daemon]
Autolock=false
LockOnResume=false
Timeout=0
EOF
    cat >"$H/.config/powerdevilrc" <<'EOF'
[AC][Display]
DimDisplayWhenIdle=false
TurnOffDisplayWhenIdle=false
LockBeforeTurnOffDisplay=false

[AC][SuspendAndShutdown]
AutoSuspendAction=0
LidAction=0
EOF
    # Skip the first-run welcome and KWallet first-use wizard nags.
    printf '[General]\nShouldShow=false\n' >"$H/.config/plasma-welcomerc"
    ;;
  gnome)
    cat >/etc/gdm3/custom.conf <<EOF
# RWS test VM: autologin into the GNOME Wayland session.
[daemon]
AutomaticLoginEnable=true
AutomaticLogin=$U
WaylandEnable=true

[security]

[xdmcp]

[chooser]

[debug]
EOF
    install -d /etc/dconf/profile /etc/dconf/db/local.d
    [ -f /etc/dconf/profile/user ] || printf 'user-db:user\nsystem-db:local\n' >/etc/dconf/profile/user
    grep -q 'system-db:local' /etc/dconf/profile/user || echo 'system-db:local' >>/etc/dconf/profile/user
    cat >/etc/dconf/db/local.d/00-rws-test <<'EOF'
[org/gnome/desktop/session]
idle-delay=uint32 0

[org/gnome/desktop/screensaver]
lock-enabled=false
idle-activation-enabled=false
ubuntu-lock-on-suspend=false

[org/gnome/desktop/lockdown]
disable-lock-screen=true

[org/gnome/settings-daemon/plugins/power]
sleep-inactive-ac-type='nothing'
sleep-inactive-battery-type='nothing'
idle-dim=false

[org/gnome/desktop/notifications]
show-banners=false
EOF
    dconf update
    echo yes >"$H/.config/gnome-initial-setup-done"
    say "gdm autologin -> $U (wayland); idle/lock/sleep disabled via dconf"
    ;;
  xfce)
    install -d /etc/lightdm/lightdm.conf.d
    printf '[Seat:*]\nautologin-user=%s\nautologin-user-timeout=0\nautologin-session=xfce\nuser-session=xfce\n' "$U" \
      >/etc/lightdm/lightdm.conf.d/50-rws-autologin.conf
    # On 26.04 xubuntu-core's recommends drag in gdm3 + gnome-shell, and gdm3 wins the display manager slot.
    echo /usr/sbin/lightdm >/etc/X11/default-display-manager
    systemctl disable gdm3 2>/dev/null || true
    ln -sf /usr/lib/systemd/system/lightdm.service /etc/systemd/system/display-manager.service
    getent group autologin >/dev/null || groupadd -r autologin
    usermod -aG autologin "$U"
    x="$H/.config/xfce4/xfconf/xfce-perchannel-xml"; install -d "$x"
    cat >"$x/xfce4-power-manager.xml" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<channel name="xfce4-power-manager" version="1.0">
  <property name="xfce4-power-manager" type="empty">
    <property name="dpms-enabled" type="bool" value="false"/>
    <property name="blank-on-ac" type="int" value="0"/>
    <property name="dpms-on-ac-sleep" type="uint" value="0"/>
    <property name="dpms-on-ac-off" type="uint" value="0"/>
    <property name="inactivity-on-ac" type="uint" value="0"/>
    <property name="lock-screen-suspend-hibernate" type="bool" value="false"/>
  </property>
</channel>
EOF
    cat >"$H/.config/autostart/rws-no-blank.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=RWS test: no screen blanking
Exec=xset s off -dpms
X-GNOME-Autostart-enabled=true
EOF
    # xrdp sessions start XFCE too (startwm.sh -> Xsession -> ~/.xsession).
    echo xfce4-session >"$H/.xsession"
    # Built-in servers are installed but left disabled until scripts/linuxvm.sh xfce access enables them.
    systemctl disable xrdp xrdp-sesman 2>/dev/null || true
    say "lightdm autologin -> $U (xfce, X11); screensaver/locker removed, DPMS off"
    ;;
esac

systemctl set-default graphical.target
chown -R "$U:$U" "$H"
# The seed ISO is detached after create; cloud-init has nothing more to do on later boots.
touch /etc/cloud/cloud-init.disabled
"${APT[@]}" clean
sync
say "provisioning finished in $(( SECONDS / 60 )) min"
echo "RWS-PROVISION-DONE" >/dev/ttyS0
