#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REMOTE="${1:-audio:/opt/synapsDSP}"

echo "Syncing *.so binaries from ${REMOTE} -> ${ROOT}"
rsync -av --prune-empty-dirs \
  --include='*/' \
  --include='*.so' \
  --exclude='*' \
  "${REMOTE}/modules/" "${ROOT}/modules/"
