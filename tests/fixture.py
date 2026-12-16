#!/usr/bin/env python3
"""The offline addin fixture for tests/run.sh: three addin packages made with mpc-vst-plugins' release_addin.py from
stand-in files (a fake ELF, a conf), and a catalog.json listing them with file:// downloads, in vst/build/tests/.
alpha and gamma are also "installed" by tests/addins.sh (alpha older and removable, gamma by hand); beta is new."""
import hashlib, json, os, subprocess, sys, tempfile

here = os.path.dirname(os.path.abspath(__file__))
root = os.path.dirname(here)
mv = os.environ.get("MPC_VST", os.path.join(root, "..", ".."))
out = os.path.join(root, "vst", "build", "tests")
os.makedirs(out, exist_ok=True)
ADDINS = [("alpha-addin", "Alpha addin", "0.1.0"), ("beta-addin", "Beta addin", "1.2.0"), ("gamma-addin", "Gamma addin", "0.3.0")]
plugins = []
for aid, name, ver in ADDINS:
    base = aid.replace("-", "_")
    with tempfile.TemporaryDirectory() as d:
        open(os.path.join(d, "addin.manifest"), "w").write(
            'ADDIN_ID=%s\nADDIN_NAME="%s"\nADDIN_SO=%s.so\nADDIN_CONF=%s.conf\nADDIN_FILES=""\n' % (aid, name, base, base))
        hdr = bytearray(b"\x7fELF" + bytes(16))
        hdr[18:20] = (40).to_bytes(2, "little")   # armv7
        open(os.path.join(d, base + ".so"), "wb").write(bytes(hdr) + b"\0GLIBC_2.30\0")
        open(os.path.join(d, base + ".conf"), "w").write("# settings\n")
        subprocess.run([sys.executable, os.path.join(mv, "tools", "release_addin.py"), "--dir", d, "--version", ver,
                        "--repo", "acme/mpc-addin-" + aid, "--license", "MIT", "--about", "A stand-in addin for the tests.",
                        "-o", out], check=True, stdout=subprocess.DEVNULL)
    zpath = os.path.join(out, "%s-%s-mpc-armv7.zip" % (name.replace(" ", "-"), ver))
    data = open(zpath, "rb").read()
    plugins.append({"id": aid, "name": name, "author": "acme", "repo": "acme/mpc-addin-" + aid, "kind": "addin",
                    "license": "MIT", "summary": "A stand-in addin for the tests.", "style": "utility", "tags": ["test"],
                    "distribution": "release", "latest": ver,
                    "versions": [{"version": ver, "size": len(data), "sha256": hashlib.sha256(data).hexdigest(),
                                  "url": "file:///p/vst/build/tests/" + os.path.basename(zpath), "channel": "stable",
                                  "date": "2026-01-01", "yanked": False}]})
# an addin zip for local-plugins, not in the catalog: its library has a header the installer accepts, so it can really be installed
with tempfile.TemporaryDirectory() as d:
    open(os.path.join(d, "addin.manifest"), "w").write('ADDIN_ID=delta-addin\nADDIN_NAME="Delta addin"\nADDIN_SO=delta_addin.so\nADDIN_CONF=""\nADDIN_FILES=""\n')
    hdr = bytearray(b"\x7fELF\x01\x01\x01" + bytes(13))   # 32-bit little-endian
    hdr[16:18], hdr[18:20] = (3).to_bytes(2, "little"), (40).to_bytes(2, "little")   # a shared library, ARM
    open(os.path.join(d, "delta_addin.so"), "wb").write(bytes(hdr) + b"\0GLIBC_2.30\0")
    subprocess.run([sys.executable, os.path.join(mv, "tools", "release_addin.py"), "--dir", d, "--version", "1.0.0",
                    "--repo", "acme/mpc-addin-delta", "--license", "MIT", "--about", "A local addin zip for the tests.",
                    "-o", out], check=True, stdout=subprocess.DEVNULL)
# a plugin (not an addin) whose package needs a symbolic link (MODES line "l"): refused on a drive that cannot store links
import zipfile
lz = os.path.join(out, "Linky-1.0.0-mpc-armv7.zip")
with zipfile.ZipFile(lz, "w") as z:
    for name, body in (("install.sh", "#!/bin/sh\nexit 0\n"), ("uninstall.sh", "#!/bin/sh\nexit 0\n"),
                       ("MODES", "x\tinstall.sh\nl\tlib/a.so\tb.so\n"), ("mpc-plugin.json", '{"folder": "portable/acme - VST - Linky"}\n')):
        z.writestr("Linky-1.0.0/" + name, body)
# a zip of the plugin the fake MPC One already has (mpc-plaits), put in local-plugins: its card must be INSTALLED (#782)
with zipfile.ZipFile(os.path.join(out, "Plaits-local.zip"), "w") as z:
    for name, body in (("install.sh", "#!/bin/sh\nexit 0\n"), ("uninstall.sh", "#!/bin/sh\nexit 0\n"),
                       ("mpc-plugin.json", '{"schema": 1, "id": "mpc-plaits", "version": "1.0.0"}\n')):
        z.writestr("Plaits-1.0.0/" + name, body)
data = open(lz, "rb").read()
plugins.append({"id": "linky", "name": "Linky", "author": "acme", "repo": "acme/mpc-vst-linky", "kind": "instrument",
                "license": "MIT", "summary": "A stand-in plugin whose package needs a symbolic link.", "style": "utility", "tags": ["test"],
                "distribution": "release", "latest": "1.0.0",
                "versions": [{"version": "1.0.0", "size": len(data), "sha256": hashlib.sha256(data).hexdigest(),
                              "url": "file:///p/vst/build/tests/" + os.path.basename(lz), "channel": "stable",
                              "date": "2026-01-01", "yanked": False}]})
# the zip for the device: "Dual" has a (missing) armv7 zip and a real aarch64 one, "Armonly" only an armv7 one (nothing to install on Gen2)
base = "file:///p/vst/build/tests/"
sha = hashlib.sha256(data).hexdigest()
for name, date, assets in (("Dual", "2026-02-01", {"armv7": {"url": base + "missing-armv7.zip", "sha256": "0" * 64, "size": 1},
                                                    "aarch64": {"url": base + os.path.basename(lz), "sha256": sha, "size": len(data)}}),
                           ("Armonly", "2026-01-01", {"armv7": {"url": base + os.path.basename(lz), "sha256": sha, "size": len(data)}})):
    plugins.append({"id": name.lower(), "name": name, "author": "acme", "repo": "acme/mpc-vst-" + name.lower(), "kind": "effect",
                    "license": "MIT", "summary": "A stand-in for the per-architecture zips.", "style": "utility", "tags": ["test"],
                    "distribution": "release", "latest": "1.0.0",
                    "versions": [{"version": "1.0.0", "size": 1, "sha256": "0" * 64, "url": base + "missing-armv7.zip", "assets": assets,
                                  "channel": "stable", "date": date, "yanked": False}]})

# M3: a package whose install.sh fails after writing part of its folder (rolled back), one built for the other architecture (refused before
# MPC stops) and one whose zip has a "../" name (refused before unpacking). All effects, older than Dual/Armonly so the cards keep their order.
def pkg(name, files, date):
    zp = os.path.join(out, "%s-1.0.0-mpc-armv7.zip" % name)
    with zipfile.ZipFile(zp, "w") as z:
        for fn, body in files:
            z.writestr(fn, body)
    d = open(zp, "rb").read()
    plugins.append({"id": name.lower(), "name": name, "author": "acme", "repo": "acme/mpc-vst-" + name.lower(), "kind": "effect",
                    "license": "MIT", "summary": "A stand-in for a failing package.", "style": "utility", "tags": ["test"],
                    "distribution": "release", "latest": "1.0.0",
                    "versions": [{"version": "1.0.0", "size": len(d), "sha256": hashlib.sha256(d).hexdigest(),
                                  "url": base + os.path.basename(zp), "channel": "stable", "date": date, "yanked": False}]})
FAIL_SH = ('#!/bin/sh\nwhile [ $# -gt 0 ]; do [ "$1" = -t ] && T=$2; shift; done\n'
           'mkdir -p "$T/Faily dir" && echo partial > "$T/Faily dir/partial" && echo "disk full" && exit 3\n')
# a package whose installer stages its new folder beside the old one (as every install.sh since 2026-09-29) and then hangs: the tests cut
# the apply off there (a power cut) and check the next start puts things right
SLOW_SH = ('#!/bin/sh\nwhile [ $# -gt 0 ]; do [ "$1" = -t ] && T=$2; shift; done\n'
           'STAGE="$T/.Slowy dir.new"; mkdir -p "$STAGE" && echo new > "$STAGE/new" && sleep 60\n')
pkg("Slowy", [("Slowy-1.0.0/install.sh", SLOW_SH), ("Slowy-1.0.0/uninstall.sh", "#!/bin/sh\nexit 0\n"),
              ("Slowy-1.0.0/mpc-plugin.json", '{"folder": "portable/Slowy dir", "arch": "armv7"}\n')], "2025-02-15")
pkg("Faily", [("Faily-1.0.0/install.sh", FAIL_SH), ("Faily-1.0.0/uninstall.sh", "#!/bin/sh\nexit 0\n"),
              ("Faily-1.0.0/mpc-plugin.json", '{"folder": "portable/Faily dir", "arch": "armv7"}\n')], "2025-03-01")
pkg("Wrongarch", [("Wrongarch-1.0.0/install.sh", "#!/bin/sh\nexit 0\n"), ("Wrongarch-1.0.0/uninstall.sh", "#!/bin/sh\nexit 0\n"),
                  ("Wrongarch-1.0.0/mpc-plugin.json", '{"arch": "aarch64"}\n')], "2025-02-01")
pkg("Newlib", [("Newlib-1.0.0/install.sh", "#!/bin/sh\nexit 0\n"), ("Newlib-1.0.0/mpc-plugin.json", '{"arch": "armv7", "max_glibc": "9.99"}\n')], "2024-12-01")
pkg("Oldos", [("Oldos-1.0.0/install.sh", "#!/bin/sh\nexit 0\n"), ("Oldos-1.0.0/mpc-plugin.json", '{"arch": "armv7", "os_compat": ["2.x"]}\n')], "2024-11-01")
pkg("Evil", [("Evil-1.0.0/install.sh", "#!/bin/sh\nexit 0\n"), ("Evil-1.0.0/../escape.txt", "x")], "2025-01-01")
# #10: a package whose manifest folder holds a JSON escape (written by a tool that escapes non-ASCII): the plugin folder is "πToniC"
pkg("PiToniC", [("PiToniC-1.0.0/install.sh", "#!/bin/sh\nexit 0\n"), ("PiToniC-1.0.0/uninstall.sh", "#!/bin/sh\nexit 0\n"),
                ("PiToniC-1.0.0/mpc-plugin.json", json.dumps({"folder": "portable/\u03c0ToniC", "arch": "armv7"}) + "\n")], "2024-10-01")
# #22: Machinemodule's shape: twin-a lists the VST uid in the catalog, twin-b (its Gen2 build) does not but its package ships the same uid; twin-b is installed (tests/run.sh, section regress)
for tid, tname in (("twin-a", "Twin A"), ("twin-b", "Twin B")):
    pkg(tname.replace(" ", ""), [(tname.replace(" ", "") + "-1.0.0/install.sh", "#!/bin/sh\nexit 0\n")], "2024-09-01")
    plugins[-1].update({"id": tid, "name": tname})
    if tid == "twin-a": plugins[-1]["components"] = [{"uid": "TWN1", "name": tname}]   # only the first lists the uid, as machinemodule does (the Gen2 entry does not)
import copy
so = copy.deepcopy(plugins[0])   # an entry made for another MPC (the catalog's "devices"): hidden when the model is known and not listed
so.update({"id": "sample-only", "name": "Sample only addin", "devices": ["mpc-sample"]})
plugins.append(so)
mo = copy.deepcopy(plugins[0])   # an entry whose author supports only MPC OS 3.10.1+ (the catalog's "min_os"): hidden on older MPC OS
mo.update({"id": "new-os-only", "name": "New OS only addin", "min_os": "3.10.1"})
plugins.append(mo)
json.dump({"schema": 1, "plugins": plugins}, open(os.path.join(out, "catalog.json"), "w"), indent=1)
# free closed-source plugins (tests/run.sh, section closed; "Closedg2" has a 64-bit build only): catalog-closed.json beside a catalog.json, in a folder of their own so that no
# other section lists them. "Closedy" is new, "Closedold" is installed in an older version; "Openy" is an ordinary open plugin.
cdir = os.path.join(out, "closed")
os.makedirs(cdir, exist_ok=True)
def centry(name, version, date, kind, closed):
    zp = os.path.join(cdir, "%s-%s-mpc-armv7.zip" % (name, version))
    with zipfile.ZipFile(zp, "w") as z:
        for fn, body in (("install.sh", "#!/bin/sh\nexit 0\n"), ("uninstall.sh", "#!/bin/sh\nexit 0\n"),
                         ("mpc-plugin.json", json.dumps({"id": name.lower(), "version": version, "folder": "acme - VST - " + name,
                                                         **({"source": "closed"} if closed else {})}) + "\n")):
            z.writestr("%s-%s/%s" % (name, version, fn), body)
    d = open(zp, "rb").read()
    ver = {"version": version, "size": len(d), "sha256": hashlib.sha256(d).hexdigest(), "url": base + "closed/" + os.path.basename(zp),
           "channel": "stable", "date": date, "yanked": False}
    e = {"id": name.lower(), "name": name, "author": "acme", "repo": "acme/mpc-vst-" + name.lower(), "kind": kind, "license": "MIT",
         "summary": "A stand-in %s plugin for the closed-source tests, with a summary long enough to wrap." % ("closed" if closed else "open"),
         "style": "utility", "tags": ["test"], "distribution": "release", "latest": version, "min_os": "3.10.1", "versions": [ver]}
    if closed:
        e.update({"source": "closed", "license": "LicenseRef-Freeware"})
        ver["flags"] = ["network", "runs programs"] if name == "Closedy" else []
    return e
def gen2only(e):   # as catalog_build.py writes a 64-bit-only version: the one zip under assets.aarch64, and gen2_only
    v = e["versions"][0]
    v.update({"assets": {"aarch64": {k: v[k] for k in ("url", "sha256", "size")}}, "gen2": True, "gen2_only": True})
    return e
json.dump({"schema": 1, "plugins": [centry("Openy", "1.0.0", "2026-03-01", "instrument", False)]}, open(os.path.join(cdir, "catalog.json"), "w"), indent=1)
json.dump({"schema": 1, "plugins": [centry("Closedy", "1.0.0", "2026-02-01", "instrument", True), centry("Closedold", "1.0.0", "2026-01-01", "effect", True),
                                    gen2only(centry("Closedg2", "1.0.0", "2026-01-15", "instrument", True)),
                                    centry("Openy", "1.0.0", "2026-01-01", "instrument", True)]},   # an id the open catalog has: left out
          open(os.path.join(cdir, "catalog-closed.json"), "w"), indent=1)
# patches.json: one patch whose script reports a stock device, one whose script does not match its checksum, one for another CPU
stock = ("#!/bin/sh\nM=/tmp/fx-patch-marker\n"
         "case \"$1\" in status) echo human text; if [ -e $M ]; then echo \"STATE state=patched supported=1 backup=1\"; "
         "else echo \"STATE state=stock supported=1 backup=0\"; fi ;;\n"
         "install) [ \"$2\" = --confirmed ] || exit 3; echo installing; : > $M ;;\n"
         "uninstall) [ \"$2\" = --confirmed ] || exit 3; echo removing; rm -f $M ;;\n*) exit 2 ;; esac\n")
open(os.path.join(out, "patch-stock.sh"), "w").write(stock)
open(os.path.join(out, "patch-evil.sh"), "w").write("#!/bin/sh\necho changed > /tmp/patch-evil-ran\n")
# a companion (also_installs of fx-restart): /tmp/fx-comp-old makes it an older install, /tmp/fx-comp-fail makes its install fail
comp = ("#!/bin/sh\nM=/tmp/fx-comp-marker\n"
        "case \"$1\" in status) if [ -e $M ]; then echo \"STATE state=patched supported=1\"; elif [ -e /tmp/fx-comp-old ]; then "
        "echo \"STATE state=old-patch supported=1\"; else echo \"STATE state=stock supported=1\"; fi ;;\n"
        "install) [ \"$2\" = --confirmed ] || exit 3; if [ -e /tmp/fx-comp-fail ]; then echo \"could not install\"; exit 1; fi; rm -f /tmp/fx-comp-old; : > $M ;;\n"
        "uninstall) [ \"$2\" = --confirmed ] || exit 3; rm -f $M ;;\n*) exit 2 ;; esac\n")
open(os.path.join(out, "patch-comp.sh"), "w").write(comp)
# the Addin Restore stand-in (installing an addin on aarch64 installs it first): /tmp/fx-restore-fail makes its install fail
rest = comp.replace("fx-comp-marker", "fx-restore-marker").replace("fx-comp-old", "fx-restore-old").replace("fx-comp-fail", "fx-restore-fail")
open(os.path.join(out, "patch-restore.sh"), "w").write(rest)
def pat(i, title, script, sha, arch, restarts=False):
    return {"id": i, "title": title, "summary": "A fixture patch that changes nothing. " * 6, "author": "tests", "license": "MIT", "docs": "x",
            "script": {"url": base + script, "sha256": sha},
            "supports": {"os": "MPC OS fixture", "arch": arch}, "modifies": ["/usr/bin/MPC", "/etc/x"], "backup": "/tmp/bk",
            "restarts_mpc": restarts, "reversible": True}
sh_ = hashlib.sha256(stock.encode()).hexdigest()
json.dump({"schema": 1, "patches": [
    pat("fx-stock", "Fixture stock", "patch-stock.sh", sh_, "armv7l,aarch64,x86_64"),
    pat("fx-evil", "Fixture bad checksum", "patch-evil.sh", "0" * 64, "armv7l,aarch64,x86_64"),
    pat("fx-arm", "Fixture other CPU", "patch-stock.sh", sh_, "mips"),
    dict(pat("fx-restart", "Fixture restarting", "patch-stock.sh", sh_, "armv7l,aarch64,x86_64", True),
         also_installs={"x86_64": ["fx-comp"], "aarch64": ["fx-comp"], "armv7l": ["fx-comp"]}),
    pat("fx-comp", "Fixture companion: keeps it", "patch-comp.sh", hashlib.sha256(comp.encode()).hexdigest(), "armv7l,aarch64,x86_64"),
    pat("addin-restore", "Fixture Addin Restore", "patch-restore.sh", hashlib.sha256(rest.encode()).hexdigest(), "aarch64,x86_64")]},
    open(os.path.join(out, "patches.json"), "w"), indent=1)
# the catalog the device runs browse: tests/catalog-snapshot.json (a frozen extract of the live one, tests/snapshot_catalog.py) with every
# download pointed at one stand-in package, so no test reads the network
sz = os.path.join(out, "Standin-1.0.0.zip")
with zipfile.ZipFile(sz, "w") as z:
    for name, body in (("install.sh", "#!/bin/sh\nexit 0\n"), ("uninstall.sh", "#!/bin/sh\nexit 0\n"), ("mpc-plugin.json", "{}\n")):
        z.writestr(zipfile.ZipInfo("Standin-1.0.0/" + name, (2026, 1, 1, 0, 0, 0)), body)
sd = open(sz, "rb").read()
stand = {"url": base + "Standin-1.0.0.zip", "sha256": hashlib.sha256(sd).hexdigest(), "size": len(sd)}
snap = json.load(open(os.path.join(here, "catalog-snapshot.json")))
for p in snap["plugins"]:
    for v in p["versions"]:
        v.update(stand)
        for a in (v.get("assets") or {}).values(): a.update(stand)
json.dump(snap, open(os.path.join(out, "catalog-live.json"), "w"), indent=1)
json.dump({"schema": 1, "patches": []}, open(os.path.join(out, "patches-live.json"), "w"))
# a thumbnail pack (DESIGN 6c) for this PM_VERSION: two small skins "as released" (tests/run.sh copies them into the fake plugin folder) and the
# pack vst/thumbs_pack.py makes against a rebuild that adds one id, changes TUI.json and adds an image
import re, shutil, subprocess
ver = re.search(r'#define PM_VERSION "([^"]+)"', open(os.path.join(here, "..", "src", "manager.c")).read()).group(1)
tsk = os.path.join(out, "thumbs-skins")
shutil.rmtree(tsk, ignore_errors=True)
for side, extra in (("old", False), ("new", True)):
    for t in ("dark", "light"):
        d = os.path.join(tsk, side, "Plugin Skins." + t)
        os.makedirs(os.path.join(d, "browser_images"))
        open(os.path.join(d, ".theme"), "w").write(t + "\n")
        open(os.path.join(d, "openmpc_shots.txt"), "w").write("alpha-addin\n" + ("beta-addin\n" if extra else ""))
        open(os.path.join(d, "TUI.json"), "w").write('{"theme": "%s", "shots": %d}\n' % (t, 2 if extra else 1))
        open(os.path.join(d, "sh_keep.png"), "wb").write(b"keep-" + t.encode())
        open(os.path.join(d, "browser_images", "tile.png"), "wb").write(b"tile")
        if extra: open(os.path.join(d, "sh_new_beta.png"), "wb").write(b"beta-" + t.encode())
        if extra: open(os.path.join(d, "sh_shot_beta.png"), "wb").write(b"the same screenshot in both themes")   # goes in common/
subprocess.check_call([sys.executable, os.path.join(here, "..", "vst", "thumbs_pack.py"), os.path.join(tsk, "old"), os.path.join(tsk, "new"), out,
                       "--version", ver, "--rev", "202611300001"], stdout=subprocess.DEVNULL)
print("fixture: %d packages and a %d-entry catalog snapshot in %s" % (len(plugins), len(snap["plugins"]), out))
