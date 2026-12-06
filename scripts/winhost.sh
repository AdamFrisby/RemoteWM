#!/usr/bin/env bash
# rws-host for Windows (ADR 0011 tier 1): cross build, package, deploy to the test VM.
#
#   scripts/winhost.sh image              build the rws-mingw toolchain image (docker/mingw.Dockerfile)
#   scripts/winhost.sh build [Release]    configure + build rws-host.exe (static) in $RWS_WINHOST_BUILD
#   scripts/winhost.sh package            dist/rws-host.exe + SHA256SUMS under $RWS_WINHOST_BUILD/dist
#   scripts/winhost.sh deploy [USER]      scp rws-host.exe to the VM as USER (default from READY / rwsadmin) into
#                                         C:\Users\Public\rws-host\rws-host.exe (readable by every account)
#   scripts/winhost.sh ssh [USER] CMD...  run a PowerShell command on the VM
#   scripts/winhost.sh as USER ARGS...    run C:\Users\Public\rws-host\rws-host.exe ARGS inside USER's INTERACTIVE
#                                         desktop session (a one-shot scheduled task with an Interactive principal,
#                                         created over the admin SSH; no password involved) and print its --out
#                                         output. USER must be logged on (e.g. scripts/winvm.sh autologon on USER).
#
# Build tree: /mnt/data/RemoteWM/build/win-host (never under /tmp: RAM). VM facts come from
# /mnt/data/RemoteWM/vm/READY (ports, key, accounts) when present.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${RWS_MINGW_IMAGE:-rws-mingw}"
BUILD="${RWS_WINHOST_BUILD:-/mnt/data/RemoteWM/build/win-host}"
READY="${RWS_WINVM_READY:-/mnt/data/RemoteWM/vm/READY}"

ready_value() {  # ready_value KEY -> value of "KEY=value" / "KEY: value" in READY (empty when absent)
  [ -f "$READY" ] || return 0
  sed -n -E "s/^[[:space:]]*$1[[:space:]]*[:=][[:space:]]*//p" "$READY" | head -1 | tr -d '\r'
}
SSH_PORT="${RWS_WINVM_SSH_PORT:-$(ready_value SSH_PORT)}"; SSH_PORT="${SSH_PORT:-12222}"
SSH_KEY="${RWS_WINVM_SSH_KEY:-$(sed -n -E 's/^SSH:.* key ([^ ]+).*/\1/p' "$READY" 2>/dev/null | head -1)}"
ssh_opts() {
  local o=(-p "$SSH_PORT" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=10)
  [ -n "$SSH_KEY" ] && o+=(-i "$SSH_KEY")
  printf '%s\n' "${o[@]}"
}

in_image() {
  mkdir -p "$BUILD" "$ROOT/.cache/ccache-mingw"
  docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp -e CCACHE_DIR="$ROOT/.cache/ccache-mingw" \
    -v "$ROOT:$ROOT" -v "$BUILD:$BUILD" -w "$ROOT" "$IMAGE" "$@"
}

cmd="${1:-build}"; shift || true
case "$cmd" in
  image)
    docker build -t "$IMAGE" -f "$ROOT/docker/mingw.Dockerfile" "$ROOT/docker" ;;
  build)
    type="${1:-Release}"
    in_image cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE="$type" \
      -DCMAKE_TOOLCHAIN_FILE="$ROOT/docker/mingw-w64.cmake" -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
      -DRWS_BUILD_TESTS=OFF -DRWS_MODULES="libs/base;libs/seamless;libs/stream;apps/companion;hosts" \
      -DOPENSSL_ROOT_DIR=/opt/mingw -DOPENSSL_USE_STATIC_LIBS=ON -DProtobuf_USE_STATIC_LIBS=ON \
      -DZLIB_LIBRARY=/usr/x86_64-w64-mingw32/lib/libz.a -DZLIB_INCLUDE_DIR=/usr/x86_64-w64-mingw32/include
    in_image cmake --build "$BUILD" --target rws-host -j "$(nproc)"
    in_image x86_64-w64-mingw32-strip -o "$BUILD/bin/rws-host-stripped.exe" "$BUILD/bin/rws-host.exe"
    in_image x86_64-w64-mingw32-objdump -p "$BUILD/bin/rws-host.exe" | sed -n 's/^\s*DLL Name: //p' | sort -u | tr '\n' ' '
    echo; ls -la "$BUILD/bin/rws-host.exe" ;;
  package)
    mkdir -p "$BUILD/dist"
    cp "$BUILD/bin/rws-host-stripped.exe" "$BUILD/dist/rws-host.exe"
    (cd "$BUILD/dist" && sha256sum rws-host.exe > SHA256SUMS && cat SHA256SUMS) ;;
  deploy)
    user="${1:-rwsadmin}"
    mapfile -t o < <(ssh_opts)
    ssh "${o[@]}" "$user@127.0.0.1" "powershell -NoProfile -Command \"New-Item -ItemType Directory -Force -Path C:\\Users\\Public\\rws-host | Out-Null\""
    scp -P "$SSH_PORT" "${o[@]:2}" "$BUILD/dist/rws-host.exe" "$user@127.0.0.1:C:/Users/Public/rws-host/rws-host.exe"
    echo "deployed to C:\\Users\\Public\\rws-host\\rws-host.exe" ;;
  as)
    user="$1"; shift
    args="$*"
    case "$args" in *"'"*|*'"'*|*'`'*|*'$'*|*';'*) echo "as: arguments must not contain quotes, \$, \` or ;" >&2; exit 2 ;; esac
    if [ -n "${RWS_AS_EXE:-}" ]; then   # RWS_AS_EXE=notepad.exe: start that program in the session, do not wait
      exe="$RWS_AS_EXE"; argexpr="'$args'"; polls=4
    else
      exe='C:\Users\Public\rws-host\rws-host.exe'; argexpr="'$args --out ' + \$out"; polls=120
    fi
    script=$(cat <<PS
\$ErrorActionPreference = 'Stop'
\$out = 'C:\Users\Public\rws-host\out-' + [guid]::NewGuid().ToString('N') + '.txt'
\$name = 'RWSHostOnce-' + [guid]::NewGuid().ToString('N').Substring(0,8)
\$a = New-ScheduledTaskAction -Execute '$exe' -Argument ($argexpr)
\$p = New-ScheduledTaskPrincipal -UserId '$user' -LogonType Interactive -RunLevel Limited
\$s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Minutes 5)
Register-ScheduledTask -TaskName \$name -Action \$a -Principal \$p -Settings \$s | Out-Null
Start-ScheduledTask -TaskName \$name
for (\$i = 0; \$i -lt $polls; \$i++) { Start-Sleep -Milliseconds 500; if ((Get-ScheduledTask -TaskName \$name).State -ne 'Running') { break } }
Unregister-ScheduledTask -TaskName \$name -Confirm:\$false
if (Test-Path \$out) { Get-Content \$out; Remove-Item \$out -Force } elseif ('$polls' -eq '4') { 'started' } else { 'no output (is $user logged on interactively?)' }
PS
)
    enc=$(printf '%s' "$script" | iconv -f utf-8 -t utf-16le | base64 -w0)
    mapfile -t o < <(ssh_opts)
    ssh "${o[@]}" "rwsadmin@127.0.0.1" "powershell -NoProfile -NonInteractive -EncodedCommand $enc" 2>&1 | grep -v -e '^#< CLIXML' -e '^<Objs' ;;
  ssh)
    user="${1:-rwsadmin}"; shift || true
    mapfile -t o < <(ssh_opts)
    ssh "${o[@]}" "$user@127.0.0.1" "powershell -NoProfile -Command \"$*\"" ;;
  *) sed -n '2,15p' "$0"; exit 2 ;;
esac
