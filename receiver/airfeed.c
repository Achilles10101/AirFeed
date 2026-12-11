// AirFeed receiver. Listens for the camera's SRT stream, decodes it and shows it full
// screen on the display that feeds the ATEM.
//
// The part no off-the-shelf player has is the safety gate: a frame is shown only if every
// packet of it arrived and it decoded without complaint. After any damage nothing new is
// shown until the next keyframe. Meanwhile the last good frame is held for -hold ms, then
// the screen goes black.
//
// usage: airfeed [-port 9000] [-latency 0] [-reorder 60] [-maxlate 150] [-early 1] [-hold 500]
//                [-display N] [-hz N] [-latch 1] [-dump file.ts] [-md5]
//   -latency  0 = SRT's buffer switched off on this side, whatever the camera asks for;
//             lost packets are waited for in the receiver's own reorder window instead.
//             N > 0 = SRT's own buffer of N ms (the camera may ask for more; the larger wins)
//   -reorder  with -latency 0: how long to wait for a resent packet before giving up, in ms
//   -maxlate  a frame this many ms behind live that arrives in a catch-up burst is not shown
//   -early    1 = finish a frame when its last packet arrives, 0 = when the next frame starts
//   -hold     how long the last good frame stays on screen before black, in ms
//   -display  1 = first display, 2 = second, ...; 0 = a window.
//             Default: the second display if there is one, otherwise a window.
//   -hz       exclusive full screen at this refresh rate; 0 = leave the display mode alone
//   -latch    1 = pick up the newest frame as late as possible before each refresh
//   -dump     write the stream exactly as received to this file
//   -md5      no window; print "pts md5 time" for every frame that would be shown, time
//             being the wall clock in microseconds (see test.sh)
// Q or closing the window quits.

#include <srt/srt.h> // first: on Windows it has to pull in winsock2.h before anything else
#ifdef _WIN32
#define COBJMACROS
#include <windows.h> // SetPriorityClass
#include <dxgi.h>    // IDXGIOutput_WaitForVBlank
#else
#include <arpa/inet.h>
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <libavcodec/avcodec.h>
#include <libavutil/md5.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>

#define TS 188

static int port = 9000, latency_ms = 120, hold_ms = 500, display = -1, md5_mode;
static int reorder_ms = 60, maxlate_ms = 150, early = 1, hz, latch = 1;
static const char *dump_path;

// When a frame passed each stage, in SDL_GetTicksNS() time. Filled by the receive thread,
// carried through the mailbox, read by the display loop for the status line.
typedef struct {
    Uint64 first;    // its first packet came out of SRT
    Uint64 complete; // its last packet did
    Uint64 decoded;  // the decoder returned it
} Stamp;

// Receive thread only.
static SRTSOCKET conn = SRT_INVALID_SOCK;
static int pmt_pid, vpid, last_cc;
static enum AVCodecID codec;
static uint8_t *au;       // the frame being assembled from TS packets
static int au_len, au_cap;
static int au_ok;         // 0 while the frame being assembled is known to be broken
static int64_t au_pts;
static AVCodecContext *dec;
static AVPacket *pkt;
static AVFrame *frame;

static int synced;        // gate open: frames are being let through

// Written by the receive thread, read by the main thread for the status line.
static int n_passed, n_withheld, n_losses;

// Mailbox between the threads. It holds one frame, the newest. Frames are never queued,
// so a burst of late frames after a WiFi outage cannot add delay.
static SDL_Mutex *lock;
static AVFrame *latest;
static Stamp latest_t;
static int fresh;

static void logf_(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

// ---- safety gate -------------------------------------------------------------------

// Close the gate: show nothing more until the next keyframe.
static void desync(void) {
    if (synced && dec) avcodec_flush_buffers(dec);
    synced = 0;
}

// Data went missing: the frame being assembled is broken, and so is everything that
// depends on it.
static void lose(void) {
    if (au_ok || synced) n_losses++;
    au_ok = 0;
    last_cc = -1;
    desync();
}

// True if the frame can be decoded with no earlier frame: H.264 IDR or HEVC IRAP.
// ponytail: a stream that never sends these (intra refresh only) stays black after the
// first loss. Add recovery point handling if a camera app turns out to work that way.
static int is_keyframe(void) {
    for (int i = 0; i + 3 < au_len; i++) {
        if (au[i] || au[i + 1] || au[i + 2] != 1) continue;
        int h264 = au[i + 3] & 0x1f, hevc = (au[i + 3] >> 1) & 0x3f;
        if (codec == AV_CODEC_ID_H264 ? h264 == 5 : hevc >= 16 && hevc <= 21) return 1;
    }
    return 0;
}

static void print_md5(const AVFrame *f) {
    struct AVMD5 *m = av_md5_alloc();
    uint8_t d[16];
    av_md5_init(m);
    for (int p = 0; p < 3; p++) {
        int w = p ? (f->width + 1) / 2 : f->width, h = p ? (f->height + 1) / 2 : f->height;
        for (int y = 0; y < h; y++) av_md5_update(m, f->data[p] + y * f->linesize[p], w);
    }
    av_md5_final(m, d);
    av_free(m);
    printf("%lld ", (long long)f->pts);
    for (int i = 0; i < 16; i++) printf("%02x", d[i]);
    printf(" %lld\n", (long long)av_gettime());
}

static void show(AVFrame *f, Stamp t) {
    // ponytail: 8 bit 4:2:0 only. 10 bit HEVC needs a conversion step (libswscale).
    if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) {
        static int warned;
        if (!warned++) logf_("cannot show pixel format %s", av_get_pix_fmt_name(f->format));
        return;
    }
    n_passed++;
    if (md5_mode) {
        print_md5(f);
        return;
    }
    SDL_LockMutex(lock);
    av_frame_unref(latest);
    av_frame_move_ref(latest, f);
    latest_t = t;
    fresh = 1;
    SDL_UnlockMutex(lock);
}

// A whole frame has been assembled. Let it through only if the gate allows.
static void flush_au(void) {
    if (!au_len) return;
    if (au_ok && !synced && is_keyframe()) synced = 1;
    if (!au_ok || !synced) {
        n_withheld++;
        return;
    }
    if (!dec || dec->codec_id != codec) {
        avcodec_free_context(&dec);
        dec = avcodec_alloc_context3(avcodec_find_decoder(codec));
        // Slice threads add no delay. Frame threads would add one frame per thread.
        // ponytail: software decoding. Use D3D11VA if a laptop cannot keep up.
        dec->thread_type = FF_THREAD_SLICE;
        dec->thread_count = 0;
        if (avcodec_open2(dec, NULL, NULL) < 0) {
            logf_("cannot open a decoder for %s", avcodec_get_name(codec));
            avcodec_free_context(&dec);
            synced = 0;
            return;
        }
        logf_("video: %s", avcodec_get_name(codec));
    }
    memset(au + au_len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    pkt->data = au;
    pkt->size = au_len;
    pkt->pts = au_pts;
    int r = avcodec_send_packet(dec, pkt);
    while (r >= 0 && (r = avcodec_receive_frame(dec, frame)) >= 0) {
        // Third line of defence: the decoder itself reports damage.
        if ((frame->flags & AV_FRAME_FLAG_CORRUPT) || frame->decode_error_flags) {
            r = AVERROR_INVALIDDATA;
            break;
        }
        show(frame, (Stamp){0}); // the receive side fills the stamp in
        av_frame_unref(frame);
    }
    if (r < 0 && r != AVERROR(EAGAIN)) desync();
}

// ---- MPEG-TS -----------------------------------------------------------------------

// Program tables: find the video stream and its codec.
// ponytail: tables longer than one TS packet are ignored (many streams in one program).
static void psi(int pid, const uint8_t *d, int n) {
    if (n < 1 || n < 1 + d[0] + 12) return;
    const uint8_t *s = d + 1 + d[0];
    int end = 3 + (((s[1] & 0x0f) << 8) | s[2]) - 4; // without the CRC
    if (end > n - 1 - d[0]) return;
    if (pid == 0 && s[0] == 0x00) {
        for (int i = 8; i + 4 <= end; i += 4)
            if (s[i] << 8 | s[i + 1]) pmt_pid = ((s[i + 2] & 0x1f) << 8) | s[i + 3];
    } else if (pid == pmt_pid && s[0] == 0x02) {
        int i = 12 + (((s[10] & 0x0f) << 8) | s[11]);
        for (; i + 5 <= end; i += 5 + (((s[i + 3] & 0x0f) << 8) | s[i + 4])) {
            if (s[i] != 0x1b && s[i] != 0x24) continue;
            vpid = ((s[i + 1] & 0x1f) << 8) | s[i + 2];
            codec = s[i] == 0x1b ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC;
            return;
        }
    }
}

static void ts_packet(const uint8_t *p) {
    int pid = ((p[1] & 0x1f) << 8) | p[2], start = p[1] & 0x40, afc = (p[3] >> 4) & 3;
    int off = 4 + ((afc & 2) ? 1 + p[4] : 0);
    if (!(afc & 1) || off >= TS) return; // no payload
    const uint8_t *d = p + off;
    int n = TS - off;

    if (pid == 0 || pid == pmt_pid) {
        if (start) psi(pid, d, n);
        return;
    }
    if (pid != vpid) return;

    // Second line of defence: the TS continuity counter catches loss that happened
    // before SRT, inside the camera app.
    int cc = p[3] & 15;
    if (last_cc >= 0 && cc != ((last_cc + 1) & 15)) lose();
    last_cc = cc;

    if (start) {
        // A frame is complete only when the next one starts, which costs one frame of
        // delay. ponytail: finish early when the camera sends a PES length (frames
        // under 64 KB), if the measured latency needs it.
        flush_au();
        au_len = 0;
        au_ok = n >= 9 && d[0] == 0 && d[1] == 0 && d[2] == 1 && 9 + d[8] <= n;
        if (!au_ok) return;
        au_pts = AV_NOPTS_VALUE;
        if ((d[7] & 0x80) && d[8] >= 5)
            au_pts = (int64_t)(d[9] & 0x0e) << 29 | d[10] << 22 | (d[11] & 0xfe) << 14 | d[12] << 7 | d[13] >> 1;
        n -= 9 + d[8];
        d += 9 + d[8];
    }
    if (!au_ok) return;
    if (au_len + n + AV_INPUT_BUFFER_PADDING_SIZE > au_cap) {
        au_cap = 2 * au_cap + (1 << 20);
        au = av_realloc(au, au_cap);
    }
    memcpy(au + au_len, d, n);
    au_len += n;
}

// ---- SRT ---------------------------------------------------------------------------

// One camera connection, from connect to disconnect.
static void stream(void) {
    char msg[1500];
    int32_t next_seq = -1;
    int warned = 0;

    pmt_pid = vpid = last_cc = -1;
    au_len = au_ok = synced = 0;
    for (;;) {
        SRT_MSGCTRL mc = srt_msgctrl_default;
        int n = srt_recvmsg2(conn, msg, sizeof msg, &mc);
        if (n == SRT_ERROR) break;
        // First line of defence: SRT numbers every packet. A jump in the numbers means
        // a packet was lost for good (SRT gave up on getting it resent in time).
        if (next_seq >= 0 && mc.pktseq != next_seq) lose();
        next_seq = (mc.pktseq + 1) & 0x7fffffff; // the numbers wrap at 31 bits
        // ponytail: assumes every SRT packet holds whole TS packets. A camera app that
        // splits them differently gets a black screen and this message.
        if (n % TS || msg[0] != 0x47) {
            if (!warned++) logf_("stream is not MPEG-TS in whole packets, cannot show it");
            lose();
            continue;
        }
        for (int i = 0; i < n; i += TS) ts_packet((const uint8_t *)msg + i);
    }
    desync();
}

static int receive(void *arg) {
    SRTSOCKET listener = srt_create_socket();
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = INADDR_ANY;
    srt_setsockflag(listener, SRTO_RCVLATENCY, &latency_ms, sizeof latency_ms);
    if (srt_bind(listener, (struct sockaddr *)&sa, sizeof sa) == SRT_ERROR || srt_listen(listener, 1) == SRT_ERROR) {
        logf_("cannot listen on UDP port %d: %s", port, srt_getlasterror_str());
        exit(1);
    }
    pkt = av_packet_alloc();
    frame = av_frame_alloc();
    for (;;) {
        logf_("waiting for the camera on UDP port %d", port);
        SRTSOCKET s = srt_accept(listener, NULL, NULL);
        if (s == SRT_INVALID_SOCK) continue;
        int ms = 0, len = sizeof ms;
        srt_getsockflag(s, SRTO_RCVLATENCY, &ms, &len);
        logf_("camera connected, SRT buffer %d ms", ms);
        conn = s;
        stream();
        conn = SRT_INVALID_SOCK;
        srt_close(s);
        logf_("camera disconnected: %d frames passed, %d withheld, %d losses", n_passed, n_withheld, n_losses);
        if (md5_mode) {
            srt_close(listener);
            return 0;
        }
    }
}

// Receive side of the once-a-second status line. Owned by the receive code.
static void rx_status(char *buf, size_t n) {
    snprintf(buf, n, "passed %d, withheld %d, losses %d", n_passed, n_withheld, n_losses);
}

// ---- display -----------------------------------------------------------------------
//
// The loop presents once per refresh. With -latch 1 it sleeps after each present until
// shortly before the next refresh and only then takes the newest frame, so a frame waits
// for the screen for about the margin instead of one to two refreshes. The first second
// (and again after trouble) presents back to back as with -latch 0, to measure the
// refresh period and whether present waits for vsync. After that the next refresh comes
// from, in order: the vblank thread (Windows), a present that waited for vsync, or the
// loop's own clock. The margin covers upload and render time and grows when a present
// misses its refresh. If presents keep missing at the largest margin, latching is turned
// off and the loop runs as with -latch 0.
//
// Read from SDL 3.2 (src/render/direct3d11/SDL_render_d3d11.c), not measured: SDL already
// sets the DXGI maximum frame latency to 1, uses a flip model swap chain with two buffers
// and presents with sync interval 1. Back to back, present then waits while one frame is
// queued, so a frame taken right after present returns goes up two refreshes later. Its
// exclusive full screen is a display mode change (ChangeDisplaySettingsEx), not DXGI's
// exclusive mode.

// Average and worst case of one stage over the last second.
typedef struct {
    double sum, max;
    int n;
} Acc;

static void acc_add(Acc *a, Uint64 ns) {
    double ms = ns / 1e6;
    a->sum += ms;
    if (ms > a->max) a->max = ms;
    a->n++;
}

static const char *acc_str(char *buf, size_t n, const Acc *a) {
    if (!a->n) snprintf(buf, n, "n/a");
    else snprintf(buf, n, "%.1f/%.1f", a->sum / a->n, a->max);
    return buf;
}

// Time between refreshes from the display mode, 0 if the display does not say.
static Uint64 mode_period(SDL_Window *win) {
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
    if (m && m->refresh_rate_numerator > 0 && m->refresh_rate_denominator > 0)
        return SDL_NS_PER_SECOND * (Uint64)m->refresh_rate_denominator / (Uint64)m->refresh_rate_numerator;
    if (m && m->refresh_rate > 0) return (Uint64)(SDL_NS_PER_SECOND / m->refresh_rate);
    return 0;
}

static void log_mode(SDL_Window *win, const char *how) {
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
    if (!m) logf_("display mode: unknown (%s)", how);
    else if (m->refresh_rate > 0) logf_("display mode: %d x %d at %.3f Hz (%s)", m->w, m->h, m->refresh_rate, how);
    else logf_("display mode: %d x %d, refresh rate unknown (%s)", m->w, m->h, how);
}

// -hz: switch the display to a mode with that refresh rate, 1920 x 1080 or else the
// display's own size. Returns 0 and leaves the mode alone if there is none.
// ponytail: whole numbers only, so 23.976 and 24 Hz cannot be told apart if a display
// offers both; the closest to the whole number wins.
static int set_hz(SDL_Window *win, SDL_DisplayID id) {
    const SDL_DisplayMode *desk = SDL_GetDesktopDisplayMode(id);
    int sizes[2][2] = {{1920, 1080}, {desk ? desk->w : 1920, desk ? desk->h : 1080}};
    for (int k = 0; k < 2; k++) {
        SDL_DisplayMode m;
        if (!SDL_GetClosestFullscreenDisplayMode(id, sizes[k][0], sizes[k][1], (float)hz, false, &m)) continue;
        if (m.w != sizes[k][0] || m.h != sizes[k][1] || SDL_fabsf(m.refresh_rate - hz) > 0.6f) continue;
        if (!SDL_SetWindowFullscreenMode(win, &m) || !SDL_SetWindowFullscreen(win, true)) {
            logf_("cannot switch to %d x %d at %.3f Hz: %s", m.w, m.h, m.refresh_rate, SDL_GetError());
            SDL_SetWindowFullscreenMode(win, NULL);
            return 0;
        }
        SDL_SyncWindow(win);
        return 1;
    }
    int n = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(id, &n);
    logf_("no %d Hz mode on this display, keeping its mode. It offers:%s", hz, n ? "" : " no list");
    for (int i = 0; i < n; i++) logf_("  %d x %d at %.3f Hz", modes[i]->w, modes[i]->h, modes[i]->refresh_rate);
    SDL_free(modes);
    return 0;
}

static Uint64 median(Uint64 *v, int n) {
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j - 1] > v[j]; j--) {
            Uint64 t = v[j];
            v[j] = v[j - 1];
            v[j - 1] = t;
        }
    return n ? v[n / 2] : 0;
}

#ifdef _WIN32
// Windows: a thread that wakes on every vblank of the output the window is on. With SDL's
// frame latency of 1 and late latching nothing is queued when present is called, so
// present probably returns at once and says nothing about where the refresh is (read from
// DXGI's queueing rules, not measured). The loop never waits on this thread: if it stalls
// its time goes stale and the loop falls back to present and its own clock.
static SDL_Mutex *vbl_lock;
static Uint64 vbl_t; // when the last vblank was seen, 0 = never

static int vblank_thread(void *arg) {
    IDXGIOutput *out = arg;
    Uint64 prev = 0;
    int fast = 0;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_TIME_CRITICAL);
    for (;;) {
        HRESULT hr = IDXGIOutput_WaitForVBlank(out);
        Uint64 t = SDL_GetTicksNS();
        if (FAILED(hr)) {
            logf_("vblank: WaitForVBlank failed (0x%08lx), timing by present and the clock", (unsigned long)hr);
            break;
        }
        // Over 500 vblanks a second means it does not wait, and this loop would spin.
        fast = t - prev < 2000000 ? fast + 1 : 0;
        if (fast > 10) {
            logf_("vblank: WaitForVBlank does not wait, timing by present and the clock");
            break;
        }
        prev = t;
        SDL_LockMutex(vbl_lock);
        vbl_t = t;
        SDL_UnlockMutex(vbl_lock);
    }
    SDL_LockMutex(vbl_lock);
    vbl_t = 0;
    SDL_UnlockMutex(vbl_lock);
    IDXGIOutput_Release(out);
    return 0;
}

// ponytail: the output is found once; moving the window to another display later keeps
// following the first one's vblank (only the latch timing suffers, not the picture).
static void vblank_start(SDL_Renderer *ren) {
    IDXGISwapChain *sc = SDL_GetPointerProperty(SDL_GetRendererProperties(ren), SDL_PROP_RENDERER_D3D11_SWAPCHAIN_POINTER, NULL);
    IDXGIOutput *out = NULL;
    if (!sc) return; // not the D3D11 renderer
    HRESULT hr = IDXGISwapChain_GetContainingOutput(sc, &out);
    if (FAILED(hr)) {
        logf_("vblank: no output found for the window (0x%08lx), timing by present and the clock", (unsigned long)hr);
        return;
    }
    vbl_lock = SDL_CreateMutex();
    if (!SDL_CreateThread(vblank_thread, "vblank", out)) IDXGIOutput_Release(out);
    else logf_("vblank: following the output's refresh");
}
#endif

// When the last vblank was seen, 0 if not known.
static Uint64 last_vblank(void) {
    Uint64 t = 0;
#ifdef _WIN32
    if (vbl_lock) {
        SDL_LockMutex(vbl_lock);
        t = vbl_t;
        SDL_UnlockMutex(vbl_lock);
    }
#endif
    return t;
}

// OBS may share the laptop: ask Windows to run this process and the display loop first.
static void raise_priority(void) {
#ifdef _WIN32
    if (!SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS))
        logf_("could not raise the process priority (error %lu)", (unsigned long)GetLastError());
#endif
    if (!SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH))
        logf_("could not raise the display thread priority: %s", SDL_GetError());
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        static const struct { const char *name; int *v; } opts[] = {
            {"-port", &port}, {"-latency", &latency_ms}, {"-reorder", &reorder_ms}, {"-maxlate", &maxlate_ms},
            {"-early", &early}, {"-hold", &hold_ms}, {"-display", &display}, {"-hz", &hz}, {"-latch", &latch}};
        int *v = NULL;
        for (size_t k = 0; k < sizeof opts / sizeof *opts; k++)
            if (!strcmp(argv[i], opts[k].name)) v = opts[k].v;
        if (v && i + 1 < argc) *v = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-dump") && i + 1 < argc) dump_path = argv[++i];
        else if (!strcmp(argv[i], "-md5")) md5_mode = 1;
        else {
            logf_("usage: airfeed [-port 9000] [-latency 0] [-reorder 60] [-maxlate 150] [-early 1] [-hold 500]"
                  " [-display N] [-hz N] [-latch 1] [-dump file.ts] [-md5]");
            return 2;
        }
    }
    srt_startup();
    if (md5_mode) return receive(NULL);

    // SDL minimises an exclusive full screen window when it loses focus unless told not
    // to (SDL_video.c, SDL_ShouldMinimizeOnFocusLoss; the header's "default 0" is wrong for
    // exclusive mode). A click on the laptop's own screen must not take the output away.
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        logf_("SDL: %s", SDL_GetError());
        return 1;
    }
    int n_displays = 0;
    SDL_DisplayID *ids = SDL_GetDisplays(&n_displays);
    for (int i = 0; i < n_displays; i++) {
        SDL_Rect r = {0};
        SDL_GetDisplayBounds(ids[i], &r);
        logf_("display %d: %s, %d x %d", i + 1, SDL_GetDisplayName(ids[i]), r.w, r.h);
    }
    if (display < 0) display = n_displays > 1 ? 2 : 0;
    if (display > n_displays) {
        logf_("there is no display %d, only %d", display, n_displays);
        return 1;
    }
    SDL_PropertiesID wp = SDL_CreateProperties();
    SDL_SetStringProperty(wp, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "AirFeed");
    SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, 1280);
    SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, 720);
    SDL_SetBooleanProperty(wp, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    if (display) {
        SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(ids[display - 1]));
        SDL_SetNumberProperty(wp, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(ids[display - 1]));
        SDL_SetBooleanProperty(wp, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);
    }
    SDL_Window *win = SDL_CreateWindowWithProperties(wp);
    SDL_Renderer *ren = win ? SDL_CreateRenderer(win, NULL) : NULL;
    if (!ren) {
        logf_("SDL: %s", SDL_GetError());
        return 1;
    }
    // Vsync: without it the ATEM would see torn frames.
    int vsync = SDL_SetRenderVSync(ren, 1);
    if (display) SDL_HideCursor();
    SDL_DisableScreenSaver(); // also keeps the display from sleeping
    SDL_RaiseWindow(win);
    if (display) logf_("output: full screen on display %d, renderer %s%s", display, SDL_GetRendererName(ren), vsync ? "" : ", NO VSYNC");
    else logf_("output: a window on this screen, renderer %s%s", SDL_GetRendererName(ren), vsync ? "" : ", NO VSYNC");
    int exclusive = 0;
    if (hz && !display) logf_("-hz needs a display, ignored for a window");
    else if (hz) exclusive = set_hz(win, ids[display - 1]);
    log_mode(win, exclusive ? "exclusive full screen" : display ? "the display's own mode" : "window");
    SDL_free(ids);

    // The refresh period: measured in the first second (see cal below), the display mode's
    // rate until then and if presents turn out not to wait for vsync.
    Uint64 per_mode = mode_period(win), per = per_mode ? SDL_min(SDL_max(per_mode, 4000000), 51000000) : SDL_NS_PER_SECOND / 60;
    char mode_str[32] = "nothing";
    if (per_mode) snprintf(mode_str, sizeof mode_str, "%.2f ms", per_mode / 1e6);
#ifdef _WIN32
    if (latch) vblank_start(ren);
#endif
    raise_priority();

    lock = SDL_CreateMutex();
    latest = av_frame_alloc();
    AVFrame *f = av_frame_alloc();
    Stamp ft = {0};
    SDL_CreateThread(receive, "receive", NULL);

    SDL_Texture *tex = NULL;
    int tw = 0, th = 0, shown = 0;
    SDL_Colorspace tcs = 0;
    Uint64 last_frame = 0, last_stats = SDL_GetTicks();

    int latch_on = latch;
    int cal = 1;                // this second presents back to back to measure the refresh
    int quiet = 0;              // seconds before trouble may start another measurement
    int vsync_ok = 0;           // the last measurement found presents waiting for vsync
    Uint64 next = 0;            // when the next refresh is expected, 0 = not known yet
    Uint64 prev_ret = 0;        // when the previous present returned, while measuring
    Uint64 margin = 4000000;    // latch this long before the next refresh
    Uint64 extra = 0;           // margin added after misses
    Uint64 work_max = 0, work_max_prev = 0; // worst upload+render time, this and the last second with frames
    int missed = 0, n_iv = 0;
    Uint64 iv[512], bk[512];    // present-to-present and blocked times, while measuring
    int n_how[3] = {0};         // presents timed by vblank, by vsync, by the clock
    Acc a_asm = {0}, a_dec = {0}, a_wait = {0}, a_show = {0}, a_total = {0}, a_block = {0};
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e))
            if (e.type == SDL_EVENT_QUIT || (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_Q)) {
                SDL_Quit();
                // _Exit, not exit: libsrt's static destructor joins its own threads and
                // never returns while the receive thread sits in srt_accept (seen on Linux).
                // ponytail: the receive thread is not shut down, the process just ends
                fflush(NULL);
                _Exit(0);
            }

        int latching = latch_on && !cal && next;
        if (latching) {
            Uint64 now = SDL_GetTicksNS();
            if (next - margin > now) SDL_DelayPrecise(next - margin - now);
        }
        Uint64 t_latch = SDL_GetTicksNS();

        SDL_LockMutex(lock);
        int got = fresh;
        if (got) {
            av_frame_move_ref(f, latest);
            ft = latest_t;
        }
        fresh = 0;
        SDL_UnlockMutex(lock);

        int uploaded = 0;
        if (got) {
            int full = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P;
            int bt601 = f->colorspace == AVCOL_SPC_BT470BG || f->colorspace == AVCOL_SPC_SMPTE170M ||
                        (f->colorspace == AVCOL_SPC_UNSPECIFIED && f->height < 720);
            SDL_Colorspace cs = bt601 ? (full ? SDL_COLORSPACE_BT601_FULL : SDL_COLORSPACE_BT601_LIMITED)
                                      : (full ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED);
            if (!tex || tw != f->width || th != f->height || tcs != cs) {
                if (tex) SDL_DestroyTexture(tex);
                SDL_PropertiesID tp = SDL_CreateProperties();
                SDL_SetNumberProperty(tp, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_IYUV);
                SDL_SetNumberProperty(tp, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
                SDL_SetNumberProperty(tp, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, tw = f->width);
                SDL_SetNumberProperty(tp, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, th = f->height);
                SDL_SetNumberProperty(tp, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, tcs = cs);
                tex = SDL_CreateTextureWithProperties(ren, tp);
                SDL_DestroyProperties(tp);
                SDL_SetRenderLogicalPresentation(ren, tw, th, SDL_LOGICAL_PRESENTATION_LETTERBOX);
                logf_("picture: %d x %d, %s %s range", tw, th, bt601 ? "BT.601" : "BT.709", full ? "full" : "limited");
            }
            if (tex && SDL_UpdateYUVTexture(tex, NULL, f->data[0], f->linesize[0], f->data[1], f->linesize[1],
                                            f->data[2], f->linesize[2])) {
                last_frame = SDL_GetTicks();
                shown++;
                uploaded = 1;
            }
            av_frame_unref(f);
        }

        // Hold the last good frame for a moment, then black.
        SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
        SDL_RenderClear(ren);
        int on_air = tex && last_frame && SDL_GetTicks() - last_frame <= (Uint64)hold_ms;
        if (on_air) SDL_RenderTexture(ren, tex, NULL, NULL);
        Uint64 t_call = SDL_GetTicksNS();
        SDL_RenderPresent(ren);
        Uint64 t_ret = SDL_GetTicksNS();
        if (!vsync && !latching) SDL_Delay(2);

        // Where the refresh this frame goes up at is (anchor); the next frame aims at the
        // one after it. A present that missed the refresh it aimed at counts as missed.
        Uint64 anchor = t_ret, vb = last_vblank();
        if (cal) {
            if (prev_ret && n_iv < (int)(sizeof iv / sizeof *iv)) {
                iv[n_iv] = t_ret - prev_ret;
                bk[n_iv++] = t_ret - t_call;
            }
            prev_ret = t_ret;
        } else if (vb && t_ret < vb + 2 * per) {
            // Windows: the first vblank at or after the present.
            anchor = vb >= t_ret ? vb : vb + (t_ret - vb + per - 1) / per * per;
            if (latching && t_ret > next) missed++;
            n_how[0]++;
        } else if (next && vsync_ok && t_ret + per / 2 > next && t_ret - t_call > 1000000) {
            // Present blocked and returned near the expected refresh or later: it waited
            // for vsync, and the refresh is when it returned, early or late. That also
            // pulls the loop's clock back into step after a late wake-up.
            if (latching && (t_call > next || t_ret > next + per / 2)) missed++;
            n_how[1]++;
        } else if (next) {
            // Present did not wait (no vsync, nothing queued, or a hidden window): the loop
            // keeps its own clock. ponytail: this clock drifts against the real refresh,
            // so a frame then waits anywhere up to a period for it.
            if (latching && t_ret > next) missed++;
            anchor = SDL_max(next, t_ret);
            n_how[2]++;
        }
        next = anchor + per;

        acc_add(&a_block, t_ret - t_call);
        if (uploaded) {
            // Only frames count as work: a black screen costs nothing and would shrink
            // the margin just before the picture comes back.
            if (t_call - t_latch > work_max) work_max = t_call - t_latch;
            acc_add(&a_show, t_ret - t_latch);
            if (ft.first && ft.complete >= ft.first) acc_add(&a_asm, ft.complete - ft.first);
            if (ft.complete && ft.decoded >= ft.complete) acc_add(&a_dec, ft.decoded - ft.complete);
            if (ft.decoded && t_latch >= ft.decoded) acc_add(&a_wait, t_latch - ft.decoded);
            if (ft.first && t_ret >= ft.first) acc_add(&a_total, t_ret - ft.first);
        }

        if (SDL_GetTicks() - last_stats >= 1000) {
            int was_cal = cal;
            if (cal) {
                // A second of back-to-back presents. If present waits for vsync, each returns
                // one refresh after the last and spends most of that time blocked. The median
                // keeps a few slow frames from counting.
                Uint64 m = median(iv, n_iv), mb = median(bk, n_iv);
                vsync_ok = n_iv >= 8 && m >= 4000000 && m <= 51000000 && mb > m / 2;
                if (vsync_ok) {
                    per = m;
                    logf_("refresh measured: %.2f ms (%.3f Hz), display mode says %s", m / 1e6, 1e9 / m, mode_str);
                } else {
                    per = per_mode ? SDL_min(SDL_max(per_mode, 4000000), 51000000) : SDL_NS_PER_SECOND / 60;
                    logf_("present does not wait for vsync (%.2f ms apart, %.2f ms blocked); timing by the clock at %.2f ms",
                          m / 1e6, mb / 1e6, per / 1e6);
                }
                cal = 0;
                quiet = 10;
            } else if (latch_on) {
                // The margin: twice the worst upload+render time of the last two seconds with
                // frames, plus 2 ms, plus 2 ms for every miss (fading by 0.5 ms a second), at
                // least 3 ms and at most half a period. Misses at the largest margin first
                // start a new measurement of the refresh, and if they come back within 10 s
                // turn latching off for good.
                extra = missed ? SDL_min(extra + missed * 2000000ull, per) : extra > 500000 ? extra - 500000 : 0;
                Uint64 want = 2 * SDL_max(work_max, work_max_prev) + 2000000 + extra, cap = per / 2;
                if (missed > 2 && margin >= cap && !quiet) {
                    cal = 1;
                    logf_("%d presents missed their refresh at a %.1f ms margin, measuring the refresh again", missed,
                          margin / 1e6);
                } else if (missed > 2 && margin >= cap) {
                    latch_on = 0;
                    logf_("late latch off: %d presents missed their refresh at a %.1f ms margin", missed, margin / 1e6);
                } else if (!vsync_ok && !quiet && a_block.n && a_block.sum / a_block.n > per / 4e6) {
                    cal = 1;
                    logf_("present now waits, measuring the refresh again");
                }
                margin = SDL_min(SDL_max(want, 3000000), cap);
                if (quiet) quiet--;
            }
            SRT_TRACEBSTATS s;
            char rx[256], b[7][32], lt[64];
            rx_status(rx, sizeof rx);
            if (latch_on) snprintf(lt, sizeof lt, "margin %.1f, missed %d", margin / 1e6, missed);
            else snprintf(lt, sizeof lt, "off");
            if (was_cal) snprintf(b[6], 32, "measuring");
            else snprintf(b[6], 32, "vblank/vsync/clock %d/%d/%d", n_how[0], n_how[1], n_how[2]);
            if (conn != SRT_INVALID_SOCK && srt_bstats(conn, &s, 0) != SRT_ERROR)
                logf_("%s %3d shown/s | %s | SRT: rtt %.0f ms, lost on WiFi %d, not recovered %d, buffer %d ms"
                      " | ms avg/max: assemble %s, decode %s, wait %s, show %s, total %s"
                      " | refresh %.2f ms by %s, present blocked %s, latch %s",
                      on_air ? "LIVE " : "BLACK", shown, rx, s.msRTT, s.pktRcvLossTotal, s.pktRcvDropTotal, s.msRcvBuf,
                      acc_str(b[0], 32, &a_asm), acc_str(b[1], 32, &a_dec), acc_str(b[2], 32, &a_wait),
                      acc_str(b[3], 32, &a_show), acc_str(b[4], 32, &a_total), per / 1e6, b[6],
                      acc_str(b[5], 32, &a_block), lt);
            shown = 0;
            last_stats = SDL_GetTicks();
            if (work_max) work_max_prev = work_max; // a second without frames keeps the last
            work_max = 0;
            missed = n_iv = n_how[0] = n_how[1] = n_how[2] = 0;
            prev_ret = 0;
            a_asm = a_dec = a_wait = a_show = a_total = a_block = (Acc){0};
        }
    }
}
