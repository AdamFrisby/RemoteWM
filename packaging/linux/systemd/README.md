# systemd user units

- `remotewm-core.service`: installed to `/usr/lib/systemd/user/` by the `.deb`; the package enables it globally
  (`systemctl --global enable remotewm-core.service`), so it starts with each graphical login
  (`WantedBy=graphical-session.target`). `Type=notify`: core sends `READY=1` once its API socket listens.
  `Restart=on-failure` (2 s, at most 5 starts per 2 min).
- Per user: `systemctl --user disable --now remotewm-core` opts out; `journalctl --user -u remotewm-core` shows
  core's and its workers' logs.
- Filesystem sandboxing (`ProtectHome`, `PrivateTmp`, …) is deliberately not used: in a user manager it needs
  unprivileged user namespaces, which some distributions restrict, and core must read/write its state
  (`~/.local/share/remotewm`), transfer folders and the drops cache. Workers sandbox themselves.
- The companion (`remotewm-companion`, runs on endpoints) ships its own unit under `apps/companion/packaging`; it is
  not part of the controller package.
