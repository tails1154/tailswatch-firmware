# TailsWatch+ Homebrew Sender

This is the dedicated ESP32-S3 application used for DS Download Play. It is
not run alongside normal watch Wi-Fi: the app switches the boot partition,
starts the patched raw-802.11 driver, sends one selected homebrew image, then
returns to the previous OTA slot.

Put these files on the watch SD card:

```text
/homebrew/assets.bin       # DSGBA001 assets from the upstream builder
/homebrew/<app>.nds        # one or more homebrew images
```

Open **Homebrew Sender** in the watch launcher and select an `.nds`. The watch
copies it to `selected.nds`, records the running OTA slot, and reboots into the
sender. After a completed transfer, the sender restores that slot and reboots
back to TailsWatch+.

Build from `firmware/` with:

```sh
source ../../esp-idf-5.5.1/export.sh
idf.py -C sender -B build-sender build
```

The sender image is placed in the `sender_app` partition at `0xC30000`. Because
that partition is new, the first installation must use the merged Web Serial
image; ordinary app-only OTA updates are safe after that full installation.
