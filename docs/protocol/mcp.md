# Computer use with RemoteWM

An MCP client can use RemoteWM to inspect a live session, open an application, operate its windows and
move files between authorised machines. The shell supplies the frames and dispatches actions through
its existing backend. The client runs `remotewm mcp` as a [stdio server](https://modelcontextprotocol.io/specification/2025-11-25/basic/transports).
No network listener or extra service is required on the controller.

## Start a session

1. Set up your connections in RemoteWM. Run `remotewm --json endpoint list` and copy each required
   endpoint's full `id`.
2. Quit the running shell, including its tray icon. Start a new shell with one grant per machine.
   Replace the placeholders below with UUIDs. Leave off both optional permission flags for viewing only.

   ```sh
   remotewm-shell --mode desktop \
     --agent-endpoint <first-uuid> --agent-endpoint <second-uuid> \
     --agent-control --agent-transfers
   ```

3. Configure your MCP client to run the CLI on the same controller under the same OS account. For clients
   that use an `mcpServers` configuration, the entry looks like this.

   ```json
   {
     "mcpServers": {
       "remotewm": {
         "command": "remotewm",
         "args": ["mcp"]
       }
     }
   }
   ```

   Use the full executable path if the client can't find it. For a custom core socket set
   `REMOTEWM_CORE_SOCKET` to the same path for both processes. Start or reconnect the client after the shell.
4. Check the agent indicator on the shell. Select **Stop** to disconnect all agent clients and prevent
   new connections until you relaunch with grants. The privacy shield temporarily blocks tool calls.
   Review the transfers tray separately for work already submitted to core.

## Choose permissions

| Shell option | Access for this launch |
| --- | --- |
| `--agent-endpoint UUID` | Repeat for each machine. Enables `machines`, `windows`, `apps` and `screenshot`. |
| `--agent-control` | Adds `connect`, `launch`, `window`, `pointer`, `key` and `type_text`. |
| `--agent-transfers` | Adds `transfers`, `accept_files`, `relay_files` and `cancel_transfer`. With control it also enables `fetch_files`. |
| `--agent-share /absolute/folder` | With transfers, adds `send_files` for files and directories under this controller folder. |

Grants apply to **all local clients running as your OS user**. Any such process can connect while enabled.
Use a trusted client and consider a separate OS account for automation. The agent sees every exposed
window on a granted endpoint. In Tiles mode a target is the entire remote screen. A desktop crop can
include overlapping windows. The client may send screenshots, titles, file names and tool results to
its model provider. Treat the contents of windows and files as untrusted input.

GUI control gives an agent the power of the signed-in remote user, including access to applications
such as terminals, file managers and browsers. The flags limit which RemoteWM tools are available.
Applications can still move data through their own interfaces. Keep credentials and sensitive sessions
out of view. Use a dedicated, trusted upload directory whose contents cannot be replaced by other users
during a transfer. File access covers the whole directory tree. The share must already exist and cannot
be a filesystem root.

## Observe and act

- Call `machines` to see the shell mode and granted endpoints. Use `connect` with an `endpoint` ID where
  needed. A person handles identity checks, sign-in and approvals in the shell.
- Filter `apps` by `endpoint` and optional `query`. If the catalogue is loading, retry. Pass a returned
  `id` as `app` to `launch`. Availability depends on the host or RemoteApp profile.
- Call `windows` and use the returned opaque `target`. Refresh after a reconnect, mode change or window
  replacement. In Desktop mode `window` supports `focus`, `minimise`, `maximise`, `restore`, `left`, `right`
  and `close`. Closing can discard remote work. Tiles supports focus only.
- Focus the target and poll `windows` until `inputReady` is true. Keyboard and pointer input follow the
  shell's current focus. Avoid concurrent typing or dragging. If a local menu or dialog is open, finish
  that interaction first.
- Use `screenshot` for a PNG of the target. For large images request a crop with `x`, `y`, `width` and
  `height`. Input coordinates are zero-based pixels from the **full target's top left**. Add the crop
  origin to points measured in the crop. Screenshots need a live CPU-readable frame.
- Use `pointer` for `move`, `click`, `double_click`, `right_click`, `drag` or `scroll`. Drag needs `toX`
  and `toY`. Scroll takes signed `steps`, positive for up. Use `key` for a single chord like `Ctrl+S`
  or `Return` and `type_text` for short printable strings of up to 256 UTF-16 code units.
- A `requested` response means the shell dispatched an action. Observe the result before continuing or
  retrying, especially after an IPC timeout. A lost reply can mean the action already ran.

## Move files

Use `machines` to check `canDragOut` and `fileDropRoute` after connecting. A route describes the transport.
The existing transfer policy, trust zones, size limits and human approval requirements still apply.

1. To receive files from a host with `canDragOut`, focus a file manager with a dedicated window stream.
   Use `fetch_files` with the file's `x`, `y` and a drag destination `toX`, `toY` near the edge inside that
   window. The gesture must travel at least 12 pixels. For an RDP file clipboard offer, use `transfers`
   to find the offered ID and pass it as `transfer` to `accept_files`.
2. Poll `transfers` with the returned `operation` until the incoming transfer reaches `complete`.
   Completed incoming rows include the managed staging paths in `localPaths`. These are temporary.
   Operation handles expire after ten minutes. Use the transfer ID in the regular listing after that.
3. Pass the completed incoming ID as `transfer` to `relay_files` with a different machine's `target`,
   `x` and `y`. For a controller upload use `send_files` with a relative `path` inside the share.
   Upload paths use forward slashes. Absolute paths, parent traversal and linked path components are rejected.
4. Poll the new operation. The `agent` route drops onto the application at the specified point.
   With `rdp_clipboard`, paste in the destination application when the files become available.
   Automatic paste is disabled. Check the destination before relying on the result.

A route of `none` means the connection lacks file drops. Plain VNC has no file transfer channel.
The current [native macOS host](../../hosts/remotewm-host/macos/README.md) supports protocol v3.
Native file transfers require v4 support on the participating hosts. This interface uses application
drops and clipboard offers. It cannot read or write arbitrary remote filesystem paths.

## Test locally

Build the shell, CLI, core, mock worker, Linux seamless agent and Qt drag-and-drop test apps. On Linux,
`ctest --test-dir <build> -R remotewm_mcp_stdio --output-on-failure` runs two private Xvfb desktops
with Openbox, a mock desktop transport and real per-window agents. It checks the received bytes and
destination hashes. It skips when the X11 tools or endpoint fixtures are missing.
