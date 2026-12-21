#!/bin/bash
# Run inside WSL Ubuntu-24.04 as root.
# Applies the caihong overlay to Mu-Silicium and builds the UEFI image.
set -euo pipefail

TREE=${MU_TREE:-/root/pad2-woa/Mu-Silicium}
OVERLAY=${OVERLAY:-/root/pad2-woa/overlay}
LOG=${LOG:-/root/pad2-woa/build-caihong.log}

cd "$TREE"
echo "Mu-Silicium: $(git rev-parse --short HEAD)"
[ -d "$OVERLAY/Platforms/OnePlus/caihongPkg" ] || { echo "overlay missing: $OVERLAY"; exit 1; }

rm -rf Platforms/OnePlus/caihongPkg
cp -r "$OVERLAY/Platforms/OnePlus/caihongPkg" Platforms/OnePlus/caihongPkg
mkdir -p Resources/Configs Resources/DTBs
cp "$OVERLAY/Resources/Configs/caihong.toml" Resources/Configs/caihong.toml
cp "$OVERLAY/Resources/DTBs/caihong.dtb" Resources/DTBs/caihong.dtb
find Platforms/OnePlus/caihongPkg -name '__pycache__' -prune -exec rm -rf {} +

echo "sha256 dtb: $(sha256sum Resources/DTBs/caihong.dtb | cut -d' ' -f1)"
export CLANGPDB_AARCH64_PREFIX=aarch64-linux-gnu-
python3 build_uefi.py -d caihong -r DEBUG -c 2>&1 | tee "$LOG"

echo "== outputs =="
ls -la Mu-caihong* 2>/dev/null || true
