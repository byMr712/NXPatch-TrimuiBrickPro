/*
 * nxpatch — переносит русские строки в новый RX-блок ELF и правит ссылки.
 *
 *   nxpatch <input.elf> <output.elf> <strings.tsv>
 *
 * Формат TSV: English<TAB>Russian, по строке на пару; # — комментарий.
 * Работает с ET_EXEC AArch64 (nextui.elf, settings.elf). Не трогает код,
 * кроме пар ADRP+ADD, указывающих на строку.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MARKER "Mr712RU"
#define MARKER_LEN 16

/* ---- пункт «NX Redux Patch» в настройках приставки (settings.elf v2.5.1) ----
 * В main() сразу после build_menu_tree() в main_items дописывается кнопка,
 * которая запускает патчер. Адреса зашиты под NXRedux-v2.5.1 и проверяются
 * по стоку: если в точке вызова не bl build_menu_tree, патч пропускается. */
#define SE_MARK        "Mr712MENU"
#define SE_MARK_LEN    16
#define SE_CALL_VA     0x406b3cULL  /* bl build_menu_tree в main() */
#define SE_CALL_WORD   0x9400d2e9u  /* этот bl в стоке */
#define SE_BUILD_VA    0x43b6e0ULL  /* build_menu_tree() */
#define SE_MAINPAGE    0x4b9c48ULL  /* static SettingsPage main_page */
#define SE_PAGE_ITEMS  8            /* SettingsPage.items */
#define SE_PAGE_COUNT  16           /* SettingsPage.item_count */
#define SE_PAGE_MAX    60           /* SettingsPage.max_items */
#define SE_ITEM_SIZE   400          /* sizeof(SettingItem) */
#define SE_ITEM_TYPE   16           /* SettingItem.type */
#define SE_ITEM_VIS    20           /* SettingItem.visible */
#define SE_ITEM_PRESS  80           /* SettingItem.on_press */
#define SE_MAX_ITEMS   18           /* MAX_MAIN_ITEMS: дальше .bss чужой */
#define SE_SYSTEM_PLT  0x4053a0ULL  /* system@plt */
#define SE_EXIT_PLT    0x404e10ULL  /* _exit@plt */
#define SE_RX_END0     0x4531f8ULL  /* конец RX-сегмента в стоке: дальше только наш кейв */
#define SE_CMD         "sh /mnt/SDCARD/Tools/.nxredux/launch.sh"

typedef struct {
    uint32_t type, flags;
    uint64_t off, vaddr, paddr, filesz, memsz, align;
    uint64_t phoff;
} Phdr;

typedef struct {
    char name[64];
    uint32_t type;
    uint64_t flags, addr, off, size;
} Shdr;

typedef struct {
    char *en;
    char *ru;
    uint64_t new_addr;
    int found;
    int relax; /* строку можно искать без NUL перед ней (ровно одно вхождение) */
} Map;

typedef struct {
    uint64_t adrp, add, target;
    uint32_t rn, rd;
} Pair;

static uint8_t *buf;
static size_t buf_len;

static Phdr *ph;
static int phnum;
static Shdr *sh;
static int shnum;
static uint64_t shoff_field;

static Map *map;
static int mapnum;
static Pair *pairs;
static int pairnum, paircap;

static uint8_t cave[0xF000];
static size_t cave_len;

static uint64_t cave_vaddr, ins_at, insert_size, cave_ext, max_cave;
static uint64_t cont_state_va;
static uint64_t kb_title_va, kb_hint_va, kb_badge_va;
static int kb_built, kb_patched;

/* Код-помощник для copy-сайтов контекстного меню (см. fix_label_copy).
 * x16 = dst, x17 = src, копирует до NUL; сохраняет/восстанавливает x0,x1 и флаги. */

static uint32_t rd32(const uint8_t *p);
static void wr32(uint8_t *p, uint32_t v);
static uint8_t *file_ptr(uint64_t va, uint64_t len);

/* разобранная инструкция доступа к памяти */
typedef struct {
    int ok, is_load, width, base, index, imm;
} Mem;

static int decode_mem(uint32_t w, Mem *m) {
    memset(m, 0, sizeof(*m));
    m->index = -1;
    /* LDP/STP */
    if ((w & 0x3E000000u) == 0x28000000u) {
        unsigned mode = (w >> 23) & 3; /* 01 post, 10 offset, 11 pre */
        m->ok = 1;
        m->is_load = (int)((w >> 22) & 1);
        m->width = (w >> 31) ? 16 : 8;  /* X-пара / W-пара */
        int imm7 = (int)((w >> 15) & 0x7F);
        if (imm7 & 0x40) imm7 -= 0x80;
        m->imm = (mode == 2) ? imm7 * (m->width / 2) : 0;
        m->base = (int)((w >> 5) & 31);
        return 1;
    }
    /* LDR/STR: unsigned offset, unscaled (LDUR/STUR), register offset */
    if ((w & 0x3B000000u) == 0x39000000u ||
        (w & 0x3B200000u) == 0x38000000u ||
        (w & 0x3B200C00u) == 0x38200800u) {
        int size = (int)((w >> 30) & 3);
        int opc = (int)((w >> 22) & 3);
        if (opc > 1) return 0; /* PRFM / нестандартные */
        m->ok = 1;
        m->is_load = (opc == 1);
        m->width = 1 << size;
        m->base = (int)((w >> 5) & 31);
        if ((w & 0x3B200C00u) == 0x38200800u) {
            m->index = (int)((w >> 16) & 31);
            m->imm = 0;
        } else if ((w & 0x3B000000u) == 0x39000000u) {
            m->imm = (int)((w >> 10) & 0xFFF) << size;
        } else {
            int imm9 = (int)((w >> 12) & 0x1FF);
            if (imm9 & 0x100) imm9 -= 0x200;
            m->imm = imm9;
        }
        return 1;
    }
    return 0;
}

static uint32_t enc_mov_x(int rd, int rn) {
    return 0xAA0003E0u | ((uint32_t)rn << 16) | (uint32_t)rd;
}
static uint32_t enc_add_x(int rd, int rn, int rm) {
    return 0x8B000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t enc_bl(uint64_t from, uint64_t to) {
    int64_t d = (int64_t)to - (int64_t)from;
    if (d < -(1 << 27) || d >= (1 << 27)) return 0;
    return 0x94000000u | (uint32_t)((d >> 2) & 0x3FFFFFF);
}
static uint32_t enc_b(uint64_t from, uint64_t to) {
    int64_t d = (int64_t)to - (int64_t)from;
    if (d < -(1 << 27) || d >= (1 << 27)) return 0;
    return 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF);
}
static void patch_bcond(uint8_t *p, uint64_t pc, uint64_t target) {
    int64_t d = (int64_t)target - (int64_t)pc;
    uint32_t imm = (uint32_t)((d >> 2) & 0x7FFFF);
    uint32_t w = rd32(p);
    wr32(p, (w & 0xFF00001Fu) | (imm << 5)); /* imm19 = биты 23..5, cond = 3..0 */
}

/* Прокрутка сетки по кругу (Инструменты/Консоли/Коллекции): на первой строке
 * вверх — на последнюю, на последней вниз — на первую. Две ветви-«стоп»
 * перенаправляем на свои заглушки в кейве. */
static const uint32_t grid_sig[10] = {
    0x710002ff, 0x52800021, 0x5a811421, 0x2b010000, 0,
    0xb942fbe1, 0x6b01001f, 0, 0x6b04007f, 0x540077ed
};
static const uint8_t grid_up_code[32] = {
    0xe1, 0xfb, 0x42, 0xb9, 0x21, 0x04, 0x00, 0x51, 0x20, 0x7c, 0x03, 0x1b, 0x00, 0x00, 0x04, 0x0b,
    0x1f, 0x00, 0x19, 0x6b, 0x4b, 0x00, 0x00, 0x54, 0x20, 0x07, 0x00, 0x51, 0x00, 0x00, 0x00, 0x14
};
static const uint8_t grid_down_code[20] = {
    0xe0, 0x03, 0x04, 0x2a, 0x21, 0x07, 0x00, 0x51, 0x1f, 0x00, 0x19, 0x6b, 0x00, 0xb0, 0x81, 0x1a,
    0x00, 0x00, 0x00, 0x14
};
static uint64_t grid_up_va, grid_down_va;
static size_t grid_up_off, grid_down_off;
/* ==================== «Поиск игры в консоли» ====================
 * Новый пункт в меню игры (id 42): своя реализация поиска — штатная
 * клавиатура, затем копии записей текущей папки консоли, чьё отображаемое
 * имя начинается с запроса (без расширения файла). Оригинальный блок
 * поиска не вызывается. Код собирается в кейве.
 * Все адреса — из nextui.elf 2.5.1, применение защищено проверкой сигнатур. */
static size_t cb_off;
static size_t cs_label_off, cs_prompt_off, cs_roms_off, cs_tmpdir_off, cs_title_off, cs_tmp_off;
static size_t cs_back_off, cs_cont_prefix_off, cs_fmt_ss_off, cs_flag_off, cs_rb_off, cs_wb_off;
static uint64_t cs_stub_item_va, cs_stub_item2_va, cs_stub_act_va;
static uint64_t cs_leave_hook_va, cs_hint_hook_va, cs_handle_hook_va, cs_launch_hook_va, cs_loadlast_hook_va;
static int cs_built, cs_patched;

#define A_CTX_ADD     0x41c7b0ULL  /* addItem(items, &count, label, id) */
#define A_ENTRY_FOLDER 0x496cb0ULL /* entryFolderGame(entry) */
#define A_KBD         0x429c60ULL  /* UIKeyboard_openWith(prompt, initial, flags) */
#define A_POLL        0x432d10ULL  /* PLAT_pollInput() */
#define A_DIR_NEW     0x4a7b00ULL  /* Directory_new(path, n) */
#define A_ROWCOUNT    0x497370ULL  /* GameList_rowCountAt(false) */
#define A_ISSEARCH    0x496b50ULL  /* GameList_isSearch() */
#define A_ARRAY_PUSH  0x4ace30ULL  /* Array_push(arr, item) */
#define A_ENTRY_FREE  0x4acea0ULL  /* Entry_free(entry) */
#define A_ENTRY_NEW_NAMED 0x4adac0ULL /* Entry_newNamed(path,type,name) */
#define A_ARRAY_NEW    0x4ad150ULL /* Array_new() */
#define A_ENTRYARRAY_FREE 0x4acd00ULL /* EntryArray_free(arr) */
#define A_RECENTS_AT  0x4acc20ULL  /* Recents_at(i) */
#define A_RECENT_ENTRY 0x4adc40ULL /* Recents_entryFromRecent(recent) */
#define P_SNPRINTF    0x406710ULL
#define P_FREE        0x407350ULL
#define P_STRLEN      0x4074c0ULL
#define P_STRNCMP     0x406b30ULL
#define P_FOPEN       0x406e70ULL
#define P_FREAD       0x406830ULL
#define P_FWRITE      0x4073e0ULL
#define P_FCLOSE      0x4070a0ULL
#define P_REMOVE      0x406cf0ULL
#define P_STRCMP      0x407170ULL
#define P_MEMMOVE     0x407450ULL
#define A_RENDERTEXT  0x43a7e0ULL  /* GFX_renderText(font, text, color) */
#define A_UPBLIT      0x406be0ULL  /* SDL_UpperBlit(src, rect, dst, dstrect) */
#define A_FREESURF    0x406400ULL  /* SDL_FreeSurface(s) */
#define A_HINTBAR     0x4293c0ULL  /* UI_renderButtonHintBarAt(dst, pairs, alpha, left) */
#define A_BTNWIDTH    0x437820ULL  /* GFX_getButtonWidth(hint, button) */
#define A_BLITBUTTON  0x437140ULL  /* GFX_blitButton(hint, button, dst, rect) */
#define A_ROUNDRECT   0x434c10ULL  /* UI_fillRoundedRect(dst,x,y,w,h,r,color) */
#define A_CLEARLAYERS 0x4247f0ULL  /* PLAT_clearLayers(layer) */
#define A_MAPRGB      0x406b50ULL  /* SDL_MapRGB(format,r,g,b) */
#define A_FILLRECT    0x406970ULL  /* SDL_FillRect(surface,rect,pixel) */
#define A_LOADTHUMB   0x4a1dc0ULL  /* startLoadThumb(path, compose) */
#define P_GETENV      0x407220ULL
#define P_SETENV      0x406640ULL
#define P_STRDUP      0x407200ULL
#define P_STRNCASECMP 0x406720ULL
#define P_ATOMICSET   0x4068c0ULL  /* SDL_AtomicSet(&flag, 1) */
#define A_BGREUPLOAD  0x4a18b0ULL  /* requestBackgroundReupload() */
#define A_PADRESET    0x431970ULL  /* PAD_reset() */
#define A_PUTFILE     0x43c640ULL  /* putFile(path, text) */
#define G_TOP         0x4d8da0ULL  /* Directory* top */
#define G_STACK       0x4d8e80ULL  /* Array* stack */
#define G_BGREUPLOAD  0x510428ULL
#define G_SEARCHQ     0x510430ULL  /* char search_query[256] */
#define G_RESUME      0x50e1d8ULL  /* ResumeState resume */
#define G_PAD         0x50e0d0ULL
#define L_FAUXSEARCH  0x4ae930ULL  /* FAUX_SEARCH_PATH */
#define L_FMT_S       0x4b5588ULL  /* "%s" */

static void cb32(uint32_t w) { wr32(cave + cb_off, w); cb_off += 4; }

static uint64_t cbpc(void) { return cave_vaddr + cb_off; }

static void e_adrp(int rd, uint64_t target) { /* ADRP */
    uint64_t pc = cbpc();
    int64_t pages = ((int64_t)(target & ~(uint64_t)0xFFF) - (int64_t)(pc & ~(uint64_t)0xFFF)) >> 12;
    cb32(0x90000000u | ((uint32_t)(pages & 3) << 29) | ((uint32_t)((pages >> 2) & 0x7FFFF) << 5) | (uint32_t)rd);
}
static void e_addi(int rd, int rn, uint32_t imm) { /* ADD Xd, Xn, #imm */
    cb32(0x91000000u | ((imm & 0xFFF) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static void e_mov(int rd, int rm) { cb32(0xAA0003E0u | ((uint32_t)rm << 16) | (uint32_t)rd); }
static void e_movi(int rd, uint32_t imm) { cb32(0x52800000u | ((imm & 0xFFFF) << 5) | (uint32_t)rd); }
static void e_bl(uint64_t target) { cb32(enc_bl(cbpc(), target)); }
static void e_b(uint64_t target) { cb32(enc_b(cbpc(), target)); }
static void e_bcond(int cond, uint64_t target) {
    int64_t d = (int64_t)target - (int64_t)cbpc();
    cb32(0x54000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | (uint32_t)cond);
}
static void e_cbz(int rt, uint64_t target, int nz) {
    int64_t d = (int64_t)target - (int64_t)cbpc();
    cb32((nz ? 0x35000000u : 0x34000000u) | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | (uint32_t)rt);
}
static void e_ldr_w(int rt, int rn, uint32_t off) {
    cb32(0xB9400000u | ((off / 4) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_ldr_x(int rt, int rn, uint32_t off) {
    cb32(0xF9400000u | ((off / 8) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_str_x(int rt, int rn, uint32_t off) {
    cb32(0xF9000000u | ((off / 8) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_str_w(int rt, int rn, uint32_t off) {
    cb32(0xB9000000u | ((off / 4) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_ldsw(int rt, int rn, uint32_t off) {
    cb32(0xB9800000u | ((off / 4) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_ldrh(int rt, int rn, uint32_t off) {
    cb32(0x79400000u | ((off / 2) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_strh(int rt, int rn, uint32_t off) {
    cb32(0x79000000u | ((off / 2) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_ldrb(int rt, int rn, uint32_t off) {
    cb32(0x39400000u | (off << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_strb(int rt, int rn, uint32_t off) {
    cb32(0x39000000u | (off << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_cmp_i(int rn, uint32_t imm) { cb32(0x71000000u | ((imm & 0xFFF) << 10) | ((uint32_t)rn << 5) | 31u); }
static void e_cmp_r(int rn, int rm) { cb32(0x6B000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | 31u); }
static void e_add_w(int rd, int rn, uint32_t imm) { cb32(0x11000000u | ((imm & 0xFFF) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
static void e_subi(int rd, int rn, uint32_t imm) { cb32(0xD1000000u | ((imm & 0xFFF) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
static void e_lsr(int rd, int rn, int sh) { cb32(0x53000000u | ((uint32_t)sh << 16) | (31u << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
static void e_sub_w_reg(int rd, int rn, int rm) { cb32(0x4B000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd); }
static void e_add_w_reg(int rd, int rn, int rm) { cb32(0x0B000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd); }
static uint64_t cb_data64(uint64_t v) { while (cb_off % 8) cave[cb_off++] = 0; uint64_t a = cave_vaddr + cb_off; memcpy(cave + cb_off, &v, 8); cb_off += 8; return a; }
static void e_stp_pre(int rt, int rt2, int rn, int imm7) {
    cb32(0xA9800000u | ((uint32_t)(imm7 & 0x7F) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_stp_off(int rt, int rt2, int rn, int imm7) {
    cb32(0xA9000000u | ((uint32_t)(imm7 & 0x7F) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_ldp_off(int rt, int rt2, int rn, int imm7) {
    cb32(0xA9400000u | ((uint32_t)(imm7 & 0x7F) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_ldp_post(int rt, int rt2, int rn, int imm7) {
    cb32(0xA8C00000u | ((uint32_t)(imm7 & 0x7F) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_str_reg(int rt, int rn, int rm, int shift) {
    cb32(0xF8200800u | ((uint32_t)rm << 16) | (3u << 13) | (shift ? 0x1000u : 0u) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_ldr_reg(int rt, int rn, int rm, int shift) {
    cb32(0xF8600800u | ((uint32_t)rm << 16) | (3u << 13) | (shift ? 0x1000u : 0u) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_csel(int rd, int rn, int rm, int cond) {
    cb32(0x1A800000u | ((uint32_t)rm << 16) | ((uint32_t)cond << 12) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static void e_ret(void) { cb32(0xD65F03C0u); }
static void e_movn(int rd, uint32_t imm16) { cb32(0x12800000u | ((imm16 & 0xFFFF) << 5) | (uint32_t)rd); }
static void e_sub_w(int rd, int rn, uint32_t imm) { cb32(0x51000000u | ((imm & 0xFFF) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
static void e_sub_reg(int rd, int rn, int rm) { cb32(0xCB000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd); }
static void e_add_reg_shift(int rd, int rn, int rm, int shift) { cb32(0x8B000000u | ((uint32_t)rm << 16) | ((uint32_t)(shift & 0x3F) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd); }
static uint64_t cs_str(size_t *off, const char *s) {
    size_t n = strlen(s) + 1;
    while (cb_off % 8) cave[cb_off++] = 0;
    *off = cb_off;
    memcpy(cave + cb_off, s, n);
    cb_off += n;
    return cave_vaddr + (uint64_t)*off;
}


static int fix_grid_wrap(uint8_t *code, uint64_t len, uint64_t taddr) {
    if (!grid_up_va || !grid_down_va) return 0;
    for (uint64_t off = 0; off + 40 <= len; off += 4) {
        int ok = 1;
        for (int i = 0; i < 10 && ok; i++) {
            if (i == 4 || i == 7) continue;
            if (rd32(code + off + (uint64_t)i * 4) != grid_sig[i]) ok = 0;
        }
        if (!ok) continue;
        if ((rd32(code + off + 16) & 0xFF000010u) != 0x54000000u) continue;
        if ((rd32(code + off + 28) & 0xFF000010u) != 0x54000000u) continue;

        uint64_t ret = taddr + off + 0x38;
        uint32_t b_up = enc_b(grid_up_va + 28, ret);
        uint32_t b_dn = enc_b(grid_down_va + 16, ret);
        if (!b_up || !b_dn) continue;
        wr32(cave + grid_up_off + 28, b_up);
        wr32(cave + grid_down_off + 16, b_dn);
        patch_bcond(code + off + 16, taddr + off + 16, grid_up_va);
        patch_bcond(code + off + 28, taddr + off + 28, grid_down_va);
        return 1;
    }
    return 0;
}
static int allow_relax;
static int no_cs, no_grid, no_date, no_hint, no_hwrap; /* отладочные переключатели фич */

/* ==================== Зацикливание консолей по LEFT/RIGHT ====================
 * На главной в «Консолях» горизонтальный край списка сейчас переключает
 * вкладку (Home/Collections/Tools). Для вкладки Consoles вместо этого
 * двигаем выбор на один пункт с переходом через край. Патчим только
 * вызовы switchTab из горизонтальных веток List/Grid/Row/Stack; L1/R1
 * (фиксированное направление) не трогаем. */
#define A_LOOKTAB      0x496f50ULL  /* GameList_lookTab() */
#define A_HW_ROWCOUNT  0x497ad0ULL  /* GameList_rowCount() */
#define A_LWSEL        0x492170ULL  /* ListWindow_selectAtTop(...) */
#define A_SWITCHTAB    0x4169b0ULL  /* GameList_switchTab(delta, dirty) */
#define A_NEXTUI_TOP   0x4d8da0ULL  /* Directory* top */
static uint64_t hwrap_va;
static int hwrap_built, hwrap_patched;

static void cb_set_bcond(size_t off, uint64_t target) {
    int64_t d = (int64_t)target - (int64_t)(cave_vaddr + off);
    uint32_t w = rd32(cave + off);
    wr32(cave + off, (w & 0xFF00001Fu) | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5));
}
static void cb_set_branch(size_t off, uint64_t target) {
    uint32_t w = rd32(cave + off);
    if ((w & 0xFF000000u) == 0x54000000u) { cb_set_bcond(off, target); return; }
    int64_t d = (int64_t)target - (int64_t)(cave_vaddr + off);
    wr32(cave + off, (w & 0xFF00001Fu) | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5));
}
static void e_cbz_x(int rt, uint64_t target, int nz) {
    int64_t d = (int64_t)target - (int64_t)cbpc();
    cb32((nz ? 0xB5000000u : 0xB4000000u) | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | (uint32_t)rt);
}

static void build_console_hwrap(void) {
    if (hwrap_built || no_hwrap) return;
    while (cave_len % 8) cave[cave_len++] = 0;
    cb_off = cave_len;
    hwrap_va = cave_vaddr + cave_len;

    size_t no_wrap[4]; int nw = 0;
    size_t dirty_cbz, restore, snap_cbz, after_snap;
    size_t w_gt, w_lt, w_set, w_after_branch, w_after;

    e_stp_pre(29, 30, 31, -2);
    e_stp_pre(19, 20, 31, -2);
    e_stp_pre(21, 22, 31, -2);
    e_stp_pre(23, 24, 31, -2);
    e_stp_pre(25, 26, 31, -2);
    e_mov(19, 0);                 /* delta */
    e_mov(20, 1);                 /* dirty */
    e_bl(A_LOOKTAB);
    e_cmp_i(0, 1);                /* MENU_TAB_CONSOLES */
    no_wrap[nw++] = cb_off;
    e_bcond(1, 0);                /* b.ne -> no_wrap */
    e_adrp(21, A_NEXTUI_TOP & ~(uint64_t)0xFFF);
    e_ldr_x(21, 21, (uint32_t)(A_NEXTUI_TOP & 0xFFF));
    no_wrap[nw++] = cb_off;
    e_cbz_x(21, 0, 0);            /* cbz x21 */
    e_ldr_x(22, 21, 0x10);        /* top->entries */
    no_wrap[nw++] = cb_off;
    e_cbz_x(22, 0, 0);            /* cbz x22 */
    e_ldr_w(23, 22, 0);           /* n */
    e_cmp_i(23, 0);
    no_wrap[nw++] = cb_off;
    e_bcond(13, 0);               /* b.le -> no_wrap */
    e_ldr_w(24, 21, 0x8c);        /* sel */
    e_mov(22, 24);                /* old */
    e_add_w_reg(24, 24, 19);      /* sel += delta */
    e_cmp_i(24, 0);
    e_bcond(10, cbpc() + 8);      /* b.ge over add */
    e_add_w_reg(24, 24, 23);      /* sel += n */
    e_cmp_r(24, 23);
    e_bcond(11, cbpc() + 8);      /* b.lt over sub */
    e_sub_w_reg(24, 24, 23);      /* sel -= n */

    /* wrap = |new - old| > 1 */
    e_movi(26, 0);
    e_sub_w_reg(25, 24, 22);
    e_cmp_i(25, 1);
    w_gt = cb_off; e_bcond(12, 0);      /* b.gt set_wrap */
    e_add_w(25, 25, 1);
    e_cmp_i(25, 0);
    w_lt = cb_off; e_bcond(11, 0);      /* b.lt set_wrap */
    w_after_branch = cb_off; e_bcond(14, 0); /* b.al after_wrap */
    w_set = cb_off; e_movi(26, 1);
    w_after = cb_off;

    e_str_w(24, 21, 0x8c);        /* top->selected = sel */
    e_bl(A_HW_ROWCOUNT);
    e_mov(1, 0);                  /* row_count */
    e_mov(0, 23);                 /* n */
    e_mov(2, 24);                 /* selected */
    e_addi(3, 21, 0x90);          /* &top->start */
    e_addi(4, 21, 0x94);          /* &top->end */
    e_bl(A_LWSEL);
    dirty_cbz = cb_off;
    e_cbz_x(20, 0, 0);            /* cbz x20 -> restore */
    e_movi(0, 1);
    e_strb(0, 20, 0);             /* *dirty = 1 */

    /* A wrap is not a row step: snap the views to the new console instead of
     * scrolling through the whole list. */
    snap_cbz = cb_off;
    e_cbz_x(26, 0, 0);            /* cbz x26 -> after_snap */
    cb32(0x1E220300);             /* scvtf s0, w24 */
    /* Carousel / Backdrop */
    e_adrp(1, 0x53e000);
    e_movi(2, 0); e_strb(2, 1, 0x280);   /* slide_tw.active = false */
    e_str_w(0, 1, 0x288); e_str_w(0, 1, 0x28c); /* pos_from = pos_to = sel */
    /* Vertical Carousel */
    e_adrp(1, 0x50f000);
    e_movi(2, 0); e_strb(2, 1, 0xb40);
    e_str_w(0, 1, 0xb30); e_str_w(0, 1, 0xb34);
    /* Grid: seen_top = 0 forces syncList to snap once */
    e_adrp(1, 0x563000);
    e_movi(2, 0); e_str_w(2, 1, 0xb60);
    after_snap = cb_off;

    restore = cb_off;
    e_ldp_post(26, 25, 31, 2);
    e_ldp_post(24, 23, 31, 2);
    e_ldp_post(22, 21, 31, 2);
    e_ldp_post(20, 19, 31, 2);
    e_ldp_post(29, 30, 31, 2);
    e_ret();

    size_t no_wrap_off = cb_off;
    e_mov(0, 19);
    e_mov(1, 20);
    e_ldp_post(26, 25, 31, 2);
    e_ldp_post(24, 23, 31, 2);
    e_ldp_post(22, 21, 31, 2);
    e_ldp_post(20, 19, 31, 2);
    e_ldp_post(29, 30, 31, 2);
    e_b(A_SWITCHTAB);

    for (int i = 0; i < nw; i++)
        cb_set_branch(no_wrap[i], cave_vaddr + no_wrap_off);
    cb_set_branch(dirty_cbz, cave_vaddr + restore);
    cb_set_bcond(w_gt, cave_vaddr + w_set);
    cb_set_bcond(w_lt, cave_vaddr + w_set);
    cb_set_bcond(w_after_branch, cave_vaddr + w_after);
    cb_set_branch(snap_cbz, cave_vaddr + after_snap);

    hwrap_built = 1;
    cave_len = cb_off;
    while (cave_len % 8) cave[cave_len++] = 0;
}

static int patch_console_hwrap(uint8_t *code, uint64_t len, uint64_t taddr) {
    if (!hwrap_va) return 0;
    static const uint64_t sites[] = {
        0x41ebb8ULL, /* RowView / Carousel: край ряда */
        0x41edf8ULL, /* Grid: край строки */
        0x41ef44ULL, /* List / Minimal: LEFT/RIGHT */
        0x420284ULL, /* StackView (вертикальный Carousel), ветка 1 */
        0x420538ULL  /* StackView (вертикальный Carousel), ветка 2 */
    };
    int n = 0;
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        uint64_t site = sites[i];
        if (site < taddr || site + 4 > taddr + len) continue;
        size_t off = (size_t)(site - taddr);
        if (rd32(code + off) != enc_bl(site, A_SWITCHTAB)) continue;
        uint32_t b = enc_bl(site, hwrap_va);
        if (!b) continue;
        wr32(code + off, b);
        n++;
    }
    return n;
}

static void e_ldrb_reg(int rt, int rn, int rm) {
    cb32(0x38600800u | ((uint32_t)rm << 16) | (3u << 13) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void e_stp_w_off(int rt, int rt2, int rn, uint32_t off) {
    cb32(0x29000000u | (((off / 4) & 0x7F) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}
static void fix_bcond_cave(size_t at, int cond, uint64_t target) {
    int64_t d = (int64_t)target - (int64_t)(cave_vaddr + at);
    wr32(cave + at, 0x54000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | (uint32_t)cond);
}
static void fix_cbz64_cave(size_t at, uint64_t target, int rt) {
    int64_t d = (int64_t)target - (int64_t)(cave_vaddr + at);
    wr32(cave + at, 0xB4000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | (uint32_t)rt);
}
static void fix_cbz_cave(size_t at, uint64_t target, int rt) {
    int64_t d = (int64_t)target - (int64_t)(cave_vaddr + at);
    wr32(cave + at, 0x34000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | (uint32_t)rt);
}
static void fix_cbnz_cave(size_t at, uint64_t target, int rt) {
    int64_t d = (int64_t)target - (int64_t)(cave_vaddr + at);
    wr32(cave + at, 0x35000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | (uint32_t)rt);
}

static uint64_t g_mark_log;
static uint64_t g_mark_st[16];
static void e_mark(int n) {
    e_adrp(0, g_mark_log); e_addi(0, 0, (uint32_t)(g_mark_log & 0xFFF));
    e_adrp(1, g_mark_st[n]); e_addi(1, 1, (uint32_t)(g_mark_st[n] & 0xFFF));
    e_bl(A_PUTFILE);
}
/* «Поиск игры в консоли»: своя реализация.
 * Пункт меню -> клавиатура -> результаты (обычный Directory поверх списка).
 * Назад в результатах -> клавиатура с прошлым запросом; отмена в ней -> список игр.
 * Поиск идёт по началу отображаемого имени в текущей папке консоли. */
static int build_console_search(void) {
    if (cave_len + 4096 > max_cave) return 0;
    cb_off = cave_len;
    while (cb_off % 8) cave[cb_off++] = 0;

    uint64_t s_label = cs_str(&cs_label_off, "Поиск игр по консоли");
    uint64_t s_prompt = cs_str(&cs_prompt_off, "Поиск в консоли \x01");
    uint64_t s_roms = cs_str(&cs_roms_off, "/mnt/SDCARD/Roms/");
    uint64_t s_tmpdir = cs_str(&cs_tmpdir_off, "/tmp/.nxsearch");
    uint64_t s_title = cs_str(&cs_title_off, "Поиск: %s");
    uint64_t s_back = cs_str(&cs_back_off, "НАЗАД В ПОИСК");
    uint64_t s_cont_prefix = cs_str(&cs_cont_prefix_off, "» ");
    uint64_t s_flag = cs_str(&cs_flag_off, "/tmp/.nxflag");
    uint64_t s_rb = cs_str(&cs_rb_off, "rb");
    uint64_t s_wb = cs_str(&cs_wb_off, "wb");
    uint64_t s_fmt_ss = cs_str(&cs_fmt_ss_off, "%s%s");
    uint64_t s_empty = cs_str(&cs_tmp_off, "");
    while (cb_off % 8) cave[cb_off++] = 0;

    /* ==================== заполнение результатов ====================
     * x0 = Directory* консоли, x1 = Directory* результатов.
     * Копирует записи, чьё имя начинается с search_query, и считает alphas. */
    uint64_t fill_va = cave_vaddr + cb_off;
    e_stp_pre(19, 20, 31, -12);          /* 0x60 */
    e_stp_off(21, 22, 31, 2);
    e_stp_off(23, 24, 31, 4);
    e_stp_off(25, 26, 31, 6);
    e_stp_off(27, 28, 31, 8);
    e_str_x(30, 31, 0x50);
    e_mov(19, 0);                        /* console */
    e_mov(20, 1);                        /* dir */
    e_adrp(0, G_SEARCHQ); e_addi(0, 0, (uint32_t)(G_SEARCHQ & 0xFFF));
    e_bl(P_STRLEN);
    e_mov(22, 0);                        /* qlen */
    e_ldr_x(23, 19, 0x10);               /* console->entries */
    e_ldr_w(24, 23, 0);                  /* count */
    e_ldr_x(25, 23, 8);                  /* items */
    e_ldr_x(26, 20, 0x10);               /* dir->entries */
    e_movi(27, 0);                       /* i */
    uint64_t f_loop = cbpc();
    e_cmp_r(27, 24);
    size_t f_ge = cb_off; cb32(0);       /* b.ge -> fill_done */
    e_ldr_reg(28, 25, 27, 3);            /* e */
    size_t f_n0 = cb_off; cb32(0);       /* cbz x28 -> f_next */
    e_ldr_x(0, 28, 8);                   /* e->name */
    size_t f_n1 = cb_off; cb32(0);       /* cbz x0 -> f_next */
    e_ldr_w(4, 28, 0x1c);                /* alpha */
    e_add_w(4, 4, 1);
    size_t f_alpha = cb_off; cb32(0);    /* cbz w4 -> f_next (наш пункт) */
    e_adrp(1, G_SEARCHQ); e_addi(1, 1, (uint32_t)(G_SEARCHQ & 0xFFF));
    e_mov(2, 22);
    e_bl(P_STRNCASECMP);
    size_t f_nz = cb_off; cb32(0);       /* cbnz w0 -> f_next */
    e_ldr_x(0, 28, 0);
    e_ldr_w(1, 28, 0x18);
    e_ldr_x(2, 28, 8);
    e_bl(A_ENTRY_NEW_NAMED);
    size_t f_nc = cb_off; cb32(0);       /* cbz x0 -> f_next */
    e_mov(21, 0);                        /* copy */
    e_ldr_x(1, 28, 0x10);                /* unique */
    size_t f_nu = cb_off; cb32(0);       /* cbz x1 -> f_push */
    e_mov(0, 1);
    e_bl(P_STRDUP);
    e_str_x(0, 21, 0x10);
    uint64_t f_push = cbpc();
    e_mov(0, 26);
    e_mov(1, 21);
    e_bl(A_ARRAY_PUSH);
    uint64_t f_next = cbpc();
    e_add_w(27, 27, 1);
    e_b(f_loop);
    uint64_t f_done = cbpc();

    /* --- alphas по первой букве имени (для L1/R1) --- */
    e_ldr_w(24, 26, 0);                  /* arr->count */
    e_ldr_x(25, 26, 8);                  /* arr->items */
    e_movi(27, 0);                       /* i */
    e_movn(6, 0);                        /* prev = -1 */
    e_movi(7, 0);                        /* alpha index */
    e_movi(8, 0);                        /* groups */
    uint64_t a_loop = cbpc();
    e_cmp_r(27, 24);
    size_t a_ge = cb_off; cb32(0);       /* b.ge -> a_done */
    e_ldr_reg(28, 25, 27, 3);
    size_t a_n0 = cb_off; cb32(0);       /* cbz x28 -> a_next */
    e_ldr_x(0, 28, 8);                   /* name */
    size_t a_n1 = cb_off; cb32(0);       /* cbz x0 -> a_next */
    e_ldrb(4, 0, 0);                     /* c = name[0] */
    e_sub_w(5, 4, 0x41);                 /* c - 'A' */
    e_cmp_i(5, 25);
    size_t a_u = cb_off; cb32(0);        /* b.hi -> a_l1 */
    e_add_w(4, 4, 32);                   /* tolower A-Z */
    uint64_t a_l1 = cbpc();
    e_cmp_i(4, 0x61);                    /* 'a' */
    size_t a_lo = cb_off; cb32(0);       /* b.lo -> a_l2 */
    e_cmp_i(4, 0x7a);                    /* 'z' */
    size_t a_hi = cb_off; cb32(0);       /* b.hi -> a_l2 */
    e_sub_w(4, 4, 0x61);
    e_add_w(4, 4, 1);                    /* bucket = c-'a'+1 */
    size_t a_b3 = cb_off; cb32(0);       /* b -> a_l3 */
    uint64_t a_l2 = cbpc();
    e_cmp_i(4, 0x7a);
    e_movi(5, 27);
    e_csel(4, 5, 31, 0x8 /*HI*/);        /* bucket = c>'z' ? 27 : 0 */
    uint64_t a_l3 = cbpc();
    e_cmp_r(4, 6);
    size_t a_same = cb_off; cb32(0);     /* b.eq -> a_same */
    e_cmp_i(8, 28);                      /* INT_ARRAY_MAX */
    size_t a_full = cb_off; cb32(0);     /* b.ge -> a_no_append */
    e_addi(9, 20, 0x1c);                 /* &alphas.items */
    e_add_reg_shift(9, 9, 8, 2);         /* + count*4 */
    e_str_w(27, 9, 0);                   /* items[count] = i */
    e_mov(7, 8);                         /* alpha = count */
    e_add_w(8, 8, 1);
    e_str_w(8, 20, 0x18);                /* alphas.count */
    uint64_t a_no_append = cbpc();
    e_mov(6, 4);                         /* prev = bucket */
    uint64_t l_same = cbpc();
    e_str_w(7, 28, 0x1c);                /* entry->alpha */
    uint64_t a_next = cbpc();
    e_add_w(27, 27, 1);
    e_b(a_loop);
    uint64_t a_done = cbpc();
    e_str_w(8, 20, 0x18);
    e_ldr_x(30, 31, 0x50);
    e_ldp_off(27, 28, 31, 8);
    e_ldp_off(25, 26, 31, 6);
    e_ldp_off(23, 24, 31, 4);
    e_ldp_off(21, 22, 31, 2);
    e_ldp_post(19, 20, 31, 12);
    e_ret();
    /* fixups fill */
    fix_bcond_cave(f_ge, 0xA, f_done);
    fix_cbz64_cave(f_n0, f_next, 28);
    fix_cbz64_cave(f_n1, f_next, 0);
    fix_cbz_cave(f_alpha, f_next, 4);
    {   int64_t d = (int64_t)f_next - (int64_t)(cave_vaddr + f_nz);
        wr32(cave + f_nz, 0x35000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | 0u); }
    fix_cbz64_cave(f_nc, f_next, 0);
    fix_cbz64_cave(f_nu, f_push, 1);
    /* fixups alphas */
    fix_bcond_cave(a_ge, 0xA, a_done);
    fix_cbz64_cave(a_n0, a_next, 28);
    fix_cbz64_cave(a_n1, a_next, 0);
    fix_bcond_cave(a_u, 0x8, a_l1);
    fix_bcond_cave(a_lo, 0x3, a_l2);
    fix_bcond_cave(a_hi, 0x8, a_l2);
    {   int64_t d = (int64_t)a_l3 - (int64_t)(cave_vaddr + a_b3);
        wr32(cave + a_b3, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    fix_bcond_cave(a_same, 0x0, l_same);
    fix_bcond_cave(a_full, 0xA, a_no_append);

    /* ==================== сам поиск ====================
     * Без аргументов. Если top — результаты, режим редактирования:
     * клавиатура с прошлым запросом, замена списка. Иначе — новый поиск.
     * Возвращает 1 (показать/обновить) или 0 (отмена). */
    uint64_t search_va = cave_vaddr + cb_off;
    e_stp_pre(19, 20, 31, -46);          /* 0x170, буфер заголовка 0x60 */
    e_stp_off(21, 22, 31, 2);
    e_stp_off(23, 24, 31, 4);
    e_stp_off(25, 26, 31, 6);
    e_stp_off(27, 28, 31, 8);
    e_str_x(30, 31, 0x50);
    size_t s_cancel = 0, s_ret1 = 0;
    e_bl(A_ISSEARCH);
    e_mov(23, 0);                        /* edit = isSearch */
    size_t p_ini = cb_off; cb32(0);      /* cbz w0 -> initial_console */
    /* edit: консоль = stack[count-2] */
    e_adrp(0, G_STACK); e_ldr_x(0, 0, (uint32_t)(G_STACK & 0xFFF));
    e_ldr_w(1, 0, 0);
    e_cmp_i(1, 2);
    size_t p_sc = cb_off; cb32(0);       /* b.lt cancel */
    e_ldr_x(2, 0, 8);
    e_sub_w(1, 1, 2);
    e_ldr_reg(20, 2, 1, 3);              /* console */
    size_t p_cr = cb_off; cb32(0);       /* b -> console_ready */
    uint64_t l_initial_console = cbpc();
    e_adrp(0, G_TOP); e_ldr_x(20, 0, (uint32_t)(G_TOP & 0xFFF));
    uint64_t l_console_ready = cbpc();
    size_t p_ct = cb_off; cb32(0);       /* cbz x20 -> cancel */
    /* клавиатура: prompt = "Поиск в консоли \x01<имя консоли>", initial = edit ? search_query : NULL */
    e_addi(0, 31, 0x60);
    e_movi(1, 0x100);
    e_adrp(2, s_fmt_ss); e_addi(2, 2, (uint32_t)(s_fmt_ss & 0xFFF));
    e_adrp(3, s_prompt); e_addi(3, 3, (uint32_t)(s_prompt & 0xFFF));
    e_ldr_x(4, 20, 8);
    size_t p_noname = cb_off; cb32(0);   /* cbnz x4 -> go */
    e_adrp(4, s_empty); e_addi(4, 4, (uint32_t)(s_empty & 0xFFF));
    uint64_t p_go = cbpc();
    e_bl(P_SNPRINTF);
    e_addi(0, 31, 0x60);
    e_movi(1, 0);
    {   int64_t d = (int64_t)p_go - (int64_t)(cave_vaddr + p_noname);
        wr32(cave + p_noname, 0x35000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | 4u); }
    size_t p_noi = cb_off; cb32(0);      /* cbz w23 -> kbd */
    e_adrp(1, G_SEARCHQ); e_addi(1, 1, (uint32_t)(G_SEARCHQ & 0xFFF));
    uint64_t l_kbd = cbpc();
    e_movi(2, 1);                        /* KB_START_CANCELS */
    e_bl(A_KBD);
    e_mov(21, 0);                        /* query */
    e_bl(A_BGREUPLOAD);
    e_bl(A_POLL);
    e_bl(A_PADRESET);
    size_t p_nq = cb_off; cb32(0);       /* cbz x21 -> cancel */
    e_ldrb(0, 21, 0);
    size_t p_eq0 = cb_off; cb32(0);      /* cbz w0 -> cancel */
    /* search_query = query */
    e_adrp(0, G_SEARCHQ); e_addi(0, 0, (uint32_t)(G_SEARCHQ & 0xFFF));
    e_movi(1, 0x100);
    e_adrp(2, L_FMT_S); e_addi(2, 2, (uint32_t)(L_FMT_S & 0xFFF));
    e_mov(3, 21);
    e_bl(P_SNPRINTF);
    e_mov(0, 21); e_bl(P_FREE);
    /* заголовок "Поиск: q" в буфер на стеке */
    e_addi(0, 31, 0x60);
    e_movi(1, 0x100);
    e_adrp(2, s_title); e_addi(2, 2, (uint32_t)(s_title & 0xFFF));
    e_adrp(3, G_SEARCHQ); e_addi(3, 3, (uint32_t)(G_SEARCHQ & 0xFFF));
    e_bl(P_SNPRINTF);
    /* edit -> top, initial -> новый Directory */
    size_t p_edit = cb_off; cb32(0);     /* cbnz w23 -> edit_build */
    e_adrp(0, s_tmpdir); e_addi(0, 0, (uint32_t)(s_tmpdir & 0xFFF));
    e_movi(1, 0);
    e_bl(A_DIR_NEW);
    e_mov(19, 0);
    size_t p_dn = cb_off; cb32(0);       /* cbz x19 -> cancel */
    e_ldr_x(0, 19, 0); e_bl(P_FREE);
    e_adrp(0, L_FAUXSEARCH); e_addi(0, 0, (uint32_t)(L_FAUXSEARCH & 0xFFF));
    e_bl(P_STRDUP);
    e_str_x(0, 19, 0);
    size_t p_common = cb_off; cb32(0);   /* b -> common */
    uint64_t l_edit_build = cbpc();
    e_adrp(0, G_TOP); e_ldr_x(19, 0, (uint32_t)(G_TOP & 0xFFF));
    size_t p_et = cb_off; cb32(0);       /* cbz x19 -> cancel */
    uint64_t l_common = cbpc();
    /* общее: заменить entries и name */
    e_ldr_x(0, 19, 0x10); e_bl(A_ENTRYARRAY_FREE);
    e_bl(A_ARRAY_NEW);
    e_str_x(0, 19, 0x10);
    e_ldr_x(0, 19, 8); e_bl(P_FREE);
    e_addi(0, 31, 0x60);
    e_bl(P_STRDUP);
    e_str_x(0, 19, 8);
    /* заполнить */
    e_mov(0, 20); e_mov(1, 19);
    e_bl(fill_va);
    /* пусто -> снять миниатюру/фон с экрана */
    e_ldr_x(0, 19, 0x10); e_ldr_w(0, 0, 0);
    size_t p_nonempty = cb_off; cb32(0); /* cbnz w0 -> skip */
    e_adrp(0, 0x4d97d0ULL); e_ldr_x(0, 0, (uint32_t)(0x4d97d0ULL & 0xFFF));
    size_t p_noscreen = cb_off; cb32(0); /* cbz x0 -> skip */
    e_str_x(0, 31, 0x58);
    e_ldr_x(1, 0, 8);                    /* screen->format */
    e_mov(0, 1);
    e_movi(1, 0); e_movi(2, 0); e_movi(3, 0);
    e_bl(A_MAPRGB);
    e_mov(2, 0);
    e_ldr_x(0, 31, 0x58);
    e_movi(1, 0);
    e_bl(A_FILLRECT);
    /* и заставить загрузчик картинок забыть обложку */
    e_adrp(0, s_empty); e_addi(0, 0, (uint32_t)(s_empty & 0xFFF));
    e_movi(1, 0);
    e_bl(A_LOADTHUMB);
    uint64_t l_nonempty = cbpc();
    e_str_w(31, 19, 0x8c);               /* selected = 0 */
    e_movi(0, 0); e_bl(A_ROWCOUNT);
    e_ldr_x(1, 19, 0x10); e_ldr_w(2, 1, 0);
    e_movi(3, 1);
    e_cmp_i(0, 0);
    e_csel(0, 0, 3, 0xC /*GT*/);
    e_cmp_r(0, 2);
    e_csel(0, 0, 2, 0xD /*LE*/);
    e_stp_w_off(31, 0, 19, 0x90);        /* start=0, end */
    /* initial: push + top */
    size_t p_push = cb_off; cb32(0);     /* cbnz w23 -> pushed (edit не пушит) */
    e_adrp(0, G_STACK); e_ldr_x(0, 0, (uint32_t)(G_STACK & 0xFFF));
    e_mov(1, 19);
    e_bl(A_ARRAY_PUSH);
    e_adrp(0, G_TOP); e_str_x(19, 0, (uint32_t)(G_TOP & 0xFFF));
    uint64_t l_pushed = cbpc();
    e_movi(0, 1); e_bl(0x4117d0);        /* LAYER_SCROLLTEXT */
    e_bl(0x40c6f0);                      /* ScrollText_clear */
    e_ldr_x(1, 19, 0x10); e_ldr_w(2, 1, 0);
    e_cmp_i(2, 0);
    size_t p_nosel = cb_off; cb32(0);    /* b.le -> ret1 */
    e_ldr_x(0, 1, 8);
    e_ldr_x(0, 0, 0);
    e_bl(0x4a6200);                      /* readyResume(items[0]) */
    s_ret1 = cbpc();
    e_movi(0, 1);
    size_t p_ret = cb_off; cb32(0);      /* b -> ret */
    s_cancel = cbpc();
    e_movi(0, 0);
    uint64_t s_ret = cbpc();
    e_ldr_x(30, 31, 0x50);
    e_ldp_off(27, 28, 31, 8);
    e_ldp_off(25, 26, 31, 6);
    e_ldp_off(23, 24, 31, 4);
    e_ldp_off(21, 22, 31, 2);
    e_ldp_post(19, 20, 31, 46);
    e_ret();
    /* fixups search */
    fix_cbz_cave(p_ini, l_initial_console, 0);
    fix_bcond_cave(p_sc, 0xB /*LT*/, s_cancel);
    {   int64_t d = (int64_t)l_console_ready - (int64_t)(cave_vaddr + p_cr);
        wr32(cave + p_cr, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    fix_cbz64_cave(p_ct, s_cancel, 20);
    fix_cbz_cave(p_noi, l_kbd, 23);
    {   int64_t d = (int64_t)l_nonempty - (int64_t)(cave_vaddr + p_nonempty);
        wr32(cave + p_nonempty, 0x35000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | 0u); }
    fix_cbz64_cave(p_noscreen, l_nonempty, 0);
    fix_cbz64_cave(p_nq, s_cancel, 21);
    fix_cbz_cave(p_eq0, s_cancel, 0);
    {   int64_t d = (int64_t)l_edit_build - (int64_t)(cave_vaddr + p_edit);
        wr32(cave + p_edit, 0x35000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | 23u); }
    {   int64_t d = (int64_t)l_common - (int64_t)(cave_vaddr + p_common);
        wr32(cave + p_common, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    fix_cbz64_cave(p_et, s_cancel, 19);
    fix_cbz64_cave(p_dn, s_cancel, 19);
    {   int64_t d = (int64_t)l_pushed - (int64_t)(cave_vaddr + p_push);
        wr32(cave + p_push, 0x35000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | 23u); }
    fix_bcond_cave(p_nosel, 0xD, s_ret1);
    {   int64_t d = (int64_t)s_ret - (int64_t)(cave_vaddr + p_ret);
        wr32(cave + p_ret, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }

    /* ==================== leaveList: назад в поиск ====================
     * Если top — результаты, открыть клавиатуру (прошлый запрос).
     * Подтвердили — остаёмся на обновлённых результатах; отмена — выходим. */
    cs_leave_hook_va = cave_vaddr + cb_off;
    e_stp_pre(19, 20, 31, -8);           /* 0x40 */
    e_stp_off(0, 1, 31, 2);              /* 0x10 */
    e_stp_off(2, 3, 31, 4);              /* 0x20 */
    e_stp_off(29, 30, 31, 6);            /* 0x30 */
    e_bl(A_ISSEARCH);
    size_t lv_orig = 0;
    size_t lv_no = cb_off; cb32(0);      /* cbz w0 -> leave_orig */
    e_bl(search_va);
    size_t lv_stay = cb_off; cb32(0);    /* cbz w0 -> leave_orig */
    e_ldp_off(2, 3, 31, 4);
    e_ldp_off(0, 1, 31, 2);
    e_ldp_off(29, 30, 31, 6);
    e_ldp_post(19, 20, 31, 8);
    e_ret();
    lv_orig = cbpc();
    e_ldp_off(2, 3, 31, 4);
    e_ldp_off(0, 1, 31, 2);
    e_ldp_off(29, 30, 31, 6);
    e_ldp_post(19, 20, 31, 8);
    e_stp_pre(19, 20, 31, -10);          /* оригинальный пролог 0x50 */
    e_b(0x416604ULL);
    fix_cbz_cave(lv_no, lv_orig, 0);
    fix_cbz_cave(lv_stay, lv_orig, 0);

    /* ==================== подсказки на результатах ====================
     * B «Назад в меню поиска», X «Продолжить» (если есть), A «Открыть».
     * Только для renderHints (0x4993f0..0x499898); остальные экраны не трогаем. */
    cs_hint_hook_va = cave_vaddr + cb_off;
    e_stp_pre(19, 20, 31, -8);           /* 0x40 */
    e_stp_off(0, 1, 31, 2);
    e_stp_off(2, 3, 31, 4);
    e_stp_off(29, 30, 31, 6);
    e_mov(19, 1);                        /* pairs */
    e_adrp(9, 0x4993f0ULL); e_addi(9, 9, 0x3f0);
    e_sub_reg(9, 30, 9);
    e_cmp_i(9, 0x4a8);
    size_t h_hi = cb_off; cb32(0);       /* b.hi -> pass */
    e_bl(A_ISSEARCH);
    size_t h_no = cb_off; cb32(0);       /* cbz w0 -> pass */
    /* первый пара — B/BACK; меняем только текст, остальные подсказки
     * (Y netplay, X resume, A open) остаются штатными и условными */
    e_adrp(0, s_back); e_addi(0, 0, (uint32_t)(s_back & 0xFFF));
    e_str_x(0, 19, 8);
    e_movi(0, 24);
    e_str_x(0, 31, 0x28);                /* left = 24 (saved x3) */
    uint64_t h_pass = cbpc();
    e_ldp_off(2, 3, 31, 4);
    e_ldp_off(0, 1, 31, 2);
    e_ldp_off(29, 30, 31, 6);
    e_ldp_post(19, 20, 31, 8);
    cb32(0xD10843FFu);                   /* sub sp,sp,#0x210 */
    e_b(0x4293c4ULL);
    fix_bcond_cave(h_hi, 0x8 /*HI*/, h_pass);
    fix_cbz_cave(h_no, h_pass, 0);

    /* ==================== «Продолжить» в начале списка консоли ====================
     * Берём из recents самую свежую запись, которая лежит в ТЕКУЩЕЙ папке
     * консоли (как верхняя подходящая строка «Недавних»), и вставляем её
     * копию первой строкой: unique — «» <имя>», alpha = -1.
     * Всё в памяти: только поля структур Recent, без stat/чтения файлов.
     * Один проход на список: serial Directory пишется в cont_state_va, дальше
     * выход по одному сравнению (и по маркеру alpha == -1 после вставки). */
    /* ==================== метка «запуск со строки Продолжить» ====================
     * Строка «Продолжить» — копия игры с alpha == -1. При её запуске пишем
     * /tmp/.nxflag (4 байта, маркер). После игры nextui стартует заново, и
     * хук loadLast() оставляет выбор на строке «Продолжить». */
    uint64_t flag_check_va = cave_vaddr + cb_off;
    e_stp_pre(29, 30, 31, -6);           /* 0x30 */
    e_stp_off(19, 20, 31, 2);
    e_str_x(21, 31, 0x20);
    e_adrp(0, s_flag); e_addi(0, 0, (uint32_t)(s_flag & 0xFFF));
    e_adrp(1, s_rb); e_addi(1, 1, (uint32_t)(s_rb & 0xFFF));
    e_bl(P_FOPEN);
    size_t fc_out = cb_off; cb32(0);     /* cbz x0 -> out0 */
    e_mov(19, 0);
    e_addi(0, 31, 0x24);
    e_movi(1, 4); e_movi(2, 1); e_mov(3, 19);
    e_bl(P_FREAD);
    e_mov(0, 19); e_bl(P_FCLOSE);
    e_adrp(0, s_flag); e_addi(0, 0, (uint32_t)(s_flag & 0xFFF));
    e_bl(P_REMOVE);
    e_ldr_w(9, 31, 0x24);                /* маркер из файла */
    e_movi(10, 0xC0DE);
    e_cmp_r(9, 10);
    size_t fc_nm = cb_off; cb32(0);      /* b.ne -> out0 */
    e_movi(0, 1);
    size_t fc_b = cb_off; cb32(0);       /* b -> epilogue */
    uint64_t fc_out0 = cbpc();
    e_movi(0, 0);
    uint64_t fc_epi = cbpc();
    e_ldr_x(21, 31, 0x20);
    e_ldp_off(19, 20, 31, 2);
    e_ldp_post(29, 30, 31, 6);
    e_ret();
    fix_cbz64_cave(fc_out, fc_out0, 0);
    fix_bcond_cave(fc_nm, 0x1 /*NE*/, fc_out0);
    {   int64_t d = (int64_t)fc_epi - (int64_t)(cave_vaddr + fc_b);
        wr32(cave + fc_b, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }

    /* хук на bl openRom в Entry_open: отметить запуск строки «Продолжить» */
    cs_launch_hook_va = cave_vaddr + cb_off;
    e_stp_pre(0, 1, 31, -8);             /* 0x40 */
    e_stp_off(2, 3, 31, 2);
    e_str_x(30, 31, 0x20);
    e_str_x(19, 31, 0x30);
    e_ldr_w(9, 21, 0x1c);                /* entry->alpha */
    e_add_w(9, 9, 1);
    size_t lh_skip1 = cb_off; cb32(0);   /* cbnz w9 -> skip */
    e_movi(10, 0xC0DE);
    e_str_w(10, 31, 0x28);
    e_adrp(0, s_flag); e_addi(0, 0, (uint32_t)(s_flag & 0xFFF));
    e_adrp(1, s_wb); e_addi(1, 1, (uint32_t)(s_wb & 0xFFF));
    e_bl(P_FOPEN);
    size_t lh_no = cb_off; cb32(0);      /* cbz x0 -> skip */
    e_mov(19, 0);
    e_addi(0, 31, 0x28);
    e_movi(1, 4); e_movi(2, 1); e_mov(3, 19);
    e_bl(P_FWRITE);
    e_mov(0, 19); e_bl(P_FCLOSE);
    uint64_t lh_skip = cbpc();
    e_ldr_x(19, 31, 0x30);
    e_ldr_x(30, 31, 0x20);
    e_ldp_off(2, 3, 31, 2);
    e_ldp_post(0, 1, 31, 8);
    e_b(0x4a50f0ULL);
    fix_cbnz_cave(lh_skip1, lh_skip, 9);
    fix_cbz64_cave(lh_no, lh_skip, 0);

    /* ==================== восстановление после игры ====================
     * main вызывает loadLast(): тот выделяет сыгранную игру по /tmp/last.txt.
     * Если игру запускали со строки «Продолжить», ставим выбор на неё (0). */
    cs_loadlast_hook_va = cave_vaddr + cb_off;
    e_stp_pre(29, 30, 31, -8);           /* 0x40 */
    e_stp_off(19, 20, 31, 2);
    e_str_x(21, 31, 0x20);
    e_bl(0x4aa060ULL);                   /* loadLast() */
    e_adrp(9, G_TOP); e_ldr_x(9, 9, (uint32_t)(G_TOP & 0xFFF));
    size_t ll_nt = cb_off; cb32(0);      /* cbz x9 -> out */
    e_ldr_x(10, 9, 0);
    size_t ll_np = cb_off; cb32(0);      /* cbz x10 -> out */
    e_mov(0, 10);
    e_adrp(1, s_roms); e_addi(1, 1, (uint32_t)(s_roms & 0xFFF));
    e_movi(2, 17);
    e_bl(P_STRNCMP);
    size_t ll_nr = cb_off; cb32(0);      /* cbnz w0 -> out */
    e_bl(flag_check_va);
    size_t ll_noflag = cb_off; cb32(0);  /* cbz w0 -> direct_game */
    /* запускали строку «Продолжить»: выбор на ней (index 0) */
    e_adrp(9, G_TOP); e_ldr_x(9, 9, (uint32_t)(G_TOP & 0xFFF));
    size_t ll_nt2 = cb_off; cb32(0);     /* cbz x9 -> out */
    e_str_w(31, 9, 0x8c);
    e_str_w(31, 9, 0x90);
    size_t ll_row_b = cb_off; cb32(0);   /* b -> out */
    /* обычная игра: loadLast выделил индекс k без нашей строки; после
       вставки строка сдвинет игры на 1 — заранее берём k+1 */
    uint64_t ll_direct = cbpc();
    e_adrp(9, G_TOP); e_ldr_x(9, 9, (uint32_t)(G_TOP & 0xFFF));
    size_t ll_nt3 = cb_off; cb32(0);     /* cbz x9 -> out */
    e_ldr_w(10, 9, 0x8c);
    e_add_w(10, 10, 1);
    e_str_w(10, 9, 0x8c);
    uint64_t ll_out = cbpc();
    e_ldr_x(21, 31, 0x20);
    e_ldp_off(19, 20, 31, 2);
    e_ldp_post(29, 30, 31, 8);
    e_ret();
    fix_cbz64_cave(ll_nt, ll_out, 9);
    fix_cbz64_cave(ll_np, ll_out, 10);
    fix_cbnz_cave(ll_nr, ll_out, 0);
    fix_cbz_cave(ll_noflag, ll_direct, 0);
    fix_cbz64_cave(ll_nt2, ll_out, 9);
    fix_cbz64_cave(ll_nt3, ll_out, 9);
    {   int64_t d = (int64_t)ll_out - (int64_t)(cave_vaddr + ll_row_b);
        wr32(cave + ll_row_b, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }

    uint64_t cont_va = cave_vaddr + cb_off;
    e_stp_pre(19, 20, 31, -44);          /* 0x160, буфер 0x60..0x160 */
    e_stp_off(21, 22, 31, 2);
    e_stp_off(23, 24, 31, 4);
    e_stp_off(25, 26, 31, 6);
    e_stp_off(27, 28, 31, 8);
    e_str_x(30, 31, 0x50);
    e_adrp(28, cont_state_va);
    e_addi(28, 28, (uint32_t)(cont_state_va & 0xFFF));
    e_adrp(0, G_TOP); e_ldr_x(19, 0, (uint32_t)(G_TOP & 0xFFF));
    size_t c_notop = cb_off; cb32(0);
    e_ldr_x(20, 19, 0);
    size_t c_nopath = cb_off; cb32(0);
    e_ldr_x(21, 19, 0x10);
    size_t c_noent = cb_off; cb32(0);
    e_ldr_w(23, 21, 0);                  /* count */
    size_t c_empty = cb_off; cb32(0);
    e_ldr_x(22, 21, 8);                  /* items */
    size_t c_noitems = cb_off; cb32(0);
    /* только папки под Roms/ */
    e_mov(0, 20);
    e_adrp(1, s_roms); e_addi(1, 1, (uint32_t)(s_roms & 0xFFF));
    e_movi(2, 17);
    e_bl(P_STRNCMP);
    size_t c_notroms = cb_off; cb32(0);  /* cbnz w0 -> done */
    e_mov(0, 20); e_bl(P_STRLEN);
    e_mov(25, 0);                        /* x25: длина пути консоли */
    e_cmp_i(25, 12);
    size_t c_short0 = cb_off; cb32(0);   /* b.lt -> done */
    /* хеш пути консоли — по нему узнаём, к какой консоли относится позиция */
    e_movi(9, 0);                        /* i */
    e_movi(10, 0);                       /* hash = 0 */
    uint64_t c_hloop = cbpc();
    e_cmp_r(9, 25);
    size_t c_hdone = cb_off; cb32(0);    /* b.ge -> done */
    e_ldrb_reg(11, 20, 9);
    e_add_reg_shift(12, 10, 10, 5);      /* 33*h */
    e_add_w_reg(10, 12, 11);             /* + c */
    e_add_w(9, 9, 1);
    e_b(c_hloop);
    uint64_t c_hend = cbpc();
    e_str_w(10, 31, 0x58);
    fix_bcond_cave(c_hdone, 0xA /*GE*/, c_hend);
    /* строка уже вставлена? (маркер alpha == -1) */
    e_ldr_x(9, 22, 0);
    size_t c_nofirst = cb_off; cb32(0);
    e_ldr_w(10, 9, 0x1c);
    e_add_w(10, 10, 1);
    size_t c_has = cb_off; cb32(0);
    /* ---- перебор истории: самая свежая игра этой консоли ---- */
    e_movi(26, 0);                       /* i */
    uint64_t c_sloop = cbpc();
    e_mov(0, 26);
    e_bl(A_RECENTS_AT);
    size_t c_norec = cb_off; cb32(0);    /* cbz x0 -> no_pick */
    e_mov(27, 0);                        /* Recent* */
    e_ldrb(1, 27, 0x10);                 /* available */
    size_t c_unavail = cb_off; cb32(0);  /* cbz w1 -> next */
    e_ldr_x(24, 27, 0);                  /* путь recent (без /mnt/SDCARD) */
    size_t c_norp = cb_off; cb32(0);     /* cbz x24 -> next */
    e_mov(0, 24);
    e_addi(1, 20, 11);
    e_sub_w(2, 25, 11);
    e_bl(P_STRNCMP);
    size_t c_otherdir = cb_off; cb32(0); /* cbnz w0 -> next */
    e_sub_w(15, 25, 11);
    e_ldrb_reg(1, 24, 15);
    e_cmp_i(1, 0x2f);
    size_t c_noslash = cb_off; cb32(0);  /* b.ne -> next */
    /* игра из этой папки есть в видимом списке? */
    e_movi(27, 0);                       /* j (Recent* больше не нужен) */
    uint64_t c_mloop = cbpc();
    e_cmp_r(27, 23);
    size_t c_mend = cb_off; cb32(0);     /* b.ge -> next recent */
    e_ldr_reg(9, 22, 27, 3);
    size_t c_mnull = cb_off; cb32(0);    /* cbz x9 -> mnext */
    e_ldr_x(0, 9, 0);
    size_t c_pnull = cb_off; cb32(0);    /* cbz x0 -> mnext */
    e_addi(0, 0, 11);
    e_mov(1, 24);
    e_bl(P_STRCMP);
    size_t c_strdiff = cb_off; cb32(0);  /* cbnz w0 -> mnext */
    e_ldr_reg(9, 22, 27, 3);             /* x9 = запись списка */
    size_t c_jfound = cb_off; cb32(0);   /* b -> found */
    uint64_t c_mnext = cbpc();
    e_add_w(27, 27, 1);
    e_b(c_mloop);
    uint64_t c_next = cbpc();
    e_add_w(26, 26, 1);
    e_b(c_sloop);
    uint64_t c_nopick = cbpc();
    size_t c_np_done = cb_off; cb32(0);  /* b -> done */
    /* ---- нашли: создаём строку из записи списка ---- */
    uint64_t c_found = cbpc();
    e_ldr_x(0, 9, 0);
    e_ldr_w(1, 9, 0x18);
    e_ldr_x(2, 9, 8);
    e_bl(A_ENTRY_NEW_NAMED);
    size_t c_alloc = cb_off; cb32(0);    /* cbz x0 -> done */
    e_mov(27, 0);
    e_addi(0, 31, 0x60);
    e_movi(1, 0x100);
    e_adrp(2, s_fmt_ss); e_addi(2, 2, (uint32_t)(s_fmt_ss & 0xFFF));
    e_adrp(3, s_cont_prefix); e_addi(3, 3, (uint32_t)(s_cont_prefix & 0xFFF));
    e_ldr_x(4, 27, 8);
    e_bl(P_SNPRINTF);
    e_addi(0, 31, 0x60);
    e_bl(P_STRDUP);
    size_t c_nodisp = cb_off; cb32(0);   /* cbz x0 -> fail */
    e_str_x(0, 27, 0x10);                /* unique = отображаемая строка */
    e_movn(1, 0);
    e_str_w(1, 27, 0x1c);                /* alpha = -1: наш маркер */
    e_mov(0, 21); e_mov(1, 27);
    e_bl(A_ARRAY_PUSH);
    size_t c_pushfail = cb_off; cb32(0);
    e_ldr_x(22, 21, 8);                  /* items (после возможного realloc) */
    e_ldr_w(10, 21, 0);
    e_subi(11, 10, 1);
    e_addi(0, 22, 8);
    e_mov(1, 22);
    e_add_reg_shift(2, 31, 11, 3);       /* memmove(items+1, items, n*8) */
    e_bl(P_MEMMOVE);
    e_str_x(27, 22, 0);                  /* items[0] = наша строка */
    e_ldr_w(10, 19, 0x18);               /* alphas.count */
    e_cmp_i(10, 28);
    size_t c_acap = cb_off; cb32(0);     /* b.le -> cap_ok */
    e_movi(10, 28);
    uint64_t c_cap_ok = cbpc();
    e_movi(11, 0);
    e_addi(13, 19, 0x1c);
    uint64_t c_aloop = cbpc();
    e_cmp_r(11, 10);
    size_t c_adone = cb_off; cb32(0);
    e_add_reg_shift(12, 13, 11, 2);
    e_ldr_w(14, 12, 0);
    e_add_w(14, 14, 1);
    e_str_w(14, 12, 0);
    e_add_w(11, 11, 1);
    e_b(c_aloop);
    uint64_t c_aend = cbpc();
    e_movi(0, 0); e_bl(A_ROWCOUNT);
    e_ldr_x(1, 19, 0x10); e_ldr_w(2, 1, 0);
    e_movi(3, 1);
    e_cmp_i(0, 0);
    e_csel(0, 0, 3, 0xC);                /* rows = max(rows,1) */
    e_cmp_r(0, 2);
    e_csel(0, 0, 2, 0xD);                /* rows = min(rows,count) */
    /* Первый список в процессе — тот, что открыл loadLast после игры:
       selected там уже указывает на нужную игру (хук ниже сдвинул на +1).
       Любой следующий вход в консоль начинаем со строки «Продолжить». */
    e_adrp(9, cont_state_va); e_addi(9, 9, (uint32_t)(cont_state_va & 0xFFF));
    e_ldrb(10, 9, 0);
    e_movi(11, 1);
    e_strb(11, 9, 0);
    size_t c_norm = cb_off; cb32(0);     /* cbnz w10 -> continue_row */
    e_ldr_w(24, 19, 0x8c);               /* selected */
    size_t c_fresh = cb_off; cb32(0);    /* cbz w24 -> continue_row */
    /* окно сдвигаем только если список был прокручен */
    e_ldr_w(25, 19, 0x90);               /* start */
    e_cmp_i(25, 0);
    size_t c_nostart = cb_off; cb32(0);  /* b.eq -> start0 */
    e_add_w(25, 25, 1);
    e_sub_w_reg(5, 2, 0);                /* count-rows */
    e_cmp_r(25, 5); e_csel(25, 25, 5, 0xD);
    e_str_w(25, 19, 0x90);
    e_add_w_reg(6, 25, 0);               /* end = start+rows */
    e_cmp_r(6, 2); e_csel(6, 6, 2, 0xD);
    e_str_w(6, 19, 0x94);
    size_t c_sj = cb_off; cb32(0);       /* b -> after_all */
    uint64_t c_start0 = cbpc();
    e_cmp_r(24, 0);                      /* игра помещается в окно? */
    size_t c_fits = cb_off; cb32(0);     /* b.lt -> fits */
    e_movi(25, 1);
    e_str_w(25, 19, 0x90);               /* start = 1 */
    e_add_w_reg(6, 25, 0);
    e_cmp_r(6, 2); e_csel(6, 6, 2, 0xD);
    e_str_w(6, 19, 0x94);
    size_t c_sj2 = cb_off; cb32(0);      /* b -> after_all */
    uint64_t c_fits_l = cbpc();
    e_str_w(0, 19, 0x94);                /* end = rows */
    size_t c_sj3 = cb_off; cb32(0);      /* b -> after_all */
    /* свежее открытие или строка «Продолжить»: start=0, selected=0 */
    uint64_t c_cont_l = cbpc();
    e_str_w(31, 19, 0x8c);
    e_str_w(31, 19, 0x90);
    e_cmp_r(0, 2); e_csel(0, 0, 2, 0xD);
    e_str_w(0, 19, 0x94);
    uint64_t c_after2 = cbpc();
    fix_cbnz_cave(c_norm, c_cont_l, 10);
    fix_cbz_cave(c_fresh, c_cont_l, 24);
    fix_bcond_cave(c_nostart, 0x0 /*EQ*/, c_start0);
    fix_bcond_cave(c_fits, 0xB /*LT*/, c_fits_l);

    {   int64_t d = (int64_t)c_after2 - (int64_t)(cave_vaddr + c_sj);
        wr32(cave + c_sj, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    {   int64_t d = (int64_t)c_after2 - (int64_t)(cave_vaddr + c_sj2);
        wr32(cave + c_sj2, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    {   int64_t d = (int64_t)c_after2 - (int64_t)(cave_vaddr + c_sj3);
        wr32(cave + c_sj3, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    e_adrp(0, 0x4d7000ULL); e_movi(1, 1); e_strb(1, 0, 0xc04); /* dirty */
    size_t c_success = cb_off; cb32(0);  /* b -> done */
    uint64_t c_fail = cbpc();
    e_mov(0, 27); e_bl(A_ENTRY_FREE);
    size_t c_fail_done = cb_off; cb32(0); /* b -> done */
    uint64_t c_done = cbpc();
    uint64_t c_epilogue = cbpc();
    e_ldr_x(30, 31, 0x50);
    e_ldp_off(27, 28, 31, 8);
    e_ldp_off(25, 26, 31, 6);
    e_ldp_off(23, 24, 31, 4);
    e_ldp_off(21, 22, 31, 2);
    e_ldp_post(19, 20, 31, 44);
    e_ret();
    /* ---- fixups ---- */
    fix_cbz64_cave(c_notop, c_epilogue, 19);
    fix_cbz64_cave(c_nopath, c_epilogue, 20);
    fix_cbz64_cave(c_noent, c_epilogue, 21);
    fix_cbz_cave(c_empty, c_epilogue, 23);
    fix_cbz64_cave(c_noitems, c_epilogue, 22);
    fix_cbz64_cave(c_nofirst, c_epilogue, 9);
    fix_cbz_cave(c_has, c_done, 10);
    {   int64_t d = (int64_t)c_epilogue - (int64_t)(cave_vaddr + c_notroms);
        wr32(cave + c_notroms, 0x35000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | 0u); }
    fix_bcond_cave(c_short0, 0xB /*LT*/, c_epilogue);
    fix_cbz64_cave(c_norec, c_nopick, 0);
    fix_cbz_cave(c_unavail, c_next, 1);
    fix_cbz64_cave(c_norp, c_next, 24);
    {   int64_t d = (int64_t)c_next - (int64_t)(cave_vaddr + c_otherdir);
        wr32(cave + c_otherdir, 0x35000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | 0u); }
    fix_bcond_cave(c_noslash, 0x1 /*NE*/, c_next);
    fix_bcond_cave(c_mend, 0xA /*GE*/, c_next);
    fix_cbz64_cave(c_mnull, c_mnext, 9);
    fix_cbz64_cave(c_pnull, c_mnext, 0);
    {   int64_t d = (int64_t)c_mnext - (int64_t)(cave_vaddr + c_strdiff);
        wr32(cave + c_strdiff, 0x35000000u | (((uint32_t)((d >> 2) & 0x7FFFF)) << 5) | 0u); }
    {   int64_t d = (int64_t)c_found - (int64_t)(cave_vaddr + c_jfound);
        wr32(cave + c_jfound, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    {   int64_t d = (int64_t)c_done - (int64_t)(cave_vaddr + c_np_done);
        wr32(cave + c_np_done, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    fix_cbz64_cave(c_alloc, c_epilogue, 0);
    fix_cbz64_cave(c_nodisp, c_fail, 0);
    fix_cbz_cave(c_pushfail, c_fail, 0);
    {   int64_t d = (int64_t)c_done - (int64_t)(cave_vaddr + c_fail_done);
        wr32(cave + c_fail_done, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    fix_bcond_cave(c_acap, 0xD /*LE*/, c_cap_ok);
    fix_bcond_cave(c_adone, 0xA /*GE*/, c_aend);
    {   int64_t d = (int64_t)c_done - (int64_t)(cave_vaddr + c_success);
        wr32(cave + c_success, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }

    /* хук в начале GameList_handleInput: проверка один раз на Directory */
    cs_handle_hook_va = cave_vaddr + cb_off;
    e_stp_pre(0, 1, 31, -6);             /* 0x30 */
    e_stp_off(2, 3, 31, 2);
    e_str_x(30, 31, 0x20);
    e_bl(cont_va);
    e_ldr_x(30, 31, 0x20);
    e_ldp_off(2, 3, 31, 2);
    e_ldp_post(0, 1, 31, 6);
    cb32(0xD11C43FFu);                   /* sub sp,sp,#0x710 */
    e_b(0x41d844ULL);

    /* ==================== обработчик id 42 ==================== */
    cs_stub_act_va = cave_vaddr + cb_off;
    e_cmp_i(0, 42);
    size_t p_ne = cb_off; cb32(0);
    e_stp_pre(29, 30, 31, -2);
    e_bl(search_va);
    e_ldp_post(29, 30, 31, 2);
    e_ret();
    uint64_t l_orig = cbpc();
    e_stp_pre(19, 20, 31, -16);
    e_b(0x49c334ULL);
    fix_bcond_cave(p_ne, 0x1, l_orig);

    /* ==================== пункт меню ==================== */
    cs_stub_item_va = cave_vaddr + cb_off;
    e_adrp(0, G_TOP); e_ldr_x(0, 0, (uint32_t)(G_TOP & 0xFFF));
    size_t g1 = cb_off; cb32(0);
    e_ldr_x(0, 0, 0);
    size_t g2 = cb_off; cb32(0);
    e_adrp(1, s_roms); e_addi(1, 1, (uint32_t)(s_roms & 0xFFF));
    e_movi(2, 17);
    e_bl(P_STRNCMP);
    size_t g3 = cb_off; cb32(0);
    e_bl(A_ISSEARCH);
    size_t g4 = cb_off; cb32(0);
    uint64_t l_type = cbpc();
    e_ldr_w(0, 19, 0x18);
    e_cmp_i(0, 2);
    size_t p_eq = cb_off; cb32(0);
    e_mov(0, 19);
    e_bl(A_ENTRY_FOLDER);
    size_t p_cbz = cb_off; cb32(0);
    uint64_t l_add = cbpc();
    e_addi(0, 31, 0x240);
    e_addi(1, 31, 0x3c);
    e_adrp(2, s_label); e_addi(2, 2, (uint32_t)(s_label & 0xFFF));
    e_movi(3, 42);
    e_bl(A_CTX_ADD);
    uint64_t l_skip = cbpc();
    e_ldr_w(19, 31, 0x3c);
    e_b(0x41c914ULL);
    fix_bcond_cave(p_eq, 0x0, l_add);
    fix_cbz_cave(p_cbz, l_skip, 0);
    fix_cbz64_cave(g1, l_skip, 0);
    fix_cbz64_cave(g2, l_skip, 0);
    fix_cbz_cave(g3, l_type, 0);         /* путь под Roms/ -> пункт есть */
    fix_cbz_cave(g4, l_skip, 0);         /* и в результатах поиска */

    cs_stub_item2_va = cave_vaddr + cb_off;
    e_adrp(0, G_TOP); e_ldr_x(0, 0, (uint32_t)(G_TOP & 0xFFF));
    size_t h1 = cb_off; cb32(0);
    e_ldr_x(0, 0, 0);
    size_t h2 = cb_off; cb32(0);
    e_adrp(1, s_roms); e_addi(1, 1, (uint32_t)(s_roms & 0xFFF));
    e_movi(2, 17);
    e_bl(P_STRNCMP);
    size_t h3 = cb_off; cb32(0);
    e_bl(A_ISSEARCH);
    size_t h4 = cb_off; cb32(0);
    uint64_t l_type2 = cbpc();
    e_ldr_w(0, 21, 0x18);
    e_cmp_i(0, 2);
    size_t q_eq = cb_off; cb32(0);
    e_mov(0, 21);
    e_bl(A_ENTRY_FOLDER);
    size_t q_cbz = cb_off; cb32(0);
    uint64_t q_add = cbpc();
    e_addi(0, 31, 0x2d0);
    e_addi(1, 31, 0xd0);
    e_adrp(2, s_label); e_addi(2, 2, (uint32_t)(s_label & 0xFFF));
    e_movi(3, 42);
    e_bl(A_CTX_ADD);
    uint64_t q_skip = cbpc();
    e_ldr_w(1, 31, 0xd0);
    e_b(0x41e3bcULL);
    fix_bcond_cave(q_eq, 0x0, q_add);
    fix_cbz_cave(q_cbz, q_skip, 0);
    fix_cbz64_cave(h1, q_skip, 0);
    fix_cbz64_cave(h2, q_skip, 0);
    fix_cbz_cave(h3, l_type2, 0);
    fix_cbz_cave(h4, q_skip, 0);

    cave_len = cb_off;
    return 1;
}


/* ==================== доработки клавиатуры поиска ====================
 * 1) заголовок «Поиск в консоли <Имя>»: префикс серый, имя консоли белое,
 *    всё по центру (в строке-запросе имя отделено байтом 0x01);
 * 2) подсказки внизу по центру (заменён только вызов из клавиатуры);
 * 3) у клавиш «Пробел»/«Готово» справа рисуются значки L1/R1, а сами L1/R1
 *    вставляют пробел и подтверждают ввод. */

static uint64_t s_kbpref, s_kbl1, s_kbr1, s_kbempty, s_kbgray, s_kbwhite, s_kbblack;

/* заголовок: x27 = screen, [sp+0xe8] = title, [sp+0x8c] = center_x,
 * [sp+0x60] -> таблица шрифтов (+0x20 font.small), w22 = y.
 * Возврат — в 0x42ac78. */
static uint64_t build_kb_title(void) {
    uint64_t va = cave_vaddr + cb_off;
    e_stp_pre(19, 20, 31, -14);          /* 0xE0 */
    e_stp_off(21, 22, 31, 2);
    e_stp_off(23, 24, 31, 4);
    e_stp_off(25, 26, 31, 6);
    e_stp_off(27, 28, 31, 8);
    e_str_x(30, 31, 0x50);
    e_mov(24, 22);                       /* y */
    e_addi(9, 31, 0x70);                 /* sp вызывающего (kb_draw) */
    e_ldr_x(1, 9, 0xE8);                 /* title */
    size_t t_notitle = cb_off; cb32(0);  /* cbz x1 -> done */
    e_ldrb(0, 1, 0);
    size_t t_empty = cb_off; cb32(0);    /* cbz w0 -> done */
    e_mov(11, 1);
    uint64_t t_scan = cbpc();
    e_ldrb(0, 11, 0);
    size_t t_end = cb_off; cb32(0);      /* cbz w0 -> single */
    e_cmp_i(0, 1);
    size_t t_two = cb_off; cb32(0);      /* b.eq -> two */
    e_addi(11, 11, 1);
    e_b(t_scan);
    /* одна строка: как в штатном коде — серый, по центру */
    uint64_t t_single = cbpc();
    e_addi(9, 31, 0x70); e_ldr_x(0, 9, 0x60); e_ldr_x(0, 0, 0x20);
    e_adrp(2, s_kbgray); e_addi(2, 2, (uint32_t)(s_kbgray & 0xFFF)); e_ldr_w(2, 2, 0);
    e_bl(A_RENDERTEXT);
    e_mov(10, 0);
    size_t t_s_none = cb_off; cb32(0);   /* cbz x0 -> done */
    e_ldr_w(4, 10, 0x10);
    e_addi(9, 31, 0x70); e_ldr_w(5, 9, 0x8c);
    e_lsr(6, 4, 1);
    e_sub_w_reg(5, 5, 6);
    e_str_w(5, 31, 0x58); e_str_w(24, 31, 0x5c);
    e_mov(0, 10); e_movi(1, 0); e_mov(2, 27); e_addi(3, 31, 0x58);
    e_bl(A_UPBLIT);
    e_mov(0, 10); e_bl(A_FREESURF);
    size_t t_s_done = cb_off; cb32(0);   /* b -> done */
    /* две части: серый префикс + белое имя */
    uint64_t t_twotok = cbpc();
    e_mov(21, 11);                       /* указатель на 0x01 */
    e_addi(9, 31, 0x70); e_ldr_x(0, 9, 0x60); e_ldr_x(0, 0, 0x20);
    e_adrp(1, s_kbpref); e_addi(1, 1, (uint32_t)(s_kbpref & 0xFFF));
    e_adrp(2, s_kbgray); e_addi(2, 2, (uint32_t)(s_kbgray & 0xFFF)); e_ldr_w(2, 2, 0);
    e_bl(A_RENDERTEXT);
    e_mov(19, 0);                        /* t1 */
    e_addi(9, 31, 0x70); e_ldr_x(0, 9, 0x60); e_ldr_x(0, 0, 0x20);
    e_addi(1, 21, 1);
    e_adrp(2, s_kbwhite); e_addi(2, 2, (uint32_t)(s_kbwhite & 0xFFF)); e_ldr_w(2, 2, 0);
    e_bl(A_RENDERTEXT);
    e_mov(20, 0);                        /* t2 */
    /* total = w1 + w2 */
    e_movi(23, 0);
    size_t t_w1 = cb_off; cb32(0);       /* cbz x19 -> w2 */
    e_ldr_w(0, 19, 0x10); e_add_w_reg(23, 23, 0);
    uint64_t t_w2 = cbpc();
    size_t t_w2z = cb_off; cb32(0);      /* cbz x20 -> pos */
    e_ldr_w(0, 20, 0x10); e_add_w_reg(23, 23, 0);
    uint64_t t_pos = cbpc();
    e_addi(9, 31, 0x70); e_ldr_w(1, 9, 0x8c);
    e_lsr(2, 23, 1);
    e_sub_w_reg(1, 1, 2);                /* x = center - total/2 */
    e_str_w(1, 31, 0x58); e_str_w(24, 31, 0x5c);
    size_t t_t1z = cb_off; cb32(0);      /* cbz x19 -> t2 */
    e_mov(0, 19); e_movi(1, 0); e_mov(2, 27); e_addi(3, 31, 0x58);
    e_bl(A_UPBLIT);
    e_ldr_w(0, 19, 0x10); e_ldr_w(1, 31, 0x58); e_add_w_reg(1, 1, 0);
    e_str_w(1, 31, 0x58);
    e_mov(0, 19); e_bl(A_FREESURF);
    size_t t_t1_skip = cb_off; cb32(0);  /* b -> t2 */
    uint64_t t_t2 = cbpc();
    size_t t_t2z = cb_off; cb32(0);      /* cbz x20 -> done */
    e_mov(0, 20); e_movi(1, 0); e_mov(2, 27); e_addi(3, 31, 0x58);
    e_bl(A_UPBLIT);
    e_mov(0, 20); e_bl(A_FREESURF);
    uint64_t t_done = cbpc();
    e_ldr_x(30, 31, 0x50);
    e_ldp_off(27, 28, 31, 8);
    e_ldp_off(25, 26, 31, 6);
    e_ldp_off(23, 24, 31, 4);
    e_ldp_off(21, 22, 31, 2);
    e_ldp_post(19, 20, 31, 14);
    e_b(0x42ac78ULL);
    fix_cbz64_cave(t_notitle, t_done, 1);
    fix_cbz_cave(t_empty, t_done, 0);
    fix_cbz_cave(t_end, t_single, 0);
    fix_bcond_cave(t_two, 0x0 /*EQ*/, t_twotok);
    fix_cbz64_cave(t_s_none, t_done, 10);
    {   int64_t d = (int64_t)t_done - (int64_t)(cave_vaddr + t_s_done);
        wr32(cave + t_s_done, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    fix_cbz64_cave(t_w1, t_w2, 19);
    fix_cbz64_cave(t_w2z, t_pos, 20);
    fix_cbz64_cave(t_t1z, t_t2, 19);
    {   int64_t d = (int64_t)t_t2 - (int64_t)(cave_vaddr + t_t1_skip);
        wr32(cave + t_t1_skip, 0x14000000u | (uint32_t)((d >> 2) & 0x3FFFFFF)); }
    fix_cbz64_cave(t_t2z, t_done, 20);
    return va;
}

/* центрирование полосы подсказок: x0 = screen, x1 = pairs, w2 = 204.
 * Ширину узнаём «далёкой» отрисовкой, затем рисуем по центру. */
static uint64_t build_kb_hintbar(void) {
    uint64_t va = cave_vaddr + cb_off;
    e_stp_pre(19, 20, 31, -6);           /* 0x30 */
    e_stp_off(21, 22, 31, 2);
    e_str_x(30, 31, 0x20);
    e_mov(19, 0);
    e_mov(20, 1);
    e_mov(0, 19); e_mov(1, 20); e_movi(2, 204); e_movi(3, 10000);
    e_bl(A_HINTBAR);
    size_t h_none = cb_off; cb32(0);     /* cbz w0 -> done */
    e_ldr_w(1, 19, 0x10);                /* screen->w */
    e_sub_w_reg(1, 1, 0);
    e_lsr(1, 1, 1);
    e_mov(3, 1);                         /* left = (w - total)/2 */
    e_mov(0, 19); e_mov(1, 20); e_movi(2, 204);
    e_bl(A_HINTBAR);
    uint64_t h_done = cbpc();
    e_ldr_x(30, 31, 0x20);
    e_ldp_off(21, 22, 31, 2);
    e_ldp_post(19, 20, 31, 6);
    e_ret();
    fix_cbz_cave(h_none, h_done, 0);
    return va;
}

/* значки L1/R1 у клавиш Space/Confirm: вход из 0x42a510,
 * x23 = поверхность текста, w22 = центр клавиши, w20 = cy, w21 = колонка,
 * x27 = screen. Возврат — в 0x42a514 (или 0x42a550, если текста нет). */
static uint64_t build_kb_badge(void) {
    uint64_t va = cave_vaddr + cb_off;
    size_t b_notext = cb_off; cb32(0);   /* cbz x23 -> loop */
    e_stp_pre(19, 20, 31, -12);          /* 0x60 */
    e_stp_off(21, 22, 31, 2);
    e_stp_off(23, 24, 31, 4);
    e_stp_off(25, 26, 31, 6);
    e_str_x(30, 31, 0x50);
    e_mov(26, 21);                       /* col */
    e_ldr_w(24, 23, 0x10);               /* ширина текста клавиши */
    e_adrp(0, s_kbempty); e_addi(0, 0, (uint32_t)(s_kbempty & 0xFFF));
    e_adrp(1, s_kbl1); e_addi(1, 1, (uint32_t)(s_kbl1 & 0xFFF));
    size_t b_l1 = cb_off; cb32(0);       /* cbz w26 -> have */
    e_adrp(1, s_kbr1); e_addi(1, 1, (uint32_t)(s_kbr1 & 0xFFF));
    uint64_t b_have = cbpc();
    e_bl(A_BTNWIDTH);
    e_mov(25, 0);                        /* ширина значка */
    /* x = cx - text_w/2 - d - 8 (слева от слова) */
    e_lsr(0, 24, 1);
    e_sub_w_reg(0, 22, 0);
    e_sub_w_reg(0, 0, 25);
    e_sub_w(0, 0, 8);
    /* y = cy - d/2 */
    e_lsr(1, 25, 1);
    e_sub_w_reg(1, 20, 1);
    e_str_w(0, 31, 0x58); e_str_w(1, 31, 0x5c);
    /* рисование: hint="", button = L1/R1 */
    e_adrp(0, s_kbempty); e_addi(0, 0, (uint32_t)(s_kbempty & 0xFFF));
    e_adrp(1, s_kbl1); e_addi(1, 1, (uint32_t)(s_kbl1 & 0xFFF));
    size_t b_l1d = cb_off; cb32(0);      /* cbz w26 -> draw */
    e_adrp(1, s_kbr1); e_addi(1, 1, (uint32_t)(s_kbr1 & 0xFFF));
    uint64_t b_draw = cbpc();
    e_mov(2, 27);
    e_addi(3, 31, 0x58);
    e_bl(A_BLITBUTTON);
    e_ldr_x(30, 31, 0x50);
    e_ldp_off(25, 26, 31, 6);
    e_ldp_off(23, 24, 31, 4);
    e_ldp_off(21, 22, 31, 2);
    e_ldp_post(19, 20, 31, 12);
    e_b(0x42a514ULL);
    fix_cbz64_cave(b_notext, 0x42a550ULL, 23);
    fix_cbz_cave(b_l1, b_have, 26);
    fix_cbz_cave(b_l1d, b_draw, 26);
    return va;
}

static int build_kb_tweaks(void) {
    if (cave_len + 4096 > max_cave) return 0;
    cb_off = cave_len;
    while (cb_off % 8) cave[cb_off++] = 0;
    size_t dummy = 0;
    s_kbpref = cs_str(&dummy, "Поиск в консоли ");
    s_kbl1 = cs_str(&dummy, "L1");
    s_kbr1 = cs_str(&dummy, "R1");
    s_kbempty = cs_str(&dummy, "");
    s_kbgray = cb_data64(0x00000000FF999999ULL);
    s_kbwhite = cb_data64(0x00000000FFFFFFFFULL);
    s_kbblack = cb_data64(0x00000000FF000000ULL);
    kb_title_va = build_kb_title();
    kb_hint_va = build_kb_hintbar();
    kb_badge_va = build_kb_badge();
    cave_len = cb_off;
    return 1;
}

static int patch_kb_tweaks(void) {
    uint8_t *p1 = file_ptr(0x42ac24ULL, 4);
    uint8_t *p2 = file_ptr(0x42a328ULL, 4);
    uint8_t *p3 = file_ptr(0x42a510ULL, 4);
    uint8_t *p4 = file_ptr(0x42afb8ULL, 4);
    uint8_t *p5 = file_ptr(0x42b0ccULL, 4);
    if (!p1 || !p2 || !p3 || !p4 || !p5) return 0;
    if (rd32(p1) != 0xF94033E0u) return 0;
    if (rd32(p2) != 0x97FFFC26u) return 0;
    if (rd32(p3) != 0xB4000217u) return 0;
    if (rd32(p4) != 0xB940E7E0u) return 0;
    if (rd32(p5) != 0xB940E7E0u) return 0;
    wr32(p1, enc_b(0x42ac24ULL, kb_title_va));
    wr32(p2, enc_bl(0x42a328ULL, kb_hint_va));
    wr32(p3, enc_b(0x42a510ULL, kb_badge_va));
    wr32(p4, enc_b(0x42afb8ULL, 0x42b434ULL));
    wr32(p5, enc_b(0x42b0ccULL, 0x42b408ULL));
    return 1;
}

static int patch_console_search(void) {
    if (!cs_stub_item_va || !cs_stub_item2_va || !cs_stub_act_va || !cs_leave_hook_va || !cs_hint_hook_va || !cs_handle_hook_va || !cs_launch_hook_va || !cs_loadlast_hook_va) return 0;
    uint8_t *p = file_ptr(0x41c910ULL, 4);
    uint8_t *q = file_ptr(0x49c330ULL, 4);
    uint8_t *r = file_ptr(0x41e3b8ULL, 4);
    uint8_t *lv = file_ptr(0x416600ULL, 4);
    uint8_t *hb = file_ptr(0x4293c0ULL, 4);
    uint8_t *hh = file_ptr(0x41d840ULL, 4);
    uint8_t *os = file_ptr(0x4aa8f0ULL, 4);
    uint8_t *ll = file_ptr(0x40821cULL, 4);
    if (!p || !q || !r || !lv || !hb || !hh || !os || !ll) return 0;
    if (rd32(p) != 0xB9403FF3u) return 0; /* ldr w19,[sp,#0x3c] */
    if (rd32(r) != 0xB940D3E1u) return 0; /* ldr w1,[sp,#0xd0] */
    if (rd32(q) != 0xA9B853F3u) return 0; /* stp x19,x20,[sp,#-0x80]! */
    if (rd32(lv) != 0xA9BB53F3u) return 0; /* stp x19,x20,[sp,#-0x50]! */
    if (rd32(hb) != 0xD10843FFu) return 0; /* sub sp,sp,#0x210 */
    if (rd32(hh) != 0xD11C43FFu) return 0; /* sub sp,sp,#0x710 */
    if (rd32(os) != enc_bl(0x4aa8f0ULL, 0x4a50f0ULL)) return 0; /* bl openRom */
    if (rd32(ll) != enc_bl(0x40821cULL, 0x4aa060ULL)) return 0; /* bl loadLast */
    wr32(p, enc_b(0x41c910ULL, cs_stub_item_va));
    wr32(r, enc_b(0x41e3b8ULL, cs_stub_item2_va));
    wr32(q, enc_b(0x49c330ULL, cs_stub_act_va));
    wr32(lv, enc_b(0x416600ULL, cs_leave_hook_va));
    wr32(hb, enc_b(0x4293c0ULL, cs_hint_hook_va));
    wr32(hh, enc_b(0x41d840ULL, cs_handle_hook_va));
    wr32(os, enc_bl(0x4aa8f0ULL, cs_launch_hook_va));
    wr32(ll, enc_bl(0x40821cULL, cs_loadlast_hook_va));
    return 1;
}

/*
 * Копирование до NUL вместо встроенной копии фиксированной длины.
 *
 * Вызывать помощника через bl нельзя: часть сайтов лежит в leaf-функциях
 * (например rootItems), которые не сохраняют LR — bl затирает адрес возврата
 * и функция уходит в мусор (падение при MENU на консоли/коллекции).
 * Поэтому на сайте стоит b trampoline, а в кейве — цикл копирования,
 * который сохраняет только x9/x10 и не трогает LR.
 *
 * dst_base: регистр-база приёмника; dst_index >= 0 — add x16, base, index,
 * иначе mov x16, base (+ dst_imm, если задан); src: регистр источника.
 */
static int tramp_copy_site(uint8_t *p, uint64_t site_va, int dst_base, int dst_index, uint32_t dst_imm, int src) {
    while (cave_len % 8) cave[cave_len++] = 0;
    if (cave_len + 64 > max_cave) return 0;
    cb_off = cave_len;
    uint64_t tramp = cave_vaddr + cb_off;
    cb32(0xA9BF2BE9u); /* stp x9, x10, [sp, #-16]! */
    if (dst_index >= 0) cb32(enc_add_x(16, dst_base, dst_index));
    else {
        cb32(enc_mov_x(16, dst_base));
        if (dst_imm) cb32(0x91000000u | ((dst_imm & 0xFFF) << 10) | ((uint32_t)dst_base << 5) | 16u);
    }
    if (src != 17) cb32(enc_mov_x(17, src));
    cb32(0x38401629u); /* ldrb w9, [x17], #1 */
    cb32(0x38001609u); /* strb w9, [x16], #1 */
    cb32(0x35FFFFC9u); /* cbnz w9, .-8 */
    cb32(0xA8C12BE9u); /* ldp x9, x10, [sp], #16 */
    e_b(site_va + 16);
    cave_len = cb_off;
    uint32_t b = enc_b(site_va, tramp);
    if (!b) return 0;
    wr32(p, b);
    wr32(p + 4, 0xD503201Fu);
    wr32(p + 8, 0xD503201Fu);
    wr32(p + 12, 0xD503201Fu);
    return 1;
}

/*
 * Компилятор развернул addItem(..., "литерал", id) в копию фиксированной длины
 * (strlen(литерала)+1 байт) — при подмене литерала на длинную русскую строку
 * метка обрезается посреди UTF-8. Находим такую копию (4 инструкции подряд:
 * загрузки из регистра строки + записи в приёмник) и заменяем её на вызов
 * помощника, который копирует до NUL.
 */
static int fix_label_copy(uint64_t add_addr, int R, size_t en_len) {
    for (int i = 1; i <= 6; i++) {
        uint64_t a = add_addr + (uint64_t)i * 4;
        uint8_t *p0 = file_ptr(a, 16);
        if (!p0) return 0;
        Mem g[4];
        int bad = 0;
        for (int j = 0; j < 4; j++)
            if (!decode_mem(rd32(p0 + j * 4), &g[j])) { bad = 1; break; }
        if (bad) continue;
        if (!g[0].is_load || g[0].base != R) continue;

        int cov[256];
        memset(cov, 0, sizeof(cov));
        int maxb = 0, loads = 0, stores = 0, dbase = -1, dindex = -1;
        for (int j = 0; j < 4 && !bad; j++) {
            if (g[j].is_load) {
                if (g[j].base != R) { bad = 1; break; }
                loads++;
                int o = g[j].imm;
                for (int k = 0; k < g[j].width && o + k < 256; k++) cov[o + k] = 1;
                if (o + g[j].width > maxb) maxb = o + g[j].width;
            } else {
                stores++;
                if (dbase < 0) { dbase = g[j].base; dindex = g[j].index; }
            }
        }
        if (bad || !loads || !stores || dbase < 0) continue;
        if (maxb != (int)en_len + 1) continue;   /* копируется ровно литерал+NUL */
        for (int k = 0; k < maxb; k++)
            if (!cov[k]) { bad = 1; break; }
        if (bad) continue;
        /* приёмник — поле метки структуры 68 байт: сразу после копии туда
         * кладут id по смещению 0x40 (str wN, [xM, #0x40]); это отсекает
         * копии обычных структур/полей в чужих бинарниках */
        if (dbase == 31) continue;                       /* sp — не наш случай */
        {
            int first_store = -1;
            for (int j = 0; j < 4; j++) if (!g[j].is_load) { first_store = j; break; }
            if (first_store < 0 || g[first_store].imm != 0) continue;
        }
        {
            int okid = 0;
            uint64_t pc = a + 16;
            for (int hop = 0; hop < 3 && !okid; hop++) {
                uint64_t next = 0;
                for (int j = 0; j < 6; j++) {
                    uint8_t *q = file_ptr(pc + (uint64_t)j * 4, 4);
                    if (!q) break;
                    uint32_t w = rd32(q);
                    if ((w & 0xFFC00000u) == 0xB9000000u && ((w >> 10) & 0xFFF) == 0x10) { okid = 1; break; } /* [xN,#0x40] */
                    if ((w & 0xFC000000u) == 0x14000000u) { /* b — идём по переходу */
                        int64_t imm = (int64_t)(w & 0x3FFFFFF);
                        if (imm & 0x2000000) imm -= 0x4000000;
                        next = pc + (uint64_t)j * 4 + (uint64_t)(imm * 4);
                        break;
                    }
                }
                if (!next) break;
                pc = next;
            }
            if (!okid) continue;
        }

        uint8_t *p = file_ptr(a, 16);
        if (!p) continue;
        if (!tramp_copy_site(p, a, dbase, dindex, 0, R)) continue;
        if (getenv("NXPATCH_VERBOSE"))
            fprintf(stderr, "copy site %llx literal %u bytes\n", (unsigned long long)a, (unsigned)en_len);
        return 1;
    }
    return 0;
}

/* Date words in GameInfo_segments: GCC inlined the known-size snprintf as a fixed
 * copy of strlen(en)+1 bytes (Today 6, Yesterday 10, Last week 10, Last month 11,
 * Last year 10), so a longer Russian string was cut mid-sequence ("Сегодня" -> "Сег").
 * The destination is when[64]: replace the four load/store instructions with a call
 * to the copy_helper (copies to NUL), keeping the already-patched adrp+add source. */
static int patch_date_copies(void) {
    static const struct {
        uint64_t va;
        uint32_t sig[4];
        int off;
    } sites[] = {
        {0x489fdcULL, {0xb9400001u, 0xb8402000u, 0xb90073e1u, 0xb80723e0u}, 8},
        {0x48a110ULL, {0xf9400001u, 0xf9003be1u, 0x79401000u, 0x7900f3e0u}, 8},
        {0x48a12cULL, {0xf9400001u, 0xf9003be1u, 0x79401000u, 0x7900f3e0u}, 8},
        {0x48a17cULL, {0xf9400001u, 0xf9003be1u, 0xb8407000u, 0xb80773e0u}, 8},
        {0x48a0a8ULL, {0xf9400001u, 0xf9003be1u, 0x79401000u, 0x7900f3e0u}, 12},
    };
    int n = 0;
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        uint64_t pc = sites[i].va + (uint64_t)sites[i].off;
        uint8_t *p = file_ptr(pc, 16);
        if (!p) continue;
        int ok = 1;
        for (int j = 0; j < 4; j++)
            if (rd32(p + j * 4) != sites[i].sig[j]) { ok = 0; break; }
        if (!ok) continue;
        if (!tramp_copy_site(p, pc, 31, -1, 0x70, 0)) continue;
        if (getenv("NXPATCH_VERBOSE"))
            fprintf(stderr, "date copy site %llx\n", (unsigned long long)pc);
        n++;
    }
    return n;
}

static void die(const char *msg) {
    fprintf(stderr, "nxpatch: %s\n", msg);
    exit(1);
}

static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint64_t rd64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}
static uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static uint64_t align_up(uint64_t n, uint64_t a) { return (n + a - 1) & ~(a - 1); }

static uint8_t *file_ptr(uint64_t va, uint64_t len) {
    for (int i = 0; i < phnum; i++) {
        if (ph[i].type == 1 && va >= ph[i].vaddr && va + len <= ph[i].vaddr + ph[i].filesz)
            return buf + ph[i].off + (va - ph[i].vaddr);
    }
    return NULL;
}

/* minarch's MENU hint array is {"B","BACK","A","SELECT",NULL}. The message word
 * "SELECT" is also the button name stored in configs, so translating the literal
 * would break bind parsing. Point just that array entry at the "OKAY" translation
 * (ВЫБРАТЬ): the submenus and the main menu then read the same word. */
static int ptrIsCStr(uint64_t va, const char *s) {
    size_t n = strlen(s) + 1;
    if (va < 0x400000ULL || va >= 0x100000000ULL) return 0; /* no wrap in file_ptr */
    uint8_t *p = file_ptr(va, n);
    return p && memcmp(p, s, n) == 0;
}

static int patch_select_hint(uint64_t text_addr) {
    uint64_t ru = 0;
    for (int i = 0; i < mapnum; i++)
        if (map[i].found && strcmp(map[i].en, "OKAY") == 0) { ru = map[i].new_addr; break; }
    if (!ru) return 0;
    for (int s = 0; s < shnum; s++) {
        if (!(sh[s].flags & 2) || sh[s].type == 8) continue;
        if (sh[s].addr == text_addr) continue;
        if (sh[s].off + sh[s].size > buf_len) continue;
        uint8_t *d = buf + sh[s].off;
        for (uint64_t q = 0; q + 40 <= sh[s].size; q += 8) {
            if (rd64(d + q + 32) != 0) continue;
            if (!ptrIsCStr(rd64(d + q), "B")) continue;
            if (!ptrIsCStr(rd64(d + q + 16), "A")) continue;
            if (!ptrIsCStr(rd64(d + q + 24), "SELECT")) continue;
            wr64(d + q + 24, ru);
            return 1;
        }
    }
    return 0;
}


/* ---- display-only map for minarch menus (shortcut names, value labels) ---- */
typedef struct {
    int kind; /* 1 = shortcut name, 2 = option value label */
    char *en, *ru;
    uint64_t ru_va;
} Disp;
static Disp *disp;
static int dispnum;

typedef struct { uint64_t old, copy; } LabelCopy;
static LabelCopy label_copy[128];
static int label_copy_n;

static void load_disp(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) die("cannot open display mapping");
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n || line[0] == '#') continue;
        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1 = 0;
        char *t2 = strchr(t1 + 1, '\t');
        if (!t2) continue;
        *t2 = 0;
        int kind = !strcmp(line, "shortcut") ? 1 : !strcmp(line, "label") ? 2 : 0;
        if (!kind) continue;
        Disp *grown = realloc(disp, (size_t)(dispnum + 1) * sizeof(Disp));
        if (!grown) die("out of memory");
        disp = grown;
        disp[dispnum].kind = kind;
        disp[dispnum].en = strdup(t1 + 1);
        disp[dispnum].ru = strdup(t2 + 1);
        disp[dispnum].ru_va = 0;
        dispnum++;
    }
    fclose(f);
}

static uint64_t cave_add(const char *s) {
    while (cave_len % 8) cave[cave_len++] = 0;
    uint64_t va = cave_vaddr + cave_len;
    size_t n = strlen(s) + 1;
    if (cave_len + n > max_cave) die("cave overflow");
    memcpy(cave + cave_len, s, n);
    cave_len += n;
    return va;
}

static uint64_t find_disp(int kind, uint64_t str_va) {
    uint8_t *p = file_ptr(str_va, 1);
    if (!p) return 0;
    for (int i = 0; i < dispnum; i++)
        if (disp[i].kind == kind && !strcmp((char *)p, disp[i].en)) return disp[i].ru_va;
    return 0;
}

static void display_opts(uint64_t opts, int count) {
    for (int i = 0; i < count && i < 128; i++) {
        uint8_t *o = file_ptr(opts + (uint64_t)i * 96, 96);
        if (!o) continue;
        uint64_t labels = rd64(o + 88);
        if (!labels) continue;
        uint64_t copy = 0;
        for (int c = 0; c < label_copy_n; c++)
            if (label_copy[c].old == labels) { copy = label_copy[c].copy; break; }
        if (!copy) {
            int n = 0;
            while (n < 1024) {
                uint8_t *q = file_ptr(labels + (uint64_t)n * 8, 8);
                if (!q || !rd64(q)) break;
                n++;
            }
            while (cave_len % 8) cave[cave_len++] = 0;
            copy = cave_vaddr + cave_len;
            if (cave_len + (uint64_t)(n + 1) * 8 > max_cave) die("cave overflow");
            for (int j = 0; j < n; j++) {
                uint64_t old = rd64(file_ptr(labels + (uint64_t)j * 8, 8));
                uint64_t ru = find_disp(2, old);
                wr64(cave + cave_len + (uint64_t)j * 8, ru ? ru : old);
            }
            wr64(cave + cave_len + (uint64_t)n * 8, 0);
            cave_len += (uint64_t)(n + 1) * 8;
            if (label_copy_n < 128) {
                label_copy[label_copy_n].old = labels;
                label_copy[label_copy_n].copy = copy;
                label_copy_n++;
            }
        }
        wr64(o + 88, copy);
    }
}

static uint64_t shortcut_array_va;

static void build_shortcut_display(void) {
    const uint64_t names = 0x4a6d10ULL;
    while (cave_len % 8) cave[cave_len++] = 0;
    shortcut_array_va = cave_vaddr + cave_len;
    if (cave_len + 22 * 8 > max_cave) die("cave overflow");
    for (int i = 0; i < 22; i++) {
        uint8_t *q = file_ptr(names + (uint64_t)i * 8, 8);
        uint64_t old = q ? rd64(q) : 0;
        uint64_t ru = old ? find_disp(1, old) : 0;
        wr64(cave + cave_len + (uint64_t)i * 8, ru ? ru : old);
    }
    cave_len += 22 * 8;
}

/* OptionShortcuts_openMenu copies shortcut_names[j] into the row. Point that one
 * adrp+add at the display array; shortcut_names[] itself stays English for
 * bind saving and parsing. */
static int patch_shortcut_ref(void) {
    const uint64_t start = 0x4688d0ULL, len = 192;
    for (uint64_t off = 0; off + 8 <= len; off += 4) {
        uint64_t pa = start + off;
        uint8_t *pp = file_ptr(pa, 4);
        if (!pp) continue;
        uint32_t w = rd32(pp);
        if ((w & 0x9F000000u) != 0x90000000u) continue;
        uint32_t rd = w & 31;
        int64_t imm = ((int64_t)((((w >> 5) & 0x7FFFFu) << 2) | ((w >> 29) & 3u)) << 43) >> 31;
        uint64_t page = (pa & ~0xFFFULL) + (uint64_t)imm;
        for (int k = 1; k <= 5; k++) {
            uint64_t aa = pa + (uint64_t)k * 4;
            uint8_t *ap = file_ptr(aa, 4);
            if (!ap) break;
            uint32_t w2 = rd32(ap);
            if ((w2 & 0xFF000000u) != 0x91000000u) continue;
            int rn = (int)((w2 >> 5) & 31), rdd = (int)(w2 & 31);
            if (rn != (int)rd) continue;
            if (page + (uint64_t)((w2 >> 10) & 0xFFF) != 0x4a6d10ULL) continue;
            int64_t delta = (int64_t)((shortcut_array_va >> 12) - (pa >> 12));
            if (delta < -(1 << 20) || delta >= (1 << 20)) return 0;
            uint32_t immlo = (uint32_t)(delta & 3), immhi = (uint32_t)((delta >> 2) & 0x7FFFF);
            wr32(pp, 0x90000000u | (immlo << 29) | (immhi << 5) | rd);
            wr32(ap, 0x91000000u | ((uint32_t)(shortcut_array_va & 0xFFF) << 10) | ((uint32_t)rn << 5) | (uint32_t)rdd);
            return 1;
        }
    }
    return 0;
}

/* Метки кнопок в меню «Управление» (button_labels[] по адресу 0x4d2150):
 * переводим только сами строки внутри массива, адрес массива не меняем.
 * Иначе ломается проверка `item->values == button_labels`: строка перестаёт
 * считаться привязкой (её начинают листать влево/вправо, и значение не
 * сохраняется), ломались и «Управление», и «Сочетания». */
static void patch_button_labels(void) {
    const uint64_t labels = 0x4d2150ULL;
    for (int j = 0; j < 64; j++) {
        uint8_t *q = file_ptr(labels + (uint64_t)j * 8, 8);
        if (!q || !rd64(q)) break;
        uint64_t ru = find_disp(2, rd64(q));
        if (ru) wr64(q, ru);
    }
}

static int minarch_display(void) {
    if (!dispnum) return 0;
    for (int i = 0; i < dispnum; i++) disp[i].ru_va = cave_add(disp[i].ru);
    build_shortcut_display();
    patch_button_labels();
    uint8_t *cfgp = file_ptr(0x4d00d0ULL, 312);
    if (!cfgp) return 0;
    uint32_t fcnt = rd32(cfgp + 40);
    uint64_t fopts = rd64(cfgp + 48);
    uint32_t scnt = rd32(cfgp + 120);
    uint64_t sopts = rd64(cfgp + 128);
    if (fcnt > 128 || scnt > 128 || !fopts || !sopts) return 0;
    {
        uint8_t *p = file_ptr(fopts, 96);
        uint8_t *k = p ? file_ptr(rd64(p), 24) : NULL;
        if (!k || strcmp((char *)k, "minarch_screen_scaling")) return 0;
    }
    patch_shortcut_ref();
    display_opts(fopts, (int)fcnt);
    display_opts(sopts, (int)scnt);
    uint64_t scptr = rd64(cfgp + 288);
    for (int i = 0; i < 22; i++) {
        uint8_t *b = file_ptr(scptr + (uint64_t)i * 32, 32);
        if (!b) break;
        uint64_t ru = find_disp(1, rd64(b));
        if (ru) wr64(b, ru);
    }
    return 1;
}

static uint64_t hexval(const char *s) { return strtoull(s, NULL, 0); }

static void unescape(char *s) {
    char *d = s;
    while (*s) {
        if (s[0] == '\\' && s[1] == 'n') { *d++ = '\n'; s += 2; }
        else if (s[0] == '\\' && s[1] == '\\') { *d++ = '\\'; s += 2; }
        else *d++ = *s++;
    }
    *d = 0;
}

/* ================= «NX Redux Patch» в настройках ================= */

static void e_movz_x(int rd, uint32_t imm16) { cb32(0xD2800000u | ((imm16 & 0xFFFF) << 5) | (uint32_t)rd); }
static void e_movk_x(int rd, uint32_t imm16, int hw) {
    cb32(0xF2800000u | ((uint32_t)(hw & 3) << 21) | ((imm16 & 0xFFFF) << 5) | (uint32_t)rd);
}
static void e_madd(int rd, int rn, int rm, int ra) {
    cb32(0x9B000000u | ((uint32_t)rm << 16) | ((uint32_t)ra << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}
static void e_ld64(int rd, uint64_t v) {
    e_movz_x(rd, (uint32_t)(v & 0xFFFF));
    e_movk_x(rd, (uint32_t)((v >> 16) & 0xFFFF), 1);
    if (v >> 32) e_movk_x(rd, (uint32_t)((v >> 32) & 0xFFFF), 2);
    if (v >> 48) e_movk_x(rd, (uint32_t)((v >> 48) & 0xFFFF), 3);
}

static uint64_t se_stub_va, se_cb_va;

/* Дописывает в текущий кейв: маркер, строки, колбэк (system + _exit) и заглушку
 * после build_menu_tree. Возвращает 0, если не хватает места. */
static int build_se_parts(void) {
    if (cave_len + SE_MARK_LEN + 1024 > max_cave) return 0;
    size_t o = 0;
    memcpy(cave + cave_len, SE_MARK, strlen(SE_MARK));
    cave_len += SE_MARK_LEN;
    cb_off = cave_len;

    uint64_t s_name = cs_str(&o, "NX Redux Patch");
    uint64_t s_desc = cs_str(&o,
        "\xd0\xa3\xd1\x81\xd1\x82\xd0\xb0\xd0\xbd\xd0\xbe\xd0\xb2\xd0\xba\xd0\xb0 \xd0\xb8 "
        "\xd1\x83\xd0\xb4\xd0\xb0\xd0\xbb\xd0\xb5\xd0\xbd\xd0\xb8\xd0\xb5 \xd0\xbf\xd0\xb0"
        "\xd1\x82\xd1\x87\xd0\xb0");
    uint64_t s_cmd = cs_str(&o, SE_CMD);

    /* колбэк on_press(void) */
    while (cb_off % 8) cb32(0);
    se_cb_va = cbpc();
    e_stp_pre(29, 30, 31, -2);       /* stp x29, x30, [sp, #-16]! */
    e_addi(29, 31, 0);               /* mov x29, sp */
    e_ld64(0, s_cmd);
    e_bl(SE_SYSTEM_PLT);             /* system(cmd) */
    e_movi(0, 0);
    e_bl(SE_EXIT_PLT);               /* _exit(0): назад в меню, а не в зависшие настройки */
    e_ret();

    /* заглушка: build_menu_tree(), затем дописать пункт в main_page */
    while (cb_off % 8) cb32(0);
    se_stub_va = cbpc();
    e_stp_pre(29, 30, 31, -2);
    e_addi(29, 31, 0);
    e_bl(SE_BUILD_VA);
    e_ld64(9, SE_MAINPAGE);
    e_ldr_w(10, 9, SE_PAGE_COUNT);
    e_cmp_i(10, SE_MAX_ITEMS);
    size_t at_full = cb_off;
    e_bcond(0xA, cbpc());            /* b.ge done — заполнится ниже */
    e_ldr_x(11, 9, SE_PAGE_ITEMS);
    e_movi(12, SE_ITEM_SIZE);
    e_madd(11, 10, 12, 11);          /* slot = items + count * 400 */
    e_ld64(13, s_name);
    e_str_x(13, 11, 0);
    e_ld64(13, s_desc);
    e_str_x(13, 11, 8);
    e_movi(13, 2);                   /* ITEM_BUTTON */
    e_str_w(13, 11, SE_ITEM_TYPE);
    e_movi(13, 1);
    e_str_w(13, 11, SE_ITEM_VIS);
    e_ld64(13, se_cb_va);
    e_str_x(13, 11, SE_ITEM_PRESS);
    e_add_w(10, 10, 1);
    e_str_w(10, 9, SE_PAGE_COUNT);
    e_ldr_w(12, 9, SE_PAGE_MAX);
    e_cmp_r(12, 10);
    size_t at_max = cb_off;
    e_bcond(0xA, cbpc());            /* b.ge done */
    e_str_w(10, 9, SE_PAGE_MAX);
    uint64_t done = cbpc();
    fix_bcond_cave(at_full, 0xA, done);
    fix_bcond_cave(at_max, 0xA, done);
    e_ldp_post(29, 30, 31, 2);
    e_ret();

    cave_len = cb_off;
    return 1;
}

static int se_call_site(uint8_t **out) {
    Shdr *text = NULL;
    for (int i = 0; i < shnum; i++)
        if (!strcmp(sh[i].name, ".text")) text = &sh[i];
    if (!text) return 0;
    if (SE_CALL_VA < text->addr || SE_CALL_VA + 4 > text->addr + text->size) return 0;
    *out = buf + text->off + (SE_CALL_VA - text->addr);
    return 1;
}

static int se_marker_at(size_t *at) {
    size_t ml = strlen(SE_MARK);
    for (size_t i = 0; i + ml <= buf_len; i++) {
        if (!memcmp(buf + i, SE_MARK, ml)) { *at = i; return 1; }
    }
    return 0;
}

/* наш хук уже стоит? (bl за пределы стокового RX-сегмента) */
/* наш хук уже стоит? (bl за пределы стокового RX-сегмента) */
static int se_hooked(uint32_t w) {
    if ((w & 0xFC000000u) != 0x94000000u) return 0;
    int64_t d = (int64_t)(w & 0x03FFFFFFu);
    if (d & 0x02000000) d -= 0x04000000;
    uint64_t t = SE_CALL_VA + (uint64_t)(d << 2);
    return t >= SE_RX_END0 && t < SE_RX_END0 + 0x200000;
}

/* вставить пункт: 1 — вставлен, 0 — не нашли точку вызова */
static int apply_settings_entry(void) {
    uint8_t *site = NULL;
    if (!se_call_site(&site)) return 0;
    if (se_hooked(rd32(site))) return 0;
    if (rd32(site) != SE_CALL_WORD) return 0;
    uint32_t bl = enc_bl(SE_CALL_VA, se_stub_va);
    if (!bl) return 0;
    wr32(site, bl);
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: nxpatch <in.elf> <out.elf> <strings.tsv> [--relax]\n");
        fprintf(stderr, "       nxpatch <in.elf> <out.elf> --settings-entry\n");
        return 1;
    }
    /* --settings-entry: отдельный проход по settings.elf (только пункт меню) */
    int se_mode = !strcmp(argv[3], "--settings-entry");
    const char *disp_file = NULL;
    int se_entry = 0;
    for (int a = 4; a < argc; a++) {
        if (!strcmp(argv[a], "--relax")) allow_relax = 1;
        else if (!strcmp(argv[a], "--minarch-display") && a + 1 < argc) disp_file = argv[++a];
        else if (!strcmp(argv[a], "--settings-entry")) se_entry = 1;
        else if (!strcmp(argv[a], "--no-cs")) no_cs = 1;
        else if (!strcmp(argv[a], "--no-grid")) no_grid = 1;
        else if (!strcmp(argv[a], "--no-hwrap")) no_hwrap = 1;
        else if (!strcmp(argv[a], "--no-date")) no_date = 1;
        else if (!strcmp(argv[a], "--no-hint")) no_hint = 1;
    }

    FILE *f = fopen(argv[1], "rb");
    if (!f) die("cannot open input");
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) die("empty input");
    buf = malloc((size_t)sz + (1 << 20));
    if (!buf) die("out of memory");
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) die("short read");
    fclose(f);
    buf_len = (size_t)sz;

    if (memcmp(buf, "\x7f" "ELF", 4) != 0 || buf[4] != 2 || buf[5] != 1) die("not ELF64 LE");
    if (rd16(buf + 16) != 2) die("not ET_EXEC");
    if (rd16(buf + 18) != 0xB7) die("not AArch64");

    if (se_mode) {
        size_t at;
        if (se_marker_at(&at)) {
            fprintf(stderr, "nxpatch: settings entry already\n");
            return 2;
        }
    }

    /* already patched? */
    if (!se_mode) {
        for (size_t i = 0; i + 8 <= buf_len; i++) {
            if (memcmp(buf + i, MARKER, 7) == 0) {
                fprintf(stderr, "nxpatch: already patched\n");
                return 2;
            }
        }
    }

    uint64_t e_phoff = rd64(buf + 32);
    uint16_t e_phentsize = rd16(buf + 54);
    uint16_t e_phnum = rd16(buf + 56);
    shoff_field = rd64(buf + 40);
    uint16_t e_shentsize = rd16(buf + 58);
    uint16_t e_shnum = rd16(buf + 60);
    uint16_t e_shstrndx = rd16(buf + 62);

    phnum = e_phnum;
    ph = calloc(phnum, sizeof(Phdr));
    for (int i = 0; i < phnum; i++) {
        uint8_t *p = buf + e_phoff + (uint64_t)i * e_phentsize;
        ph[i].type = rd32(p);
        ph[i].flags = rd32(p + 4);
        ph[i].off = rd64(p + 8);
        ph[i].vaddr = rd64(p + 16);
        ph[i].paddr = rd64(p + 24);
        ph[i].filesz = rd64(p + 32);
        ph[i].memsz = rd64(p + 40);
        ph[i].align = rd64(p + 48);
        ph[i].phoff = e_phoff + (uint64_t)i * e_phentsize;
    }

    shnum = e_shnum;
    sh = calloc(shnum, sizeof(Shdr));
    uint8_t *shstr = NULL;
    uint64_t shstr_size = 0;
    if (shnum && e_shstrndx < shnum) {
        uint8_t *p = buf + shoff_field + (uint64_t)e_shstrndx * e_shentsize;
        shstr = buf + rd64(p + 24);
        shstr_size = rd64(p + 32);
    }
    for (int i = 0; i < shnum; i++) {
        uint8_t *p = buf + shoff_field + (uint64_t)i * e_shentsize;
        uint32_t nameoff = rd32(p);
        sh[i].type = rd32(p + 4);
        sh[i].flags = rd64(p + 8);
        sh[i].addr = rd64(p + 16);
        sh[i].off = rd64(p + 24);
        sh[i].size = rd64(p + 32);
        if (shstr && nameoff < shstr_size) {
            snprintf(sh[i].name, sizeof(sh[i].name), "%s", (char *)shstr + nameoff);
        }
    }

    Phdr *rx = NULL, *rw = NULL;
    for (int i = 0; i < phnum; i++) {
        if (ph[i].type != 1) continue;
        if ((ph[i].flags & 1) && !rx) rx = &ph[i];
        if ((ph[i].flags & 2) && !(ph[i].flags & 1) && !rw) rw = &ph[i];
    }
    if (!rx || !rw) die("no RX/RW segments");

    ins_at = rx->off + rx->filesz;
    cave_vaddr = rx->vaddr + rx->filesz;
    uint64_t rw_page = rw->vaddr & ~(uint64_t)0xFFF;
    max_cave = rw_page - align_up(cave_vaddr, 0x1000);
    if (max_cave > 0xF000) max_cave = 0xF000;
    cont_state_va = (rw->vaddr + rw->memsz - 8) & ~(uint64_t)7; /* 4-8 байт в хвосте bss */
    if (max_cave < 0x2000) die("no room for a cave");

    Shdr *text = NULL, *rodata = NULL;
    for (int i = 0; i < shnum; i++) {
        if (!strcmp(sh[i].name, ".text")) text = &sh[i];
        if (!strcmp(sh[i].name, ".rodata")) rodata = &sh[i];
    }
    if (!text || !rodata) die("no .text/.rodata");

    /* ---- пункт «NX Redux Patch» в настройках (отдельный проход) ---- */
    if (se_mode) {
        if (!build_se_parts()) die("cave overflow");
        if (!apply_settings_entry()) {
            fprintf(stderr, "nxpatch: settings entry: call site not found (другая прошивка?)\n");
            return 3;
        }
        while (cave_len % 8) cave[cave_len++] = 0;
        insert_size = align_up(cave_len, 0x10000);
        cave_ext = insert_size < (rw_page - cave_vaddr) ? insert_size : (rw_page - cave_vaddr);
        if (cave_vaddr + cave_ext < cave_vaddr + cave_len) die("cave does not fit");
        memmove(buf + ins_at + insert_size, buf + ins_at, buf_len - ins_at);
        memset(buf + ins_at, 0, insert_size);
        memcpy(buf + ins_at, cave, cave_len);
        buf_len += insert_size;
        for (int i = 0; i < phnum; i++) {
            if (&ph[i] == rx) {
                wr64(buf + ph[i].phoff + 32, ph[i].filesz + cave_ext);
                wr64(buf + ph[i].phoff + 40, ph[i].memsz + cave_ext);
            } else if (ph[i].type != 0 && ph[i].off >= ins_at && ph[i].filesz > 0) {
                wr64(buf + ph[i].phoff + 8, ph[i].off + insert_size);
            }
        }
        shoff_field += insert_size;
        wr64(buf + 40, shoff_field);
        for (int i = 0; i < shnum; i++) {
            uint8_t *p = buf + shoff_field + (uint64_t)i * e_shentsize;
            uint64_t so = rd64(p + 24);
            if (so >= ins_at) wr64(p + 24, so + insert_size);
        }
        FILE *so = fopen(argv[2], "wb");
        if (!so) die("cannot write output");
        if (fwrite(buf, 1, buf_len, so) != buf_len) die("short write");
        fclose(so);
        printf("SE: пункт добавлен, size %zu\n", buf_len);
        return 0;
    }

    /* ---- mapping ---- */
    FILE *m = fopen(argv[3], "rb");
    if (!m) die("cannot open mapping");
    char line[4096];
    int cap = 512;
    map = calloc(cap, sizeof(Map));
    while (fgets(line, sizeof(line), m)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n || line[0] == '#') continue;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        if (mapnum == cap) { cap *= 2; map = realloc(map, cap * sizeof(Map)); }
        map[mapnum].en = strdup(line);
        map[mapnum].ru = strdup(tab + 1);
        unescape(map[mapnum].en);
        unescape(map[mapnum].ru);
        map[mapnum].found = 0;
        mapnum++;
    }
    fclose(m);
    if (!mapnum) die("empty mapping");
    if (disp_file) load_disp(disp_file);

    /* ---- cave ---- */
    cave_len = 0;
    memset(cave, 0, MARKER_LEN);
    memcpy(cave, MARKER, strlen(MARKER));
    cave_len = MARKER_LEN;
    for (int i = 0; i < mapnum; i++) {
        while (cave_len % 4) cave[cave_len++] = 0;
        map[i].new_addr = cave_vaddr + cave_len;
        size_t l = strlen(map[i].ru);
        if (cave_len + l + 1 > max_cave) die("cave overflow");
        memcpy(cave + cave_len, map[i].ru, l + 1);
        cave_len += l + 1;
    }

    if (disp_file) minarch_display();

    /* ---- код-помощник для copy-сайтов контекстного меню ---- */
    size_t cave_len_strings = cave_len;
    while (cave_len % 8) cave[cave_len++] = 0;

    /* ---- заглушки зацикливания сетки ---- */
    grid_up_va = grid_down_va = 0;
    grid_up_off = grid_down_off = 0;
    while (cave_len % 8) cave[cave_len++] = 0;
    if (cave_len + sizeof(grid_up_code) + 8 + sizeof(grid_down_code) <= max_cave) {
        grid_up_off = cave_len;
        memcpy(cave + cave_len, grid_up_code, sizeof(grid_up_code));
        cave_len += sizeof(grid_up_code);
        while (cave_len % 8) cave[cave_len++] = 0;
        grid_down_off = cave_len;
        memcpy(cave + cave_len, grid_down_code, sizeof(grid_down_code));
        cave_len += sizeof(grid_down_code);
        grid_up_va = cave_vaddr + grid_up_off;
        grid_down_va = cave_vaddr + grid_down_off;
    }

    /* ---- зацикливание консолей по LEFT/RIGHT ---- */
    build_console_hwrap();

    /* ---- «Поиск игры в консоли»: пункт меню, обработчик, фильтр ---- */
#ifdef CS_CONSOLE_SEARCH
    cs_built = no_cs ? 0 : build_console_search();
    kb_built = (cs_built && !no_cs) ? build_kb_tweaks() : 0;
#endif


    /* ---- find literals ---- */
    uint8_t *rod = buf + rodata->off;
    uint64_t rosz = rodata->size;
    uint64_t roaddr = rodata->addr;

    /* строка, у которой перед началом не NUL (приклеена к float-константе):
     * ищем такое только по --relax и только если вхождение ровно одно */
    for (int i = 0; i < mapnum; i++) {
        size_t el = strlen(map[i].en);
        int strict = 0, loose = 0;
        for (uint64_t p = 0; p + el + 1 <= rosz; p++) {
            if (rod[p] != (uint8_t)map[i].en[0]) continue;
            if (memcmp(rod + p, map[i].en, el) != 0) continue;
            if (rod[p + el] != 0) continue;
            loose++;
            if (p == 0 || rod[p - 1] == 0) strict++;
        }
        map[i].relax = (allow_relax && strict == 0 && loose == 1);
    }

    for (int i = 0; i < mapnum; i++) {
        size_t el = strlen(map[i].en);
        for (uint64_t p = 0; p + el + 1 <= rosz; p++) {
            if (rod[p] != (uint8_t)map[i].en[0]) continue;
            if (memcmp(rod + p, map[i].en, el) != 0) continue;
            if (rod[p + el] != 0) continue;
            if (p != 0 && rod[p - 1] != 0 && !map[i].relax) continue;
            map[i].found = 1;
            /* patch refs of this copy */
            uint64_t old = roaddr + p;
            int nptr = 0, npair = 0;

            for (int s = 0; s < shnum; s++) {
                if (!(sh[s].flags & 2) || sh[s].type == 8) continue;
                if (sh[s].addr == text->addr) continue;
                if (sh[s].off + sh[s].size > buf_len) continue;
                uint8_t *d = buf + sh[s].off;
                for (uint64_t q = 0; q + 8 <= sh[s].size; q += 8) {
                    if (rd64(d + q) == old) {
                        wr64(d + q, map[i].new_addr);
                        nptr++;
                    }
                }
            }
            (void)nptr;
            (void)npair;
        }
    }

    /* ---- collect ADRP+ADD pairs ---- */
    paircap = 4096;
    pairs = calloc(paircap, sizeof(Pair));
    uint8_t *code = buf + text->off;
    uint64_t code_len = text->size;
    for (uint64_t off = 0; off + 8 <= code_len; off += 4) {
        uint32_t w = rd32(code + off);
        if ((w & 0x9F000000u) != 0x90000000u) continue;
        uint32_t rd = w & 31;
        uint32_t immlo = (w >> 29) & 3;
        uint32_t immhi = (w >> 5) & 0x7FFFF;
        int64_t imm = ((int64_t)((immhi << 2) | immlo) << 43) >> 31; /* sign extend 21 -> bytes*/
        uint64_t pc = text->addr + off;
        uint64_t page = (pc & ~(uint64_t)0xFFF) + (uint64_t)imm;
        uint64_t acc = page;
        int adds = 0, add_off = -1, base_use = -1;
        for (int k = 1; k <= 5; k++) {
            uint64_t o2 = off + (uint64_t)k * 4;
            if (o2 + 4 > code_len) break;
            uint32_t w2 = rd32(code + o2);
            if ((w2 & 0xFFC00000u) == 0x91000000u) {
                uint32_t rn = (w2 >> 5) & 31, rdn = w2 & 31;
                if (rn != rd) {
                    /* unrelated ADD: only a write to the base register matters */
                    if (rdn == rd) break;
                    continue;
                }
                if (rdn == rd) {
                    acc += (w2 >> 10) & 0xFFF;
                    adds++;
                    add_off = (int)o2;
                    continue;
                }
                /* add Xd, Xbase, #imm — one non-chain use of the page register */
                if (adds != 0) break;
                if (o2 + 8 <= code_len) {   /* the base must not be reused right after */
                    uint32_t w3 = rd32(code + o2 + 4);
                    if (((w3 & 0xFFC00000u) == 0x91000000u) && (((w3 >> 5) & 31) == rd)) break;
                }
                base_use = (int)o2;
                add_off = (int)o2;
                acc += (w2 >> 10) & 0xFFF;
                break;
            }
            /* not an ADD: skip it only when it cannot clobber the page register */
            {
                int branch = 0;
                if ((w2 & 0x7C000000u) == 0x14000000u) branch = 1;               /* B / BL */
                else if ((w2 & 0xFF000010u) == 0x54000000u) branch = 1;          /* B.cond */
                else if ((w2 & 0xFFFFFC1Fu) == 0xD63F0000u) branch = 1;          /* BR / BLR */
                else if ((w2 & 0xFFFFFC1Fu) == 0xD65F0000u) branch = 1;          /* RET */
                if (!branch && (w2 & 31) == rd) break;
            }
        }
        if (adds != 1 && base_use < 0) continue;
        if (pairnum == paircap) { paircap *= 2; pairs = realloc(pairs, paircap * sizeof(Pair)); }
        pairs[pairnum].adrp = text->addr + off;
        pairs[pairnum].add = text->addr + add_off;
        pairs[pairnum].target = acc;
        pairs[pairnum].rn = rd;
        pairs[pairnum].rd = (base_use >= 0) ? (rd32(code + base_use) & 31) : rd;
        pairnum++;
    }

    /* ---- patch ADRP+ADD for literal copies ---- */
    int total_pairs = 0;
    int copies = 0;
    int grid_wrapped = 0;
    int date_copies = 0;
    for (int i = 0; i < mapnum; i++) {
        if (!map[i].found) continue;
        size_t el = strlen(map[i].en);
        for (uint64_t p = 0; p + el + 1 <= rosz; p++) {
            if (rod[p] != (uint8_t)map[i].en[0]) continue;
            if (memcmp(rod + p, map[i].en, el) != 0) continue;
            if (rod[p + el] != 0) continue;
            if (p != 0 && rod[p - 1] != 0 && !map[i].relax) continue;
            uint64_t old = roaddr + p;
            for (int k = 0; k < pairnum; k++) {
                if (pairs[k].target != old) continue;
                uint64_t pa = pairs[k].adrp, aa = pairs[k].add;
                uint32_t w = rd32(file_ptr(pa, 4));
                uint32_t rd = w & 31;
                int64_t delta = (int64_t)((map[i].new_addr >> 12) - (pa >> 12));
                if (delta < -(1 << 20) || delta >= (1 << 20)) continue;
                uint32_t immlo = (uint32_t)(delta & 3);
                uint32_t immhi = (uint32_t)((delta >> 2) & 0x7FFFF);
                uint32_t new_adrp = 0x90000000u | (immlo << 29) | (immhi << 5) | rd;
                uint32_t new_add = 0x91000000u | ((uint32_t)(map[i].new_addr & 0xFFF) << 10) |
                                   (pairs[k].rn << 5) | pairs[k].rd;
                wr32(file_ptr(pa, 4), new_adrp);
                wr32(file_ptr(aa, 4), new_add);
                total_pairs++;
                if (fix_label_copy(aa, (int)pairs[k].rd, el)) copies++;
            }
        }
    }

    date_copies = no_date ? 0 : patch_date_copies();
    int select_hint = no_hint ? 0 : patch_select_hint(text->addr);

    /* ---- insert ---- */
    if (se_entry) {
        if (!build_se_parts()) die("cave overflow (settings entry)");
        if (!apply_settings_entry()) die("settings entry: call site not found (другая прошивка?)");
    }
    grid_wrapped = no_grid ? 0 : fix_grid_wrap(code, code_len, text->addr);
    hwrap_patched = no_hwrap ? 0 : patch_console_hwrap(code, code_len, text->addr);
    cs_patched = cs_built ? patch_console_search() : 0;
    kb_patched = kb_built ? patch_kb_tweaks() : 0;
    if (copies == 0 && !grid_wrapped && !hwrap_patched && !cs_patched && !date_copies && !select_hint && !se_entry) cave_len = cave_len_strings; /* кейв не понадобился */
    insert_size = align_up(cave_len, 0x10000);
    cave_ext = insert_size < (rw_page - cave_vaddr) ? insert_size : (rw_page - cave_vaddr);
    if (cave_vaddr + cave_ext < cave_vaddr + cave_len) die("cave does not fit");
    memmove(buf + ins_at + insert_size, buf + ins_at, buf_len - ins_at);
    memset(buf + ins_at, 0, insert_size);
    memcpy(buf + ins_at, cave, cave_len);
    buf_len += insert_size;

    for (int i = 0; i < phnum; i++) {
        if (&ph[i] == rx) {
            wr64(buf + ph[i].phoff + 32, ph[i].filesz + cave_ext);
            wr64(buf + ph[i].phoff + 40, ph[i].memsz + cave_ext);
        } else if (ph[i].type != 0 && ph[i].off >= ins_at && ph[i].filesz > 0) {
            wr64(buf + ph[i].phoff + 8, ph[i].off + insert_size);
        }
    }
    shoff_field += insert_size;
    wr64(buf + 40, shoff_field);
    for (int i = 0; i < shnum; i++) {
        uint8_t *p = buf + shoff_field + (uint64_t)i * e_shentsize;
        uint64_t so = rd64(p + 24);
        if (so >= ins_at) wr64(p + 24, so + insert_size);
    }

    FILE *o = fopen(argv[2], "wb");
    if (!o) die("cannot write output");
    if (fwrite(buf, 1, buf_len, o) != buf_len) die("short write");
    fclose(o);

    int missing = 0;
    for (int i = 0; i < mapnum; i++) if (!map[i].found) missing++;
    printf("OK: %d strings, %d missing, %d adrp+add, %d label copies, grid wrap %d, console hwrap %d, console search %d, kb %d, date copies %d, select hint %d, cave %zu/%llu, size %zu\n",
           mapnum - missing, missing, total_pairs, copies, grid_wrapped, hwrap_patched, cs_patched, kb_patched, date_copies, select_hint, cave_len, (unsigned long long)max_cave, buf_len);
    return 0;
}
