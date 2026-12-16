// porthole: low-latency fullscreen viewer for a MacroSilicon HDMI capture dongle.
//   V4L2 MJPEG -> libturbojpeg -> SDL3 texture
//   dongle audio (ALSA, direct) -> SDL3 playback, with clock-drift correction
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "menu.h"
#include <alsa/asoundlib.h>
#include <turbojpeg.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define NBUF 4
#define MAXW 1920
#define MAXH 1080

// The MS2109 also advertises 1080p60, but every second buffer it sends there is
// a 4-byte stub: 30 real fps at lower quality. These two modes are genuine.
static const struct { int w, h, fps; const char *name; } MODES[] = {
    {1280, 720, 60, "720p60"},
    {1920, 1080, 30, "1080p30"},
};
#define NMODES ((int)SDL_arraysize(MODES))

static const char *opt_device = NULL;
static const char *opt_audio = NULL;
static bool opt_print = false;

static SDL_AtomicInt quit_flag, mode_idx;
static Uint32 EV_FRAME, EV_STATUS;

static double mono_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static void push(Uint32 type) {
    SDL_Event e;
    SDL_zero(e);
    e.type = type;
    SDL_PushEvent(&e);
}

// ---------------------------------------------------------------- video
typedef struct {
    Uint8 *px;
    int w, h;
    double t_cap, t_done; // monotonic ms: frame start (driver), decode finished
} Frame;

// Three buffers: the decoder owns one, the display owns one, one is the newest.
static Frame frames[3];
static int f_write = 0, f_ready = 1, f_show = 2;
static bool f_fresh = false;
static SDL_Mutex *f_lock;
static char status_text[160] = "Starting...";
static SDL_AtomicInt n_captured, n_bad, n_dropped;

static void set_status(const char *s) {
    SDL_LockMutex(f_lock);
    bool changed = strcmp(status_text, s) != 0;
    SDL_strlcpy(status_text, s, sizeof status_text);
    SDL_UnlockMutex(f_lock);
    if (changed) {
        if (*s) SDL_Log("%s", s);
        push(EV_STATUS);
    }
}

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do r = ioctl(fd, req, arg);
    while (r < 0 && errno == EINTR);
    return r;
}

static bool find_device(char *out, size_t n) {
    if (opt_device) {
        SDL_strlcpy(out, opt_device, n);
        return access(out, F_OK) == 0;
    }
    glob_t g;
    bool ok = false;
    if (glob("/dev/v4l/by-id/usb-MACROSILICON*-video-index0", 0, NULL, &g) == 0) {
        SDL_strlcpy(out, g.gl_pathv[0], n);
        ok = true;
    }
    globfree(&g);
    return ok;
}

// Streams until quit, mode change or error.
static void capture_session(const char *path, int mode, tjhandle tj) {
    char msg[160];
    void *mem[NBUF] = {0};
    size_t len[NBUF] = {0};
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        snprintf(msg, sizeof msg, "Can't open capture device: %s", strerror(errno));
        set_status(msg);
        return;
    }
    struct v4l2_format fmt = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    fmt.fmt.pix.width = MODES[mode].w;
    fmt.fmt.pix.height = MODES[mode].h;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    struct v4l2_streamparm parm = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = MODES[mode].fps;
    struct v4l2_requestbuffers req = {
        .count = NBUF, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0 || xioctl(fd, VIDIOC_S_PARM, &parm) < 0 ||
        xioctl(fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
        snprintf(msg, sizeof msg, errno == EBUSY
                 ? "Capture device is in use by another program (OBS? browser?)"
                 : "Can't configure capture device: %s", strerror(errno));
        set_status(msg);
        close(fd);
        return;
    }
    int count = SDL_min((int)req.count, NBUF);
    bool ok = true;
    for (int i = 0; i < count && ok; i++) {
        struct v4l2_buffer b = {
            .index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
        ok = xioctl(fd, VIDIOC_QUERYBUF, &b) == 0;
        if (!ok) break;
        void *p = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        ok = p != MAP_FAILED;
        if (!ok) break;
        mem[i] = p;
        len[i] = b.length;
        ok = xioctl(fd, VIDIOC_QBUF, &b) == 0;
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ok) ok = xioctl(fd, VIDIOC_STREAMON, &type) == 0;
    if (!ok) set_status("Can't start the capture stream, retrying...");

    double last_good = mono_ms();
    while (ok && !SDL_GetAtomicInt(&quit_flag) && SDL_GetAtomicInt(&mode_idx) == mode) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int pr = poll(&pfd, 1, 200);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
        if (mono_ms() - last_good > 1500) {
            set_status("No video signal - is the HDMI source on?");
            if (mono_ms() - last_good > 5000) break; // reopen; un-wedges the dongle
        }
        if (pr <= 0) continue;

        // Take everything waiting; keep only the newest usable frame.
        struct v4l2_buffer best = {0};
        bool have = false, dead = false;
        for (;;) {
            struct v4l2_buffer b = {
                .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
            if (xioctl(fd, VIDIOC_DQBUF, &b) < 0) {
                dead = errno != EAGAIN && errno != EIO;
                break;
            }
            if ((b.flags & V4L2_BUF_FLAG_ERROR) || b.bytesused < 1000) {
                SDL_AddAtomicInt(&n_bad, 1);
                xioctl(fd, VIDIOC_QBUF, &b);
                continue;
            }
            if (have) {
                SDL_AddAtomicInt(&n_dropped, 1);
                xioctl(fd, VIDIOC_QBUF, &best);
            }
            best = b;
            have = true;
        }
        if (dead) break;
        if (!have) continue;

        Frame *f = &frames[f_write];
        bool good = false;
        if (tj3DecompressHeader(tj, mem[best.index], best.bytesused) == 0) {
            int w = tj3Get(tj, TJPARAM_JPEGWIDTH), h = tj3Get(tj, TJPARAM_JPEGHEIGHT);
            if (w > 0 && h > 0 && w <= MAXW && h <= MAXH) {
                good = tj3Decompress8(tj, mem[best.index], best.bytesused, f->px, w * 4,
                                      TJPF_BGRX) == 0 ||
                       tj3GetErrorCode(tj) == TJERR_WARNING;
                f->w = w;
                f->h = h;
            }
        }
        f->t_cap = best.timestamp.tv_sec * 1e3 + best.timestamp.tv_usec / 1e3;
        f->t_done = mono_ms();
        if (xioctl(fd, VIDIOC_QBUF, &best) < 0) break;
        if (!good) {
            SDL_AddAtomicInt(&n_bad, 1);
            continue;
        }
        last_good = f->t_done;
        SDL_AddAtomicInt(&n_captured, 1);
        SDL_LockMutex(f_lock);
        int t = f_ready;
        f_ready = f_write;
        f_write = t;
        bool notify = !f_fresh;
        f_fresh = true;
        SDL_UnlockMutex(f_lock);
        set_status("");
        if (notify) push(EV_FRAME);
    }
    xioctl(fd, VIDIOC_STREAMOFF, &type);
    for (int i = 0; i < count; i++)
        if (mem[i]) munmap(mem[i], len[i]);
    close(fd);
}

static int SDLCALL capture_thread(void *arg) {
    (void)arg;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj) {
        set_status("libturbojpeg failed to initialise");
        return 1;
    }
    tj3Set(tj, TJPARAM_FASTUPSAMPLE, 1);
    tj3Set(tj, TJPARAM_FASTDCT, 1);
    while (!SDL_GetAtomicInt(&quit_flag)) {
        char path[512];
        int mode = SDL_GetAtomicInt(&mode_idx);
        if (find_device(path, sizeof path)) capture_session(path, mode, tj);
        else set_status("Capture dongle not found - plug it in");
        if (SDL_GetAtomicInt(&mode_idx) == mode)
            for (int i = 0; i < 5 && !SDL_GetAtomicInt(&quit_flag); i++) SDL_Delay(100);
    }
    tj3Destroy(tj);
    return 0;
}

// ---------------------------------------------------------------- audio
#define RATE 48000
#define FRAME_BYTES 4 // s16 stereo
#define TARGET_MS 30
#define MAX_MS 120

static SDL_AudioStream *a_out;
static float volume = 1.0f;
static bool muted = false;
static SDL_AtomicInt a_queue_ms10, a_ppm, n_underrun, n_overrun;
static double a_smooth; // audio thread only
static char audio_text[160] = ""; // shown on screen when there is no game audio

static double queued_ms(void) {
    return SDL_GetAudioStreamQueued(a_out) / (double)(RATE * FRAME_BYTES / 1000);
}

// Called with each block read from the dongle.
static void feed_audio(const void *data, int bytes) {
    static const Uint8 silence[RATE * FRAME_BYTES / 1000 * TARGET_MS];
    double q = queued_ms();
    if (q <= 0) {
        // Ran dry: rebuild the cushion so we don't crackle on every packet.
        SDL_PutAudioStreamData(a_out, silence, sizeof silence);
        SDL_AddAtomicInt(&n_underrun, 1);
        a_smooth = TARGET_MS;
    } else if (q > MAX_MS) {
        SDL_ClearAudioStream(a_out);
        SDL_PutAudioStreamData(a_out, silence, sizeof silence);
        SDL_AddAtomicInt(&n_overrun, 1);
        a_smooth = TARGET_MS;
    }
    SDL_PutAudioStreamData(a_out, data, bytes);
    // The dongle and the sound card run on different clocks. Nudge playback
    // speed (at most 0.4%, inaudible) to hold the queue at the target.
    a_smooth += (queued_ms() - a_smooth) * 0.02;
    double adj = SDL_clamp((a_smooth - TARGET_MS) * 0.0002, -0.004, 0.004);
    SDL_SetAudioStreamFrequencyRatio(a_out, (float)(1.0 + adj));
    SDL_SetAtomicInt(&a_queue_ms10, (int)(a_smooth * 10));
    SDL_SetAtomicInt(&a_ppm, (int)(adj * 1e6));
}

static void set_audio_status(const char *t) {
    SDL_LockMutex(f_lock);
    bool changed = strcmp(audio_text, t) != 0;
    SDL_strlcpy(audio_text, t, sizeof audio_text);
    SDL_UnlockMutex(f_lock);
    if (changed) {
        if (*t) SDL_Log("%s", t);
        push(EV_STATUS);
    }
}

// The dongle's ALSA card, found by MacroSilicon's USB vendor id.
static bool find_audio(char *out, size_t n) {
    if (opt_audio) return SDL_strlcpy(out, opt_audio, n) > 0;
    int card = -1;
    while (snd_card_next(&card) == 0 && card >= 0) {
        char path[64], id[16] = "";
        snprintf(path, sizeof path, "/proc/asound/card%d/usbid", card);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        bool ok = fgets(id, sizeof id, f) &&
                  (!strncmp(id, "534d:", 5) || !strncmp(id, "345f:", 5));
        fclose(f);
        if (ok) return snprintf(out, n, "hw:%d,0", card) > 0;
    }
    return false;
}

// Reads the dongle until quit or error. Opens the hardware directly, so it works
// with the device's profile set to Off in the desktop's audio settings.
static void audio_session(const char *dev) {
    char msg[160];
    snd_pcm_t *pcm;
    int err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
    if (err < 0) {
        if (err == -EBUSY)
            set_audio_status("No game audio: another program is using the dongle's audio");
        else {
            snprintf(msg, sizeof msg, "No game audio: can't open %s: %s", dev, snd_strerror(err));
            set_audio_status(msg);
        }
        return;
    }
    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);
    unsigned rate = RATE;
    snd_pcm_uframes_t period = 240, buffer = 4800; // 5 ms, 100 ms
    if ((err = snd_pcm_hw_params_any(pcm, hw)) < 0 ||
        (err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE)) < 0 ||
        (err = snd_pcm_hw_params_set_channels(pcm, hw, 2)) < 0 ||
        (err = snd_pcm_hw_params_set_rate(pcm, hw, rate, 0)) < 0 ||
        (err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL)) < 0 ||
        (err = snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer)) < 0 ||
        (err = snd_pcm_hw_params(pcm, hw)) < 0 || (err = snd_pcm_start(pcm)) < 0) {
        snprintf(msg, sizeof msg, "No game audio: can't set up %s: %s", dev, snd_strerror(err));
        set_audio_status(msg);
        snd_pcm_close(pcm);
        return;
    }
    SDL_Log("Audio from %s (direct), period %lu", dev, (unsigned long)period);

    Sint16 buf[480 * 2];
    double last = mono_ms();
    while (!SDL_GetAtomicInt(&quit_flag)) {
        int w = snd_pcm_wait(pcm, 200);
        snd_pcm_sframes_t n = w > 0 ? snd_pcm_readi(pcm, buf, SDL_arraysize(buf) / 2) : w;
        if (n == -EAGAIN) n = 0;
        if (n < 0) { // overrun or suspend: restart; unplugged: give up
            if (snd_pcm_recover(pcm, (int)n, 1) < 0 || snd_pcm_start(pcm) < 0) break;
            continue;
        }
        if (n > 0) {
            last = mono_ms();
            set_audio_status("");
            // The dongle sends right before left: swap each pair back.
            for (snd_pcm_sframes_t i = 0; i < n; i++) {
                Sint16 t = buf[2 * i];
                buf[2 * i] = buf[2 * i + 1];
                buf[2 * i + 1] = t;
            }
            feed_audio(buf, (int)n * FRAME_BYTES);
        } else if (mono_ms() - last > 2000) {
            set_audio_status("No game audio: the dongle stopped sending sound, retrying...");
            break;
        }
    }
    snd_pcm_close(pcm);
}

static int SDLCALL audio_thread(void *arg) {
    (void)arg;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
    while (!SDL_GetAtomicInt(&quit_flag)) {
        char dev[128];
        if (find_audio(dev, sizeof dev)) audio_session(dev);
        else set_audio_status("No game audio: dongle not found");
        for (int i = 0; i < 5 && !SDL_GetAtomicInt(&quit_flag); i++) SDL_Delay(100);
    }
    return 0;
}

static bool audio_init(void) {
    SDL_AudioSpec spec = {SDL_AUDIO_S16LE, 2, RATE};
    a_out = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!a_out) {
        SDL_Log("Audio playback: %s", SDL_GetError());
        return false;
    }
    SDL_ResumeAudioStreamDevice(a_out);
    return true;
}

// ---------------------------------------------------------------- UI
static SDL_Window *win;
static bool fullscreen = true, start_fullscreen = true, overlay = false, running = true;
static bool bar_windowed = true, bar_fullscreen = false; // Alt toggles the current one

static char toast[64];
static Uint64 toast_until;
static void show_toast(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_vsnprintf(toast, sizeof toast, fmt, ap);
    va_end(ap);
    toast_until = SDL_GetTicks() + 1500;
}
static bool bar_visible(void) { return fullscreen ? bar_fullscreen : bar_windowed; }

static char *settings_path_for(const char *app) {
    char *dir = SDL_GetPrefPath(NULL, app), *p = NULL;
    if (dir) SDL_asprintf(&p, "%ssettings.ini", dir);
    SDL_free(dir);
    return p;
}
static char *settings_path(void) { return settings_path_for("porthole"); }
static void settings_load(void) {
    char *p = settings_path(), line[128], name[32];
    FILE *f = p ? fopen(p, "r") : NULL;
    SDL_free(p);
    // Carry settings over from when this app was called HDMI View or Xbox View:
    // <data>/porthole/settings.ini -> <data>/<old name>/settings.ini.
    // Built by hand, because SDL_GetPrefPath would create the old folders.
    static const char *const old_names[] = {"hdmi-view", "xbox-view"};
    char *cur = settings_path(), *tail = cur ? strstr(cur, "/porthole/settings.ini") : NULL;
    for (size_t i = 0; tail && !f && i < SDL_arraysize(old_names); i++) {
        char *old = NULL;
        SDL_asprintf(&old, "%.*s/%s/settings.ini", (int)(tail - cur), cur, old_names[i]);
        f = old ? fopen(old, "r") : NULL;
        SDL_free(old);
    }
    SDL_free(cur);
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        int v;
        if (sscanf(line, "volume=%d", &v) == 1) volume = SDL_clamp(v, 0, 150) / 100.f;
        else if (sscanf(line, "start_fullscreen=%d", &v) == 1) start_fullscreen = v != 0;
        else if (sscanf(line, "statistics=%d", &v) == 1) overlay = v != 0;
        else if (sscanf(line, "bar_windowed=%d", &v) == 1) bar_windowed = v != 0;
        else if (sscanf(line, "bar_fullscreen=%d", &v) == 1) bar_fullscreen = v != 0;
        else if (sscanf(line, "mode=%31s", name) == 1)
            for (int k = 0; k < NMODES; k++)
                if (!strcmp(name, MODES[k].name)) SDL_SetAtomicInt(&mode_idx, k);
    }
    fclose(f);
}
static void settings_save(void) {
    char *p = settings_path();
    FILE *f = p ? fopen(p, "w") : NULL;
    if (!f) SDL_Log("Can't save settings to %s: %s", p ? p : "?", strerror(errno));
    SDL_free(p);
    if (!f) return;
    fprintf(f, "mode=%s\nvolume=%d\nstart_fullscreen=%d\nstatistics=%d\n"
               "bar_windowed=%d\nbar_fullscreen=%d\n",
            MODES[SDL_GetAtomicInt(&mode_idx)].name, (int)(volume * 100 + 0.5f),
            start_fullscreen, overlay, bar_windowed, bar_fullscreen);
    fclose(f);
}

bool menu_checked(MenuId id) {
    switch (id) {
    case M_FULLSCREEN: return fullscreen;
    case M_START_FULLSCREEN: return start_fullscreen;
    case M_STATS: return overlay;
    case M_BAR: return bar_visible();
    case M_720P60: return SDL_GetAtomicInt(&mode_idx) == 0;
    case M_1080P30: return SDL_GetAtomicInt(&mode_idx) == 1;
    case M_MUTE: return muted;
    default: return false;
    }
}
static void apply_gain(void) {
    if (a_out) SDL_SetAudioStreamGain(a_out, muted ? 0 : volume);
}
void menu_activate(MenuId id) {
    switch (id) {
    case M_FULLSCREEN: SDL_SetWindowFullscreen(win, !fullscreen); return;
    case M_QUIT: running = false; return;
    case M_MUTE:
        muted = !muted;
        apply_gain();
        show_toast(muted ? "Muted" : "Unmuted");
        return;
    case M_BAR:
        if (fullscreen) bar_fullscreen = !bar_fullscreen;
        else bar_windowed = !bar_windowed;
        menu_close();
        break;
    case M_START_FULLSCREEN: start_fullscreen = !start_fullscreen; break;
    case M_STATS: overlay = !overlay; break;
    case M_720P60: SDL_SetAtomicInt(&mode_idx, 0); show_toast("%s", MODES[0].name); break;
    case M_1080P30: SDL_SetAtomicInt(&mode_idx, 1); show_toast("%s", MODES[1].name); break;
    default: return;
    }
    settings_save();
}
float menu_slider_get(MenuId id) { return id == M_VOLUME ? volume : 0; }
void menu_slider_set(MenuId id, float v, bool done) {
    if (id != M_VOLUME) return;
    volume = v;
    muted = false;
    apply_gain();
    if (done) settings_save();
}

static void draw_text(SDL_Renderer *r, float x, float y, float scale, const char *s) {
    float w = SDL_strlen(s) * 8 * scale, h = 8 * scale;
    SDL_FRect bg = {x - 8, y - 6, w + 16, h + 12};
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 170);
    SDL_RenderFillRect(r, &bg);
    SDL_SetRenderDrawColor(r, 255, 255, 255, 255);
    SDL_SetRenderScale(r, scale, scale);
    SDL_RenderDebugText(r, x / scale, y / scale, s);
    SDL_SetRenderScale(r, 1, 1);
}

static void usage(void) {
    puts("porthole - low-latency viewer for a MacroSilicon HDMI capture dongle\n\n"
         "  --mode 720p60|1080p30   starting mode (default: last used, or 1080p30)\n"
         "  --windowed              start in a window\n"
         "  --fullscreen            start fullscreen\n"
         "  --device PATH           video device (default: auto-detect)\n"
         "  --audio DEVICE          ALSA device, e.g. hw:5,0 (default: auto-detect)\n"
         "  --stats                 print statistics every second\n"
         "  --seconds N             quit after N seconds (for testing)\n\n"
         "Keys: Alt  show/hide menu bar   F / F11 / double-click  fullscreen\n"
         "      Tab  switch 720p60/1080p30   M  mute   Up/Down  volume   I  statistics\n"
         "      Esc  leave fullscreen   Ctrl+Q  quit");
}

int main(int argc, char **argv) {
    Uint64 stop_at = 0;
    SDL_SetAppMetadata("Porthole", "1.0", "porthole");
    SDL_SetAtomicInt(&mode_idx, 1); // 1080p30 unless a saved setting says otherwise
    settings_load();
    fullscreen = start_fullscreen;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--windowed")) fullscreen = false;
        else if (!strcmp(a, "--fullscreen")) fullscreen = true;
        else if (!strcmp(a, "--stats")) opt_print = true;
        else if (!strcmp(a, "--device") && v) opt_device = v, i++;
        else if (!strcmp(a, "--audio") && v) opt_audio = v, i++;
        else if (!strcmp(a, "--seconds") && v) stop_at = SDL_max(1, atoi(v)) * 1000ull, i++;
        else if (!strcmp(a, "--mode") && v) {
            int m = -1;
            for (int k = 0; k < NMODES; k++)
                if (!strcmp(v, MODES[k].name)) m = k;
            if (m < 0) return usage(), 2;
            SDL_SetAtomicInt(&mode_idx, m);
            i++;
        } else {
            usage();
            return strcmp(a, "--help") ? 2 : 0;
        }
    }

    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_NAME, "Porthole");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "Game");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO)) {
        SDL_Log("SDL: %s", SDL_GetError());
        return 1;
    }
    // Controller input doesn't reach the PC, so the desktop would think we're idle.
    SDL_DisableScreenSaver();
    EV_FRAME = SDL_RegisterEvents(2);
    EV_STATUS = EV_FRAME + 1;
    f_lock = SDL_CreateMutex();
    for (int i = 0; i < 3; i++) frames[i].px = SDL_calloc(1, MAXW * MAXH * 4);

    SDL_Renderer *ren;
    if (!SDL_CreateWindowAndRenderer("Porthole", 1280, 720 + (bar_windowed ? MENU_BAR_H : 0),
            SDL_WINDOW_RESIZABLE | (fullscreen ? SDL_WINDOW_FULLSCREEN : 0), &win, &ren)) {
        SDL_Log("Window: %s", SDL_GetError());
        return 1;
    }
    SDL_SetRenderVSync(ren, 1);
    SDL_SetWindowMinimumSize(win, 320, 180);
    menu_init(ren);
    SDL_Thread *ath = NULL;
    if (audio_init()) {
        apply_gain();
        ath = SDL_CreateThread(audio_thread, "audio", NULL);
    } else set_audio_status("No game audio: can't open the speakers");
    SDL_Thread *th = SDL_CreateThread(capture_thread, "capture", NULL);

    SDL_Texture *tex = NULL;
    int tw = 0, thh = 0;
    Uint64 last_stat = SDL_GetTicks(), mouse_at = SDL_GetTicks();
    bool cursor = true;
    Uint64 alt_at = 0; // when a lone Alt press began; 0 = none
    int shown = 0, cap_prev = 0;
    double lat_sum = 0, dec_sum = 0, lat_max = 0;
    char stat_line[200] = "";

    while (running) {
        SDL_Event e;
        bool redraw = false, ui_dirty = false;
        int ww = 0;
        SDL_GetRenderOutputSize(ren, &ww, NULL);
        if (SDL_WaitEventTimeout(&e, 100)) do {
            if (e.type == EV_FRAME || e.type == EV_STATUS) {
                redraw |= e.type == EV_STATUS;
                continue;
            }
            SDL_ConvertEventToRenderCoordinates(ren, &e);
            if (e.type == SDL_EVENT_MOUSE_MOTION) {
                mouse_at = SDL_GetTicks();
                ui_dirty = true;
                if (!cursor) SDL_ShowCursor(), cursor = true;
            }
            if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_WHEEL ||
                e.type == SDL_EVENT_WINDOW_FOCUS_LOST)
                alt_at = 0;
            if (menu_event(&e, bar_visible(), ww)) {
                ui_dirty = true;
                redraw |= e.type != SDL_EVENT_MOUSE_MOTION;
                continue;
            }
            switch (e.type) {
            case SDL_EVENT_QUIT: running = false; break;
            case SDL_EVENT_WINDOW_EXPOSED:
            case SDL_EVENT_WINDOW_RESIZED: redraw = true; break;
            case SDL_EVENT_WINDOW_ENTER_FULLSCREEN: fullscreen = true; break;
            case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: fullscreen = false; break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                if (e.button.button == SDL_BUTTON_LEFT && e.button.clicks == 2)
                    SDL_SetWindowFullscreen(win, !fullscreen);
                break;
            case SDL_EVENT_KEY_DOWN:
                if (e.key.key == SDLK_LALT || e.key.key == SDLK_RALT) {
                    if (!e.key.repeat)
                        alt_at = e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_SHIFT | SDL_KMOD_GUI)
                                     ? 0 : SDL_GetTicks();
                    break;
                }
                alt_at = 0; // Alt is being used as part of a combination
                if (e.key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI)) break;
                if (e.key.repeat && e.key.key != SDLK_UP && e.key.key != SDLK_DOWN) break;
                redraw = true;
                switch (e.key.key) {
                case SDLK_ESCAPE:
                    if (menu_is_open()) menu_close();
                    else if (fullscreen) SDL_SetWindowFullscreen(win, false);
                    break;
                case SDLK_F: case SDLK_F11: menu_activate(M_FULLSCREEN); break;
                case SDLK_Q: if (e.key.mod & SDL_KMOD_CTRL) menu_activate(M_QUIT); break;
                case SDLK_I: menu_activate(M_STATS); break;
                case SDLK_M: menu_activate(M_MUTE); break;
                case SDLK_TAB:
                    menu_activate(menu_checked(M_720P60) ? M_1080P30 : M_720P60);
                    break;
                case SDLK_UP: case SDLK_DOWN:
                    menu_slider_set(M_VOLUME, SDL_clamp(volume +
                        (e.key.key == SDLK_UP ? 0.05f : -0.05f), 0.f, 1.5f), true);
                    show_toast("Volume %d%%", (int)(volume * 100 + 0.5f));
                    break;
                default: break;
                }
                break;
            case SDL_EVENT_KEY_UP:
                // Toggle on a quick Alt tap only. SDL also reports Alt "released" when
                // Alt+Tab takes focus away, hence the focus check.
                if (e.key.key != SDLK_LALT && e.key.key != SDLK_RALT) break;
                if (alt_at && SDL_GetTicks() - alt_at < 600 && SDL_GetKeyboardFocus() == win)
                    menu_activate(M_BAR), redraw = true;
                alt_at = 0;
                break;
            default: break;
            }
        } while (SDL_PollEvent(&e));

        Uint64 now = SDL_GetTicks();
        if (stop_at && now > stop_at) running = false;
        bool idle = now - mouse_at > 2000 && !menu_is_open();
        if (cursor && idle) SDL_HideCursor(), cursor = false;

        bool got = false;
        SDL_LockMutex(f_lock);
        if (f_fresh) {
            int t = f_show;
            f_show = f_ready;
            f_ready = t;
            f_fresh = false;
            got = true;
        }
        char status[sizeof status_text];
        SDL_strlcpy(status, status_text, sizeof status);
        char audio_note[sizeof audio_text];
        SDL_strlcpy(audio_note, audio_text, sizeof audio_note);
        SDL_UnlockMutex(f_lock);

        Frame *f = &frames[f_show];
        if (got) {
            if (!tex || tw != f->w || thh != f->h) {
                SDL_DestroyTexture(tex);
                tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_XRGB8888,
                                        SDL_TEXTUREACCESS_STREAMING, f->w, f->h);
                SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
                tw = f->w;
                thh = f->h;
            }
            SDL_UpdateTexture(tex, NULL, f->px, f->w * 4);
        }
        if (toast[0] && now > toast_until) toast[0] = 0, redraw = true;
        // With live video the next frame repaints the menu anyway; don't add extra presents.
        if (ui_dirty && (*status || !tex)) redraw = true;

        if (got || redraw) {
            int ow, oh;
            SDL_GetRenderOutputSize(ren, &ow, &oh);
            SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
            SDL_RenderClear(ren);
            if (tex && !*status) {
                float top = fullscreen || !bar_windowed ? 0 : MENU_BAR_H, vh = SDL_max(1.f, oh - top);
                float k = SDL_min((float)ow / tw, vh / thh);
                SDL_FRect d = {(ow - tw * k) / 2, top + (vh - thh * k) / 2, tw * k, thh * k};
                SDL_RenderTexture(ren, tex, NULL, &d);
            }
            if (*status)
                draw_text(ren, (ow - SDL_strlen(status) * 16.f) / 2, oh / 2.f, 2, status);
            bool bar_shown = bar_visible();
            if (toast[0])
                draw_text(ren, (ow - SDL_strlen(toast) * 16.f) / 2, oh - 110, 2, toast);
            if (*audio_note && !*status)
                draw_text(ren, 24, (bar_shown ? MENU_BAR_H : 0) + 16, 1.5f, audio_note);
            if (overlay && *stat_line) {
                char l1[sizeof stat_line];
                SDL_strlcpy(l1, stat_line, sizeof l1);
                char *l2 = strstr(l1, " | bad");
                if (l2) *l2 = 0, l2 += 3;
                draw_text(ren, 24, oh - 66, 1.5f, l1);
                if (l2) draw_text(ren, 24, oh - 38, 1.5f, l2);
            }
            if (bar_shown) menu_draw(ren, ow);
            SDL_RenderPresent(ren);
            if (got) {
                double l = mono_ms() - f->t_cap;
                lat_sum += l;
                lat_max = SDL_max(lat_max, l);
                dec_sum += f->t_done - f->t_cap;
                shown++;
            }
        }

        if (now - last_stat >= 1000) {
            int cap = SDL_GetAtomicInt(&n_captured);
            double s = (now - last_stat) / 1000.0;
            SDL_snprintf(stat_line, sizeof stat_line,
                "%dx%d in %.1f shown %.1f fps | latency %.1f ms (max %.1f, to decoded %.1f) | "
                "bad %d drop %d | audio %.1f ms %+d ppm under %d over %d",
                tw, thh, (cap - cap_prev) / s, shown / s, shown ? lat_sum / shown : 0, lat_max,
                shown ? dec_sum / shown : 0, SDL_GetAtomicInt(&n_bad),
                SDL_GetAtomicInt(&n_dropped), SDL_GetAtomicInt(&a_queue_ms10) / 10.0,
                SDL_GetAtomicInt(&a_ppm), SDL_GetAtomicInt(&n_underrun),
                SDL_GetAtomicInt(&n_overrun));
            if (opt_print) puts(stat_line), fflush(stdout);
            cap_prev = cap;
            shown = 0;
            lat_sum = dec_sum = lat_max = 0;
            last_stat = now;
        }
    }

    SDL_SetAtomicInt(&quit_flag, 1);
    SDL_WaitThread(th, NULL);
    SDL_WaitThread(ath, NULL);
    SDL_DestroyAudioStream(a_out);
    menu_shutdown();
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
