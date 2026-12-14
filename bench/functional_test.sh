#!/bin/sh
# Functional test: every client command, plus a storage server leaving and rejoining.
set -u
B=/tmp/build; T=/tmp/ft
rm -rf $T $B; mkdir -p $T/ss1 $T/ss2 $B
cp -r /src/working/dir1 $T/ss1/; cp -r /src/working/dir2 $T/ss2/
cd /src/working && make -s clean && make -s && cp s c ss $B/
pkill -x s 2>/dev/null; pkill -x ss 2>/dev/null; sleep 0.3
$B/s > $T/ns.log 2>&1 &
sleep 0.3
$B/ss 5001 $T/ss1 > $T/ss1.log 2>&1 &
$B/ss 5002 $T/ss2 > $T/ss2.log 2>&1 &
sleep 0.5

run() { printf '%s\n' "$@" | $B/c | grep -v '^  \|^Commands' | sed 's/^> //'; }

echo "=== basic operations"
run "create ./dir1/notes.txt" "write ./dir1/notes.txt" "hello from the fixed NFS" \
    "read ./dir1/notes.txt" "get_info ./dir1/notes.txt" "create ./dir1/sub" "create ./dir1/notes.txt" \
    "read ./dir1/missing.txt" "create ./nowhere/x.txt" "read ./dir1/../../etc/passwd"
echo "=== copy file and folder across storage servers"
run "copy ./dir1/notes.txt ./dir2" "read ./dir2/notes.txt" "copy ./dir1 ./dir2" \
    "read ./dir2/dir1/notes.txt" "get_info ./dir2/dir1/test/new.txt"
echo "=== recursive delete removes the whole subtree from the namespace"
run "delete ./dir2/dir1" "read ./dir2/dir1/notes.txt" "get_info ./dir2/dir1/test/new.txt" "stats"
echo "=== storage server 2 goes offline"
pkill -f "ss 5002"; sleep 1
run "read ./dir2/notes.txt" "create ./dir2/later.txt"
echo "=== storage server 2 rejoins"
$B/ss 5002 $T/ss2 >> $T/ss2.log 2>&1 &
sleep 1.5
run "read ./dir2/notes.txt" "create ./dir2/later.txt" "delete ./dir1/sub" "delete ./dir1/notes.txt" "read ./dir1/notes.txt"
echo "=== naming server log (tail)"
tail -n 6 $T/ns.log
pkill -x s; pkill -x ss
