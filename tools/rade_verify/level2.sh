#!/bin/bash
# Runs the Level 2 (over the audio cable) RADE V2 verification test on two
# ezDVs: see README.md. Starts the transmitting board, then the receiving
# board 14 s later, so that the receiver starts listening about a second
# before the signal; waits for both, and trims the received features for
# loss.py.
#
# Usage: level2.sh <tx port> <rx port> <out dir>
# Needs pyserial (ESP-IDF's Python has it).
set -e
if [ $# -ne 3 ]; then
    echo "usage: $0 <tx port> <rx port> <out dir>" >&2
    exit 1
fi
tx=$1
rx=$2
out=$3
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out"

python "$here/capture.py" "$tx" "$out/tx" > "$out/tx.out" 2>&1 &
txpid=$!
sleep 14
python "$here/capture.py" "$rx" "$out/rx" > "$out/rx.out" 2>&1 &
rxpid=$!
status=0
wait $txpid || status=1
wait $rxpid || status=1
cat "$out/tx.out" "$out/rx.out"
if [ $status -ne 0 ] || [ ! -f "$out/tx/features_tx.f32" ] || [ ! -f "$out/rx/features_rx.f32" ]; then
    echo "level2.sh: a capture failed; see $out/tx/console.log and $out/rx/console.log" >&2
    exit 1
fi

# loss.py wants the received features shorter than the transmitted ones
# plus its 2 s of padding: keep the first 51 s (the rest is after the signal).
head -c $((5100 * 36 * 4)) "$out/rx/features_rx.f32" > "$out/rx/features_rx_trim.f32"

echo
echo "Sync changes on the receiving board:"
grep -a -E "verify: (in sync at|out of sync at)" "$out/rx/console.log" | sed -E $'s/\x1b\\[[0-9;]*m//g; s/.*verify: /  /' || true
echo
echo "Now run:"
echo "  python3 <radae>/loss.py $out/tx/features_tx.f32 $out/rx/features_rx_trim.f32 --clip_start 100 --clip_end 300"
