AirFeed project brief

This file is the standing context for the AirFeed project. Read it fully at the start of every session. The design, architecture and technology choices are yours to research, propose and justify with me. This file only gives you the goal, the constraints, the environment and the way I want to work.

GOAL

I want to use an iPhone as a wireless camera into a Blackmagic ATEM Mini Pro ISO over WiFi. The camera side should offer Blackmagic Camera level manual control, either by integrating with the Blackmagic Camera app or by something else if you can make the case for it. The video transmission should be efficient, low latency and dependable enough to sit in a live production.

HARD CONSTRAINTS

The ATEM Mini Pro ISO accepts video only on its HDMI inputs and has no network video input, so whatever we build must end as an HDMI signal into the ATEM. I have a Windows laptop with an HDMI port that can act as the receiver and sit between the network and the ATEM, and I am open to other receiver hardware if you find a clearly better option. The ATEM output may go to a live stream at any moment, so glitched, frozen or garbage frames must never reach it.

ENVIRONMENT

Claude Code runs on my MacBook Air with Apple Silicon. The target receiver is a Windows laptop. You cannot test on Windows or on a real iPhone and ATEM, so never claim anything is verified on hardware you have not touched. State clearly in every summary what you verified here and what I still need to test. If a Windows build is needed, propose how to produce it. Any iPhone code must build in Xcode on this Mac.

WHAT I KNOW AND DO NOT KNOW

Reports say Blackmagic Camera for iOS 3.2 can stream SRT to a custom server. Treat that as a lead to verify, not a fact. I do not know what it actually sends, including codec, resolution, frame rate, audio and whether it connects out to a receiver or waits for one. I do not know the real latency or quality achievable over my WiFi, whether the ATEM input exposes audio over HDMI, or how Windows will handle color range over HDMI into the ATEM. Find out what you can by research, and flag what only hardware testing can answer.

PRIORITIES

Reliability first, then low latency, then image quality, then extra features. Features such as tally, remote camera control or on-phone monitoring tools are welcome ideas but should come after the core path works.

HOW I WANT TO WORK

Start by brainstorming and researching, not coding. Lay out the realistic approaches with their tradeoffs, recommend one, and list the riskiest assumptions along with the cheapest way to test each. Wait for my decision before building anything real. Throwaway prototypes to answer a specific question are fine. Once we have chosen a direction, work in small verifiable steps, commit often, keep dependencies few, and check real documentation or run the thing instead of recalling flags and APIs from memory. Ask me before any decision that could waste hours if wrong, otherwise keep moving. Keep this file updated with decisions made, assumptions disproven and open questions, and keep a README with exact setup steps for each device.

DECISIONS MADE (2026-10-03)

Software only. No hardware decoders, wireless HDMI kits or docks. The receiver is the Windows laptop on Ethernet to the router, so only the iPhone is on WiFi. No audio travels over the stream; programme audio goes into the ATEM directly. When the feed is lost the receiver holds the last good frame for a short adjustable time, then shows black until a clean keyframe arrives.

Camera candidates in order: Blackmagic Camera app over SRT, then Larix Broadcaster (tunable SRT latency, weaker camera control), then our own iPhone app. Later on 2026-10-03 I asked for the Windows receiver to be started while the hardware tests run: build the base app, then pause and wait for the test results. The camera side is still undecided and nothing is to be built for it until I pick a direction after the latency result.

STATE ON 2026-12-11

I reported about 800 ms from lens to ATEM with the iPhone on WiFi and the receiver on Ethernet, with good signal. Blackmagic Camera has great camera control but almost nothing to tune in its stream. Moblin can be tuned more but is inconsistent and does not work well. The 800 ms was an estimate by eye, not a measurement. The ATEM runs 1080p24, so the budget is 333 ms. I have no Apple developer account and do not want our own iPhone app unless it is necessary. I asked for a plan to rework both the receiver and the iPhone side. The plan is in PLAN.md: our own iPhone app, SRT kept with a 40 ms buffer, our own packet header instead of MPEG-TS, keyframes on request over the same connection. After my answers the plan was revised: keep Blackmagic Camera, change only the receiver, measure what the app itself adds, and treat our own app as the last resort. Later the same day I said I do not need camera control: an app with the settings to make it low latency is generally enough. So the app is to be chosen by a measured comparison of Blackmagic Camera, Larix Broadcaster and Moblin through the receiver. It is a proposal. Nothing is to be built until I say go.

FINDINGS SO FAR

Latency budget. The ATEM Mini Pro spec sheet gives an audio delay of up to 8 frames, on the two analog mic inputs only. Because audio comes from the ATEM, that is the whole lens to ATEM budget: 320 ms at 1080p25, 267 ms at 1080p30, 160 ms at 1080p50, 133 ms at 1080p60. Beyond that lip sync needs a delay in front of the ATEM.

Blackmagic Camera. The 3.2 release notes confirm streaming to custom SRT servers. Blackmagic publishes the config format as "Streaming XML File Format" (January 2026, documents.blackmagicdesign.com/DeveloperManuals/StreamingXMLFileFormat.pdf), written for ATEMs and cameras and not naming the phone app: each profile has config elements with required resolution ("1080p") and fps attributes and an optional codec ("H264" or "H265"), and a service may carry a key. There is no field for SRT latency. The low-latency flag and keyframe interval come only from an unofficial blog (glyph.sh). Version 3.3 adds ATEM tally and camera control, but only through the ProDock over HDMI, which is hardware and out of scope.

First try on the real iPhone (2026-10-03). The first config file, written from the blog (resolution "HD", no fps, our own profile names), imported without complaint, but the app offered only the qualities Streaming Low, Medium and High, and the stream did not connect to the laptop on the same network. Why it did not connect is not known yet. The config now follows the Blackmagic document, uses those three names and sets 8, 5 and 2.5 Mbit/s, which differ from the app's defaults, so a capture shows whether the app uses the file.

First real capture (2026-10-03, guided test on the laptop, iPhone on WiFi, 138 s of which 113 s walking). The stream connected with the config in Blackmagic's format. What the app sent: H.264 Main profile level 4.0, 1920 x 1080, 23.976 fps, 8 bit 4:2:0, BT.709 limited range, one slice per frame, no B-frames, an IDR every 24 frames (1.001 s), 7.97 Mbit/s. So the app takes the bitrate from the file (8 Mbit/s for Streaming High), ignores the file's keyframe interval of 2 s and its fps values, and uses the frame rate set in the app. WiFi where I walked: no frame lost, no stall of half a second or more, no reconnect. OBS was streaming from the same laptop during the test and the laptop was on battery.

Latency through the test rig: about 0.6 to 0.8 s, against a budget of 334 ms at 23.98 fps. I saw about a second by eye. The rig's clock stayed blank (a bug, since fixed), so Claude measured it another way: the second-display half of each screenshot matches exactly one frame of the capture, and the console line printed right after each screenshot shows up on camera 22 frames later, in all three. That is 0.92 s for latency plus the time to save the screenshot, which is not known and estimated at 0.1 to 0.3 s. How much of it is the app and how much the rig (ffmpeg relay and ffplay) is not known; the receiver should remove most of the rig's share and prints the SRT buffer the app negotiates.

Receiver against the real video: the capture replayed over SRT through receiver/airfeed on the Mac gave 3324 of 3325 frames, each identical to a reference decode (the last frame is never completed). The capture was repackaged by the rig's ffmpeg, so this confirms the app's video (keyframes, 8 bit, one slice) but not its own MPEG-TS packaging.

Safety gate, verified on the Mac only with a synthetic 720p50 H.264 stream over real SRT with simulated loss. The gate uses SRT packet sequence numbers to spot packets lost for good, passes only whole frames, and after a loss waits for the next IDR. Every decoded frame was compared by MD5 with the clean original. Without the gate 37 to 50 damaged frames were shown per 30 s run. With the gate, zero in every run. Recovery took up to one keyframe interval (longest gap 440 ms with 1 s keyframes). Known gaps in the prototype: H.264 only, and it ignored sequence number wrap.

SRT recovers outages by delivering late. Seven 300 ms outages cost only three packets; the rest were retransmitted after each outage, so they arrived late but intact. The receiver therefore needs a lateness rule as well as a damage rule, or latency grows after every outage.

SRT's own delay, measured 2026-12-11 in a cloud Linux container (libsrt 1.5.3, both ends on one machine, 8 Mbit/s, a throwaway program not kept in the repository). SRT holds every packet for the whole buffer time even with no loss: buffer 120 ms gave a 120.3 ms median, 20 ms gave 20.3 ms. The larger of the two sides' settings wins, in both directions (20 against 500 gave 500). Asking for 5 ms gave a 14 ms median, so about 20 ms is the floor. With 2% random loss over 20 s, buffer 20 ms left 18 gaps, 40 ms left 1, 120 ms left 1; the round trip time was near zero, so this is a best case. One SRT connection carries messages both ways; sparse messages on the return path were sometimes 200 to 300 ms late after a loss. So the receiver's default of 120 ms costs 120 ms on every frame, and a camera app that asks for more cannot be overruled.

The receiver can switch its side of the SRT buffer off (SRTO_TSBPDMODE off on the listener), measured the same day in the same setup: a sender asking for 500 ms was delivered with a 14 ms median delay and every packet still arrived under 2% and 5% loss, but out of order after each loss (92 and 309 jumps in the sequence numbers in 20 s) and up to 315 ms late. So this needs a reorder window in the receiver. Tested with libsrt as the sender, not with the Blackmagic app.

Blackmagic's Streaming XML document, read in full on 2026-12-11. It defines only: service name, key, customizable-url, servers with name, url and an srt-extensions block holding a stream-id, profiles with config (resolution, fps, optional codec), bitrate, audio-bitrate (128 kbit/s only) and credentials. It has no latency, keyframe interval or low-latency element; those two lines in our file came from the blog. It says a config with fps 30 covers 23.98, 24, 25, 29.97 and 30.

Existing apps checked on 2026-12-11 from their pages and source, none run. No app was found with both full manual camera control and a tunable low-delay stream. Larix Broadcaster: settable SRT latency and a video only mode, but no manual ISO, shutter or focus found; its maker says the app holds about 16 frames to line up sound and picture (about 250 ms at 30 fps) and that iOS stabilisation adds significant delay. NDI HX Camera is not SRT and reviews report fluctuating latency. Whether Blackmagic Camera holds frames in a similar way is not known.

More on the apps (2026-12-11, read, not run). Larix free streams 30 minutes, 30 more with an overlay, then stops; Premium is 9.99 dollars a month or 119 a year. Moblin issue 414 reports glass-to-glass and send-side delay growing over multi-hour SRT streams until Moblin is restarted, names a send queue that drains too slowly, and was closed as not planned; a merged change mentions a one-time switch of streams with latency under 1000 ms from Moblin's own SRT code to the official one. Stream to Studio is free but lists 120, 60, 50, 30 and 25 fps, not 24. SRT Toolkit Pro (12.99 dollars) documents caller and listener mode but no latency setting. Forum reports put NDI and webcam apps over WiFi at 0.25 to 1 s. No source gives a measured delay for any of these apps, so only a test can rank them.

Where the 800 ms goes is only partly known. Known: the SRT buffer (120 ms or whatever larger value the app asked for) and one frame of waiting in the receiver. Not measured: the phone app's share, the display path on Windows, the ATEM's input processing.

Research for the plan (2026-12-11, sources read, nothing run). Apple's WWDC21 session 10158 describes a VideoToolbox low-latency mode for H.264, one frame in and one frame out, enabled with kVTVideoEncoderSpecification_EnableLowLatencyRateControl; whether it covers HEVC was not confirmed. Apple's documentation says the lowLatency stabilisation mode adds no delay and reduces the field of view, and that cinematic stabilisation adds much more delay than standard. Moblin is MIT licensed; its source shows its own SRT implementation as the default and adaptive bitrate on by default; its default SRT latency was not found. Blackmagic publishes no input-to-output delay for the ATEM Mini. Reports describe rhythmic WiFi latency spikes on Apple devices from AirDrop's radio link (AWDL), with router channel 149 (US) or 44 (EU) on 5 GHz named as a workaround.

This Mac. Homebrew ffmpeg has no SRT support; the small srt package is installed and provides srt-live-transmit. Xcode is not installed, only the Command Line Tools, so no iPhone builds are possible yet. Git has no user name or email configured.

WINDOWS TEST RIG

windows/airfeed.ps1 (started with airfeed.cmd) does setup and one guided test: test pattern, capture, latency clock with automatic screenshots, then a free walk that ends on Enter. No sound; I asked for the spoken cues and fixed positions to be removed. The report lists every stall with its time of day, and the listener starts again by itself after a broken connection. It is a test rig built on ffmpeg and ffplay with no safety gate, not the production receiver. A GitHub Actions job on a Windows runner checks that it parses, that setup runs and that a quick guided test receives a synthetic SRT stream. The first version ran on the real laptop as far as importing its config into the app; no stream has arrived there yet.

RECEIVER

receiver/airfeed.c, one C file on libsrt, libavcodec and SDL3. It does its own small MPEG-TS parsing instead of using libavformat. Reasons: the gate needs to know exactly which TS packets belong to which frame, and as far as Claude recalls FFmpeg's MPEG-TS code (not measured here), libavformat adds a second frame of delay through its parser and without the parser splits frames above 200 KB.

The gate has three lines of defence: a jump in SRT packet sequence numbers (31 bit wrap handled), a jump in the TS continuity counter, and the decoder's own damage flags. After any of them nothing is shown until the next H.264 IDR or HEVC IRAP frame. The lateness rule is a one frame mailbox between the receive thread and the display loop: frames are never queued, so a burst of late frames after an outage cannot add delay. The display loop presents on vsync, holds the last good frame for -hold ms (default 500), then draws black.

Known limits, each marked in the code with a ponytail comment: one frame of delay because a frame is complete only when the next begins (could finish early on a PES length), 8 bit 4:2:0 only, software decoding, no recovery point or intra refresh support, PSI tables longer than one TS packet ignored, SRT messages must hold whole TS packets, one PES must hold one frame. A capture file from the guided test will show whether the Blackmagic app breaks any of these.

receiver/test.sh is the check: a 20 s clip through real SRT with a lossy relay, every shown frame compared by MD5 with the clean original, H.264 and HEVC, clean, 5% random loss and 1.5 s outages. Zero damaged frames in every run. With all three defences switched off in a scratch copy the same check reported 24 damaged frames, so it does detect damage. It passes on this Mac and on a GitHub Windows runner against the Windows build (.github/workflows/receiver.yml, MSYS2 UCRT64), which also publishes the bundle as the artifact airfeed-receiver-windows (84 files, 126 MB). Nothing about the receiver has run on the real laptop, with the iPhone, or into the ATEM.

ASSUMPTIONS DISPROVEN

None yet.

OPEN QUESTIONS

What the Blackmagic Camera app really sends: codec, frame rate, keyframe spacing, whether it calls out or listens, how it reconnects, and above all its latency (experiments 1 and 2 in the README). Which iPhone model. The ATEM's video standard, and whether the mics use the ATEM's 3.5 mm jacks. How Windows HDMI arrives at the ATEM: colour range, refresh rate lock, HDCP (experiment 3). WiFi behaviour where the camera will stand, and whether the laptop runs for hours without interruptions. From 2026-12-11: whether the 800 ms was seen through airfeed.exe or the test rig. What SRT buffer the Blackmagic app asks for (run the receiver with -latency 20 and read the line). How much delay is inside the Blackmagic app, whether stabilisation, a LUT or the frame rate change it, and whether it marks the end of a frame in its stream. How long the iPhone's own camera pipeline takes from light to a frame in the app, which decides whether the budget can be met at all. Whether a 40 ms SRT buffer survives the real WiFi. Whether Xcode and an Apple developer account are available. For the receiver: whether the Blackmagic app's stream fits its assumptions (whole TS packets per SRT packet, one frame per PES, real keyframes, 8 bit), whether software decoding keeps up on the laptop, and how full screen on the second display behaves.
