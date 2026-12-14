# Benchmark results

Medians of 3 runs (4 s measured after 1 s warm-up) unless noted. Everything ran on one machine inside a Docker Desktop Linux VM (16 vCPUs, 8 GB), clients included, so absolute numbers are lower than bare metal; the comparisons are what matter. "Baseline" is a single-threaded server running the same file-handling code, one connection at a time.

## 1. Throughput and latency vs. concurrent clients (4 KB files, 2 storage servers)

### read

| clients | NFS ops/s | baseline ops/s | NFS ÷ baseline | NFS p50 / p99 (µs) | baseline p50 / p99 (µs) |
|---:|---:|---:|---:|---:|---:|
| 1 | 7,040 | 21,003 | 0.34× | 131 / 323 | 44 / 105 |
| 2 | 13,610 | 28,017 | 0.49× | 140 / 282 | 68 / 157 |
| 4 | 16,484 | 27,458 | 0.60× | 220 / 553 | 138 / 267 |
| 8 | 25,053 | 26,090 | 0.96× | 286 / 755 | 279 / 685 |
| 16 | 33,820 | 27,182 | 1.24× | 390 / 1,357 | 558 / 933 |
| 32 | 37,811 | 26,770 | 1.41× | 762 / 2,203 | 1,156 / 1,931 |
| 64 | 41,653 | 26,994 | 1.54× | 1,472 / 3,703 | 2,317 / 3,657 |

### write

| clients | NFS ops/s | baseline ops/s | NFS ÷ baseline | NFS p50 / p99 (µs) | baseline p50 / p99 (µs) |
|---:|---:|---:|---:|---:|---:|
| 1 | 4,204 | 7,482 | 0.56× | 225 / 423 | 124 / 282 |
| 2 | 7,659 | 8,737 | 0.88× | 246 / 529 | 211 / 410 |
| 4 | 10,162 | 8,620 | 1.18× | 365 / 772 | 442 / 793 |
| 8 | 15,462 | 8,711 | 1.77× | 478 / 1,040 | 892 / 1,382 |
| 16 | 20,433 | 8,377 | 2.44× | 700 / 1,954 | 1,874 / 3,116 |
| 32 | 19,979 | 8,473 | 2.36× | 1,414 / 4,390 | 3,733 / 5,328 |
| 64 | 19,666 | 8,407 | 2.34× | 3,141 / 7,989 | 7,494 / 10,575 |

### mix (80% read / 20% write)

| clients | NFS ops/s | baseline ops/s | NFS ÷ baseline | NFS p50 / p99 (µs) | baseline p50 / p99 (µs) |
|---:|---:|---:|---:|---:|---:|
| 1 | 6,344 | 14,275 | 0.44× | 135 / 327 | 51 / 182 |
| 2 | 11,491 | 17,651 | 0.65× | 148 / 395 | 84 / 289 |
| 4 | 14,690 | 18,002 | 0.82× | 247 / 692 | 213 / 476 |
| 8 | 23,537 | 17,614 | 1.34× | 308 / 827 | 435 / 826 |
| 16 | 32,223 | 18,239 | 1.77× | 431 / 1,360 | 859 / 1,375 |
| 32 | 32,746 | 17,599 | 1.86× | 902 / 2,406 | 1,775 / 2,823 |
| 64 | 32,458 | 17,774 | 1.83× | 1,938 / 4,448 | 3,553 / 4,688 |

**Peak throughput (best client count for each design):**

| workload | NFS peak | baseline peak | ratio |
|---|---:|---:|---:|
| read | 41,653 ops/s @ 64 clients | 28,017 ops/s @ 2 clients | 1.49× |
| write | 20,433 ops/s @ 16 clients | 8,737 ops/s @ 2 clients | 2.34× |
| mix | 32,746 ops/s @ 32 clients | 18,239 ops/s @ 16 clients | 1.80× |

## 2. Bandwidth for larger files (8 concurrent clients)

Reads come from the page cache over loopback, so read MB/s measures memory copies, not a network or disk; writes are limited by the VM disk.

| file size | op | NFS MB/s | baseline MB/s | ratio |
|---:|---|---:|---:|---:|
| 64 KB | read | 1,972 | 1,390 | 1.42× |
| 64 KB | write | 265 | 192 | 1.38× |
| 1 MB | read | 11,162 | 3,781 | 2.95× |
| 1 MB | write | 186 | 189 | 0.98× |
| 16 MB | read | 13,944 | 3,916 | 3.56× |
| 16 MB | write | 188 | 144 | 1.31× |

## 3. Spreading the same files over more storage servers (64 clients, 4 KB)

| storage servers | read ops/s | mix ops/s |
|---:|---:|---:|
| 1 | 33,303 | 26,545 |
| 2 | 43,076 | 34,785 |
| 4 | 50,434 | 40,284 |

## 4. Metadata operations (create + delete)

| clients | NFS ops/s | NFS p50 (µs) | baseline ops/s | baseline p50 (µs) |
|---:|---:|---:|---:|---:|
| 1 | 15,432 | 60 | 19,721 | 48 |
| 8 | 26,987 | 281 | 25,087 | 296 |
| 32 | 27,022 | 1,113 | 23,150 | 1,303 |

## 5. Naming-server lookups only (Zipf-skewed paths, 4,000 files; one run per row, so noisier)

| LRU capacity | clients | lookups/s | p50 (µs) | p99 (µs) | cache hit rate |
|---:|---:|---:|---:|---:|---:|
| 0 | 1 | 34,524 | 27 | 68 | 0.0% |
| 0 | 4 | 95,376 | 34 | 125 | 0.0% |
| 0 | 16 | 746,855 | 10 | 127 | 0.0% |
| 0 | 64 | 972,413 | 46 | 342 | 0.0% |
| 5 | 1 | 34,402 | 27 | 73 | 8.7% |
| 5 | 4 | 91,483 | 34 | 133 | 8.5% |
| 5 | 16 | 330,300 | 38 | 259 | 8.6% |
| 5 | 64 | 786,798 | 57 | 448 | 8.6% |
| 64 | 1 | 31,089 | 28 | 91 | 37.7% |
| 64 | 4 | 81,856 | 36 | 157 | 37.7% |
| 64 | 16 | 209,359 | 56 | 338 | 37.8% |
| 64 | 64 | 215,619 | 101 | 1,685 | 37.8% |

## 6. Data integrity under concurrent writes (32 clients, 16 hot 64 KB files, 50% writes; totals over 3 runs of 10 s)

| write strategy | ops | torn / cut-off reads | other errors | approx. share of reads torn |
|---|---:|---:|---:|---:|
| temp file + rename (fixed) | 183,097 | 0 | 0 | 0.00% |
| in-place truncate + write (first version) | 130,210 | 10,482 | 0 | 16.10% |

## 7. Lookup data structure (single thread, in memory, one run)

| paths | trie lookup | linear scan | trie speedup | trie memory |
|---:|---:|---:|---:|---:|
| 1,000 | 92 ns | 953 ns | 10× | 11.9 MB (16,216 nodes) |
| 10,000 | 196 ns | 8,771 ns | 45× | 68.2 MB (93,064 nodes) |
| 100,000 | 402 ns | 90,056 ns | 224× | 606.1 MB (827,464 nodes) |

| LRU capacity | hit rate (Zipf 0.99, 10k paths) | cost per lookup |
|---:|---:|---:|
| 0 | 0.0% | 108 ns |
| 5 | 7.1% | 150 ns |
| 16 | 16.9% | 221 ns |
| 64 | 32.5% | 401 ns |
| 256 | 48.9% | 1019 ns |
