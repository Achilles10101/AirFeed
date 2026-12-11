#!/bin/bash
# Check of the receiver: the safety gate and the latency. Sends known clips through real
# SRT and a relay that simulates WiFi (lossy.py), and compares every frame the receiver
# would show, by MD5, with a clean reference decode. A single damaged frame shown fails the
# run. Also checks that clean links show every frame, that the gate opens again after
# loss, that no run hangs, and the sender-to-shown delay per frame (tssend logs when it
# sent each frame, the receiver when it would show it; both run on this machine).
#
# Environment:
#   PORT=9000      UDP ports PORT .. PORT+98 are used
#   SCENARIOS=all  run only scenarios with one of these tags or names, e.g.
#                  "classic", "new adv", "delay", "n-h264-500". Tags: classic new adv
#                  delay loss outage clean sender
#   JOBS=2         scenarios that measure no delay run this many at a time
#   AIRFEED=path   test this receiver binary instead of building ./airfeed
#   KEEP=1         keep the scratch directory and print its path
#   PYTHON=python3
# Takes about 5 minutes for the full suite. Exit status 1 if any scenario failed; all
# scenarios run before that.
set -uo pipefail
cd "$(dirname "$0")"
PY=${PYTHON:-python3}
P=${PORT:-9000}
JOBS=${JOBS:-2}
SEL=${SCENARIOS:-all}
DUR=10   # clip length in seconds
tmp=$(mktemp -d)
cleanup() {
    kill $(jobs -p) 2>/dev/null || true
    if [ -n "${KEEP:-}" ]; then echo "scratch files kept in $tmp"; else rm -rf "$tmp"; fi
}
trap cleanup EXIT

make -s tssend || exit 1
RX=${AIRFEED:-./airfeed}
[ -n "${AIRFEED:-}" ] || make -s airfeed || exit 1

# ---- clips ---------------------------------------------------------------------------
# h264, hevc: 720p50, 6 Mbit/s, a keyframe every second, several slices per frame.
# cam: like the Blackmagic Camera app's capture: H.264 Main, 1080p 23.976, 8 Mbit/s, an
# IDR every 24 frames, no B-frames, one slice, plus AAC sound as real apps send it.
enc="-f lavfi -i testsrc2=s=1280x720:r=50 -t $DUR -pix_fmt yuv420p -b:v 6M -maxrate 6M -bufsize 1M -g 50"
ffmpeg -v error $enc -c:v libx264 -preset veryfast -tune zerolatency -f mpegts "$tmp/h264.ts" || exit 1
ffmpeg -v error $enc -c:v libx265 -preset ultrafast -tune zerolatency -x265-params log-level=error -f mpegts "$tmp/hevc.ts" || exit 1
ffmpeg -v error -f lavfi -i testsrc2=s=1920x1080:r=24000/1001 -f lavfi -i sine=frequency=1000:sample_rate=48000 \
    -t $DUR -map 0:v -map 1:a -pix_fmt yuv420p -c:v libx264 -profile:v main -preset veryfast -tune zerolatency \
    -x264-params sliced-threads=0 -bf 0 -g 24 -keyint_min 24 -sc_threshold 0 -b:v 8M -maxrate 8M -bufsize 4M \
    -c:a aac -b:a 128k -f mpegts "$tmp/cam.ts" || exit 1
ref() { ffmpeg -v error -i "$1" -map 0:v -f framemd5 - | grep -v '^#' | awk -F, '{gsub(/ /, "", $NF); print $NF}'; }
for c in h264 hevc cam; do ref "$tmp/$c.ts" > "$tmp/$c.ref"; done
# Adversarial packaging of the same video (see tsmangle.py). Each must decode exactly
# like the original, or the reference MD5s would not apply. The exception is ccgap, which
# loses packets before SRT on purpose and is checked against the clean reference.
setup_fail=0
for sv in cam:peslen cam:stuff1st cam:turncoat cam:boundary h264:turncoat h264:ccgap \
    cam:hdrsplit hevc:hdrsplit cam:stuff1straw hevc:stuff1straw cam:multipes hevc:multipes cam:multipeslen hevc:multipeslen; do
    src=${sv%:*} v=${sv#*:}
    $PY tsmangle.py $v "$tmp/$src.ts" "$tmp/$src-$v.ts" > /dev/null || setup_fail=1
    if [ $v = ccgap ]; then cp "$tmp/$src.ref" "$tmp/$src-$v.ref"; continue; fi
    ref "$tmp/$src-$v.ts" > "$tmp/$src-$v.ref"
    [ -s "$tmp/$src.ref" ] && [ "$(cat "$tmp/$src.ref")" = "$(cat "$tmp/$src-$v.ref")" ] || { echo "FAIL: mangled stream $src-$v does not decode like the original"; setup_fail=1; }
done
[ $setup_fail = 0 ] || exit 1
srt_ffmpeg=$(ffmpeg -v quiet -protocols | grep -qw srt && echo 1 || echo 0)

# ---- scenarios -----------------------------------------------------------------------
# Fields: name, tags, how (s = alone, because it measures delay; p = may run alongside
# others), receiver options (_ for space; "classic" = -latency 120, "new" = the defaults),
# clip, sender, link, checks (see check.py).
# Senders: ts<inorder>/<buffer asked for, ms; 0 = the smallest>, ffmpeg = ffmpeg's own
# SRT output (packs 7 TS packets per message across frame boundaries).
# Links: clean, d10 = 10 +- 5 ms each way, 2%d10, 5%d10 = random loss with that delay,
# 5% = random loss without delay, burst = 30-80 ms blackouts about every 3 s with d10,
# outage = 2% loss and 1.5 s blackouts every 4 s (two per clip), outd10 = the same with d10.
#
# Delay bounds are judgment calls with margin for a loaded CI machine:
# - classic 120 ms buffer: median 100..200 ms (the buffer plus at most a frame of 20 ms,
#   decoding and scheduling). Asking for 500: 450..650 ("the larger buffer wins").
# - new mode, sender asking for 500 ms: median under 60 ms on a bare link, 80 ms with
#   10 ms one way. Anything near 500 means SRT's buffer is still on.
# - early finishing: median at least 40% of a frame interval below -early 0 (expected:
#   one whole interval, 42 ms at 23.976 fps).
SCEN="
c-h264-clean      classic,clean,delay   s classic        h264 ts1/0    clean  clean,med=100..200
c-h264-ask500     classic,clean,delay   s classic        h264 ts1/500  clean  clean,med=450..650
c-h264-ffmpeg     classic,clean,sender  p classic        h264 ffmpeg   clean  clean
c-h264-ffmpeg-5%  classic,loss,sender   p classic        h264 ffmpeg   5%     loss
c-h264-2%d10-io0  classic,loss          p classic        h264 ts0/0    2%d10  loss
c-h264-5%d10      classic,loss          p classic        h264 ts1/0    5%d10  loss
c-h264-burst      classic,loss          p classic        h264 ts1/0    burst  loss
c-h264-outage     classic,outage        p classic        h264 ts1/0    outage outage
c-hevc-d10        classic,clean         p classic        hevc ts0/0    d10    clean
c-hevc-outage     classic,outage        p classic        hevc ts1/0    outage outage
c-cam-d10         classic,clean         p classic        cam  ts1/0    d10    clean
c-cam-5%d10       classic,loss          p classic        cam  ts0/0    5%d10  loss
n-h264-clean-io1  new,clean,delay       s new            h264 ts1/0    clean  clean,med<60
n-h264-clean-io0  new,clean,delay       s new            h264 ts0/0    clean  clean,med<60
n-h264-500        new,clean,delay       s new            h264 ts0/500  clean  clean,med<60
n-h264-500-d10    new,clean,delay       s new            h264 ts1/500  d10    clean,med<80
n-cam-early1      new,clean,delay       s new            cam  ts1/0    clean  clean
n-cam-early0      new,clean,delay       s -early_0       cam  ts1/0    clean  clean
n-h264-outage     new,outage,delay      s new            h264 ts1/0    outage outage,maxlate
n-h264-outage-500 new,outage,delay      s new            h264 ts0/500  outd10 outage,maxlate
n-hevc-outage     new,outage,delay      s new            hevc ts0/0    outage outage,maxlate
n-cam-outage-500  new,outage,delay      s new            cam  ts1/500  outd10 outage,maxlate
n-h264-ffmpeg     new,clean,sender      p new            h264 ffmpeg   clean  clean
n-h264-2%d10-io0  new,loss              p new            h264 ts0/0    2%d10  loss
n-h264-2%d10-io1  new,loss              p new            h264 ts1/0    2%d10  loss
n-h264-5%d10-500  new,loss              p new            h264 ts0/500  5%d10  loss
n-h264-5%d10-io1  new,loss              p new            h264 ts1/0    5%d10  loss
n-h264-burst      new,loss              p new            h264 ts0/0    burst  loss
n-hevc-d10        new,clean             p new            hevc ts0/0    d10    clean
n-hevc-5%d10      new,loss              p new            hevc ts1/0    5%d10  loss
n-cam-burst-500   new,loss              p new            cam  ts1/500  burst  loss
a-peslen          adv,new,clean         p new            cam-peslen   ts1/0 clean  clean
a-peslen-5%d10    adv,new,loss          p new            cam-peslen   ts0/0 5%d10  loss
a-stuff1st        adv,new,clean         p new            cam-stuff1st ts1/0 clean  clean
a-stuff1st-io0    adv,new,clean         p new            cam-stuff1st ts0/0 d10    clean
a-turncoat        adv,new,clean         p new            cam-turncoat ts1/0 clean  turncoat
a-turncoat-d10    adv,new,clean         p new            cam-turncoat ts0/0 d10    turncoat
a-boundary        adv,new,clean         p new            cam-boundary ts1/0 clean  clean
a-turncoat-h264   adv,new,clean         p new            h264-turncoat ts0/0 clean turncoat
a-ccgap           adv,classic,loss      p classic        h264-ccgap   ts1/0 clean  loss
a-hdrsplit        adv,new,clean         p new            cam-hdrsplit      ts0/0 clean clean
a-hdrsplit-hevc   adv,new,clean         p new            hevc-hdrsplit     ts0/0 clean clean
a-stuff1raw       adv,new,clean         p new            cam-stuff1straw   ts0/0 clean clean
a-stuff1raw-hevc  adv,new,clean         p new            hevc-stuff1straw  ts1/0 clean clean
a-multipes        adv,new,clean         p new            cam-multipes      ts0/0 clean clean
a-multipes-hevc   adv,new,clean         p new            hevc-multipes     ts1/0 d10   clean
a-multipes-5%     adv,new,loss          p new            hevc-multipes     ts0/0 5%d10 loss
a-multipeslen     adv,new,clean         p new            cam-multipeslen   ts1/0 clean clean
a-multipeslen-hevc adv,new,clean        p new            hevc-multipeslen  ts0/0 clean clean
a-ccgap-new       adv,new,loss          p new            h264-ccgap   ts0/0 d10    loss
"

link_args() {
    case $1 in
        clean) echo "0 0 0" ;;
        d10) echo "0 0 0 --delay 10 --jitter 5" ;;
        2%d10) echo "0.02 0 0 --delay 10 --jitter 5" ;;
        5%d10) echo "0.05 0 0 --delay 10 --jitter 5" ;;
        5%) echo "0.05 0 0" ;;
        burst) echo "0 0 0 --delay 10 --jitter 5 --bursts 0.3" ;;
        outage) echo "0.02 1.5 4" ;;
        outd10) echo "0.02 1.5 4 --delay 10 --jitter 5" ;;
        *) echo "unknown link $1" >&2; exit 1 ;;
    esac
}

selected() { # name tags
    local w
    for w in $SEL; do
        case ",all,$2,$1," in *,$w,*) return 0 ;; esac
    done
    return 1
}

# scenario <slot> <name> <rx options> <clip> <sender> <link> <checks>
scenario() {
    local slot=$1 name=$2 rxo=$3 clip=$4 snd=$5 link=$6 checks=$7
    local d="$tmp/s/$name" p=$((P + 3 * ($1 % 33)))
    mkdir -p "$d"
    cp "$tmp/$clip.ref" "$d/ref.txt"
    [ -f "$tmp/$clip.ts.pts" ] && cp "$tmp/$clip.ts.pts" "$d/marked.pts"
    case $rxo in classic) rxo="-latency 120" ;; new) rxo="" ;; *) rxo=${rxo//_/ } ;; esac
    "$RX" -md5 -port $p $rxo > "$d/out.md5" 2> "$d/out.log" & local rx=$!
    for _ in $(seq 50); do grep -q "waiting for the camera" "$d/out.log" 2>/dev/null && break; sleep 0.1; done
    $PY lossy.py $((p + 1)) $p $(link_args $link) & local proxy=$!
    sleep 0.3
    if [ "$snd" = ffmpeg ]; then
        echo 10 > "$d/tail" # it closes at once and takes its last buffer of frames along
        if [ $srt_ffmpeg = 1 ]; then
            ffmpeg -nostdin -v error -re -i "$tmp/$clip.ts" -map 0 -c copy -f mpegts "srt://127.0.0.1:$((p + 1))?pkt_size=1316"
        else # this ffmpeg has no SRT: send UDP and let srt-live-transmit carry it
            srt-live-transmit -q udp://:$((p + 2)) srt://127.0.0.1:$((p + 1)) & local tx=$!
            sleep 1
            ffmpeg -nostdin -v error -re -i "$tmp/$clip.ts" -map 0 -c copy -f mpegts "udp://127.0.0.1:$((p + 2))?pkt_size=1316"
            sleep 1
            kill $tx
        fi
    else
        local io=${snd#ts}
        ./tssend -inorder ${io%/*} -latency ${io#*/} -log "$d/send.log" 127.0.0.1 $((p + 1)) "$tmp/$clip.ts" 2> "$d/send.err" ||
            echo "  ($name: tssend failed: $(tail -1 "$d/send.err"))"
    fi
    # Hard limit: the receiver must end on its own once the camera is gone.
    local t=0 rc
    while kill -0 $rx 2>/dev/null && [ $t -lt 300 ]; do sleep 0.1; t=$((t + 1)); done
    if kill -0 $rx 2>/dev/null; then
        kill $rx 2>/dev/null; sleep 1; kill -9 $rx 2>/dev/null
        wait $rx 2>/dev/null
        rc=timeout
    else
        wait $rx; rc=$?
    fi
    echo $rc > "$d/rc"
    kill $proxy 2>/dev/null; wait $proxy 2>/dev/null
    $PY check.py "$d" "$name" "$checks" > "$d/verdict"
    echo $? > "$d/status"
    cat "$d/verdict"
}

start=$(date +%s)
echo "verdict name                   shown, damaged, longest gap, delay median/95%/max | receiver's counters"
names=""
slot=0
for pass in s p; do
    while read -r name tags how rxo clip snd link checks; do
        [ -n "$name" ] && [ "$how" = $pass ] && selected "$name" "$tags" || continue
        names="$names $name"
        slot=$((slot + 1))
        if [ $pass = s ]; then
            scenario $slot "$name" "$rxo" "$clip" "$snd" "$link" "$checks" < /dev/null
        else
            while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do sleep 0.2; done
            scenario $slot "$name" "$rxo" "$clip" "$snd" "$link" "$checks" < /dev/null &
        fi
    done <<< "$SCEN"
    wait
done

[ -n "$names" ] || { echo "FAIL: no scenario matches SCENARIOS=\"$SEL\""; exit 1; }
failed=""
for n in $names; do
    [ "$(cat "$tmp/s/$n/status" 2>/dev/null)" = 0 ] || failed="$failed $n"
done
# Early finishing must save about a frame against -early 0 (40% of 41.7 ms, see above).
if [ -f "$tmp/s/n-cam-early0/summary.json" ] && [ -f "$tmp/s/n-cam-early1/summary.json" ]; then
    $PY check.py --pair "$tmp/s/n-cam-early0" "$tmp/s/n-cam-early1" 16.7 || failed="$failed early-pair"
fi
echo "$(echo $names | wc -w) scenarios in $(( $(date +%s) - start )) s"
if [ -n "$failed" ]; then
    echo "FAIL:$failed"
    exit 1
fi
echo "PASS: every scenario passed, no damaged frame was shown"
