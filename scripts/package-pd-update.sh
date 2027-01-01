#!/bin/sh
set -eu
if [ "$#" -lt 5 ] || [ "$#" -gt 6 ]; then
  echo "usage: $0 <system-root> <version> <build> <ed25519-private-key> <archive-url> [x86_64|arm64]" >&2
  exit 2
fi
ROOT=$(CDPATH= cd -- "$1" && pwd)
VERSION=$2
BUILD=$3
KEY=$(CDPATH= cd -- "$(dirname -- "$4")" && pwd)/$(basename -- "$4")
URL=$5
ARCH=${6:-x86_64}
case "$ARCH" in x86_64|arm64) ;; *) echo "invalid architecture: $ARCH" >&2; exit 1 ;; esac
case "$BUILD" in ""|*[!A-Za-z0-9._-]*) echo "invalid build identifier" >&2; exit 1 ;; esac
case "$ARCH:$URL" in
  "x86_64:https://github.com/Lord-Grumpypants/PureDarwin/releases/download/"*/"update.tar.xz") ;;
  "arm64:https://github.com/Lord-Grumpypants/PureDarwin/releases/download/"*/"update-arm64.tar.xz") ;;
  *) echo "invalid GitHub Release asset URL for $ARCH" >&2; exit 1 ;;
esac
OUT=${PD_UPDATE_OUT:-"$PWD/pd-update-release"}
mkdir -p "$OUT"
TMP=$(mktemp -d "${TMPDIR:-/tmp}/pd-update.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM
# Package every top-level system-root entry except user data and shared
# Library state. Applications is handled specially: include only real .app
# bundles, preserving their paths and omitting ordinary parent directories.
python3 - "$ROOT" "$TMP/update.tar" <<'PY'
import os
import sys
import tarfile

root, output = sys.argv[1:]
# Filesystem bookkeeping, user data, and shared mutable state.
excluded = {"Users", "Library", "lost+found"}

def root_owner(member):
    member.uid = 0
    member.gid = 0
    member.uname = "root"
    member.gname = "wheel"
    return member

with tarfile.open(output, "w", format=tarfile.PAX_FORMAT) as archive:
    for name in sorted(os.listdir(root)):
        if name in excluded:
            continue

        path = os.path.join(root, name)

        if name == "Applications":
            # Preserve the Applications directory, but package only real
            # .app bundles rather than user-owned parent directories.
            archive.add(path, arcname=name, recursive=False, filter=root_owner)
            if not os.path.isdir(path) or os.path.islink(path):
                continue

            for current, dirs, _files in os.walk(path, topdown=True, followlinks=False):
                dirs.sort()
                for entry in dirs[:]:
                    app_path = os.path.join(current, entry)
                    if entry.endswith(".app") and not os.path.islink(app_path):
                        relative = os.path.relpath(app_path, root)
                        archive.add(
                            app_path,
                            arcname=relative,
                            recursive=True,
                            filter=root_owner,
                        )
                        # Treat each app bundle as an atomic application tree.
                        dirs.remove(entry)
            continue

        archive.add(path, arcname=name, recursive=True, filter=root_owner)
PY
xz -T0 -9e -c "$TMP/update.tar" > "$TMP/update.tar.xz"
if command -v shasum >/dev/null 2>&1; then
  HASH=$(shasum -a 256 "$TMP/update.tar.xz" | awk '{print $1}')
else
  HASH=$(sha256sum "$TMP/update.tar.xz" | awk '{print $1}')
fi
SIZE=$(python3 -c 'import os,sys; print(os.path.getsize(sys.argv[1]))' "$TMP/update.tar.xz")
{
  if [ "$ARCH" = arm64 ]; then
    printf 'PDUPDATE2\n'
    printf 'version=%s\n' "$VERSION"
    printf 'arch=%s\n' "$ARCH"
  else
    # Keep the original x86_64 format so already-installed x86_64 systems can update.
    printf 'PDUPDATE1\n'
    printf 'version=%s\n' "$VERSION"
  fi
  printf 'build=%s\n' "$BUILD"
  printf 'sha256=%s\n' "$HASH"
  printf 'size=%s\n' "$SIZE"
  printf 'url=%s\n' "$URL"
} > "$TMP/manifest"
openssl pkeyutl -sign -rawin -inkey "$KEY" -in "$TMP/manifest" -out "$TMP/manifest.sig"
test "$(wc -c < "$TMP/manifest.sig" | tr -d "[:space:]")" -eq 64 || { echo "Ed25519 signature must be exactly 64 bytes" >&2; exit 1; }
openssl pkey -in "$KEY" -pubout -out "$TMP/signing-public.pem"
openssl pkeyutl -verify -rawin -pubin -inkey "$TMP/signing-public.pem" -sigfile "$TMP/manifest.sig" -in "$TMP/manifest"
if [ "$ARCH" = arm64 ]; then cp "$TMP/update.tar.xz" "$OUT/update-arm64.tar.xz"; else cp "$TMP/update.tar.xz" "$OUT/update.tar.xz"; fi
cp "$TMP/manifest" "$OUT/manifest"
cp "$TMP/manifest.sig" "$OUT/manifest.sig"
echo "Created signed update in $OUT"
echo "Publish manifest and manifest.sig to the $ARCH update feed; upload the matching archive to the GitHub Release."
