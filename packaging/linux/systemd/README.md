# systemd user units

- `remotewm-core.service`: install to `/usr/lib/systemd/user/`, enable with `systemctl --user enable --now remotewm-core`.
- The companion (`remotewm-companion`, run on endpoints) ships its own unit under `apps/companion`; it is not packaged here.
- Paths in `ReadWritePaths` are provisional until the storage layout is finalised; verify against `libs/storage`.
