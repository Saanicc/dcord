# FAQ

## General

**Is Dcord made by Discord or Sony?**
No. Dcord is an independent open-source project under the AGPL-3.0 licence.

**Does it need a jailbroken PS5?**
Yes. It runs as homebrew with kstuff, ShadowMount and elfldr. See [Install](../start/install.md).

**Which firmwares work?**
13.00 is tested. Other 13.xx firmwares are expected to work, including 13.60. Please
[report how it goes](logs-and-bugs.md).

**Is my sign-in safe?**
Your sign-in is saved encrypted on the console, per PS5 user, in `/data/dcord`. Never share
the `token-*` files from that folder.

## Using it

**Why does every call start muted?**
So nobody hears you by surprise. Press <kbd>Square</kbd> or the controller's mute button to unmute.
Mute in the app, on the controller and in the PS menu always match.

**Does Dcord keep running when I close it?**
Yes, if you close it with the PS button: alerts and calls keep working. **Quit Dcord** in
Settings stops it completely. See [Running and quitting](../guides/running-and-quitting.md).

**Can two PS5 users have their own Discord accounts?**
Yes. Each PS5 user signs in with their own account, and Dcord follows the user on screen.
See [Users and accounts](../guides/users-and-accounts.md).

**Do I need a headset?**
No. **TV / Controller** plays the call on the TV or on headphones in the controller, and uses
the controller's mic. USB and Bluetooth headsets work too. See [Audio devices](../guides/audio.md).

**Can I stream my game?**
Yes, with [Go Live](../guides/go-live.md), through the console's own encoder.

**Can I use Dcord with another overlay, such as Onion HEN's?**
Not yet. Running alongside other overlays is planned.

## Updates

**How do I update?**
**Settings → About → Updates → Check**. See [Updating](../start/updating.md).

**Why does 0.6 say the new version must be installed by hand?**
0.8.2-alpha.1 is installed by FTP once. See [Moving from 0.6](../start/from-0.6.md).
