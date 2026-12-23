"""Features and labels from per-second book snapshots.

Every feature at second t uses only snapshots at or before t. The label looks
`horizon` seconds ahead. Prices are integer ticks of $0.0001.
"""

import numpy as np
import pandas as pd

OPEN = 9 * 3600 + 30 * 60
CLOSE = 16 * 3600
WARMUP = 5 * 60  # skip the first minutes after the opening cross

DOWN, FLAT, UP = 0, 1, 2
CLASS_NAMES = ["down", "flat", "up"]


def _lag(s: pd.Series, k: int) -> pd.Series:
    return s.shift(k)


def symbol_day_features(g: pd.DataFrame, horizon: int, ofi_levels: bool = False,
                        extra: bool = False) -> pd.DataFrame:
    """Features and label for one stock on one day. `g` is sorted by second, one row per second."""
    g = g.reset_index(drop=True)
    bid = g["bid1"].astype("float64")
    ask = g["ask1"].astype("float64")
    valid = bid.notna() & ask.notna() & (ask > bid) & (g["trading_state"] == "T")
    mid = ((bid + ask) / 2).where(valid)

    out = pd.DataFrame({"date": g["date"], "symbol": g["symbol"], "second": g["second"]})
    out["mid"] = mid
    out["spread_c"] = (ask - bid) / 100  # cents

    bs = g[[f"bid_size{i}" for i in range(1, 6)]].to_numpy("float64")
    as_ = g[[f"ask_size{i}" for i in range(1, 6)]].to_numpy("float64")
    out["imb1"] = (bs[:, 0] - as_[:, 0]) / np.maximum(bs[:, 0] + as_[:, 0], 1)
    out["imb5"] = (bs.sum(1) - as_.sum(1)) / np.maximum(bs.sum(1) + as_.sum(1), 1)
    out["depth5_log"] = np.log1p(bs.sum(1) + as_.sum(1))

    # Normalise flows by typical size at the best prices over the last 5 minutes,
    # so stocks with deep and thin books are comparable.
    depth1 = pd.Series((bs[:, 0] + as_[:, 0]) / 2)
    norm = depth1.rolling(300, min_periods=30).mean().clip(lower=1)

    for w in (1, 5, 10, 30, 60):
        out[f"ofi_{w}"] = (g["cum_ofi"] - _lag(g["cum_ofi"], w)) / norm
    buy, sell = g["cum_buy_volume"], g["cum_sell_volume"]
    for w in (10, 60):
        db = buy - _lag(buy, w)
        ds = sell - _lag(sell, w)
        out[f"tfi_{w}"] = (db - ds) / (db + ds + 1)
        out[f"volume_{w}_log"] = np.log1p(db + ds)
    out["updates_10_log"] = np.log1p(g["cum_updates"] - _lag(g["cum_updates"], 10))

    ret1 = (mid - _lag(mid, 1)) / _lag(mid, 1) * 1e4
    for w in (1, 5, 30, 60):
        out[f"ret_{w}"] = (mid - _lag(mid, w)) / _lag(mid, w) * 1e4  # basis points
    out["vol_60"] = ret1.rolling(60, min_periods=30).std()
    out["time_of_day"] = (g["second"] - OPEN) / (CLOSE - OPEN)

    if ofi_levels:
        # Imbalance at each of levels 2 to 5 separately.
        for i in range(1, 5):
            out[f"imb_l{i + 1}"] = (bs[:, i] - as_[:, i]) / np.maximum(bs[:, i] + as_[:, i], 1)

    if extra:
        # Microprice: the mid shifted toward the side with less size, in cents.
        out["micro_dev_c"] = out["imb1"] * out["spread_c"] / 2
        out["d_imb1_1"] = out["imb1"] - _lag(out["imb1"], 1)
        out["d_imb1_5"] = out["imb1"] - _lag(out["imb1"], 5)
        changed = mid.ne(_lag(mid, 1)) & mid.notna()
        last_change = g["second"].where(changed).ffill()
        out["since_move_s"] = np.log1p(g["second"] - last_change)

    future = mid.shift(-horizon)
    move = future - mid  # ticks
    out["move_c"] = move / 100  # cents per share
    label = np.where(move > 0, UP, np.where(move < 0, DOWN, FLAT))
    out["label"] = np.where(move.notna(), label, -1)

    keep = (
        (g["second"] >= OPEN + WARMUP)
        & (g["second"] <= CLOSE - horizon)
        & valid
        & move.notna()
    )
    return out[keep.to_numpy()]


def build(snapshots: pd.DataFrame, horizon: int, ofi_levels: bool = False,
          extra: bool = False) -> pd.DataFrame:
    parts = [
        symbol_day_features(g, horizon, ofi_levels, extra)
        for _, g in snapshots.groupby(["date", "symbol"], sort=True)
    ]
    df = pd.concat(parts, ignore_index=True)
    return df.dropna(subset=feature_columns(df)).reset_index(drop=True)


def feature_columns(df: pd.DataFrame):
    skip = {"date", "symbol", "second", "mid", "move_c", "label"}
    return [c for c in df.columns if c not in skip]
