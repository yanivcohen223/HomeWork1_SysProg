#!/bin/bash
# Run from the folder that holds sparse_copy.c and sparse_input_10mb.txt, on EXT4.
# Works in its own temporary folder and deletes only that folder.
base="$PWD"
work=$(mktemp -d "$base/tests.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
cp "$base/sparse_copy.c" "$base/sparse_input_10mb.txt" "$work" && cd "$work" || exit 1
prog=./sparse_copy
input=sparse_input_10mb.txt
run() { echo "\$ $1"; bash -c "$1" 2>&1; }

echo "== Main results"
run "gcc -std=c17 -Wall -Wextra -Werror -pedantic sparse_copy.c -o sparse_copy"
run "./sparse_copy sparse_input_10mb.txt sparse_output.bin"
run "ls -lh sparse_input_10mb.txt sparse_output.bin"
run "du -h sparse_input_10mb.txt sparse_output.bin"
run "stat sparse_input_10mb.txt sparse_output.bin"
run "strace -c ./sparse_copy sparse_input_10mb.txt sparse_output_trace.bin"
run "perl -0777 -pe 's/0{2,}/\"\\0\" x length(\$&)/ge' sparse_input_10mb.txt | cmp - sparse_output.bin && echo \"content OK\""

echo "== Time of 20 copies by buffer size"
for size in 64 4096 65536 1048576; do
    start=$(date +%s%N)
    for _ in {1..20}; do rm -f timed; "$prog" "$input" timed "$size"; done
    echo "buffer=$size $(( ($(date +%s%N) - start) / 20000 )) microseconds per copy"
done

echo "== System calls by buffer size"
for size in 64 4096 65536 1048576; do
    strace -c -o trace "$prog" "$input" "out.$size" "$size"
    awk -v s="$size" '$NF=="read"||$NF=="write"||$NF=="lseek"||$NF=="total"{v[$NF]=$4}
        $NF=="total"{v["total"]=$3+0>$4+0?$3:$4}
        END{print "buffer=" s, "read=" v["read"], "write=" v["write"], "lseek=" v["lseek"], "total=" v["total"]}' trace
done
sha256sum out.* | awk '{print $1}' | sort -u | wc -l | sed 's/$/ distinct output(s) for 4 buffer sizes/'

echo "== Edge-case files"
: > empty
head -c 1048576 /dev/zero > all_nul
head -c 1048576 /dev/zero | tr '\0' '0' > all_zero_chars
head -c 1048576 /dev/zero | tr '\0' 'A' > no_zeros
for f in empty all_nul all_zero_chars no_zeros; do
    "$prog" "$f" "$f.out"
    echo "$f exit=$? $(stat -c 'size=%s blocks=%b' "$f.out")"
done

echo "== Rule for zero runs (a single '0' stays, two or more are skipped)"
show() { rm -f rule.out; "$prog" rule rule.out 64; echo "$1: $(tail -c +"$2" rule.out | od -An -c | tr -s ' ')"; }
printf 'A0B' > rule;   show "A0B" 1
printf 'A00B' > rule;  show "A00B" 1
printf 'A000B' > rule; show "A000B" 1
printf '0' > rule;     show "only one 0" 1
# 63 letters, so the zeros start at the last byte of the first 64-byte buffer.
fill=$(head -c 63 /dev/zero | tr '\0' 'x')
printf '%s0B' "$fill" > rule;  show "single 0 at the end of a buffer" 63
printf '%s00B' "$fill" > rule; show "pair split between two buffers" 63

echo "== Rejected input"
mkfifo fifo
ln -s "$input" link
check() { "$prog" "$@"; echo "exit=$?"; }
check "$input" new 63
check "$input" new 64x
check "$input" new abc
check "$input" new 1048577
check "$input"
check missing new
check . new
check fifo new
check "$input" link
check "$input" .
check "$input" empty < /dev/null
