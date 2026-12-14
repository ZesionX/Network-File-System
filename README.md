## Operating Systems and Networks | Monsoon 2023
### Course Project

Team 31: Revanth Gundam, Nanda Rajiv, Tanveer Ul Mustafa

# Implementing a Network File System

A distributed file system in C (POSIX sockets + pthreads). A **Naming Server** keeps the whole namespace in a trie (with an LRU cache in front) and knows which **Storage Server** holds each path. **Clients** ask the Naming Server where a file lives, then read and write directly with that Storage Server. Create, delete and copy go through the Naming Server.

The original course submission is kept unchanged in `working_original/`. `working/` holds the fixed version (see *Changes* below), and `bench/` holds the benchmarks.

## Building and running (Linux)

```
cd working
make                      # builds ./s (naming server), ./ss (storage server), ./c (client)

./s                       # 1. naming server (ports 4407 for storage servers, 4474 for clients)
./ss 5001 ./ss1_root      # 2. a storage server: client port + the folder it serves
./ss 5002 ./ss2_root      #    (lists every file under that folder; or name paths after it)
./ss                      #    with no arguments it asks for the port and paths interactively
./c                       # 3. a client
```

Options: `./s [-q] [-c lru-size]`, `./ss <port> <root> [paths...] [-n naming-server-ip] [-i my-ip] [-q]`, `./c [-n naming-server-ip]`. Storage servers can start, stop and rejoin at any time.

### Client commands

| Command | What it does |
|---|---|
| `create <path>` | Creates a file (name contains a `.`) or a folder |
| `read <path>` | Prints the file |
| `write <path>` | Asks for a line of text and replaces the file's contents with it |
| `delete <path>` | Deletes a file, or a folder and everything in it |
| `get_info <path>` | Size, permissions (`rw-r--r--`) and type |
| `copy <source> <dest-folder>` | Copies a file or folder (recursively) into a folder, across storage servers |
| `stats` | Naming-server cache hit rate and trie size |

### Assumptions

- No two storage servers serve the same path; together they form one namespace.
- A name without a `.` is a folder.
- `copy` runs `cp` on the shared disk, so it needs all storage servers on one machine (as in the original).

## Changes from the original submission

**Concurrency**
- Storage-server threads no longer call `chdir` (which changes the folder for the whole process); every operation uses an absolute path built from the server's root.
- Reader-writer locks per file (striped by path hash): reads run in parallel, writes are exclusive.
- Writes go to a temporary file that is renamed into place, so readers never see a half-written file.
- The Naming Server guards its trie, cache and server table with a lock, and serialises requests on each storage-server socket, so replies can't reach the wrong client.
- Each client thread gets its own copy of its socket descriptor (it used to share one that the next connection overwrote).

**Protocol and robustness**
- Every message is length-prefixed, so TCP can't merge or split them.
- File data is streamed, so reads and writes work for any size (previously limited to 1 KB).
- Clients get the storage server's address from the Naming Server (no more typing the port).
- Storage servers can register or rejoin at any time; a monitor thread notices when one goes away and clients are told it's offline.
- Paths containing `..` are rejected, so clients can't escape a server's folder.
- `SIGPIPE` is ignored, so a client disconnecting can't kill a server.

**Data structures**
- Trie: covers every printable character (indexes used to overflow), new nodes are fully zeroed, deleting a folder removes its whole subtree.
- LRU cache: fixed move-to-front (it used to drop entries), entries for deleted folders are invalidated, hit/miss counters added.
- `copy` records the correct destination path and every path inside a copied folder.

## Benchmarks

See `bench/README.md` for how to run them and `bench/results/SUMMARY.md` for the results.
