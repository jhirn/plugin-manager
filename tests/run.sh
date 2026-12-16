#!/usr/bin/env bash
# Offline tests in the gcc:12 Docker image, which runs on a network with no route out: the catalog the fake devices browse is tests/catalog-snapshot.json
# (a frozen extract of the live one; tests/snapshot_catalog.py refreshes it) and every download is a local stand-in (tests/fixture.py).
#   ONLY=<section> tests/run.sh   one section (ONLY=devices:2/4: a quarter of the fake devices, as CI runs them) (devices addins links regress vst2 pick closed theme safety arch web splash) in a minute or two; no ONLY: everything (about 9 minutes)
#   tests/run.sh            the wrapper host test, each fake device in tests/devices/, then the addin flow against
#                           an offline fixture (tests/fixture.py: three addin packages and a file:// catalog)
# A fake device is a shell script that builds the device's files inside the container: MPC.settings (the real format,
# trimmed), plugin folders, a stub systemctl. FS_ANY=1 lets the container's overlay filesystem count as internal storage.
# Add one for your model (copy its MPC.settings layout from the device.txt the plugin writes) and send it with your PR.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
MV="${MPC_VST:-$here/../..}"
python3 "$MV/tools/gen_vst.py" "$here/vst/vst.json" --params-h >/dev/null
MPC_VST="$MV" python3 "$here/tests/fixture.py"
python3 "$here/vst/skin_taps.py" --selftest   # the skin edit that makes a trigger answer a touch once
python3 "$here/vst/skin_wheel.py" --selftest   # the skin edit that keeps the data wheel on the card list
# an internal network: the container has an address (the web page tests read it) and no route out
NET=pm-tests-offline
docker network inspect $NET >/dev/null 2>&1 || docker network create --internal $NET >/dev/null
docker run --rm --network $NET -e ONLY -e TRACE -e DEV -v "$here":/p -v "$MV":/mv:ro -w /p gcc:12 bash -c '
set -eo pipefail; [ -z "$TRACE" ] || set -x
SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"
want() { [ -z "$ONLY" ] || [ "${ONLY%%:*}" = "$1" ]; }   # ONLY=devices:2/4 runs every 4th fake device from the 2nd (CI shards)   # ONLY=safety: just that section (devices, addins, links, pick, theme, safety, arch, web, splash)
export PM_TAPMS=40   # the double-tap window, short (FS_ANY builds only)
export PM_GLIBC=2.39   # a Gen2 / MPC OS 3.x glibc: the container has 2.36, which reads as OS 2.x and refused the live catalog packages (a 120 s wait per device)
LIVE="-DCATALOG_URL=\"file:///p/vst/build/tests/catalog-live.json\" -DCATALOG_URL_FALLBACK=\"\" -DPATCHES_URL=\"file:///p/vst/build/tests/patches-live.json\" -DPATCHES_URL_FALLBACK=\"\""   # "the catalog": the snapshot
gcc $SAN $LIVE -std=gnu11 -w -Ivst/build src/manager.c /mv/tools/host_test.c /mv/wrapper/vst2_wrap.c -lpthread -ldl -lm -o /tmp/host_test
if want devices; then
(cd /tmp && ./host_test | tail -n 1)
gcc $SAN -DFS_ANY=1 $LIVE -std=gnu11 -w src/manager.c tests/drive.c -lpthread -ldl -o /tmp/drive
SHARD=; case "$ONLY" in devices:*/*) SHARD="${ONLY#devices:}";; esac
n=0
for dev in tests/devices/${DEV:-*}.sh; do
  n=$((n + 1))
  [ -z "$SHARD" ] || [ $(( (n - 1) % ${SHARD#*/} + 1 )) = "${SHARD%/*}" ] || continue
  echo "== $dev"
  # each device starts from a clean filesystem
  rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
  echo "   $(date +%T)"
  sh "$dev"
  mkdir -p /tmp/openmpc-pm /tmp/zipcache; cp /tmp/zipcache/*.zip /tmp/openmpc-pm/ 2>/dev/null || true   # the catalog zip downloaded once, not once per device
  /tmp/drive > /tmp/drive.out && grep -E "location|target|problem" /tmp/openmpc-pm/device.txt
  # a device that can install must get the first catalog plugin to "ready" (apply_state 3): a scenario that quietly timed out hid a broken install path for weeks
  if grep -q "^problem: none" "${dev%.sh}.expect"; then grep -q "apply_state 3" /tmp/drive.out || { echo "FAIL $dev: the install never reached ready"; grep "status(" /tmp/drive.out | tail -n 2; exit 1; }; fi
  # tests/devices/<name>.locs: text the LOCATIONS tab must show (one fixed string per line; "loc1: vis=1" ...)
  [ ! -f "${dev%.sh}.locs" ] || while IFS= read -r l; do grep -qF -- "$l" /tmp/drive.out || { echo "FAIL $dev: LOCATIONS lacks: $l"; grep "^loc" /tmp/drive.out; exit 1; }; done < "${dev%.sh}.locs"
  # tests/devices/<name>.banner: the red banner a device with a problem must show (plain words)
  [ ! -f "${dev%.sh}.banner" ] || grep -qF -- "$(cat "${dev%.sh}.banner")" /tmp/drive.out || { echo "FAIL $dev: banner is not: $(cat "${dev%.sh}.banner")"; grep banner /tmp/drive.out | head -n 2; exit 1; }
  cp -n /tmp/openmpc-pm/*.zip /tmp/zipcache/ 2>/dev/null || true
  # tests/devices/<name>.expect: lines that must be in device.txt (a test fails without them)
  exp="${dev%.sh}.expect"
  [ -f "$exp" ] || { echo "MISSING $exp: every fake device says what it must resolve to"; exit 1; }
  while IFS= read -r line; do
    grep -qxF -- "$line" /tmp/openmpc-pm/device.txt || { echo "FAIL $dev: device.txt lacks: $line"; exit 1; }
  done < "$exp"
  absent="${dev%.sh}.absent"   # lines that must NOT be in device.txt (e.g. a second path to the same folder)
  if [ -f "$absent" ]; then while IFS= read -r line; do
    ! grep -qxF -- "$line" /tmp/openmpc-pm/device.txt || { echo "FAIL $dev: device.txt has: $line"; exit 1; }
  done < "$absent"; fi
done
fi # devices
if want addins; then
echo "== addins (offline fixture)"
fi # addins-head
gcc $SAN -DFS_ANY=1 -DCATALOG_URL=\"file:///p/vst/build/tests/catalog.json\" -DPATCHES_URL=\"file:///p/vst/build/tests/patches.json\" -DTHUMBS_URL=\"file:///p/vst/build/tests/thumbs-pack.json\" -DTHUMBS_ZIP_URL=\"file:///p/vst/build/tests/thumbs-pack.zip\" -std=gnu11 -w src/manager.c tests/drive.c -lpthread -ldl -o /tmp/drive_addins
if want addins; then
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh && sh tests/addins.sh && /tmp/drive_addins addins
grep -E "^addin" /tmp/openmpc-pm/device.txt
echo "-- apply.sh:"; grep -E "^(sh|echo)" /tmp/openmpc-pm/apply.sh
grep -q "/install.sh'"'"' -y -n -t '"'"'/data/mpc-addins/beta-addin'"'"'" /tmp/openmpc-pm/apply.sh
grep -q "/data/mpc-addins/alpha-addin/uninstall.sh'"'"' -y -n -t '"'"'/data/mpc-addins/alpha-addin'"'"'" /tmp/openmpc-pm/apply.sh
! grep -q gamma /tmp/openmpc-pm/apply.sh
# a Gen2 MPC: installing an addin installs Addin Restore first (and still installs the addin when that fails)
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts /tmp/fx-restore-marker /tmp/fx-restore-fail; mkdir -p /media
sh tests/devices/mpc-one.sh && sh tests/addins.sh && PM_ARCH=aarch64 /tmp/drive_addins addins > /tmp/addins-a64.out
[ -e /tmp/fx-restore-marker ] || { echo "FAIL: Addin Restore was not installed with the addin"; exit 1; }
grep -q "beta-addin" /tmp/openmpc-pm/apply.sh || { echo "FAIL: the addin install is missing from apply.sh"; exit 1; }
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts /tmp/fx-restore-marker; mkdir -p /media; : > /tmp/fx-restore-fail
sh tests/devices/mpc-one.sh && sh tests/addins.sh && PM_ARCH=aarch64 /tmp/drive_addins addins > /tmp/addins-a64f.out
[ ! -e /tmp/fx-restore-marker ] || { echo "FAIL: a failing Addin Restore left a marker"; exit 1; }
grep -q "beta-addin" /tmp/openmpc-pm/apply.sh || { echo "FAIL: the addin was not installed after Addin Restore failed"; exit 1; }
rm -f /tmp/fx-restore-fail
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh && sh tests/addins.sh && /tmp/drive_addins addins > /tmp/addins-x86.out
[ ! -e /tmp/fx-restore-marker ] || { echo "FAIL: Addin Restore installed on a CPU it is not for"; exit 1; }
# an addin zip put in local-plugins installs as an addin, into /data/mpc-addins/<its id>: it was treated as a plugin and its
# installer refused the VST2 Plugins path (a Live III, local zip of the Plugin Manager app)
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh && sh tests/addins.sh
LD=$(dirname "$(find /media -type d -name Synths 2>/dev/null | head -n 1)")/local-plugins
mkdir -p "$LD"; cp /p/vst/build/tests/Delta-addin-1.0.0-mpc-armv7.zip "$LD/Local-delta.zip"
/tmp/drive_addins one Local-delta 3 > /tmp/addins-local.out
grep -q "apply_state 3" /tmp/addins-local.out || { cat /tmp/addins-local.out /tmp/openmpc-pm/manager.log; exit 1; }
grep -q "/install.sh'"'"' -y -n -t '"'"'/data/mpc-addins/delta-addin'"'"'" /tmp/openmpc-pm/apply.sh || { cat /tmp/openmpc-pm/apply.sh; echo "FAIL: a local addin zip is not installed as an addin"; exit 1; }
ADDIN_INSTALL_TEST=1 sh /tmp/openmpc-pm/apply.sh   # test mode: the container is not an ARM device, and has no systemd
grep -q "^local-delta-addin|ok|install" /tmp/openmpc-pm/result || { cat /tmp/openmpc-pm/result /tmp/openmpc-pm/apply.log; exit 1; }
[ -f /data/mpc-addins/delta-addin/addin.manifest ] || { echo "FAIL: the local addin is not in /data/mpc-addins/delta-addin"; exit 1; }
rm -rf "$LD"
echo "addins OK (Addin Restore: installed on aarch64, skipped elsewhere, a failure does not stop the addin)"
fi # addins
if want links; then
echo "== links (offline fixture): a package that needs a symbolic link"
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh
PM_NOLINKS=1 /tmp/drive_addins links > /tmp/links-no.out
grep -F "Linky: needs a drive that stores symbolic links, and /media/az01-internal/Synths does not. Nothing on the MPC was changed." /tmp/links-no.out
grep -q "apply_state 4" /tmp/links-no.out
[ ! -f /tmp/openmpc-pm/apply.sh ] || { echo "FAIL: apply.sh written for a refused package"; exit 1; }
rm -rf /tmp/openmpc-pm; /tmp/drive_addins links > /tmp/links-yes.out
! grep -q "symbolic links" /tmp/links-yes.out
grep -q "apply_state 3" /tmp/links-yes.out
grep -q "/linky.*install.sh\|Linky-1.0.0/install.sh" /tmp/openmpc-pm/apply.sh
# the download cache (#72): the zip is kept on the internal drive by its sha, the package unpacked there, and a second run fetches nothing
Z=$(ls /media/az01-internal/.openmpcpm-cache/linky-*.zip) && [ -d /media/az01-internal/.openmpcpm-cache/pkg/linky ] || { echo "FAIL #72: no cached zip / unpacked package"; ls -R /media/az01-internal/.openmpcpm-cache; exit 1; }
grep -qF "/media/az01-internal/.openmpcpm-cache/pkg/linky" /tmp/openmpc-pm/apply.sh
M1=$(stat -c %Y%N "$Z"); sleep 1; rm -rf /tmp/openmpc-pm; /tmp/drive_addins links > /tmp/links-again.out; grep -q "apply_state 3" /tmp/links-again.out
[ "$M1" = "$(stat -c %Y%N "$Z")" ] || { echo "FAIL #72: the cached zip was fetched again"; exit 1; }
PM_NOLINKS=1 /tmp/drive_addins links > /dev/null 2>&1 || true
echo "links OK"
fi # links
if want regress; then
echo "== regress (offline fixture): #17 a drive with a space, #10 a JSON-escaped folder name, #22 two entries with one uid"
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh
# #17: a local zip on a drive whose name has a space: the file:// address is percent-encoded, so the download works
mkdir -p "/media/MY CARD/Synths" "/media/MY CARD/local-plugins"
sed -i "s|<Location>/media/CARD/Synths</Location>|<Location>/media/MY CARD/Synths</Location>|" /media/az01-internal/Settings/MPC/MPC.settings
cp /p/vst/build/tests/Linky-1.0.0-mpc-armv7.zip "/media/MY CARD/local-plugins/Spacey-1.0.0.zip"
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Spacey-1.0.0 1 > /tmp/reg-space.out
grep -q "apply_state 3" /tmp/reg-space.out || { cat /tmp/reg-space.out; echo "FAIL #17: a local zip on a drive with a space did not reach ready"; exit 1; }
# #10: the manifest folder "πToniC" is the folder πToniC (the apply step checks and backs up that folder)
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one PiToniC > /tmp/reg-pi.out
grep -q "apply_state 3" /tmp/reg-pi.out || { cat /tmp/reg-pi.out; exit 1; }
grep -qF "πToniC" /tmp/openmpc-pm/apply.sh && ! grep -qF "u03c0" /tmp/openmpc-pm/apply.sh || { grep -n "ToniC\|u03c0" /tmp/openmpc-pm/apply.sh; echo "FAIL #10: the folder name was not decoded"; exit 1; }
# #22: Twin B is installed (its manifest id says so) with the uid that only Twin A lists in the catalog: Twin A must stay not installed
sh tests/devices/mpc-one.sh
T="/media/az01-internal/Synths/acme - VST - Twin B"; mkdir -p "$T"; : > "$T/twin.so"
echo "{\"schema\":1,\"id\":\"twin-b\",\"version\":\"1.0.0\"}" > "$T/mpc-plugin.json"
sed -i "s|</KNOWNPLUGINS>\r\$|<PLUGIN name=\"Twin B\" descriptiveName=\"Twin B\" format=\"VST\" category=\"Fx\" manufacturer=\"acme\" version=\"1.0\" file=\"$T/twin.so\" uid=\"54574e31\" isInstrument=\"0\"/></KNOWNPLUGINS>\r|" /media/az01-internal/Settings/MPC/MPC.settings
grep -q 54574e31 /media/az01-internal/Settings/MPC/MPC.settings || { echo "FAIL: test setup"; exit 1; }
rm -rf /tmp/openmpc-pm; /tmp/drive_addins twin > /tmp/reg-twin.out
grep -q "card 1: TB .*state=3 inst=1" /tmp/reg-twin.out || { cat /tmp/reg-twin.out; echo "FAIL #22: Twin B is not listed as installed"; exit 1; }
grep -q "card 2: -" /tmp/reg-twin.out || { cat /tmp/reg-twin.out; echo "FAIL #22: Twin A counted as installed through the shared uid"; exit 1; }
# #5: an addin on an MPC with no writable /data says so, not "has no install location" (which is about the Synths folders)
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media; sh tests/devices/mpc-one.sh
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one "Beta addin" 3 > /tmp/reg-noaddin.out || true
grep -qF "this MPC has no writable /data/mpc-addins for addins" /tmp/reg-noaddin.out || { cat /tmp/reg-noaddin.out; echo "FAIL #5: the addin message"; exit 1; }
! grep -q "has no install location" /tmp/reg-noaddin.out || { echo "FAIL #5: the misleading message"; exit 1; }
# #11: the data wheel moves a highlight over the cards across pages, its press opens the details, and an open view or menu keeps the input
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media; sh tests/devices/mpc-one.sh && sh tests/addins.sh
rm -rf /tmp/openmpc-pm; /tmp/drive_addins wheel > /tmp/reg-wheel.out
for l in "start: hl=00000 wsel=0 page=1 / 3" "wsel 4: hl=00100 wsel=4" "wsel 5: hl=00100 wsel=5" "wsel 14: hl=00100 wsel=14 page=2 / 3" \
         "wsel 9999: wsel=27 page=3 / 3" "wsel -3: hl=10000 wsel=0 page=1 / 3" "page_next: hl=00010 wsel=16 page=2 / 3" \
         "qpage 0: hl=10000 wsel=0 page=1 / 3" "qpage 1: hl=10000 wsel=0 page=1 / 3" "qpage 4: hl=10000 wsel=20 page=3 / 3 qpage=4" \
         "press: view=1 hl=00000" "in details: wsel=2" "back: view=0 hl=01000" "touch r4: hl=00010 wsel=6" "menu open: wsel=6" "kind changed: hl=00000"; do
  grep -qxF -- "$l" /tmp/reg-wheel.out || { cat /tmp/reg-wheel.out; echo "FAIL #11: lacks: $l"; exit 1; }
done
echo "regress OK"
fi # regress
if want vst2; then
echo "== vst2 (offline fixture): MPC OS 3.10.1, VST2 Support on: move the old installs, install into VST2 Plugins with a plugin.json"
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/gen2-3101-vst2.sh
# copied by hand into VST2 Plugins (no MPC.settings entry): counts as installed, read from its plugin.json
H="/nvme/VST2 Plugins/acme - VST - Handcopy"; mkdir -p "$H"; echo so > "$H/hc-arm64.so"; echo so > "$H/hc-arm32.so"
printf '"'"'{"name": "Handcopy", "uid": "0x48616e64", "file32": "hc-arm32.so", "file64": "hc-arm64.so"}'"'"' > "$H/plugin.json"
K="/nvme/VST2 Plugins/acme - VST - Sdkish"; mkdir -p "$K/VST"; echo so > "$K/VST/sdk-arm64.so"; echo so > "$K/VST/sdk-arm32.so"
printf '"'"'{"name": "Sdkish", "uid": "SdKi", "format": "vst2", "file32": "VST/sdk-arm32.so", "file64": "VST/sdk-arm64.so"}'"'"' > "$K/plugin.json"
# #89: a plugin.json written by a tool that escapes non-ASCII (the name is "\u03c0MorpH"): the plugin is named "πMorpH", not the escape text
P="/nvme/VST2 Plugins/acme - VST - πMorpH"; mkdir -p "$P"; echo so > "$P/pimorph-arm64.so"
printf '"'"'{\n  "name": "\\u03c0MorpH",\n  "uid": "0x50694d48",\n  "file32": "pimorph-arm64.so",\n  "file64": "pimorph-arm64.so"\n}\n'"'"' > "$P/plugin.json"
# the same, where the binary file name itself has the character and plugin.json escapes it: the file is found, so the plugin is listed
F="/nvme/VST2 Plugins/acme - VST - Pifile"; mkdir -p "$F"; echo so > "$F/πFile.so"
printf '"'"'{"name": "Pifile", "uid": "0x50694649", "file32": "\\u03c0File.so", "file64": "\\u03c0File.so"}'"'"' > "$F/plugin.json"
/tmp/drive_addins links > /tmp/vst2.out
grep -qE "^plugin: Handcopy uid=48616e64 file=/nvme/VST2 Plugins/acme - VST - Handcopy/hc-arm(32|64).so$" /tmp/openmpc-pm/device.txt || { grep "^plugin:" /tmp/openmpc-pm/device.txt; exit 1; }
grep -qE "^plugin: πMorpH uid=50694d48 file=/nvme/VST2 Plugins/acme - VST - πMorpH/pimorph-arm64.so$" /tmp/openmpc-pm/device.txt || { grep "^plugin:" /tmp/openmpc-pm/device.txt; echo "FAIL #89: the escaped name was not decoded"; exit 1; }
grep -qE "^plugin: Pifile uid=50694649 file=/nvme/VST2 Plugins/acme - VST - Pifile/πFile.so$" /tmp/openmpc-pm/device.txt || { grep "^plugin:" /tmp/openmpc-pm/device.txt; echo "FAIL #89: an escaped binary name was not decoded"; exit 1; }
! grep -q "^plugin: .*Newbie" /tmp/openmpc-pm/device.txt   # a plugin.json naming no binary is not counted
# the Akai SDK layout (Acid 3, Crate Digger 2): the binary in VST/, plugin.json naming VST/<so>: listed with that file
grep -qE "^plugin: Sdkish uid=SdKi file=/nvme/VST2 Plugins/acme - VST - Sdkish/VST/sdk-arm(32|64).so$" /tmp/openmpc-pm/device.txt || { grep "^plugin:" /tmp/openmpc-pm/device.txt; exit 1; }
grep -q "apply_state 3" /tmp/vst2.out
grep -qF "APPLY copies your 1 installed plugin there" /tmp/vst2.out
A=/tmp/openmpc-pm/apply.sh
grep -qF "echo '"'"'-- move to VST2 Plugins'"'"'" $A
[ "$(grep -n "move to VST2" $A | cut -d: -f1)" -lt "$(grep -nE "^(if )?item " $A | head -n 1 | cut -d: -f1)" ]   # the move runs before any install
grep -qF -- "-t '"'"'/nvme/VST2 Plugins'"'"'" $A
grep -qF -- "--json '"'"'/nvme/VST2 Plugins/" $A
grep -B2 -- "--json '"'"'/nvme/VST2 Plugins/" $A | grep -q "^if item "   # plugin.json only after a successful install (#46)
# #46: a plugin.json whose binary is in the folder (a universal zip: -arm32/-arm64 names) is kept; one naming a missing binary is never written
U="/nvme/VST2 Plugins/acme - VST - Uni"; mkdir -p "$U"; : > "$U/uni-arm64.so"
printf '"'"'{"name": "Uni", "uid": "0x556e6931", "file32": "uni-arm32.so", "file64": "uni-arm64.so"}\n'"'"' > "$U/plugin.json"; cp "$U/plugin.json" /tmp/uni.json
printf '"'"'<PLUGIN name="Uni" manufacturer="acme" file="%%payload-path%%/acme - VST - Uni/uni.so" uid="556e6931" isInstrument="1" numInputs="0" numOutputs="2"/>\n'"'"' > "$U/plugin-meta.xml"
ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --json "$U" | grep -qF "kept $U/plugin.json"; cmp -s "$U/plugin.json" /tmp/uni.json
rm -f "$U/uni-arm64.so"; ! ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --json "$U" 2>/tmp/uni.err; grep -qF "binary uni.so is not in the folder" /tmp/uni.err; cmp -s "$U/plugin.json" /tmp/uni.json
rm -rf "$U"
# run the move for real (MPC "stopped": systemctl is a stub) and check what MPC 3.10.1 would see
mkdir -p "/nvme/Synths/acme - VST - Oldie/Plugin Skins" && echo old > "/nvme/Synths/acme - VST - Oldie/Plugin Skins/TUI.json"
ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --apply   # the container is x86_64; this fake device is a Gen2 (pluginList-arm-64bit)
# MPC 3.10.1 draws the old copy'"'"'s skin when there is one: it is set aside (renamed), the VST2 copy keeps its own
test -f "/nvme/VST2 Plugins/acme - VST - Oldie/Plugin Skins/TUI.json" && ! test -e "/nvme/Synths/acme - VST - Oldie/Plugin Skins"
test -f "/nvme/Synths/acme - VST - Oldie/Plugin Skins.vst2-moved/TUI.json"
# a plugin moved before this fix: the next run sets its old skin aside too (and an install'"'"'s --json run does the same)
mv "/nvme/Synths/acme - VST - Oldie/Plugin Skins.vst2-moved" "/nvme/Synths/acme - VST - Oldie/Plugin Skins"
ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --apply > /tmp/vst2-again.out; grep -qF "SKIN  acme - VST - Oldie: old skin in /nvme/Synths set aside" /tmp/vst2-again.out
mv "/nvme/Synths/acme - VST - Oldie/Plugin Skins.vst2-moved" "/nvme/Synths/acme - VST - Oldie/Plugin Skins"
ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --json "/nvme/VST2 Plugins/acme - VST - Oldie" > /tmp/vst2-json.out; grep -qF "SKIN  acme - VST - Oldie" /tmp/vst2-json.out
! test -e "/nvme/Synths/acme - VST - Oldie/Plugin Skins"
test -f "/nvme/VST2 Plugins/acme - VST - Oldie/plugin.json" && test -f "/nvme/VST2 Plugins/acme - VST - Oldie/roms/user.bin"
test -f "/nvme/Synths/acme - VST - Oldie/oldie.so"   # the old copy stays: saved projects load it
! test -e "/nvme/VST2 Plugins/acme - VST - RomsOnly"
grep -qF "\"uid\": \"0x4f6c6469\"" "/nvme/VST2 Plugins/acme - VST - Oldie/plugin.json"
grep -qF "\"file64\": \"oldie.so\"" "/nvme/VST2 Plugins/acme - VST - Oldie/plugin.json"
# #81: "VST2 Plugins" itself listed as a content location (3.10.1 does): the skin just installed there is not an old copy, nothing is set aside
# in it by either run; the old Synths-era skin still is
sed -i "s|</SynthContentLocations>|<Location>/nvme/VST2 Plugins</Location></SynthContentLocations>|" /data/Settings/MPC/MPC.settings
grep -qF "<Location>/nvme/VST2 Plugins</Location>" /data/Settings/MPC/MPC.settings
mkdir -p "/nvme/Synths/acme - VST - Oldie/Plugin Skins" && echo old > "/nvme/Synths/acme - VST - Oldie/Plugin Skins/TUI.json"
ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --json "/nvme/VST2 Plugins/acme - VST - Oldie" > /tmp/vst2-loc.out; grep -qF "SKIN  acme - VST - Oldie: old skin in /nvme/Synths set aside" /tmp/vst2-loc.out
if grep -qF "old skin in /nvme/VST2 Plugins" /tmp/vst2-loc.out; then cat /tmp/vst2-loc.out; echo "FAIL #81: the --json run set the fresh VST2 skin aside"; exit 1; fi
ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --apply > /tmp/vst2-loc2.out; if grep -qF "old skin in /nvme/VST2 Plugins" /tmp/vst2-loc2.out; then cat /tmp/vst2-loc2.out; echo "FAIL #81: the move set the fresh VST2 skin aside"; exit 1; fi
test -f "/nvme/VST2 Plugins/acme - VST - Oldie/Plugin Skins/TUI.json" || { echo "FAIL #81: the fresh skin is gone"; exit 1; }
if test -e "/nvme/VST2 Plugins/acme - VST - Oldie/Plugin Skins.vst2-moved"; then echo "FAIL #81: Plugin Skins.vst2-moved in VST2 Plugins"; exit 1; fi
# #46: the plugin.json step never names a binary that is not in the folder. A universal package brings its own plugin.json
# (file32 + file64); the element found for it (here plugin-meta.xml, on the One+ of the report, the old MPC.settings entry) names another file.
J="/nvme/VST2 Plugins/acme - VST - Uni"; mkdir -p "$J"; echo so > "$J/uni-arm32.so"; echo so > "$J/uni-arm64.so"
printf "{\"name\": \"Uni\", \"uid\": \"0x556e6931\", \"file32\": \"uni-arm32.so\", \"file64\": \"uni-arm64.so\"}\n" > "$J/plugin.json"; cp "$J/plugin.json" /tmp/uni.keep
printf "<PLUGIN name=\"Uni\" manufacturer=\"acme\" uid=\"556e6931\" file=\"%%payload-path%%/acme - VST - Uni/uni.so\" isInstrument=\"1\" numInputs=\"0\" numOutputs=\"2\"/>\n" > "$J/plugin-meta.xml"
ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --json "$J" > /tmp/vst2-keep.out 2>&1 || { cat /tmp/vst2-keep.out; echo "FAIL: a folder with a good plugin.json is an error"; exit 1; }
cmp -s "$J/plugin.json" /tmp/uni.keep || { cat "$J/plugin.json"; echo "FAIL: plugin.json was rewritten to name a binary that is not in the folder"; exit 1; }
grep -qF "kept $J/plugin.json" /tmp/vst2-keep.out
rm "$J/plugin.json"   # and with none to keep: an error, and nothing written
if ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --json "$J" > /tmp/vst2-none.out 2>&1; then echo "FAIL: no binary, no plugin.json, and no error"; exit 1; fi
[ ! -e "$J/plugin.json" ] || { echo "FAIL: a plugin.json naming a missing binary was written"; exit 1; }
rm -rf "$J"
# #46: an item that failed leaves the plugin.json of the folder alone (the step ran after the failure and rewrote it)
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /tmp/vst2-faily.out; grep -q "apply_state 3" /tmp/vst2-faily.out
F="/nvme/VST2 Plugins/Faily dir"; mkdir -p "$F"; echo so > "$F/faily.so"; echo "{\"mine\": 1}" > "$F/plugin.json"
printf "<PLUGIN name=\"Faily\" manufacturer=\"acme\" uid=\"4661696c\" file=\"%%payload-path%%/Faily dir/faily.so\" isInstrument=\"1\" numInputs=\"0\" numOutputs=\"2\"/>\n" > "$F/plugin-meta.xml"
grep -qF -- "--json '"'"'$F'"'"'" /tmp/openmpc-pm/apply.sh
ARCH=aarch64 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|" /tmp/openmpc-pm/result
[ "$(cat "$F/plugin.json")" = "{\"mine\": 1}" ] || { cat "$F/plugin.json"; echo "FAIL: plugin.json was rewritten after the item failed"; exit 1; }
rm -rf "$F"
# the drive menu: two drives (internal + the stick; the Akai mounts are not offered), a pick is the target and is remembered
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/gen2-3101-vst2.sh
/tmp/drive_addins drives > /tmp/drives.out
grep -qF "readout: |Internal" /tmp/drives.out
grep -qF "menu: open=1 hl=1 |Internal  ·  " /tmp/drives.out && grep -qF "|STICK  ·  " /tmp/drives.out && grep -qF "| |" /tmp/drives.out
grep -qF "after pick: open=0 readout: |STICK" /tmp/drives.out
grep -qF "prompt: |Install to: /media/STICK/VST2 Plugins  (2 of 2)|" /tmp/drives.out || { cat /tmp/drives.out; exit 1; }
grep -qxF "/media/STICK/VST2 Plugins" /data/.openmpcpm-target
# a removal keeps the user files (ROMs) in the plugin folder: that leftover must not pull a new install off the picked drive (Key 37 G2,
# 2026-11-14: the prompt said the SD card, the plugin went to the internal drive); a folder with the .so is a real update and stays put
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/gen2-3101-vst2.sh; mkdir -p "/nvme/VST2 Plugins/acme - VST - Linky/roms" "/media/STICK/VST2 Plugins"
/tmp/drive_addins drives > /tmp/drives-kept.out
grep -qF "/media/STICK/VST2 Plugins/acme - VST - Linky" /tmp/openmpc-pm/apply.sh || { echo "FAIL a kept user-files folder took the install"; grep install /tmp/openmpc-pm/apply.sh; exit 1; }
echo so > "/nvme/VST2 Plugins/acme - VST - Linky/linky.so"
/tmp/drive_addins drives > /tmp/drives-upd.out
grep -qF "/nvme/VST2 Plugins/acme - VST - Linky" /tmp/openmpc-pm/apply.sh || { echo "FAIL an update left its drive"; grep install /tmp/openmpc-pm/apply.sh; exit 1; }
# renamed in 1.1.0 ("Plugin Manager G2" -> "Plugin Manager"): this copy, running from the new folder, removes an old copy of itself that
# was not retired by install.sh (a hand copy), but never a folder of that name that is someone else'"'"'s; Move doesn'"'"'t copy the old one back
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/gen2-3101-vst2.sh
O="/nvme/VST2 Plugins/OpenMPC - VST - Plugin Manager G2"; N="/nvme/VST2 Plugins/OpenMPC - VST - Plugin Manager"; mkdir -p "$O" "$N"
echo so > "$O/openmpc_pm_g2.so"; printf '"'"'{"schema": 1, "id": "plugin-manager-g2", "version": "1.0.0"}'"'"' > "$O/mpc-plugin.json"
printf '"'"'{"name": "Plugin Manager G2", "uid": "0x4f4d4732", "file64": "openmpc_pm_g2.so"}'"'"' > "$O/plugin.json"
echo so > "$N/openmpc_pm_g2.so"; printf '"'"'{"name": "Plugin Manager", "uid": "0x4f4d4732", "file64": "openmpc_pm_g2.so"}'"'"' > "$N/plugin.json"
PM_OWN="$N" /tmp/drive_addins links > /tmp/retire.out
! test -e "$O" && test -d "$N" || { echo "the old folder was not removed"; cat /tmp/openmpc-pm/manager.log; exit 1; }
grep -qF "removed the old Plugin Manager folder $O" /tmp/openmpc-pm/manager.log
! grep -q "^plugin: Plugin Manager G2 " /tmp/openmpc-pm/device.txt   # the device was read again without it
mkdir -p "$O"; printf '"'"'{"schema": 1, "id": "someone-else"}'"'"' > "$O/mpc-plugin.json"   # same name, not ours: left alone
PM_OWN="$N" /tmp/drive_addins links > /tmp/retire2.out; test -d "$O" && grep -qF "left $O alone" /tmp/openmpc-pm/manager.log
rm -rf "$O"
# Move: the old folder still in Synths is the same plugin (same uid) as the new one in VST2 Plugins: not copied back
S="/nvme/Synths/OpenMPC - VST - Plugin Manager G2"; mkdir -p "$S"; echo so > "$S/openmpc_pm_g2.so"
printf '"'"'<PLUGIN name="Plugin Manager G2" manufacturer="OpenMPC" file="%%payload-path%%/OpenMPC - VST - Plugin Manager G2/openmpc_pm_g2.so" uid="4f4d4732" isInstrument="1" numInputs="0" numOutputs="2"/>\n'"'"' > "$S/plugin-meta.xml"
ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --apply > /tmp/vst2-dedupe.out
grep -qF "HAVE  OpenMPC - VST - Plugin Manager G2 (as OpenMPC - VST - Plugin Manager in /nvme/VST2 Plugins, same uid)" /tmp/vst2-dedupe.out || { cat /tmp/vst2-dedupe.out; exit 1; }
! test -e "$O"
# an install into a folder with an apostrophe (L'"'"'Cronx - VST - ...) skipped plugin.json up to 1.1.0: the Manager writes it at start
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/gen2-3101-vst2.sh
L="/nvme/VST2 Plugins/L'"'"'Cronx - VST - MS20XXL"; mkdir -p "$L"; echo so > "$L/ms20xxl.so"
printf '"'"'<PLUGIN name="MS20XXL" manufacturer="L&apos;Cronx" file="%%payload-path%%/L&apos;Cronx - VST - MS20XXL/ms20xxl.so" uid="4d733230" isInstrument="1" numInputs="0" numOutputs="2"/>\n'"'"' > "$L/plugin-meta.xml"
/tmp/drive_addins links > /tmp/lcronx.out
test -f "$L/plugin.json" || { echo "no plugin.json written"; tail -n 5 /tmp/openmpc-pm/manager.log; exit 1; }
grep -qF "\"uid\": \"0x4d733230\"" "$L/plugin.json" && grep -qF "\"format\": \"vst2\"" "$L/plugin.json" && grep -qF "wrote the missing plugin.json in $L" /tmp/openmpc-pm/manager.log
grep -qE "^plugin: MS20XXL uid=4d733230 file=/nvme/VST2 Plugins/L.Cronx - VST - MS20XXL/ms20xxl.so$" /tmp/openmpc-pm/device.txt || { grep "^plugin:" /tmp/openmpc-pm/device.txt; exit 1; }
# Move covers a drive'"'"'s Synths folder that is not in SynthContentLocations (plugins on a flash drive, Live III 2026-11-13)
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/gen2-3101-vst2.sh
K="/media/STICK/Synths/acme - VST - Sticky"; mkdir -p "$K"; echo so > "$K/sticky.so"
printf '"'"'<PLUGIN name="Sticky" manufacturer="acme" file="%%payload-path%%/acme - VST - Sticky/sticky.so" uid="53746b79" isInstrument="1" numInputs="0" numOutputs="2"/>\n'"'"' > "$K/plugin-meta.xml"
/tmp/drive_addins links > /tmp/stick.out
grep -qF "vst2 to move: 2" /tmp/openmpc-pm/device.txt || { grep "vst2 to move" /tmp/openmpc-pm/device.txt; exit 1; }
ARCH=aarch64 sh /tmp/openmpc-pm/vst2.sh --apply > /tmp/stick-move.out
grep -qF "COPY  acme - VST - Sticky -> /media/STICK/VST2 Plugins/" /tmp/stick-move.out || { cat /tmp/stick-move.out; exit 1; }
test -f "/media/STICK/VST2 Plugins/acme - VST - Sticky/plugin.json" && test -f "/media/STICK/VST2 Plugins/acme - VST - Sticky/sticky.so"
# no usable Synths folder (the internal drive noexec, a user report 2026-11-13): 3.10.1 still installs into the internal VST2 Plugins
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/gen2-3101-vst2.sh
sed -i "s|^x /nvme exfat rw,relatime|x /nvme exfat rw,noexec,relatime|" /tmp/pm-mounts; grep -q "/nvme exfat rw,noexec" /tmp/pm-mounts
/tmp/drive_addins links > /tmp/nosynths.out
grep -qxF "install target: /nvme/VST2 Plugins  (from VST2 Plugins, no usable Synths folder)" /tmp/openmpc-pm/device.txt || { grep -E "^(install target|location|problem)" /tmp/openmpc-pm/device.txt; exit 1; }
! grep -q "Installing is turned off" /tmp/nosynths.out
grep -qF -- "-t '"'"'/nvme/VST2 Plugins'"'"'" /tmp/openmpc-pm/apply.sh
# the same drive with VST2 Support off (3.10.1 before the switch, or 3.9.1): Synths still decides, nothing to install into
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/gen2-3101-vst2.sh
sed -i "s|^x /nvme exfat rw,relatime|x /nvme exfat rw,noexec,relatime|" /tmp/pm-mounts
sed -i "s|VST2Support\" val=\"1\"|VST2Support\" val=\"0\"|" /data/Settings/MPC/MPC.settings
/tmp/drive_addins links > /tmp/nosynths-off.out || true
grep -qxF "install target: (none)" /tmp/openmpc-pm/device.txt || { grep -E "^(install target|vst2)" /tmp/openmpc-pm/device.txt; exit 1; }
echo "vst2 OK"
echo "== enhancements off (offline fixture): the page offers to turn External Plugin Support back on; APPLY writes the step"
sh tests/enh.sh
fi # vst2
if want closed; then
echo "== closed (offline fixture): free closed-source plugins: the mark on every tab, the ALL / OPEN / CLOSED filter, the warning before an install"
CL="-DCATALOG_URL=\"file:///p/vst/build/tests/closed/catalog.json\" -DCATALOG_URL_FALLBACK=\"\" -DPATCHES_URL=\"file:///p/vst/build/tests/patches.json\""
gcc $SAN -DFS_ANY=1 $CL -std=gnu11 -w src/manager.c tests/drive.c -lpthread -ldl -o /tmp/drive_closed
closed_device() {   # a 3.10.1 Gen2 with Closedold 0.9.0 in VST2 Plugins
  rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
  sh tests/devices/gen2-3101-vst2.sh
  rm -rf "/nvme/Synths/"*" - VST - "*   # its old installs would queue a move to VST2 Plugins: here APPLY must count only what the test queues
  C="/nvme/VST2 Plugins/acme - VST - Closedold"; mkdir -p "$C"; echo so > "$C/closedold-arm64.so"; echo so > "$C/closedold-arm32.so"
  printf "{\"name\": \"Closedold\", \"uid\": \"ClOl\", \"format\": \"vst2\", \"file32\": \"closedold-arm32.so\", \"file64\": \"closedold-arm64.so\"}" > "$C/plugin.json"
  printf "{\"schema\": 1, \"id\": \"closedold\", \"version\": \"0.9.0\", \"source\": \"closed\"}\n" > "$C/mpc-plugin.json"
}
has() { grep -qF -- "$1" /tmp/closed.out || { cat /tmp/closed.out; echo "FAIL closed: no line: $1"; exit 1; }; }
line() { grep -E "^$1:" /tmp/closed.out | head -n 1; }
closed_device
/tmp/drive_closed closed > /tmp/closed.out
C="Closed source  ·  "
line DISCOVER | grep -qF "[Closedy src=1 ${C}by acme" || { cat /tmp/closed.out; echo "FAIL closed: no mark on DISCOVER"; exit 1; }
line DISCOVER | grep -qF "[Openy src=0 by acme" || { cat /tmp/closed.out; echo "FAIL closed: an open plugin is marked"; exit 1; }
line INSTALLED | grep -qF "[Closedold src=1 ${C}" || { cat /tmp/closed.out; echo "FAIL closed: no mark on INSTALLED"; exit 1; }
line UPDATES | grep -qF "[Closedold src=1 ${C}" || { cat /tmp/closed.out; echo "FAIL closed: no mark on UPDATES"; exit 1; }
has "menu: open=1 hl=1"
F=$(grep -A1 "^filter OPEN: open=0" /tmp/closed.out | tail -n 1); echo "$F" | grep -q "\[Openy " && ! echo "$F" | grep -q Closed || { cat /tmp/closed.out; echo "FAIL closed: OPEN"; exit 1; }
F=$(grep -A1 "^filter CLOSED: open=0" /tmp/closed.out | tail -n 1); echo "$F" | grep -q "\[Closedy " && ! echo "$F" | grep -q Openy || { cat /tmp/closed.out; echo "FAIL closed: CLOSED"; exit 1; }
F=$(grep -A1 "^filter ALL: open=0" /tmp/closed.out | tail -n 1); echo "$F" | grep -q "\[Openy " && echo "$F" | grep -q "\[Closedy " || { cat /tmp/closed.out; echo "FAIL closed: ALL"; exit 1; }
has "detail: src=1 |CLOSED SOURCE  ·  The code is private: nobody outside the developer can read or rebuild it.|It asks the system for: network, runs programs|A stand-in closed plugin"
has "INSTALL: cwarn=1 apply_state=0"
has "behind it: cwarn=1 tab=0 apply_state=0"
has "CANCEL: cwarn=0 apply_state=0 state=1"
has "INSTALL again: cwarn=1"
has "accepted: cwarn=0 apply_state=1 state=4"
has "UPDATE: cwarn=0 state=5"
has "prepared: apply_state=3"
has "REMOVE: cwarn=0 state=6"
grep -qF -- "-t '"'"'/nvme/VST2 Plugins'"'"'" /tmp/openmpc-pm/apply.sh || { cat /tmp/openmpc-pm/apply.sh; echo "FAIL closed: not installed into VST2 Plugins"; exit 1; }
closed_device
/tmp/drive_closed closed web > /tmp/closed.out
has "closed source: accept the warning first"
has "\"id\":\"closedy\""
grep -qE "\"id\":\"closedy\".*\"closed\":1.*\"flags\":\"network, runs programs\".*\"state\":\"q_install\"" /tmp/closed.out || { cat /tmp/closed.out; echo "FAIL closed: web state"; exit 1; }
has "screen: cwarn=0"
# a 64-bit-only closed plugin: offered to a 64-bit MPC, not to a 32-bit one (the first run above, and the web page)
closed_device
/tmp/drive_closed closed tabs > /tmp/closed.out
! line DISCOVER | grep -q Closedg2 && line DISCOVER | grep -qF "[Closedy " || { cat /tmp/closed.out; echo "FAIL closed: a 64-bit-only plugin offered to a 32-bit MPC"; exit 1; }
closed_device
PM_ARCH=aarch64 /tmp/drive_closed closed tabs > /tmp/closed.out
line DISCOVER | grep -qF "[Closedg2 src=1 Closed source" && line DISCOVER | grep -qF "[Closedy " || { cat /tmp/closed.out; echo "FAIL closed: a 64-bit MPC is not offered the 64-bit-only plugin"; exit 1; }
# External Plugin Support off: a new closed plugin is not offered, an installed one stays under INSTALLED and UPDATES
closed_device
sed -i "s|VST2Support\" val=\"1\"|VST2Support\" val=\"0\"|" /data/Settings/MPC/MPC.settings
/tmp/drive_closed closed tabs > /tmp/closed.out
! line DISCOVER | grep -q Closed || { cat /tmp/closed.out; echo "FAIL closed: offered with VST2 Support off"; exit 1; }
line INSTALLED | grep -qF "[Closedold src=1 " || { cat /tmp/closed.out; echo "FAIL closed: an installed one is hidden"; exit 1; }
line UPDATES | grep -qF "[Closedold src=1 " || { cat /tmp/closed.out; echo "FAIL closed: no update with VST2 Support off"; exit 1; }
# no catalog-closed.json: the open catalog alone
closed_device
mv vst/build/tests/closed/catalog-closed.json /tmp/catalog-closed.keep
/tmp/drive_closed closed tabs > /tmp/closed.out; mv /tmp/catalog-closed.keep vst/build/tests/closed/catalog-closed.json
line DISCOVER | grep -qF "[Openy src=0 " && ! line DISCOVER | grep -q Closed || { cat /tmp/closed.out; echo "FAIL closed: without catalog-closed.json"; exit 1; }
grep -qF "no closed-source plugins listed" /tmp/openmpc-pm/manager.log || { echo "FAIL closed: no log line"; exit 1; }
echo "closed OK"
fi # closed
if want pick; then
echo "== pick (offline fixture): two usable locations, CHANGE on the restart prompt"
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts
mkdir -p /media
sh tests/devices/two-targets.sh
/tmp/drive_addins pick > /tmp/pick.out
grep -qF "prompt: confirm=1 pick=1 |Install to: /sdcard/Synths  (1 of 2)|" /tmp/pick.out
grep -qF "after CHANGE: confirm=1 pick=1 |Install to: /media/CARD/Synths  (2 of 2)|" /tmp/pick.out
grep -qF -- "-t '"'"'/media/CARD/Synths'"'"'" /tmp/openmpc-pm/apply.sh
# the confirmed place is remembered: a fresh start names it first; with that drive gone it falls back and keeps the preference
grep -qx "/media/CARD/Synths" /media/az01-internal/.openmpcpm-target
rm -rf /tmp/openmpc-pm; /tmp/drive_addins pickshow > /tmp/pickshow.out
grep -qF "first prompt: confirm=1 pick=1 |Install to: /media/CARD/Synths  (2 of 2)|" /tmp/pickshow.out || { cat /tmp/pickshow.out; exit 1; }
printf "x /sdcard ext4 rw,relatime 0 0\n" > /tmp/pm-mounts   # the card is gone
rm -rf /tmp/openmpc-pm; /tmp/drive_addins pickshow > /tmp/pickgone.out
grep -qF "/sdcard/Synths" /tmp/openmpc-pm/apply.sh && ! grep -qF "/media/CARD" /tmp/openmpc-pm/apply.sh || { cat /tmp/pickgone.out; exit 1; }
grep -qx "/media/CARD/Synths" /media/az01-internal/.openmpcpm-target
# the same choice from the storage readout (a drive menu; firmware before 3.10.1: the usable Synths folders)
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/two-targets.sh
/tmp/drive_addins drives > /tmp/drives-old.out
grep -qF "readout: |Internal" /tmp/drives-old.out && grep -qF "|CARD  ·  " /tmp/drives-old.out
grep -qF "after pick: open=0 readout: |CARD" /tmp/drives-old.out
grep -qF "prompt: |Install to: /media/CARD/Synths  (2 of 2)|" /tmp/drives-old.out || { cat /tmp/drives-old.out; exit 1; }
# an install of a plugin already on the MPC from an older installer (no mpc-plugin.json, an entry under another name) is an update in
# place: it stays in /sdcard/Synths even with the card picked (Force, 2026-10-31: AW Ambience got a second copy on the SSD)
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/two-targets.sh
mkdir -p "/sdcard/Synths/acme - VST - Linky"; echo so > "/sdcard/Synths/acme - VST - Linky/linky.so"
sed -i "s|<KNOWNPLUGINS/>|<KNOWNPLUGINS><PLUGIN name=\"Linky old\" descriptiveName=\"Linky old\" format=\"VST\" category=\"Synth\" manufacturer=\"acme\" version=\"1.0\" file=\"/sdcard/Synths/acme - VST - Linky/linky.so\" uid=\"4c6e6b79\" isInstrument=\"1\" fileTime=\"0\" infoUpdateTime=\"0\" numInputs=\"0\" numOutputs=\"2\" isShell=\"0\"/></KNOWNPLUGINS>|" /media/az01-internal/Settings/MPC/MPC.settings
/tmp/drive_addins drives > /tmp/drives-upd.out
grep -qF "after pick: open=0 readout: |CARD" /tmp/drives-upd.out
grep -F "Linky" /tmp/openmpc-pm/apply.sh | grep -qF -- "-t '"'"'/sdcard/Synths'"'"'" || { grep -F install.sh /tmp/openmpc-pm/apply.sh; exit 1; }
# LOCATIONS tab: MAKE DEFAULT on the card row moves the default and is remembered; the default row has no button
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/two-targets.sh
/tmp/drive_addins locpick > /tmp/locpick.out
grep -qF "before: canpick 1 0 | Ready  ·  0 plugins | Default install location  ·  0 plugins" /tmp/locpick.out || { cat /tmp/locpick.out; exit 1; }
grep -qF "after: canpick 0 1 | Default install location  ·  0 plugins | Ready  ·  0 plugins" /tmp/locpick.out || { cat /tmp/locpick.out; exit 1; }
grep -qF "rescan: canpick 0 1" /tmp/locpick.out || { cat /tmp/locpick.out; exit 1; }
grep -qxF "/media/CARD/Synths" /media/az01-internal/.openmpcpm-target
# LOCATIONS: REGISTER for a drive MPC does not list (queue, cancel, queue again, APPLY writes a step that edits MPC.settings)
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/loc-unlisted.sh
/tmp/drive_addins locreg > /tmp/locreg.out
grep -qF "queued: reg=2 |Queued: press APPLY on the PLUGINS tab (MPC restarts)| apply=" /tmp/locreg.out || { cat /tmp/locreg.out; exit 1; }
grep -qF "cancelled: reg=1" /tmp/locreg.out && grep -qF "prepared: apply=3" /tmp/locreg.out || { cat /tmp/locreg.out; exit 1; }
grep -qF "register location /media/STICK/Synths" /tmp/openmpc-pm/apply.sh || { cat /tmp/openmpc-pm/apply.sh | tail -20; exit 1; }
cp /media/az01-internal/Settings/MPC/MPC.settings /tmp/ms.before
awk -v loc=/media/STICK/Synths -f /tmp/openmpc-pm/loc_add.awk /tmp/ms.before > /tmp/ms.after
grep -qF "<Location>/media/STICK/Synths</Location>" /tmp/ms.after
[ "$(grep -c "<Location>" /tmp/ms.after)" = 2 ] && [ "$(grep -cP "\r$" /tmp/ms.after)" = "$(wc -l < /tmp/ms.after)" ] || { cat -A /tmp/ms.after; exit 1; }
# SETTINGS: beta plugins and the web page toggle, saved beside the theme preference
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/two-targets.sh
PM_CACHE_PCT=99 PM_NO_WEB=1 /tmp/drive_addins settings > /tmp/settings.out
grep -qF "before: beta=SHOWN web=ON" /tmp/settings.out && grep -qF "after: beta=HIDDEN web=OFF" /tmp/settings.out && grep -qF "again: beta=SHOWN" /tmp/settings.out || { cat /tmp/settings.out; exit 1; }
# the web page address in the PLUGINS header and on the SETTINGS row while the page is served (users could not find it)
rm -f /tmp/openmpc-pm/.openmpcpm-settings /media/*/.openmpcpm-settings /sdcard/.openmpcpm-settings 2>/dev/null || true
/tmp/drive_addins settings > /tmp/settings_web.out
grep -qE "web address: header=\|WEB PAGE  [0-9.]+:8790\| settings=\|http://[0-9.]+:8790\|" /tmp/settings_web.out || { grep "web address" /tmp/settings_web.out; exit 1; }
grep -qF "cache queued: |99% used  ·  clears on APPLY| apply=1" /tmp/settings.out || { cat /tmp/settings.out; exit 1; }
grep -qx "beta=1" /media/az01-internal/.openmpcpm-settings && grep -qx "web=0" /media/az01-internal/.openmpcpm-settings || { cat /media/az01-internal/.openmpcpm-settings; exit 1; }
# ABOUT: the page names the running version (PM_VERSION) and this MPC, and never claims an installed copy it cannot see
PM_NO_WEB=1 /tmp/drive_addins about > /tmp/about.out
v=$(sed -n "s/^#define PM_VERSION .\(.*\)./\1/p" src/manager.c)
grep -qF "|Plugin Manager $v|" /tmp/about.out && grep -q "|two-targets\|mpc-\|unknown model" /tmp/about.out && grep -q "glibc" /tmp/about.out || { cat /tmp/about.out; exit 1; }
# A-Z: a letter filters the list to names starting with it (nothing for Z in the fixture), ALL brings everything back
PM_NO_WEB=1 /tmp/drive_addins az > /tmp/az.out
grep -qF "open: 1" /tmp/az.out && grep -qF "after Z: open=0 f=1 |Z| card1=| |" /tmp/az.out && grep -qF "after A: open=0 f=1 |A| card1=|A" /tmp/az.out || { cat /tmp/az.out; exit 1; }
grep -qF "after ALL: f=0" /tmp/az.out && ! grep -qF "after ALL: f=0 |A–Z| card1=| |" /tmp/az.out || { cat /tmp/az.out; exit 1; }
# PATCHES from the web page: CHECK runs, APPLY only asks (the screen shows it, one tap there runs it), CANCEL withdraws; REGISTER of an unknown path is refused
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts /tmp/fx-patch-marker; mkdir -p /media
sh tests/devices/two-targets.sh
/tmp/drive_addins webpatch > /tmp/webpatch.out
grep -qF "asked: act=3 pill=2 |The web page asks to APPLY \"Fixture stock\"" /tmp/webpatch.out && grep -qF "\"pending\":1" /tmp/webpatch.out || { cat /tmp/webpatch.out; exit 1; }
grep -qF "\"id\":\"fx-restart\"" /tmp/webpatch.out && grep -qF "\"also\":\"Fixture companion: keeps it\"" /tmp/webpatch.out || { cat /tmp/webpatch.out; exit 1; }
grep -qF "cancelled: act=1" /tmp/webpatch.out && grep -qF "applied: pill=3" /tmp/webpatch.out || { cat /tmp/webpatch.out; exit 1; }
grep -q "^not possible now" /tmp/webpatch.out && grep -q "^unknown patch" /tmp/webpatch.out && grep -qF "\"locations\":[" /tmp/webpatch.out || { cat /tmp/webpatch.out; exit 1; }
# PATCHES: APPLY and UNDO (two taps; the script runs install/uninstall --confirmed); a patch that restarts MPC is not offered
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts /tmp/fx-patch-marker; mkdir -p /media
sh tests/devices/two-targets.sh
/tmp/drive_addins papply > /tmp/papply.out
grep -qF "start: pill=2 act=1" /tmp/papply.out && grep -qF "asked: act=3 pill=2" /tmp/papply.out || { cat /tmp/papply.out; exit 1; }
grep -qF "applied: pill=3 act=2 |Fixture stock: applied. Now: patched.|" /tmp/papply.out || { cat /tmp/papply.out; exit 1; }
grep -qF "undone: pill=2 act=1 |Fixture stock: removed. Now: stock.|" /tmp/papply.out || { cat /tmp/papply.out; exit 1; }
grep -qF "restarting: |Fixture restarting| pill=2 act=1" /tmp/papply.out || { cat /tmp/papply.out; exit 1; }
[ ! -e /tmp/fx-patch-marker ] || { echo "the marker is still there"; exit 1; }
# a patch that restarts MPC: the first tap warns, the second runs it detached, the next instance reports it; nothing is left behind
rm -f /tmp/fx-comp-marker /tmp/fx-comp-fail; : > /tmp/fx-comp-old   # the companion starts as an older install: APPLY updates it first
PM_DETACHED_RUN=1 /tmp/drive_addins prestart > /tmp/prestart.out
grep -qF "start: |Fixture restarting| pill=2 act=1 |APPLY restarts MPC: save your project first." /tmp/prestart.out || { cat /tmp/prestart.out; exit 1; }
grep -qF "asked: act=3 |APPLY restarts MPC: save your project first. Also installs \"Fixture companion\" (keeps it after a reboot). Tap APPLY again.|" /tmp/prestart.out || { cat /tmp/prestart.out; exit 1; }
grep -qF "companion: marker=1 old=0 pill=3" /tmp/prestart.out || { cat /tmp/prestart.out; exit 1; }
grep -qF "again: |MPC is restarting to apply the patch" /tmp/prestart.out || { cat /tmp/prestart.out; exit 1; }   # taps during the restart do not launch it again
grep -qF "foot: |MPC is restarting to apply the patch\xe2\x80\xa6|" /tmp/prestart.out || grep -qF "foot: |MPC is restarting to apply the patch" /tmp/prestart.out || { cat /tmp/prestart.out; exit 1; }   # the PATCHES page shows it in its footer
grep -qF "launched: |Restarting MPC to apply \"Fixture restarting\"" /tmp/prestart.out && grep -qF "result=1 runner=0 script=0" /tmp/prestart.out || { cat /tmp/prestart.out; exit 1; }
grep -qF "after restart: |Fixture restarting: applied while MPC restarted. Now: patched.| pill=3 act=2" /tmp/prestart.out || { cat /tmp/prestart.out; exit 1; }
grep -qF "after undo: |Fixture restarting: removed while MPC restarted. Now: stock.| pill=2 act=1 companion=1" /tmp/prestart.out || { cat /tmp/prestart.out; exit 1; }
# a companion that fails to install: the main patch never runs and MPC is not restarted
rm -rf /tmp/openmpc-pm/patch-* /tmp/fx-comp-marker /tmp/fx-comp-old; : > /tmp/fx-comp-fail
PM_DETACHED_RUN=1 /tmp/drive_addins pcompfail > /tmp/pcompfail.out
grep -qF "failed: |Fixture restarting needs \"Fixture companion: keeps it\", and installing it did not finish" /tmp/pcompfail.out && grep -qF "result=0 runner=0 marker=0" /tmp/pcompfail.out || { cat /tmp/pcompfail.out; exit 1; }
rm -f /tmp/fx-comp-fail /tmp/fx-comp-marker
[ ! -e /tmp/fx-patch-marker ] && [ ! -e /tmp/openmpc-pm/patch-result ] || { echo "the marker or the result file is still there"; exit 1; }
# the background server (daemon) is replaced when the plugin ships a different one; left alone when it is the same; MPC is never restarted by it
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts /tmp/bgown /tmp/bg-calls /tmp/bgstub; mkdir -p /media
sh tests/devices/two-targets.sh
mkdir -p /data/openmpc-pm /tmp/bgown/bgserver "/nvme/MPC Documents/Devices/OpenMPC PM Server" /tmp/bgstub
echo old-daemon > /data/openmpc-pm/openmpc-pm-daemon; echo new-daemon > /tmp/bgown/bgserver/openmpc-pm-daemon
for f in openmpc_pm_launch.so openmpc_pm_launch.lua openmpc_pm_launch.ini; do echo x > /tmp/bgown/bgserver/$f; done
echo x > "/nvme/MPC Documents/Devices/OpenMPC PM Server/openmpc_pm_launch.so"
# the manager runs its commands with its own PATH (/usr/sbin first), so the stubs go there, and the real ones come back after
for c in systemctl systemd-run pgrep; do [ -e /usr/sbin/$c ] && mv /usr/sbin/$c /tmp/bgstub/$c.orig; printf "#!/bin/sh\necho %s \"\$*\" >> /tmp/bg-calls\nexit 0\n" $c > /usr/sbin/$c; chmod +x /usr/sbin/$c; done
PM_BG_GEN1=0 PM_OWN=/tmp/bgown /tmp/drive_addins bgheal > /tmp/bgheal.out
grep -qx "new-daemon" /data/openmpc-pm/openmpc-pm-daemon && grep -q "^systemd-run --unit=openmpc-pm-daemon" /tmp/bg-calls || { echo "the daemon was not replaced and restarted"; cat /tmp/bg-calls /tmp/openmpc-pm/manager.log /tmp/bgheal.out; exit 1; }
! grep -q "acvs" /tmp/bg-calls || { echo "the daemon refresh touched MPC (acvs)"; cat /tmp/bg-calls; exit 1; }
rm -f /tmp/bg-calls; : > /tmp/bg-calls   # the same daemon again: nothing is run
PM_BG_GEN1=0 PM_OWN=/tmp/bgown /tmp/drive_addins bgheal > /tmp/bgheal.out
! grep -q "systemd-run" /tmp/bg-calls || { echo "an up-to-date daemon was restarted"; cat /tmp/bg-calls; exit 1; }
# Gen1 (the build picks bgserver-gen1/: PM_BG_GEN1=1), a daemon-only payload; the same refresh writes the systemd unit into the root image and starts the service (never systemd-run, never acvs)
rm -rf /nvme /data/openmpc-pm /tmp/bgown /tmp/bg-calls /usr/lib/systemd/system/openmpc-pm-daemon.service /usr/lib/systemd/system/multi-user.target.wants/openmpc-pm-daemon.service
mkdir -p /data/openmpc-pm /tmp/bgown/bgserver-gen1 /usr/lib/systemd/system/multi-user.target.wants
echo old-daemon > /data/openmpc-pm/openmpc-pm-daemon; echo new-daemon > /tmp/bgown/bgserver-gen1/openmpc-pm-daemon
printf "[Service]\nExecStart=/data/openmpc-pm/openmpc-pm-daemon\n" > /usr/lib/systemd/system/openmpc-pm-daemon.service
PM_BG_GEN1=1 PM_OWN=/tmp/bgown /tmp/drive_addins bgheal > /tmp/bgheal.out
grep -qx "new-daemon" /data/openmpc-pm/openmpc-pm-daemon && grep -q "^systemctl start openmpc-pm-daemon.service" /tmp/bg-calls || { echo "gen1: the daemon was not replaced and started"; cat /tmp/bg-calls /tmp/openmpc-pm/manager.log; exit 1; }
grep -q "^ExecStart=/data/openmpc-pm/openmpc-pm-daemon" /usr/lib/systemd/system/openmpc-pm-daemon.service && grep -q "^WantedBy=multi-user.target" /usr/lib/systemd/system/openmpc-pm-daemon.service && [ -L /usr/lib/systemd/system/multi-user.target.wants/openmpc-pm-daemon.service ] || { echo "gen1: the unit or its boot symlink is wrong"; cat /usr/lib/systemd/system/openmpc-pm-daemon.service; exit 1; }
! grep -q "systemd-run\|acvs" /tmp/bg-calls || { echo "gen1: used systemd-run or touched MPC"; cat /tmp/bg-calls; exit 1; }
# Gen1 again with a read-only root whose first remount,ro fails "busy" (Force 3.9.1.2: the old "|| true" left / read-write): it is retried and ends read-only
mkdir -p /data/openmpc-pm /usr/lib/systemd/system/multi-user.target.wants; rm -f /tmp/bg-calls /tmp/mount-n; : > /tmp/bg-calls
echo old-daemon > /data/openmpc-pm/openmpc-pm-daemon; echo new-daemon > /tmp/bgown/bgserver-gen1/openmpc-pm-daemon
printf "[Service]\nExecStart=/data/openmpc-pm/openmpc-pm-daemon\n" > /usr/lib/systemd/system/openmpc-pm-daemon.service
for c in findmnt mount; do [ -e /usr/sbin/$c ] && mv /usr/sbin/$c /tmp/bgstub/$c.orig; done
printf "#!/bin/sh\necho ro,relatime\n" > /usr/sbin/findmnt
printf "#!/bin/sh\necho mount \"\$*\" >> /tmp/bg-calls\ncase \"\$*\" in *remount,ro*) n=\$(cat /tmp/mount-n 2>/dev/null || echo 0); echo \$((n+1)) > /tmp/mount-n; [ \$n -ge 1 ] || exit 32;; esac\nexit 0\n" > /usr/sbin/mount
chmod +x /usr/sbin/findmnt /usr/sbin/mount
PM_BG_GEN1=1 PM_OWN=/tmp/bgown /tmp/drive_addins bgheal > /tmp/bgheal.out
grep -c "^mount -o remount,ro /" /tmp/bg-calls | grep -qx 2 && grep -q "^mount -o remount,rw /" /tmp/bg-calls || { echo "gen1: / was not remounted rw then retried to ro (expected one rw, two ro)"; cat /tmp/bg-calls /tmp/openmpc-pm/manager.log; exit 1; }
lro=$(grep -n "remount,ro" /tmp/bg-calls | tail -n 1 | cut -d: -f1); lst=$(grep -n "systemctl start" /tmp/bg-calls | tail -n 1 | cut -d: -f1); [ -n "$lro" ] && [ -n "$lst" ] && [ "$lro" -gt "$lst" ] || { echo "gen1: / was set read-only before the service was started"; cat /tmp/bg-calls; exit 1; }
for c in findmnt mount; do rm -f /usr/sbin/$c; [ -e /tmp/bgstub/$c.orig ] && mv /tmp/bgstub/$c.orig /usr/sbin/$c; done
rm -rf /usr/lib/systemd/system/openmpc-pm-daemon.service /usr/lib/systemd/system/multi-user.target.wants/openmpc-pm-daemon.service /data/openmpc-pm
for c in systemctl systemd-run pgrep; do rm -f /usr/sbin/$c; [ -e /tmp/bgstub/$c.orig ] && mv /tmp/bgstub/$c.orig /usr/sbin/$c; done
# per-device catalog entries: shown when the model is unknown or listed, hidden on another MPC
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/two-targets.sh
PM_MODEL="Akai Professional MPC Live III" /tmp/drive_addins models > /tmp/models-a.out
PM_MODEL="Akai Professional MPC Sample" /tmp/drive_addins models > /tmp/models-b.out
/tmp/drive_addins models > /tmp/models-c.out
grep -qF "sample entry seen: 0 (model Akai Professional MPC Live III)" /tmp/models-a.out && grep -qF "sample entry seen: 1 (model Akai Professional MPC Sample)" /tmp/models-b.out && grep -qF "sample entry seen: 1 (model unknown)" /tmp/models-c.out || { cat /tmp/models-a.out /tmp/models-b.out /tmp/models-c.out; exit 1; }
echo "pick OK"
fi # pick
if want theme; then
echo "== theme (offline fixture): the switch, the prompt, and the skin swap in apply.sh"
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts /tmp/own; mkdir -p /media
sh tests/devices/mpc-one.sh
for t in "Plugin Skins" "Plugin Skins.dark" "Plugin Skins.light"; do mkdir -p "/tmp/own/$t"; done
echo dark > "/tmp/own/Plugin Skins/.theme"; echo dark > "/tmp/own/Plugin Skins.dark/.theme"; echo light > "/tmp/own/Plugin Skins.light/.theme"
export PM_OWN=/tmp/own
# the default: no preference saved and the light skin in place: LIGHT, nothing pending
echo light > "/tmp/own/Plugin Skins/.theme"
# DESIGN 6c: the thumbnail ids come from the skin in place (openmpc_shots.txt), else the compiled list; a list over SHOT_CAP is refused
/tmp/drive_addins shots > /tmp/shots0.out
grep -q "^shot " /tmp/shots0.out && ! grep -q "^shot .*=[1-9]" /tmp/shots0.out || { echo "FAIL: the fixture addins have no compiled thumbnail"; cat /tmp/shots0.out; exit 1; }
printf "zz-other\nbeta-addin\n" > "/tmp/own/Plugin Skins/openmpc_shots.txt"
/tmp/drive_addins shots > /tmp/shots1.out
grep -qi "^shot beta.*=2$" /tmp/shots1.out || { echo "FAIL: the list in the skin names beta second"; cat /tmp/shots1.out; exit 1; }
seq 1 1024 | sed "s/^/id-/" > "/tmp/own/Plugin Skins/openmpc_shots.txt"; echo beta-addin >> "/tmp/own/Plugin Skins/openmpc_shots.txt"
/tmp/drive_addins shots > /tmp/shots2.out
! grep -q "^shot .*=[1-9]" /tmp/shots2.out || { echo "FAIL: a list over SHOT_CAP must be refused"; cat /tmp/shots2.out; exit 1; }
rm -f "/tmp/own/Plugin Skins/openmpc_shots.txt"
/tmp/drive_addins themeshow > /tmp/theme0.out
grep -qF "start: can=1 theme=1 |LIGHT| apply_state=0" /tmp/theme0.out
# the user chose dark earlier and dark is in place: one tap (which MPC sends twice) switches to light
echo dark > "/tmp/own/Plugin Skins/.theme"; echo dark > /media/az01-internal/.openmpcpm-theme
/tmp/drive_addins theme > /tmp/theme.out
grep -qF "start: can=1 theme=0 |DARK| apply_state=0" /tmp/theme.out
grep -qF "pressed: theme=1 |LIGHT  after restart| apply_state=1" /tmp/theme.out
grep -qF "prompt: confirm=1 |Theme: light|" /tmp/theme.out
grep -qx light /media/az01-internal/.openmpcpm-theme
sh /tmp/openmpc-pm/apply.sh
[ "$(cat "/tmp/own/Plugin Skins/.theme")" = light ] || { echo "FAIL: the light skin was not swapped in"; exit 1; }
[ -d "/tmp/own/Plugin Skins.light" ] && [ -d "/tmp/own/Plugin Skins.dark" ] || { echo "FAIL: a skin variant was lost"; exit 1; }
/tmp/drive_addins themeshow > /tmp/theme2.out
grep -qF "start: can=1 theme=1 |LIGHT| apply_state=0" /tmp/theme2.out
# an update brought the packaged light skin back while dark is saved: the first start prepares the swap and opens the restart prompt by itself
echo light > "/tmp/own/Plugin Skins/.theme"; echo dark > /media/az01-internal/.openmpcpm-theme
/tmp/drive_addins themeboot > /tmp/theme3.out
grep -qF "boot: confirm=1 apply_state=3 |Theme: dark|" /tmp/theme3.out || { cat /tmp/theme3.out; exit 1; }
# DESIGN 6c, the thumbnail pack: SETTINGS GET queues it, APPLY puts it into every skin folder (each checked against the pack manifest)
TS=/p/vst/build/tests/thumbs-skins
thumbs_reset() { rm -rf /tmp/own /tmp/openmpc-pm; mkdir -p /tmp/own; cp -a "$TS/old/Plugin Skins.dark" "$TS/old/Plugin Skins.light" /tmp/own/; cp -a "/tmp/own/Plugin Skins.light" "/tmp/own/Plugin Skins"; echo light > /media/az01-internal/.openmpcpm-theme; }
thumbs_reset
/tmp/drive_addins thumbs > /tmp/thumbs.out
grep -qF "start: can=1 |1 NEW|" /tmp/thumbs.out && grep -q "pressed: can=2 |1 NEW .*on APPLY| apply_state=1" /tmp/thumbs.out && grep -q "prompt: confirm=1 |.*New thumbnails (1)" /tmp/thumbs.out || { cat /tmp/thumbs.out; echo "FAIL: the thumbnail offer"; exit 1; }
[ -f /tmp/openmpc-pm/thumbs/dark/.thumbs-manifest ] && [ -f /tmp/openmpc-pm/thumbs/common/sh_shot_beta.png ] && [ ! -e /tmp/openmpc-pm/thumbs/dark/sh_shot_beta.png ] && [ ! -e /tmp/openmpc-pm/thumbs-pack.zip ] || { echo "FAIL: the pack is unpacked before MPC stops"; exit 1; }
sh /tmp/openmpc-pm/apply.sh
for d in "Plugin Skins" "Plugin Skins.dark" "Plugin Skins.light"; do
  [ -f "/tmp/own/$d/sh_new_beta.png" ] && [ -f "/tmp/own/$d/sh_shot_beta.png" ] && [ "$(cat "/tmp/own/$d/.thumbs-rev")" = 202611300001 ] && [ "$(wc -l < "/tmp/own/$d/openmpc_shots.txt")" = 2 ] || { ls -la "/tmp/own/$d"; echo "FAIL: $d did not get the pack"; exit 1; }
done
grep -q light "/tmp/own/Plugin Skins/TUI.json" && grep -q dark "/tmp/own/Plugin Skins.dark/TUI.json" || { echo "FAIL: a skin got the other theme"; exit 1; }
! grep -q "^thumbs|" /tmp/openmpc-pm/result && [ ! -e /tmp/own/.thumbs.new ] && [ ! -e /tmp/own/.thumbs.old ] && [ ! -e /tmp/openmpc-pm/thumbs ] || { cat /tmp/openmpc-pm/result; echo "FAIL: thumbnail leftovers"; exit 1; }
/tmp/drive_addins thumbs > /tmp/thumbs2.out
grep -qF "start: can=0 |UP TO DATE|" /tmp/thumbs2.out || { cat /tmp/thumbs2.out; echo "FAIL: the pack is offered again"; exit 1; }
/tmp/drive_addins shots > /tmp/shots3.out
grep -qi "^shot beta.*=2$" /tmp/shots3.out || { cat /tmp/shots3.out; echo "FAIL: the new ids list is read after the pack"; exit 1; }
# a skin that does not match what the pack was made against: the manifest check fails and every folder is kept as it was
thumbs_reset; echo damaged > "/tmp/own/Plugin Skins.dark/sh_keep.png"
/tmp/drive_addins thumbs > /dev/null; sh /tmp/openmpc-pm/apply.sh
grep -q "^thumbs|fail|" /tmp/openmpc-pm/result && [ ! -e "/tmp/own/Plugin Skins.dark/sh_new_beta.png" ] && [ ! -e "/tmp/own/Plugin Skins.light/sh_new_beta.png" ] && [ "$(cat "/tmp/own/Plugin Skins.dark/sh_keep.png")" = damaged ] \
  && [ ! -e /tmp/own/.thumbs.new ] && [ ! -e /tmp/own/.thumbs.old ] || { cat /tmp/openmpc-pm/result; echo "FAIL: a failed check must keep the skins"; exit 1; }
# a power cut between the two renames: recover.sh puts the folder back
thumbs_reset; mv "/tmp/own/Plugin Skins.dark" /tmp/own/.thumbs.old; mkdir -p /tmp/own/.thumbs.new
printf "pid\t99999\nbegin\tthumbs\t/tmp/own\tPlugin Skins.dark\n" > /tmp/thumbs.journal; : > /tmp/thumbs.res
sh /p/src/recover.sh /tmp/thumbs.journal /tmp/thumbs.res | grep -q "thumbnails (Plugin Skins.dark): the skin was put back" && [ -f "/tmp/own/Plugin Skins.dark/.theme" ] && [ ! -e /tmp/own/.thumbs.old ] && [ ! -e /tmp/own/.thumbs.new ] \
  || { ls -la /tmp/own; echo "FAIL: recover.sh and a cut-off thumbnail step"; exit 1; }
# the Plugin Manager app (DESIGN 6c phase 4): APPLY also keeps the pack in the app folder, and pm-app-start.sh lays it over the app skin
A=/data/mpc-addins/pm-app; rm -rf "$A" /run/openmpc-pm-app; mkdir -p "$A" /tmp/appskin
printf "#!/bin/sh\nexit 0\n" > "$A/openmpc-pm-daemon"; chmod +x "$A/openmpc-pm-daemon"; cp /p/modeslot/app/pm-app-start.sh "$A/"
rm -rf "/tmp/appskin/Plugin Skins"; cp -a "$TS/old/Plugin Skins.light" "/tmp/appskin/Plugin Skins"; tar -C /tmp/appskin -cf "$A/pm-skin.tar" "Plugin Skins"
thumbs_reset
/tmp/drive_addins thumbs > /tmp/thumbs-app.out; sh /tmp/openmpc-pm/apply.sh
[ "$(cat "$A/thumbs/rev")" = 202611300001 ] && [ -f "$A/thumbs/light/.thumbs-manifest" ] && [ -f "$A/thumbs/common/sh_shot_beta.png" ] && [ -f "/tmp/own/Plugin Skins.dark/sh_new_beta.png" ] \
  && [ ! -e "$A/thumbs.new" ] || { cat /tmp/thumbs-app.out; ls -la "$A"; echo "FAIL: APPLY keeps the pack for the app and updates the plugin"; exit 1; }
sh "$A/pm-app-start.sh" 2> /tmp/app-start.out
grep -q "thumbnail pack 202611300001 laid over the skin" /tmp/app-start.out && [ -f "/run/openmpc-pm-app/Plugin Skins/sh_new_beta.png" ] && [ -f "/run/openmpc-pm-app/Plugin Skins/sh_shot_beta.png" ] \
  && [ "$(cat "/run/openmpc-pm-app/Plugin Skins/.thumbs-rev")" = 202611300001 ] || { cat /tmp/app-start.out; echo "FAIL: pm-app-start.sh and the pack"; exit 1; }
sh "$A/pm-app-start.sh" 2> /tmp/app-start2.out
! grep -q "thumbnail pack" /tmp/app-start2.out || { cat /tmp/app-start2.out; echo "FAIL: the pack is laid again with nothing changed"; exit 1; }
# a pack that does not fit the app skin (made for another build): the packaged skin, logged once, not tried at every start
echo 202611300009 > "$A/thumbs/rev"; echo other > "$A/thumbs/light/sh_new_beta.png"
sh "$A/pm-app-start.sh" 2> /tmp/app-start3.out; sh "$A/pm-app-start.sh" 2> /tmp/app-start4.out
grep -q "does not fit this skin" /tmp/app-start3.out && ! grep -q "thumbnail pack" /tmp/app-start4.out && [ ! -e "/run/openmpc-pm-app/Plugin Skins/sh_new_beta.png" ] \
  && [ -f "/run/openmpc-pm-app/Plugin Skins/TUI.json" ] && [ ! -e /run/openmpc-pm-app/thumbs.new ] || { cat /tmp/app-start3.out /tmp/app-start4.out; echo "FAIL: a pack that does not fit"; exit 1; }
# the app alone (its engine has no theme skins in its folder): the pack is offered for the app and only its store changes
rm -rf "$A/thumbs" /tmp/openmpc-pm; PM_OWN=/tmp/no-such-folder /tmp/drive_addins thumbs > /tmp/thumbs-app2.out; sh /tmp/openmpc-pm/apply.sh
grep -qF "start: can=1 |1 NEW|" /tmp/thumbs-app2.out && [ "$(cat "$A/thumbs/rev")" = 202611300001 ] || { cat /tmp/thumbs-app2.out; echo "FAIL: the app engine and the pack"; exit 1; }
# the app has the theme switch too: both skins in pm-skin.tar, the choice saved in the app folder by APPLY, laid out by pm-app-start.sh
rm -rf "$A/thumbs" "$A/theme" /run/openmpc-pm-app /tmp/openmpc-pm /tmp/appskin; mkdir -p /tmp/appskin
cp -a "$TS/old/Plugin Skins.light" "/tmp/appskin/Plugin Skins"; cp -a "$TS/old/Plugin Skins.dark" "/tmp/appskin/Plugin Skins.dark"
echo light > "/tmp/appskin/Plugin Skins/.theme"; echo dark > "/tmp/appskin/Plugin Skins.dark/.theme"
tar -C /tmp/appskin -cf "$A/pm-skin.tar" "Plugin Skins" "Plugin Skins.dark"; rm -f /run/openmpc-pm-app/skin.ok
S="/run/openmpc-pm-app/Plugin Skins"; sh "$A/pm-app-start.sh" 2> /tmp/app-t1.out
[ "$(cat "$S/.theme")" = light ] && [ -d "$S.dark" ] || { cat /tmp/app-t1.out; echo "FAIL: the app starts light with the dark skin beside it"; exit 1; }
echo dark > "$A/theme"; sh "$A/pm-app-start.sh" 2> /tmp/app-t2.out
[ "$(cat "$S/.theme")" = dark ] || { cat /tmp/app-t2.out; echo "FAIL: the saved dark theme is laid out"; exit 1; }
rm -rf /run/openmpc-pm-app; sh "$A/pm-app-start.sh" 2> /tmp/app-t3.out
[ "$(cat "$S/.theme")" = dark ] || { cat /tmp/app-t3.out; echo "FAIL: dark survives a reboot"; exit 1; }
rm -f "$A/theme"; sh "$A/pm-app-start.sh" 2> /tmp/app-t4.out
[ "$(cat "$S/.theme")" = light ] || { cat /tmp/app-t4.out; echo "FAIL: back to light"; exit 1; }
rm -f /tmp/openmpc-pm/apply.sh; PM_OWN="$A" PM_PAGE_SKIN="$S" /tmp/drive_addins apptheme > /tmp/app-t5.out
grep -q "^APPTHEME can=1 now=LIGHT" /tmp/app-t5.out && grep -q "^APPTHEME ready=3" /tmp/app-t5.out || { cat /tmp/app-t5.out; echo "FAIL: the app engine offers the theme"; exit 1; }
sh /tmp/openmpc-pm/apply.sh > /tmp/app-t6.out 2>&1
[ "$(cat "$A/theme")" = dark ] && [ "$(cat "$S/.theme")" = light ] || { cat /tmp/app-t6.out; echo "FAIL: APPLY saves the choice and leaves the running skin"; exit 1; }
sh "$A/pm-app-start.sh" 2> /tmp/app-t7.out
[ "$(cat "$S/.theme")" = dark ] || { cat /tmp/app-t7.out; echo "FAIL: the start after APPLY is dark"; exit 1; }
PM_OWN="$A" PM_PAGE_SKIN="$S" /tmp/drive_addins themeshow2 > /tmp/app-t8.out
grep -q "^APPTHEME can=1 now=DARK\r\?$" /tmp/app-t8.out || { cat /tmp/app-t8.out; echo "FAIL: nothing left to apply"; exit 1; }
find /media /sdcard /nvme /data -name .openmpcpm-theme -delete 2>/dev/null || true
# one tile in MENU: modeslot.so says in OMM_SLOT whether it made its own. Refused, on an MPC that knows launchers: a launcher is
# added. Not set (the launcher was pressed): it stays. Installed: a leftover one is removed, on any drive, and nothing else there
LA="/nvme/MPC Documents/Launchers/OpenMPC Plugin Manager"; LB="/media/acvs-content/MPC Documents/Launchers/OpenMPC Plugin Manager"
mkdir -p "/nvme/MPC Documents/Launchers/Other" "$LB"; echo icon > "$A/icon.png"; echo old > "$LB/launcher.json"
[ ! -e /usr/bin/MPC ] || { echo "FAIL: the container has an MPC"; exit 1; }
printf "ELF\0no such feature\0" > /usr/bin/MPC
OMM_SLOT=refused sh "$A/pm-app-start.sh" 2> /tmp/app-l1.out
[ ! -e "$LA" ] || { echo "FAIL: a launcher on an MPC without launchers"; exit 1; }
printf "ELF\0Enhancements.Launchers\0more" > /usr/bin/MPC
sh "$A/pm-app-start.sh" 2> /tmp/app-l2.out
[ ! -e "$LA" ] || { echo "FAIL: a launcher although modeslot.so did not say refused"; exit 1; }
OMM_SLOT=refused sh "$A/pm-app-start.sh" 2> /tmp/app-l3.out
[ -f "$LA/launcher.json" ] && [ -f "$LA/launch.sh" ] && cmp -s "$A/icon.png" "$LA/button.png" || { cat /tmp/app-l3.out; ls -laR /nvme; echo "FAIL: no launcher where the slot is refused"; exit 1; }
sh "$A/pm-app-start.sh" 2> /tmp/app-l4.out
[ -f "$LA/launcher.json" ] || { echo "FAIL: pressing the launcher removed it"; exit 1; }
OMM_SLOT=installed sh "$A/pm-app-start.sh" 2> /tmp/app-l5.out
[ ! -e "$LA" ] && [ ! -e "$LB" ] && [ -d "/nvme/MPC Documents/Launchers/Other" ] && grep -q "removed the launcher" /tmp/app-l5.out || { cat /tmp/app-l5.out; echo "FAIL: two tiles: the launcher stays beside the mode slot"; exit 1; }
rm -rf /usr/bin/MPC "/nvme/MPC Documents/Launchers" "/media/acvs-content/MPC Documents/Launchers"
rm -rf "$A" /run/openmpc-pm-app
unset PM_OWN
echo "theme OK"
fi # theme
if want safety; then
echo "== safety (offline fixture): refused before MPC stops; a failed install is rolled back and reported"
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh
/tmp/drive_addins one Wrongarch > /tmp/safe-arch.out
grep -qF "is built for aarch64, this MPC is armv7. Nothing on the MPC was changed." /tmp/safe-arch.out
rm -rf /tmp/openmpc-pm
/tmp/drive_addins one Evil > /tmp/safe-evil.out
grep -qF "has unsafe file names in its zip. Nothing on the MPC was changed." /tmp/safe-evil.out
[ ! -e /tmp/openmpc-pm/Evil ] || { echo "FAIL: an unsafe zip was unpacked"; exit 1; }
rm -rf /tmp/openmpc-pm
/tmp/drive_addins one Faily > /tmp/safe-fail.out
grep -q "apply_state 3" /tmp/safe-fail.out
T=$(grep -o "/media/[A-Za-z0-9_-]*/Synths\|/sdcard/Synths" /tmp/openmpc-pm/apply.sh | head -n 1)
mkdir -p "$T/Faily dir" && echo old > "$T/Faily dir/old"
sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|disk full" /tmp/openmpc-pm/result
[ -f "$T/Faily dir/old" ] && [ ! -e "$T/Faily dir/partial" ] || { echo "FAIL: the folder was not put back"; exit 1; }
# the same with a "big" folder (threshold 0 KB): the safety copy goes beside it on its own drive, and is gone afterwards
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
mkdir -p "$T/Faily dir" && echo old > "$T/Faily dir/old"; rm -rf "$T/Faily dir/partial"
PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|disk full" /tmp/openmpc-pm/result
[ -f "$T/Faily dir/old" ] && [ ! -e "$T/Faily dir/partial" ] && [ ! -e "$T/.pm-snap-faily" ] && [ ! -e "$T/.pm-safe-faily" ] && [ ! -e "$T/.pm-failed-faily" ] || { echo "FAIL: the big-folder rollback"; exit 1; }
# #75: an installer that stops without changing anything (no room): nothing is copied back, and a half-made copy an older one left goes
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
rm -rf "$T/Faily dir"; mkdir -p "$T/Faily dir" "$T/.Faily dir.new"; echo old > "$T/Faily dir/old"; echo half > "$T/.Faily dir.new/half"
I=$(sed -n "s/^.*item .faily. .* sh .\([^ ]*install\.sh\). .*$/\1/p" /tmp/openmpc-pm/apply.sh | head -n 1); [ -f "$I" ] || { grep faily /tmp/openmpc-pm/apply.sh; echo "FAIL: no installer found"; exit 1; }
printf "#!/bin/sh\necho \"error: not enough free space\"\nexit 1\n" > "$I"
sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|error: not enough free space" /tmp/openmpc-pm/result || { cat /tmp/openmpc-pm/result; echo "FAIL: the refusal is not reported"; exit 1; }
[ "$(cat "$T/Faily dir/old")" = old ] && [ ! -e "$T/.Faily dir.new" ] && [ ! -e "$T/.pm-failed-faily" ] && ! grep -q "could not put the old folder back" /tmp/openmpc-pm/apply.log || { ls -a "$T"; echo "FAIL: the rollback after a refusal"; exit 1; }
# #75: a drive pick that cannot be saved (a full settings drive) says so, holds, and leaves no empty file that reads back as the first drive
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/two-targets.sh; ln -s /dev/full /media/az01-internal/.openmpcpm-target.new
/tmp/drive_addins pickfull > /tmp/pickfull.out 2>&1 || true
sed -n "/^PICKFULL/,\$p" /tmp/pickfull.out > /tmp/pickfull.state
grep -q "could not be saved" /tmp/pickfull.state && grep -q "\"tsel\":1" /tmp/pickfull.state && [ ! -e /media/az01-internal/.openmpcpm-target ] || { cut -c1-400 /tmp/pickfull.out | tail -n 5; ls -la /media/az01-internal; echo "FAIL: the unsaved drive pick"; exit 1; }
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh
# #46: what a power cut leaves behind does not block the next update.
# a safety copy from an older Manager (.pm-snap-<id>, maybe half a copy): the folder is there, so the copy is dropped and the item runs
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
rm -rf "$T/Faily dir"; mkdir -p "$T/Faily dir"; echo old > "$T/Faily dir/old"; mkdir -p "$T/.pm-snap-faily"; echo half > "$T/.pm-snap-faily/old"
PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|disk full" /tmp/openmpc-pm/result || { cat /tmp/openmpc-pm/result; echo "FAIL: a leftover safety copy still blocks the item"; exit 1; }
grep -qF "removed the safety copy an earlier update left" /tmp/openmpc-pm/apply.log
[ ! -e "$T/.pm-snap-faily" ] && [ ! -e "$T/.pm-snap-faily.done" ] && [ ! -e "$T/Faily dir/half" ] && [ "$(cat "$T/Faily dir/old")" = old ] || { echo "FAIL: the old leftover copy"; exit 1; }
# a copy that was still being made (.part): dropped
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
mkdir -p "$T/.pm-safe-faily.part/Faily dir"; echo half > "$T/.pm-safe-faily.part/Faily dir/old"
PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|disk full" /tmp/openmpc-pm/result
[ ! -e "$T/.pm-safe-faily.part" ] && [ ! -e "$T/.pm-safe-faily" ] && [ "$(cat "$T/Faily dir/old")" = old ] || { echo "FAIL: the unfinished copy"; exit 1; }
# a finished copy beside a folder the installer was half way through: the copy is put back first (for any plugin in that location)
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
rm -rf "$T/Faily dir"; mkdir -p "$T/Faily dir" "$T/.pm-safe-faily/Faily dir"; echo broken > "$T/Faily dir/halfway"; echo old > "$T/.pm-safe-faily/Faily dir/old"
mkdir -p "$T/.pm-safe-other/Other dir"; echo mine > "$T/.pm-safe-other/Other dir/keep"
PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|disk full" /tmp/openmpc-pm/result
[ "$(cat "$T/Faily dir/old")" = old ] && [ ! -e "$T/Faily dir/halfway" ] && [ ! -e "$T/.pm-safe-faily" ] || { echo "FAIL: the finished copy was not put back"; exit 1; }
[ "$(cat "$T/Other dir/keep")" = mine ] && [ ! -e "$T/.pm-safe-other" ] || { echo "FAIL: another plugin'"'"'s finished copy was not put back"; exit 1; }
rm -rf "$T/Other dir"
# a drive that reports far more than the files hold (exFAT with big clusters: 932 MB for the Manager'"'"'s 70): sized by its contents, so
# the copy goes to memory, not to the drive
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
mkdir -p /tmp/fakebin; printf "#!/bin/sh\necho \"954000\t\$3\"\n" > /tmp/fakebin/du; chmod +x /tmp/fakebin/du
PATH=/tmp/fakebin:$PATH sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|disk full" /tmp/openmpc-pm/result
grep -qF -- "-- faily: safe copy in memory" /tmp/openmpc-pm/apply.log || { cat /tmp/openmpc-pm/apply.log; echo "FAIL: a small folder on a big-cluster drive is copied on the drive"; exit 1; }
[ -f "$T/Faily dir/old" ] || { echo "FAIL: the rollback from memory"; exit 1; }
# a copy from Manager 1.3.7, marked complete, with the folder there: removed with its marker, the folder is what stays
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
mkdir -p "$T/.pm-snap-faily"; echo stale > "$T/.pm-snap-faily/stale"; : > "$T/.pm-snap-faily.done"
PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|disk full" /tmp/openmpc-pm/result
[ "$(cat "$T/Faily dir/old")" = old ] && [ ! -e "$T/Faily dir/stale" ] && [ ! -e "$T/.pm-snap-faily" ] && [ ! -e "$T/.pm-snap-faily.done" ] || { echo "FAIL: a marked copy beside the folder"; exit 1; }
# the folder gone and a complete copy left by 1.3.7 (<snap>.done): put back, then updated as usual; what its rollback had moved aside goes
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
mv "$T/Faily dir" "$T/.pm-snap-faily"; : > "$T/.pm-snap-faily.done"; mkdir -p "$T/.pm-failed-faily"; echo bad > "$T/.pm-failed-faily/bad"
PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -qF "back from the safety copy an earlier update left" /tmp/openmpc-pm/apply.log && [ -f "$T/Faily dir/old" ] && [ ! -e "$T/.pm-snap-faily" ] && [ ! -e "$T/.pm-snap-faily.done" ] && [ ! -e "$T/.pm-failed-faily" ] || { echo "FAIL: complete safety copy not put back"; exit 1; }
grep -q "^faily|fail|disk full" /tmp/openmpc-pm/result || { cat /tmp/openmpc-pm/result; echo "FAIL: the item did not run after the copy was put back"; exit 1; }
# the folder gone and an unmarked copy (a Manager before 1.3.7, or cut off mid-copy): nothing is guessed, the item fails and the copy stays
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
mv "$T/Faily dir" "$T/.pm-snap-faily"
PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|an earlier update was cut off and left an incomplete safety copy" /tmp/openmpc-pm/result && [ -f "$T/.pm-snap-faily/old" ] && [ ! -e "$T/Faily dir" ] || { echo "FAIL: incomplete safety copy"; exit 1; }
mv "$T/.pm-snap-faily" "$T/Faily dir"
# a marker whose copy is gone (cut off right after a put-back) is cleared
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
: > "$T/.pm-snap-faily.done"
PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
[ ! -e "$T/.pm-snap-faily.done" ] && [ "$(cat "$T/Faily dir/old")" = old ] || { echo "FAIL: the orphan marker"; exit 1; }
# a rollback whose put-back fails keeps the failed folder and the whole copy; the next update puts the copy back
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
mkdir -p /tmp/failmv; printf "#!/bin/sh\ncase \"\$1\" in *\"/.pm-safe-faily/\"*) exit 1 ;; esac\nexec /bin/mv \"\$@\"\n" > /tmp/failmv/mv; chmod +x /tmp/failmv/mv
PATH=/tmp/failmv:$PATH PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -qF "could not put the old folder back" /tmp/openmpc-pm/apply.log && [ -d "$T/Faily dir" ] && [ -f "$T/.pm-safe-faily/Faily dir/old" ] && [ ! -e "$T/.pm-failed-faily" ] || { ls -la "$T"; echo "FAIL: a failed put-back"; exit 1; }
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
[ "$(cat "$T/Faily dir/old")" = old ] && [ ! -e "$T/Faily dir/partial" ] && [ ! -e "$T/.pm-safe-faily" ] && [ ! -e "$T/.pm-failed-faily" ] || { ls -la "$T"; echo "FAIL: the copy kept by a failed put-back"; exit 1; }
# a copy on the drive needs twice the folder plus 64 MB, because the installer stages its own copy beside the target
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
mkdir -p /tmp/fakedf; printf "#!/bin/sh\necho \"100000\t\$3\"\n" > /tmp/fakedf/du; printf "#!/bin/sh\necho head\necho \"x 0 0 \$(cat /tmp/fakedf/free) 0 /\"\n" > /tmp/fakedf/df; chmod +x /tmp/fakedf/du /tmp/fakedf/df
echo 265535 > /tmp/fakedf/free; PATH=/tmp/fakedf:$PATH PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|not enough free space to keep a safe copy" /tmp/openmpc-pm/result || { cat /tmp/openmpc-pm/result; echo "FAIL: room for one copy passed the free-space check"; exit 1; }
[ ! -e "$T/.pm-safe-faily" ] && [ ! -e "$T/.pm-safe-faily.part" ] && [ "$(cat "$T/Faily dir/old")" = old ] || { echo "FAIL: the refused copy"; exit 1; }
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
echo 265536 > /tmp/fakedf/free; PATH=/tmp/fakedf:$PATH PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|disk full" /tmp/openmpc-pm/result || { cat /tmp/openmpc-pm/result; echo "FAIL: room for both copies was refused"; exit 1; }
# a removal stages nothing: on a full drive, with no room in memory either, it still runs (the same item, turned into a removal)
as_removal() { sed -i -e "s/ install .1\.0\.0. sh / remove \"\" sh /" -e "s/setstate .faily. .1\.0\.0./true/" -e "s#/install\.sh#/uninstall.sh#g" /tmp/openmpc-pm/apply.sh; }
rm -rf /tmp/openmpc-pm "$T/.pm-safe-faily" "$T/Faily dir"; /tmp/drive_addins one Faily > /dev/null; as_removal
mkdir -p "$T/Faily dir"; echo old > "$T/Faily dir/old"; echo 0 > /tmp/fakedf/free
PATH=/tmp/fakedf:$PATH PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|ok|remove" /tmp/openmpc-pm/result || { cat /tmp/openmpc-pm/result /tmp/openmpc-pm/apply.log; echo "FAIL: a removal was refused on a full drive"; exit 1; }
grep -qF -- "-- faily: removed without a safe copy" /tmp/openmpc-pm/apply.log && [ ! -e "$T/.pm-safe-faily" ] && [ ! -e "$T/.pm-safe-faily.part" ] || { echo "FAIL: a removal staged a copy on a full drive"; exit 1; }
# the same removal failing: the folder is left as it is, and the message does not claim it was put back
rm -rf /tmp/openmpc-pm "$T/Faily dir"; /tmp/drive_addins one Faily > /dev/null; as_removal
printf "#!/bin/sh\necho stuck\nexit 4\n" > /media/az01-internal/.openmpcpm-cache/pkg/faily/Faily-1.0.0/uninstall.sh
mkdir -p "$T/Faily dir"; echo old > "$T/Faily dir/old"
PATH=/tmp/fakedf:$PATH PM_SNAP_KB=0 sh /tmp/openmpc-pm/apply.sh
grep -q "^faily|fail|the removal stopped and no safe copy could be kept: stuck" /tmp/openmpc-pm/result || { cat /tmp/openmpc-pm/result; echo "FAIL: the failed removal without a copy"; exit 1; }
[ "$(cat "$T/Faily dir/old")" = old ] || { echo "FAIL: a failed removal without a copy deleted the folder"; exit 1; }
/tmp/drive_addins status > /tmp/safe-nocopy.out
grep -qF "Last apply: 0 done, 1 failed. Faily: the removal stopped" /tmp/safe-nocopy.out || { grep -i "last apply" /tmp/safe-nocopy.out; echo "FAIL: the message for a removal that could not be put back"; exit 1; }
rm -rf "$T/.pm-snap-faily" "$T/.pm-snap-faily.done" "$T/Faily dir"
# the update screen (src/splash.c): copied out of the plugin folder with the names, started once MPC is stopped, stopped before MPC starts
mkdir -p /tmp/splashown/bgserver-gen1
printf "#!/bin/sh\necho \"splash: up \$1 \$2\"\ntrap \"echo splash: stopped; exit 0\" TERM\nwhile :; do sleep 0.2; done\n" > /tmp/splashown/bgserver-gen1/openmpc-pm-splash
chmod +x /tmp/splashown/bgserver-gen1/openmpc-pm-splash
cp /usr/bin/systemctl /tmp/systemctl.keep; printf "#!/bin/sh\necho \"systemctl \$*\"\n" > /usr/bin/systemctl
rm -rf /tmp/openmpc-pm; PM_BG_GEN1=1 PM_OWN=/tmp/splashown /tmp/drive_addins one Faily > /dev/null
[ -x /tmp/openmpc-pm/splash ] && grep -q "^faily$(printf "\t")Faily$" /tmp/openmpc-pm/names || { ls -la /tmp/openmpc-pm; echo "FAIL: the update screen was not copied out"; exit 1; }
mkdir -p "$T/Faily dir" && echo old > "$T/Faily dir/old"; rm -rf "$T/Faily dir/partial"
sh /tmp/openmpc-pm/apply.sh
grep -E "^(splash|systemctl)" /tmp/openmpc-pm/apply.log | tr "\n" "," > /tmp/splash-order
grep -qx "systemctl stop openmpc-pm-screen,systemctl stop acvs,splash: up /tmp/openmpc-pm/progress /tmp/openmpc-pm/names,splash: stopped,systemctl start acvs," /tmp/splash-order || { cat /tmp/splash-order; echo; echo "FAIL: the update screen must run only while MPC is stopped"; exit 1; }
cp /tmp/systemctl.keep /usr/bin/systemctl; rm -rf /tmp/splashown "$T/Faily dir"
# a finished apply leaves no journal
JR="$(find /media /data -name MPC.settings 2>/dev/null | head -n 1 | sed "s:/Settings/.*::")/.openmpcpm-journal" || true
[ ! -e "$JR" ] || { cat "$JR"; ls -la "$(dirname "$JR")"; echo "FAIL: a finished apply left its journal"; exit 1; }
# roadmap item 1: an apply cut off while the installer works (a power cut). The journal stays; the next start removes the installer'"'"'s
# half-made folder, keeps the old one, and says the update did not finish
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Slowy > /dev/null
mkdir -p "$T/Slowy dir"; echo old > "$T/Slowy dir/old"
PM_SNAP_KB=0 setsid sh /tmp/openmpc-pm/apply.sh & AP=$!
for i in $(seq 100); do [ -f "$T/.Slowy dir.new/new" ] && break; sleep 0.1; done
[ -f "$T/.Slowy dir.new/new" ] || { cat /tmp/openmpc-pm/apply.log; echo "FAIL: the slow installer never started"; exit 1; }
kill -9 -- -$AP; wait $AP 2>/dev/null || true
grep -q "^begin$(printf '"'"'\t'"'"')slowy" "$JR" && [ -f "$T/Slowy dir/old" ] || { cat "$JR"; echo "FAIL: no journal of the cut-off step"; exit 1; }
! grep -q "safety copy" /tmp/openmpc-pm/apply.log || { echo "FAIL: a big folder with a staging installer was copied"; exit 1; }   # item 2
tr '"'"'\t'"'"' '"'"' '"'"' < /tmp/openmpc-pm/progress | grep -qx "1 .* install slowy 1.0.0" || { cat /tmp/openmpc-pm/progress; echo "FAIL: progress"; exit 1; }    # item 3
rm -f /tmp/openmpc-pm/result /tmp/openmpc-pm/result.seen
/tmp/drive_addins status > /tmp/safe-cut.out
grep -qF "The last update did not finish. Slowy: interrupted (was the MPC switched off?): its folder is in place" /tmp/safe-cut.out || { cat /tmp/safe-cut.out; exit 1; }
[ ! -e "$JR" ] && [ ! -e "$T/.Slowy dir.new" ] && [ -f "$T/Slowy dir/old" ] || { echo "FAIL: the cut-off apply was not put right"; exit 1; }
rm -rf "$T/Slowy dir"
# recover.sh on its own, one crash state each (it is what the Manager runs at start and apply.sh runs first)
R=/tmp/rec; rm -rf $R; mkdir -p "$R/V"; RS=/p/src/recover.sh; TB=$(printf '"'"'\t'"'"')
rec() { : > $R/res; printf '"'"'pid\t999999\n'"'"' > $R/j; for l in "$@"; do printf '"'"'%s\n'"'"' "$l" >> $R/j; done; sh $RS $R/j $R/res > $R/out; }
mkdir -p "$R/V/.A.old"; echo '"'"'{"version": "1.0"}'"'"' > "$R/V/.A.old/mpc-plugin.json"   # cut between the installer'"'"'s two renames
rec "begin${TB}a${TB}$R/V/A${TB}install"
[ -f "$R/V/A/mpc-plugin.json" ] && grep -qF "a|fail|interrupted (was the MPC switched off?): put back as it was, now 1.0" $R/res && [ ! -e $R/j ] || { cat $R/res; echo "FAIL: recover mid-swap"; exit 1; }
rm -rf "$R/V/A"; mkdir -p "$R/V/.pm-snap-b" "$R/V/.pm-failed-b"; : > "$R/V/.pm-snap-b.done"; echo s > "$R/V/.pm-snap-b/s"   # cut during a rollback
rec "begin${TB}b${TB}$R/V/B${TB}install"
[ -f "$R/V/B/s" ] && [ ! -e "$R/V/.pm-failed-b" ] && [ ! -e "$R/V/.pm-snap-b.done" ] || { echo "FAIL: recover from the safety copy"; exit 1; }
mkdir -p "$R/V/.pm-snap-c"   # an incomplete copy and no folder: kept, said
rec "begin${TB}c${TB}$R/V/C${TB}install"
[ -d "$R/V/.pm-snap-c" ] && grep -qF "c|fail|interrupted: its folder is missing; an incomplete copy is at $R/V/.pm-snap-c" $R/res || { cat $R/res; echo "FAIL: incomplete copy"; exit 1; }
mkdir -p "$R/V/F" "$R/V/.pm-safe-f/F" "$R/V/.pm-safe-g.part/G"; echo new > "$R/V/F/v"; echo old > "$R/V/.pm-safe-f/F/v"   # a whole safe copy on the drive goes back
rec "begin${TB}f${TB}$R/V/F${TB}install"
[ "$(cat "$R/V/F/v")" = old ] && [ ! -e "$R/V/.pm-safe-f" ] && [ ! -e "$R/V/.pm-failed-f" ] && grep -qF "f|fail|interrupted (was the MPC switched off?): put back from the safe copy" $R/res || { cat $R/res; ls -la "$R/V"; echo "FAIL: recover from the safe copy on the drive"; exit 1; }
mkdir -p "$R/V/G"; rec "begin${TB}g${TB}$R/V/G${TB}install"   # a copy cut off while it was made is dropped, the folder in place stays
[ -d "$R/V/G" ] && [ ! -e "$R/V/.pm-safe-g.part" ] && grep -qF "g|fail|interrupted (was the MPC switched off?): its folder is in place" $R/res || { cat $R/res; echo "FAIL: recover with a half-made safe copy"; exit 1; }
mkdir -p "$R/M/.skin.old"   # cut during the theme swap: the skin goes back
rec "begin${TB}theme${TB}$R/M${TB}theme"
[ -d "$R/M/Plugin Skins" ] && [ ! -e "$R/M/.skin.old" ] || { echo "FAIL: recover the skin"; exit 1; }
mkdir -p "$R/V/.D.old"; rec "begin${TB}d${TB}$R/V/D${TB}install" "end${TB}d"   # a step that ended is left alone
[ -d "$R/V/.D.old" ] && [ ! -s $R/res ] || { echo "FAIL: an ended step was touched"; exit 1; }
printf '"'"'#!/bin/sh\nsleep 30\n'"'"' > $R/apply.sh; sh $R/apply.sh & LP=$!   # the apply.sh that wrote the journal still runs: nothing done
printf '"'"'pid\t%s\nbegin\te\t%s\tinstall\n'"'"' $LP "$R/V/E" > $R/j; mkdir -p "$R/V/.E.old"; sh $RS $R/j $R/res | grep -q "still running"
kill $LP; [ -f $R/j ] && [ -d "$R/V/.E.old" ] || { echo "FAIL: recovered under a running apply"; exit 1; }
rm -rf $R
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Faily > /dev/null
mkdir -p "$T/Faily dir"; echo old > "$T/Faily dir/old"; cp "$T/Faily dir/old" /tmp/old.keep
sh /tmp/openmpc-pm/apply.sh
/tmp/drive_addins status > /tmp/safe-status.out
grep -qF "Last apply: 0 done, 1 failed and put back as they were. Faily: disk full" /tmp/safe-status.out
# a tap on a drawn key arrives twice with no release (a Live III): one letter, not two; the same key a finger later is a second letter
rm -rf /tmp/openmpc-pm; /tmp/drive_addins keys > /tmp/safe-keys.out
grep -qF "one tap on A delivered twice: |A|" /tmp/safe-keys.out && grep -qF "then A again: |AA|" /tmp/safe-keys.out && grep -qF "then B, L quickly: |AABL|" /tmp/safe-keys.out && grep -qF "then L again after a pause: |AABLL|" /tmp/safe-keys.out && grep -qF "one BACK tap delivered twice: |AABL|" /tmp/safe-keys.out || { cat /tmp/safe-keys.out; echo "FAIL: a key tapped once typed more or fewer letters"; exit 1; }
/tmp/drive_addins one Newlib > /tmp/safe-glibc.out
grep -qF "Newlib: needs glibc 9.99 or newer, this MPC has" /tmp/safe-glibc.out
rm -rf /tmp/openmpc-pm; PM_GLIBC=2.39 /tmp/drive_addins one Oldos > /tmp/safe-os.out
grep -qF "Oldos: is for a different MPC OS, and this one reads as 3.x (from its glibc 2.39). Nothing on the MPC was changed." /tmp/safe-os.out
# a folder MPC does not list (plugin-meta.xml, no entry) is a card in INSTALLED; REGISTER adds its entry and nothing else changes
SY=$(find /media -type d -name Synths 2>/dev/null | head -n 1)
mkdir -p "$SY/Orphan Test Folder"; : > "$SY/Orphan Test Folder/o.so"
cat > "$SY/Orphan Test Folder/plugin-meta.xml" <<EOF
<PLUGIN name="Orphan Test" descriptiveName="Orphan Test" format="VST" category="Synth" manufacturer="OpenMPC"
 version="1.0" file="%payload-path%/Orphan Test Folder/o.so" uid="4f544f31" isInstrument="1" fileTime="0" infoUpdateTime="0"
 numInputs="0" numOutputs="2" isShell="0" hasARAExtension="0" uniqueId="1" pluginFormatName="VST"/>
EOF
SET=$(find /media /data -name MPC.settings 2>/dev/null | head -n 1 || true)
! grep -q 4f544f31 "$SET"
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one "Orphan Test" 1 1 > /tmp/safe-orphan.out
grep -q "apply_state 3" /tmp/safe-orphan.out || { cat /tmp/safe-orphan.out; exit 1; }
sh /tmp/openmpc-pm/apply.sh
grep -q "^orphan-Orphan-Test-Folder|ok|register" /tmp/openmpc-pm/result || { cat /tmp/openmpc-pm/result /tmp/openmpc-pm/apply.log; exit 1; }
grep -q "uid=\"4f544f31\"" "$SET" && grep -q "file=\"$SY/Orphan Test Folder/o.so\"" "$SET" || { echo "FAIL: the entry was not added"; exit 1; }
/tmp/drive_addins one "Orphan Test" 1 1 | grep -q "card 1: OR" && { echo "FAIL: a registered folder is still offered"; exit 1; }
rm -rf "$SY/Orphan Test Folder"
# a zip put on the drive (local-plugins/) is a card and installs by the same steps
LD=$(dirname "$(find /media -type d -name Synths 2>/dev/null | head -n 1)")/local-plugins
mkdir -p "$LD"; cp /p/vst/build/tests/Linky-1.0.0-mpc-armv7.zip "$LD/Mine-1.0.0.zip"
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Mine-1.0.0 1 > /tmp/safe-local.out
grep -q "apply_state 3" /tmp/safe-local.out || { cat /tmp/safe-local.out; ls -la "$LD"; exit 1; }
sh /tmp/openmpc-pm/apply.sh
grep -q "^local-Mine-1.0.0|ok|install local" /tmp/openmpc-pm/result
# the main catalog address unreachable: the fallback address serves it, and catalog packages still show and plan
gcc $SAN -DFS_ANY=1 -DCATALOG_URL=\"file:///nonexistent/catalog.json\" -DCATALOG_URL_FALLBACK=\"file:///p/vst/build/tests/catalog.json\" -std=gnu11 -w src/manager.c tests/drive.c -lpthread -ldl -o /tmp/drive_fallback
rm -rf /tmp/openmpc-pm; /tmp/drive_fallback one Newlib > /tmp/safe-fallback.out
grep -qF "Newlib: needs glibc 9.99 or newer, this MPC has" /tmp/safe-fallback.out || { cat /tmp/safe-fallback.out; echo "FAIL: the fallback catalog address was not used"; exit 1; }
grep -qF "trying file:///p/vst/build/tests/catalog.json" /tmp/openmpc-pm/manager.log || { echo "FAIL: no log line for the fallback"; exit 1; }
# the same with no catalog at all (no network): the zip is still a card, the status says so, and it still installs
gcc $SAN -DFS_ANY=1 -DCATALOG_URL=\"file:///nonexistent/catalog.json\" -std=gnu11 -w src/manager.c tests/drive.c -lpthread -ldl -o /tmp/drive_offline
rm -rf /tmp/openmpc-pm; /tmp/drive_offline status > /tmp/safe-offline-status.out
grep -qF "showing the zips in local-plugins (1)" /tmp/safe-offline-status.out || { cat /tmp/safe-offline-status.out; exit 1; }
rm -rf /tmp/openmpc-pm; /tmp/drive_offline one Mine-1.0.0 1 > /tmp/safe-offline.out
grep -q "apply_state 3" /tmp/safe-offline.out || { cat /tmp/safe-offline.out; exit 1; }
sh /tmp/openmpc-pm/apply.sh
grep -q "^local-Mine-1.0.0|ok|install local" /tmp/openmpc-pm/result || { cat /tmp/openmpc-pm/result /tmp/openmpc-pm/apply.log; exit 1; }
rm -rf "$LD"
# a zip of a plugin that is already installed (#782): its card is INSTALLED and offers Remove, not Install forever (mpc-one has mpc-plaits)
mkdir -p "$LD"; cp /p/vst/build/tests/Plaits-local.zip "$LD/"
rm -rf /tmp/openmpc-pm; /tmp/drive_addins localcard > /tmp/safe-localcard.out
grep -q "card 1: PL .* state=3 inst=1 .* local zip" /tmp/safe-localcard.out || { cat /tmp/safe-localcard.out; echo "FAIL: a local zip of an installed plugin is not shown as installed"; exit 1; }
grep -q "card 1: PL .* state=6 " /tmp/safe-localcard.out && grep -q "apply_state 3" /tmp/safe-localcard.out || { cat /tmp/safe-localcard.out; echo "FAIL: Remove on the card of a local zip did not queue and reach ready"; exit 1; }
grep -q "^item .local-mpc-plaits. .. remove" /tmp/openmpc-pm/apply.sh || { echo "FAIL: no remove step for the local card"; exit 1; }
# with the catalog listing that plugin too, INSTALLED shows it once, by its catalog card: the card of the zip is not a second,
# first-sorted copy with the version of the zip (a Live III showed Plugin-Manager-G2-1.3.6 next to 2.0.0, 2026-11-22)
gcc $SAN -DFS_ANY=1 $LIVE -std=gnu11 -w src/manager.c tests/drive.c -lpthread -ldl -o /tmp/drive_live
rm -rf /tmp/openmpc-pm; /tmp/drive_live localcard > /tmp/safe-localtwin.out
sed -n "/^INSTALLED:/,/^Remove queued:/p" /tmp/safe-localtwin.out > /tmp/safe-localtwin-inst.out
grep -q "card .: MP .* inst=1 .* by poloq" /tmp/safe-localtwin-inst.out && ! grep -q "local zip" /tmp/safe-localtwin-inst.out || { cat /tmp/safe-localtwin.out; echo "FAIL: INSTALLED shows a local zip next to its catalog card"; exit 1; }
rm -rf "$LD"
# backups pile up: after a success only the newest 10 MPC.settings.bak-* stay, and nothing else is touched
SD=$(dirname "$(find /media /data -name MPC.settings 2>/dev/null | head -n 1)")
for k in 01 02 03 04 05 06 07 08 09 10 11 12 13 14; do echo b > "$SD/MPC.settings.bak-t$k"; touch -d "2026-01-$k 10:00" "$SD/MPC.settings.bak-t$k"; done
echo keep > "$SD/MPC.settings.keep"
# a success writes the history: Armonly (its install.sh exits 0); the apply also empties MPC image cache (MPC is stopped, nothing has it open)
mkdir -p /var/volatile/tmp/filmstrips; : > /var/volatile/tmp/filmstrips/temp_1.img; : > /var/volatile/tmp/filmstrips/keep.txt
rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Armonly > /dev/null
sh /tmp/openmpc-pm/apply.sh
[ ! -e /var/volatile/tmp/filmstrips/temp_1.img ] && [ -e /var/volatile/tmp/filmstrips/keep.txt ] || { echo "FAIL: the image cache was not emptied, or too much was"; ls /var/volatile/tmp/filmstrips; exit 1; }
grep -q "image cache emptied" /tmp/openmpc-pm/apply.log
grep -q "^armonly|ok|install 1.0.0" /tmp/openmpc-pm/result
/tmp/drive_addins status > /dev/null
H=$(find /media /data -name .openmpcpm-history.json 2>/dev/null | head -n 1 || true)
grep -q "\"id\": \"armonly\", \"version\": \"1.0.0\", \"installed\": true" "$H" || { echo "FAIL: no history entry"; cat "$H"; exit 1; }
echo '"'"'garbage'"'"' > "$H"; rm -rf /tmp/openmpc-pm; /tmp/drive_addins one Armonly > /dev/null; sh /tmp/openmpc-pm/apply.sh; /tmp/drive_addins status > /dev/null
[ "$(cat "$H")" = garbage ] || { echo "FAIL: a file that is not ours was overwritten"; exit 1; }
[ "$(ls "$SD" | grep -c '"'"'^MPC.settings.bak-'"'"')" -le 10 ] && [ ! -e "$SD/MPC.settings.bak-t01" ] && [ -e "$SD/MPC.settings.bak-t14" ] && [ -e "$SD/MPC.settings.keep" ] || { echo "FAIL: backup pruning"; ls "$SD"; exit 1; }
# the image cache nearly full (black patches on a Live III): a warning, and none when there is room
rm -rf /tmp/openmpc-pm; PM_CACHE_PCT=92 /tmp/drive_addins status > /tmp/safe-cache.out
grep -qF "image cache is 92% full: restart the MPC" /tmp/safe-cache.out || { cat /tmp/safe-cache.out; exit 1; }
rm -rf /tmp/openmpc-pm; PM_CACHE_PCT=10 /tmp/drive_addins status > /tmp/safe-cache2.out
! grep -q "image cache" /tmp/safe-cache2.out
echo "safety OK"
# last: after it the next "rm -rf /media" fails in the container (cause not found), so nothing may follow it
fi # safety
if want arch; then
echo "== arch (offline fixture): the aarch64 zip on Gen2, the armv7 one otherwise, and no card when there is none"
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media; sh tests/devices/gen2.sh   # its own device: it used to reuse the one the previous section left, so ONLY=arch alone failed
rm -rf /tmp/openmpc-pm; PM_ARCH=aarch64 /tmp/drive_addins arch > /tmp/arch-64.out
grep -q "card 1: DU" /tmp/arch-64.out      # Dual only: Armonly has no aarch64 zip
! grep -q "card 1: AR\|card 2: DU" /tmp/arch-64.out
grep -q "\"id\":\"dual\"" /tmp/arch-64.out && ! grep -q "\"id\":\"armonly\"" /tmp/arch-64.out   # the web page leaves it out too
grep -q "apply_state 3" /tmp/arch-64.out   # the aarch64 zip downloaded and verified
rm -rf /tmp/openmpc-pm; /tmp/drive_addins arch 2 > /tmp/arch-32.out
grep -q "card 1: AR" /tmp/arch-32.out && grep -q "card 2: DU" /tmp/arch-32.out
grep -q "\"id\":\"armonly\"" /tmp/arch-32.out
grep -q "apply_state 4" /tmp/arch-32.out   # Dual'"'"'s armv7 zip is missing: the install fails
echo "arch OK"
fi # arch
if want web; then
echo "== web (offline fixture): the read-only page, its JSON, and a second instance taking the port over"
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh && sh tests/addins.sh && /tmp/drive_addins web > /tmp/web.out
grep -q "Content-Type: application/json" /tmp/web.out
grep -q "\"plugins\":\[{\"id\":" /tmp/web.out
grep -qF "\"apply\":\"\"" /tmp/web.out   # no apply under way
# roadmap item 3: while apply.sh runs (MPC stopped, its screen dark), the page says which step it is on, from apply.sh'"'"'s progress file
printf '"'"'#!/bin/sh\nsleep 30\n'"'"' > /tmp/apply.sh; sh /tmp/apply.sh & AP=$!
mkdir -p /tmp/openmpc-pm; printf '"'"'pid\t%s\n'"'"' $AP > /media/az01-internal/.openmpcpm-journal
printf '"'"'2\t5\tinstall\talpha-addin\t0.1.0\n'"'"' > /tmp/openmpc-pm/progress
/tmp/drive_addins web > /tmp/web-apply.out 2>&1 || true
kill $AP
grep -qF "\"apply\":\"2\\u00095\\u0009install\\u0009alpha-addin\\u00090.1.0\"" /tmp/web-apply.out || { grep -o "\"apply\":\"[^\"]*\"" /tmp/web-apply.out; echo "FAIL: apply progress"; exit 1; }
[ -f /media/az01-internal/.openmpcpm-journal ] || { echo "FAIL: the journal of a running apply was recovered"; exit 1; }
rm -f /media/az01-internal/.openmpcpm-journal /tmp/openmpc-pm/progress
grep -qF "if (S.apply)" /p/src/web_page.h
PM_MODEL="Akai Professional MPC Live III" /tmp/drive_addins web > /tmp/web-live3.out 2>&1 || true
grep -q "\"id\":\"alpha-addin\"" /tmp/web-live3.out && ! grep -q "\"id\":\"sample-only\"" /tmp/web-live3.out || { echo "the web page must hide an entry made for another MPC"; exit 1; }
grep -q "\"id\":\"sample-only\"" /tmp/web.out   # an unknown model hides nothing
grep -qF "\"model\":\"mpc-live-iii\"" /tmp/web-live3.out && grep -qF "\"model\":\"\"" /tmp/web.out || { echo "FAIL: the state names the model (Works for me, #65)"; exit 1; }
grep -qF "&report=" /p/src/web_page.h && grep -qF "/api/counts" /p/src/web_page.h   # Works for me opens the catalog site prefilled; counts from the signals service
grep -qF "pm-theme" /p/src/web_page.h && grep -qF "data-theme=dark" /p/src/web_page.h   # dark theme (#72): the toggle and the dark palette are in the page
! grep -q "\"id\":\"new-os-only\"" /tmp/web.out || { echo "min_os 3.10.1 must be hidden on MPC OS before 3.10.1"; exit 1; }
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/gen2-3101-vst2.sh && sh tests/addins.sh && /tmp/drive_addins web > /tmp/web-3101.out 2>&1 || true
grep -q "\"id\":\"new-os-only\"" /tmp/web-3101.out || { echo "min_os 3.10.1 must be offered on 3.10.1"; exit 1; }
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh && sh tests/addins.sh
grep -q "<h1>Plugin Manager</h1>" /tmp/web.out
grep -q "href=\"https://github.com/open-mpc/plugin-manager\"" /tmp/web.out && grep -q "github.com/\${esc(c.repo)}" /tmp/web.out && grep -q "\"version\":\"" /tmp/web.out   # #13: the version, the project link, a GitHub link per plugin
grep -q "^screen status: On your phone or computer: http://[0-9.]*:8790$" /tmp/web.out   # the address on the screen
grep -q "404 Not Found" /tmp/web.out
[ "$(grep -c "403 Forbidden" /tmp/web.out)" = 2 ]                  # no X-PM header; a foreign Origin
grep -q "\"queued\":1," /tmp/web.out && grep -q "\"id\":\"beta-addin\",[^}]*\"state\":\"q_install\"" /tmp/web.out   # the page queues like a card press
grep -q "\"targets\":\[{\"name\":" /tmp/web.out && grep -q "^no such drive" /tmp/web.out
grep -q "409 Conflict" /tmp/web.out && grep -q "^unknown plugin" /tmp/web.out && grep -q "^nothing queued" /tmp/web.out
grep -q "async function load" /tmp/web.out
[ "$(grep -c "GET /api/state:" /tmp/web.out)" = 3 ] && ! grep -q "no answer" /tmp/web.out   # the second instance answered after the first closed
echo "-- ROM uploads (the catalog snapshot: MPC Plaits on the fake MPC One, with user_files rules added)"
gcc $SAN -DFS_ANY=1 $LIVE -std=gnu11 -w src/manager.c tests/drive.c -lpthread -ldl -o /tmp/drive_web
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh
P="/media/az01-internal/Synths/poloq - VST - MPC Plaits"
echo '"'"'{"schema": 1, "id": "mpc-plaits", "version": "1.0.0", "user_files": [{"path": "roms", "label": "ROMs", "rules": [{"label": "Test ROM", "ext": [".bin"], "size": 4}]}]}'"'"' > "$P/mpc-plugin.json"
/tmp/drive_web webfiles > /tmp/webfiles.out
grep -q "\"id\":\"mpc-plaits\",[^}]*\"files\":1" /tmp/webfiles.out        # the page offers its files
grep -q "\"id\":\"acid\",[^}]*\"files\":0" /tmp/webfiles.out
grep -q "\[{\"name\":\"My ROM.bin\",\"size\":4}\]" /tmp/webfiles.out
[ "$(grep -c "this plugin has no such folder for your files" /tmp/webfiles.out)" = 2 ]   # other, acid
grep -q "^bad folder" /tmp/webfiles.out && grep -q "^that file name cannot be used" /tmp/webfiles.out && grep -q "^refused: not from this page" /tmp/webfiles.out
[ ! -e "$P/x.bin" ] && [ ! -e "$P/evil.bin" ] && [ -z "$(ls -A "$P/roms")" ]   # nothing escaped, the delete removed the file
echo "-- after an apply (the always-on server does not restart): the result clears the queue and shows by itself"
rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
sh tests/devices/mpc-one.sh && sh tests/addins.sh
/tmp/drive_addins afterapply > /tmp/afterapply.out 2>&1 || true
sed -n "/^AFTER-GO/,/^AFTER-RESULT/p" /tmp/afterapply.out > /tmp/after-go.out; sed -n "/^AFTER-RESULT/,\$p" /tmp/afterapply.out > /tmp/after-result.out
grep -qF "\"queued\":1," /tmp/after-go.out && ! grep -qF "Last apply" /tmp/after-go.out || { cut -c1-300 /tmp/after-go.out | tail -n 4; echo "FAIL: an old result was taken for this apply, or the item left the queue early"; exit 1; }
grep -qF "\"status\":\"Last apply: 1 done.\"" /tmp/after-result.out || { grep -o "\"status\":\"[^\"]*\"" /tmp/after-result.out; echo "FAIL: the server did not show the result by itself"; exit 1; }
grep -qF "\"queued\":0," /tmp/after-result.out || { grep -o "\"queued\":[0-9]*" /tmp/after-result.out; echo "FAIL: a finished item stays queued"; exit 1; }
echo "-- APPLY during a slow refresh (the page, then the screen): kept, and prepared when the refresh ends"
for how in "" screen; do
  rm -rf /media /sdcard /nvme /synths /data /tmp/openmpc-pm /tmp/pm-mounts; mkdir -p /media
  sh tests/devices/mpc-one.sh && sh tests/addins.sh
  PM_REFRESH_MS=3000 /tmp/drive_addins applyrefresh $how > /tmp/applyrefresh.out 2>&1 || true
  grep -qF "APPLYREFRESH state=3" /tmp/applyrefresh.out || { tail -n 4 /tmp/applyrefresh.out | cut -c1-300; echo "FAIL: APPLY during a refresh was lost ($how)"; exit 1; }
done
echo "web OK"
fi # web
if want splash; then
echo "-- update screen (src/splash.c): frames, rotation, no display"
gcc $SAN -std=gnu11 -Wall -Werror -Isrc src/splash.c -o /tmp/splash
gcc $SAN -std=gnu11 -Wall -Werror -Wno-unused-function -Isrc tests/screen_test.c -o /tmp/screen_test && /tmp/screen_test /tmp   # the full-screen Manager (src/screen.c): touch and frames
cc -std=gnu11 -include src/splash_drm.h -x c - -o /tmp/drmchk <<EOC   # our struct layouts and ioctl numbers == the kernel headers
#include <stdio.h>
#define P(n) printf("%lx\\n", (unsigned long)n);
int main(void) { P(DRM_IOCTL_MODE_GETRESOURCES) P(DRM_IOCTL_MODE_SETCRTC) P(DRM_IOCTL_MODE_GETENCODER) P(DRM_IOCTL_MODE_GETCONNECTOR) P(DRM_IOCTL_MODE_ADDFB) P(DRM_IOCTL_MODE_RMFB) P(DRM_IOCTL_MODE_CREATE_DUMB) P(DRM_IOCTL_MODE_MAP_DUMB) P(DRM_IOCTL_MODE_DESTROY_DUMB) P(DRM_IOCTL_SET_MASTER) P(DRM_IOCTL_DROP_MASTER) return 0; }
EOC
/tmp/drmchk > /tmp/drm.ours
printf "c04064a0\nc06864a2\nc01464a6\nc05064a7\nc01c64ae\nc00464af\nc02064b2\nc01064b3\nc00464b4\n641e\n641f\n" | cmp - /tmp/drm.ours
TB=$(printf "\t"); printf "model-72${TB}Model-72\n" > /tmp/names
/tmp/splash --ppm /tmp/l.ppm --size 1280x800 --names /tmp/names --state "2${TB}5${TB}install${TB}model-72${TB}1.0.0"
/tmp/splash --ppm /tmp/p.ppm --names /tmp/names --state "2${TB}5${TB}install${TB}model-72${TB}1.0.0"
python3 - <<EOP   # the portrait buffer, turned the way the panel shows it, is the landscape frame; the 90 degree rule as in force-shadow
def ppm(f):
    d = open(f, "rb").read(); h = d.split(b"\n", 3); w, ht = map(int, h[1].split()); return w, ht, h[3]
lw, lh, l = ppm("/tmp/l.ppm"); pw, ph, p = ppm("/tmp/p.ppm")
assert (lw, lh, pw, ph) == (1280, 800, 800, 1280)
for x, y in [(0, 0), (640, 400), (100, 700), (1279, 799), (300, 90)]:
    bx, by = y, ph - 1 - x
    assert l[(y * lw + x) * 3:(y * lw + x) * 3 + 3] == p[(by * pw + bx) * 3:(by * pw + bx) * 3 + 3], (x, y)
assert len(set(l[i:i + 3] for i in range(0, len(l), 3 * 97))) > 8   # text and the bar were drawn, not just a fill
EOP
# the panel mounting from the device tree: 90 (MPC X, X SE, XL) is drawn the other way up from 270 (every other model)
frame() { /tmp/splash --ppm "$1" --names /tmp/names --state "2${TB}5${TB}install${TB}model-72${TB}1.0.0"; }
/tmp/splash --ppm /tmp/r270.ppm --rot 270 --names /tmp/names --state "2${TB}5${TB}install${TB}model-72${TB}1.0.0"
! cmp -s /tmp/r270.ppm /tmp/p.ppm
rm -rf /tmp/dt; mkdir -p /tmp/dt/g1 "/tmp/dt/g2/dsi@fde20000/panel@0" /tmp/dt/usual
printf "\000\000\000\132" > /tmp/dt/g1/inmusic,panel-rotation
printf "\000\000\000\132" > "/tmp/dt/g2/dsi@fde20000/panel@0/rotation"
printf "\000\000\001\016" > /tmp/dt/usual/inmusic,panel-rotation
for d in g1 g2; do PM_SPLASH_DT=/tmp/dt/$d frame /tmp/dt.ppm; cmp /tmp/dt.ppm /tmp/r270.ppm || { echo "FAIL: panel rotation 90 ($d)"; exit 1; }; done
PM_SPLASH_DT=/tmp/dt/usual frame /tmp/dt.ppm; cmp /tmp/dt.ppm /tmp/p.ppm || { echo "FAIL: panel rotation 270"; exit 1; }
PM_SPLASH_DT=/tmp/dt/none frame /tmp/dt.ppm; cmp /tmp/dt.ppm /tmp/p.ppm || { echo "FAIL: no panel rotation"; exit 1; }
PM_SPLASH_ROT=90 PM_SPLASH_DT=/tmp/dt/g1 frame /tmp/dt.ppm; cmp /tmp/dt.ppm /tmp/p.ppm || { echo "FAIL: PM_SPLASH_ROT"; exit 1; }
for st in "1${TB}1${TB}remove${TB}x${TB}" "3${TB}3${TB}start${TB}${TB}" "1${TB}2${TB}register${TB}loc-0${TB}" "9${TB}2${TB}theme${TB}${TB}" "x" "0" "1${TB}0${TB}move${TB}${TB}" "1${TB}1${TB}install${TB}$(head -c 300 /dev/zero | tr "\0" W)${TB}1"; do
  /tmp/splash --ppm /tmp/x.ppm --state "$st"
done
! /tmp/splash --ppm /tmp/x.ppm --size 10x10 2>/dev/null
# Gen2: frames go to Akai'"'"'s splash as PNGs, always with --drop (it lets go of the display at once, so MPC can start at any time)
rm -rf /tmp/sp; mkdir -p /tmp/sp; : > /tmp/sp/sock
printf "#!/bin/sh\necho \"\$*\" >> /tmp/sp/ctl.log\n" > /tmp/sp/ctl; chmod +x /tmp/sp/ctl
printf "1${TB}2${TB}install${TB}model-72${TB}1.0.0\n" > /tmp/sp/progress
export PM_SPLASHCTL=/tmp/sp/ctl PM_SPLASH_SOCK=/tmp/sp/sock
/tmp/splash /tmp/sp/progress /tmp/names 2>/tmp/sp/err & SP=$!
sleep 2; rm /tmp/sp/progress
r=0; wait $SP || r=$?
[ "$r" = 0 ] && [ "$(grep -c "^show-image --drop /tmp/sp/screen.png$" /tmp/sp/ctl.log)" -ge 3 ] && [ "$(sort -u /tmp/sp/ctl.log | wc -l)" = 1 ] || { cat /tmp/sp/err /tmp/sp/ctl.log; echo "FAIL: az0x-splash frames"; exit 1; }
python3 - <<EOP   # a 1280x800 RGB PNG (stored deflate) whose pixels decode
import struct, zlib
d = open("/tmp/sp/screen.png", "rb").read(); assert d[:8] == b"\x89PNG\r\n\x1a\n"
w, h, bd, ct = struct.unpack(">IIBB", d[16:26]); assert (w, h, bd, ct) == (1280, 800, 8, 2)
i = d.index(b"IDAT"); n = struct.unpack(">I", d[i - 4:i])[0]; raw = zlib.decompress(d[i + 4:i + 4 + n])
assert len(raw) == 800 * (1 + 1280 * 3) and zlib.crc32(d[i:i + 4 + n]) == struct.unpack(">I", d[i + 4 + n:i + 8 + n])[0]
EOP
# MPC running (an older installer may start it): not a frame drawn, and a running screen stops at once
printf "1${TB}2${TB}install${TB}model-72${TB}1.0.0\n" > /tmp/sp/progress; : > /tmp/sp/ctl.log
sleep 30 & SL=$!; sleep 0.2
r=0; PM_SPLASH_MPC_EXE=$(readlink /proc/$SL/exe) /tmp/splash /tmp/sp/progress 2>/dev/null || r=$?; kill $SL; wait $SL 2>/dev/null || true
[ "$r" = 4 ] && [ ! -s /tmp/sp/ctl.log ] || { echo "FAIL: drew while MPC runs ($r)"; exit 1; }
PM_SPLASH_MPC_EXE=/tmp/sp/mpc /tmp/splash /tmp/sp/progress 2>/dev/null & SP=$!
sleep 1; cp "$(readlink -f /bin/sleep)" /tmp/sp/mpc; /tmp/sp/mpc 30 & SL=$!
for i in $(seq 30); do kill -0 $SP 2>/dev/null || break; sleep 0.1; done
! kill -0 $SP 2>/dev/null || { kill $SP; echo "FAIL: kept drawing after MPC started"; exit 1; }
kill $SL; wait $SL 2>/dev/null || true
# az0x-splashctl failing: gives up (3), apply.sh carries on without a screen
printf "#!/bin/sh\nexit 1\n" > /tmp/sp/ctl
r=0; /tmp/splash /tmp/sp/progress 2>/dev/null || r=$?; [ "$r" = 3 ] || { echo "FAIL: a failing splashctl ($r)"; exit 1; }
unset PM_SPLASHCTL PM_SPLASH_SOCK
r=0; /tmp/splash /tmp/no-such-progress 2>/tmp/splash.err || r=$?
[ "$r" = 3 ] && grep -q "no connected display" /tmp/splash.err   # no display (or one in use): gives up at once, apply.sh carries on
echo "splash OK"
fi # splash
'
