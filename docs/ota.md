# OTA system updates

The Community firmware supports system OTA updates over Wi-Fi without erasing
settings, application storage, or user files. The inactive ESP-IDF OTA slot is
written and verified by `esp_https_ota`; the device reboots only after the new
image has been accepted.

The companion connects to the watch over BLE. After Wi-Fi has been configured,
use **Install system update** in the Wi-Fi setup card. The companion sends the
OTA request over BLE, and the watch downloads the app image from:

`https://tails1154.com:9782/cgi-bin/watch/ota.py?action=app`

The manifest endpoint is:

`https://tails1154.com:9782/cgi-bin/watch/ota.py`

The endpoint also exposes the complete merged recovery/install image with
`?action=download`. That image is the one used by the Web Flasher and includes
the bootloader, partition table, OTA data, and application image.

OTA requires the watch to be connected to Wi-Fi and have a valid TLS clock or
certificate-bundle validation available. User data partitions are not touched.
If an update cannot be downloaded or verified, the current running slot is
left intact and the error is logged by the Wi-Fi service.
