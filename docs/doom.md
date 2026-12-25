# Doom app

S3Wear Community includes a real Doom launcher using the vendored
`doomgeneric` engine. The FreeDoom IWAD is intentionally kept outside the
firmware image because it is larger than the 4 MiB application slot.

Copy the game data to the watch SD card at:

```text
/sd/doom/freedoom1.wad
```

The launcher scans `/sd/doom` for WAD files and reports a missing or unreadable
file instead of showing a fake game screen.

Controls are shown on the watch: the left D-pad moves and strafes, `FIRE` and
`USE` are on the right, and `MENU` opens Doom's menu. Use the normal back
gesture to leave the app. Rendering uses a 320x200 RGB565 framebuffer scaled
to the watch display; sound is disabled in this integration.

FreeDoom is distributed separately under its own free software terms. The
official project and license are available at
https://github.com/freedoom/freedoom.
