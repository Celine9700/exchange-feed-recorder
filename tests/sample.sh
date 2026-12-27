#!/bin/sh
# Replays the committed recording: live and replayed books must match, also when it is cut or damaged.
set -eu
replay=$1 faults=$2 sample=$3
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
gzip -dc "$sample" > "$work/sample"
"$replay" verify "$work/sample" > "$work/first"
"$replay" verify - < "$work/sample" > "$work/second"
cmp "$work/first" "$work/second"
grep -q '"checkpoint_mismatches":0' "$work/first"
grep -q '"cut_tail":false' "$work/first"

# A tail that was cut in the middle of a record is reported and the rest still matches.
size=$(wc -c < "$work/sample")
head -c $((size - 37)) "$work/sample" > "$work/cut"
"$replay" verify "$work/cut" | grep -q '"checkpoint_mismatches":0.*"cut_tail":true'

# Zeros written over the middle are found and skipped. Books switch off until the next snapshot.
cp "$work/sample" "$work/damaged"
dd if=/dev/zero of="$work/damaged" bs=1 seek=$((size / 2)) count=500 conv=notrunc 2>/dev/null
"$replay" verify "$work/damaged" 2>/dev/null | grep -q '"damaged_places":1' 

"$faults" "$work/sample" 100000 50 > "$work/faults"
grep -c '"fault"' "$work/faults" | grep -qx 24
