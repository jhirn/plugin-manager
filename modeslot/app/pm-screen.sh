#!/bin/sh
# Plugin Manager app, MPC OS 3.11 and later: the Manager full screen, with MPC stopped meanwhile. The "Plugin Manager" launcher
# tile in MENU (pm-app-start.sh puts it there) runs this. Akai's launchers get no screen while MPC runs, so:
#   pm-screen.sh        check that the Manager's daemon runs, then start the next one in a unit of its own (openmpc-pm-screen: one at a time)
#   pm-screen.sh run    stop MPC and draw the Manager until EXIT
#   pm-screen.sh back   start MPC again. systemd runs it whenever "run" ends, also when it crashed or was killed
D=$(cd "$(dirname "$0")" && pwd)
U=openmpc-pm-screen
log() { echo "pm-screen: $*" >&2; }
# the Manager's own scripts stop and start MPC themselves (src/manager.c: apply.sh, patch-run.sh)
applying() { grep -qsE 'openmpc-pm/(apply|patch-run)\.sh' /proc/[0-9]*/cmdline; }

case "${1:-}" in
run)
    sync
    systemctl stop acvs
    exec "$D/openmpc-pm-splash" --page
    ;;
back)
    if applying; then log "an APPLY is at work: it starts MPC when it is done"; exit 0; fi
    systemctl is-active -q acvs || systemctl start --no-block acvs
    ;;
*)
    if applying; then log "an APPLY is at work"; exit 0; fi
    sh "$D/pm-app-start.sh" || { log "the Manager does not start: MPC is left alone"; exit 1; }
    systemctl reset-failed "$U" 2>/dev/null
    exec systemd-run --unit="$U" --collect --quiet --property=ExecStopPost="/bin/sh '$D/pm-screen.sh' back" /bin/sh "$D/pm-screen.sh" run
    ;;
esac
