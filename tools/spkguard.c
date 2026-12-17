/*
 * spkguard - speaker idle-noise guard for TrimUI Brick Pro (NX Redux, tg5040)
 *
 * The Brick Pro keeps its speaker amplifier powered all the time, so the
 * analog noise floor of the codec + PA is audible as a faint constant hiss.
 * NX Redux's own "Speaker guard" in audiomon.elf only runs on tg5050, so on
 * Brick Pro nothing mutes the amp while no PCM stream is open.
 *
 * This daemon:
 *   - watches /dev/snd (inotify) for playback PCM opens/closes;
 *   - mutes the amp (/sys/class/speaker/mute = 1) after a short grace period
 *     once the last playback stream is closed;
 *   - unmutes it immediately when a playback stream is opened again;
 *   - respects external mutes (e.g. user volume = 0 written by nextui/minarch)
 *     and never unmutes a mute it did not set itself;
 *   - restores the amp state on exit.
 *
 * Fallback: if inotify on /dev/snd is unavailable, polls the ALSA substream
 * status file.
 *
 * Build (static, no deps):
 *   zig cc -target aarch64-linux-musl -O2 -static -o spkguard spkguard.c
 *
 * Usage:
 *   spkguard [-f] [-v] [-g MS] [-m MUTE_NODE] [-p PCM_DIR] [-s STATUS]
 *     -f  foreground (do not daemonize)
 *     -v  verbose: log transitions to stderr
 *     -g  grace period in ms before muting after playback stops (default 700)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_MUTE   "/sys/class/speaker/mute"
#define DEFAULT_PCMDIR "/dev/snd"
#define DEFAULT_STATUS "/proc/asound/card0/pcm0p/sub0/status"
#define LOCK_PATH      "/tmp/spkguard.lock"
#define STATE_PATH     "/tmp/spkguard.muted"

static const char *g_mute_path = DEFAULT_MUTE;
static const char *g_pcm_dir = DEFAULT_PCMDIR;
static const char *g_status_path = DEFAULT_STATUS;
static int g_grace_ms = 700;
static int g_verbose = 0;
static int g_foreground = 0;

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...) {
    if (!g_verbose) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(buf) - 1) n = sizeof(buf) - 1;
    buf[n++] = '\n';
    ssize_t r = write(STDERR_FILENO, buf, (size_t)n);
    (void)r;
}

/* Returns 0/1, or -1 on error. */
static int read_mute(void) {
    int fd = open(g_mute_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char b[16];
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    return atoi(b) ? 1 : 0;
}

static int write_mute(int v) {
    int fd = open(g_mute_path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    const char *s = v ? "1\n" : "0\n";
    ssize_t n = write(fd, s, 2);
    close(fd);
    return n == 2 ? 0 : -1;
}

/* Remember in tmpfs that the current mute was set by us. Survives SIGKILL
 * (not a reboot); lets the next instance recognise its own stale mute. */
static void set_state(int guard_muted) {
    if (guard_muted) {
        int fd = open(STATE_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            ssize_t r = write(fd, "1\n", 2);
            (void)r;
            close(fd);
        }
    } else {
        unlink(STATE_PATH);
    }
}

static int state_exists(void) {
    return access(STATE_PATH, F_OK) == 0;
}

/* Fallback: is a playback stream currently open/running? */
static int status_active(void) {
    int fd = open(g_status_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char b[128];
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    return strstr(b, "closed") ? 0 : 1;
}

/* Inotify name filter: playback PCM device (pcmC0D0p, pcmC0D1p, ...). */
static int is_playback_pcm(const char *name) {
    if (!name || strncmp(name, "pcmC", 4) != 0) return 0;
    size_t l = strlen(name);
    return l > 0 && name[l - 1] == 'p';
}

static void usage(void) {
    fprintf(stderr,
        "usage: spkguard [-f] [-v] [-g MS] [-m NODE] [-p DIR] [-s STATUS]\n"
        "  -f  foreground\n  -v  verbose (stderr)\n  -g  grace ms (default 700)\n");
}

static void daemonize(void) {
    pid_t p = fork();
    if (p < 0) _exit(1);
    if (p > 0) _exit(0);
    if (setsid() < 0) _exit(1);
    p = fork();
    if (p < 0) _exit(1);
    if (p > 0) _exit(0);
    chdir("/");
    int fd = open("/dev/null", O_RDWR);
    if (fd >= 0) {
        dup2(fd, STDIN_FILENO);
        dup2(fd, STDOUT_FILENO);
        if (!g_verbose) dup2(fd, STDERR_FILENO);
        if (fd > 2) close(fd);
    }
}

int main(int argc, char **argv) {
    int opt;
    while ((opt = getopt(argc, argv, "fvg:m:p:s:h")) != -1) {
        switch (opt) {
        case 'f': g_foreground = 1; break;
        case 'v': g_verbose = 1; break;
        case 'g': g_grace_ms = atoi(optarg); if (g_grace_ms < 0) g_grace_ms = 0; break;
        case 'm': g_mute_path = optarg; break;
        case 'p': g_pcm_dir = optarg; break;
        case 's': g_status_path = optarg; break;
        default: usage(); return opt == 'h' ? 0 : 2;
        }
    }

    /* Single instance. */
    int lockfd = open(LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lockfd >= 0 && flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
        logmsg("already running");
        return 0;
    }

    if (!g_foreground) daemonize();

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    /* inotify on /dev/snd */
    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int wd = -1;
    if (ifd >= 0) {
        wd = inotify_add_watch(ifd, g_pcm_dir,
                               IN_OPEN | IN_CLOSE_WRITE | IN_CLOSE_NOWRITE);
        if (wd < 0) {
            logmsg("inotify_add_watch(%s) failed: %s", g_pcm_dir, strerror(errno));
            close(ifd);
            ifd = -1;
        }
    } else {
        logmsg("inotify_init failed: %s", strerror(errno));
    }
    const int use_inotify = (ifd >= 0 && wd >= 0);
    /* Wake instantly on external writes to the mute node (volume keys,
     * libmsettings) instead of polling it every 50 ms. Only write events
     * are watched, so our own reads do not generate events. */
    int mute_wd = -1;
    if (use_inotify) {
        mute_wd = inotify_add_watch(ifd, g_mute_path, IN_MODIFY | IN_CLOSE_WRITE);
        if (mute_wd < 0)
            logmsg("inotify_add_watch(%s) failed: %s", g_mute_path, strerror(errno));
    }
    logmsg("start: inotify=%d mute_watch=%d grace=%dms node=%s state=%d",
           use_inotify, mute_wd >= 0, g_grace_ms, g_mute_path, read_mute());

    int node = read_mute();
    if (node < 0) {
        logmsg("cannot read %s: %s", g_mute_path, strerror(errno));
        return 1;
    }

    int openers = 0;
    if (!use_inotify) {
        int st = status_active();
        if (st > 0) openers = 1;
    } else {
        /* A stream opened before we started won't produce an event. */
        int st = status_active();
        if (st > 0) openers = 1;
    }

    int guard_muted = (node == 1 && state_exists()) ? 1 : 0; /* our mute still active */
    if (!guard_muted) set_state(0);
    long long mute_at = 0;          /* pending mute deadline, 0 = none */
    if (openers == 0 && node == 0) mute_at = now_ms() + 50;

    long long last_check = now_ms();
    int closed_seen = 0;
    char evbuf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));

    while (!g_stop) {
        int timeout;
        if (!use_inotify || mute_wd < 0) timeout = 50; /* poll fallback */
        else timeout = (openers > 0) ? 1000 : -1;      /* idle: only events */
        if (mute_at) {
            long long d = mute_at - now_ms();
            timeout = d <= 0 ? 0 : (int)d;
        }

        if (use_inotify) {
            struct pollfd pfd = { .fd = ifd, .events = POLLIN };
            int pr = poll(&pfd, 1, timeout);
            if (pr > 0 && (pfd.revents & POLLIN)) {
                for (;;) {
                    ssize_t len = read(ifd, evbuf, sizeof(evbuf));
                    if (len <= 0) break;
                    for (char *p = evbuf; p < evbuf + len; ) {
                        struct inotify_event *ev = (struct inotify_event *)p;
                        p += sizeof(struct inotify_event) + ev->len;
                        if (ev->wd == mute_wd) continue; /* handled below */
                        if (ev->mask & IN_Q_OVERFLOW) {
                            int st = status_active();
                            if (st >= 0) {
                                openers = st > 0 ? 1 : 0;
                                logmsg("inotify overflow: openers=%d", openers);
                                if (openers == 0) {
                                    node = read_mute();
                                    if (node == 0 && !guard_muted)
                                        mute_at = now_ms() + g_grace_ms;
                                }
                            }
                            continue;
                        }
                        if (ev->len == 0) continue;
                        if (!is_playback_pcm(ev->name)) continue;

                        if (ev->mask & IN_OPEN) {
                            openers++;
                            mute_at = 0;
                            node = read_mute();
                            if (node == 1 && guard_muted) {
                                if (write_mute(0) == 0) {
                                    guard_muted = 0;
                                    set_state(0);
                                    node = 0;
                                    logmsg("unmute: pcm open (openers=%d)", openers);
                                } else {
                                    logmsg("unmute failed: %s", strerror(errno));
                                }
                            } else {
                                logmsg("pcm open (openers=%d node=%d guard=%d)",
                                       openers, node, guard_muted);
                            }
                        } else if (ev->mask & (IN_CLOSE_WRITE | IN_CLOSE_NOWRITE)) {
                            if (openers > 0) openers--;
                            logmsg("pcm close (openers=%d)", openers);
                            if (openers == 0) {
                                node = read_mute();
                                if (node == 0 && !guard_muted)
                                    mute_at = now_ms() + g_grace_ms;
                            }
                        }
                    }
                }
            }
        } else {
            struct timespec ts = {
                .tv_sec = timeout / 1000,
                .tv_nsec = (long)(timeout % 1000) * 1000000L
            };
            nanosleep(&ts, NULL);
            int st = status_active();
            if (st >= 0) {
                int now_active = (st > 0);
                if (now_active && openers == 0) {
                    openers = 1;
                    mute_at = 0;
                    node = read_mute();
                    if (node == 1 && guard_muted && write_mute(0) == 0) {
                        guard_muted = 0;
                        set_state(0);
                        node = 0;
                        logmsg("unmute: status active");
                    }
                } else if (!now_active && openers > 0) {
                    openers = 0;
                    node = read_mute();
                    if (node == 0 && !guard_muted) mute_at = now_ms() + g_grace_ms;
                }
            }
        }

        /* External state changes (UI volume mute/unmute). */
        node = read_mute();
        if (node == 0 && guard_muted) {
            guard_muted = 0;
            set_state(0);
            logmsg("external unmute detected");
            /* If nothing is playing, this was just the volume control
             * restoring the amp: mute again right away, don't wait for the
             * grace period (otherwise the idle hiss is audible again). */
            if (openers == 0) {
                if (write_mute(1) == 0) {
                    guard_muted = 1;
                    set_state(1);
                    node = 1;
                    logmsg("mute: external unmute while idle");
                } else {
                    mute_at = now_ms() + g_grace_ms;
                }
            }
        }
        if (node == 0 && openers == 0 && !guard_muted && !mute_at)
            mute_at = now_ms() + g_grace_ms;

        /* Safety net for missed inotify events: reconcile the opener count
         * with the kernel ALSA substream status twice a second. */
        if (use_inotify) {
            long long now = now_ms();
            if (now - last_check >= 500) {
                last_check = now;
                int st = status_active();
                if (st == 0) {
                    if (openers > 0) {
                        if (++closed_seen >= 2) {
                            openers = 0;
                            closed_seen = 0;
                            logmsg("reconcile: pcm closed");
                            node = read_mute();
                            if (node == 0 && !guard_muted)
                                mute_at = now + g_grace_ms;
                        }
                    } else {
                        closed_seen = 0;
                    }
                } else if (st > 0) {
                    closed_seen = 0;
                    if (openers == 0) {
                        openers = 1;
                        mute_at = 0;
                        logmsg("reconcile: pcm active");
                        node = read_mute();
                        if (node == 1 && guard_muted && write_mute(0) == 0) {
                            guard_muted = 0;
                            set_state(0);
                            node = 0;
                            logmsg("unmute: reconcile active");
                        }
                    }
                } else {
                    closed_seen = 0;
                }
            }
        }

        /* Grace timer expired while still idle: mute the amp. */
        if (mute_at && now_ms() >= mute_at) {
            mute_at = 0;
            if (openers == 0) {
                node = read_mute();
                if (node == 0) {
                    if (write_mute(1) == 0) {
                        guard_muted = 1;
                        set_state(1);
                        logmsg("mute: idle grace expired");
                    } else {
                        logmsg("mute failed: %s", strerror(errno));
                        /* retry later */
                        mute_at = now_ms() + 1000;
                    }
                }
            }
        }
    }

    /* Restore what we changed. */
    if (guard_muted) {
        write_mute(0);
        set_state(0);
        logmsg("exit: unmuted");
    }
    if (ifd >= 0) close(ifd);
    if (lockfd >= 0) close(lockfd);
    return 0;
}
