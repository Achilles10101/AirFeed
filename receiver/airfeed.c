// AirFeed receiver. Listens for the camera's SRT stream, decodes it and shows it full
// screen on the display that feeds the ATEM.
//
// The part no off-the-shelf player has is the safety gate: a frame is shown only if every
// packet of it arrived, the same held for every frame since the last keyframe, and it
// decoded without complaint. After any damage nothing new is shown until the next keyframe. Meanwhile the last good frame is held for -hold ms, then
// the screen goes black.
//
// usage: airfeed [-port 9000] [-latency 0] [-reorder 60] [-maxlate 150] [-early 1] [-hold 500]
//                [-display N] [-hz N] [-latch 1] [-dump file.ts] [-md5]
//   -latency  0 = SRT's buffer switched off on this side, whatever the camera asks for;
//             lost packets are waited for in the receiver's own reorder window instead.
//             N > 0 = SRT's own buffer of N ms (the camera may ask for more; the larger wins)
//   -reorder  with -latency 0: how long to wait for a resent packet before giving up, in ms
//   -maxlate  a frame this many ms behind live is not shown if it arrives in a catch-up
//             burst, right after a stall, or pieced together from resent packets; 0 = off
//   -early    1 = finish a frame when its last packet arrives, if the stream shows which
//             that is (see ts_packet), 0 = when the next frame starts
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

static int port = 9000, latency_ms = 0, hold_ms = 500, display = -1, md5_mode;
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
static int pmt_pid, vpid, apid, last_cc;
static enum AVCodecID codec;
static uint8_t *au;       // the frame being assembled from TS packets
static int au_len, au_cap;
static int au_ok;         // 0 while the frame being assembled is known to be broken
static int64_t au_pts;
static Uint64 au_first, au_last; // when its first and its latest packet came out of SRT
static Uint64 now_ns;     // when the SRT message being parsed came out of SRT
static AVCodecContext *dec;
static AVPacket *pkt;
static AVFrame *frame;
static int no_low_delay;  // the stream reorders frames: open the decoder without the low delay flag
static int64_t last_out_pts;

static int synced;        // gate open: frames are being let through

// A PES header can be cut anywhere by the TS packaging, so it is collected here first,
// together with the first bytes of the PES payload, which help to tell whether a new
// frame begins (see pes_begin).
#define PEEK 6
#define AU_MAX (8 << 20) // no frame is this large: a stream that never starts a new one is broken
static uint8_t ph[9 + 255 + PEEK];
static int ph_on, ph_len, ph_pkts; // collecting; bytes so far; TS packets so far
static Uint64 ph_t;                // when the PES's first packet came out of SRT
static int au_open;                // a frame, whole or broken, has been begun on this connection

// End of frame detection, per connection (see ts_packet).
static int pes_known, pes_left; // the PES announced its length; bytes of it still to come
static int au_pkts, au_mark;    // TS packets of the frame so far; the one that signalled the end
static int au_kind;             // which signal: 1 = PES length, 2 = stuffing
static int au_pending;          // the end was signalled: finish when the SRT message is parsed
static int au_done;             // the frame was finished early; more of it means the signal lied
static int early_on[3], early_run[3], early_dead; // per signal kind

// Written by the receive thread, read by the main thread for the status line.
static int n_passed, n_withheld, n_losses, n_late;

// Per second figures for the status line. The receive thread fills cur and copies it to
// sec once a second, under the lock.
typedef struct {
    int frames, late_n, ahead_n;
    double asm_ms, wait_ms, dec_ms, late_sum, late_max, ahead_sum;
} Second;
static Second cur, sec;
static Uint64 cur_start;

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

// Signed difference a - b of two 33 bit MPEG time stamps, so that the wrap does no harm.
static int64_t pts_diff(int64_t a, int64_t b) {
    int64_t d = (a - b) & ((1LL << 33) - 1);
    return d >= 1LL << 32 ? d - (1LL << 33) : d;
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
    au_done = au_pending = 0; // what follows cannot be blamed on the end of frame signal
    ph_on = 0;                // a PES header being collected may have lost bytes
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

// Catch-up bursts. After a WiFi outage SRT delivers what it held back all at once. Those
// frames have to be decoded but should not flash past on screen. A frame is late by how
// much more its arrival trails its time stamp than the best of the last few seconds, which
// takes care of the clock offset and of slow drift. A late frame is withheld only while
// frames arrive faster than real time, or right after a stall: if the delay rises and stays
// up (a phone app whose send queue grows) frames come at normal pace and are still shown.
// A late frame whose packets took longer than -maxlate to arrive is withheld too: it was
// pieced together from resent packets. Waiting for the next frame to start does not count
// as arriving, so a slow frame rate alone makes no frame late.
#define LW 256
static struct { Uint64 t; int64_t d; } lw[LW];
static int lw_n;
static int64_t lw_pts = AV_NOPTS_VALUE, lw_upts; // last raw and unwrapped time stamp
static Uint64 lw_t;     // arrival of the previous frame
static int lw_settled; // a frame has come at normal pace since the start, so the minimum means something
static int lw_stalled; // since the start, a frame has sat behind a stall

static void lateness_reset(void) {
    lw_n = lw_settled = lw_stalled = 0;
    lw_pts = AV_NOPTS_VALUE;
}

// Returns 1 if the frame should not be shown. *ms is its lateness. assembly: the time
// from its first to its last packet, ms.
static int lateness(Uint64 t, int64_t pts, double assembly, double *ms) {
    *ms = 0;
    if (pts == AV_NOPTS_VALUE) return 0; // nothing to measure with
    int64_t step = lw_pts == AV_NOPTS_VALUE ? 0 : pts_diff(pts, lw_pts);
    if (step > 90000 || step < -90000) lw_n = lw_settled = lw_stalled = 0; // a jump of over a second: start again
    double arrival = lw_n ? (t - lw_t) / 1e6 : 0, span = step / 90.0; // since the previous frame, ms
    lw_t = t;
    lw_upts = lw_n ? lw_upts + step : 0;
    lw_pts = pts;
    int64_t d = (int64_t)(t / 1000) - lw_upts * 100 / 9, min = d; // microseconds
    int k = lw_n % LW;
    lw[k].t = t;
    lw[k].d = d;
    lw_n++;
    for (int i = 0; i < LW && i < lw_n; i++)
        if (t - lw[i].t < 4000000000ULL && lw[i].d < min) min = lw[i].d;
    *ms = (d - min) / 1000.0;
    // The first frame of a connection has nothing to compare with. If it took longer than
    // -maxlate to come together it sat behind a stall.
    if (lw_n == 1 && maxlate_ms > 0 && assembly > maxlate_ms) {
        *ms = assembly;
        lw_stalled = 1;
        return 1;
    }
    // Part of a burst: it came less than half a frame after the previous one.
    int burst = span > 0 && arrival * 2 < span;
    if (maxlate_ms <= 0 || lw_n < 2) return 0;
    if (arrival - span > maxlate_ms) lw_stalled = 1;
    if (!lw_settled) {
        // Just connected, so there is no minimum to measure against yet. A burst after a
        // stall is a backlog: withhold until a frame comes at normal pace. A burst with no
        // stall may be a sender that started ahead of time (FFmpeg's -re does); show it.
        if (burst && lw_stalled) return 1;
        if (!burst) lw_settled = 1;
    }
    if (assembly > maxlate_ms) lw_stalled = 1;
    // Late and part of a burst, or late and the first frame after a stall (it came more
    // than -maxlate ms later than its time stamp says), or late and slow to arrive.
    return *ms > maxlate_ms && (burst || arrival - span > maxlate_ms || assembly > maxlate_ms);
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

static int open_decoder(void) {
    avcodec_free_context(&dec);
    dec = avcodec_alloc_context3(avcodec_find_decoder(codec));
    // H.264: one thread. FFmpeg switches its error concealment off with slice threads, and
    // with it the damage flags (measured: a truncated frame came out unflagged). The camera
    // apps send one slice per frame, which slice threads cannot split anyway. HEVC: slice
    // threads add no delay; frame threads would add one frame per thread.
    // ponytail: software decoding. Use D3D11VA if a laptop cannot keep up.
    dec->thread_type = FF_THREAD_SLICE;
    dec->thread_count = codec == AV_CODEC_ID_H264 ? 1 : 0;
    // Asks the decoder not to hold frames back for reordering the stream never uses. FFmpeg
    // 6.1's H.264 and HEVC decoders ignore it (read in their source), so it is only a guard
    // for other versions; the reorder depth they do use is logged below.
    if (!no_low_delay) dec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (avcodec_open2(dec, NULL, NULL) < 0) {
        logf_("cannot open a decoder for %s", avcodec_get_name(codec));
        avcodec_free_context(&dec);
        return 0;
    }
    logf_("video: %s", avcodec_get_name(codec));
    last_out_pts = AV_NOPTS_VALUE;
    return 1;
}

// A whole frame has been assembled. Let it through only if the gate allows.
static void flush_au(void) {
    if (!au_len) return;
    Uint64 handed = SDL_GetTicksNS();
    double late_ms;
    // Lateness counts from when the frame was known to be whole, which includes waiting
    // for the next frame to start when it has no end signal.
    int late = lateness(handed, au_pts, (au_last - au_first) / 1e6, &late_ms);
    if (au_ok && !synced && is_keyframe()) synced = 1;
    if (!au_ok || !synced) {
        n_withheld++;
        return;
    }
    if ((!dec || dec->codec_id != codec) && !open_decoder()) {
        synced = 0;
        return;
    }
    memset(au + au_len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    pkt->data = au;
    pkt->size = au_len;
    pkt->pts = au_pts;
    int r = avcodec_send_packet(dec, pkt), reorder = dec->has_b_frames, got = 0;
    while (r >= 0 && (r = avcodec_receive_frame(dec, frame)) >= 0) {
        got++;
        // Third line of defence: the decoder itself reports damage. It does not catch
        // everything: FFmpeg 6.1 flagged most truncated HEVC frames as fine, and H.264
        // frames of several slices with a slice or a few bytes missing (see ts_packet for
        // why that matters). It also shows frames whose reference frame never reached it
        // without a flag, so no frame may be dropped in front of it without closing the gate.
        if ((frame->flags & AV_FRAME_FLAG_CORRUPT) || frame->decode_error_flags) {
            r = AVERROR_INVALIDDATA;
            break;
        }
        // Frames coming out with falling time stamps: the stream does reorder (B-frames)
        // and the low delay flag broke that. Open the decoder again without it.
        if (frame->pts != AV_NOPTS_VALUE && last_out_pts != AV_NOPTS_VALUE && pts_diff(frame->pts, last_out_pts) < 0 &&
            !no_low_delay) {
            logf_("the stream reorders frames: decoder opened again without its low delay flag");
            no_low_delay = 1;
            av_frame_unref(frame);
            avcodec_free_context(&dec);
            synced = 0;
            return;
        }
        last_out_pts = frame->pts;
        Stamp t = {au_first, au_last, SDL_GetTicksNS()};
        cur.frames++;
        cur.asm_ms += (au_last - au_first) / 1e6;
        cur.wait_ms += (handed - au_last) / 1e6;
        cur.dec_ms += (t.decoded - handed) / 1e6;
        cur.late_n++;
        cur.late_sum += late_ms;
        if (late_ms > cur.late_max) cur.late_max = late_ms;
        if (late) n_late++;
        else show(frame, t);
        av_frame_unref(frame);
    }
    if (dec && dec->has_b_frames != reorder) logf_("the decoder holds %d frames for reordering", dec->has_b_frames);
    if (r < 0 && r != AVERROR(EAGAIN)) desync();
    // A stream that does not reorder gives one picture per frame. If the decoder kept this
    // one to itself, it and what the receiver passes on no longer match.
    else if (!got && dec && !dec->has_b_frames) {
        static int said;
        if (!said++) logf_("the decoder returned no picture for a frame: waiting for the next keyframe");
        n_losses++;
        desync();
    }
}

// ---- MPEG-TS -----------------------------------------------------------------------

// Program tables: find the video stream, its codec, and an audio stream.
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
        int i = 12 + (((s[10] & 0x0f) << 8) | s[11]), v = -1, a = -1;
        enum AVCodecID c = AV_CODEC_ID_NONE;
        for (; i + 5 <= end; i += 5 + (((s[i + 3] & 0x0f) << 8) | s[i + 4])) {
            int type = s[i], es = ((s[i + 1] & 0x1f) << 8) | s[i + 2];
            if ((type == 0x1b || type == 0x24) && v < 0) {
                v = es;
                c = type == 0x1b ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC;
            }
            // MPEG audio, AAC, LATM, AC-3, E-AC-3, or private data with an audio descriptor
            // (Opus, AC-3).
            int audio = type == 0x03 || type == 0x04 || type == 0x0f || type == 0x11 || type == 0x81 || type == 0x87;
            int dl = ((s[i + 3] & 0x0f) << 8) | s[i + 4];
            for (int j = i + 5; type == 0x06 && j + 2 <= i + 5 + dl && j + 2 <= end; j += 2 + s[j + 1])
                if (s[j] == 0x6a || s[j] == 0x7a || (s[j] == 0x05 && s[j + 1] >= 4 && j + 6 <= end && !memcmp(s + j + 2, "Opus", 4)))
                    audio = 1;
            if (audio && a < 0) a = es;
        }
        if (v >= 0 && (v != vpid || c != codec)) {
            // Another video stream or codec in mid connection: what is half assembled was
            // read by the old rules. Start again at the next keyframe.
            if (vpid >= 0) {
                lose();
                au_open = 0;
            }
            vpid = v;
            codec = c;
        }
        apid = a;
    }
}

static int64_t pes_pts(const uint8_t *d) {
    return (int64_t)(d[9] & 0x0e) << 29 | d[10] << 22 | (d[11] & 0xfe) << 14 | d[12] << 7 | d[13] >> 1;
}

// Sound ahead of picture: when a frame's first packet arrives, how far the newest audio
// time stamp is ahead of the frame's. Whatever the phone app holds video back by beyond
// its audio shows up here, so it is a floor for the delay inside the app.
// ponytail: uses the time stamp at the start of each audio PES. A muxer that packs several
// audio frames into one PES (FFmpeg does, about 0.2 s) makes this read low, even negative.
static int64_t audio_pts = AV_NOPTS_VALUE; // newest audio time stamp

// Slices in the frame being assembled (VCL NAL units).
static int slices(void) {
    int k = 0;
    for (int i = 0; i + 3 < au_len; i++) {
        if (au[i] || au[i + 1] || au[i + 2] != 1) continue;
        int t = codec == AV_CODEC_ID_H264 ? au[i + 3] & 0x1f : (au[i + 3] >> 1) & 0x3f;
        k += codec == AV_CODEC_ID_H264 ? t >= 1 && t <= 5 : t < 32;
    }
    return k;
}

// Learn whether this connection marks frame ends. Called when a frame was completed by
// the start of the next one, so its true last packet is known. Each signal learns alone.
static void learn(void) {
    if (!au_ok || early <= 0 || early_dead || au_mark < 0) return; // no signal: neutral
    int k = au_kind;
    // signalled before the end, or a frame of several slices: no use
    if (au_mark != au_pkts - 1 || slices() != 1) {
        early_run[k] = 0;
        return;
    }
    if (++early_run[k] == 48 && !early_on[k]) {
        early_on[k] = 1;
        logf_("frame ends are marked (%s): frames are finished on their last packet", k == 1 ? "PES length" : "stuffing");
    }
}

// More data for the frame being assembled. Returns 0 if it is to be dropped.
static int more(void) {
    if (au_done) {
        // More of a frame that was already finished and shown: the end signal was
        // wrong. The frame went out truncated unless the decoder caught it.
        logf_("DAMAGE: a frame continued after its end was signalled; early completion off for this connection");
        early_on[1] = early_on[2] = 0;
        early_dead = 1;
        au_done = 0;
        lose();
        return 0;
    }
    if (au_pending) {
        // Caught in time, within the same SRT message: nothing was shown, no harm done.
        logf_("a frame continued after its end was signalled; early completion off for this connection");
        early_on[1] = early_on[2] = au_pending = 0;
        early_dead = 1;
    }
    return au_ok;
}

static void au_add(const uint8_t *d, int n) {
    if (au_len + n + AV_INPUT_BUFFER_PADDING_SIZE > au_cap) {
        int cap = 2 * au_cap + (1 << 20);
        uint8_t *b = au_len + n > AU_MAX ? NULL : av_realloc(au, cap);
        if (!b) { // a frame without end, or no memory
            lose();
            return;
        }
        au = b;
        au_cap = cap;
    }
    memcpy(au + au_len, d, n);
    au_len += n;
}

// A PES header and the first PEEK bytes of its payload are in ph. Either a new frame
// begins here, or the frame being assembled goes on: a muxer may spread a frame over
// several PES (one that fills in PES lengths has to, above 64 KB). Returns 0 if the
// payload is to be dropped.
//
// A new frame has a time stamp of its own, or opens with an access unit delimiter. More of
// the same frame has no time stamp (or the same one) and does not open with a start code,
// since it carries on in mid frame. A PES that fits neither (no time stamp of its own, yet
// a start code that is not a delimiter) could be either, so it closes the gate.
static int pes_begin(void) {
    const uint8_t *pl = ph + 9 + ph[8];
    if (ph[0] || ph[1] || ph[2] != 1) { // not a PES
        lose();
        return 0;
    }
    int64_t pts = (ph[7] & 0x80) && ph[8] >= 5 ? pes_pts(ph) : AV_NOPTS_VALUE;
    int z = 0;
    while (z < 3 && !pl[z]) z++;
    int sc = z >= 2 && pl[z] == 1; // payload opens with a start code
    int nal = !sc ? -1 : codec == AV_CODEC_ID_H264 ? pl[z + 1] & 0x1f : (pl[z + 1] >> 1) & 0x3f;
    int aud = nal == (codec == AV_CODEC_ID_H264 ? 9 : 35);
    if (au_open && !aud && (pts == AV_NOPTS_VALUE || pts == au_pts)) {
        if (sc) {
            static int said;
            if (!said++) logf_("cannot tell where frames begin in this stream (a PES with no time stamp of its own)");
            lose();
            return 0;
        }
        if (!more()) return 0;
        au_pkts += ph_pkts;
    } else {
        // Without an end signal a frame is complete only when the next one starts, which
        // costs one frame of delay.
        if (!au_done) {
            learn();
            flush_au();
        }
        au_len = au_done = au_pending = 0;
        au_mark = -1;
        au_pkts = ph_pkts;
        au_first = ph_t;
        au_pts = pts;
        au_open = 1;
        au_ok = sc;
        if (!sc) { // not the start of a frame: the stream is broken, or its start was lost
            lose();
            return 0;
        }
        if (au_pts != AV_NOPTS_VALUE && audio_pts != AV_NOPTS_VALUE) {
            cur.ahead_n++;
            cur.ahead_sum += pts_diff(audio_pts, au_pts) / 90.0;
        }
    }
    int len = ph[4] << 8 | ph[5];
    pes_known = len > 0;
    pes_left = len - 3 - ph[8] - PEEK;
    au_add(pl, PEEK);
    return au_ok;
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
    if (pid == apid && apid >= 0) {
        if (start && n >= 14 && d[0] == 0 && d[1] == 0 && d[2] == 1 && (d[7] & 0x80)) audio_pts = pes_pts(d);
        return;
    }
    if (pid != vpid) return;

    // Second line of defence: the TS continuity counter catches loss that happened
    // before SRT, inside the camera app.
    int cc = p[3] & 15;
    if (last_cc >= 0 && cc != ((last_cc + 1) & 15)) lose();
    last_cc = cc;

    if (start) {
        if (ph_on) lose(); // the PES before this one ended inside its own header
        ph_on = 1;
        ph_len = ph_pkts = 0;
        ph_t = now_ns;
    }
    if (ph_on) {
        ph_pkts++;
        for (;;) {
            int need = ph_len < 9 ? 9 : 9 + ph[8] + PEEK;
            if (ph_len >= 9 && ph_len == need) break;
            if (!n) return; // the rest is in the next packet
            int take = SDL_min(n, need - ph_len);
            memcpy(ph + ph_len, d, take);
            ph_len += take;
            d += take;
            n -= take;
        }
        ph_on = 0;
        if (!pes_begin()) return;
    } else {
        if (!au_open || !more()) return;
        au_pkts++;
    }
    au_last = now_ns;
    pes_left -= n;
    if (pes_known && pes_left < 0) { // more than the PES announced
        lose();
        return;
    }
    // End of frame signals, used for H.264 with one slice per frame only. (a) The PES
    // announced its length and it is all here. (b) The packet is padded with adaptation
    // field stuffing, which a muxer normally does only on the last packet of a PES.
    // Neither is proof: (b) is a guess about a muxer we have not seen, and after (a) the
    // frame may go on in another PES. So if a signal is wrong the decoder has to catch the
    // truncated frame. Measured with FFmpeg 6.1: for one-slice H.264 decoded on one thread
    // it caught every cut tried (or the picture came out identical); for HEVC it missed
    // most cuts, one slice or not; with several slices a missing trailing slice or a few
    // missing bytes went unflagged. Hence those limits.
    // Each signal must first prove itself: it has to fall exactly on the last packet for 48
    // frames in a row, each with one slice, with completion on the next start meanwhile.
    // The frame is finished only after the rest of its SRT message is parsed, so a wrong
    // signal inside one message costs nothing.
    int stuffed = 0;
    if ((afc & 2) && !start) {
        int afl = p[4], used = 1, fl = p[5];
        if (afl == 0) stuffed = 1;
        else {
            if (fl & 0x10) used += 6;                          // PCR
            if (fl & 0x08) used += 6;                          // OPCR
            if (fl & 0x04) used += 1;                          // splice countdown
            if ((fl & 0x02) && 5 + used < TS) used += 1 + p[5 + used]; // private data
            if ((fl & 0x01) && 5 + used < TS) used += 1 + p[5 + used]; // extension
            stuffed = afl > used;
        }
    }
    int kind = codec != AV_CODEC_ID_H264 ? 0 : pes_known ? (pes_left == 0) : stuffed * 2;
    if (kind && au_mark < 0) {
        au_mark = au_pkts - 1;
        au_kind = kind;
    }
    au_add(d, n);
    if (au_ok && kind && early_on[kind]) au_pending = kind;
}

// The SRT message has been parsed: finish a frame whose end was signalled in it.
static void message_done(void) {
    if (!au_pending) return;
    if (slices() != 1) {
        // A frame of several slices: a missing trailing slice could pass the decoder.
        logf_("a frame with several slices: early completion off for this connection");
        early_on[1] = early_on[2] = au_pending = 0;
        early_dead = 1;
        return;
    }
    au_pending = 0;
    flush_au();
    au_len = 0;
    au_done = 1;
}

// ---- SRT ---------------------------------------------------------------------------

static FILE *dump, *dump_idx;
static Uint64 dump_t0;
static int32_t next_seq;
static int warned;

// One SRT message in sequence order.
static void message(int32_t seq, const char *msg, int n) {
    // First line of defence: SRT numbers every packet. A jump in the numbers means
    // a packet was lost for good (SRT or the reorder window gave up on it).
    if (next_seq >= 0 && seq != next_seq) lose();
    next_seq = (seq + 1) & 0x7fffffff; // the numbers wrap at 31 bits
    // ponytail: assumes every SRT packet holds whole TS packets. A camera app that
    // splits them differently gets a black screen and this message.
    if (n % TS || msg[0] != 0x47) {
        if (!warned++) logf_("stream is not MPEG-TS in whole packets, cannot show it");
        lose();
        return;
    }
    for (int i = 0; i < n; i += TS) ts_packet((const uint8_t *)msg + i);
    message_done();
}

// Reorder window, used when SRT's own buffer is off. SRT then hands packets over as they
// come; a resent one can arrive after those sent after it (when the camera does not set
// SRT's in-order flag). Packets wait here, in sequence order, for at most -reorder ms for
// a missing one; then it is given up as lost and the gate closes.
#define RW 2048 // packets, 2.7 s at 8 Mbit/s; bounds the memory at 3 MB
static struct Slot {
    int32_t seq;
    int len;
    Uint64 t;
    char d[1500];
} *rw;
static int32_t rw_next; // the sequence number expected next, -1 before the first
static int rw_count;

static int seq_diff(int32_t a, int32_t b) { // a - b, with the 31 bit wrap
    uint32_t d = ((uint32_t)a - (uint32_t)b) & 0x7fffffff;
    return d & 0x40000000 ? (int)d - 0x40000000 - 0x40000000 : (int)d;
}

static struct Slot *slot(int32_t seq) { return &rw[(uint32_t)seq % RW]; }

static void drain(void) {
    struct Slot *s;
    while (rw_count && (s = slot(rw_next))->len && s->seq == rw_next) {
        message(s->seq, s->d, s->len);
        s->len = 0;
        rw_count--;
        rw_next = (rw_next + 1) & 0x7fffffff;
    }
}

// The oldest buffered packet, the one waiting for the gap in front of it.
static struct Slot *oldest(void) {
    for (int k = 1; k < RW && rw_count; k++) {
        struct Slot *s = slot((rw_next + k) & 0x7fffffff);
        if (s->len && s->seq == ((rw_next + k) & 0x7fffffff)) return s;
    }
    return NULL;
}

// Give up on the missing packets in front of the oldest buffered one.
static void give_up(void) {
    struct Slot *s = oldest();
    if (!s) {
        rw_count = 0; // cannot happen; but never loop forever
        return;
    }
    rw_next = s->seq; // message() sees the jump and closes the gate
    drain();
}

static void reorder(int32_t seq, const char *msg, int n) {
    if (rw_next < 0) rw_next = seq;
    int d = seq_diff(seq, rw_next);
    if (d < 0) return; // late (already given up) or a duplicate
    while (d >= RW) { // too far ahead to buffer
        if (!rw_count) rw_next = seq;
        else give_up();
        d = seq_diff(seq, rw_next);
    }
    if (d == 0) {
        message(seq, msg, n);
        rw_next = (rw_next + 1) & 0x7fffffff;
        drain();
        return;
    }
    struct Slot *s = slot(seq);
    if (s->len && s->seq == seq) return; // duplicate
    s->seq = seq;
    s->len = n;
    s->t = now_ns;
    memcpy(s->d, msg, n);
    rw_count++;
}

static void reorder_timeouts(void) {
    struct Slot *s;
    while (rw_count && (s = oldest()) && now_ns - s->t > (Uint64)reorder_ms * 1000000) give_up();
}

static void roll_second(void) {
    if (now_ns - cur_start < 1000000000) return;
    if (lock) SDL_LockMutex(lock);
    sec = cur;
    if (lock) SDL_UnlockMutex(lock);
    memset(&cur, 0, sizeof cur);
    cur_start = now_ns;
    if (dump) fflush(dump), fflush(dump_idx);
}

static SRTSOCKET listener;
static int listen_eid;
static int queued_ms; // how long the connection waited before it was accepted

// True if a camera is waiting to be accepted.
static int camera_waiting(int wait_ms) {
    SRTSOCKET r[1];
    int rn = 1;
    return srt_epoll_wait(listen_eid, r, &rn, NULL, NULL, wait_ms, NULL, NULL, NULL, NULL) > 0;
}

// One camera connection, from connect to disconnect.
static void stream(void) {
    char msg[1500];
    int64_t recv_seen = 0;
    Uint64 last_msg = SDL_GetTicksNS(), last_check = 0, pending = 0;

    pmt_pid = vpid = apid = last_cc = -1;
    au_len = au_ok = synced = au_done = au_pending = au_open = ph_on = 0;
    memset(early_on, 0, sizeof early_on);
    memset(early_run, 0, sizeof early_run);
    early_dead = 0;
    next_seq = rw_next = -1;
    warned = 0;
    last_out_pts = AV_NOPTS_VALUE;
    rw_count = 0;
    for (int i = 0; i < RW; i++) rw[i].len = 0;
    audio_pts = AV_NOPTS_VALUE;
    lateness_reset();
    // A connection that waited to be accepted starts with a backlog: do not show it in fast
    // forward (see lateness).
    if (queued_ms > 250) lw_stalled = 1;
    for (;;) {
        SRT_MSGCTRL mc = srt_msgctrl_default;
        int n = srt_recvmsg2(conn, msg, sizeof msg, &mc);
        now_ns = SDL_GetTicksNS();
        if (n == SRT_ERROR && srt_getlasterror(NULL) != SRT_ETIMEOUT && srt_getlasterror(NULL) != SRT_EASYNCRCV) break;
        if (n <= 0) { // read timeout: nothing came, but time moved on
            // Watchdog. SRT can hold back everything behind one missing packet (when the
            // camera sets the in-order flag). The camera's SRT gives the packet up after
            // about a second and SRT moves on (measured), but if packets keep arriving and
            // nothing comes out for 3 s, close the connection so the camera reconnects.
            if (now_ns - last_check > 100000000) {
                SRT_TRACEBSTATS s;
                last_check = now_ns;
                // A camera app that was restarted, or lost its connection, connects again
                // while SRT still waits for the old connection (5 s by default). Take the
                // new one as soon as this one has been silent for a moment. If this one
                // still delivers a second later, the other is someone else: turn it away.
                if (!camera_waiting(0)) pending = 0;
                else if (now_ns - last_msg > 300000000) {
                    logf_("a camera is connecting and this connection is silent: switching over");
                    break;
                } else if (!pending) pending = now_ns;
                else if (now_ns - pending > 1000000000) {
                    SRTSOCKET x = srt_accept(listener, NULL, NULL);
                    if (x != SRT_INVALID_SOCK) {
                        srt_close(x);
                        logf_("a second connection was turned away: the camera is live");
                    }
                    pending = 0;
                }
                if (srt_bstats(conn, &s, 0) != SRT_ERROR) {
                    if (s.pktRecvTotal != recv_seen && now_ns - last_msg > 3000000000ULL && recv_seen) {
                        logf_("SRT receives packets but has handed none over for 3 s: closing the connection");
                        break;
                    }
                    recv_seen = s.pktRecvTotal;
                }
            }
        } else {
            last_msg = now_ns;
            if (dump) {
                fwrite(msg, 1, n, dump);
                fprintf(dump_idx, "%lld %d %d\n", (long long)((now_ns - dump_t0) / 1000), mc.pktseq, n);
            }
            if (latency_ms > 0) message(mc.pktseq, msg, n);
            else reorder(mc.pktseq, msg, n);
        }
        if (latency_ms <= 0) reorder_timeouts();
        roll_second();
    }
    desync();
}

static int receive(void *arg) {
    if (!md5_mode) SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
    listener = srt_create_socket();
    struct sockaddr_in sa = {0};
    int no = 0, yes = 1, in = SRT_EPOLL_IN;
    // The listener never blocks, so that looking for a second connection cannot hold up
    // the one that is live.
    srt_setsockflag(listener, SRTO_RCVSYN, &no, sizeof no);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = INADDR_ANY;
    if (latency_ms > 0) srt_setsockflag(listener, SRTO_RCVLATENCY, &latency_ms, sizeof latency_ms);
    else {
        int off = 0, on = 1;
        srt_setsockflag(listener, SRTO_TSBPDMODE, &off, sizeof off);
        // This side's too-late-drop flag is what allows the camera's SRT to give up a
        // packet after about a second (measured). Without it a camera that sets the in-order
        // flag could stall here behind one lost packet until the watchdog in stream().
        srt_setsockflag(listener, SRTO_TLPKTDROP, &on, sizeof on);
    }
    // libsrt 1.5.3 warns "nothing to read" on every read timeout, and without its buffer
    // many times a second.
    srt_setloglevel(3); // LOG_ERR
    if (srt_bind(listener, (struct sockaddr *)&sa, sizeof sa) == SRT_ERROR || srt_listen(listener, 1) == SRT_ERROR) {
        logf_("cannot listen on UDP port %d: %s", port, srt_getlasterror_str());
        exit(1);
    }
    if (dump_path) {
        char idx[1024];
        snprintf(idx, sizeof idx, "%s.idx", dump_path);
        dump = fopen(dump_path, "wb");
        dump_idx = fopen(idx, "w");
        if (!dump || !dump_idx) {
            logf_("cannot write %s", dump_path);
            exit(1);
        }
        dump_t0 = SDL_GetTicksNS();
        logf_("writing every SRT message as received (before the reorder window) to %s, index in %s", dump_path, idx);
    }
    pkt = av_packet_alloc();
    frame = av_frame_alloc();
    rw = av_mallocz(RW * sizeof *rw);
    listen_eid = srt_epoll_create();
    srt_epoll_add_usock(listen_eid, listener, &in);
    for (int waiting = 0;;) {
        if (!waiting++) logf_("waiting for the camera on UDP port %d", port);
        if (!camera_waiting(1000)) continue;
        SRTSOCKET s = srt_accept(listener, NULL, NULL);
        if (s == SRT_INVALID_SOCK) continue;
        waiting = 0;
        int ms = 0, peer = 0, len = sizeof ms, timeout = 5;
        SRT_TRACEBSTATS st;
        queued_ms = srt_bstats(s, &st, 0) == SRT_ERROR ? 0 : (int)st.msTimeStamp;
        srt_setsockflag(s, SRTO_RCVSYN, &yes, sizeof yes); // reads wait, up to the timeout below
        srt_getsockflag(s, SRTO_RCVLATENCY, &ms, &len);
        len = sizeof peer;
        srt_getsockflag(s, SRTO_PEERLATENCY, &peer, &len);
        // A short read timeout so the reorder window's time limit and the watchdog work
        // when nothing arrives.
        srt_setsockflag(s, SRTO_RCVTIMEO, &timeout, sizeof timeout);
        if (latency_ms > 0) logf_("camera connected, SRT buffer %d ms (SRT's own buffer: every frame waits that long)", ms);
        else
            logf_("camera connected; its SRT latency setting is %d ms, not used: SRT's buffer is off here, a lost "
                  "packet is waited for up to %d ms", peer, reorder_ms);
        conn = s;
        stream();
        conn = SRT_INVALID_SOCK;
        srt_close(s);
        if (dump) fflush(dump), fflush(dump_idx);
        logf_("camera disconnected: %d frames passed, %d withheld, %d losses, %d late", n_passed, n_withheld, n_losses, n_late);
        if (md5_mode) {
            srt_close(listener);
            return 0;
        }
    }
}

// Receive side of the once-a-second status line. Owned by the receive code.
static void rx_status(char *buf, size_t n) {
    Second s;
    if (lock) SDL_LockMutex(lock);
    s = sec;
    if (lock) SDL_UnlockMutex(lock);
    int f = s.frames ? s.frames : 1;
    char ahead[32] = "n/a";
    if (s.ahead_n) snprintf(ahead, sizeof ahead, "%.0f ms", s.ahead_sum / s.ahead_n);
    snprintf(buf, n, "passed %d, withheld %d, late %d, losses %d | frame in %.1f, end wait %.1f, decode %.1f ms | "
             "late avg %.0f max %.0f ms | sound ahead %s",
             n_passed, n_withheld, n_late, n_losses, s.asm_ms / f, s.wait_ms / f, s.dec_ms / f,
             s.late_n ? s.late_sum / s.late_n : 0, s.late_max, ahead);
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
    hold_ms = SDL_max(hold_ms, 0);
    reorder_ms = SDL_max(reorder_ms, 0);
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
    Acc a_wait = {0}, a_show = {0}, a_total = {0}, a_block = {0};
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
        // Do not spin when present does not wait (no vsync, or a hidden window).
        if (!latching && (!vsync || t_ret - t_call < 1000000)) SDL_Delay(2);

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
            char rx[320], b[4][32], how[64], lt[64];
            rx_status(rx, sizeof rx);
            if (latch_on) snprintf(lt, sizeof lt, "margin %.1f, missed %d", margin / 1e6, missed);
            else snprintf(lt, sizeof lt, "off");
            if (was_cal) snprintf(how, sizeof how, "measuring");
            else snprintf(how, sizeof how, "vblank/vsync/clock %d/%d/%d", n_how[0], n_how[1], n_how[2]);
            if (conn != SRT_INVALID_SOCK && srt_bstats(conn, &s, 0) != SRT_ERROR)
                // "end wait": last packet until the frame was known to be whole. "display
                // wait": decoded until the display loop took it. "in receiver": first packet
                // until present returned. The last three are average/worst of the second.
                logf_("%s %3d shown/s | %s | SRT: rtt %.0f ms, lost on WiFi %d, not recovered %d, buffer %d ms"
                      " | display wait %s, show %s, in receiver %s ms"
                      " | refresh %.2f ms by %s, present blocked %s, latch %s",
                      on_air ? "LIVE " : "BLACK", shown, rx, s.msRTT, s.pktRcvLossTotal, s.pktRcvDropTotal, s.msRcvBuf,
                      acc_str(b[0], 32, &a_wait), acc_str(b[1], 32, &a_show), acc_str(b[2], 32, &a_total), per / 1e6, how,
                      acc_str(b[3], 32, &a_block), lt);
            shown = 0;
            last_stats = SDL_GetTicks();
            if (work_max) work_max_prev = work_max; // a second without frames keeps the last
            work_max = 0;
            missed = n_iv = n_how[0] = n_how[1] = n_how[2] = 0;
            prev_ret = 0;
            a_wait = a_show = a_total = a_block = (Acc){0};
        }
    }
}
