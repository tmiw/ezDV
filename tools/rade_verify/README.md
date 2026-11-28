# RADE V2 verification test

Runs [radae's verification procedure](https://github.com/drowe67/radae/blob/main/doc/verification/verification_procedure.md)
on ezDV hardware: `wav/all.wav` (embedded in the firmware as
`firmware/main/audio/rade_verify_speech.s16`, 16 kHz mono) is encoded, and
the features at the encoder's input and the decoder's output are sent over the
USB console for `loss.py`.

The test firmware (`CONFIG_EZDV_RADE_VERIFY`) never starts Wi-Fi and never
keys PTT; mode and PTT changes are ignored. To keep both recordings in PSRAM
only the 20 features `loss.py` uses are kept; the other 16 of each 36-float
frame are sent as zeros.

## Building

From `firmware/`, one build per role:

```
idf.py -B build_<role> -D SDKCONFIG=sdkconfig.<role> \
    -D SDKCONFIG_DEFAULTS="sdkconfig;verify_<role>.defaults" build
```

| Role | Defaults | What it does |
|---|---|---|
| `loopback` | `verify_loopback.defaults` | Level 1. 30 s after boot, transmits into memory at real time, then receives that signal. |
| `tx` | `verify_tx.defaults` | Level 2 (OTAC), transmitting board. 40 s after boot, transmits out of the radio jack. |
| `rx` | `verify_rx.defaults` | Level 2, receiving board. From 25 s after boot, receives from the radio jack until the signal has come and gone or 60 s of features are recorded. |

`CONFIG_EZDV_RADE_VERIFY_RADIO_DAC_VOLUME` overrides the saved radio output
volume (TLV320 DAC steps of 0.5 dB; 1000 keeps the saved setting).

Diagnostics:

- The sync LED follows the receiver, as in normal use, and sync changes are
  logged with the receiver's state (EOO, wrong carrier drops and vetoes, rho,
  SNR, frequency and clock offset).
- Once a second: the radio channel's levels, and audio glitches (radio output
  padded with silence, radio input that didn't fit its FIFO, I2S DMA
  underruns and overruns, and the audio task's longest gap between I2S
  reads). Counts while nothing reads or writes the radio channel (before the
  test, or the receiving board's output) are expected.
- The receiving board captures 4 s of raw radio input (16 kHz) with the line
  idle (20 s after boot) and during the signal (45 s), as `radio_idle.s16` /
  `radio_signal.s16`, and the demodulator's first 40 s of input (8 kHz) as
  `radio_modem.s16`, which rade_c's `rade_rx_wav --v2` can replay on a host.

Flash the app, the bootloader, the partition table and the models
(`idf.py -B build_<role> flash` writes them all).

## Running

`capture.py <port> <out dir> [timeout s]` (needs pyserial; ESP-IDF's Python
has it) resets the board, logs the console to `console.log` and writes
`features_tx.f32` / `features_rx.f32` when the board prints `VERIFY DONE`.

Level 1:

```
capture.py /dev/cu.usbmodemXXXX l1
python3 radae/loss.py l1/features_tx.f32 l1/features_rx.f32 --clip_start 100 --clip_end 300
```

Level 2, with the boards' radio jacks connected (one's speaker to the other's
mic): start the transmitting board, and the receiving board 14 s later, so it
starts listening about 1 s before the signal:

```
capture.py <tx port> l2_tx & sleep 14; capture.py <rx port> l2_rx; wait
python3 -c "import numpy as np; np.fromfile('l2_rx/features_rx.f32', np.float32)[:5100*36].tofile('l2_rx/features_rx_trim.f32')"
python3 radae/loss.py l2_tx/features_tx.f32 l2_rx/features_rx_trim.f32 --clip_start 100 --clip_end 300
```

The receive recording is trimmed to 51 s (noise after the signal) because
`loss.py` needs it shorter than the transmitted features plus their padding.
