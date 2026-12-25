# Mario Kart DS wireless client lab

This is the experimental watch-side target for the Mario Kart DS bot project.
It uses the ESP32-S3 radio in 802.11b promiscuous mode and currently performs a
real passive-client milestone:

- recognizes Nintendo DS local-WiFi vendor beacons;
- extracts the game identifier, stream identifier, advert type, and length;
- classifies the observed master/slave multiplayer frame directions; and
- logs source, destination, sequence, RSSI, and frame length over USB serial.

It deliberately does not transmit guessed race packets. Mario Kart DS local
play is a proprietary, timing-sensitive protocol; the next active-client step
needs captures from a real DS host and client so the state machine can be
implemented and tested against observed packets.

Build it from this repository with:

```sh
source ../../esp-idf-5.5.1/export.sh
idf.py -C mkds-bot -B build-mkds-bot build
idf.py -C mkds-bot -B build-mkds-bot flash monitor
```

The target uses the existing `sender_app` partition because it shares the
patched raw-802.11 driver. It is an experimental image and should not replace
the ordinary watch OTA slot without a recovery image available.
