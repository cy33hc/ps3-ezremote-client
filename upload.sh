#!/usr/bin/env bash
#
# upload.sh — deploy the built ezRemote Client to a PS3 over FTP.
#
# Uploads:
#   * EBOOT.BIN           -> <REMOTE_DIR>/EBOOT.BIN
#   * pkgfiles/USRDIR/**  -> <REMOTE_DIR>/**   (recursive)
#
# REMOTE_DIR is the app's USRDIR on the console
# (/dev_hdd0/game/RMTC00001/USRDIR), exposed from the FTP server root.
# Existing remote files are overwritten; nothing is deleted.
#
# Usage:
#   ./upload.sh [--dry-run]
#
# Environment overrides:
#   FTP_HOST    (default 192.168.100.36)
#   FTP_PORT    (default 21)
#   FTP_USER    (default anonymous)
#   FTP_PASS    (default anonymous)
#   REMOTE_DIR  (default /dev_hdd0/game/RMTC00001/USRDIR)
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

FTP_HOST="${FTP_HOST:-192.168.100.36}"
FTP_PORT="${FTP_PORT:-21}"
FTP_USER="${FTP_USER:-anonymous}"
FTP_PASS="${FTP_PASS:-anonymous}"
REMOTE_DIR="${REMOTE_DIR:-/dev_hdd0/game/RMTC00001/USRDIR}"

USRDIR_LOCAL="$SCRIPT_DIR/pkgfiles/USRDIR"
DRY_RUN=0

for arg in "$@"; do
    case "$arg" in
        --dry-run|-n) DRY_RUN=1 ;;
        -h|--help)
            echo "Usage: ./upload.sh [--dry-run]"
            echo "Overrides: FTP_HOST FTP_PORT FTP_USER FTP_PASS REMOTE_DIR"
            exit 0 ;;
        *)
            echo "upload.sh: unknown argument '$arg' (try --help)" >&2
            exit 1 ;;
    esac
done

# --- locate EBOOT.BIN (pkg build output first, then repo root) ---
EBOOT=""
for cand in "$SCRIPT_DIR/build/pkg/USRDIR/EBOOT.BIN" "$SCRIPT_DIR/EBOOT.BIN"; do
    if [ -f "$cand" ]; then EBOOT="$cand"; break; fi
done
if [ -z "$EBOOT" ]; then
    echo "upload.sh: error: EBOOT.BIN not found." >&2
    echo "           looked in build/pkg/USRDIR/ and the repo root." >&2
    echo "           run 'make pkg' or 'make npdrm' first." >&2
    exit 1
fi
if [ ! -d "$USRDIR_LOCAL" ]; then
    echo "upload.sh: error: $USRDIR_LOCAL not found." >&2
    exit 1
fi

echo "ezRemote upload -> ftp://$FTP_HOST:$FTP_PORT$REMOTE_DIR"
echo "  EBOOT.BIN : $EBOOT"
echo "  assets    : $USRDIR_LOCAL"
if [ "$DRY_RUN" -eq 1 ]; then
    echo "  mode      : DRY RUN (nothing will be written)"
fi

python3 - "$FTP_HOST" "$FTP_PORT" "$FTP_USER" "$FTP_PASS" "$REMOTE_DIR" "$EBOOT" "$USRDIR_LOCAL" "$DRY_RUN" <<'PY'
import os
import sys
from ftplib import FTP, error_perm

host, port, user, passwd, remote_dir, eboot, usrdir = sys.argv[1:8]
port = int(port)
dry = len(sys.argv) > 8 and sys.argv[8] == "1"

remote_dir = remote_dir.rstrip("/")

# FTP() has no port argument (its 2nd positional is the user), so connect
# explicitly to host:port.
ftp = FTP()
ftp.connect(host, port, timeout=30)
ftp.login(user, passwd)
ftp.set_pasv(True)
print("  connected (remote pwd: %s)" % ftp.pwd())


def makedirs(path):
    """Create remote directories top-down; ignore ones that already exist."""
    if dry:
        return
    parts = []
    p = path
    while p and p not in ("", "/"):
        parts.append(p)
        p = os.path.dirname(p)
    for d in reversed(parts):
        try:
            ftp.mkd(d)
        except error_perm:
            pass  # already exists


def put(local, remote):
    if dry:
        print("  [dry-run] %s -> %s" % (local, remote))
        return
    with open(local, "rb") as f:
        ftp.storbinary("STOR " + remote, f)
    print("  uploaded %s" % remote)


makedirs(remote_dir)
put(eboot, remote_dir + "/EBOOT.BIN")

count = 0
for root, dirs, files in os.walk(usrdir):
    rel = os.path.relpath(root, usrdir)
    rroot = remote_dir if rel == "." else remote_dir + "/" + rel.replace(os.sep, "/")
    makedirs(rroot)
    for name in sorted(files):
        put(os.path.join(root, name), rroot + "/" + name)
        count += 1

ftp.quit()
print("  done: EBOOT.BIN + %d asset file(s)%s"
      % (count, " (dry run)" if dry else ""))
PY