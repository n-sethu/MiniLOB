# MiniLOB

A C++20 limit order book with price-time priority, and a replayer that rebuilds
Nasdaq's book from its ITCH 5.0 feed message by message.

## What is built

- **Order book** ([order_book.hpp](include/minilob/order_book.hpp)). Limit, market,
  cancel and modify orders with price-time priority. Prices are integer ticks, each
  price level is a FIFO queue, and any order can be found by ID in constant time on
  average. This version uses `std::map` levels and is kept simple on purpose: it is
  the reference that every faster version must match.
- **ITCH 5.0 decoder and reader** ([itch.hpp](include/minilob/itch.hpp)). Decodes
  the messages the book needs and checks the length of every message type. Reads
  gzip or raw files as a stream, so a multi-gigabyte day is never unpacked to disk.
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
MINILOB_FUZZ_OPS=10000000 ./build/dev/minilob_tests --gtest_filter='Differential.*'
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
Throughput is not measured yet.

## Layout

```
include/minilob/   public headers: types, order book, ITCH decoder, replayer
src/               library sources
apps/lob_replay    command-line replayer
tests/             GoogleTest suites, naive reference book, synthetic ITCH file
tools/             synthetic file generator, legacy crypto CSV converter
graphs.py          legacy Keras experiment on the old crypto snapshot data
```

## Not built yet

- Benchmarks and a faster book (flat price arrays, a memory pool), measured
  against this reference.
- Feature export and short-horizon price forecasting on the replayed books.

The earlier crypto experiment (`graphs.py`, `tools/crypto_metrics.cpp`) is kept for
reference. Its dataset is no longer in the repository. Pass the CSV path as an
argument: `python graphs.py path/to/HFTCryptoLOBdata.csv`. It did not beat always
predicting the most common class.

---
If you want to contact me and discuss any work please feel free to reach out at:
---
- nikhilsethu1@gmail.com
- https://www.linkedin.com/in/nikhil-sethu/
- https://github.com/n-sethu
