# RADE V2 verification tests

These run [radae's RADE V2 verification procedure](https://github.com/drowe67/radae/blob/main/doc/verification/verification_procedure.md)
on ezDV hardware. The procedure checks that an application's RADE V2 integration loses no more than the reference
implementation (rade_c). It compares the speech features going into the encoder with the features coming out of the
decoder, using radae's `loss.py`, and passes if the loss is within ±10% of rade_c's.

ezDV runs two of its test levels:

- **Level 1, software loopback:** one ezDV transmits into memory, then receives that signal. This tests ezDV's RADE V2
  code (feature extraction, int8 encoder and decoder, modem) without any audio hardware.
- **Level 2, over the audio cable (OTAC):** one ezDV transmits out of its radio jack into another ezDV's radio jack.
  This adds the audio codec, its drivers and resampling, and the analog path.

The test firmware has `wav/all.wav` from radae built in (`firmware/main/audio/rade_verify_speech.s16`, 16 kHz mono).
It records the features at the encoder's input and the decoder's output and sends them over the USB console, where
`capture.py` saves them for `loss.py`.

The test firmware never starts Wi-Fi and never keys PTT; mode and PTT changes are ignored, so it can't transmit
through a radio. It doesn't change ezDV's saved settings. To fit both recordings in PSRAM, it keeps only the 20
features `loss.py` uses and sends the other 16 of each 36-float frame as zeros.

## What you need

- One ezDV for Level 1; two for Level 2.
- For Level 2, a cable connecting the two radio jacks in both directions: for example, a TRRS to 2x TRS splitter on
  each ezDV, with each board's speaker plug connected to the other board's mic plug.
- **For Level 2, a USB isolator on one of the boards** (or power one of them from a separate supply). With both boards
  on the same computer's USB, a ground loop puts a 100 Hz buzz onto the radio input at about the RADE signal's level
  and costs several percent of loss. See [Troubleshooting](#troubleshooting).
- ESP-IDF 5.3, to build and flash the firmware.
- A checkout of [radae](https://github.com/drowe67/radae), with a Python that has numpy, torch and matplotlib, for
  `loss.py`.
- A checkout and build of [rade_c](https://github.com/freedv/rade_c), for the baseline.
- pyserial, for `capture.py` (ESP-IDF's Python has it).

## Step 1: the baseline

As the procedure says, measure rade_c's loss with the latest rade_c rather than using an old number. From rade_c's
`build` folder:

```
./src/rade_tx_wav --v2 -f features_tx.f32 <radae>/wav/all.wav tx.wav
./src/rade_rx_wav --v2 -f features_rx.f32 tx.wav decoded.wav
python3 <radae>/loss.py features_tx.f32 features_rx.f32 --clip_start 100 --clip_end 300
```

Record the loss and rade_c's commit. A test passes if its loss is at most 10% above the baseline.

## Step 2: build and flash the test firmware

From `firmware/`, build each role you need:

```
idf.py -B build_<role> -D SDKCONFIG=sdkconfig.<role> \
    -D SDKCONFIG_DEFAULTS="sdkconfig;verify_<role>.defaults" build
```

| Role | Defaults | What it does |
|---|---|---|
| `loopback` | `verify_loopback.defaults` | Level 1. 30 s after boot, transmits into memory at real time, then receives that signal. |
| `tx` | `verify_tx.defaults` | Level 2, transmitting board. 40 s after boot, transmits out of the radio jack. |
| `rx` | `verify_rx.defaults` | Level 2, receiving board. From 25 s after boot, receives from the radio jack until the signal has come and gone, or 60 s of features are recorded. |

Flash each board with its role. The first time, flash everything (bootloader, partition table, app and RADE V2's
models), with the same options as for building:

```
idf.py -B build_<role> -D SDKCONFIG=sdkconfig.<role> \
    -D SDKCONFIG_DEFAULTS="sdkconfig;verify_<role>.defaults" -p <port> flash
```

After that, only the app changes between roles: `esptool.py -p <port> write_flash 0x20000 build_<role>/ezdv.bin`.

Ports are `/dev/cu.usbmodem*` on macOS and `/dev/ttyACM*` on Linux. Opening a port resets the board, so each test
starts from boot when `capture.py` connects.

## Step 3: Level 1

```
tools/rade_verify/capture.py <port> l1
python3 <radae>/loss.py l1/features_tx.f32 l1/features_rx.f32 --clip_start 100 --clip_end 300
```

This takes about 2.5 minutes. `capture.py` resets the board, saves its console output as `l1/console.log`, and writes
`l1/features_tx.f32` and `l1/features_rx.f32` when the board prints `VERIFY DONE`.

## Step 4: Level 2

Flash one board with `tx` and the other with `rx`, connect their radio jacks, then:

```
tools/rade_verify/level2.sh <tx port> <rx port> l2
python3 <radae>/loss.py l2/tx/features_tx.f32 l2/rx/features_rx_trim.f32 --clip_start 100 --clip_end 300
```

This takes about 2 minutes. `level2.sh` starts the transmitting board, then the receiving board 14 s later, so that
the receiver starts listening about a second before the signal. It then trims the received features to 51 s:
`loss.py` needs them shorter than the transmitted features plus its padding, and the rest is after the signal.

`level2.sh` also lists the receiver's sync changes. A clean run has one "in sync" at about 1.8 s (the acquisition)
and one "out of sync" at about 51 s (the end of the over). Run it a few times, as Level 2's loss varies a little from
run to run.

## Results

ezDV with rade_c `5f4b682`, 2026-12-28 (baseline 0.0794, so a pass is at most 0.0873):

| Test | Loss | Acquisition |
|---|---|---|
| Level 1 | 0.0818 (+3.0%) | 1.24 s |
| Level 2 (USB isolator on the receiving board), three runs | 0.0834, 0.0840, 0.0838 (+5.0% to +5.8%) | 1.24 s |

Level 1's loss is lower than with `23c3746` because of how `tools/rade_models` makes the int8 weights. rade_c's model
files at `23c3746` included Opus's `config.h` when built with `HAVE_CONFIG_H`, which sets `DISABLE_DEBUG_FLOAT` and so
left only Opus's own int8 copies of the larger layers: ezDV's int8 weights were quantised a second time from those.
From rade_c `c90d36a` the float weights are kept, so they're quantised once, from the floats. (The weights themselves
are the same.)

ezDV with rade_c `23c3746`, 2026-11-27 (baseline 0.0794, so a pass is at most 0.0873):

| Test | Loss | Acquisition |
|---|---|---|
| Level 1 | 0.0838 (+5.5%) | 1.24 s |
| Level 2 (USB isolator on the receiving board), three runs | 0.0842, 0.0850, 0.0852 (+6.0% to +7.3%) | 1.20 s |

Where the loss above the baseline comes from, measured on the desktop with the same code and int8 weights:

- **Level 1 (+0.004):** almost all of it is the receiver's int8 weights (decoder and frame sync). With float weights in
  the receiver, Level 1's loss would be 0.0810.
- **Level 2 (about +0.001 more):** the int8 encoder makes ezDV's signal slightly sensitive to the receiver's
  sub-sample timing. A loopback is perfectly aligned, but a real audio path isn't: the 8 → 16 → 8 kHz resampling
  delays the signal by 31.5 samples, and the boards' clocks differ by a few ppm. Half a sample off, ezDV's signal
  scores 0.0831 into rade_c's own receiver, against 0.0794 with perfect timing (0.0803 with float encoder weights).
- rade_c itself varies with timing: its own loopback scores 0.0794 to 0.0814 depending on where the signal lands
  relative to the receiver's symbols. The baseline is the best case.

## Diagnostics

The test firmware also logs:

- **Sync changes**, with the receiver's state: whether it was an end-of-over, wrong carrier drops and vetoes, rho, SNR,
  and frequency and clock offset. The SYNC LED follows the receiver as in normal use.
- **Once a second while the test runs, the radio channel's levels and audio glitches:**
  - radio output padded with silence;
  - radio input that didn't fit its FIFO;
  - I2S DMA underruns and overruns;
  - the audio task's longest gap between I2S reads.

  Glitch counts on the receiving board's radio output, which nothing writes, are expected.
- **On the receiving board, raw audio:**
  - 4 s of the radio input (16 kHz) with the line idle, 20 s after boot (`radio_idle.s16`);
  - 4 s during the signal, 45 s after boot (`radio_signal.s16`);
  - the demodulator's first 40 s of input (8 kHz, `radio_modem.s16`). rade_c's `rade_rx_wav --v2` can replay this on a
    desktop, which reproduces what the board decoded.

`CONFIG_EZDV_RADE_VERIFY_RADIO_DAC_VOLUME` overrides the transmitting board's saved radio output volume (TLV320 DAC
steps of 0.5 dB, so 0 is 0 dB; 1000 keeps the saved setting).

## Troubleshooting

- **Level 2's loss varies a lot from run to run (0.084 to 0.092) or fails:** check the idle line's level on the
  receiving board, which the codec's AGC raises by its maximum of 40 dB:

  ```
  python3 -c "import numpy as np; x = np.fromfile('l2/rx/radio_idle.s16', np.int16) / 32768; print(20 * np.log10(np.sqrt(np.mean(x ** 2))), 'dBFS')"
  ```

  A quiet line reads about -41 dBFS. About -20 dBFS, mostly a 100 Hz buzz with harmonics, is a ground loop through
  the USB connections: put a USB isolator on one board. An audio isolator in one of the radio cables doesn't help, as
  the other cable and USB still connect the boards' grounds.
- **The receiver syncs before the signal arrives, or keeps syncing and losing sync after it:** usually the same ground
  loop, as the receiver locks onto the noise. The extra loss comes from the start of the over.
- **"out of sync" and "in sync" a fraction of a second apart in the middle of the signal:** samples are being lost.
  Look for I2S overruns in the once-a-second glitch lines.
- **The ADC clips when the signal starts:** the radio output is too loud for the receiving board's AGC, which sits at
  40 dB on an idle line. Use the saved volume rather than a higher `CONFIG_EZDV_RADE_VERIFY_RADIO_DAC_VOLUME`.
- **`Mem alloc fail` and the board restarts:** PSRAM is full. The test buffers its recordings in PSRAM alongside RADE
  V2's models, so larger models leave less room.

## Back to normal firmware

Flash the normal build (`idf.py build flash` from `firmware/`). The test firmware doesn't change ezDV's settings.
