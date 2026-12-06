#!/bin/sh
# NX Redux Patch — проверка и установка обновлений с GitHub.
# Вызывается из mr712menu: update.sh check | update.sh install
#
# check:   0 — есть версия новее, 1 — уже последняя, 2 — ошибка сети/разбора
# install: 0 — обновление установлено, иначе ошибка
#
# Ничего из NX Redux в архиве не лежит: для HTTPS берём wget с карты
# (.system/shared/bin/wget), для распаковки — 7zzs.aarch64 оттуда же.

SD="${SDCARD_PATH:-/mnt/SDCARD}"
PAK="$(cd "$(dirname "$0")" 2>/dev/null && pwd)"
[ -n "$PAK" ] || PAK="$SD/Tools/.nxredux"
LOG="$SD/Images/Bootlogo/Mr712_patch.log"
SHARED="$SD/.system/shared/bin"
API="https://api.github.com/repos/byMr712/NXPatch-TrimuiBrickPro/releases/latest"
TMP_JSON="/tmp/nx_patch_release.json"
TMP_ZIP="$SD/.nxpatch_update.zip"
STG="$SD/Tools/.nxupdate"
MODE="${1:-check}"
# Тихая проверка при запуске не должна задерживать меню: 8 секунд вместо 25.
if [ "$MODE" = "check" ]; then TIMEOUT=8; else TIMEOUT=25; fi

WGET="$SHARED/wget"
SEVEN="$SHARED/7zzs.aarch64"
CA_HELPER="$SHARED/nx_ca_bundle.sh"

log() { echo "$(date '+%Y-%m-%d %H:%M:%S') update: $*" >> "$LOG"; }

# Этап для экрана прогресса в mr712menu (1..5).
STAGE_FILE="/tmp/nx_update_stage"
stage() { printf '%s\n' "$1" > "$STAGE_FILE" 2>/dev/null; }

# NX Redux умеет находить свой CA-бандл; без него GNU wget проверку отключает.
[ -f "$CA_HELPER" ] && . "$CA_HELPER"

CUR="$(head -n1 "$PAK/version" 2>/dev/null | tr -d ' \t\r\n')"
[ -n "$CUR" ] || CUR="0.0"

fetch() { # $1 = url, $2 = файл
	rm -f "$2"
	if [ -x "$WGET" ]; then
		if [ -n "$NX_CA_BUNDLE" ]; then
			"$WGET" -q --check-certificate=on --ca-certificate="$NX_CA_BUNDLE" \
				--timeout="$TIMEOUT" --header="User-Agent: NXPatch" -O "$2" "$1"
		else
			"$WGET" -q --no-check-certificate --timeout="$TIMEOUT" \
				--header="User-Agent: NXPatch" -O "$2" "$1"
		fi
	elif command -v curl >/dev/null 2>&1; then
		if [ -n "$NX_CA_BUNDLE" ]; then
			curl -fsSL -A NXPatch --max-time "$TIMEOUT" --cacert "$NX_CA_BUNDLE" -o "$2" "$1"
		else
			curl -fsSL -k -A NXPatch --max-time "$TIMEOUT" -o "$2" "$1"
		fi
	else
		return 1
	fi
	[ -s "$2" ]
}

# Заголовок последнего релиза ("Релиз 1.3") — основной источник версии,
# тег (v1.3) — запасной. Ссылка на ассет и sha256 тоже берутся из ответа API.
parse_release() {
	[ -s "$TMP_JSON" ] || return 1
	TITLE="$(tr ',' '\n' < "$TMP_JSON" | grep -m1 '"name"' | sed 's/.*"name"[[:space:]]*:[[:space:]]*"//; s/".*//')"
	TAG="$(tr ',' '\n' < "$TMP_JSON" | grep -m1 '"tag_name"' | sed 's/.*"tag_name"[[:space:]]*:[[:space:]]*"//; s/".*//')"
	VER="$(printf '%s' "$TITLE" | grep -o '[0-9][0-9.]*' | head -n1)"
	[ -n "$VER" ] || VER="$(printf '%s' "$TAG" | grep -o '[0-9][0-9.]*' | head -n1)"
	URL="$(tr ',' '\n' < "$TMP_JSON" | grep -m1 '"browser_download_url"' | sed 's/.*"browser_download_url"[[:space:]]*:[[:space:]]*"//; s/".*//')"
	DIGEST="$(tr ',' '\n' < "$TMP_JSON" | grep -m1 '"digest"' | sed 's/.*"digest"[[:space:]]*:[[:space:]]*"//; s/".*//; s/^sha256://')"
	[ -n "$VER" ] || return 1
	return 0
}

# $1 > $2 (по числовым частям, отсутствующая часть = 0)
version_gt() {
	awk -v a="$1" -v b="$2" 'BEGIN {
		n = split(a, x, "."); m = split(b, y, ".");
		k = (n > m) ? n : m;
		for (i = 1; i <= k; i++) {
			if ((x[i] + 0) > (y[i] + 0)) exit 0;
			if ((x[i] + 0) < (y[i] + 0)) exit 1;
		}
		exit 1;
	}'
}

copy_tree() { # $1 = откуда, $2 = куда
	find "$1" -type f > /tmp/nx_update_files
	while IFS= read -r f; do
		rel="${f#"$1"/}"
		dst="$2/$rel"
		mkdir -p "$(dirname "$dst")" || return 1
		rm -f "$dst" || return 1
		cp "$f" "$dst" || return 1
	done < /tmp/nx_update_files
	rm -f /tmp/nx_update_files
	return 0
}

fetch_release() {
	log "$MODE: текущая версия $CUR"
	if ! fetch "$API" "$TMP_JSON"; then
		log "$MODE: не удалось получить ответ GitHub"
		return 1
	fi
	if ! parse_release; then
		log "$MODE: не удалось разобрать ответ GitHub"
		return 1
	fi
	log "$MODE: последний релиз «$TITLE» ($TAG), версия $VER"
	[ -n "$URL" ] || { log "$MODE: в релизе нет zip-ассета"; return 1; }
	return 0
}

if [ "$MODE" = "check" ]; then
	fetch_release || exit 2
	if version_gt "$VER" "$CUR"; then
		log "check: доступно обновление $CUR -> $VER"
		exit 0
	fi
	log "check: новых версий нет"
	exit 1
fi

# --- install ---
stage 1
fetch_release || exit 2
if ! version_gt "$VER" "$CUR"; then
	log "install: версия $VER не новее $CUR — нечего ставить"
	exit 1
fi

log "install: скачиваю $URL"
if ! fetch "$URL" "$TMP_ZIP"; then
	log "install: не удалось скачать архив"
	exit 2
fi

SIZE="$(wc -c < "$TMP_ZIP" 2>/dev/null | tr -d ' \t\r\n')"
if [ -z "$SIZE" ] || [ "$SIZE" -lt 100000 ]; then
	log "install: архив слишком маленький ($SIZE байт)"
	rm -f "$TMP_ZIP"
	exit 2
fi

stage 2
sleep 1
if [ -n "$DIGEST" ] && command -v sha256sum >/dev/null 2>&1; then
	if ! echo "$DIGEST  $TMP_ZIP" | sha256sum -c - >/dev/null 2>&1; then
		log "install: sha256 не совпал"
		rm -f "$TMP_ZIP"
		exit 2
	fi
	log "install: sha256 совпал"
fi

if [ ! -x "$SEVEN" ]; then
	log "install: нет $SEVEN"
	rm -f "$TMP_ZIP"
	exit 2
fi

stage 3
rm -rf "$STG"
mkdir -p "$STG" || { rm -f "$TMP_ZIP"; exit 2; }
if ! "$SEVEN" x "$TMP_ZIP" -o"$STG" -y -aoa >/dev/null 2>&1; then
	log "install: 7z не смог распаковать архив"
	rm -rf "$STG" "$TMP_ZIP"
	exit 2
fi
if [ ! -d "$STG/.nxredux" ]; then
	log "install: в архиве нет .nxredux"
	rm -rf "$STG" "$TMP_ZIP"
	exit 2
fi

NEWVER="$(head -n1 "$STG/.nxredux/version" 2>/dev/null | tr -d ' \t\r\n')"
# Версию задаёт заголовок релиза («Релиз 1.3»), а не файл внутри архива.
# Если они разошлись (например, тестовый релиз с тем же архивом), всё равно
# ставим архив, но не подменяем сам update.sh его старой копией.
MISLABELED=0
TARGET_VER="$VER"
if [ -z "$NEWVER" ]; then
	MISLABELED=1
	log "install: в архиве нет version — беру версию из заголовка релиза ($VER)"
elif [ "$NEWVER" != "$VER" ]; then
	MISLABELED=1
	TARGET_VER="$NEWVER"
	log "install: ВНИМАНИЕ: в архиве version $NEWVER, в заголовке релиза $VER — оставляю версию архива $NEWVER"
fi

# Копируем поверх, но каждый файл сначала удаляем: так работающий сейчас
# update.sh (и mr712menu) продолжают читаться из старого inode и не ломаются.
# version кладём последней: если обновление прервётся, версия останется старой
# и патчер снова предложит обновиться.
stage 4
if [ "$MISLABELED" = "1" ] && [ -f "$STG/.nxredux/update.sh" ]; then
	mv "$STG/.nxredux/update.sh" "$STG/update.sh.keep" 2>/dev/null
fi
mv "$STG/.nxredux/version" "$STG/version.last" 2>/dev/null
if ! copy_tree "$STG/.nxredux" "$PAK"; then
	log "install: ошибка копирования .nxredux"
	rm -rf "$STG" "$TMP_ZIP"
	exit 2
fi
rm -f "$PAK/version"
printf '%s\n' "$TARGET_VER" > "$PAK/version" || {
	log "install: не удалось записать version"
	rm -rf "$STG" "$TMP_ZIP"
	exit 2
}

# Патч уже стоит? Тогда ярлык в «Инструментах» не нужен: запуск идёт из
# «Настроек», и после обновления кнопка не должна появляться снова.
INSTALLED=0
if grep -q 'Mr712RU' "$SD/.system/bin/nextui.elf" 2>/dev/null; then
	INSTALLED=1
fi
if [ "$INSTALLED" = "0" ]; then
	for s in "$SD/.system/paks/Tools/Settings.pak/settings.elf" \
		"$SD/.system/paks/Tools/ Настройки.pak/settings.elf"; do
		if [ -f "$s" ] && grep -q 'Mr712MENU' "$s" 2>/dev/null; then
			INSTALLED=1
			break
		fi
	done
fi

PAKDIR="$SD/Tools/NX Redux Patch.pak"
if [ "$INSTALLED" = "0" ] && [ -d "$PAKDIR" ] && [ -d "$STG/NX Redux Patch.pak" ]; then
	if ! copy_tree "$STG/NX Redux Patch.pak" "$PAKDIR"; then
		log "install: ошибка копирования ярлыка"
	fi
fi
if [ "$INSTALLED" = "1" ]; then
	rm -rf "$PAKDIR"
	log "install: ярлык в Инструментах убран (патч уже установлен)"
fi
if [ -f "$STG/Инструкция_Manual.txt" ]; then
	rm -f "$SD/Tools/Инструкция_Manual.txt"
	cp "$STG/Инструкция_Manual.txt" "$SD/Tools/Инструкция_Manual.txt" 2>> "$LOG"
fi

# старые вспомогательные файлы больше не нужны
rm -f "$PAK/options.elf" "$PAK/yes.sh" "$PAK/no.sh" "$PAK/warning.bmp" "$PAK/exit.sh"

chmod +x "$PAK/mr712menu" "$PAK/nxpatch" "$PAK/update.sh" \
	"$PAK/install.sh" "$PAK/remove.sh" "$PAK/launch.sh" 2>/dev/null

stage 5
rm -rf "$STG" "$TMP_ZIP"
sync
log "install: обновление до $VER установлено"
exit 0
