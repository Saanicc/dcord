# Users and accounts

## One Discord account per PS5 user

Each PS5 user signs in with their own Discord account. Dcord follows the user on screen:

- Switch PS5 user, and Dcord switches to that user's account and settings.
- A user who hasn't signed in yet sees the QR code.
- Notifications go only to the PS5 user who owns the account.

When the PS5 user changes, Dcord leaves the previous user's call and stops Go Live first.
Typing in progress in the overlay and drafts are cleared, so nothing from one account is
sent from another.

Seeing someone else's account? Switch to your own PS5 user, or sign in with your account there.

## Your sign-in

Your sign-in is saved encrypted on the console, per PS5 user, in `/data/dcord`. You sign in
once per user. Never share the `token-*` files from that folder.

## Sign out

1. Open **Settings → Account → Sign out**.
2. Confirm. Discord ends this console's session, and a call or Go Live stops.
3. Dcord shows **Signing out…**, then goes back to the QR code.

If it fails, Dcord says why and you stay signed in:

- *Could not reach Discord to sign out. You are still signed in; try again.*
- *Dcord core is not responding. Try again.*

## Signed out by Discord

If you change your password or use "Log out all devices", Discord ends the session. Dcord shows
**Discord closed the session**: quit Dcord, open it again and sign in. If Discord rejects the
saved sign-in, Dcord goes back to the QR code by itself, and the PS5 shows *Signed out. Open
the app to sign in again.*
