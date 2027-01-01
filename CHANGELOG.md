# OmniOS changelog

## 2026.5

Release notes for the 2026.5 line (version.txt stays at 2026.5).

### App Store

- The App Store fetches its catalog from the repository:
  `store/apps.json` on `raw.githubusercontent.com` (configured by
  `/etc/omnios-store.conf`). There is no separate store folder or catalog
  baked into the image.
- The catalog lists every app with its icon, category, publisher, version and
  download URL. Packages are `store/<id>.omni` in the same repository, so the
  App Store downloads only the app the user chooses.
- CI builds on `dev` and publishes `store/apps.json` plus the `store/*.omni`
  packages back to the repository (with `[skip ci]`); release artifacts no
  longer carry a store folder.
- Multi-language `.omni` packages: a `SRC` chunk plus a `language` manifest
  field. `omx run` dispatches to `python3`, `ruby`, `perl` or `/bin/sh`, and
  `omx build --lang`/`--language` (or the `.py`/`.rb`/`.pl`/`.sh` extension)
  selects the language.
- App Store debug log: every catalog fetch, HTTP/wget result, catalog size,
  JSON parse result, download and install is appended to
  `~/.omnios-store.log` (or `/tmp/omnios-store/debug.log`). Press `D` in the
  App Store to open the log, scroll it, and see the exact URL, exit status,
  file size and body preview when loading or installing fails.

### Reset

- Settings > Reset is a factory reset: **reset means delete disk**. After
  choosing a disk, the user must type `ERASE` and confirm. The installer then
  erases that disk and reinstalls OmniOS from the live image
  (`omnios-install --auto --reboot <disk>`).
- The live installation medium is never offered as a reset target, and the
  confirmation makes it clear that all files and any other operating system
  on the disk are permanently erased.

### Installer and File Manager

- The installer is a modern Windows 11-style Setup flow (disk pick, explicit
  erase warning, install progress, result).
- The File Manager is Explorer-style with a navigation pane, ribbon-style
  commands and path bar.

### Build and packaging

- The App Store catalog and packages are committed to the repository, not
  produced as release artifacts, so a rebuilt image can fetch them without a
  release upload.
- `tools/make-store.py` generates the JSON catalog (including base64 icons)
  and copies the `.omni` packages into `store/`.
- `tools/make-rootfs.py` points `/etc/omnios-store.conf` at the repository's
  `dev/store` folder.

