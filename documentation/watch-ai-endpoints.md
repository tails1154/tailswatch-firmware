# TailsWatch+ AI endpoints

The firmware uses these endpoints on port `9782`.

- `POST /cgi-bin/watch/ai.py` accepts JSON with `prompt`, optional `conversation`, and `device_token`. It invokes the existing authenticated `/cgi-bin/1154codex/api.py` CGI and returns its JSON response.
- `POST /cgi-bin/watch/transcribe.py` accepts `audio/wav` containing 16 kHz, mono, signed 16-bit PCM and returns `{ "ok": true, "text": "..." }`. The server loads `faster-whisper` lazily.
- `POST /cgi-bin/watch/device.py?action=create` creates an 1154codex device code. The approval URL and code are returned as JSON.
- `POST /cgi-bin/watch/device.py?action=poll` accepts `device_auth_id` and `user_code`, and returns the authorization code after approval.

The firmware stores the resulting 1154codex bearer token in the `codex_token` setting. The local route is used when the Services Server setting is Local or when the connected SSID is `Heironimus`. Otherwise it uses the public HTTPS route.

The Assistant app is opened by double-clicking BOOT. It uses the board's ES7210 microphone driver for a four-second recording and never fabricates a transcript when recording or network access fails.
