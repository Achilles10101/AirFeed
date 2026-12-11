# Plan: get lens-to-ATEM latency inside the budget

Written 2026-12-11, revised the same day after your answers: the ATEM runs 1080p24, there is no Apple developer account, Blackmagic Camera's camera control is what you want, and the 800 ms was judged by eye. This is a proposal waiting for a decision. Nothing in it has been built.

## Revised route: keep Blackmagic Camera, change only the receiver

The budget at 1080p24 is 8 frames, 333 ms.

No existing iPhone app was found that has both Blackmagic-level camera control and a stream that can be tuned for delay (survey below). So the cheapest route is to keep Blackmagic Camera and remove every delay that sits on our side of the link, then measure what the app itself adds. Writing our own app stays the last resort.

### What the XML preset can and cannot do

Blackmagic's document (read in full this time) defines only: service name, key, server name and URL, an SRT stream id, and per profile the resolution, fps, codec, video bitrate and audio bitrate (128 kbit/s only). It has no latency setting, no keyframe interval and no low-latency element. The `<low-latency/>` and `<keyframe-interval>` lines in our file came from a blog; the first capture already showed the app ignoring the keyframe interval. So the preset cannot fix the delay. The one untested idea is a `?latency=20` suffix on the URL, which nothing documents.

### What the receiver can do by itself

- **SRT buffer.** If the app asks for no buffer, the 120 ms comes from our own default and `-latency 20` removes 100 ms today. If the app asks for a long buffer, the receiver can still switch its side of the buffer off: in a test here, a sender asking for 500 ms was delivered with a 14 ms median delay. Packets then arrive out of order after a loss, so the receiver needs a short reorder window of its own. Tested on one machine with libsrt as the sender, not with the app.
- **Waiting for the next frame.** 42 ms at 24 fps. Can go if the app's stream marks where a frame ends, which a direct capture of its stream will show.
- **Display path.** Unmeasured.
- **Seeing inside the app.** The app sends sound with the picture. The receiver can print how far the sound runs ahead of the picture on arrival, which gives a floor for the app's own picture delay without any clock photo.

What stays out of reach is the delay inside the app. Larix's maker says its app holds about 16 frames to line up sound and picture, about 250 ms at 30 fps. If Blackmagic Camera does something similar, at 24 fps that alone could be most of what you saw, and no receiver change would bring it under 333 ms. That is a guess until measured.

### Order of work

| Step | What | Who |
|---|---|---|
| A1 | Start the receiver as `airfeed.exe -latency 20` and read `camera connected, SRT buffer N ms`. 20 means the app asks for nothing. | you, 2 min |
| A2 | In Blackmagic Camera switch stabilisation off and any LUT off, then take the clock photos described in the README. This replaces the estimate by eye. | you, 15 min |
| A3 | If the app offers 48 or 60 fps, repeat the photos at that rate. If the delay drops, the app's delay is counted in frames. | you, 5 min |
| B | Receiver: buffer off with a reorder window (if N is above 20), frame finished without waiting, sound-ahead-of-picture and stage times in the status line, then the display path. All checked by `test.sh`. | me |
| C | Decide from the numbers. Under 333 ms: done, go on to soak tests. Over, and the excess is inside the app: delay the sound, or write our own app. | you |

A free Apple ID is enough to try our own app on your phone, but as far as I recall the app then has to be reinstalled from Xcode every 7 days, which is a poor fit for live use. The paid account is 99 dollars a year.

### Existing apps checked

| App | Camera control | Stream tuning | Verdict |
|---|---|---|---|
| Blackmagic Camera | full manual | bitrate only | keep, fix the receiver around it |
| Larix Broadcaster | zoom, focus lock, fixed frame rate; store listing adds exposure lock, white balance lock and colour temperature. No manual ISO, shutter or focus found | SRT latency, video only mode | benchmark only |
| Moblin | ISO, white balance, focus, exposure bias | SRT latency, many options | you found it inconsistent. Adaptive bitrate is on by default, which may be why |
| NDI HX Camera, NDICam | auto with exposure compensation | none | not SRT, so no safety gate; reviews report fluctuating latency |
| SRT Toolkit Pro, Stream to Studio, SmartPTZ | no manual ISO or shutter documented | little documented | no reason to prefer over Blackmagic Camera |
| iRTSP | manual ISO and shutter | RTSP, not SRT | would need a new receiver input, unknown latency |

None of these was installed or run; the table is from their store pages, sites and source.

The sections below are the first version of the plan. They now describe the fallback: our own app and the receiver changes that go with it.

## The problem

About 800 ms from lens to ATEM by eye, with good WiFi. The budget is the ATEM's audio delay of 8 frames: 333 ms at 24 fps. Blackmagic Camera works but its stream cannot be tuned. Moblin can be tuned but behaves inconsistently.

Signal strength and speed are not what sets this latency. Almost all of it is delay that the software adds on purpose or by design, at fixed points in the chain. That is good news: it can be removed, but only by owning both ends.

## Where the time goes today

| Stage | Delay | How I know |
|---|---|---|
| iPhone: camera pipeline, stabilisation, encoder, app | unknown | not measurable from outside the app |
| SRT buffer | 120 ms or more | measured, see below |
| Receiver waits for the next frame before it calls a frame complete | 1 frame, 42 ms at 23.98 fps | by design, `receiver/airfeed.c:208` |
| Decode | a few ms | estimate |
| Wait for the display refresh, Windows compositor | 1 to 3 refreshes, 17 to 50 ms at 60 Hz | estimate |
| ATEM input re-sync and conversion | 1 to 2 frames | estimate, Blackmagic publishes no figure for the Mini |

Measured in this session (Linux container, libsrt 1.5.3, both ends on one machine, 8 Mbit/s):

- SRT holds every packet for the full buffer time even when nothing is lost. Buffer 120 ms gave a 120.3 ms median delay, buffer 20 ms gave 20.3 ms.
- The larger of the two sides' settings wins. Listener 20 and caller 500 gave 500, and the other way round too. So if the camera app asks for more than the receiver's 120 ms, the receiver cannot lower it. Blackmagic's config format has no latency field.
- Below about 20 ms the buffer stops shrinking (asked 5 ms, got a 14 ms median).
- With 2% random packet loss over 20 s: buffer 20 ms left 18 gaps, 40 ms left 1, 120 ms left 1. So on a link with almost no round trip time, 40 ms repairs as well as 120 ms. Real WiFi has a longer and less steady round trip, so this is a best case.
- One SRT connection carries messages in both directions. Sparse messages on the return path were sometimes late by 200 to 300 ms after a loss, so anything urgent sent back must be repeated, not sent once.

So the receiver side adds at least 160 ms today before the display and the ATEM, which is half the budget at 23.98 fps and all of it at 50 or 60. The other 500 to 600 ms is either inside the phone app or a larger SRT buffer the app asked for. The receiver prints which when the camera connects (`camera connected, SRT buffer N ms`).

## Approaches considered

1. **Own iPhone app plus a matching receiver (recommended).** Every delay in the table becomes ours to set. Costs: needs Xcode, an Apple developer account, and the most work.
2. **Fork Moblin.** MIT licence, already has camera controls and SRT. But it is a large app built for streaming over mobile networks: its own SRT implementation by default and adaptive bitrate switched on by default (both read from its source). Finding why it is inconsistent means learning that codebase. Useful as reference code, not as a base.
3. **Larix Broadcaster.** SRT buffer is settable, so it would remove one stage. It still sends a keyframe only on a timer, still needs the next-frame wait, and its camera control is weak. Good only as a 20 minute benchmark.
4. **NDI HX camera apps or WebRTC.** Both are low latency, but neither lets the receiver refuse a damaged frame, and WebRTC hides damage by design. That breaks the one hard rule.
5. **Keep the latency and delay the sound instead.** The ATEM stops at 8 frames. More would mean routing the microphones through the laptop, which reverses an earlier decision, and a camera half a second behind the others is hard to cut to. Kept as the fallback if approach 1 misses the budget.

## Target

| Stage | Target | Confidence |
|---|---|---|
| iPhone camera pipeline at 50 or 60 fps, stabilisation off | 20 to 50 ms | low, the riskiest number in the plan |
| Encoder, one frame in, one frame out | about 10 ms | medium |
| SRT buffer | 40 ms, try 20 to 30 | measured for a perfect link only |
| Frame completion wait | 0 | high |
| Decode | about 5 ms | medium |
| Display | 17 to 33 ms | low until measured |
| ATEM | 17 to 33 ms | low until measured |
| **Total** | **roughly 110 to 180 ms** | |

That fits a 25 or 30 fps ATEM standard with margin and 23.98 easily. A 50 or 60 fps standard is borderline. Running the camera and the laptop's HDMI at 50 or 60 even when the ATEM is at 25 or 30 halves every per-frame delay.

## iPhone side: a new app in `ios/`

Swift, Apple frameworks, and libsrt as the only outside dependency.

- **Capture.** `AVCaptureSession` with a video data output at 1080p, 8 bit Rec.709, frame rate locked to a multiple of the ATEM standard. Late frames are discarded, never queued.
- **Stabilisation.** Off by default, since the phone is on a gimbal or monopod. Apple documents a "low latency" mode that adds no delay and crops the picture; offer it as an option. Never the cinematic modes, which Apple says add much more delay.
- **Manual control.** ISO, shutter, white balance, focus, zoom, lens choice, exposure lock, all through `AVCaptureDevice`. These are public APIs I know from memory; I will check each against the SDK when Xcode is available.
- **Encoder.** VideoToolbox H.264 in low-latency mode (`kVTVideoEncoderSpecification_EnableLowLatencyRateControl`), which Apple describes as one frame in, one frame out with no reordering. A keyframe is made when the receiver asks for one, plus a rare timed one as a safety net. Today recovery after a loss waits up to a second for the next timed keyframe.
- **Transport.** Stay on SRT, phone calls the laptop, buffer 40 ms on both ends. Replace MPEG-TS with a small header of our own on each packet: frame number, packet index and count, keyframe flag, capture time. The receiver then knows a frame is complete the moment its last packet arrives.
- **Return path on the same connection.** Receiver to phone: "send a keyframe" (repeated until one arrives), clock sync replies, and LIVE or BLACK status, so the operator sees on the phone whether the feed is on air. Tally and remote control can use the same path later.
- **Staying alive.** Reconnect forever without a tap, screen kept awake, camera interruptions (phone call, app in background) and heat state shown on screen.

## Receiver side: changes to `receiver/airfeed.c`

The safety gate stays as it is. The work is around it.

1. **Stage timing in the status line**: received, decoded, shown. With clock sync from the phone this becomes a live lens-to-screen number, and a frame older than a set age can be refused outright.
2. **Second input format** next to MPEG-TS: our header, frame complete on its last packet. MPEG-TS stays so Blackmagic Camera and Larix still work for comparison.
3. **Keyframe request** whenever the gate closes.
4. **SRT buffer default 40 ms** instead of 120.
5. **Display path**: measure first. Likely changes are matching the HDMI refresh rate to the camera, a shorter present queue and exclusive full screen. Only what the measurement justifies.
6. **A test sender** (`receiver/send.c`, libsrt and libavcodec) that speaks the new format and answers keyframe requests. It lets `test.sh` check the new path on Mac, Linux and Windows without an iPhone, and it is the reference the Swift code is written against.

Left alone unless a measurement says otherwise: software decoding, 8 bit only, HEVC, Apple's long-term reference frames.

## Order of work

| Step | What | Who can verify it |
|---|---|---|
| 0 | Read the `SRT buffer N ms` line for Blackmagic Camera and Moblin. Feed the receiver from the laptop itself with a clock and photograph it, to get the receiver, HDMI and ATEM share alone. No code, about 20 minutes. | you |
| 1 | Receiver items 1 to 4 and 6, with `test.sh` extended: zero damaged frames as now, recovery time after a loss, sender-to-shown delay. | me, here and on the GitHub Windows runner |
| 2 | Throwaway iPhone app: camera, low-latency encoder, our format, fixed address, no controls. It prints its own capture-to-send delay. Clock photo through the ATEM. **Decision point**: if the phone alone is too slow, no receiver work helps and we go to approach 5. | you, on the phone. I can only check that it compiles, on a GitHub macOS runner |
| 3 | The real app: controls, reconnect, on-air status, interruptions. | you |
| 4 | Display path and ATEM: refresh rates, colour range, present queue. | you, I change code from your numbers |
| 5 | Soak: an hour walking, several hours standing, phone heat, laptop interruptions. README for each device. | you |
| later | Tally, remote control, focus aids, HEVC, hardware decoding. | |

Step 1 needs nothing from you and can run while Xcode installs.

## Riskiest assumptions and the cheapest test of each

| Assumption | Test |
|---|---|
| The iPhone camera pipeline delivers a frame within 20 to 50 ms | step 2, the app prints it |
| A 40 ms SRT buffer survives the real WiFi | step 2, receiver loss counters during a walk |
| iPhone WiFi has no regular pauses. Apple devices leave the WiFi channel briefly for AirDrop's radio link, reported as rhythmic latency spikes | step 2 with AirDrop off, and the router on 5 GHz channel 149 (US) or 44 (EU), which those reports name as a fix |
| libsrt builds for iOS without trouble | first hour of step 2. If not, a small UDP protocol with resend replaces SRT on both ends |
| Low-latency encoding gives usable picture quality at 8 Mbit/s | step 2, by eye on the ATEM |
| The display and the ATEM add only 2 to 4 frames | step 0 |
| The phone runs for hours without overheating | step 5 |

## What I need from you

1. Go or no go on approach 1.
2. The ATEM's video standard, the iPhone model and its iOS version.
3. Xcode on the Mac, and whether you have a paid Apple developer account. As far as I recall, with a free account an installed app stops working after 7 days and must be reinstalled from Xcode; with the paid one it lasts a year.
4. Which control Blackmagic Camera lacks for you, so the new app is sure to have it.
5. Whether the 800 ms was through `airfeed.exe` or the ffmpeg test rig, and the `SRT buffer` number if you saw it.
