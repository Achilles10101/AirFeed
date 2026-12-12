# AirFeed

iPhone as a wireless camera into an ATEM Mini Pro ISO: iPhone over WiFi (SRT) to a Windows laptop, laptop over HDMI to the ATEM. Software only.

**Status: the receiver's own delay has been cut (SRT buffer off, frames finished early, later pick-up before each refresh); in tests on one machine it went from about 131 ms to about 28 ms before the display. The app's share of the roughly 800 ms seen by eye is not measured yet.** Which iPhone app to use is decided by the comparison below. Decisions and findings are in `CLAUDE.md`, the plan in `PLAN.md`.

The new receiver has not run on the Windows laptop, with an iPhone or into the ATEM. Each section below says what was verified and where.

## Mac (done)

Installed: Homebrew `ffmpeg` (no SRT support in this build) and `srt` (adds `srt-live-transmit`). Nothing else is needed for the experiments.

## Mac alternative: what the Blackmagic Camera app sends, and how late

Same questions as the Windows test, answered on the Mac, with SRT loss statistics the Windows rig cannot give. Needs the iPhone and this Mac on the same WiFi. About 15 minutes.

1. On the Mac, in this folder: `experiments/capture.sh`. It prints the address it listens on. If that is not `192.168.0.207:9000`, edit the `<url>` in `experiments/airfeed.xml` first.
2. AirDrop `experiments/airfeed.xml` to the iPhone and save it to Files.
3. In Blackmagic Camera (3.2 or later), open the settings, find the streaming section and import the file as a custom service. The exact menu names are unverified; they come from a blog.
4. Choose service "AirFeed Mac", quality "Streaming High". Use the recording settings listed in the Windows section below. Start streaming.
5. A window titled AirFeed opens on the Mac with the camera picture.
6. Open `experiments/clock.html` in a browser on the Mac. Put it beside the AirFeed window and point the iPhone at the clock so the AirFeed window shows the filmed clock.
7. Take three screenshots a few seconds apart (Cmd+Shift+3).
8. Let it run for a minute, walk around the room with the phone, then stop the stream on the phone and press Ctrl-C in the terminal.
Then tell Claude: iPhone model, app version, anything the app asked for or complained about (stream key, errors), where the screenshots are, the ATEM's video standard, and how the microphones reach the ATEM.

Captures land in `experiments/captures/` (not committed).

## Windows laptop: all hardware tests in one guided run

`windows/airfeed.ps1` is a test rig, not the production receiver. It has no safety gate, so do not put it on a live programme.

### Setup, once (about 10 minutes)

1. Download https://github.com/Achilles10101/AirFeed/archive/refs/heads/main.zip on the laptop and unzip it.
2. Connect the laptop to the router by Ethernet.
3. Double-click `windows\airfeed.cmd` and choose 1. It installs ffmpeg with winget if needed, opens UDP port 9000 to your local network (Windows asks for permission), and writes `windows\airfeed-windows.xml` with the laptop's address.
4. Get that XML onto the iPhone (email, iCloud Drive or OneDrive) and save it in Files.
5. In Blackmagic Camera (3.2 or later) import the file as a custom streaming service. Choose service "AirFeed Windows", quality "Streaming High". The app offers only Streaming High, Medium and Low; the file sets them to 8, 5 and 2.5 Mbit/s.
6. Recording settings in the app: 1080p, frame rate equal to the ATEM's video standard, codec H.264, colour space Rec.709. Not 4K, Apple Log or HDR. These are reasoned, not tested: the report shows what the app really sent.
7. Do not start streaming yet. Nothing listens until the guided test asks for the stream, so an earlier start fails.
8. Connect the laptop's HDMI output to an ATEM input and put that input on programme. In Windows display settings choose Extend, 1920 x 1080, scale 100%, refresh rate equal to the ATEM's video standard, HDR and Night light off.

### Guided test

Choose 2 in the menu. All prompts are on the laptop screen; there is no sound.

| Time | What happens | What you do |
|---|---|---|
| start | asks for the ATEM recording | start recording on the ATEM, press Enter |
| 15 s | test pattern on the ATEM output | nothing |
| until connected, at most 10 min | waits for the iPhone and shows the address it listens on | start the stream in Blackmagic Camera |
| 25 s | clock on the laptop screen, three automatic screenshots | point the iPhone at the clock |
| as long as you like | free walk | walk around filming, then press Enter on the laptop and stop the stream and the ATEM recording |

It then prints a report and saves everything in `windows\captures`. Send back `report-*.txt`, the three `latency-*.png` screenshots and the ATEM recording.

What each part answers: the pattern on the ATEM recording gives colour range. The report gives codec, frame rate, keyframe spacing and lost frames. The screenshots give latency (clock minus filmed clock), which includes a small relay inside the laptop, so treat it as an upper bound. The ATEM recording shows what a viewer would have seen.

Dead zones: the report lists every stall (no video arriving for half a second or more) with the time of day it began and how long it lasted, so note the time on the phone in spots you care about. If the connection breaks completely the laptop listens again by itself and counts it; a stall that ends without you touching the phone means the app reconnected on its own.

If the app cannot connect: on the iPhone, Settings, Privacy & Security, Local Network must have Blackmagic Camera switched on; the iPhone must be on the same network's WiFi, not a guest network or mobile data; the server address in the app must be the one the test prints; and if Windows asked whether to allow ffmpeg, the answer must have been Allow.

Phase lengths, port, SRT buffer, bitrates and the stall threshold are knobs at the top of the script. `airfeed.cmd -Run test -Quick` does a dry run with 3 second phases.

Verified by an automated check on a GitHub Windows machine with a synthetic stream: the script parses, setup runs, the guided test receives SRT and produces its report, and the clock digits appear in the screenshot (they were blank in the first run on the real laptop). Not verified anywhere: the real laptop, the iPhone app accepting the config file, the pattern and video actually appearing on the ATEM display, restarting the listener after a broken connection, and the winget install.

## Windows laptop: the receiver

`receiver/airfeed.c` is the receiver meant for live use: it listens for the camera's SRT stream and shows it full screen on the display that feeds the ATEM. A frame is shown only if all of it arrived and it decoded cleanly. After any loss it shows nothing new until the next keyframe: the last good frame is held for half a second, then the screen goes black.

### Run it

1. Do the setup in the section above once. It opens UDP port 9000 and writes the iPhone config; the receiver uses the same port.
2. On https://github.com/Achilles10101/AirFeed/actions/workflows/receiver.yml open the newest run with a green tick and download the artifact `airfeed-receiver-windows` (you must be signed in to GitHub). Unzip it.
3. With the ATEM display connected and set up as in the section above, double-click `airfeed.exe`. The second display goes black and a console window shows `waiting for the camera`.
4. Start the stream in the camera app. The console prints one status line per second, explained below.
5. Press Q with the video window selected, or close the console, to stop.

Options, from a command prompt, with their defaults: `airfeed.exe -port 9000 -latency 0 -reorder 60 -maxlate 150 -early 1 -hold 500 -display 2 -hz 0 -latch 1`.

- `-latency 0` switches SRT's own buffer off on the laptop, whatever the camera app asks for. A lost packet is then waited for in the receiver for up to `-reorder` ms. `-latency 120` gives the old behaviour: SRT holds every frame for 120 ms, or for what the app asks if that is more.
- `-maxlate` is how far behind live a frame may be when it arrives in a burst after an outage. Later ones are not shown.
- `-early 1` finishes a frame on its last packet when the stream marks it, instead of waiting for the next frame. The receiver switches this on by itself only after 48 frames in a row prove the marking, and only for H.264 with one slice per frame.
- `-hold` is how long the last good frame stays before black.
- `-display 0` gives a window instead of full screen.
- `-hz 24` puts the display into exclusive full screen at 24 Hz (whole numbers only). `0` leaves the display mode alone.
- `-latch 1` picks up the newest frame as late as possible before each refresh. `-latch 0` is the old behaviour.
- `-dump file.ts` also writes the stream exactly as received, with arrival times in `file.ts.idx`.

### What the console tells you

At start: `display mode: 1920 x 1080 at 60.000 Hz`, `refresh measured: 16.67 ms`, and on Windows `vblank: following the output's refresh`. If the last one says `timing by present and the clock` instead, the late latch is working less exactly; tell me.

When the camera connects: `camera connected; its SRT latency setting is N ms, not used`. N is what the app asked for. A little later, with some apps: `frame ends are marked`. That line means one frame less of waiting.

Every second, one line like this (the numbers here are made up to show the layout):

`LIVE  24 shown/s | passed 240, withheld 0, late 0, losses 0 | frame in 9.1, end wait 0.2, decode 3.0 ms | late avg 4 max 11 ms | sound ahead n/a | SRT: rtt 3 ms, lost on WiFi 0, not recovered 0, buffer 0 ms | display wait 6.0/14.1, show 8.2/9.0, in receiver 27/41 ms | refresh 16.67 ms by vblank/vsync/clock 60/0/0, present blocked 7.9/8.3, latch margin 3.0, missed 0`

- `withheld` counts frames the gate did not show, `late` the ones dropped from a catch-up burst, `losses` how often a packet was given up.
- `frame in` is the time from a frame's first to its last packet, `end wait` from the last packet until the frame was known to be whole (about one frame period unless frame ends are marked), `decode` the decoding time.
- `late avg` and `max` say how far behind the stream's best arrival time of the last four seconds the frames came in. It shows WiFi jitter and outages.
- `in receiver` is the average and worst time from a frame's first packet until it was handed to the display. This is the receiver's whole share of the latency, apart from what Windows and the HDMI output add after it.
- `display wait` and `show` split the display part. `latch margin` is how long before the refresh the frame is picked up, `missed` how many frames came one refresh too late because of it.
- `sound ahead` is `n/a` unless the app sends sound. It is the stream's own sound against picture offset.

### Compare latency: Blackmagic Camera, Larix Broadcaster and Moblin

Same receiver, same clock, one app after the other. This picks the app by measurement. The menu names for Larix and Moblin below are from memory of the apps and their pages and may differ. The free Larix streams 30 minutes, then 30 more with an overlay, then stops.

1. On the laptop open `experiments\clock.html` (from the unzipped repository) in a browser on the main screen. Start the receiver by double-clicking `airfeed.exe`. Note the laptop address the test rig printed.
2. **Blackmagic Camera.** Switch stabilisation off and any LUT off. Start the stream. The receiver console prints `camera connected; its SRT latency setting is N ms, not used`. Note N, and one status line with its `in receiver` numbers.
3. Point the iPhone at the clock so the second display shows the filmed clock. Press Win+PrtScn three times a few seconds apart (it captures both displays into Pictures\Screenshots). Latency is the clock on the main screen minus the filmed clock on the second display. Stop the stream.
4. **Larix Broadcaster.** Install it and allow camera, microphone and local network access. Gear icon, Connections, New connection: Name `AirFeed`, URL `srt://<laptop address>:9000`, Mode `Video only`, SRT sender mode `Caller` (also called Push), latency `20`, everything else empty. Save and tick the connection. Gear icon, Video: back camera, 1920 x 1080, 24 fps if offered (note what you chose), bitrate 8000 kbps, keyframe every 1 s, H.264, adaptive bitrate off, stabilisation off if there is such a setting. Press the record button and repeat steps 2 and 3 (note N, three screenshots).
5. **Moblin.** In the stream's settings: URL `srt://<laptop address>:9000`, SRT latency `20`, adaptive bitrate off, SRT implementation `Official` if the app shows that choice, 1920 x 1080, 24 fps, H.264, 8 Mbit/s. Go live and repeat steps 2 and 3.
6. Leave the best of the three streaming for 30 minutes and take three more screenshots, to catch delay that grows over time.
7. Optional, in each app: if it offers 48 or 60 fps, one more screenshot at that rate.

Send back the screenshots, the N and one status line for each app. If you can, also run the best app once with `airfeed.exe -dump app.ts` for a minute and send `app.ts` and `app.ts.idx`: they show whether that app marks frame ends and how it packs its stream. None of this has been run; the clock page was only used on the Mac.

**On the Mac receiver** the same steps work with these changes: open `experiments/clock.html` in a browser on the MacBook's own screen, start `Start AirFeed.command` instead of `airfeed.exe`, use the address it prints, and take screenshots with Cmd+Shift+3 (it saves one picture per display on the Desktop; keep each pair together). For a dump, start it from Terminal in the AirFeed folder: `"./Start AirFeed.command" -dump app.ts`.

### Build and check it yourself

`cd receiver && make test`. This builds the receiver and the test sender `tssend`, then runs `test.sh`: 50 scenarios, each a known clip sent through real SRT and a relay that drops, delays or cuts packets. Every frame that would be shown is compared with the original, and the delay from sending a frame to showing it is measured. It takes about six minutes. `SCENARIOS=adv ./test.sh` runs only one group (`classic`, `new`, `adv`, `delay`, `loss`, `outage`, `clean`, `sender`). It needs `ffmpeg`, `srt` (for `srt-live-transmit`), `sdl3` and `python3`. The Windows build is made by `.github/workflows/receiver.yml` with MSYS2 and runs the same suite.

### What is verified

In a cloud Linux machine, on one machine over real SRT, with synthetic H.264 and HEVC clips and the real Blackmagic capture from October:

- Zero damaged frames shown in all 50 scenarios: clean link, 2 and 5% random loss, loss in bursts, 1.5 s outages, delay and jitter, both SRT delivery orders, streams built to mislead the early finish, gaps the SRT sequence numbers do not show, and unusual but legal packaging (split PES headers, frames spread over two PES). The suite fails when a defence is switched off in a scratch copy (24 to 499 damaged frames, depending on which), so it can fail.
- An independent review found two kinds of legal packaging that got damaged frames past the gate (98 to 322 per 10 s clip). Both are fixed and are now in the suite; the receiver from before the fix fails those scenarios.
- Reconnect, tried by hand: a sender killed and started again was picked up in about 0.3 s without a fast-forward; a second sender was turned away while the first was live.
- Delay from sending a frame to the moment it would be shown, median, 1080p24 at 8 Mbit/s: 131 ms with the old default (`-latency 120`), 28 ms with the new one. A sender asking for 500 ms: 511 ms before, 29 ms now. With frame ends marked (the October capture, as repackaged by ffmpeg): 19 ms against 55 ms without.
- The display loop with a simulated 60 Hz screen: a frame waits about 8 ms for the screen with `-latch 1`, about 17 ms with `-latch 0`.

On a GitHub Windows machine, with the Windows build: the same 50 scenarios pass with zero damaged frames and about the same delays (131 ms old default, 26 ms new, 17 ms with frame ends marked). The bundle started there without the build tools and showed video in a window through Direct3D 11, and the vblank thread started (`vblank: following the output's refresh`). That machine has no graphics card and no real screen: it presented only about 28 times a second, before these changes as well, and the late latch switched itself off after 12 missed refreshes, as it is built to. So it says nothing about how the display path performs on the laptop.

Not verified anywhere: the real laptop, a real screen (vblank timing, the late latch, `-hz`, full screen on a second display), what arrives at the ATEM over HDMI (colour range, refresh rate), any iPhone app sending live, real WiFi, total latency from lens to ATEM, and running for hours. The measurements above are on one machine with near zero network delay, so real WiFi will be worse.

The bundle is 84 files and 126 MB because it carries the whole MSYS2 FFmpeg package.

### Known limits

- Unless the stream marks frame ends, one frame of delay is built in, because a frame is then known to be complete only when the next one starts. Whether any of the three apps marks them is not known: the October capture does, but the test rig's ffmpeg repackaged it, so the marks are ffmpeg's.
- With `-latency 0` a packet resent later than `-reorder` ms is given up, and the picture holds and then goes black until the next keyframe. Raise `-reorder` if `losses` climbs on a good link; each ms is only paid when a packet is actually missing.
- 8 bit 4:2:0 video only. 10 bit HEVC shows black and a message.
- Software decoding, H.264 on one thread.
- The early finish is only used for H.264 with one slice per frame. HEVC always waits for the next frame.
- A stream packaged in a way the receiver cannot read safely gives black and a message, not a picture.
- Reopening the gate needs a real keyframe (H.264 IDR or HEVC IRAP). A camera app that never sends one after the start would stay black after the first loss.
- The display is not locked to the camera's clock, so now and then a frame is shown twice or skipped.
- `-hz` takes whole numbers, so it cannot choose between 23.976 and 24 Hz if the display offers both.

## Mac: the receiver (MacBook Pro or any Apple Silicon Mac)

The same receiver as on Windows, packaged for macOS as one self-contained folder: nothing to install. Needs Apple Silicon (M1 or later) and macOS 12 or later.

1. Download https://github.com/Achilles10101/AirFeed/releases/download/mac-latest/AirFeed-mac.zip (no GitHub account needed; it is the newest build of `latency-refactor` or `main`, see https://github.com/Achilles10101/AirFeed/releases/tag/mac-latest for which commit and its test result). Double-click it to unzip.
2. Follow `Read me.txt` in the `AirFeed` folder. In short: double-click `Start AirFeed.command` (the first time, allow it under System Settings > Privacy & Security > Open Anyway), AirDrop the `AirFeed for iPhone.xml` it writes to the iPhone and import it in Blackmagic Camera, set the ATEM display to Extended, 1920 x 1080, the ATEM's refresh rate, black wallpaper.

The launcher writes the iPhone config with the Mac's current address and warns when that address has changed, keeps the Mac from sleeping, and starts the receiver again if it ever stops by itself. Extra arguments go to the receiver, from Terminal: `"./Start AirFeed.command" -hold 1000`.

Build it yourself on an Apple Silicon Mac with `cmake`, `ninja` and `pkgconf` from Homebrew: `mac/build.sh`. It compiles FFmpeg (H.264 and HEVC decoders only), SRT (without encryption: the receiver sets no passphrase) and SDL3 from source and links them in statically.

What is verified, on a GitHub Apple Silicon machine (macOS 15) only: the build needs nothing outside macOS (2.3 MB zip); the launcher writes a valid iPhone config with the machine's address, shows a synthetic 1080p50 stream in a window through Metal, and restarts the receiver after it is killed. In the receiver test suite no damaged frame was shown in any of the 50 scenarios, but 20 of them failed their timing checks there (gaps on a clean link, frames dropped as late, the gate staying shut under 5% loss), while the same suite passes on the Windows runner. Whether that is the shared virtual Mac or macOS itself is not known yet. Not verified anywhere: a real Mac, macOS 12 to 14, opening the downloaded zip past Gatekeeper, full screen on a second display, whether the menu bar or Dock can appear over the picture, the HDMI output into the ATEM (colour range, refresh rate, macOS colour management), the iPhone app, and long runs.
