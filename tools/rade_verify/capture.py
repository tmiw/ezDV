#!/usr/bin/env python3
# Captures an EZDV_RADE_VERIFY run from an ezDV's console: the log, and the
# "FEAT TX|RX" base64 dumps as features_tx.f32 / features_rx.f32, and the
# receiving board's raw radio input ("PCM IDLE|SIGNAL") as radio_*.s16
# (16 kHz mono).
# Opening the port resets the board, so the run starts from boot.
# Usage: capture.py <port> <out dir> [timeout s]
import base64, os, sys, time
import serial

port, out = sys.argv[1], sys.argv[2]
timeout = float(sys.argv[3]) if len(sys.argv) > 3 else 400
os.makedirs(out, exist_ok=True)
log = open(os.path.join(out, "console.log"), "w")
chunks = {"TX": [], "RX": []}
ends = {}
pcm = {}

s = serial.Serial(port, 115200, timeout=1)
# Hard reset into the app, as esptool does (it may still be in the bootloader).
s.dtr = False
s.rts = True
time.sleep(0.1)
s.rts = False
start = time.time()
buf = b""
done = False
while not done and time.time() - start < timeout:
    buf += s.read(65536)
    while b"\n" in buf:
        raw, buf = buf.split(b"\n", 1)
        line = raw.decode("utf-8", "replace").rstrip("\r")
        if line.startswith("FEAT "):
            _, which, rest = line.split(" ", 2)
            if rest.startswith("END"):
                try:
                    ends[which] = int(rest.split()[1])
                except (IndexError, ValueError):
                    # Another task's output got into the line: the count is
                    # only a check, so take it from the data.
                    ends[which] = len(base64.b64decode("".join(chunks[which]))) // (36 * 4)
                    print(f"warning: garbled end line for {which}: {line!r}")
                log.write(line + "\n")
            else:
                chunks[which].append(rest)
            continue
        if line.startswith("PCM "):
            _, which, rest = line.split(" ", 2)
            if rest.startswith("END"):
                with open(os.path.join(out, f"radio_{which.lower()}.s16"), "wb") as f:
                    f.write(base64.b64decode("".join(pcm.pop(which, []))))
                log.write(line + "\n")
            else:
                pcm.setdefault(which, []).append(rest)
            continue
        log.write(line + "\n")
        log.flush()
        if "VERIFY DONE" in line or "VERIFY FAILED" in line:
            done = True
s.close()

for which, frames in ends.items():
    data = base64.b64decode("".join(chunks[which]))
    assert len(data) == frames * 36 * 4, (which, len(data), frames)
    with open(os.path.join(out, f"features_{which.lower()}.f32"), "wb") as f:
        f.write(data)
    print(f"{which}: {frames} frames ({frames / 100:.1f} s)")
print("done" if done else "TIMED OUT", f"after {time.time() - start:.0f} s")
sys.exit(0 if done else 1)
