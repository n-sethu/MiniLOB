# MiniLOB

A C++20 limit order book with price-time priority, a replayer that rebuilds
Nasdaq's book from its ITCH 5.0 feed message by message, and an honestly tested
short-horizon price forecast built on the replayed books.

| | Result |
|---|---|
| Replay | 7 full Nasdaq days, about 2.37 billion messages, every consistency check passing |
| Speed | 12.8 million messages per second on one core, 3.2x the reference book, p99 458 ns |
| Forecast | Small real skill on unseen days (direction MCC 0.10), not enough to pay the spread |

## What is built

- **Order book** ([order_book.hpp](include/minilob/order_book.hpp)). Limit, market,
  cancel and modify orders with price-time priority. Prices are integer ticks, each
  price level is a FIFO queue, and any order can be found by ID in constant time on
  average. This version uses `std::map` levels and is kept simple on purpose: it is
  the reference that every faster version must match.
- **ITCH 5.0 decoder and reader** ([itch.hpp](include/minilob/itch.hpp)). Decodes
  the messages the book needs and checks the length of every message type. Reads
  gzip or raw files as a stream, so a multi-gigabyte day is never unpacked to disk.
- **Faster books** ([flat_book.hpp](include/minilob/flat_book.hpp)). Each change
  from the reference is its own version, so its effect can be measured. All of them
  pass the same tests and end a real day with identical books. See
  [Benchmark](#benchmark).
- **Replayer** ([replay.hpp](include/minilob/replay.hpp),
  [lob_replay.cpp](apps/lob_replay.cpp)). Rebuilds one book per stock and checks
  every message against it. It counts unknown order IDs, executions or cancels
  larger than the order, duplicate IDs, and crossed books during continuous trading.

  "Continuous trading" excludes auctions. Before a Nasdaq-listed stock's opening
  cross, or while it is halted or paused, orders queue for the auction and the
  visible book can legitimately cross. Real data also shows that part of an
  auction's executions arrive just after its cross message, with new orders mixed
  in, so the book can stay crossed for a fraction of a millisecond after the cross.
  The replayer accepts that until the book first uncrosses, for at most one second.
  Those updates are counted as "cross settling", and anything after that is a
  violation.

## Build and test

You need CMake 3.25 or later, a C++20 compiler and zlib. GoogleTest is downloaded
during configuration.

```sh
cmake --workflow --preset dev     # configure, build and run all tests
cmake --workflow --preset asan    # the same with AddressSanitizer and UBSan
```

The tests include a differential test that sends random orders to the book and to a
deliberately naive implementation ([naive_book.hpp](tests/naive_book.hpp)) and
requires identical results, trades and books after every operation. CI runs it for
10 million operations on Linux and macOS, and for 1 million under the sanitizers.
To run more locally:

```sh
MINILOB_FUZZ_OPS=10000000 ./build/dev/minilob_tests --gtest_filter='Differential/*'
```

## Replaying Nasdaq data

Nasdaq publishes sample full-day ITCH 5.0 files at
<https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/>. They are 3.5 to 16 GB compressed, so
stream them instead of saving them:

```sh
curl -sL "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz" \
  | ./build/dev/lob_replay - --symbols AAPL,MSFT --depth 5 --strict
```

Leave out `--symbols` to rebuild every stock. `--strict` makes the exit status
non-zero if any check fails. Check Nasdaq's terms before publishing anything derived
from these files, and do not commit them. `.gitignore` blocks `*.gz` and `*.itch`.

The tests use [synthetic.itch](tests/data/synthetic.itch), a hand-checkable
1 KB day for three stocks covering the pre-open, the opening cross, continuous
trading and the close. It is written by
[make_synthetic_itch.py](tools/make_synthetic_itch.py) directly from the ITCH
specification, independently of the C++ decoder.

### Results on 2019-12-30 (full day, every stock)

`12302019.NASDAQ_ITCH50.gz` (3.5 GB compressed), streamed with
`lob_replay - --strict` and no symbol filter:

| Check | Result |
|---|---|
| Messages replayed | 268,744,780 (03:04 to 20:05) |
| Stocks rebuilt | 8,906 |
| Decode errors | 0 |
| Unknown order IDs | 0 |
| Executions or cancels larger than the order | 0 |
| Duplicate order IDs | 0 |
| Crossed book during continuous trading | 0 |
| Locked book during continuous trading (allowed) | 8 |
| Crossed updates while a cross settled (allowed) | 634, on 9 stocks reopening after halts or pauses |

The run took about 5.5 minutes, limited by the download rather than the book.

## Benchmark

[bench/results.md](bench/results.md), reproduced with one command:

```sh
python3 bench/run_bench.py data/itch/12302019.NASDAQ_ITCH50.gz
```

It builds Release, runs every version on the full 2019-12-30 day (268,744,780
messages, every stock, one book per stock), and fails if any version ends the day
with a different book from the reference. Apple M4 Pro, Apple clang 21,
`-O3 -DNDEBUG -std=c++20`. Only decoding and book updates are timed.

| Version | Change | Messages/s | Speedup | p50 | p99 | p99.9 |
|---|---|---|---|---|---|---|
| `ref` | `std::map` levels, `std::list` queues, `std::unordered_map` index | 3.98 M | 1.00x | 208 ns | 1000 ns | 1416 ns |
| `flat` | Levels in a sorted vector, best price at the back | 3.78 M | 0.95x | 167 ns | 1125 ns | 3916 ns |
| `flat_pool` | + pool allocator for list and index nodes | 5.34 M | 1.34x | 125 ns | 1083 ns | 3875 ns |
| `compact` | Orders in one pooled array; levels become plain 32-byte structs | 5.61 M | 1.41x | 125 ns | 750 ns | 1166 ns |
| `ladder` | + orders point at stable level slots, so cancels skip the search | 5.64 M | 1.42x | 125 ns | 750 ns | 1125 ns |
| `ladder_hash` | + open-addressing id index | **12.79 M** | **3.21x** | **42 ns** | **458 ns** | **750 ns** |

Latency is per order message; this machine's clock ticks every 41.7 ns.

What profiling showed along the way:

- **A sorted vector of levels alone was slower.** AAPL's book holds about 4,700
  price levels, and 37% of level inserts and removals happen 256 or more levels
  from the best price. Each one shifted hundreds of levels that each owned a
  `std::list`. The profile put about 70% of the time in `vector::erase`.
- **Making levels plain structs fixed the shifting**, but the reference had an
  advantage the vector versions lacked: each order points straight at its level,
  while they searched for it on every execution and cancel. `ladder` restores
  that.
- **The id index was then the largest single cost.** Replacing
  `std::unordered_map` with an open-addressing table more than doubled throughput.

For scale, CppTrader reports 3.2 million ITCH messages per second for its standard
engine and up to 9.8 million optimised, on an older desktop CPU. Different hardware
makes this a rough comparison only.

## Forecasting

Does the Nasdaq mid-price go up, stay the same or go down over the next 10 seconds?

**Data.** [lob_features](apps/lob_features.cpp) replays each day and writes, every
second from 09:30 to 16:00, the top five levels and running totals of order flow
imbalance (Cont, Kukanov and Stoikov, 2014), buyer- and seller-initiated volume and
book updates, for 13 liquid Nasdaq stocks and ETFs. The C++ program writes CSV and
[build_dataset.py](ml/build_dataset.py) converts it to Parquet, which keeps Arrow out
of the C++ build. [features.py](ml/features.py) builds 24 features, each using only
data up to that second: spread, imbalance at the best price and over five levels,
order flow imbalance over 1 to 60 seconds, trade flow imbalance, recent returns,
volatility, activity, microprice offset and time since the mid last moved.

**Split by day.** Train on 2019-01-30, 2019-03-27 and 2019-07-30. Validate on
2019-08-30. Test on 2019-10-30, 2019-12-30 and 2020-01-30. The days are months
apart, far more than the 10-second horizon. Scaling and clipping are fit on
training days only. Every choice (feature sets, tree count, network epochs) was
made on the validation day. The test days were scored once, by
[evaluate.py](ml/evaluate.py), after the choices were saved.

**Scores.** MCC on the three classes. Intervals are 95% block bootstraps over the
39 (day, stock) blocks, because rows a second apart are not independent. Three
numbers, because the pooled one is misleading here:

- *Pooled MCC* across all stocks.
- *Mean per-stock MCC*: the average of each stock's own MCC.
- *Direction MCC*: up versus down, only on rows where the mid moved.

Results on the three test days, which no model saw during training or selection
([test_h10_extra.json](ml/results/test_h10_extra.json)):

| Model | Pooled MCC | Mean per-stock MCC | Direction MCC |
|---|---|---|---|
| Always the most common class | 0.000 | 0.000 | 0.000 |
| Most common class per stock | 0.216 (0.131 to 0.287) | 0.000 | -0.001 (-0.011 to 0.011) |
| Logistic regression | 0.211 (0.140 to 0.271) | **0.103** (0.085 to 0.110) | 0.094 (0.076 to 0.117) |
| LightGBM | **0.220** (0.142 to 0.284) | 0.100 (0.083 to 0.109) | **0.101** (0.081 to 0.125) |
| Neural network (32 and 16 units) | 0.219 (0.146 to 0.282) | 0.099 (0.084 to 0.108) | 0.099 (0.079 to 0.121) |

By test day, LightGBM's direction MCC was 0.105, 0.124 and 0.076, positive every day.

What this shows:

- **Most of the pooled score is knowing the stock.** Big-tick stocks such as INTC,
  CSCO and CMCSA sit still for over half of all 10-second windows, while AAPL or
  AMZN almost always move. Guessing each stock's most common outcome already scores
  0.216. Judged against that baseline, the models add very little to the pooled
  number.
- **The real forecasting skill is small but consistent.** Per stock and for
  direction, every model scores about 0.10, with intervals well clear of zero and
  positive on all three test days.
- **The neural network does not beat LightGBM**, and logistic regression is as good
  as either per stock, so the network is not kept.
- **Feature work did not move it.** Three iterations on the validation day (imbalance
  at each of levels 2 to 5, clipping extreme values, then microprice offset,
  imbalance changes and time since the last move) changed LightGBM's per-stock MCC
  by less than 0.002.

**Can it be traded?** Taking only the most confident predictions (cut-offs from the
training days), entering and leaving by crossing the spread, with a 0.30 cent per
share taker fee each way:

| Model | Predictions taken | Right direction | Move caught | Spread and fees | Net |
|---|---|---|---|---|---|
| LightGBM | most confident 10% | 65% | +0.42 bps | 2.87 bps | -2.45 bps |
| LightGBM | most confident 1% | 69% | +0.49 bps | 2.63 bps | -2.15 bps |
| Logistic regression | most confident 1% | 57% | +0.28 bps | 2.69 bps | -2.41 bps |

No. The models are right more often than not, but the move they catch is about a
fifth of the cost of crossing the spread. This matches published findings that
good forecasting scores at these horizons do not by themselves give tradable
signals. Trading passively, at the near side, would face a different cost and
adverse selection and is not modelled here.

Limits: one exchange's book (Nasdaq only, not the consolidated best prices), 13
symbols, seven days in 2019 and 2020, and three test days.

### Reproduce

```sh
python3 -m venv .venv && .venv/bin/pip install -r requirements.txt
# download the seven days into data/itch/ (about 31 GB), then:
ml/extract_features.sh
cd ml
TRAIN=2019-01-30,2019-03-27,2019-07-30 VAL=2019-08-30 TEST=2019-10-30,2019-12-30,2020-01-30
../.venv/bin/python evaluate.py --horizon 10 --extra --train $TRAIN --val $VAL --test $TEST \
  --data ../data/features/snapshots.parquet --phase val
../.venv/bin/python evaluate.py --horizon 10 --extra --train $TRAIN --val $VAL --test $TEST \
  --data ../data/features/snapshots.parquet --phase test
```

## Layout

```
include/minilob/   public headers: types, order books, ITCH decoder, replayer
src/               library sources
apps/              lob_replay (checks a day), lob_features (exports snapshots)
bench/             benchmark program, one-command runner, results
ml/                dataset, features, models and evaluation, saved results
tests/             GoogleTest suites, naive reference book, synthetic ITCH file
tools/             synthetic file generator, legacy crypto CSV converter
graphs.py          legacy Keras experiment on the old crypto snapshot data
```

## Not built yet

- Running the model inside the C++ replay (ONNX), with tests that Python and C++
  compute identical features.

The earlier crypto experiment (`graphs.py`, `tools/crypto_metrics.cpp`) is kept for
reference. Its dataset is no longer in the repository. Pass the CSV path as an
argument: `python graphs.py path/to/HFTCryptoLOBdata.csv`, after
`pip install -r requirements-legacy.txt`. It did not beat always predicting the
most common class.

---
If you want to contact me and discuss any work please feel free to reach out at:
---
- nikhilsethu1@gmail.com
- https://www.linkedin.com/in/nikhil-sethu/
- https://github.com/n-sethu
