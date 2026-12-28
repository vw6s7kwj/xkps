#!/usr/bin/env bash
# Downloads OpenOrbis v0.5.4, finds its real root folder, and reports the exact failing line.
set -Eeuo pipefail
trap 'echo "::error::setup-toolchain.sh line $LINENO failed: $BASH_COMMAND"' ERR

URL="${TOOLCHAIN_URL:-https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain/releases/download/v0.5.4/toolchain-llvm-18.tar.gz}"
DEST="${TOOLCHAIN_DEST:-${RUNNER_TEMP:-/tmp}/openorbis}"

rm -rf "$DEST"
mkdir -p "$DEST"

echo "Downloading: $URL"
curl -fL --retry 5 --retry-delay 3 -sS -o "$DEST/toolchain.tar.gz" "$URL"
ls -l "$DEST/toolchain.tar.gz"

echo "Extracting..."
tar -xzf "$DEST/toolchain.tar.gz" -C "$DEST"
rm "$DEST/toolchain.tar.gz"

# Some releases wrap a second archive inside the first one.
while IFS= read -r inner; do
  echo "Extracting inner archive: $inner"
  tar -xf "$inner" -C "$(dirname "$inner")"
  rm "$inner"
done < <(find "$DEST" -maxdepth 3 -type f \( -name '*.tar.gz' -o -name '*.tar' \))

# link.x marks the toolchain root, whatever the folder is called.
LINK="$(find "$DEST" -type f -name link.x -print -quit)"
if [ -z "$LINK" ]; then
  echo "::error::link.x not found. Archive contents:"
  find "$DEST" -maxdepth 3
  exit 1
fi

ROOT="$(dirname "$LINK")"
export OO_PS4_TOOLCHAIN="$ROOT"
if [ -n "${GITHUB_ENV:-}" ]; then
  echo "OO_PS4_TOOLCHAIN=$ROOT" >> "$GITHUB_ENV"
fi
chmod -R +x "$ROOT/bin" 2>/dev/null || true

echo "OK: OO_PS4_TOOLCHAIN=$ROOT"
ls "$ROOT"
