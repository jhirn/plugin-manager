# OpenMPC Plugin Manager VST: design

Status 2026-10-27. Evidence tags: **device** = seen on hardware (Live III, MPC 3.10.0.49, unless stated), **offline** = read
from source or images, **inference** = my reasoning, not checked. Facts about this repo's own code were read from
`src/manager.c` at `f01948b`; the manager was not run.

## 1. Goal and non-goals

Goal: browse, install, update and remove catalog plugins and addins from the MPC screen, on Gen2 first.
- **Right target, never silent.** Install only where MPC will give the plugin its skin, and say on screen when that is not possible.
- **Gen2 native.** aarch64 build, `/data/Settings`, `/nvme/Synths`, `pluginList-arm-64bit`, a restart that really restarts.
- **Safe.** A failed install leaves `MPC.settings` and the plugin folder as they were.
- **Coexists with poloq's manager** (own uid and id, own work folder), so both can be installed while this one matures.

Non-goals: no root route (that is the stick and the desktop app's job); no edits to `SynthContentLocations` (decided with
the user 2026-10-27: too much risk for a few edge cases); no takeover of MPC's screen.

## 2. What we start from

poloq's manager is one C file (`src/manager.c`, 1658 lines) that builds as a VST2 plugin through `mpc-vst-plugins`'
wrapper. It reads the device on open (`probe_device()`), fetches the catalog, queues installs, writes `apply.sh` and runs it
under `systemd-run` so stopping MPC does not kill it, then restarts MPC. Its test harness (`tests/run.sh`) builds the
file against fake devices (`tests/devices/*.sh`) in a `gcc:12` container.

### 2.1 Open work on poloq's repo (no reply from poloq for weeks) and what we do with it

| # | What | Disposition |
|---|---|---|
| PR #12 (ours) | Gen2: `/nvme`, `/data/Settings`, `pluginList-arm-64bit`, restart on aarch64, aarch64 build target | **Take as is** (5 files, +39/-16; includes `tests/devices/gen2.sh`). Branch `ref/pr12-gen2` |
| #9 | exFAT SD rejected; silent fall back to an unwritable internal path; state file in the wrong place | **Fix in section 5**: gate on writable + exec, not on filesystem name; report the reason; state file beside the settings |
| #10 | only the internal drive is offered | **Fix in section 5**: let the user pick among usable `SynthContentLocations` |
| #6 + PR #7 | catalog capped at 64 entries (`MAXPKG`); live catalog has 111+ | **Take the idea** (growable list, cached view). Author's licence unstated: re-implement or ask (see NOTICE.md) |
| #5 (and closed #4) | a plugin whose zip ships no `mpc-plugin.json` drops out of INSTALLED after an update | **Fix in section 6**: write the manifest from the catalog entry after a successful apply |
| PR #8 | reworked screen: category tabs, scrolling list, info overlay, search, thumbnails (+8658/-1045, 135 files) | **Later (M5)**. Read for ideas; ask FullPace before copying; credit as Padbangers |
| #3 | MPC OS 2.x support | **Out of scope for G2**. Plugins load on 2.x but skins do not draw (docs/OS2_SKINS.md in mpc-vst-plugins) |
| #13 (ours, 2026-10-27) | say on screen when the target is not a content location | **Implemented by design in section 5** |
| #11 (ours) | rebuild against the wrapper's Q-Link/automation fix | **Free**: we build against the current wrapper |

## 3. Gen2 facts the design relies on

- **Settings** at `/data/Settings/<profile>/MPC.settings`; Gen1 has `/media/az01-internal/Settings/...` (device, both).
- **Plugin list key** `pluginList-arm-64bit` on Gen2, `pluginList-arm` on Gen1 (device).
- **Storage on a Live III** (device): `/synths` (nvme0n1p1, exfat, **read-only**), `/nvme` (nvme0n1p2, exfat, **rw**, user drive),
  USB `/media/<label>` (vfat, **noexec** on the unit tested 2026-10-22). The only writable, exec-capable place is `/nvme/Synths`.
  Plugins loaded from there draw their skin once `/nvme/Synths` is a content location.
- **A fresh Gen2 may not list `/nvme/Synths`** (offline: stock data dump of 2026-10-09 lists `/synths/Synths`, `/synths/Expansions`,
  `/usr/share/Akai/Content/Synths` and two removable drives). On such a unit the writable drive is not a content location, so every install lands without a skin. Who added `/nvme/Synths` on the tested unit is unknown.
- **Skin rule** (device, MPC 3.10.0.49): the plugin loads from its `file=` path anywhere; its skin is found only through a listed
  `Synths` folder. A trailing `/` on the entry works, and MPC keeps it on save. Untested: a space in the path, a leaf not
  named `Synths`, a clean-quit rewrite of the file.
- **Restart**: `systemctl stop|start acvs` (or `inmusic-mpc` on Hakai firmware). On 3.10 the unit still runs from the
  3.9.1 rootfs with the 3.10 `MPC` bind-mounted over it (device); the restart is unchanged.
- **Root filesystem is dm-verity read-only on Gen2** (device): nothing outside `/data`, `/nvme`, `/media` can be written. This
  is why the addins folder stays `/data/mpc-addins`.
- **No filtering by filesystem type was found in MPC** (offline, strings only: no `noexec`, `/proc/mounts` or `exfat` strings in
  the four `MPC` binaries). `noexec` still blocks loading a `.so` (kernel behaviour).
- **exFAT has no symlinks or exec bits** (inference): `install.sh` restores exec bits and symlinks from a `MODES` file. A package
  with symlinks may fail on exFAT; the desktop app already refuses such a target for a package that needs links (section 4b). Needs a device test before we promise exFAT for everything.

## 4. Review of Eurikon's installer

Read: README, DEVELOPER_FAQ, CHANGELOG, file list (`src/main.cpp`, `backend.cpp`, `sd_install.cpp`, `manager_update.cpp`,
`startup/hotplug.cpp`, `startup/bootstrap.sh`, `tools/deploy.cpp`). Source files not read line by line yet.

**What it is:** a standalone SDL2 application, not a plugin. It is launched from a USB stick or SD card (autorun on 3.9.1; a
"helper" imported into MPC Documents plus Shift+Menu on 3.10), stops MPC, takes the screen, and returns to MPC after five idle minutes.
Its own tests are on a Live II (Gen1) only; our Live III run of 2026-10-27 found 3.9.1 works and 3.10 does not open (docs/NOTES.md, mpc-vst-plugins).

| Idea | Verdict for G2 | Why |
|---|---|---|
| Runs outside MPC (own screen, own process) | **Not adopted** | Takes over the screen, auto-exits, restarts MPC on return (30 s+ on Gen1), and its launch routes are firmware-specific. A plugin stays in the user's project flow. |
| Writes installs through package scripts with `-y -n -t <target>` and `MPC_SETTINGS` set | **Same as poloq** | Both use the package's own `install.sh`. We keep that contract. |
| Requires a settings file, a writable+exec target **and a registered content location** before it lets you install | **Adopt** | It refuses where poloq falls back silently: exactly the skin problem of section 5. |
| `tools/deploy.cpp`: snapshot payload, registry and settings; verify; restore on failure | **Adopt the idea** | Its own FAQ says the default bundle lacks it and script failure can leave partial changes. We add a settings snapshot + restore around the apply. See 7. |
| `plugin-history.json` (schema 1: id, version, installed flag, timestamp), atomic save (temp, fsync, rename), refuses to overwrite invalid data | **Adopt** | History survives a plugin being removed or a zip losing its manifest (#5). Small and independent of the UI. |
| Per-source `local-plugins/` folder (install a zip you put on the drive) | **Adopt later (M4)** | Offline installs; checksum shown, not trusted. |
| Hotplug watcher for USB/SD | **Skip** | Needed for a launcher on removable media, not for a plugin in MPC. |
| Manager self-update from the screen | **Adopt later (M4)** | poloq's manager updates through the catalog like any plugin; keep that, check the hash. |
| 5 min idle exit, restart on crash | **Skip** | Plugin lifetime is MPC's. |
| Install target fixed to `/sdcard/Expansions` | **Not adopted** | Expansions is Akai's content tree; we use `Synths` folders (section 5). Our skin evidence is for `Synths`. |

## 4b. Review of our desktop installer (`mpc-vst-plugins` `tools/desktop`)

Read: its README (all of it), `backups.go`, `remove.go` heads, and a count of what poloq's `manager.c` has (grep, 2026-10-27).
The desktop app runs on a computer over SSH; the manager runs on the device. Same `install.sh` contract, so the safety work
below transfers. What the desktop app does that poloq's manager does **not** (grep found no trace in `manager.c`):

| Desktop feature | In poloq's manager? | Verdict for G2 |
|---|---|---|
| **Zip inspected before it is accepted**: one top folder, the manifest present, no path that leaves the folder, links that stay inside, at most 2 GB unpacked | No: `unzip -q -o` straight into the work folder, after the sha256 check | **Adopt (M3).** The hash proves the file is the catalog's, not that the catalog's zip is well-formed. Do it on the device before `unzip` runs as root |
| **Refuses a target that cannot store symlinks** when the package needs them (FAT, exFAT, NTFS), and a target without room | Space only (64 MB). No link check | **Adopt (M2).** Matters on Gen2: `/nvme` is exFAT (device). Probe with a real `ln -s` in the target and read the package's `MODES` file; say "this plugin needs a drive that stores links" on screen. Plain plugins are unaffected |
| **glibc and OS compatibility** from the catalog (`os_compat`, `max_glibc`): "will not load" / "may show an empty page"; warns, never blocks | No | **Adopt (M3).** Read the device's glibc once; reuse the catalog fields |
| **`<Synths>/.mpc-store`** records what was installed, shared with `mpc-store.sh update` | No: own `.pluginmgr-installed` | **Adopt (M3).** Keep both files in step so a plugin installed by the desktop app or `mpc-store.sh` shows as INSTALLED in the manager and the other way round |
| **Register every plugin folder** (`sync.sh`): folders copied by hand, or dropped from the list by MPC because a card was out at startup, get registered again; the list is backed up first | No | **Adopt (M4)** as an on-screen "N folders are not in MPC's list: register". Same script, same backup |
| **Removal keeps the user's own files** (manifest `user_data`: ROMs, kits, dumps) and refuses what it cannot identify | Runs the package's `uninstall.sh`; no `user_data` handling | **Adopt (M3).** Delete the folder except `user_data`; unknown folders are listed, not removable |
| **Backup pruning** (`MPC.settings.bak-*`: keep the newest N, never the newest, only files named like that) | No: backups pile up | **Adopt (M4)**, on screen, never while MPC is being stopped |
| **Knows whether a release's installer understands `-n`** (`defer` in the catalog) and says how many restarts it will cost | No | **Adopt (M3).** One restart per batch is a user-visible promise |
| **Embedded copies of `plugin_list.awk` / `sync.sh` with a test that they equal the release copies** | n/a | **Adopt** the test: the manager must not drift from the installers |
| Device patches (`patches.json`), firmware-built stick, SSH setup, reconnect/keepalive, drive picker | n/a | Not for a plugin on the device |

Result: the desktop app is better on **package safety, link-capable targets, compatibility warnings, and tidiness**. Poloq's
manager is better on **being on the device** (no computer). G2 takes both.

## 5. Install-target policy (the core fix; closes #9, #10, #13)

Candidates are the **`SynthContentLocations` entries** read from `MPC.settings`, nothing else.
1. Normalise each entry: strip CR and trailing `/` (MPC accepts the slash, device).
2. A candidate is **usable** when it, or its parent if it does not exist yet, is on a mount that is `rw` and not `noexec` and has
   at least 64 MB free. **No filesystem-name whitelist** (poloq's `bad_fs()` accepts only ext3/ext4/f2fs/btrfs, which is why the
   Gen2 `/nvme` exFAT drive and #9's exFAT card are rejected). Keep the leaf rule (`.../Synths`) until the leaf test is done.
3. Show every candidate with its reason when unusable ("read-only", "noexec", "factory content", "under 64 MB").
4. **Pick**: internal storage first (`/nvme`, `/sdcard`, `/media/az01-internal`, or any location on an internal device: `/dev/nvme*`, `/dev/mmcblk0*`, `/dev/loop*`, which is how an MPC One Gen2's `/storage/Synths` (a loop image on eMMC; `/synths` there is read-only) is told from its SD card and USB sticks; the user's own mount and `SynthContentLocations` output, 2026-10-28, offline test `one-gen2-storage`; the symlink rule below applies, `/storage` being exFAT), then others; the user can change it from the
   screen (closes #10), and the place confirmed on the restart prompt is remembered (`.openmpcpm-target` beside the theme preference; used when that folder is still a usable location, kept when it is not); an existing install of a plugin updates in place.
5. **No usable listed location: stop, do not fall back.** Show "Can't install: none of MPC's content locations is writable"
   with the list and reasons, and write the same to `device.txt`. (poloq falls back to its own folder, an installed plugin's
   folder, or a hard-coded default; none of those is checked against the list, and the note goes only to a log file.)
   An **Advanced** switch for an unlisted folder was considered and **not built** (decision 2026-10-28): it would install plugins MPC draws no skin for, and adding a
   location to `MPC.settings` was already ruled out as too risky for a few edge cases. Instead the banner says what is wrong in plain words ("None of MPC's 3 Synths folders can take a plugin", "MPC lists no Synths folder to install into") and `device.txt` has each location's reason.
6. The state file (`.pluginmgr-installed`) sits next to the settings profile, not under the target, so a read-only or
   removed target cannot break it.

## 6. Catalog and the installed list (closes #6, #5)

- Growable arrays; no `MAXPKG`. Cached filtered view rebuilt on refresh, tab or filter change.
- Choose the zip by device architecture from the catalog's `assets.aarch64` / `assets.armv7`; a Gen2-only plugin
  (`gen2_only`) is hidden or marked on Gen1; a plugin with no build for this device is greyed, never queued. Catalog contract: `mpc-vst-plugins` docs/CATALOG_SPEC.md.
- After a successful apply write `mpc-plugin.json` into the plugin folder from the catalog entry (installed version, catalog
  format), so a zip without one still shows as INSTALLED (#5; the version string must match a catalog release).
- Keep `plugin-history.json` as a second source for "was installed".

## 6b. The catalog browser screen (your idea, 2026-10-27)

Wanted: **thinner rows so more fit on a page, a small thumbnail on each row, and a tap on the thumbnail opens a bigger preview.**
Today (poloq 1.2.0, `f01948b`; read, not run): 3 cards per page (`#define ROWS 3`, 118 px tall in a 1280 x 628 plugin area). **Each card
already carries a baked screenshot** (184 x 92, `images/shots/<id>.png`, 84 ids at this commit), picked by `when=r<N>_shot:<id>`
buttons that `vst/shots.py` writes into `layout.conf` (255 lines = 85 ids x 3 rows) and `src/shots.h`; a tap on it (`r1_open`) opens the
details page with a bigger picture (270 x 135, `d_shot`). A plugin added to the catalog after `shots.py` ran "keeps its initials".
So your idea is mostly a **density** change, not a new feature: more, thinner rows, a smaller thumbnail, and a preview that opens on a tap.

Constraints:
- **A skin cannot load a picture from the network.** Every picture is baked into the plugin (see 6c for swapping during a restart).
- The per-id `when=` buttons make `layout.conf` grow with rows x ids: 5 rows would be about 425 lines for 85 ids. Poloq's PR #8 instead bakes a
  filmstrip (frames stacked down one PNG, 140 x 69 per frame, frame 0 generic, at most 127 plugins; big picture 560 x 275, 44 frames per
  strip because a strip may be at most 12288 px). Pick one after measuring MPC's load time for the layout on the Live III.
- A plugin newer than the build shows initials or the generic frame until the next build or thumbnail pack (6c).

Design:
1. **Row**: thumbnail (about 70x35, scaled from the 140x69 frame or its own smaller frame), name, one line of author · tags, badges,
   one action button. Target 5 rows per page; set the row height from the list area once the offline skin preview shows the text fits.
2. **Preview**: tap the thumbnail, or the info icon, for an overlay: the big picture, description, version/size/CPU, INSTALL/UPDATE/REMOVE, BACK. PR #8 already has such an overlay; reimplement unless FullPace agrees to a copy (NOTICE.md).
3. **Budget**: thumbnails as a filmstrip cost the same per row, but each page now drives more widgets (5 rows x image, text, button). Check MPC's screen-thread cost on the Live III before M5 is called done (docs/BENCH.md in `mpc-vst-plugins` has the method).
**Built 2026-10-28 (offline: engine, 105 params, layout, tests pass; the populated rows not yet seen on a device):** `ROWS 5`, rows 74 px apart and 70 tall (`vst/make_rows.py` writes the row layout and params, so a row is described once), a 112 x 56 thumbnail (the baked 184 x 92 ones scaled down; `vst/shots.py` now makes them at that size, 159 catalog screenshots) with the name and one meta line beside it, the channel/CPU badges on the first line and old-install/tested on the second, version and the update's `from` to the right of them, a 150 x 44 action button. The row's size and info lines are gone (the details view still has them). The tap on the thumbnail or title still opens the details view (the overlay below is that view). **Still to measure:** the screen-thread cost of 5 rows (budget item 3).
4. Do this **after** M2 and M3: it changes no behaviour, and the target policy matters more than the picture.

**Cost found on the Live III (device, 2026-10-28):** every thumbnail button is a component on every row, and each skin load makes MPC write cache files to a RAM disk it never empties (NOTES, same date). With 159 ids x 5 rows one load cost 250 to 830 MB and filled the 3.9 GB volume after about ten loads (black patches in the header); with only the 39 ids that have an aarch64 zip a load adds about 14 MB. `vst/shots.py --gen2` bakes that lean set. **Decision 2026-10-28 (the owner's): one big skin for Gen1 and Gen2**, every catalog screenshot (162 ids, about 19 MB zipped, 3.4k components), because on the Force (Gen1) most plugins would otherwise show initials; the Force's cache RAM disk held 0 files with the manager open. The Live III cost is mitigated, not removed: the manager empties the image cache whenever it restarts MPC itself (`apply.sh`, nothing has the files open then) and warns at 85% full; a reboot is still the only other way to empty it. A filmstrip per row (PR #8's way) would cut it further; not needed yet.

### Free closed-source plugins (2026-12-12; offline: `tests/run.sh` section `closed`, page-renderer and web page screenshots; no device run)
The behaviour and the warning's wording are agreed in mpc-vst-plugins `docs/CLOSED_SOURCE.md`. What is specific to the Manager:
- **Feed.** `catalog-closed.json` is read beside whichever catalog address answered. Missing or unreadable: the open plugins alone.
  An installed plugin whose `mpc-plugin.json` says `"source": "closed"` is marked too (also a zip in `local-plugins`).
- **Hiding.** Not installed and External Plugin Support not on: hidden. With Support switched off, `VST2 Plugins` folders are read for
  closed plugins only, so an installed one stays under Installed and Updates and its update stays in that folder.
- **Warning.** `cwarn` holds the plugin's id while the prompt is open; only `cwarn_go` / `cwarn_cancel` are taken. The web page asks with
  the browser's own dialog and sends `accept=closed`; `/api/queue` refuses a new closed install without it.
- **Screen.** The header made room for the third dropdown: narrower tabs, A-Z, search and the tag / search chip moved left.
  On a card the badge sits where "Old install" does; a closed plugin never shows that one.

## 6c. Thumbnails that are newer than the build

**Done 2026-10-29 (offline; first real run pending):** a weekly check, `.github/workflows/plugin-manager-g2-thumbs.yml` running `vst/thumbs_check.sh`, regenerates the thumbnails from the live catalog, keeps every image already in the repo as it is (the encoder differs between machines) and, when there are new plugins, pushes a branch and opens a PR, or an issue with a compare link because this repo does not let Actions create pull requests. A person merges it and runs the release workflow. The proper fix (a thumbnail pack the catalog serves and the manager installs into its own skin at apply, with generic numbered slots in the layout) is designed above and not built. (loading images "from the network")

**Thumbnail pack, design of 2026-11-30 (the owner asked for a button that brings the latest screenshots without a release).** Replaces the
"generic numbered slots" idea: spare slot buttons would each be a component on every row, and components are what fill the Live III's image
cache (6b). What the skin really depends on is the option *count*: a `when=r1_shot:<id>` button compiles to
`IndexedEnabling/<option index>/<option count>/Parameter <n>` in `TUI.json` (mpc-vst-plugins `tools/shadow_skin.py` `cond`). So:
1. **Fixed capacity (phase 1, in a release).** `r<N>_shot` has "none" + 1023 options and `d_shot` "hidden", "none" + 1023 (`vst/shots.py`
   `CAP`, `src/manager.c` `SHOT_CAP`), the ids first and `slot-<n>` padding after them. The skin still has one button per real thumbnail.
   `shots.py` also writes `vst/openmpc_shots.txt` (the ids in option order) and `build_themes.sh` puts it in every skin folder; the engine
   reads it at start from the skin MPC loaded (the app's daemon: from the skin its page draws), else uses the compiled `SHOTS`. Test:
   `shots` in `tests/drive.c`, run by `ONLY=theme`.
2. **The pack (phase 2, CI).** For the latest release, CI checks out its tag, adds the thumbnails for catalog plugins that are new since
   (as `thumbs_check.sh`, keeping every tracked image), rebuilds only the two skins, and diffs them against the skin folders in the release
   zip. Skin file names are hashes of each look's description, not of the pixels, so an unchanged look keeps its name. The pack is a zip of
   the files that differ by name or sha256 (the new `TUI.json`, `openmpc_page.txt`, `openmpc_shots.txt`, the new images) plus each theme's
   whole manifest (`name sha256` for every file the new skin needs). It is uploaded to the release as `thumbs-pack.zip` and
   `thumbs-pack.json` (version, revision, id count, the zip's sha256), replaced on each weekly run. Nothing is deleted: a file that nothing
   references costs disk space only, not image cache, and an older pack applied on top is still a superset.
3. **REFRESH THUMBNAILS (phase 3, device).** The manager reads `thumbs-pack.json` for its own `PM_VERSION` with the catalog and offers
   the pack (SETTINGS row and web page) when its revision is newer than the skin's `.thumbs-rev`. The press queues a step for the next apply,
   run while MPC is stopped and journalled like the theme swap: for each of `.dark` and `.light`, copy to `.thumbs.new`, unzip that theme's
   files over it, check the manifest with `sha256sum -c`, then swap; the active `Plugin Skins` is copied from the wanted theme. Any failure
   keeps the old skins. A self-update brings a new release's skin, which has those thumbnails baked in anyway.
4. **The app (phase 4, built 2026-11-30, offline).** The app draws from its own copy of the skin (`pm-skin.tar`, unpacked into
   `/run/openmpc-pm-app` by `pm-app-start.sh` at MPC's start). APPLY also keeps the unpacked pack and its revision in `<APP_DIR>/thumbs`
   (swapped in whole) whenever the app is installed, and the engine offers the pack while either target (this plugin's skins, the app's
   store) is behind it (`tp_targets`; the app's own engine has only the store). At MPC's start `pm-app-start.sh` sees a kept revision the
   skin in `/run` lacks, stops the daemon (it reads the id list and page table once), unpacks the tar again, lays `common/` and the
   skin's theme over it, checks the manifest and starts the daemon on it. A pack that does not fit (an older one after the app was updated)
   leaves the packaged skin and is noted in `/run/openmpc-pm-app/thumbs.misfit`, so it is not retried at every start. Test: `ONLY=theme`.

**Built 2026-11-30 (offline, test `ONLY=theme`; not on a device):** phases 1 to 3. `src/manager.c` reads `THUMBS_URL` (the release's
`thumbs-pack.json`) on each refresh (`tp_load`) and offers it while its `rev` is above the skin's `.thumbs-rev`; SETTINGS row THUMBNAILS
(`set_thumbs_txt`, `set_thumbs_btn`, `thumbs_can`; the six SETTINGS rows are now 72 px tall, 78 apart) and the web page's `/api/thumbs?on=`
queue it; `prepare` downloads the zip by its sha256, checks it like a package zip and unpacks it to `WORK/thumbs` before MPC stops; `apply.sh`
does the per-folder copy, overlay, `sha256sum -c` and swap, journalled as `thumbs` with the folder as its act (`recover.sh` puts back a
folder cut off between the renames); a failure writes `thumbs|fail|...` and keeps every folder. CI: the `pack` job in
`.github/workflows/thumbs.yml` (not yet run). Only plugins new since the release get a picture: changed screenshots of existing ones are
not picked up, as in `thumbs_check.sh` (the encoder differs between machines). The first release with the fixed capacity has no pack until the job runs once after it.

**Device run 2026-11-30 (Live III, MPC OS 3.10.1, aarch64; Force, armv7; both with 2.1.0's other files):** a build of this branch with
the pack URLs pointed at `file:///tmp/pmtest/` (the release URL needs a release with the capacity). The 1024-option skin draws the cards'
and the details' thumbnails as before (307 ids), and the image cache took about 250 MB on one load, as before. A real pack (the 52 catalog
plugins with screenshots newer than the build, 1004 files, 14.4 MB) was offered as "52 NEW", queued by GET and applied by APPLY. On the device,
BusyBox `unzip` and `sha256sum -c` checked it, and the 3 skin folders were updated in 8 s (Live III, NVMe) and 79 s (Force, SD card). After
the restart, the new plugins showed their screenshots on cards and in the details, older ones kept theirs (the ids moved), and SETTINGS read
UP TO DATE. After that run: shared files go in `common/` once (14.4 to 13.3 MB: the thumbnail buttons differ by theme), and `shots.py`
keeps the existing id order and appends new ids, so the detail images (`sh_mode_0_<n>.png`, numbered by option) are not renumbered
(80 of them changed per theme in that run).

Costs: thumbnails show after the restart an apply does; the Live III image cache grows with real thumbnails only, as it does with
releases; the first pack after a release carries the whole `TUI.json` (about 12 MB, about 140 KB compressed). Not yet tested on a device: a skin
built with 1024-option shot parameters, and a swapped `TUI.json` with new ids (the image swap alone was verified on 2026-10-27, below).

A skin cannot fetch an image, and **MPC keeps skins in memory: re-inserting a plugin does not reload a changed skin, only an MPC
restart does** (device, verified 2026-10-04, `mpc-vst-plugins` SKILL.md step 5). So a downloaded picture cannot appear while the
manager is open. There is no way to push pixels either (README Limitations: only pre-drawn images and filmstrips).

What can work (all inference until tested):
1. **Baked strip + generic frame** (section 6b): no network; entries newer than the build show frame 0. First release.
2. **Thumbnail pack published with the catalog.** CI builds the filmstrip and an ids list (frame order) next to `catalog.json`; the
   manager downloads both, checks their sha256, and swaps the strip into its own skin folder **inside the apply, while MPC is stopped**,
   so the new thumbnails show after the restart the apply already does. No plugin rebuild per catalog entry.
3. **Safety**: swap with `x.new` then `mv`; keep the old strip for rollback (section 7); refuse a strip taller than 12288 px (stock sliders misbehave over it) or any image over 16384 px (`PORTING.md`); the ids list must match the frame count, else keep the baked strip.

**Device result 2026-10-27 (Live III, MPC 3.10.0.49):** with MPC stopped, a skin's 78 x 9984 filmstrip was replaced by a colour-swapped copy; after
the restart the knob drew with the new colours (the user's eye), then the original went back by hash. So swapping an image during a restart
works (mpc-vst-plugins docs/NOTES.md, same date). Not yet tested: the largest strip MPC accepts on Gen2, a swap with the plugin open, Gen1.

## 6d. Look and theme (your request, 2026-10-28)

Look: follow the catalog site (`mpc-vst-plugins` `tools/catalog_site/site.css`): warm light grey page `#e9e7e2`, panels `#f7f6f3`, text `#1b1c1f`,
red `#d63a30`, amber `#e0a100`. The dark theme stays as poloq drew it (`#0c0c0d` page), which is also the default.

Switch: **a theme setting that takes effect at the next restart.** An MPC skin is static pictures plus a layout, and a live switch would
double every picture and conditional widget. Instead the plugin folder ships both skins as `Plugin Skins.dark` and `Plugin Skins.light`,
and the manager copies the chosen one over `Plugin Skins` during the restart an apply already does (staged as `.new`, then `mv`). Device-verified
precedent: a replaced skin image shows after a restart (mpc-vst-plugins docs/NOTES.md, 2026-10-27).

Built so far (offline, 2026-10-28): `vst/make_light.py` makes the light skin from the dark one by a colour map by role (the dark skin is unchanged);
built in a scratch copy, rendered with `tools/studio.py preview`, and the restart prompt and header compare well side by side.
Screenshots stay as they are, as does the text over their baked dark corner chip (`*_kindtxt`).

Built (offline, 2026-10-28): the switch and everything behind it. A THEME pill in the header (`theme_btn`, live text `DARK` / `LIGHT  after restart`)
toggles the wanted theme, saved in `<settings base>/.openmpcpm-theme`; a pending theme counts as one queued change, so APPLY, the restart prompt (`Theme: light`)
and the restart flow carry it, and a theme-only apply is just the swap plus a restart. `apply.sh` stops MPC, then stages `Plugin Skins.<theme>` as `.skin.new`
and swaps it over `Plugin Skins` (the old one goes last). The theme in place is read from the file `.theme` inside the skin folder, so a self-update (which brings
the packaged dark skin) shows the pending change again instead of lying. The control is hidden unless both `Plugin Skins.dark` and `.light` are in the plugin
folder. `vst/build_themes.sh` builds both and lays them out; tests: fake plugin folder (`PM_OWN`), `theme` mode in `tests/drive.c`, and `run.sh` runs the generated
`apply.sh` and checks the swap.

Colours reviewed (offline, 2026-10-28, `studio.py preview` dark vs light): cards, the detail panel, INSTALL / UPDATE / queued / disabled buttons, the
"Old install" badge, the progress bar and the restart prompt read well; the "tested" badge border was too pale in light and is fixed in the map (`2f5e46` -> `5fae88`;
rebuild to see it). The live text could not be judged (the preview shows placeholders), only its colours. Logo: the four-square mark is poloq's, so the header and
the browser tile now use the catalog site's brand instead: a red dot with its soft halo and the letter-spaced wordmark (`OPEN MPC - PLUGIN MANAGER G2`).

Device finding (Live III, MPC 3.10.0, 2026-10-28): the manager opened, found `/nvme/Synths` (problem: none), showed 128 plugins and 11 updates with 3 cards per page, and the
THEME pill **flickered**: one tap sent `set theme_btn=1` twice (trace in the manager's log, no release in between), so the theme flipped and flipped back. Fixed: a second
press within 700 ms is ignored. Default is now **light** (no saved choice and the packaged `Plugin Skins` is the light skin; `build_themes.sh` lays it out so).

Not done / not verified: (1) live text colours on device; (2) **a device run**: whether MPC is happy with the extra `.theme` file and the `Plugin Skins.light/.dark` siblings, and that the swapped skin
shows after the restart (the swap itself is the 2026-10-27 device result, for one image); (3) **release packaging**: check that `release.py` ships the two extra
folders; (4) size: each skin is 7.8 MB, so the package grows by about 16 MB.

## 7. Apply and rollback

1. Queue on screen; **APPLY** asks, then writes `apply.sh` (poloq behaviour, kept).
2. `systemd-run` (or the cgroup-v2 fallback) detaches from MPC, stops MPC, **snapshots** `MPC.settings` and each touched plugin folder to a work folder on the same drive.
3. Runs each package's `install.sh -y -n -t <target>` or `uninstall.sh`, checks the exit status and that the plugin-list entry exists (`file=` and `uid`).
4. On any failure: restore the settings and the folders, mark the item failed with the log tail on screen, start MPC.
5. On success: refresh the manifest and history, start MPC.

Since 2.0.0 (roadmap items 1 to 3 and #49; the update screen tried on a Live III, the rest offline and emulator only):
- **Snapshots.** Sized by what the files hold (`ls -lR`), not by `du`: on an exFAT card with big clusters the Manager's 70 MB read as 932 MB. A folder of 48 MB or less (`PM_SNAP_KB`; up to 192 MB when MPC's freed memory has room for twice it) is copied to RAM. A removal too big for that, or with no room in RAM, gets no copy and is never refused for it: removing is how a user makes room on a full drive. If it fails, the folder stays as the uninstaller left it, `MPC.settings` goes back and the message does not claim it was put back. A bigger install is not copied when its installer stages the new folder beside the old one and swaps it in at the end (every `install.sh` since 2026-09-29, told by `STAGE=` in it); the old folder stays in place until that swap, and if such an install fails after it the files in place are kept and `MPC.settings` is put back. Only an older installer gets a copy on the drive: made as `.pm-safe-<id>.part/<folder>` and renamed to `.pm-safe-<id>` when whole, so a `.pm-safe-<id>` is always complete. `heal()` in `apply.sh` puts a whole one back and drops a `.part` (also `.pm-snap-<id>` copies from 1.3.7 and older).
- **Journal.** `apply.sh` writes `<base>/.openmpcpm-journal` on the settings drive (not `/tmp`, which a reboot empties): its own pid, then `begin`/`end` per step (tab-separated). It is deleted before MPC starts. `src/recover.sh` (embedded as `src/recover_sh.h`, `vst/gen_recover.py`) finishes or undoes a step that began and never ended. A whole `.pm-safe-<id>` copy is put back; otherwise a folder in place is kept as it is, and a missing one is put back from the safety copy, the installer's `.<folder>.old` or the failed folder; leftovers are removed; a cut-off skin swap is put back. It only renames and deletes, so it is safe with MPC running. The Manager runs it at start, and `apply.sh` runs it first. It does nothing while the `apply.sh` that wrote the journal still runs (the background server refreshes during an apply). What it did shows once: `The last update did not finish. <name>: interrupted ...`.
- **Progress.** `apply.sh` writes `/tmp/openmpc-pm/progress` (step, of, act, id, version) before each step. While a journal exists, `/api/state` carries it as `apply` and the web page shows the step.
- **Update screen.** `src/splash.c` (`openmpc-pm-splash`, static, in the `bgserver/` and `bgserver-gen1/` payloads; `vst/build_splash.sh`) draws that progress on the MPC's own display while MPC is stopped. `apply.sh` runs a copy in `/tmp/openmpc-pm` (a self-update replaces the plugin folder) with `/tmp/openmpc-pm/names` (id, name) once MPC is stopped, and stops it, plus `az0x-splashctl drop-display`, before it starts MPC. MPC fails to start ("Failed to initialise display") while anything else holds the display, so:
  - Where Akai's `az0x-splash` runs (Gen2 MPC OS 3.x: `/usr/bin/az0x-splashctl`, `/run/az0x-splash-control`), each frame is a 1280x800 landscape PNG shown with `az0x-splashctl show-image --drop`: Akai's splash turns it for the panel and lets go of the display at once, so nothing is held between frames. The default `--keep` blocks MPC until `drop-display` (Live III, 2026-11-21).
  - Elsewhere it takes DRM master itself (or gives up at once), sets the panel's mode with one dumb buffer and draws portrait panels turned 90 degrees as force-shadow does, or 270 where the device tree says the panel is mounted the other way: its rotation is 90 on the MPC X, X SE and XL and 270 on every other model (`inmusic,panel-rotation` on Gen1, the panel node's `rotation` on Gen2; read from the MPC OS 3.10.0 update images, 2026-12-12). Before that the update screen was upside down on an X and an XL (user report); the fix is checked offline only. `PM_SPLASH_ROT` overrides. The `az0x-splash` route needs no turning from us: its binary handles both mountings through the DRM "panel orientation" property.
  - Either way it exits when MPC runs (an older installer can start it), when `apply.sh` dies, when the progress file goes and after an hour. `--ppm OUT[.png]` renders one frame offline (tests/run.sh `splash`).
  - Verified on the Live III (3.10.1) by hand: frames, the pulse at about 80 ms a frame, and MPC starting straight after `--drop` frames. The direct-display path still needs a device without `az0x-splash`.

The restart path must not be compiled out on aarch64 (poloq's `#ifdef __arm__` turned the apply into a dry run: PR #12 fixes it; keep a test that fails if the aarch64 build takes the dry-run branch).

## 8. Testing

Offline, in the existing harness plus new fake devices (each built from a real `MPC.settings` layout, CRLF included):

| Fake device | Case |
|---|---|
| `gen2` (from PR #12) | Live III 3.9.1: no `/sdcard`, `/data/Settings`, `/nvme` exFAT rw |
| `gen2-310` | `/nvme/Synths` **not** listed; listed read-only `/synths/Synths`; USB noexec. Expect "Can't install", no fallback |
| `gen2-nvme-listed` | `/nvme/Synths/` with a trailing slash, CRLF. Expect target `/nvme/Synths` |
| `exfat-sd` (#9) | exFAT card rw+exec listed; internal path unwritable. Expect the card |
| `two-targets` (#10) | two usable locations; pick changes the target |
| `catalog-111` (#6) | fixture with 120 entries; all shown |
| `no-manifest-zip` (#5) | zip without `mpc-plugin.json`; still INSTALLED after update |
| `apply-fails` | package script exits 1 mid-way; settings and folder restored |
| `aarch64-restart` | aarch64 build must call `systemctl`, not the dry run |

Real device, Live III on 3.9.1 and 3.10 (the unit is the user's live setup: ask before every restart, back up first):
adapt `docs/UPSTREAM_TESTING.md`, plus: unlisted target shows the banner; a listed one draws the skin; a failed install rolls back.

## 9. Plan

| Step | Content | Exit test |
|---|---|---|
| M0 | Baseline: run `tests/run.sh` on poloq's code as is | **2026-10-27 (offline): the fake devices and the addin flow pass; the wrapper host test did not.** It failed two checks on poloq's unmodified `f01948b` against today's wrapper (`tick 1 steps one option` and the parameter-0 toggle), and `run.sh` hid that (a pipe). **Fixed in M1** (below). Needs network, Docker `gcc:12` and the `mpc-vst-plugins` checkout next to this folder |
| M1 | Merge PR #12; rename (id, uid, work folder); build aarch64; clean host test | **done 2026-10-27 (offline).** aarch64 build OK; `tests/run.sh` exits 1 when the host test fails (`pipefail`); with the `mpc-vst-plugins` change (branch `host-test-live-params`: `"live": true` params, option tests skip parameter 0) the host test passes and `run.sh` exits 0. Until that change is merged, run with `MPC_VST` pointing at a checkout that has it |
| M2 | Section 5 target policy + fake devices | **M2a done 2026-10-27 (offline):** no filesystem whitelist (rw + not noexec + not tmpfs/ramfs/squashfs/erofs/iso9660/cramfs); no fallback, only usable `SynthContentLocations` entries (problem "No install location", every location and its reason in `device.txt`); `tests/devices/*.expect` are checked, new fake devices `gen2-310-unlisted`, `gen2-nvme-slash` (CRLF + trailing slash), `exfat-sd` (#9), `volatile-location`; a fake `/tmp/pm-mounts` (test builds only) stands in for `/proc/mounts`. **M2b-1 done 2026-10-27 (offline):** a package whose `MODES` lists a symlink is refused, before MPC is stopped, when the target cannot store links (`Linky: needs a drive that stores symbolic links, and <target> does not. Nothing on the MPC was changed.`); test fixture `Linky` + `PM_NOLINKS` hook. **M2b-2 done 2026-10-28 (offline: engine, layout, and an offline skin render of the prompt with `studio.py preview`; not seen on a device):** the restart prompt shows `Install to: <place>  (1 of 2)` and a CHANGE button when more than one usable location exists; CHANGE re-prepares (downloads are cached) and reopens the prompt; fake device `two-targets`, `pick` test. **M3 part 1 done 2026-10-28 (offline, tests `safety`, `arch`; not run on a device):** the zip is inspected before it is unpacked (no absolute or `..` names, no backslashes, under 600 MB unpacked; on devices these checks only ran from 0.2.5, since BusyBox `unzip` has no `-Z`: docs/NOTES.md 2026-10-31), its manifest `arch` must match the device (refused before MPC stops, so the three wrong-arch updates of 2026-10-28 now say why on screen), each install/update/remove runs inside `item` in `apply.sh`, which snapshots the plugin folder and `MPC.settings`, restores both on a non-zero exit, and writes `id|ok|` or `id|fail|<last line>` to `/tmp/openmpc-pm/result`; after the restart the manager shows `Last apply: N done, M failed and put back as they were. <name>: <reason>` once; the catalog picks the zip by `assets.aarch64`/`assets.armv7` (device: acid-303, commander, tr-mpc queued correctly). **M3 part 2 done 2026-10-28 (offline, test `safety`):** a package that needs a newer glibc than the device (`max_glibc` in its manifest) or lists only another MPC OS (`os_compat`) is refused before MPC stops; the device's glibc is read at run time (`device.txt` has it) and MPC OS 2.x/3.x is *inferred* from it (below 2.39 reads as 2.x), because neither `/etc/os-release` (the Yocto base, 5.0.17) nor `MPC.settings` (stale, 3.9.1.2 on a 3.10 device) gives the MPC OS version (device, read 2026-10-28). **M3 part 3 done 2026-10-28 (offline, test `safety`):** the rollback copy of a plugin folder over 48 MB (`PM_SNAP_KB`) goes to a hidden `.pm-snap-<id>` beside it on its own drive after a free-space check (a copy in RAM could exhaust it), is removed on success, and an old one left by an interrupted update stops that plugin's next update; declared `user_data` is already kept by the package's own `uninstall.sh` (read from tools/release/uninstall.sh, not run). **M3 part 4 done 2026-10-28 (offline, test `safety`):** MPC starts once per apply: after each item `apply.sh` stops an MPC that an older installer without `-n` started again, and starts it at the end. Tests: `ONLY=<section> tests/run.sh` runs one section in about 25 s; the full run is about 9 minutes (it was about 25 until a quietly failing install step, which waited out a 120 s timeout on every device, was fixed on 2026-10-28). **M3 still to do:** `.mpc-store` sharing only (`user_data` is kept by the package's own uninstaller, and MPC now starts once per apply). **M2 finished 2026-10-28 (offline):** the red banner and the status line say what is wrong in plain words (device tests `no-synths-location.banner`, `volatile-location.banner`), and the Advanced switch for an unlisted folder was decided against (section 5); only device runs remain |
| M3 | Section 6 (catalog size, manifest), section 7 (rollback), and the 4b items marked M3 (zip inspection, glibc notes, `.mpc-store`, `user_data`, `-n` count) | `catalog-111`, `no-manifest-zip`, `apply-fails` pass |
| M4 | History file, local zips, self-update, register orphan folders, backup pruning (4b) | offline pass. **Done 2026-10-28 (offline, test `safety`):** `plugin-history.json` beside the state file (one line per plugin: id, version, installed, time; atomic; a file that is not ours is left alone; its version is a second source for an install the state file lacks); backup pruning (after a successful apply with MPC running, keep the newest 10 `MPC.settings.bak-*`, touch nothing else; automatic rather than a screen button, so it also runs for backups other installers made). **Local zips done 2026-10-28 (offline, test `safety`):** `<parent of a usable content location>/local-plugins/<name>.zip` becomes a card ("by local zip", its own sha256 on the card; nothing checks it against the catalog) and installs by the same steps as a catalog package. **Register orphan folders built 2026-10-28 (offline, test `safety`; not yet run on a device):** a folder in a usable content location with a `plugin-meta.xml` whose `file=` exists but whose file and uid no entry has is a card in INSTALLED ("not in MPC's list"); REGISTER queues it, and `apply.sh` adds the entry with the installer's own `plugin_list.awk` (embedded in `src/plugin_list_awk.h`, `vst/gen_awk.py`) inside `item`, which snapshots `MPC.settings` first. The Live III had no orphan (device: every folder in `/nvme/Synths` had an entry; both USB sticks are `noexec` vfat and not content locations), so a test folder was made there on 2026-10-28. **Still to do:** self-update |
| M5 | Screen rework: thin rows, thumbnails, preview (section 6b; ask FullPace before copying PR #8) | device run |
| Device | Live III 3.9.1, then 3.10; Gen1 (Force) regression | table in docs/ with dates |

## 10. Open questions and risks

- **Does `systemd-run` detach work on Gen2 3.10?** poloq's code has an "untested" cgroup fallback; only Gen1 was run. Device test needed before M3 is called done.
- **Leaf name**: must the location end in `Synths`? Untested on a device.
- **How is the manager itself installed on Gen2 3.10?** There is no autorun route; use `mpc-vst-plugins`' desktop app (its plugin manager stick opened on a stock 3.10 Live III, 2026-10-29, through the helper imported once into MPC Documents).
- **Licence of PR #7/#8 code**: ask before copying (NOTICE.md).
- **Name**: "MPC" is Akai's mark; the project already uses it descriptively. Keep "OpenMPC" wording off logos and the plugin's skin art.
- **exFAT and symlinks** (section 3): test a package that ships a symlink on `/nvme`.
- **Catalog id**: poloq's manager is catalog id `plugin-manager`; this one needs its own id and uid, and a catalog entry only after a device pass.

## 11. Bottom tabs: LOCATIONS, PATCHES, SETTINGS (your idea, 2026-11-07)

Status: design only, on `local/post-launch`. Nothing here is built. Keep MPC OS 3.10.1 details out of public branches until Akai publishes.

### Goal
Today the whole manager is one skin tab (`[tab PLUGINS]` in `vst/layout.conf`), so storage, drive choice, theme and device state are squeezed
into the header and the restart prompt. MPC draws one bottom tab per `[tab X]` of the layout (the DX7's VOICE, CARTS, ALGO ...). Add tabs, all
touch-driven like the existing page, to give those things room and to add features.

### Tabs
| Tab | Content |
|---|---|
| **BROWSE** (today's PLUGINS, renamed) | Unchanged: Discover / Installed / Updates, search, filter, sort, queue, APPLY. **The status line and the drive readout stay here.** Locations behind the readout opens the LOCATIONS tab's content as before (the INSTALL TO menu stays). |
| **LOCATIONS** | One card per listed content location and usable drive (see below). |
| **PATCHES** | Device patches from `catalog/patches.json` (docs/PATCHES.md). Add-ins stay in BROWSE's kind filter (the catalog already lists them). |
| **SETTINGS** | Theme (off the header), catalog mirror, channel, web page on/off, auto-check, pinned versions. |

Left out on purpose: a per-plugin compatibility page (the cards keep their badges), Files/ROMs (next phase), About.

### LOCATIONS
Data the manager already has (`probe_device`, `device.txt`): `loc[]`, `usable[]`, `uname[]`, `vdrv[]`. New: a `statvfs` per location, the
filesystem name and mount flags from `/proc/mounts`, a count and size of plugin folders, and the image-cache fill.
Per card: name, mount point, filesystem, total / used / free (bar), writable, exec, listed in `SynthContentLocations`, plugins on it
(count, size; tap for the list), verdict in words with the reason (same strings as the red banner), and the default marker.
Actions: **Make default** (the remembered install-to place), **Register with MPC** (add a writable exec drive to `SynthContentLocations`
through the same settings backup and rollback as an install), **Move plugins here** (3.10.1 VST2 Plugins migration, existing code), **Rescan**.
Footer: image-cache RAM-disk fill and the `MPC.settings` path with its backup count.
Register edits `MPC.settings`, so it is queued and applied with APPLY like everything else; nothing changes on a tap.

### PATCHES
Cards from `patches.json`: title, summary, author, licence, what it `modifies`, the `backup` path, `restarts_mpc`, `reversible`.
Per patch the device's state comes from the script's own `status` (`state=stock|patched|old-patch|unsupported`), not from the manager.
A patch whose `supports.mpc_md5` / `arch` does not match this device is greyed out with the reason and has no button.
Stages follow docs/PATCHES.md: (a) list + compatibility, (b) read-only `status`, (c) Apply / Undo. **(c) is gated on one real-device
apply, which the owner offered on their own unit (2026-11-07).**
Apply flow (stage c): tap APPLY PATCH, a summary (modifies, backup, restarts MPC), the typed confirmation replaced by a two-step on-screen
confirm like the restart prompt, then the manager runs the script **detached from MPC** (as installs already do via systemd-run / the
detached restart), because the script stops MPC and the manager lives inside it. Output goes to `manager.log`; after the restart the status
line reports the result, and UNDO is the same call with `uninstall`. One patch at a time, never part of the plugin queue or UPDATE ALL.
The script is downloaded and its sha256 checked **before** MPC is stopped; a patch pinned to this repo is also compared with `patch_check.py` rules.
**Built (2026-11-15, offline only):** a patch with `restarts_mpc` now gets APPLY / UNDO too (before, it had no button, though the pill said CAN APPLY:
a Discord report on the 16-pad patch). The first tap shows on the status line what the second does ("stops MPC and starts it again: save your
project first. Changes ..."), and the window for the second tap is 12 s instead of 6. The checked script goes to `<work>/patch-run.sh`, started
with `systemd-run` like `apply.sh`: `install|uninstall --confirmed` with a clean environment and a 300 s watchdog, then `status`, written to
`<work>/patch-result`; on the device it also starts `acvs` if the script left MPC stopped. The manager MPC loads next reports it once (claimed by
rename, like the apply result) and shows its card. Full output: `<work>/patch-<id>.log`. Test: `prestart` in `tests/drive.c` (`ONLY=pick`).
T6 on a device, 2026-11-15 (Live III, MPC OS 3.10.1, manager 1.3.0): APPLY of the 16-pad patch (detached restart, result shown after), reboot with Addin Restore 1.2.0 (one automatic restart, patch active) and UNDO by SSH passed; three bugs found and fixed (see HANDOFF 0c). The on-screen UNDO was repeated with the fixed script on 2026-11-16 (device) and passed, as did APPLY with the Addin Restore companion.
**`also_installs` (2026-11-15, offline only):** a patch can name patches that go on with it on one CPU (catalog key, docs/PATCHES.md in
mpc-vst-plugins). The first tap names them ("Also installs "MPC Add-Ins patch for 3.10" (keeps it after a reboot)"; titles are cut at
their first colon, since the status line holds 160 characters). On the second tap, before anything restarts, each is checked and
installed or updated (`install --confirmed`, they never restart MPC); if one fails, the main patch is not run and the status line says
why. UNDO leaves them. Used by the 16-pad patch on Gen2: Addin Restore 1.2.0 runs its `reapply` at every MPC start, so the patch survives
a reboot. `old-patch` (an older version of a patch) now offers APPLY, which updates it in place. The web card says what APPLY also
installs. Tests: `prestart` (companion updated first), `pcompfail` (it fails: no restart, nothing else changed), `webpatch` (`also`).

### SETTINGS
Persisted in the manager's work folder next to the theme file; every key has a default, a missing file changes nothing.

### Build notes
- Tabs: add `[tab LOCATIONS]` etc. to `layout.conf`; per-tab state is computed in `manager.c` like the existing parameters. Append new
  parameters to the end of `params.json` (and `params.lock`) so saved projects keep their mapping; check `params.lock` rules first.
- Shared state: locations and patches are read once per refresh by the worker thread; pages only display copies.
- Screen cost: each tab adds widgets. Bench on the Live III (`docs/BENCH.md`) before a release; the BROWSE page must not get slower.
- The web page (port 8790) gets the same pages later; the device screen is the first target.

### Milestones
| Step | Content | Exit test |
|---|---|---|
| T1 | Rename `PLUGINS` to BROWSE if MPC allows it without breaking saved projects; add an empty LOCATIONS tab | offline skin render; opens on the Live III |
| T2 | LOCATIONS read-only (cards, bars, verdicts, cache fill) | offline fake devices (`tests/devices`); Live III + Force |
| T3 | LOCATIONS actions (default, register, move, rescan) | fake-device tests incl. rollback; one real Register |
| T4 | SETTINGS | persists across a restart |
| T5 | PATCHES list + status (stages a, b) | offline; Live III shows `stock` for drum-pad |
| T6 | PATCHES apply / undo (stage c) | one apply and one undo on the owner's device, MPC restart agreed first |

## Q-Link browsing in 2.0.0; data wheel later (#11)
Built: `wsel` (whole number 0-1023, `nudge_pct` 10 so a wheel click is one step) is the highlighted card's position in the visible list; it rolls over the
pages, clamps to the list, and is ignored while the details, the keyboard, a dropdown, a card menu, the restart prompt or a prepare/restart owns the
input (`wheel_ok`). `wsel_open` (a trigger) opens the highlighted plugin's details like a tap on its card. The highlighted card is the card selection (the tile's
red outline, `card<r>_on`, polled every 10 ms; a frame drawn as a `when=` picture sat under the cards and never showed, Live III 2026-11-22; `hl1`..`hl5` stay as parameters); a touch on a card or thumbnail sets `wsel` too, the page buttons move it with the page, and a new tab/filter/sort clears it. The
parameters are appended after the old ones (`params.lock`); `hl*` are named outside the `r<N>_` pattern so `make_rows.py` leaves them alone.
On the PLUGINS page Q-Link 1 scrolls the cards (`wsel`, counted in half cards so two ticks move one card: one per tick felt touchy on a Live III) and Q-Link 2 the pages (`qpage`, two ticks per page; the selection goes to the page's first card). The skin numbers the first column for the Force's grid (slots 13, 9, 5, 1), so it is bound symmetrically (`wsel,qpage,qpage,wsel`): knob 1 is cards and knob 2 pages whichever end MPC counts from. Device (Live III, 2026-11-22, input trace): the Q-Links reach `wsel` one step per tick both ways and the selection follows. **The data wheel does not work yet:** MPC gives the wheel only to a control that was touched, and the 8x8 invisible `wheel` control cannot be; with the other controls not taking focus (`vst/skin_wheel.py`, kept so the wheel's push cannot press the last-touched button) it reaches nothing. Next: let the card itself carry `wsel` (Data handle) with its tap on a second handle, so tapping a card hands the wheel to the list. With no cards listed `wsel` keeps the value it was set to (an ordinary parameter, which the wrapper's host test needs). The wheel parameters are not automatable. Offline test: `wheel` (in `ONLY=regress`).
**Skin side (built, not seen on a device):** layout line `wheel ... key=wsel press=wsel_open` is a new kind in mpc-vst-plugins' `tools/shadow_skin.py` (branch `wheel-focus-11`): an 8 x 8 invisible control with hardware focus, `Data` = `wsel` (the wheel edits it), `Press` = `wsel_open`, and `Enter Pressed` -> `Toggle Switch` on `Press`. The Manager's skin builds with it (`TUI.json` checked); it needs that generator change merged first.
**Needs a device:** that MPC really gives the wheel focus to it at start, and sends the push.
Unknowns to check on a Live II/III: initial focus, touch/wheel switching, that the host nudges from the value `get_param("wsel")` returns,
and that a wheel turn is not also delivered twice. Second feature, not started: pressing the focused screenshot in the details opens a larger image.
Future (not started): filtering by the catalog's existing tags, for example hiding plugins that need the user's own files/ROMs (`requires_user_files`).

## The Manager in an MPC mode slot (2026-11-22, Live III device-tested; branch claude/pm-mode-page)
The Mode Slot addin (mpc-vst-plugins `tools/mpc_patch/modeslot`) turns MPC's unused mode 0x2090 into an "Open MPC" MENU
tile whose page an outside process draws: it shows `/run/openmpc-page/frame.png` and sends touches on
`/run/openmpc-page/input.sock` (`enter`, `size W H`, `down/drag/up X Y`, `leave`). On a Live III the page is the whole
screen, 1280×800. The background daemon serves that page (`src/page.c`, started by `page_start` in `src/daemon.c`;
`PM_PAGE=0` turns it off), so the Manager opens from MENU without loading the plugin.
- **What it draws.** The skin itself, as MPC would: `vst/gen_page.py` compiles every tab of the built skin and
  `params.json` into `openmpc_page.txt` (in each `Plugin Skins*` folder, made by `vst/build_themes.sh`), and the page
  draws its images, buttons and live value text from the daemon's engine. Text is Titillium Web (OFL), shipped in
  `bgserver/`; labels fit their box as a JUCE Label's do. Taps set parameters as MPC does (momentary "1" then "0",
  options by index).
- **The taller page.** The skin is 1280×628. With 62 px or more to spare (690 px and up) the page draws its own tab
  bar along the bottom (with less, only the first tab, PLUGINS, can be shown) (MPC's six 213 px slots), and the rest of the height goes to PLUGINS: one more card row per 84 px
  (copies of the last row on `r6_`/`card6_` parameters; the daemon's own engine instance is told `rows=6`, the plugin's
  stays at 5), the rest shared between the rows, the footer moved to the bottom, full-page pictures cut at the footer.
- **Offline check.** `tests/page_test.c` renders it: `PAGE_H=800 page_test <skin dir> <font dir> out.png [key=value ...]
  [tap=X,Y] [tab=N]`.
- **Still to do.** Pages that open from a card (the details) and the keyboard are drawn as the skin has them but
  are untested in the slot; the Q-Links and the data wheel do nothing there.

## The Plugin Manager app (an addin; 2026-11-23, device-tested on the Live III including a reboot)
The whole Manager without the plugin, for people who want it as a MENU mode rather than a track plugin: one addin,
`Plugin-Manager-App-<version>-mpc-aarch64.zip` (`modeslot/package_app.sh`, id `pm-app`, about 12 MB). It holds the mode slot
(`modeslot.so`), its own copy of the daemon (engine, web page on :8790, the slot's page), the skin as one tar, the fonts and
`pm-app-start.sh`.
- **Start.** MPC loads the addin at its start; the shim then runs `pm-app-start.sh` (detached). The script unpacks the skin
  into `/run/openmpc-pm-app` (once per boot, or after an update) and starts the daemon in the background-server unit
  (`openmpc-pm-daemon`). No device script, no signing.
- **One daemon.** The plugin's background server uses the same unit, port and work folder. The app wins: its script stops
  another daemon in the unit, the plugin (2.1.0 and later) does not heal or install its own while `/data/mpc-addins/pm-app`
  is there, and SETTINGS says the app runs the server. An older plugin with its server on would put its own daemon back when
  loaded.
- **Reboots.** Like every addin on MPC OS 3.10, it needs Addin Restore to load again after a reboot. The catalog can't yet
  make an addin install a patch (`also_installs` is between patches; addin `depends` names plugins and addins), so INSTALL.md
  says so. To do: let an addin's catalog entry install a patch first (engine + catalog), then list the app with Addin
  Restore as a dependency.
- **Catalog.** Listed in the add-in section as an alternative to the plugin; it conflicts with the Mode Slot addin (the same
  slot), which stays for other apps that want to draw the page.
- **Limits.** MPC OS 3.10.1 and 3.11.0 on Gen2, Gen1 MPC and Force (the shim has one firmware profile per build, found offline: modeslot/README.md);
  other builds are refused; on 3.11 and later the app then adds a launcher (below), on older ones it has no tile and its web page still works. One skin (light), so no theme switch.
- **Full screen on MPC OS 3.11.** 3.11 has an official way to a MENU tile, launchers, which needs no address profile. The app uses it on
  3.11 and later builds the mode slot has no profile for; where the slot is installed (3.10.1, 3.11.0) there is no launcher, so MENU has
  one tile. `modeslot.so` tells `pm-app-start.sh` which it is (`OMM_SLOT=installed` or `refused`), and the script adds the launcher or
  removes a leftover one at each start of MPC. Launchers are a beta enhancement: the user turns on Preferences > Enhancements > Enable
  Enhancements (VST2 plugins need that too). A launcher gets no screen while MPC runs and cannot ask before it starts, so the tile is
  named "Plugin Manager (save first)": pressing it stops MPC, which does not save. `pm-screen.sh` runs `openmpc-pm-splash --page`
  (`src/screen.c`) in the unit `openmpc-pm-screen`, whose ExecStopPost starts MPC again however it ends, a crash included. It speaks the
  mode slot page's protocol, so the daemon is the same on both. APPLY stops that unit first and starts MPC itself. The launcher stays
  over a reboot without Addin Restore; the web page comes back with the first press. Checked in the emulator (3.11.0, Gen1 and Gen2)
  and on a Key 37 (Gen1, 3.11.0); on Gen2 hardware `az0x-splash` has to let go of the display first, which is not tried yet.
- **Gen1 and Force.** The same app for 32-bit ARM (`package_app.sh ... armv7`): the 32-bit shim, the armv7 daemon and splash. The
  app runs in its own unit (`openmpc-pm-app`) and stops the plugin's server (`openmpc-pm-daemon`, a persistent unit on Gen1 and
  Force); the daemon exits by itself when its binary is removed (the uninstaller) or replaced (an update). Tested under qemu and in
  the compat emulator; not on a device yet.
