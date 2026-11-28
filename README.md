# ezDV

This repository contains both the hardware and firmware for a portable battery-powered device that can
(de)modulate [FreeDV](https://freedv.org/) from an attached radio. The board is centered around the 
following components:

* [Espressif ESP32-S3](https://www.espressif.com/sites/default/files/documentation/esp32-s3_datasheet_en.pdf)
* [TLV320 digital audio codec chip](https://www.ti.com/cn/lit/ds/symlink/tlv320aic3254.pdf?ts=1651153824042) produced by Texas Instruments ([application notes](https://www.ti.com/lit/an/slaa408a/slaa408a.pdf?ts=1651208477772&ref_url=https%253A%252F%252Fwww.google.com%252F)).

## User's guide

See [here](https://tmiw.github.io/ezDV/) for the latest copy of the user manual for ezDV, which describes its
general use and operation.

## Building the firmware

Install [ESP-IDF v5.3](https://docs.espressif.com/projects/esp-idf/en/v5.3/esp32s3/get-started/index.html) and then run the following:

```
. /path/to/esp-idf/export.sh
git submodule update --init --checkout --recursive
cd firmware
idf.py build
```
## Flashing the firmware

### Using ESP-IDF

Turn on ezDV (see below) and plug it into your computer's USB port, then run the following:

```
idf.py -p /dev/ttyxxx0 flash monitor
```

Where `/dev/ttyxxx0` (or `COMx:` on Windows) is the serial port created by your operating system after plugging ezDV in.

### Using ESP Flash Tool

On Windows, you can use the ESP Flash Tool to flash ezDV. This does not require installation of ESP-IDF.

1. Download the ESP Flash Tool from https://www.espressif.com/en/support/download/other-tools.
2. Decompress all of the files in the ZIP file and execute flash\_download\_tool\_3.9.3.exe.
3. Select "ESP32-S3" for "ChipType", "Develop" for "WorkMode" and "USB" for "LoadMode" as shown below:

![ESP Flash Tool step 3](manual/images/ezDV_Flash_1.png)

4. Add rows for each of the .bin files in the resulting screen:

| File Name | Offset |
|---|---|
| bootloader.bin | 0x0 |
| partition-table.bin | 0x8000 |
| ota\_data\_initial.bin | 0xF000 |
| ezdv.bin | 0x20000 |
| http_0.bin | 0x7F8000 |
| q8_models.bin | 0xAE6000 |

Additionally, check each of the checkboxes to the left of the file name. It should look something like this, with each of the rows having a green background:

![ESP Flash Tool step 4](manual/images/ezDV_Flash_2.png)

5. Set "SPI SPEED" to "80 MHz" and "SPI MODE" to "DIO".

6. Plug ezDV into your computer using a USB-C cable and turn it on by holding down the Mode button for a few seconds. Device Manager should show a new COM port named "USB/JTAG serial debug unit" or similar. Enter this COM port into the "COM" field in the application.

7. (Optional) Push the ERASE button. This will show a green "SYNC" indicator for a bit followed by "Download" and then "FINISH" as per the above screenshot. *Note: There will be no firmware installed on the board once this step finishes. You will need to reconfigure ezDV after new firmware has been flashed.*

8. Push the START button. This will go through the same indicators as step 1 but this time will also have a progress bar indicating how far it's gotten in flashing the new software. 

9. Push the STOP button and then close the application. Open the ezDV enclosure and briefly push/release the "Reset" button on the right hand side of the board. If everything went well, you'll see the four LEDs light up for a few seconds indicating that ezDV is booting normally.

### Using esptool

You can also use [esptool](https://github.com/espressif/esptool). From the folder you decompressed the "-full.tar.gz" file into, run:

```
esptool.py --chip esp32s3 -p /dev/cu.usbmodem14101 -b 460800 --before=default_reset --after=hard_reset write_flash --flash_mode dio --flash_freq 80m --flash_size detect 0x0 bootloader.bin 0x20000 ezdv.bin 0x8000 partition-table.bin 0xf000 ota_data_initial.bin 0x7f8000 http_0.bin 0xae6000 q8_models.bin
```

### Flashing test firmware

Firmware that hasn't been released yet (for example, from a pull request that needs testing) is built automatically
for every change made to ezDV's source code. To download it:

1. Sign in to GitHub. (Downloads of test firmware are only available to signed-in users.)
2. Go to the [project's Actions page](https://github.com/tmiw/ezDV/actions/workflows/build_ezdv.yml) and select the
   most recent run for the branch you've been asked to test. For a pull request, you can also select the "Build ezDV"
   check at the bottom of the pull request's page and then "Summary".
3. Scroll down to "Artifacts" and download the file named after that branch and commit (for example,
   "ezdv-rade-v2-d8d0042"). This is a ZIP file containing two files ending in "-full.tar.gz" and "-ota.tar.gz".
4. Decompress the "-full.tar.gz" file into a new folder. On Windows, you can do this using 7-Zip or by running
   `tar xzf filename-full.tar.gz` from a Command Prompt.
5. Flash the resulting .bin files using the ESP Flash Tool or esptool as described above.

*Note: Firmware with RADE V2 support adds a "models" area to ezDV's internal memory that holds RADE V2's neural
network. The first time you install it, you must flash all of the files in the "-full.tar.gz" file over USB
as described above. Afterwards, newer test firmware can be installed using the "-ota.tar.gz" file and the web
interface as long as RADE V2's neural network hasn't changed since you last flashed over USB. If in doubt,
flash the "-full.tar.gz" file over USB. Test firmware is not guaranteed to work, so make sure you
can flash ezDV over USB before trying it.*

*To go back to a released version of the firmware, flash that version's "-full.tar.gz" file over USB.*

### RADE V2 verification tests

[tools/rade_verify](tools/rade_verify/README.md) has test firmware and scripts that run radae's RADE V2 verification
procedure on ezDV: a software loopback on one ezDV, and a test over an audio cable between two of them.

### Recovering from a bad flash

If the flash process fails (or you are flashing for the first time), you can manually place ezDV into flash mode by holding down the "GPIO0/Flash" button while pushing the "Reset" button on the board. Hold "GPIO0/Flash" for a second or so after releasing Reset, then release. You can then use ESP-IDF, the ESP Flash Tool or esptool to flash ezDV with working firmware.

## Contributing to ezDV

Pleae read the [Theory of Operation](https://github.com/tmiw/ezDV/blob/main/THEORY_OF_OPERATIONS.md) document for more information about the general hardware and software architecture, along with information about how to contribute changes to ezDV.

## License

This project is subject to the terms of the [TAPR Open Hardware License v1.0](https://tapr.org/the-tapr-open-hardware-license/) (schematics, 
other hardware documentation) and [GNU General Public License v3.0](https://www.gnu.org/licenses/gpl-3.0.en.html) (firmware).
