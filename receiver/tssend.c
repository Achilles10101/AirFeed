// Test sender for test.sh: plays an MPEG-TS file over SRT the way a camera app does.
// Each video frame (one video PES and the other packets that follow it) goes out as one
// burst at the moment given by its PTS, 7 TS packets per SRT message, the last message of a
// frame shorter if need be. Nothing is smeared between frames.
//
// usage: tssend [-inorder 0|1] [-latency ms] [-log file] host port file.ts
//   -inorder  the in-order flag of every SRT message (camera apps differ). Default 0.
//   -latency  the buffer the sender asks for (SRTO_LATENCY, which sets SRTO_PEERLATENCY
//             too), to imitate an app that insists on e.g. 500 ms. Default: libsrt's own.
//   -log      one line per frame, "pts send_time": the PES PTS (90 kHz) and the wall clock
//             in microseconds (av_gettime) just before the frame's first packet is sent.
// Exits 0 once the whole file is sent and acknowledged (or after a 3 s wait for that).

#include <srt/srt.h> // first: on Windows it has to pull in winsock2.h before anything else
#ifndef _WIN32
#include <arpa/inet.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavutil/time.h>

#define TS 188
#define PER_MSG 7

static int pid_of(const uint8_t *p) { return ((p[1] & 0x1f) << 8) | p[2]; }

// Payload of a TS packet, or NULL.
static const uint8_t *payload(const uint8_t *p, int *n) {
    int afc = (p[3] >> 4) & 3, off = 4 + ((afc & 2) ? 1 + p[4] : 0);
    if (!(afc & 1) || off >= TS) return NULL;
    *n = TS - off;
    return p + off;
}

// The video PID from the first PAT and PMT (H.264 0x1b or HEVC 0x24).
static int find_vpid(const uint8_t *ts, long np) {
    int pmt = -1;
    for (long i = 0; i < np; i++) {
        const uint8_t *p = ts + i * TS, *d;
        int n, pid = pid_of(p);
        if (!(p[1] & 0x40) || !(d = payload(p, &n)) || n < 1 + d[0] + 12) continue;
        const uint8_t *s = d + 1 + d[0];
        int end = 3 + (((s[1] & 0x0f) << 8) | s[2]) - 4;
        if (end > n - 1 - d[0]) continue;
        if (pid == 0 && s[0] == 0) {
            for (int k = 8; k + 4 <= end; k += 4)
                if (s[k] << 8 | s[k + 1]) pmt = ((s[k + 2] & 0x1f) << 8) | s[k + 3];
        } else if (pid == pmt && s[0] == 2) {
            for (int k = 12 + (((s[10] & 0x0f) << 8) | s[11]); k + 5 <= end; k += 5 + (((s[k + 3] & 0x0f) << 8) | s[k + 4]))
                if (s[k] == 0x1b || s[k] == 0x24) return ((s[k + 1] & 0x1f) << 8) | s[k + 2];
        }
    }
    return -1;
}

// PTS of the video PES starting in packet p, or -1.
static int64_t pes_pts(const uint8_t *p) {
    int n;
    const uint8_t *d = payload(p, &n);
    if (!d || n < 14 || d[0] || d[1] || d[2] != 1 || !(d[7] & 0x80)) return -1;
    return (int64_t)(d[9] & 0x0e) << 29 | d[10] << 22 | (d[11] & 0xfe) << 14 | d[12] << 7 | d[13] >> 1;
}

static void die(const char *what) {
    fprintf(stderr, "tssend: %s: %s\n", what, srt_getlasterror_str());
    exit(1);
}

int main(int argc, char **argv) {
    int inorder = 0, latency = -1, i = 1;
    const char *logpath = NULL;
    for (; i + 1 < argc && argv[i][0] == '-'; i += 2) {
        if (!strcmp(argv[i], "-inorder")) inorder = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-latency")) latency = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-log")) logpath = argv[i + 1];
        else break;
    }
    if (argc - i != 3) {
        fprintf(stderr, "usage: tssend [-inorder 0|1] [-latency ms] [-log file] host port file.ts\n");
        return 2;
    }
    const char *host = argv[i];
    int port = atoi(argv[i + 1]);

    FILE *f = fopen(argv[i + 2], "rb");
    if (!f) {
        perror(argv[i + 2]);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *ts = malloc(size);
    if (fread(ts, 1, size, f) != (size_t)size) {
        perror("read");
        return 1;
    }
    fclose(f);
    long np = size / TS;
    for (long k = 0; k < np; k++)
        if (ts[k * TS] != 0x47) {
            fprintf(stderr, "tssend: lost TS sync at packet %ld\n", k);
            return 1;
        }
    int vpid = find_vpid(ts, np);
    if (vpid < 0) {
        fprintf(stderr, "tssend: no H.264 or HEVC stream found\n");
        return 1;
    }
    FILE *lg = logpath ? fopen(logpath, "w") : NULL;
    if (logpath && !lg) {
        perror(logpath);
        return 1;
    }

    srt_startup();
    SRTSOCKET s = SRT_INVALID_SOCK;
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = inet_addr(host);
    // The receiver and the relay in front of it may still be starting: try for 10 s.
    for (int attempt = 0;; attempt++) {
        s = srt_create_socket();
        int conntimeo = 1000;
        srt_setsockflag(s, SRTO_CONNTIMEO, &conntimeo, sizeof conntimeo);
        if (latency >= 0 && srt_setsockflag(s, SRTO_LATENCY, &latency, sizeof latency) == SRT_ERROR) die("SRTO_LATENCY");
        if (srt_connect(s, (struct sockaddr *)&sa, sizeof sa) != SRT_ERROR) break;
        if (attempt == 9) die("connect");
        srt_close(s);
        av_usleep(100000);
    }

    // Walk the file frame by frame. A frame starts at a video PES start and runs up to the
    // next one; whatever comes before the first goes with the first.
    int64_t t0 = -1, pts0 = 0, last_pts = -1;
    long k = 0, frames = 0;
    while (k < np) {
        long end = k + 1;
        while (end < np && !(pid_of(ts + end * TS) == vpid && (ts[end * TS + 1] & 0x40))) end++;
        // The frame's PTS: the video PES start inside [k, end).
        int64_t pts = -1;
        for (long j = k; j < end && pts < 0; j++)
            if (pid_of(ts + j * TS) == vpid && (ts[j * TS + 1] & 0x40)) pts = pes_pts(ts + j * TS);
        if (pts >= 0) {
            if (t0 < 0) {
                t0 = av_gettime();
                pts0 = pts;
            }
            int64_t due = t0 + (pts - pts0) * 100 / 9;
            int64_t wait = due - av_gettime();
            if (wait > 0) av_usleep(wait);
            last_pts = pts;
        }
        if (lg && pts >= 0) fprintf(lg, "%lld %lld\n", (long long)pts, (long long)av_gettime());
        for (long j = k; j < end; j += PER_MSG) {
            int n = (int)((end - j < PER_MSG ? end - j : PER_MSG) * TS);
            SRT_MSGCTRL mc = srt_msgctrl_default;
            mc.inorder = inorder;
            if (srt_sendmsg2(s, (const char *)ts + j * TS, n, &mc) == SRT_ERROR) die("send");
        }
        frames += pts >= 0;
        k = end;
    }
    if (lg) fclose(lg);

    // Let the send buffer drain so the tail is not cut off: wait until every packet is
    // acknowledged, for at most 3 s (after an outage some never will be).
    for (int w = 0; w < 300; w++) {
        size_t blocks = 0, bytes = 0;
        if (srt_getsndbuffer(s, &blocks, &bytes) == SRT_ERROR || !blocks) break;
        av_usleep(10000);
    }
    // The receiver may still hold the last packets in its SRT buffer, and closing would
    // discard them: wait out the negotiated buffer as well.
    int peer = 0, len = sizeof peer;
    srt_getsockflag(s, SRTO_PEERLATENCY, &peer, &len);
    av_usleep((peer + 100) * 1000LL);
    srt_close(s);
    srt_cleanup();
    fprintf(stderr, "tssend: %ld frames sent, last pts %lld, receiver's buffer %d ms\n", frames, (long long)last_pts, peer);
    return 0;
}
