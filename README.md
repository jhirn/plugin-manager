# OpenMPC Plugin Manager VST

> **Repo.** This is the Plugin Manager's own repo since 2026-11 (it lived in `tools/plugin_manager_g2` of
> [open-mpc/mpc-vst-plugins](https://github.com/open-mpc/mpc-vst-plugins), whose history is kept here). It builds with that repo's
> wrapper and tools: point `MPC_VST` at a checkout of it (`MPC_VST=../mpc-vst-plugins tests/run.sh`, `vst/build_themes.sh aarch64`).
> CI pins it with `TOOLS_REF` in `.github/workflows/plugin-manager.yml`. Releases up to 1.1.0 are in the old repo.

> **Name.** The plugin is called the **OpenMPC Plugin Manager VST** (it used to be called "G2", which people took for a Gen2-only plugin: it runs on Gen1, Force and Gen2). Until its next release the name it shows on the device, its folder and its files still say "Plugin Manager G2" (`Plugin-Manager-G2-<version>-mpc-<armv7|aarch64>.zip`, catalog id `plugin-manager-g2`); those identifiers stay so installs and updates keep working.

Browse the OpenMPC plugin catalog and **install, update and remove plugins on the MPC itself**, from a plugin that runs inside MPC with its
own touchscreen skin. No computer, no USB stick and no SSH once it is installed. Built **Gen2 first** (MPC Live III and the other 64-bit
models, MPC OS 3.x), with a safety net: if an install fails, the plugin folder and `MPC.settings` are put back as they were and the screen says why.

![The manager's Discover tab on a Live III, light theme](docs/screenshots/manager-discover-light.png)

> **Any plugin, however it was built.** The Plugin Manager is part of Open MPC, the delivery side: it installs, updates and removes catalog plugins on MPC OS 3.9.1 and 3.10.1+, including plugins built with Akai's MPC Plugin SDK. Building a plugin is the SDK's job (or the mpc-vst-plugins wrapper's).

## New in 2.4

- **Closed-source plugins are listed beside the open ones**, from the catalog's separate `catalog-closed.json`. Each carries a
  **CLOSED SOURCE** badge and a meta line that starts "Closed source"; its details page says the code is private and lists what the binary
  asks the system for (network, runs programs, changes the system).
- **INSTALL asks first, every time.** A warning takes every tap until you answer; CANCEL queues nothing. Updating or removing an installed
  one does not ask. The web page asks the same way.
- **A source filter** (All, Open, Closed) next to the type filter.
- Offered only on MPC OS 3.10.1 and later with External Plugin Support on; they install into `VST2 Plugins`. An installed one always shows
  under Installed and Updates.
- **MPC X, X SE and XL:** the screen shown while installing is no longer upside down (checked offline so far).

## New in 2.3

- **Turn External Plugin Support back on from the web page.** When External Plugin Support (or the Enhancements master switch above it) is
  switched off, MPC lists no plugins. The page now says so and offers **Turn on**: APPLY sets the two values back in `MPC.settings` first,
  with MPC stopped, and restarts MPC.
- **Light and dark on the Plugin Manager app's own screens.** SETTINGS > THEME was missing in the app (it shipped one skin); it now has both,
  and the choice is kept across restarts and reboots.
- **Downloads are kept on the internal drive.** Packages used to be fetched and unpacked in RAM, so a big selection could fill it and a retry
  fetched everything again. Zips are now kept in `.openmpcpm-cache` on the internal drive (found again by their checksum, so a retry or a later run
  downloads nothing; older versions and anything over 2 GB are pruned) and each package is unpacked there and removed once installed. Where the
  drive cannot be used (read-only, or exFAT, which loses symlinks and exec bits on unzip), or has no room for a package (a removal above all, which is
  how you make room), it works in RAM as before.
- **A dark theme for the web page.** It follows the browser's preference until you press the Theme button; the choice is then remembered.
- **The always-on web server keeps its queue straight after an apply.** Items an apply has finished no longer stay queued (a second APPLY used to
  repeat them), and the page shows "Last apply: N done" by itself once MPC is back, without a manual refresh.

## New in 2.2

- **New thumbnails without a release.** Plugins added to the catalog after a release used to show their initials until the next one.
  SETTINGS > THUMBNAILS now says how many have pictures waiting; GET (or Get on the web page) and APPLY put them in at the next restart,
  in the plugin and in the Plugin Manager app. Each skin is checked whole first and kept as it was if anything does not match.
- **Works for me from the web page.** An installed plugin's card on the MPC's web page links to the catalog site with the plugin, its
  version and your MPC filled in, and shows how many people report it working (#65).

## New in 2.0

- **Progress on the MPC's own screen.** While MPC is stopped for an apply, the screen shows what is happening ("Installing Model-72 1.0.0", step 2 of 5, a moving bar, "Don't switch the MPC off") instead of going dark, then "Starting MPC". The web page shows the same step.
- **Safe if the power goes.** Each step is written to a journal on the settings drive. If the MPC is switched off mid-update, the next start finishes or undoes that step (the plugin folder in place is kept, or the copy from before goes back) and says once what happened.
- **Big plugins update fast.** A large plugin whose installer stages its new version beside the old one is no longer copied first, which took minutes on an SD card with the screen dark. Sizes are read from the files, not the drive, so exFAT cards with big clusters no longer look ten times fuller.
- **Full drives.** A removal is never refused for lack of room (it is how you make room), the banner says "Drive full" in plain words, and on MPC OS 3.10.1 plugins go to an attached drive when no internal one can take them.
- **Q-Links browse the list.** On the PLUGINS page Q-Link 1 scrolls the cards and Q-Link 2 turns pages, two ticks per step; the selected card is outlined. (The data wheel is not wired up yet.)
- **Smaller fixes.** A held button press counts once; the APPLY press is not lost while the manager is busy; the catalog is fetched again on its own if Wi-Fi was not up yet; the theme you chose survives the manager's own update; INSTALLED lists each plugin once even with its zip in `local-plugins`; 44 new thumbnails.

Many of the reliability fixes come from jacob-sabella, found by running the manager inside real MPC firmware under emulation (see [Credits](#credits)).

## Built on poloq's work

**This manager exists because of [poloq](https://github.com/poloq-instruments)'s
[mpc-vst-manager](https://github.com/poloq-instruments/mpc-vst-manager).** poloq did the groundwork that matters most: the idea of a plugin
manager that lives *inside MPC as a plugin*, the whole working application (catalog browser, the download, checksum and install pipeline, the
detached restart that survives stopping MPC, the skin and layout generation, the baked card screenshots), and every release up to 1.2.0 (1.0.1,
1.1.0 and 1.2.0: the details page, search, filter and sort menus, the restart prompt). This project started as a fork of that code, at
`f01948b` (1.2.0, MIT), with poloq's git history kept; nearly everything you see on screen is poloq's design. What we added is described below.
See [Credits](#credits) for the full list and [NOTICE.md](NOTICE.md) for the licences.

## Why an official OpenMPC version

This is the **official OpenMPC plugin manager**. It draws on everything that came before it (poloq's manager above all, plus the ideas in
Eurikon's tool and the reports from people using it on real devices) and is maintained inside the OpenMPC project, so that it **stays aligned with
the project's development**: the catalog, its release rules and the official ways to install, update and remove plugins. It is built to support
**both Gen1 and Gen2** devices: one plugin, a 32-bit (armv7) build for Gen1 and a 64-bit (aarch64) build for Gen2, released together.

## What it does

**Browse**
- Reads the live catalog (`open-mpc.github.io/catalog.json`, falling back to the old `sd88me.github.io/mpc-vst-plugins/catalog.json`, which serves the same file) over the device's network: tabs **Discover**, **Installed** and
  **Updates** (with a count), a search box with an on-screen keyboard, a filter (All, Instruments, Effects, Addins), a source filter (All, Open, Closed; 2026-12-12) and a sort (Updated, Newest,
  Most downloaded, Name).
- Five plugins per page, each with a thumbnail, its version, a Stable or Beta badge, a *High CPU* warning when the catalog measured one, an *Old
  install* badge, and **Tested: <device>** when someone ran it on that hardware. Tap a card for its details page.
- **Q-Links (2.0):** on the PLUGINS page Q-Link 1 moves the selection over the cards (two ticks per card, across pages) and Q-Link 2 turns
  pages (two ticks per page, the selection to the page's first card).
- Shows only what your device can install: each catalog version lists a zip per architecture, and the manager takes the one for your MPC (`aarch64` on Gen2, `armv7` on Gen1).

**Install, update, remove**
- **INSTALL**, **UPDATE** and **UPDATE ALL** queue changes (an update is offered only when the catalog has a newer version than yours; a newer build you installed by hand is left alone); **REINSTALL** and **REMOVE** are in the card's ⋮ menu. Nothing changes until you press
  **APPLY**, which shows what will happen and where, then restarts MPC once.
- Updates stay where the plugin already lives. New installs go to the first **usable** content location, internal storage first. When more than one
  is usable (the user drive and an SSD or card, say) the restart prompt shows where and has a **CHANGE** button; **the place you confirm is remembered**
  as the default for new installs (it is forgotten for a session only if that drive is not there, and returns when it is). The storage readout at the
  top right then names the drive (`CARD · 12.0 GB ▾`); tap it for an **INSTALL TO** menu of the usable places with their free space (0.2.5).
- Addins (the catalog's `addin` kind) are supported as well as plugins.
- **MPC OS 3.10.1 and later (1.0):** with External Plugin Support on, installs and updates go to `<drive>/VST2 Plugins/` with a `plugin.json`
  (the only folder 3.10.1 lists), the drive menu offers every writable drive (internal, SD card, USB), and plugins installed before
  are offered as one **Move N plugins to VST2 Plugins** item on APPLY (their folders and your files are copied; nothing is deleted).
  With External Plugin Support off it tells you to turn it on. On older firmware nothing changes.
- **Web page (1.0):** while it is on a track, the manager serves `http://<mpc address>:8790/` on the local network (the status
  line shows the address when nothing is queued). The page is the catalog as cards (screenshot, badges, downloads, details; read
  by the browser from the catalog site) with Discover / Installed / Updates, type sections, style filter, sort and search, and
  drives the same queue as the screen: Install, Update, Remove, Move, the INSTALL TO drive, download progress and APPLY. A **Sync**
  button in the page header re-checks the catalog on demand (the manager reads it when it starts; Sync re-reads it without a restart,
  which matters most for the always-on background server below). **Your
  files** uploads ROMs: each file is checked in the browser against the plugin's `user_files` rules and written only into one of
  that plugin's `user_files` folders (under the rule's `save_as` name). MPC creates the plugin more than once; one instance holds
  the port, another takes over when it closes. No password: changes need the page's own `X-PM` header and no foreign `Origin`,
  so another web site open in the same browser cannot drive it, but anyone on the network can open it. Source: `src/web.c`, the
  page `src/web_page.html` (embedded by `vst/gen_web.py`); tests: `ONLY=web tests/run.sh`. The page also lists Locations (MAKE DEFAULT, REGISTER: queued, written by APPLY) and Patches (CHECK; APPLY/UNDO only ask, and the PATCHES page on the MPC screen asks for one tap to confirm, so nobody on the network can change the MPC itself; a patch that restarts MPC runs outside MPC and the manager reports the result when MPC is back).

**External Plugin Support off.** MPC OS 3.10.1+ lists no plugins while External Plugin Support (or the Enhancements master switch above it) is off. The page then
  shows "External Plugin Support is off" with a **Turn on** button: it queues one step that APPLY runs first, with MPC stopped, setting
  `Enhancements.Enabled` and `Enhancements.VST2Support` to 1 in `MPC.settings` (only those two values, line endings kept, nothing added to a
  file that lacks the keys), then MPC starts. It is also what the background server offers when MPC is not listing the Manager itself.
  Tests: `tests/enh.sh` (in the `vst2` section).

**Safe by design**
- Plugins go only to a folder MPC lists in `SynthContentLocations` (MPC draws a plugin's skin only from there). A location must be writable, not
  `noexec` and not a RAM disk; there is no silent fallback. When nothing qualifies, a red banner says so in plain words and `device.txt` lists every
  location with its reason.
- Before MPC is stopped, each package's SHA-256 is checked against the catalog, the zip is inspected (no absolute or `..` paths), and its manifest
  must match the device (architecture, glibc, MPC OS). A package that needs symbolic links is refused on a drive that cannot store them (exFAT).
- **Rollback:** every install, update or removal snapshots the plugin folder and `MPC.settings` first; on failure both are restored. After the
  restart the status line says, for example, *Last apply: 0 done, 1 failed and put back as they were. <name>: <reason>*. A big folder whose
  installer stages its own copy, or a removal with no room for a copy, is not copied; then `MPC.settings` goes back and the message says if the
  folder could not be (2.0).
- **Power cuts (2.0):** the apply keeps a journal on the settings drive; an apply that was cut off is finished or undone at the next start
  (`src/recover.sh`), and the status line says *The last update did not finish* once.
- **Update screen (2.0):** while MPC is stopped, the MPC's own screen shows the step in progress (`src/splash.c`; through Akai's splash on
  Gen2). It lets go of the display before MPC starts.
- It keeps the newest 10 `MPC.settings.bak-*` backups, a small history file of what was installed or removed, and warns when MPC's image cache
  (a RAM disk) is nearly full, because a full cache makes parts of any skin draw black.

**Extras**
- **Device patches that restart MPC (1.3.0):** PATCHES offers APPLY / UNDO for patches like the 16-pad drum layout too. The first tap says
  that MPC restarts (save your project) and what else goes on with it; the second runs the patch outside MPC, and the manager reports the
  result when MPC is back. On Gen2 the 16-pad patch brings Addin Restore with it, so it stays after a reboot. An older version of a patch
  can be updated with APPLY.
- **Always-on background server (1.2.0, opt-in, off by default):** normally the web page is served only while the manager is on a track.
  Turn **Background Server** on in SETTINGS and the same web UI (`http://<mpc address>:8790/`) runs whenever the device is powered on — no
  track, no plugin loaded — so you can browse and install from a phone or laptop any time. It reuses the plugin's own code as a small daemon
  started at boot: on Gen2 (verity root) through a signed MPC device script relaunched outside MPC's cgroup so it survives the boot restart; on
  Gen1/Force through a plain systemd service. Turn it off in SETTINGS to remove the daemon and the boot hook. Nothing is installed unless you ask.
  Use the page's **Sync** button to pick up plugins released since the device booted. Source: `src/daemon.c`, `daemon/`.
- **Light and dark theme** (the THEME pill; applied at the next restart, because MPC keeps skins in memory). Light is the default.
- **Local zips:** put a package zip in `local-plugins/` next to a content location's parent (for example `/nvme/local-plugins/`) and it appears as a
  card marked *by local zip*, with its own SHA-256 shown. Nothing vouches for it, so the usual checks still apply. Works with no network (0.2.3).
  Once that plugin is installed, INSTALLED lists it once, by its catalog card; a newer zip shows under UPDATES (2.0).
- **Register folders MPC does not list:** a plugin folder (with its `plugin-meta.xml`) copied by hand, or dropped from the list, appears in
  *Installed* with a **REGISTER** button that adds its entry to the plugin list.

## How to use it

**Install the manager** (once). Download `Plugin-Manager-G2-<version>-mpc-aarch64.zip` from the
[releases](https://github.com/open-mpc/plugin-manager/releases) (tag `plugin-manager-g2-v<version>`; 1.1.0 and older are in
[open-mpc/mpc-vst-plugins](https://github.com/open-mpc/mpc-vst-plugins/releases)), unzip it, copy the folder to the device and run
the installer as root, naming your Synths folder (`INSTALL.md` in the zip explains how to find it: `/nvme/Synths` on a Live III,
`/storage/Synths` on an MPC One):

```sh
scp -r Plugin-Manager-G2-<version> root@<device-ip>:/tmp/
ssh root@<device-ip> sh /tmp/Plugin-Manager-G2-<version>/install.sh -t '<your Synths folder>'
```

Once it is listed in the catalog it should also install by id (`plugin-manager-g2`) from the installer app and `mpc-store.sh`; that has not been tried yet.

**Use it.**
1. Add **Plugin Manager** (VST, manufacturer *OpenMPC*) to an instrument track. The device needs a network connection for the catalog.
2. Browse or search; tap **INSTALL** on what you want (or **UPDATE**). Queue as many as you like.
3. Press **APPLY**, check the summary, and confirm. Save your project first: MPC restarts.
4. Reopen the manager. The status line reports the result; the new plugin is in the browser.

**Choose where plugins go.** When more than one place can take plugins (the user drive and an SSD or card, say), the restart prompt names the
folder the new ones will go to, with a **CHANGE** button that steps through the usable places. The place you confirm is remembered as the default
for new installs; updates always stay where the plugin already is. You can also pick it before you queue anything: tap the storage readout at the top right
(it shows the drive's name and a ▾ when there is a choice) and choose from **INSTALL TO**.

![The restart prompt on a Force: "Install to: /media/662522/Synths (2 of 2)" with a CHANGE button](docs/screenshots/manager-install-location.png)

**Install a plugin by hand (a zip you downloaded).** For a plugin that is not in the catalog, or a beta you were sent:

1. **Get the right zip.** It must be the plugin's *package* zip, the file published for the plugin (on its catalog page or its GitHub release), not the
   "Source code" zip GitHub offers. A package carries an `install.sh` and an `mpc-plugin.json`, and is built for one CPU: `-mpc-armv7.zip` for a Gen1
   MPC or a Force, `-mpc-aarch64.zip` for a Gen2 (Live III, One G2, Key G2, XL). The manager refuses the wrong one. Keep the file name plain
   (letters, digits, `-`, `_`, `.`): a name with a quote, backslash, backtick or `$` in it is ignored, and so is one that starts with a dot.
2. **Put it in a `local-plugins` folder next to the parent of your Synths folder.** The parent is the drive your plugins live on:

   | Your Synths folder | Put the zip in |
   |---|---|
   | `/nvme/Synths` (Live III) | `/nvme/local-plugins/` |
   | `/sdcard/Synths` (Force, Gen1 MPC) | `/sdcard/local-plugins/` |
   | `/storage/Synths` (MPC One / Key on Gen2) | `/storage/local-plugins/` |
   | `/media/az01-internal/Synths` | `/media/az01-internal/local-plugins/` |

   Create the `local-plugins` folder if it is not there. With SSH: `ssh root@<device-ip> mkdir -p /nvme/local-plugins`, then
   `scp <the zip> root@<device-ip>:/nvme/local-plugins/`. Without SSH, use the USB plugin manager stick instead: it has its own `local-plugins` folder on
   the stick (the **Local** tab), which also works offline. The folders the manager looks in are the ones in `device.txt` (see below) under "usable".
3. **Open the manager** (add *Plugin Manager* to a track). **No network is needed** (from 0.2.3): if the catalog cannot be loaded, the manager says so in
   a small warning, and still lists the zips in `local-plugins`, what is installed and any folder to register. The list is read when the manager opens and on
   **REFRESH**; if you copied the zip while it was open, press **REFRESH** or close and reopen it. In 0.2.2 and earlier a local zip showed up only while
   the catalog loaded. The zip appears as a card marked **local zip**, newest first, named after the file; search for part of the file name if the list is long.
4. **Tap the card, then INSTALL, then APPLY.** Check the summary (it shows where the plugin will go; **CHANGE** steps through the usable places) and
   confirm. Save your project first: MPC restarts once, exactly as for a catalog plugin.
5. **To remove it later,** open the manager, find the same zip's card (or the plugin's own card) under **INSTALLED**, tap it, then **Remove** and **APPLY**. A zip
   of a plugin that is already installed shows as installed (matched by the `id` in its `mpc-plugin.json`); before 0.9.1 it offered INSTALL again and never Remove.

Nothing vouches for a local zip: the card shows the zip's own SHA-256 (the first 16 characters), so compare it with the checksum on the page you downloaded
it from. The other checks still apply: the zip is inspected (no absolute or `..` paths), its manifest must match your device (architecture, glibc, MPC OS),
a package that needs symbolic links is refused on exFAT, and a failed install is rolled back, with `MPC.settings` restored. If the card does not appear,
check the CPU in the zip's name, that the folder is next to a Synths folder listed as usable in `device.txt`, and the file name rules above.

**If something looks wrong**, the manager writes plain-text reports on the device: `/tmp/openmpc-pm/device.txt` (what it found: locations and why each
was accepted or refused, tools, glibc), `manager.log`, and `apply.log` (what the last apply did). Attach `device.txt` to a bug report.

## Requirements and limits

- A Gen1 (armv7: Force, MPC Live, One, X, Key) or Gen2 (aarch64: Live III and the other 64-bit models) MPC on MPC OS 3.x; the installer script needs root shell access once. One release carries both builds.
- Tested on an **MPC Live III (Gen2), MPC OS 3.10.0.49**, and a **Force (Gen1)**. The MPC One Gen2 layout (`/storage/Synths`) is covered by an offline test built from a user's
  own output, not yet run on a One.
- The device needs `systemd-run`, `unzip`, `sha256sum` and libcurl (all present on a stock Live III).
- MPC restarts on APPLY; MPC OS 3.10 has no autorun route (the basic one-prompt stick needs 3.9.1 or earlier), so the first install uses SSH or the installer app's plugin manager stick, which works on 3.10.
- A tap can reach the plugin twice on some screens; the manager ignores the same button twice within 250 ms.

## Building and testing

Point `MPC_VST` at a checkout of [open-mpc/mpc-vst-plugins](https://github.com/open-mpc/mpc-vst-plugins) (wrapper and build tools).

```sh
MPC_VST=../mpc-vst-plugins vst/build_themes.sh aarch64      # plugin + light and dark skins into vst/build/ (armv7 for Gen1)
MPC_VST=../mpc-vst-plugins tests/run.sh                     # the offline suite (about 10 minutes; needs Docker and network)
ONLY=safety MPC_VST=../mpc-vst-plugins tests/run.sh         # one section: devices addins links vst2 pick theme safety arch web
ONLY=devices:2/4 MPC_VST=../mpc-vst-plugins tests/run.sh    # a quarter of the fake devices, as CI runs them
```

CI (`.github/workflows/plugin-manager.yml`) runs every section as its own job in parallel, with `devices` split in four, in about 4 minutes.
A release is started from the Actions tab ("Run workflow", version, dry_run off): it reuses a passed run on the same commit, so start it
after main's own run has finished. Then `tools/pm_release.py` in mpc-vst-plugins does the folder zips, the 3.9.1 stick and the pins.

**Thumbnails** are baked into the skin when a release is built, so a plugin added to the catalog later shows its initials until the next release. A weekly
check (`.github/workflows/thumbs.yml`, `vst/thumbs_check.sh`) regenerates them from the live catalog and, when there are new ones,
pushes a branch and opens a pull request (or an issue with a compare link) for review; it never releases anything. From the release after 2.1.0,
the same weekly run also publishes a **thumbnail pack** on the latest release: SETTINGS > THUMBNAILS shows how many are new, GET queues
it (or Get on the web page), and the next APPLY puts it into both skins while MPC is restarted. Each skin is checked whole before it is
swapped in, and kept as it was otherwise (DESIGN.md 6c). The web page always shows the catalog's live pictures.

`DESIGN.md` has the design and the evidence behind it (what was seen on a device and what is only offline); `docs/NOTES.md` in mpc-vst-plugins has
the dated device findings. Releases are built by `.github/workflows/plugin-manager.yml`.

## Credits

**poloq, the foundation.** [poloq-instruments/mpc-vst-manager](https://github.com/poloq-instruments/mpc-vst-manager) (MIT): the concept and the
whole original application, releases 1.0.1, 1.1.0 and 1.2.0, the card screenshots, the tested install flow on Gen1 hardware. Without it this
project would not exist. The upstream README and testing guide are kept in `docs/UPSTREAM_README.md` and `docs/UPSTREAM_TESTING.md`.

**jacob-sabella:** addin support for the manager (poloq PR #1: the catalog's `addin` kind, installed under `/data/mpc-addins/<id>` and removed with
its own `uninstall.sh`), the offline addin test fixture, the Key 37 test pass, and the Instruments-browser tile and default preset. For 2.0,
reliability fixes found by running the Manager inside real MPC firmware under [QEngine](https://github.com/Peyton-C/QEngine)
([mpc-compat-tests](https://github.com/jacob-sabella/mpc-compat-tests); #49): MPC OS 3.10.1 install locations (no installs to the data
partition on a unit with a content drive, an attached drive when no internal one can take plugins), full drives and removals that are never
refused for want of room, an interrupted update that no longer blocks later ones, the APPLY press kept while the worker is busy, one press per
touch however long it is held, the catalog retried when it cannot be reached, a read-only addins folder refused up front, the theme kept through
the Manager's own update, and the offline tests on a frozen catalog snapshot; and the matching installer and desktop-app fixes in
open-mpc/mpc-vst-plugins#1079.

**Eurikon** ([plugin-manager-usb-for-open-mpc](https://github.com/Eurikon/plugin-manager-usb-for-open-mpc), MIT, Twisted Cable): ideas, not code.
Refusing to install without a listed content location, snapshot-and-restore around an apply, and a history file came from reading that tool.

**FullPace** (credited as *Padbangers*, poloq PRs #7 and #8): their reworked-screen work informed ours as ideas only. No code was copied, because the
PRs state no licence; any future copy waits for their yes.

**Bug reporters** whose issues on poloq's repo shaped the install-location rules: lionel-lints, camerondphillips, Potreba and djru5h; and the MPC
One user whose `mount` and settings output fixed the One's storage layout.

**Skin art:** the plugin thumbnails are screenshots supplied by each plugin's author in the catalog. Text in the skin is set in
[Titillium Web](https://fonts.google.com/specimen/Titillium+Web) (SIL Open Font License, shipped as `tools/html_art/fonts/OFL.txt`).

**OpenMPC / sd88me:** the Gen2 port (aarch64 build, install-location policy, per-architecture zips, rollback, theme, local zips, register,
history, tests), the OpenMPC look, and the catalog this reads.

"MPC" and "Akai" are trademarks of their owners; this project is not affiliated with Akai Professional. Nothing of Akai's firmware, skins or
images, and none of Steinberg's SDK, is in this repository.

## Licence

MIT (see [LICENSE](LICENSE); poloq's copyright notice is kept). Who wrote what, and what still needs permission, is in [NOTICE.md](NOTICE.md).
