#!/bin/sh
# Удаление патча Mr712: возвращает nextui.elf и settings.elf к тому,
# что стояло до патча (.before), иначе — к официальным файлам из порта.

SD="${SDCARD_PATH:-/mnt/SDCARD}"
PAK="$(cd "$(dirname "$0")" 2>/dev/null && pwd)"
[ -n "$PAK" ] || PAK="$SD/Tools/.nxredux"
LOG="$SD/Images/Bootlogo/Mr712_patch.log"
BIN="$SD/.system/bin/nextui.elf"
MINARCH="$SD/.system/bin/minarch.elf"
TOOLS="$SD/.system/paks/Tools"
SETPAK="$TOOLS/ Настройки.pak"
[ -d "$SETPAK" ] || SETPAK="$TOOLS/Settings.pak"
SETELF="$SETPAK/settings.elf"
LOGO_DIR="$SETPAK/bootlogo/brick"
DEV="/dev/mmcblk0p1"
PATCHER="$PAK/nxpatch"

log() { echo "$(date '+%Y-%m-%d %H:%M:%S') $*" >> "$LOG"; }

log "=== remove"

# --- переезд со старой установки «через Порты» ---
OLDPAK="$SD/Roms/Ports (PORTS)/.ports/nxredux-mr712"
if [ -d "$OLDPAK" ] && [ "$OLDPAK" != "$PAK" ]; then
	for f in nextui.elf.before settings.elf.before minarch.elf.before bootlogo_before.bmp; do
		if [ -f "$OLDPAK/$f" ] && [ ! -f "$PAK/$f" ]; then
			cp "$OLDPAK/$f" "$PAK/$f" 2>> "$LOG" && log "бэкап $f перенесён из старой папки порта"
		fi
	done
	rm -rf "$OLDPAK" 2>> "$LOG"
	rm -f "$SD/Roms/Ports (PORTS)/NX REDUX Mr712 Patch.sh" "$SD/Roms/Ports (PORTS)/NX Redux Patch.sh" 2>> "$LOG"
	rmdir "$SD/Roms/Ports (PORTS)/.ports" 2>/dev/null
	log "старая установка в «Портах» удалена"
fi

restore() { # $1 = current, $2 = .before, $3 = .orig, $4 = keep backup
	if [ -f "$2" ]; then
		# не заливаем старый бэкап поверх свежего файла (например после
		# обновления прошивки): восстанавливаем только свой пропатченный
		if ! grep -q 'Mr712RU' "$1" 2>/dev/null && ! grep -q 'Mr712MENU' "$1" 2>/dev/null; then
			log "$(basename "$1"): патча нет (обновление прошивки?) — файл не трогаем"
			return 0
		fi
		cp "$2" "$1" && sync
		[ "$4" = "1" ] || rm -f "$2"
		log "восстановлен $(basename "$1") из $(basename "$2")"
		return 0
	fi
	if grep -q 'Mr712RU' "$1" 2>/dev/null; then
		if [ -f "$3" ]; then
			cp "$3" "$1" && sync && log "восстановлен $(basename "$1") из $(basename "$3")"
			return 0
		fi
	fi
	log "$(basename "$1"): восстанавливать нечего"
	return 0
}

restore "$BIN" "$PAK/nextui.elf.before" "$PAK/nextui.elf.orig"
if [ -f "$SETELF" ]; then
	if grep -q 'Mr712RU' "$SETELF" 2>/dev/null || grep -q 'Mr712MENU' "$SETELF" 2>/dev/null; then
		# settings.elf.before не удаляем: из него install.sh собирает перевод заново.
		# Пункта «NX Redux Patch» в настройках больше нет — restore его не возвращает.
		restore "$SETELF" "$PAK/settings.elf.before" "$PAK/settings.elf.orig" 1
	else
		log "settings.elf: патча нет (обновление прошивки?) — файл не трогаем"
	fi
fi
if [ -f "$MINARCH" ]; then
	restore "$MINARCH" "$PAK/minarch.elf.before" "$PAK/minarch.elf.orig"
fi

# вернуть папке штатное имя, если снимаем патч вместе с ней
if [ -d "$TOOLS/ Настройки.pak" ] && [ ! -d "$TOOLS/Settings.pak" ]; then
	if mv "$TOOLS/ Настройки.pak" "$TOOLS/Settings.pak" 2>> "$LOG"; then
		log "папка настроек: обратно Settings.pak"
	fi
fi

# названия инструментов: вернуть исходный Tools/map.txt
MAPDST="$SD/Tools/map.txt"
MAPORIG="$SD/Tools/map.txt.orig"
if [ -f "$MAPORIG" ]; then
	if [ -s "$MAPORIG" ]; then
		if cp "$MAPORIG" "$MAPDST"; then
			sync
			log "map.txt: исходные названия восстановлены"
		fi
	else
		rm -f "$MAPDST" && sync && log "map.txt: удалён"
	fi
	rm -f "$MAPORIG"
elif [ -f "$PAK/tools_map.txt" ] && [ -f "$MAPDST" ]; then
	awk -F'\t' 'NR==FNR { skip[$1]=1; next } !($1 in skip)' "$PAK/tools_map.txt" "$MAPDST" > /tmp/nx_tools_map.txt 2>> "$LOG"
	if [ -s /tmp/nx_tools_map.txt ]; then
		cp /tmp/nx_tools_map.txt "$MAPDST" && sync && log "map.txt: записи патча удалены"
	else
		rm -f "$MAPDST" && sync && log "map.txt: удалён"
	fi
	rm -f /tmp/nx_tools_map.txt
fi
rm -f "$MAPDST.bak"

# штатный launch.sh настроек: вернуть строку cd без кавычек (её меняли старые версии)
if [ -f "$SETPAK/launch.sh" ] && grep -qx 'cd "$(dirname "$0")"' "$SETPAK/launch.sh" 2>/dev/null; then
	sed -i 's|^cd "$(dirname "$0")"$|cd $(dirname "$0")|' "$SETPAK/launch.sh" 2>> "$LOG" && log "launch.sh настроек: строка cd возвращена"
fi

# логотип «без подписи», который патч добавлял в список Settings
if [ -d "$LOGO_DIR" ] && [ -f "$LOGO_DIR/Big.bmp" ] && [ -f "$PAK/Big.bmp" ]; then
	if cmp -s "$LOGO_DIR/Big.bmp" "$PAK/Big.bmp"; then
		rm -f "$LOGO_DIR/Big.bmp" && sync && log "логотип из списка Settings убран"
	fi
fi

# логотип загрузчика
if [ -f "$PAK/bootlogo_before.bmp" ]; then
	MNT="$(awk -v d="$DEV" '$1==d {print $2; exit}' /proc/mounts)"
	OURS=0
	if [ -z "$MNT" ]; then
		MNT="/mnt/bootlogo_apply"
		mkdir -p "$MNT"
		if mount -t vfat "$DEV" "$MNT" >> "$LOG" 2>&1; then
			OURS=1
		else
			log "ВНИМАНИЕ: не смонтировать $DEV"
			MNT=""
		fi
	fi
	if [ -n "$MNT" ]; then
		cp "$PAK/bootlogo_before.bmp" "$MNT/bootlogo.bmp" 2>> "$LOG" && log "логотип восстановлен"
		sync
		[ "$OURS" = "1" ] && umount "$MNT" >> "$LOG" 2>&1
	fi
fi

# логотипы в списке Settings: убран только добавленный патчем (см. выше)

log "готово, перезагрузка"
# --- speaker guard: остановить, убрать автозапуск и вернуть усилитель ---
SPKG="$SD/.system/bin/spkguard"
AUTO="$SD/.userdata/tg5040/auto.sh"
AUTOBAK="$PAK/auto.sh.before"
killall spkguard 2>/dev/null
sleep 1
if [ -f "$AUTO" ] && grep -q '^# >>> nxredux spkguard >>>$' "$AUTO"; then
	if [ -f "$AUTOBAK" ]; then
		if cp "$AUTOBAK" "$AUTO" 2>> "$LOG"; then log "auto.sh: возвращён исходный файл"; fi
	else
		awk '/^# >>> nxredux spkguard >>>$/{s=1;next} /^# <<< nxredux spkguard <<<$/{s=0;next} !s{print}' "$AUTO" > /tmp/nx_auto_rem.txt
		if mv -f /tmp/nx_auto_rem.txt "$AUTO" 2>> "$LOG"; then log "auto.sh: блок spkguard удалён"; fi
	fi
	chmod +x "$AUTO" 2>/dev/null
fi
rm -f "$AUTOBAK" "$SPKG" "$SPKG.new" /tmp/spkguard.muted
if [ -e /sys/class/speaker/mute ]; then
	echo 0 > /sys/class/speaker/mute 2>/dev/null
fi

sync
sleep 1
reboot
