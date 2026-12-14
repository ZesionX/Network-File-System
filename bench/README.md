# Benchmarks

| File | Purpose |
|---|---|
| `bench.c` | Load generator. N threads, each a client issuing requests back to back; records ops/s, MB/s and latency percentiles. `--verify` checks every read for torn writes. |
| `seq_server.c` | Baseline: a single-threaded server that handles one connection at a time, using the same file code (`working/fileops.c`) as the storage servers. |
| `micro.c` | In-memory microbenchmarks: trie vs. linear scan, and LRU cache hit rate. |
| `functional_test.sh` | Runs every client command, including a storage server leaving and rejoining. |
| `run_bench.sh` | Builds everything and runs the whole suite; writes `results/*.csv`. |
| `analyze.py` | Turns the CSVs into `results/SUMMARY.md` (medians of the repeats). |

## Running

It needs Linux. On Windows with Docker Desktop:

```
docker run -d --name nfsbench -v "<path to this repo>:/src" debian:bookworm-slim sleep infinity
docker exec nfsbench sh -c "apt-get update && apt-get install -y gcc libc6-dev make procps python3"
docker exec nfsbench bash /src/bench/functional_test.sh
docker exec nfsbench bash /src/bench/run_bench.sh          # about 20 minutes
docker exec nfsbench python3 /src/bench/analyze.py
```

`run_bench.sh` takes the names of tests to run (`throughput sizes ssscale meta lookup integrity micro`) and the variables `DUR`, `WU`, `REPEAT` and `THREADS`.

## Method notes

- Clients, servers and the baseline all run on the same VM, so the clients compete with the servers for CPU.
- Like the interactive client, every data request opens a new connection to a storage server. The load generator closes with a reset (`SO_LINGER` 0), so hundreds of thousands of connections don't run out of local ports.
- The integrity test compares the fixed write path with a build (`-DINPLACE_WRITES`) that truncates and rewrites the file in place, as the first version did.
- Files live on the container's disk (overlayfs inside the Docker VM), not in RAM.
