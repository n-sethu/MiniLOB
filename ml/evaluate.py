#!/usr/bin/env python3
"""Train and evaluate mid-price direction models with day-based splits.

Two phases keep the test days untouched while choices are being made:

  --phase val   fit on the training days, score on the validation day. Used to
                pick model settings (LightGBM trees, network epochs) and to
                compare feature or horizon changes. Saves the choices.
  --phase test  refit every model on training + validation days with the saved
                choices, then score the test days once. Writes the report.

Label: does the Nasdaq mid-price go up, stay the same or go down over the
next `horizon` seconds. The days are months apart, so the gap between the
last training day and the first test day is far longer than the horizon.
"""

import argparse
import json
import time
import warnings
from pathlib import Path

import lightgbm as lgb
import numpy as np
import pandas as pd
from sklearn.linear_model import LogisticRegression
from sklearn.neural_network import MLPClassifier
from sklearn.preprocessing import StandardScaler

import features as F

# NumPy built on Apple's Accelerate warns "divide by zero encountered in matmul"
# even for products of small random matrices; the results are correct.
warnings.filterwarnings("ignore", message=".*encountered in matmul")

FEE_CENTS_PER_SIDE = 0.30  # Nasdaq taker fee in 2019, per share
RNG = np.random.default_rng(0)


# --- Metrics -----------------------------------------------------------------


def confusion(y, p, k=3):
    return np.bincount(y * k + p, minlength=k * k).reshape(k, k).astype("float64")


def mcc_from_confusion(c):
    s = c.sum()
    t = c.sum(1)
    pr = c.sum(0)
    num = np.trace(c) * s - (t * pr).sum()
    den = np.sqrt((s * s - (pr * pr).sum()) * (s * s - (t * t).sum()))
    return float(num / den) if den > 0 else 0.0


def block_bootstrap_ci(y, p, blocks, reps=2000):
    """95% interval for MCC, resampling whole (day, stock) blocks with replacement.
    Rows within a block overlap in time and are not independent; blocks are closer to it."""
    ids, inv = np.unique(blocks, return_inverse=True)
    per_block = np.zeros((len(ids), 3, 3))
    np.add.at(per_block, (inv, y, p), 1)
    stats = []
    for _ in range(reps):
        pick = RNG.integers(0, len(ids), len(ids))
        stats.append(mcc_from_confusion(per_block[pick].sum(0)))
    lo, hi = np.percentile(stats, [2.5, 97.5])
    return float(lo), float(hi)


# --- Models ------------------------------------------------------------------


class Majority:
    name = "Always the most common class"

    def fit(self, X, y, **_):
        self.cls = int(np.bincount(y, minlength=3).argmax())
        self.prior = np.bincount(y, minlength=3) / len(y)
        return self

    def predict_proba(self, X):
        return np.tile(self.prior, (len(X), 1))

    def predict(self, X):
        return np.full(len(X), self.cls)


class StockMajority:
    """Most common class for each stock on the fit days. Stocks differ a lot in
    how often the mid stays put (big-tick stocks are often flat), so this
    baseline shows how much of a pooled score is just knowing the stock."""
    name = "Most common class per stock"

    def fit(self, X, y, symbols=None, **_):
        self.by_symbol = {}
        self.prior_by_symbol = {}
        for sym in np.unique(symbols):
            counts = np.bincount(y[symbols == sym], minlength=3)
            self.by_symbol[sym] = int(counts.argmax())
            self.prior_by_symbol[sym] = counts / counts.sum()
        self.fallback = np.bincount(y, minlength=3) / len(y)
        return self

    def predict_proba(self, X, symbols=None):
        return np.array([self.prior_by_symbol.get(s, self.fallback) for s in symbols])

    def predict(self, X, symbols=None):
        return np.array([self.by_symbol.get(s, int(self.fallback.argmax())) for s in symbols])


class LogReg:
    name = "Logistic regression"

    def fit(self, X, y, **_):
        self.scaler = StandardScaler().fit(X)  # fitted on the training days only
        self.model = LogisticRegression(max_iter=500, C=1.0).fit(self.scaler.transform(X), y)
        return self

    def predict_proba(self, X):
        return self.model.predict_proba(self.scaler.transform(X))

    def predict(self, X):
        return self.predict_proba(X).argmax(1)


class LightGBM:
    name = "LightGBM"
    params = dict(
        objective="multiclass",
        num_class=3,
        learning_rate=0.05,
        num_leaves=31,
        min_child_samples=500,
        subsample=0.8,
        subsample_freq=1,
        colsample_bytree=0.8,
        reg_lambda=1.0,
        verbose=-1,
        n_jobs=-1,
    )

    def __init__(self, n_estimators=None):
        self.n_estimators = n_estimators

    def fit(self, X, y, X_val=None, y_val=None):
        if self.n_estimators is None:  # choose the number of trees on the validation day
            self.model = lgb.LGBMClassifier(n_estimators=2000, **self.params)
            self.model.fit(
                X, y, eval_set=[(X_val, y_val)],
                callbacks=[lgb.early_stopping(100, verbose=False)],
            )
            self.n_estimators = int(self.model.best_iteration_ or 2000)
        else:
            self.model = lgb.LGBMClassifier(n_estimators=self.n_estimators, **self.params)
            self.model.fit(X, y)
        return self

    def predict_proba(self, X):
        return self.model.predict_proba(X)

    def predict(self, X):
        return self.predict_proba(X).argmax(1)


class SmallNet:
    name = "Neural network (2 hidden layers, 32 and 16)"

    def __init__(self, epochs=None, max_epochs=30):
        self.epochs = epochs
        self.max_epochs = max_epochs

    def _new(self):
        return MLPClassifier(hidden_layer_sizes=(32, 16), alpha=1e-4, batch_size=1024,
                             learning_rate_init=1e-3, random_state=0)

    def fit(self, X, y, X_val=None, y_val=None):
        self.scaler = StandardScaler().fit(X)
        Xs = self.scaler.transform(X)
        self.model = self._new()
        classes = np.array([0, 1, 2])
        if self.epochs is None:  # choose epochs on the validation day
            Xv = self.scaler.transform(X_val)
            best, best_epoch, best_state = -np.inf, 1, None
            for epoch in range(1, self.max_epochs + 1):
                self.model.partial_fit(Xs, y, classes=classes)
                m = mcc_from_confusion(confusion(y_val, self.model.predict(Xv)))
                if m > best:
                    best, best_epoch = m, epoch
                    best_state = ([w.copy() for w in self.model.coefs_],
                                  [b.copy() for b in self.model.intercepts_])
            self.epochs = best_epoch
            self.model.coefs_, self.model.intercepts_ = best_state
        else:
            for _ in range(self.epochs):
                self.model.partial_fit(Xs, y, classes=classes)
        return self

    def predict_proba(self, X):
        return self.model.predict_proba(self.scaler.transform(X))

    def predict(self, X):
        return self.predict_proba(X).argmax(1)


# --- Trading check -------------------------------------------------------------


def trading_check(proba, fit_proba, move_c, spread_c, mid_c, fractions=(0.10, 0.01)):
    """Trade only the most confident predictions and compare the average move
    caught with the cost of crossing the spread both ways plus taker fees.
    Confidence cut-offs come from the model's own fit data, not the test days."""
    score = proba[:, 2] - proba[:, 0]
    fit_score = np.abs(fit_proba[:, 2] - fit_proba[:, 0])
    rows = []
    for frac in fractions:
        cut = np.quantile(fit_score, 1 - frac)
        sel = np.abs(score) >= cut
        n = int(sel.sum())
        if n == 0:
            rows.append(dict(fraction=frac, trades=0))
            continue
        direction = np.sign(score[sel])
        gross = float(np.mean(direction * move_c[sel]))
        moved = move_c[sel] != 0
        hit = float(np.mean(np.sign(move_c[sel][moved]) == direction[moved])) if moved.any() else 0.0
        cost = float(np.mean(spread_c[sel])) + 2 * FEE_CENTS_PER_SIDE
        bps = 1e4 / mid_c[sel]
        gross_bps = float(np.mean(direction * move_c[sel] * bps))
        cost_bps = float(np.mean((spread_c[sel] + 2 * FEE_CENTS_PER_SIDE) * bps))
        rows.append(dict(fraction=frac, trades=n, share_of_rows=n / len(score), hit_rate=hit,
                         gross_cents=gross, cost_cents=cost, net_cents=gross - cost,
                         gross_bps=gross_bps, cost_bps=cost_bps, net_bps=gross_bps - cost_bps))
    return rows


# --- Main ----------------------------------------------------------------------


def direction_mcc(y, proba):
    """Up-versus-down skill on rows where the mid actually moved: predicted
    direction is the sign of P(up) - P(down)."""
    moved = y != F.FLAT
    if not moved.any():
        return 0.0
    true_up = (y[moved] == F.UP).astype(int)
    pred_up = (proba[moved, F.UP] > proba[moved, F.DOWN]).astype(int)
    c = np.bincount(true_up * 2 + pred_up, minlength=4).reshape(2, 2).astype("float64")
    tp, fn, fp, tn = c[1, 1], c[1, 0], c[0, 1], c[0, 0]
    den = np.sqrt((tp + fp) * (tp + fn) * (tn + fp) * (tn + fn))
    return float((tp * tn - fp * fn) / den) if den > 0 else 0.0


def block_bootstrap_ci_fn(stat, blocks, reps=1000):
    """95% interval for any statistic, resampling whole (day, stock) blocks.
    `stat` takes an array of row indices and returns a number."""
    ids, inv = np.unique(blocks, return_inverse=True)
    rows = [np.flatnonzero(inv == i) for i in range(len(ids))]
    stats = []
    for _ in range(reps):
        pick = RNG.integers(0, len(ids), len(ids))
        stats.append(stat(np.concatenate([rows[i] for i in pick])))
    lo, hi = np.percentile(stats, [2.5, 97.5])
    return float(lo), float(hi)


def mean_per_stock_mcc(y, pred, sym):
    return float(np.mean([mcc_from_confusion(confusion(y[sym == s], pred[sym == s]))
                          for s in np.unique(sym)]))


def split(df, days):
    return df[df["date"].isin(days)].reset_index(drop=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default="data/features/snapshots.parquet")
    ap.add_argument("--horizon", type=int, default=10)
    ap.add_argument("--train", required=True, help="comma-separated YYYY-MM-DD")
    ap.add_argument("--val", required=True)
    ap.add_argument("--test", required=True)
    ap.add_argument("--phase", choices=["val", "test"], required=True)
    ap.add_argument("--ofi-levels", action="store_true", help="add per-level imbalance features")
    ap.add_argument("--extra", action="store_true",
                    help="add microprice offset, imbalance changes and time since the mid moved")
    ap.add_argument("--clip", action="store_true",
                    help="clip each feature to its 0.1 and 99.9 percentiles on the fit days")
    ap.add_argument("--out", default="ml/results")
    args = ap.parse_args()

    train_days, val_days, test_days = (s.split(",") for s in (args.train, args.val, args.test))
    assert max(train_days) < min(val_days) <= max(val_days) < min(test_days), "days must be in order"
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    tag = f"h{args.horizon}" + ("_levels" if args.ofi_levels else "") + ("_clip" if args.clip else "") + (
        "_extra" if args.extra else "")

    snaps = pd.read_parquet(args.data)
    data = F.build(snaps, args.horizon, args.ofi_levels, args.extra)
    cols = F.feature_columns(data)
    print(f"{len(data):,} rows, {len(cols)} features, horizon {args.horizon}s")

    if args.phase == "val":
        fit_df, eval_df = split(data, train_days), split(data, val_days)
    else:
        fit_df, eval_df = split(data, train_days + val_days), split(data, test_days)
        choices = json.loads((out / f"choices_{tag}.json").read_text())
    X, y = fit_df[cols].to_numpy("float32"), fit_df["label"].to_numpy()
    Xe, ye = eval_df[cols].to_numpy("float32"), eval_df["label"].to_numpy()
    if args.clip:  # limits come from the fit days only
        lo, hi = np.percentile(X, [0.1, 99.9], axis=0)
        X, Xe = np.clip(X, lo, hi), np.clip(Xe, lo, hi)

    if args.phase == "val":
        models = [Majority(), StockMajority(), LogReg(), LightGBM(), SmallNet()]
    else:
        models = [Majority(), StockMajority(), LogReg(), LightGBM(choices["lightgbm_trees"]),
                  SmallNet(choices["net_epochs"])]
    fit_sym, eval_sym = fit_df["symbol"].to_numpy(), eval_df["symbol"].to_numpy()


    blocks = (eval_df["date"] + "/" + eval_df["symbol"]).to_numpy()
    results = []
    for m in models:
        t0 = time.time()
        if isinstance(m, StockMajority):
            m.fit(X, y, symbols=fit_sym)
            proba, pred = m.predict_proba(Xe, eval_sym), m.predict(Xe, eval_sym)
        else:
            m.fit(X, y, X_val=Xe if args.phase == "val" else None,
                  y_val=ye if args.phase == "val" else None)
            proba = m.predict_proba(Xe)
            pred = m.predict(Xe) if isinstance(m, Majority) else proba.argmax(1)
        r = dict(model=m.name, mcc=mcc_from_confusion(confusion(ye, pred)),
                 accuracy=float(np.mean(pred == ye)), seconds=round(time.time() - t0, 1))
        r["mcc_ci95"] = block_bootstrap_ci(ye, pred, blocks)
        r["mcc_by_day"] = {d: mcc_from_confusion(confusion(ye[eval_df["date"] == d],
                                                           pred[eval_df["date"] == d]))
                           for d in sorted(eval_df["date"].unique())}
        r["mcc_by_stock"] = {sym: mcc_from_confusion(confusion(ye[eval_sym == sym],
                                                               pred[eval_sym == sym]))
                             for sym in sorted(np.unique(eval_sym))}
        r["mcc_mean_per_stock"] = float(np.mean(list(r["mcc_by_stock"].values())))
        r["direction_mcc"] = direction_mcc(ye, proba)
        if args.phase == "test":
            r["mcc_mean_per_stock_ci95"] = block_bootstrap_ci_fn(
                lambda i: mean_per_stock_mcc(ye[i], pred[i], eval_sym[i]), blocks)
            r["direction_mcc_ci95"] = block_bootstrap_ci_fn(
                lambda i: direction_mcc(ye[i], proba[i]), blocks)
            days = eval_df["date"].to_numpy()
            r["by_day"] = {d: dict(mcc=r["mcc_by_day"][d],
                                   mcc_mean_per_stock=mean_per_stock_mcc(ye[days == d],
                                                                         pred[days == d],
                                                                         eval_sym[days == d]),
                                   direction_mcc=direction_mcc(ye[days == d], proba[days == d]))
                           for d in sorted(np.unique(days))}
        r["predicted_share"] = (np.bincount(pred, minlength=3) / len(pred)).tolist()
        if not isinstance(m, (Majority, StockMajority)):
            r["trading"] = trading_check(proba, m.predict_proba(X), eval_df["move_c"].to_numpy(),
                                         eval_df["spread_c"].to_numpy(),
                                         eval_df["mid"].to_numpy() / 100)
        results.append(r)
        lo, hi = r["mcc_ci95"]
        print(f"  {m.name:45s} MCC {r['mcc']:+.4f} [{lo:+.4f}, {hi:+.4f}]"
              f"  per-stock {r['mcc_mean_per_stock']:+.4f}  direction {r['direction_mcc']:+.4f}"
              f"  ({r['seconds']}s)")

    summary = dict(
        phase=args.phase, horizon=args.horizon, ofi_levels=args.ofi_levels, clip=args.clip, extra=args.extra,
        features=cols,
        train_days=train_days, val_days=val_days, test_days=test_days,
        fit_rows=len(fit_df), eval_rows=len(eval_df),
        symbols=sorted(data["symbol"].unique().tolist()),
        class_share_eval=(np.bincount(ye, minlength=3) / len(ye)).tolist(),
        class_share_fit=(np.bincount(y, minlength=3) / len(y)).tolist(),
        results=results,
    )
    if args.phase == "val":
        lgbm, net = models[3], models[4]
        (out / f"choices_{tag}.json").write_text(json.dumps(
            dict(lightgbm_trees=lgbm.n_estimators, net_epochs=net.epochs), indent=2))
        summary["lightgbm_trees"], summary["net_epochs"] = lgbm.n_estimators, net.epochs
    (out / f"{args.phase}_{tag}.json").write_text(json.dumps(summary, indent=2))
    print(f"class shares on evaluation days (down, flat, up): "
          f"{', '.join(f'{v:.3f}' for v in summary['class_share_eval'])}")


if __name__ == "__main__":
    main()
