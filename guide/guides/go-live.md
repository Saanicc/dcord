# Go Live

Go Live streams your screen and game sound into the call, end-to-end encrypted, using the
console's own video encoder. No capture card, cable or pairing is needed.

## Start and stop

1. Set **Stream quality** and **Bitrate** in **Settings → Go Live**.
   720p · 30 fps is recommended. Higher qualities need Nitro or a boosted server; Dcord asks
   before using one, because without them the stream may lag or fail for viewers.
2. Join a voice room or DM call, then choose **Go Live**.
3. It shows **Going live…**, then **Live**. Open your game. The overlay's live badge shows the status.
4. Choose **Stop live** in the room, or **Stop** in the overlay. Leaving the call also stops the stream.

## Things to know

- Viewers see the whole screen, including menus and any alert on screen.
  **Notifications while streaming** is off by default (**Settings → Notifications**).
- Protected apps or scenes can show a black picture.
- The stream keeps going through the screen change when a game starts. It pauses while the
  display is in a mode it cannot capture, and resumes after.
- If the stream ends, the room says why.
- Some games stutter slightly at 30 fps; try 60 fps if your account allows it.
- A wired network connection helps.

## Other firmwares

Go Live picks the encoder setup at runtime, so it is expected to work on other 13.xx
firmwares, but only 13.00 is tested. On 13.60 the first Go Live can take a few seconds longer
to start; the working setup is saved for later.

On another firmware? Please try it and [report how it went](../help/logs-and-bugs.md),
with the firmware, game, display mode and quality.

Problems? See [Troubleshooting → Go Live](../help/troubleshooting.md#go-live).
