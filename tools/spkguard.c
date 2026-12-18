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
 *   - unmutes it only while real (non-silent) audio is playing;
 *   - for dmix streams (default ALSA path) inspects the shared mixed ring
 *     buffer of the stream owner, so digital silence afterwards (nextui keeps
 *     its SDL stream open and feeds zeros after resume) stays muted;
 *   - respects external mutes (e.g. user volume = 0 written by nextui/minarch)
 *     and never unmutes a mute it did not set itself;
 *   - restores the amp state on exit.
 *
 * Fallback: if inotify on /dev/snd is unavailable, polls the ALSA substream
 * status file.
 *
 * Resume: suspend freezes CLOCK_MONOTONIC but not CLOCK_BOOTTIME; a boottime
 * jump larger than the monotonic step means the device resumed. On resume the
 * hardware mute is re-asserted (driver re-applies on every write) and stale
 * opener state is reconciled.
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
#include <strings.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ipc.h>
#include <sys/shm.h>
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

/* Includes time spent suspended, unlike CLOCK_MONOTONIC. */
static long long boot_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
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

/* Is a playback stream currently open/running?
 * *appl (if non-NULL) gets the appl_ptr value, or -1 when unavailable.
 * *owner (if non-NULL) gets owner_pid, or -1 when unavailable.
 * Returns 1 active, 0 closed, -1 error. */
static int status_info(long long *appl, int *owner) {
    int fd = open(g_status_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char b[512];
    ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    /* Closed file is just "closed" (lowercase, no "state:" line) on this
     * kernel; active states are "state: RUNNING", "state: PREPARED", ... */
    int active = strcasestr(b, "closed") ? 0 : 1;
    if (appl) {
        *appl = -1;
        char *p = strstr(b, "appl_ptr");
        if (p) {
            p = strchr(p, ':');
            if (p) *appl = atoll(p + 1);
        }
    }
    if (owner) {
        *owner = -1;
        char *p = strstr(b, "owner_pid");
        if (p) {
            p = strchr(p, ':');
            if (p) *owner = atoi(p + 1);
        }
    }
    return active;
}

static int status_active(void) {
    return status_info(NULL, NULL);
}

/* dmix (the default ALSA path used by nextui, games and music player) exposes
 * its mixed S16 ring buffer in a shared SYSV mapping inside the stream owner.
 * Unlike the kernel PCM status (where dmix never updates appl_ptr), the ring
 * contents tell whether real audio is being played or only digital silence:
 * nextui keeps its SDL stream open after resume and fills it with zeros, which
 * keeps the amplifier audible as hiss. We attach the segment read-only once
 * per stream and scan it directly (no procfs parsing or /proc/pid/mem I/O in
 * the polling loop). Returns 1 if the ring was read, 0 otherwise. */
static int g_ring_pid = -1;
static int g_ring_shmid = -1;
static void *g_ring_ptr = NULL;
static size_t g_ring_size = 0;

static void ring_reset(void) {
    if (g_ring_ptr && g_ring_ptr != (void *)-1) shmdt(g_ring_ptr);
    g_ring_ptr = NULL;
    g_ring_size = 0;
    g_ring_shmid = -1;
    g_ring_pid = -1;
}

static int ring_attach(int pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned long best_lo = 0;
    size_t best_sz = 0;
    unsigned long best_key = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (!strstr(line, "rw-s")) continue;
        int is_sysv = strstr(line, "/SYSV") != NULL;
        if (!is_sysv && !strstr(line, "/dev/shm")) continue;
        unsigned long a = 0, b = 0;
        if (sscanf(line, "%lx-%lx", &a, &b) != 2 || b <= a) continue;
        size_t len = (size_t)(b - a);
        if (len >= 8192 && len > best_sz) {
            best_lo = a;
            best_sz = len;
            best_key = 0;
            if (is_sysv) {
                char *tag = strstr(line, "/SYSV");
                if (tag) best_key = strtoul(tag + 5, NULL, 16);
            }
        }
    }
    fclose(f);
    if (!best_lo || best_sz > (4u << 20)) return 0;

    if (best_key) {
        int shmid = shmget((key_t)best_key, 0, 0);
        if (shmid >= 0) {
            void *ptr = shmat(shmid, NULL, SHM_RDONLY);
            if (ptr != (void *)-1) {
                g_ring_pid = pid;
                g_ring_shmid = shmid;
                g_ring_ptr = ptr;
                g_ring_size = best_sz;
                return 1;
            }
        }
    }

    return 0;
}

static int shm_ring_peek(int pid, int *nonzero, unsigned long long *hash) {
    if (g_ring_pid != pid) {
        ring_reset();
        int r = ring_attach(pid);
        if (r == 0) return 0;
    }
    if (g_ring_ptr) {
        const unsigned char *p = (const unsigned char *)g_ring_ptr;
        size_t n = g_ring_size;
        size_t nw = n / 8;
        const unsigned long long *w = (const unsigned long long *)p;
        unsigned long long a0 = 0, a1 = 0, a2 = 0, a3 = 0;
        size_t i = 0;
        for (; i + 3 < nw; i += 4) {
            a0 |= w[i];
            a1 |= w[i + 1];
            a2 |= w[i + 2];
            a3 |= w[i + 3];
        }
        for (; i < nw; i++) a0 |= w[i];
        unsigned long long any = a0 | a1 | a2 | a3;
        for (size_t j = nw * 8; j < n; j++) any |= p[j];
        if (!any) {
            *nonzero = 0;
            *hash = 0;
            return 1;
        }
        unsigned long long h = 1469598103934665603ULL;
        for (i = 0; i < nw; i++) {
            h ^= w[i];
            h *= 1099511628211ULL;
        }
        for (size_t j = nw * 8; j < n; j++) {
            h ^= p[j];
            h *= 1099511628211ULL;
        }
        *nonzero = 1;
        *hash = h;
        return 1;
    }
    return 0;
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
    if (status_active() > 0) openers = 1;

    int guard_muted = (node == 1 && state_exists()) ? 1 : 0; /* our mute still active */
    if (!guard_muted) set_state(0);
    long long mute_at = 0;          /* pending mute deadline, 0 = none */
    if (openers == 0 && node == 0) mute_at = now_ms() + 50;

    int audible = 0;                /* real (non-silent) audio in the stream */
    long long last_audible = 0;
    long long last_appl = -1;       /* fallback for non-dmix streams */
    long long ring_hash_since = 0;
    unsigned long long ring_hash = 0;
    long long fast_until = now_ms() + 300;
    long long last_check = now_ms();
    int stream_owner = -1;
    long long last_status = 0;
    int closed_seen = 0;
    int mute_dirty = 0;             /* external write to mute node seen */
    long long prev_boot = boot_ms();
    long long prev_mono = now_ms();
    char evbuf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));

    while (!g_stop) {
        long long now = now_ms();
        int timeout;
        if (openers > 0) {
            if (now < fast_until) timeout = 20;
            else timeout = audible ? 200 : 80;
        } else if (!use_inotify || mute_wd < 0) {
            timeout = 50; /* poll fallback */
        } else {
            timeout = 5000; /* idle: events, plus a coarse resume/status tick */
        }
        if (mute_at) {
            long long d = mute_at - now;
            if (d < 0) d = 0;
            if (d < timeout) timeout = (int)d;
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
                        if (ev->wd == mute_wd) { mute_dirty = 1; continue; } /* handled below */
                        if (ev->mask & IN_Q_OVERFLOW) {
                            int st = status_active();
                            if (st >= 0) {
                                openers = st > 0 ? 1 : 0;
                                audible = 0;
                                last_appl = -1;
                                ring_hash_since = 0;
                                ring_hash = 0;
                                stream_owner = -1;
                                last_status = 0;
                                ring_reset();
                                fast_until = now_ms() + 250;
                                logmsg("inotify overflow: openers=%d", openers);
                            }
                            continue;
                        }
                        if (ev->len == 0) continue;
                        if (!is_playback_pcm(ev->name)) continue;

                        if (ev->mask & IN_OPEN) {
                            if (openers == 0) {
                                audible = 0;
                                last_appl = -1;
                                ring_hash_since = 0;
                                ring_hash = 0;
                                stream_owner = -1;
                                last_status = 0;
                                ring_reset();
                            }
                            openers++;
                            fast_until = now_ms() + 250;
                            logmsg("pcm open (openers=%d)", openers);
                        } else if (ev->mask & (IN_CLOSE_WRITE | IN_CLOSE_NOWRITE)) {
                            if (openers > 0) openers--;
                            logmsg("pcm close (openers=%d)", openers);
                            if (openers == 0) {
                                audible = 0;
                                last_appl = -1;
                                ring_hash_since = 0;
                                ring_hash = 0;
                                last_audible = now_ms();
                                stream_owner = -1;
                                last_status = 0;
                                ring_reset();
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
                    audible = 0;
                    last_appl = -1;
                    ring_hash_since = 0;
                    ring_hash = 0;
                    stream_owner = -1;
                    last_status = 0;
                    ring_reset();
                    fast_until = now_ms() + 250;
                    logmsg("status active");
                } else if (!now_active && openers > 0) {
                    openers = 0;
                    audible = 0;
                    last_appl = -1;
                    ring_hash_since = 0;
                    ring_hash = 0;
                    last_audible = now_ms();
                    stream_owner = -1;
                    last_status = 0;
                    ring_reset();
                    node = read_mute();
                    if (node == 0 && !guard_muted)
                        mute_at = now_ms() + g_grace_ms;
                }
            }
        }

        /* Resume detection: CLOCK_BOOTTIME includes suspend, CLOCK_MONOTONIC
         * does not. A boottime jump far larger than the monotonic step means
         * the device just woke up. Re-assert the hardware mute (the driver
         * re-applies the GPIO on every write) and drop stale opener state. */
        {
            long long b = boot_ms();
            long long m = now_ms();
            if (b - prev_boot > (m - prev_mono) + 150) {
                logmsg("resume detected (boot +%lldms, mono +%lldms)",
                       b - prev_boot, m - prev_mono);
                int st = status_info(NULL, NULL);
                if (st <= 0) {
                    if (openers > 0) {
                        openers = 0;
                        logmsg("resume: cleared stale openers");
                    }
                    audible = 0;
                    last_appl = -1;
                    ring_hash_since = 0;
                    ring_hash = 0;
                    closed_seen = 0;
                    stream_owner = -1;
                    last_status = 0;
                    ring_reset();
                } else {
                    closed_seen = 0;
                    fast_until = m + 250;
                }
                node = read_mute();
                if (node == 1 && guard_muted) {
                    if (write_mute(1) == 0)
                        logmsg("resume: re-applied mute");
                } else if (node == 0 && guard_muted) {
                    if (write_mute(1) == 0) {
                        node = 1;
                        logmsg("resume: re-applied mute");
                    }
                } else if (node == 0 && !guard_muted && st <= 0) {
                    if (write_mute(1) == 0) {
                        guard_muted = 1;
                        set_state(1);
                        node = 1;
                        logmsg("resume: muted idle amp");
                    } else {
                        mute_at = m + g_grace_ms;
                    }
                }
            }
            prev_boot = b;
            prev_mono = m;
        }

        /* Inspect the active playback stream. For dmix (default ALSA path) the
         * kernel status cannot tell playback from silence, so look at the
         * shared mixed ring buffer of the stream owner: all zeros means the
         * app is only feeding digital silence (e.g. nextui after resume).
         * Once the dmix ring is attached, avoid opening proc/sysfs files on
         * every poll; only reconcile the kernel status twice a second. */
        if (openers > 0) {
            long long appl = -1;
            int owner = -1;
            int have_ring = 0;
            int nz = 0;
            unsigned long long h = 0;
            int closed_now = 0;
            long long t = now_ms();

            if (stream_owner > 0 && shm_ring_peek(stream_owner, &nz, &h)) {
                have_ring = 1;
                if (t - last_status >= 500) {
                    int st = status_info(&appl, &owner);
                    last_status = t;
                    if (st == 0) {
                        openers = 0;
                        audible = 0;
                        last_appl = -1;
                        ring_hash_since = 0;
                        ring_hash = 0;
                        last_audible = t;
                        stream_owner = -1;
                        last_status = 0;
                        ring_reset();
                        closed_seen = 0;
                        closed_now = 1;
                        logmsg("reconcile: pcm closed");
                        node = read_mute();
                        if (node == 0 && !guard_muted)
                            mute_at = t + g_grace_ms;
                    } else if (st > 0) {
                        closed_seen = 0;
                        if (owner > 0 && owner != stream_owner) {
                            stream_owner = owner;
                            have_ring = 0;
                            ring_reset();
                        }
                    }
                }
            } else {
                int st = status_info(&appl, &owner);
                last_status = t;
                if (st == 0) {
                    if (++closed_seen >= 2) {
                        closed_seen = 0;
                        openers = 0;
                        audible = 0;
                        last_appl = -1;
                        ring_hash_since = 0;
                        ring_hash = 0;
                        last_audible = t;
                        stream_owner = -1;
                        last_status = 0;
                        ring_reset();
                        closed_now = 1;
                        logmsg("reconcile: pcm closed");
                        node = read_mute();
                        if (node == 0 && !guard_muted)
                            mute_at = t + g_grace_ms;
                    }
                } else if (st > 0) {
                    closed_seen = 0;
                    if (owner > 0) stream_owner = owner;
                    if (stream_owner > 0 &&
                        shm_ring_peek(stream_owner, &nz, &h)) {
                        have_ring = 1;
                    }
                }
            }

            if (!closed_now && openers > 0) {
                int now_audible = 0;
                if (have_ring) {
                    if (nz) {
                        if (h != ring_hash) {
                            ring_hash = h;
                            ring_hash_since = t;
                        }
                        /* Nonzero but completely static for over a second
                         * is a stalled writer with stale buffer contents. */
                        now_audible = (ring_hash_since &&
                                       t - ring_hash_since < 1200);
                    } else {
                        ring_hash = h;
                        ring_hash_since = 0;
                    }
                } else {
                    ring_hash_since = 0;
                    if (appl < 0) {
                        int st2 = status_info(&appl, &owner);
                        if (st2 > 0 && owner > 0) stream_owner = owner;
                    }
                    if (appl >= 0 && appl != last_appl) {
                        last_appl = appl;
                        if (appl > 0) now_audible = 1;
                    }
                }
                if (now_audible) {
                    last_audible = t;
                    if (!audible) {
                        audible = 1;
                        logmsg("audio active");
                    }
                    mute_at = 0;
                    if (guard_muted) {
                        node = read_mute();
                        if (node == 1) {
                            if (write_mute(0) == 0) {
                                guard_muted = 0;
                                set_state(0);
                                node = 0;
                                logmsg("unmute: audio active");
                            } else {
                                logmsg("unmute failed: %s", strerror(errno));
                            }
                        } else if (node == 0) {
                            guard_muted = 0;
                            set_state(0);
                            logmsg("external unmute detected (audio active)");
                        }
                    }
                } else {
                    if (audible) {
                        audible = 0;
                        logmsg("audio silent");
                    }
                    if (node == 0 && !guard_muted && !mute_at) {
                        long long base = last_audible ? last_audible : t;
                        long long mt = base + g_grace_ms;
                        mute_at = mt > t ? mt : t;
                    }
                }
            }
        } else if (use_inotify) {
            /* Safety net for missed inotify opens. */
            long long t = now_ms();
            if (t - last_check >= 500) {
                last_check = t;
                if (status_active() > 0) {
                    openers = 1;
                    audible = 0;
                    last_appl = -1;
                    ring_hash_since = 0;
                    ring_hash = 0;
                    stream_owner = -1;
                    last_status = 0;
                    ring_reset();
                    fast_until = t + 250;
                    logmsg("reconcile: pcm active");
                }
            }
        }

        /* External state changes (UI volume mute/unmute). */
        if (mute_dirty || !use_inotify || mute_wd < 0) {
            node = read_mute();
            mute_dirty = 0;
        }
        if (node == 0 && guard_muted) {
            guard_muted = 0;
            set_state(0);
            logmsg("external unmute detected");
            /* If nothing audible is playing, this was just the volume control
             * restoring the amp: mute again right away, don't wait for the
             * grace period (otherwise the idle hiss is audible again). */
            if (!audible) {
                if (write_mute(1) == 0) {
                    guard_muted = 1;
                    set_state(1);
                    node = 1;
                    logmsg("mute: external unmute while silent");
                } else {
                    mute_at = now_ms() + g_grace_ms;
                }
            }
        }
        if (node == 0 && !audible && !guard_muted && !mute_at) {
            long long t = now_ms();
            long long base = last_audible ? last_audible : t;
            long long mt = base + g_grace_ms;
            mute_at = mt > t ? mt : t;
        }

        /* Grace timer expired while still silent: mute the amp. */
        if (mute_at && now_ms() >= mute_at) {
            mute_at = 0;
            if (!audible) {
                node = read_mute();
                if (node == 0) {
                    if (write_mute(1) == 0) {
                        guard_muted = 1;
                        set_state(1);
                        logmsg("mute: silent grace expired");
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
