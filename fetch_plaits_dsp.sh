#!/usr/bin/env bash
set -euo pipefail

PROJECT_DIR="/home/cyrano/data/cloud.local.lan/Code/apps/synapsDSP"
TARGET_DIR="${1:-$PROJECT_DIR/third_party/plaits_src}"
TMP_DIR="$(mktemp -d)"
REPO_URL="https://github.com/pichenettes/eurorack.git"

cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

mkdir -p "$TARGET_DIR"

git clone --depth 1 --filter=blob:none --sparse "$REPO_URL" "$TMP_DIR/eurorack"
cd "$TMP_DIR/eurorack"

# Nur plaits/, stmlib/ und LICENSE aus dem Repository holen
git sparse-checkout set --no-cone /plaits/dsp/ /plaits/resources.h /plaits/resources.cc /stmlib/dsp/ /stmlib/utils/ /LICENSE

rm -rf "$TARGET_DIR/plaits" "$TARGET_DIR/stmlib"
mkdir -p "$TARGET_DIR/plaits" "$TARGET_DIR/stmlib"

cp -r plaits/dsp "$TARGET_DIR/plaits/"
cp plaits/resources.h plaits/resources.cc "$TARGET_DIR/plaits/"
cp -r stmlib/dsp "$TARGET_DIR/stmlib/"
cp -r stmlib/utils "$TARGET_DIR/stmlib/"
cp LICENSE "$TARGET_DIR/LICENSE"

echo "Fertig: Quellen liegen unter $TARGET_DIR"
