# Order book benchmark

Input: `12302019.NASDAQ_ITCH50.gz`, 268,744,780 messages, every stock, one book per stock.
CPU: Apple M4 Pro. OS: Darwin 27.2.0.
Compiler: Apple clang version 21.0.0 (clang-2100.4.1.1). Flags: `-O3 -DNDEBUG -std=c++20`.

Only decoding and book updates are timed; reading the file is not. Throughput is the median of 3 runs. Latency is per order message (add, execute, cancel, delete, replace), timed in a separate run, so timer overhead is not in the throughput. The clock on this machine ticks every 41.7 ns, which limits latency resolution.

| Version | Change | Messages/s | Speedup | p50 | p99 | p99.9 | Max |
|---|---|---|---|---|---|---|---|
| `ref` | Reference: `std::map` levels, `std::list` queues, `std::unordered_map` index | 3.98 M | 1.00x | 208 ns | 1000 ns | 1416 ns | 2583 us |
| `flat` | Levels in a sorted vector, best price at the back (each level still holds a `std::list`) | 3.78 M | 0.95x | 167 ns | 1125 ns | 3916 ns | 2395 us |
| `flat_pool` | + pool allocator for list and index nodes | 5.34 M | 1.34x | 125 ns | 1083 ns | 3875 ns | 2102 us |
| `compact` | Orders in one pooled array linked by index; levels become plain 32-byte structs | 5.61 M | 1.41x | 125 ns | 750 ns | 1166 ns | 1247 us |
| `ladder` | + level data in stable slots that orders point to; executions and cancels skip the search | 5.64 M | 1.42x | 125 ns | 750 ns | 1125 ns | 2150 us |
| `ladder_hash` | + open-addressing id index instead of `std::unordered_map` | 12.79 M | 3.21x | 42 ns | 458 ns | 750 ns | 1037 us |

All versions ended the day with identical books (same fingerprint) and no rejected messages.

Reproduce: `python3 bench/run_bench.py data/itch/12302019.NASDAQ_ITCH50.gz`
