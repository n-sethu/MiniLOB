#!/usr/bin/env bash
# Replays every downloaded ITCH day and writes per-second book snapshots for
# the chosen stocks, then collects them into one Parquet file.
#
#   ml/extract_features.sh                       # all days in data/itch/
#   ml/extract_features.sh data/itch/A.gz ...    # only these files
#
# Needs: the dev build (cmake --workflow --preset dev) and .venv (see README).
set -euo pipefail
cd "$(dirname "$0")/.."

SYMBOLS="${SYMBOLS:-AAPL,MSFT,AMZN,GOOGL,FB,INTC,CSCO,CMCSA,PEP,NFLX,ADBE,NVDA,QQQ}"
mkdir -p data/features/raw

extract() {
  local f="$1" d date out
  d=$(basename "$f" | cut -c1-8)  # MMDDYYYY
  date="${d:4:4}-${d:0:2}-${d:2:2}"
  out="data/features/raw/${date}.csv"
  if [[ -s "$out" ]]; then
    echo "$date: already extracted"
    return
  fi
  ./build/dev/lob_features "$f" --symbols "$SYMBOLS" --date "$date" --out "$out.partial"
  mv "$out.partial" "$out"
}
export -f extract
export SYMBOLS

if [[ $# -gt 0 ]]; then printf '%s\n' "$@"; else ls data/itch/*.NASDAQ_ITCH50.gz; fi |
  xargs -P 4 -I{} bash -c 'extract "$@"' _ {}
.venv/bin/python ml/build_dataset.py data/features/raw/*.csv --out data/features/snapshots.parquet
