# Updating

Dcord updates itself from this project's GitHub releases. It installs only releases signed
with the project's keys.

## Update from inside the app

1. Open **Settings → About → Updates** and press **Check**.
2. When a new version is found, Dcord shows **A new version is available**.
   <kbd>Square</kbd> (**What's new**) shows the release notes. <kbd>Cross</kbd> (**Update**) starts it.
3. It downloads and unpacks in the background. <kbd>Circle</kbd> (**Hide**) lets you keep using the app.
4. At **Restart to finish**, press <kbd>Cross</kbd> (**Restart now**). The app closes; open it again to
   use the new version. The PS5 confirms *Dcord updated to {version}*.

Dcord also checks once when it starts, and offers new versions the same way. **Later** puts
the offer away.

Restarting ends a call or Go Live.

## Which releases you are offered

- On a pre-release (alpha or beta), you are offered newer pre-releases and stable releases.
- On a stable version, you are offered stable releases only.
- Some releases must be installed by hand. The app then says **vX must be installed by
  hand**: install it by FTP as in [Install Dcord](install.md).

## Roll back

**Settings → About → Previous version → Roll back** puts back the version you had before the
last update. The app closes; open it again. Roll back stays available until the next update.

A rolled-back version is not offered again when the app starts, but **Check** offers it.

## If the new version won't open

Nothing rolls back by itself. Copy the `PPSA99072` folder from any release zip over
`/data/homebrew/PPSA99072` by FTP, then open the app.

Update messages and what to do: [Troubleshooting → Updates](../help/troubleshooting.md#updates).
