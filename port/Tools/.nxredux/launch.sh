#!/bin/sh
# NX Redux Patch — установка/удаление русского перевода.
# Лежит в Tools/.nxredux; запускается из «Настроек» (пункт NX Redux Patch)
# или из ярлыка Tools/NX Redux Patch.pak, пока пункта в настройках нет.
# Раскладка кнопок берётся из настроек системы (Button layout / Hint labels).

SD="${SDCARD_PATH:-/mnt/SDCARD}"
HERE="$(cd "$(dirname "$0")" 2>/dev/null && pwd)"
[ -n "$HERE" ] || HERE="$SD/Tools/.nxredux"
PAK="$HERE"
LOG="$SD/Images/Bootlogo/Mr712_patch.log"
MENU="$PAK/mr712menu"
CFG="$SD/.userdata/shared/minuisettings.txt"
export SDCARD_PATH="$SD"
export LD_LIBRARY_PATH="/usr/trimui/lib:${LD_LIBRARY_PATH}"

log() { echo "$(date '+%Y-%m-%d %H:%M:%S') $*" >> "$LOG"; }

# на FAT/exFAT exec-биты могут потеряться
chmod +x "$PAK/mr712menu" "$PAK/nxpatch" "$PAK/update.sh" \
	"$PAK/install.sh" "$PAK/remove.sh" 2>/dev/null

bl="$(grep -m1 '^buttonlayout=' "$CFG" 2>/dev/null | cut -d= -f2)"
hl="$(grep -m1 '^hintlabels=' "$CFG" 2>/dev/null | cut -d= -f2)"
if [ "$bl" = "1" ]; then
	conf=0; cancel=1
	if [ "$hl" = "1" ]; then hint=b; else hint=a; fi
else
	conf=1; cancel=0; hint=a
fi
log "layout: buttonlayout=$bl hintlabels=$hl -> confirm=$conf cancel=$cancel hint=$hint"

if [ ! -x "$MENU" ]; then
	log "ОШИБКА: нет $MENU"
	exit 0
fi

"$MENU" "$PAK" "$conf" "$cancel" "$hint"
rc=$?
log "menu rc=$rc"
exit 0
