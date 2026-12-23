#!/usr/bin/env python3
"""Convert the per-day snapshot CSVs written by lob_features into one Parquet file.

Usage: python ml/build_dataset.py data/features/raw/*.csv --out data/features/snapshots.parquet
"""

import argparse
from pathlib import Path

import pandas as pd

LEVELS = 5


def dtypes():
    t = {"date": "string", "symbol": "string", "second": "int32", "trading_state": "string"}
    for side in ("bid", "ask"):
        for i in range(1, LEVELS + 1):
            t[f"{side}{i}"] = "Int64"  # nullable: a side can be empty
            t[f"{side}_size{i}"] = "int64"
    for c in ("cum_ofi", "cum_buy_volume", "cum_sell_volume", "cum_trades", "cum_updates"):
        t[c] = "int64"
    return t


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv", nargs="+")
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    frames = [pd.read_csv(p, dtype=dtypes()) for p in sorted(args.csv)]
    df = pd.concat(frames, ignore_index=True)
    df["date"] = pd.to_datetime(df["date"]).dt.date.astype("string")
    df = df.sort_values(["date", "symbol", "second"]).reset_index(drop=True)
    Path(args.out).parent.mkdir(parents=True, exist_ok=True)
    df.to_parquet(args.out, index=False)
    days = df["date"].nunique()
    print(f"wrote {args.out}: {len(df):,} rows, {days} days, {df['symbol'].nunique()} symbols")


if __name__ == "__main__":
    main()
