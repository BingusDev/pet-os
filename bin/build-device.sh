#!/bin/bash
# Build a CardputerZero app for the device (aarch64) on a remote Linux host with Docker,
# inside debian:trixie. BUILD_HOST=<ssh host> picks the host (default grandworld-pi).
# Usage: bin/build-device.sh <local-project-dir> [--package]   (e.g. sdk/Template, pet-os)
#   --package  also run CPack (cp0-cross-deb preset), list the .deb contents, and copy
#              the .deb back to <project>/dist/ on this Mac.
set -euo pipefail
HOST="${BUILD_HOST:-grandworld-pi}"
SRC="${1:?project dir}"; NAME=$(basename "$SRC"); PACKAGE="${2:-}"
[[ "$NAME" =~ ^[A-Za-z0-9._-]+$ ]] || { echo "invalid project dir name: $NAME" >&2; exit 2; }
if [[ -n "$PACKAGE" && "$PACKAGE" != "--package" ]]; then
  echo "unknown option: $PACKAGE" >&2
  exit 2
fi
ssh "$HOST" "mkdir -p pet-build"
rsync -a --delete --exclude build --exclude .cache --exclude dist "$SRC"/ "$HOST:pet-build/$NAME/"
ssh "$HOST" bash -s -- "$NAME" "$PACKAGE" <<'REMOTE_EOF'
set -euo pipefail
NAME="$1"
PACKAGE="$2"
cd "$HOME/pet-build"
docker run --rm \
  -v "$PWD/$NAME:/src" \
  -w /src \
  -e "HOST_UID=$(id -u)" \
  -e "HOST_GID=$(id -g)" \
  -e "PACKAGE=$PACKAGE" \
  debian:trixie bash -c '
    rc=0
    (
      set -e
      apt-get -o Acquire::ForceIPv4=true -o Acquire::Retries=3 update -qq
      cross=""
      if [ "$(dpkg --print-architecture)" != "arm64" ]; then
        cross="gcc-aarch64-linux-gnu g++-aarch64-linux-gnu"
      fi
      # shellcheck disable=SC2086
      DEBIAN_FRONTEND=noninteractive apt-get -o Acquire::ForceIPv4=true -o Acquire::Retries=3 install -y -qq \
        build-essential cmake ninja-build git pkg-config dpkg-dev curl ca-certificates $cross >/dev/null
      cmake --preset cp0-cross
      cmake --build --preset cp0-cross-rel
      echo BUILD_OK
      if [ "$PACKAGE" = "--package" ]; then
        rm -rf dist
        cpack --preset cp0-cross-deb >/dev/null
        for d in dist/*.deb; do
          echo "PACKAGE_OK $d"
          dpkg-deb -I "$d" | sed -n "/Package:/,/Description:/p"
          dpkg-deb -c "$d"
        done
      fi
    ) || rc=$?
    chown -R "$HOST_UID:$HOST_GID" build .cache dist 2>/dev/null || true
    exit "$rc"
  '
REMOTE_EOF
echo "Built: $HOST:pet-build/$NAME/build/cp0-cross/Release/"
if [[ "$PACKAGE" == "--package" ]]; then
  mkdir -p "$SRC/dist"
  rsync -a "$HOST:pet-build/$NAME/dist/" "$SRC/dist/"
  echo "Package copied to: $SRC/dist/"
fi
