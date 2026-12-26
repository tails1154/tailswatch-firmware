# TailsWatch+ Nearby Share

TailsWatch+ uses Luma's Hand/1 protocol through `tools/luma_nearby_bridge.py`.
The bridge is required because ESP-IDF 5.5.1 does not provide Ed25519 TLS
certificates, while Luma's stand-in transport requires them. The bridge speaks
real Hand/1 to Luma and a small token-protected LAN protocol to the watch.

Start it on the same Wi-Fi network as the watch and Luma:

```sh
python3 tools/luma_nearby_bridge.py
```

The bridge announces itself over `239.255.53.31:53531`, accepts Luma Hand/1 on
TCP port `53532`, and accepts the watch link on TCP port `53533`. The watch's
Nearby app discovers it automatically. Put files in `/flash/Nearby` and choose
a discovered Luma device; received files are saved in `/flash/Nearby`.

The bridge keeps its Ed25519 identity and temporary files under
`~/.config/tailswatch-nearby`. The watch link is local-LAN traffic protected by
the discovery token; Luma-to-bridge traffic remains TLS 1.3 with certificate
pinning and Hand/1 framing. Do not expose port 53533 outside the trusted LAN.

The firmware uses ESP-IDF's existing `json`/cJSON component; no extra JSON
package is required.
