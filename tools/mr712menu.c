/* mr712menu — меню патчера с описанием выбранного пункта.
 * Аргументы: <dir> <confirm_btn> <cancel_btn> <a|b>
 * Режимы: --mismatch (патч не подходит прошивке), --update (проверка обновлений).
 * Крестовина листает с автоповтором и по кругу (как в настройках).
 * Обновление качает и распаковывает update.sh, меню только показывает экраны.
 *
 * Коды возврата:
 *   0  — вернуться/выйти, ничего не устанавливая
 *   10 — патч обновлён и пользователь выбрал «Установить патч»
 *   20 — выйти из патчера
 *   2  — не удалось запустить меню (нет картинок/SDL)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/wait.h>

typedef struct SDL_Window SDL_Window;
typedef struct SDL_Surface SDL_Surface;
typedef struct SDL_Joystick SDL_Joystick;

extern int SDL_Init(uint32_t);
extern void SDL_Quit(void);
extern SDL_Window *SDL_CreateWindow(const char *, int, int, int, int, uint32_t);
extern SDL_Surface *SDL_GetWindowSurface(SDL_Window *);
extern void *SDL_RWFromFile(const char *, const char *);
extern SDL_Surface *SDL_LoadBMP_RW(void *, int);
extern int SDL_UpperBlit(SDL_Surface *, const void *, SDL_Surface *, void *);
extern int SDL_UpdateWindowSurface(SDL_Window *);
extern int SDL_PollEvent(void *);
extern int SDL_NumJoysticks(void);
extern SDL_Joystick *SDL_JoystickOpen(int);
extern int SDL_JoystickEventState(int);
extern const char *SDL_GetError(void);
extern void SDL_Delay(uint32_t);
extern uint32_t SDL_GetTicks(void);

#define INIT_VIDEO 0x20u
#define INIT_JOY 0x200u
#define WIN_FULLSCREEN 0x1001u

#define EV_QUIT 0x100u
#define EV_KEYDOWN 0x300u
#define EV_JOYHAT 0x602u
#define EV_JOYBUTTON 0x603u
#define EV_JOYBUTTONUP 0x604u

#define HAT_UP 1
#define HAT_DOWN 4

#define KEY_UP 0x40000052
#define KEY_DOWN 0x40000051
#define KEY_RET 13
#define KEY_ESC 27

#define REPEAT_FIRST 380
#define REPEAT_NEXT 140
#define NITEMS 4

typedef struct {
    uint32_t type;
    uint32_t ts;
    int32_t which;
    uint8_t b1, b2, b3, b4;
    uint8_t pad[40];
} Ev;

enum {
    PG_MAIN = 0,
    PG_BADVER,
    PG_CHECK,
    PG_OFFER,
    PG_NONE,
    PG_DL,
    PG_DONE,
    PG_ERR
};

static int index_ = 0;
static int confirm_btn = 0, cancel_btn = 1;
static const char *suffix = "";
static const char *g_dir = ".";
static SDL_Surface *img[NITEMS];
static SDL_Surface *msg[3];
static SDL_Surface *badver[2], *offer[2], *done[2], *err[2];
static SDL_Surface *scr_check, *scr_none, *scr_dl;
static int dialogs_loaded = 0;
static SDL_Window *win;

static int held = 0;            /* -1 вверх, +1 вниз */
static uint32_t next_repeat = 0;

static int load_dialogs(void);

static void show(SDL_Surface *s) {
    SDL_UpperBlit(s, NULL, SDL_GetWindowSurface(win), NULL);
    SDL_UpdateWindowSurface(win);
}

static SDL_Surface *load_bmp(const char *name) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", g_dir, name);
    void *rw = SDL_RWFromFile(path, "rb");
    if (!rw)
        return NULL;
    return SDL_LoadBMP_RW(rw, 1);
}

static SDL_Surface *page_image(int page, int sel) {
    switch (page) {
    case PG_MAIN:   return img[index_];
    case PG_BADVER: return badver[sel & 1];
    case PG_CHECK:  return scr_check;
    case PG_OFFER:  return offer[sel & 1];
    case PG_NONE:   return scr_none;
    case PG_DL:     return scr_dl;
    case PG_DONE:   return done[sel & 1];
    case PG_ERR:    return err[sel & 1];
    }
    return img[index_];
}

static int page_count(int page) {
    switch (page) {
    case PG_BADVER:
    case PG_OFFER:
    case PG_DONE:
    case PG_ERR:
        return 2;
    default:
        return 1;
    }
}

static void show_page(int page, int sel) {
    show(page_image(page, sel));
}

static void quit_now(void) {
    SDL_Quit();
    _exit(0);
}

static void drain_events(void) {
    Ev ev;
    while (SDL_PollEvent(&ev)) {
    }
}

static int run_script(const char *script, const char *arg) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", g_dir, script);
    pid_t pid = fork();
    if (pid == 0) {
        execl("/bin/sh", "sh", path, arg, (char *)NULL);
        _exit(127);
    }
    if (pid < 0)
        return 2;
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR)
            return 2;
    }
    if (WIFEXITED(st))
        return WEXITSTATUS(st);
    return 2;
}

/* update.sh check: 0 — есть новее, 1 — уже последняя, 2 — ошибка */
static int check_updates(void) {
    show_page(PG_CHECK, 0);
    int rc = run_script("update.sh", "check");
    held = 0;
    drain_events();
    SDL_Delay(200);
    if (rc == 0)
        return PG_OFFER;
    if (rc == 1)
        return PG_NONE;
    return PG_ERR;
}

/* update.sh install: 0 — обновлено, иначе ошибка */
static int install_update(void) {
    show_page(PG_DL, 0);
    int rc = run_script("update.sh", "install");
    held = 0;
    drain_events();
    SDL_Delay(200);
    if (rc == 0)
        return PG_DONE;
    if (rc == 1)
        return PG_NONE;
    return PG_ERR;
}

/*
 * Общий сценарий обновления.
 * from_mismatch = 1: начинаем с экрана «патч не подходит», «Назад» ведёт туда.
 * from_mismatch = 0: начинаем сразу с проверки, «Назад» возвращает в меню.
 * Возврат: 0 — назад, 10 — установить патч, 20 — выйти из патчера.
 */
static int update_flow(int from_mismatch) {
    int page = from_mismatch ? PG_BADVER : PG_CHECK;
    int sel = 0;
    int last_was_install = 0;   /* что повторять на экране ошибки */

    if (!from_mismatch)
        page = check_updates();
    show_page(page, sel);

    while (1) {
        Ev ev;
        int key_up = 0, key_down = 0, key_conf = 0, key_cancel = 0;

        while (SDL_PollEvent(&ev)) {
            if (ev.type == EV_QUIT)
                return 20;

            if (ev.type == EV_JOYBUTTON) {
                int btn = ev.b1;
                if (btn == confirm_btn)
                    key_conf = 1;
                else if (btn == cancel_btn)
                    key_cancel = 1;
                else if (btn == 11) {
                    key_up = 1;
                    held = -1;
                    next_repeat = SDL_GetTicks() + REPEAT_FIRST;
                } else if (btn == 12) {
                    key_down = 1;
                    held = 1;
                    next_repeat = SDL_GetTicks() + REPEAT_FIRST;
                }
            } else if (ev.type == EV_JOYBUTTONUP) {
                int btn = ev.b1;
                if ((btn == 11 && held < 0) || (btn == 12 && held > 0))
                    held = 0;
            } else if (ev.type == EV_JOYHAT) {
                int v = ev.b2;
                if (v == HAT_UP) {
                    key_up = 1;
                    held = -1;
                    next_repeat = SDL_GetTicks() + REPEAT_FIRST;
                } else if (v == HAT_DOWN) {
                    key_down = 1;
                    held = 1;
                    next_repeat = SDL_GetTicks() + REPEAT_FIRST;
                } else if (v == 0) {
                    held = 0;
                }
            } else if (ev.type == EV_KEYDOWN) {
                int sym = 0;
                memcpy(&sym, &ev.pad[4], 4);
                if (sym == KEY_UP) {
                    key_up = 1;
                    held = -1;
                    next_repeat = SDL_GetTicks() + REPEAT_FIRST;
                } else if (sym == KEY_DOWN) {
                    key_down = 1;
                    held = 1;
                    next_repeat = SDL_GetTicks() + REPEAT_FIRST;
                } else if (sym == KEY_RET) {
                    key_conf = 1;
                } else if (sym == KEY_ESC) {
                    key_cancel = 1;
                }
            }
        }

        if (key_up || key_down) {
            int n = page_count(page);
            if (n > 1) {
                sel = (sel + (key_up ? -1 : 1) + n) % n;
                show_page(page, sel);
            }
        }

        if (key_conf || key_cancel) {
            held = 0;

            if (page == PG_BADVER) {
                if (key_conf && sel == 0) {
                    last_was_install = 0;
                    page = check_updates();
                    sel = 0;
                    show_page(page, sel);
                } else {
                    return 20;
                }
            } else if (page == PG_OFFER) {
                if (key_conf && sel == 0) {
                    last_was_install = 1;
                    page = install_update();
                    sel = 0;
                    show_page(page, sel);
                } else if (from_mismatch) {
                    page = PG_BADVER;
                    sel = 0;
                    show_page(page, sel);
                } else {
                    return 0;
                }
            } else if (page == PG_NONE) {
                if (from_mismatch) {
                    page = PG_BADVER;
                    sel = 0;
                    show_page(page, sel);
                } else {
                    return 0;
                }
            } else if (page == PG_DONE) {
                if (key_conf && sel == 0)
                    return 10;
                return 20;
            } else if (page == PG_ERR) {
                if (key_conf && sel == 0) {
                    if (last_was_install) {
                        page = install_update();
                    } else {
                        page = check_updates();
                    }
                    sel = 0;
                    show_page(page, sel);
                } else if (from_mismatch) {
                    page = PG_BADVER;
                    sel = 0;
                    show_page(page, sel);
                } else {
                    return 0;
                }
            }
            /* PG_CHECK и PG_DL ввода не принимают */

            drain_events();
        }

        if (held && SDL_GetTicks() >= next_repeat) {
            int n = page_count(page);
            if (n > 1) {
                sel = (sel + held + n) % n;
                show_page(page, sel);
            }
            next_repeat = SDL_GetTicks() + REPEAT_NEXT;
        }

        SDL_Delay(15);
    }
}

static void move_menu(int dir) {
    index_ = (index_ + (dir < 0 ? NITEMS - 1 : 1)) % NITEMS;
    show_page(PG_MAIN, 0);
    next_repeat = SDL_GetTicks() + REPEAT_NEXT;
}

static void run_action(int idx) {
    if (idx == 3) {
        show(msg[2]);
        SDL_Delay(600);
        quit_now();
    }
    if (idx == 2) {
        if (!load_dialogs()) {
            fprintf(stderr, "menu: no update screen images\n");
            show_page(PG_MAIN, 0);
            return;
        }
        int r = update_flow(0);
        held = 0;
        if (r == 10)
            run_action(0);
        else if (r == 20)
            quit_now();
        else
            show_page(PG_MAIN, 0);
        return;
    }
    show(msg[idx]);
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "%s/%s", g_dir, idx == 0 ? "install.sh" : "remove.sh");
    pid_t pid = fork();
    if (pid == 0) {
        execl("/bin/sh", "sh", cmd, (char *)NULL);
        _exit(127);
    }
    for (;;) {
        SDL_Delay(100);
        int st;
        if (waitpid(pid, &st, WNOHANG) == pid)
            break;
    }
    SDL_Delay(2000);
    quit_now();
}

static int load_dialogs(void) {
    if (dialogs_loaded)
        return 1;
    char name[32];
    for (int i = 0; i < 2; i++) {
        snprintf(name, sizeof(name), "badver%d.bmp", i);
        badver[i] = load_bmp(name);
        snprintf(name, sizeof(name), "updoffer%d.bmp", i);
        offer[i] = load_bmp(name);
        snprintf(name, sizeof(name), "upddone%d.bmp", i);
        done[i] = load_bmp(name);
        snprintf(name, sizeof(name), "upderr%d.bmp", i);
        err[i] = load_bmp(name);
    }
    scr_check = load_bmp("updcheck.bmp");
    scr_none = load_bmp("updnone0.bmp");
    scr_dl = load_bmp("upddl.bmp");
    if (!(badver[0] && badver[1] && offer[0] && offer[1] &&
          done[0] && done[1] && err[0] && err[1] &&
          scr_check && scr_none && scr_dl))
        return 0;
    dialogs_loaded = 1;
    return 1;
}

int main(int argc, char **argv) {
    int mismatch_mode = 0, update_mode = 0;
    int argi = 1;

    if (argc > 1 && strcmp(argv[1], "--mismatch") == 0) {
        mismatch_mode = 1;
        argi = 2;
    } else if (argc > 1 && strcmp(argv[1], "--update") == 0) {
        update_mode = 1;
        argi = 2;
    }

    g_dir = argc > argi ? argv[argi] : ".";
    if (argc > argi + 1) confirm_btn = atoi(argv[argi + 1]);
    if (argc > argi + 2) cancel_btn = atoi(argv[argi + 2]);
    if (argc > argi + 3 && argv[argi + 3][0] == 'b') suffix = "b";

    if (SDL_Init(INIT_VIDEO | INIT_JOY) != 0) {
        fprintf(stderr, "menu: SDL_Init: %s\n", SDL_GetError());
        return 2;
    }
    win = SDL_CreateWindow("Mr712", 0, 0, 1024, 768, WIN_FULLSCREEN);
    if (!win) {
        fprintf(stderr, "menu: window: %s\n", SDL_GetError());
        SDL_Quit();
        return 2;
    }

    if (!mismatch_mode && !update_mode) {
        char path[600];
        for (int i = 0; i < NITEMS; i++) {
            snprintf(path, sizeof(path), "%s/menu%d%s.bmp", g_dir, i, suffix);
            void *rw = SDL_RWFromFile(path, "rb");
            if (rw)
                img[i] = SDL_LoadBMP_RW(rw, 1);
        }
        for (int i = 0; i < 3; i++) {
            snprintf(path, sizeof(path), "%s/msg%d.bmp", g_dir, i);
            void *rw = SDL_RWFromFile(path, "rb");
            if (rw)
                msg[i] = SDL_LoadBMP_RW(rw, 1);
        }
        for (int i = 0; i < NITEMS; i++) {
            if (!img[i]) {
                fprintf(stderr, "menu: no image menu%d\n", i);
                SDL_Quit();
                return 2;
            }
        }
        for (int i = 0; i < 3; i++) {
            if (!msg[i]) {
                fprintf(stderr, "menu: no image msg%d\n", i);
                SDL_Quit();
                return 2;
            }
        }
    }

    if ((mismatch_mode || update_mode) && !load_dialogs()) {
        fprintf(stderr, "menu: no update screen images\n");
        SDL_Quit();
        return 2;
    }

    if (SDL_NumJoysticks() > 0) {
        SDL_JoystickOpen(0);
        SDL_JoystickEventState(1);
    }
    fprintf(stderr, "menu: mode=%s joysticks=%d confirm=%d cancel=%d hint=%s\n",
            mismatch_mode ? "mismatch" : (update_mode ? "update" : "main"),
            SDL_NumJoysticks(), confirm_btn, cancel_btn, suffix[0] ? suffix : "a");

    if (mismatch_mode || update_mode) {
        int r = update_flow(mismatch_mode);
        SDL_Quit();
        return r;
    }

    show_page(PG_MAIN, 0);

    Ev ev;
    while (1) {
        while (SDL_PollEvent(&ev)) {
            if (ev.type == EV_QUIT)
                quit_now();

            if (ev.type == EV_JOYBUTTON) {
                int btn = ev.b1;
                if (btn == confirm_btn) run_action(index_);
                if (btn == cancel_btn) quit_now();
                if (btn == 11) { held = -1; move_menu(-1); next_repeat = SDL_GetTicks() + REPEAT_FIRST; }
                if (btn == 12) { held = 1; move_menu(1); next_repeat = SDL_GetTicks() + REPEAT_FIRST; }
            } else if (ev.type == EV_JOYBUTTONUP) {
                int btn = ev.b1;
                if ((btn == 11 && held < 0) || (btn == 12 && held > 0))
                    held = 0;
            } else if (ev.type == EV_JOYHAT) {
                int v = ev.b2;
                if (v == HAT_UP) {
                    held = -1;
                    move_menu(-1);
                    next_repeat = SDL_GetTicks() + REPEAT_FIRST;
                } else if (v == HAT_DOWN) {
                    held = 1;
                    move_menu(1);
                    next_repeat = SDL_GetTicks() + REPEAT_FIRST;
                } else if (v == 0) {
                    held = 0;
                }
            } else if (ev.type == EV_KEYDOWN) {
                int sym = 0;
                memcpy(&sym, &ev.pad[4], 4);
                if (sym == KEY_UP) { held = -1; move_menu(-1); next_repeat = SDL_GetTicks() + REPEAT_FIRST; }
                else if (sym == KEY_DOWN) { held = 1; move_menu(1); next_repeat = SDL_GetTicks() + REPEAT_FIRST; }
                else if (sym == KEY_RET) run_action(index_);
                else if (sym == KEY_ESC) quit_now();
            }
        }

        if (held && SDL_GetTicks() >= next_repeat)
            move_menu(held);

        SDL_Delay(15);
    }
}
