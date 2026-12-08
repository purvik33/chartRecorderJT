#!/bin/sh
# PR-40 software update rollback guard - runs before every recorder start
# (systemd ExecStartPre, see scripts/setup-kiosk.sh drop-in).
#
# After a software update the program writes update.pending ("0").
# Every start increments the count. If the new program has not confirmed a
# healthy run (it deletes update.pending after two minutes) by the 4th start,
# the previous program (recorder_ui.bak) is put back and update.rolledback is
# written so the restored program logs what happened.
#
# Usage: recorder-rollback.sh <directory holding recorder_ui>
# Never fails: a problem here must not stop the recorder from starting.

D="${1:-.}"
cd "$D" 2>/dev/null || exit 0
[ -f update.pending ] || exit 0

n=$(head -c 8 update.pending 2>/dev/null | tr -cd '0-9')
[ -n "$n" ] || n=0
n=$((n + 1))

if [ "$n" -le 3 ]; then
    echo "$n" > update.pending.tmp && mv -f update.pending.tmp update.pending
    sync
    exit 0
fi

if [ -x recorder_ui.bak ]; then
    # recorder_ui.bak stays as it is; a copy goes live in one rename
    if cp -f recorder_ui.bak recorder_ui.rb && chmod 755 recorder_ui.rb &&
       mv -f recorder_ui.rb recorder_ui; then
        echo "failed to start $((n - 1)) times" > update.rolledback
        logger -t recorder "software update rolled back to recorder_ui.bak"
    fi
fi
rm -f update.pending recorder_ui.rb
sync
exit 0
