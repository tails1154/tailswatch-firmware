# S3Wear Community Web Companion

This is a static, open-source browser companion for the Community firmware. It uses the public S3W Link BLE service directly from Chrome or Edge; no server or account is required.

## Use

Serve this directory from a local HTTPS/localhost server, open `index.html`, and press **Connect watch**. Web Bluetooth is not available from `file://` in most browsers.

The client performs the public protocol hello, subscribes to device-status events, displays battery/charging information, and synchronizes the browser's time zone and clock. Community watch-face files are transferred through the watch's USB mass-storage mode, as documented by the firmware project.

## Local server

```sh
python3 -m http.server 8000 --directory web-companion
```

Open `http://localhost:8000` in Chrome or Edge. Bluetooth access is allowed for localhost.

The companion is intentionally a plain static site so it can be hosted on GitHub Pages without a build step.
