#!/bin/bash
# run_bench.sh - builds everything and runs the full benchmark suite.
# Results go to /src/bench/results/*.csv. Run inside a Linux container/VM.
#
#   DUR=4 WU=1 THREADS="1 2 4 8 16 32 64" bash run_bench.sh [tests...]
#   tests: throughput sizes ssscale meta lookup integrity micro   (default: all)

set -u
B=/tmp/build
D=/tmp/benchdata
R=/src/bench/results
DUR=${DUR:-4}
WU=${WU:-1}
THREADS=${THREADS:-"1 2 4 8 16 32 64"}
REPEAT=${REPEAT:-3}   # each measurement is repeated; analysis uses the median
TESTS=${*:-"throughput sizes ssscale meta lookup integrity micro"}
HDR="label,mode,op,threads,size,ops,secs,ops_per_sec,mb_per_sec,p50_us,p95_us,p99_us,max_us,errors,verify_fail"

mkdir -p $B $R
cd /src/working && make -s && cp s ss c $B/ || exit 1
gcc -O2 -Wall -pthread /src/bench/bench.c -o $B/bench -lm || exit 1
gcc -O2 -Wall -pthread /src/bench/seq_server.c -o $B/seq_server || exit 1
gcc -O2 -Wall -pthread -DINPLACE_WRITES /src/working/ss.c -o $B/ss_inplace || exit 1
gcc -O2 -Wall /src/bench/micro.c -o $B/micro -lm || exit 1

stop_all() {
    pkill -x s; pkill -x ss; pkill -x ss_inplace; pkill -x seq_server
    sleep 0.7
}

# make_data <dir> <num-ss> <num-dirs> <files-per-dir>
# Folder d<j> belongs to storage server j % num-ss. A second copy of the same
# tree is made for the sequential baseline server.
make_data() {
    local dir=$1 nss=$2 ndirs=$3 nf=$4
    rm -rf "$dir"
    mkdir -p "$dir/seq"
    : >"$dir/paths.txt"
    for j in $(seq 0 $((ndirs - 1))); do
        local i=$((j % nss))
        mkdir -p "$dir/ss$i/d$j" "$dir/seq/d$j"
        seq 0 $((nf - 1)) | sed "s|.*|./d$j/f&.dat|" >>"$dir/paths.txt"
        (cd "$dir/ss$i/d$j" && seq 0 $((nf - 1)) | sed 's/.*/f&.dat/' | xargs touch)
        (cd "$dir/seq/d$j" && seq 0 $((nf - 1)) | sed 's/.*/f&.dat/' | xargs touch)
    done
    # shuffle so files of every storage server are mixed together
    shuf --random-source=<(yes) "$dir/paths.txt" -o "$dir/paths.txt"
}

# start_nfs <dir> <num-ss> [lru-capacity] [storage-server-binary]
start_nfs() {
    stop_all
    $B/s -q -c "${3:-5}" &
    sleep 0.3
    for i in $(seq 0 $(($2 - 1))); do
        $B/"${4:-ss}" $((5100 + i)) "$1/ss$i" -q &
    done
    sleep 1
}
start_seq() {
    stop_all
    $B/seq_server 6000 "$1/seq" &
    sleep 0.3
}
nfsb() { $B/bench --mode nfs --port 4474 --duration "$DUR" --warmup "$WU" "$@"; }
seqb() { $B/bench --mode seq --port 6000 --duration "$DUR" --warmup "$WU" "$@"; }
# rep <prefix> <command...>: run a measurement REPEAT times, prefixing each CSV line
rep() {
    local prefix=$1
    shift
    for _ in $(seq "$REPEAT"); do echo "$prefix$("$@")"; done
}
nfs_stats() { printf 'stats\nexit\n' | $B/c | grep -o 'hits=.*'; }

for test in $TESTS; do
    echo "################ $test  $(date +%T)"
    case $test in

    throughput) # ops/s and latency vs number of concurrent clients, 4 KB files
        out=$R/throughput.csv
        echo "$HDR" >"$out"
        make_data $D/tp 2 4 1000
        start_nfs $D/tp 2
        nfsb --init --paths $D/tp/paths.txt --size 4096
        for op in read write mix; do for t in $THREADS; do
            rep "" nfsb --label throughput --op $op --threads $t --size 4096 --paths $D/tp/paths.txt | tee -a "$out"
        done; done
        start_seq $D/tp
        seqb --init --paths $D/tp/paths.txt --size 4096
        for op in read write mix; do for t in $THREADS; do
            rep "" seqb --label throughput --op $op --threads $t --size 4096 --paths $D/tp/paths.txt | tee -a "$out"
        done; done
        ;;

    sizes) # bandwidth for larger files, 8 clients
        out=$R/sizes.csv
        echo "$HDR" >"$out"
        for spec in 65536:200 1048576:50 16777216:6; do
            size=${spec%%:*}
            nf=${spec##*:}
            make_data $D/sz 2 2 "$nf"
            start_nfs $D/sz 2
            nfsb --init --paths $D/sz/paths.txt --size "$size"
            for op in read write; do
                rep "" nfsb --label sizes --op $op --threads 8 --size "$size" --paths $D/sz/paths.txt | tee -a "$out"
            done
            start_seq $D/sz
            seqb --init --paths $D/sz/paths.txt --size "$size"
            for op in read write; do
                rep "" seqb --label sizes --op $op --threads 8 --size "$size" --paths $D/sz/paths.txt | tee -a "$out"
            done
        done
        rm -rf $D/sz
        ;;

    ssscale) # same data spread over 1, 2 or 4 storage servers, 64 clients
        out=$R/ssscale.csv
        echo "num_ss,$HDR" >"$out"
        for nss in 1 2 4; do
            make_data $D/sc 4 4 1000 # 4 folders...
            # ...regrouped so that nss servers own them
            rm -rf $D/sc_n
            mkdir -p $D/sc_n
            for j in 0 1 2 3; do
                i=$((j % nss))
                mkdir -p $D/sc_n/ss$i
                mv $D/sc/ss$j/d$j $D/sc_n/ss$i/
            done
            start_nfs $D/sc_n "$nss"
            nfsb --init --paths $D/sc/paths.txt --size 4096
            for op in read mix; do
                rep "$nss," nfsb --label ssscale --op $op --threads 64 --size 4096 --paths $D/sc/paths.txt | tee -a "$out"
            done
        done
        rm -rf $D/sc $D/sc_n
        ;;

    meta) # create + delete through the naming server vs the baseline
        out=$R/meta.csv
        echo "$HDR" >"$out"
        make_data $D/mt 2 4 100
        start_nfs $D/mt 2
        for t in 1 8 32; do
            rep "" nfsb --label meta --op meta --threads $t --paths $D/mt/paths.txt | tee -a "$out"
        done
        start_seq $D/mt
        for t in 1 8 32; do
            rep "" seqb --label meta --op meta --threads $t --paths $D/mt/paths.txt | tee -a "$out"
        done
        ;;

    lookup) # naming server lookups only, with and without the LRU cache
        out=$R/lookup.csv
        echo "cache,hit_info,$HDR" >"$out"
        make_data $D/lk 2 4 1000
        for cap in 0 5 64; do
            for t in 1 4 16 64; do
                start_nfs $D/lk 2 $cap
                line=$(nfsb --label lookup --op lookup --threads $t --zipf 0.99 --paths $D/lk/paths.txt)
                echo "$cap,$(nfs_stats),$line" | tee -a "$out"
            done
        done
        ;;

    integrity) # concurrent writers and readers on 16 hot files; count torn reads
        out=$R/integrity.csv
        echo "variant,$HDR" >"$out"
        make_data $D/ig 2 2 8
        for variant in ss ss_inplace; do
            start_nfs $D/ig 2 5 $variant
            nfsb --init --paths $D/ig/paths.txt --size 65536
            rep "$variant," $B/bench --mode nfs --port 4474 --duration 10 --warmup "$WU" --label integrity --op mix --read-pct 50 --threads 32 --size 65536 --verify \
                --paths $D/ig/paths.txt | tee -a "$out"
        done
        ;;

    micro)
        $B/micro | tee $R/micro.csv
        ;;
    esac
done
stop_all
rm -rf $D
echo "done $(date +%T)"
