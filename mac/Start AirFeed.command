#!/bin/bash
# AirFeed receiver for macOS. Double-click to start. Shows the iPhone's picture full screen
# on the second display (the ATEM), writes the iPhone config with this Mac's address, keeps
# the Mac awake, and starts the receiver again if it ever stops by itself.
# Extra arguments go to the receiver, e.g. -hold 1000 or -display 0 (a window).
cd "$(dirname "$0")" || exit 1
port=9000
xattr -dr com.apple.quarantine . 2> /dev/null  # downloaded files: macOS asks only once, for this script

if [ "$(uname -m)" != arm64 ]; then
    echo "This AirFeed build needs a Mac with Apple Silicon (M1 or later)."
    exit 1
fi
if [ ! -f ./airfeed ]; then
    echo "The receiver program \"airfeed\" is not in this folder:"
    echo "  $PWD"
    if [ -f ../receiver/airfeed.c ]; then
        echo "This is the copy inside the source code, which has no program in it."
    fi
    echo "Download AirFeed-mac.zip from"
    echo "  https://github.com/Achilles10101/AirFeed/actions/workflows/receiver-mac.yml"
    echo "(newest run, Artifacts at the bottom), unzip it and start the"
    echo "\"Start AirFeed.command\" inside the AirFeed folder it gives you."
    exit 1
fi

iface=$(route -n get default 2> /dev/null | awk '/interface:/ {print $2}')
ip=$(ipconfig getifaddr "$iface" 2> /dev/null)
wifi=$(networksetup -listallhardwareports 2> /dev/null | awk '/Hardware Port: Wi-Fi/ {getline; print $2}')
xml="AirFeed for iPhone.xml"

echo
echo "  AirFeed receiver"
echo "  ----------------"
if [ -z "$ip" ]; then
    echo "  This Mac is not connected to a network. Connect it, then start AirFeed again."
else
    old=$(sed -n 's:.*<url>\(.*\)</url>.*:\1:p' "$xml" 2> /dev/null)
    url="srt://$ip:$port"
    profile() {
        echo "            <profile>"
        echo "                <name>$1</name>"
        echo "                <low-latency/>"
        for fps in 25 30 50 60; do
            echo "                <config resolution=\"1080p\" fps=\"$fps\" codec=\"H264\">"
            echo "                    <bitrate>$2</bitrate>"
            echo "                    <audio-bitrate>128000</audio-bitrate>"
            echo "                    <keyframe-interval>1</keyframe-interval>"
            echo "                </config>"
        done
        echo "            </profile>"
    }
    {
        echo '<?xml version="1.0" encoding="UTF-8"?>'
        echo '<streaming>'
        echo '    <service>'
        echo '        <name>AirFeed MacBook</name>'
        echo '        <key>airfeed</key>'
        echo '        <servers>'
        echo '            <server>'
        echo '                <name>MacBook</name>'
        echo "                <url>$url</url>"
        echo '            </server>'
        echo '        </servers>'
        echo '        <profiles default="Streaming High">'
        profile "Streaming High" 8000000
        profile "Streaming Medium" 5000000
        profile "Streaming Low" 2500000
        echo '        </profiles>'
        echo '    </service>'
        echo '</streaming>'
    } > "$xml"
    echo "  Camera address:  $url"
    if [ -z "$old" ]; then
        echo "  iPhone config:   \"$xml\" in the AirFeed folder. AirDrop it to the iPhone"
        echo "                   and import it in Blackmagic Camera (see Read me.txt)."
    elif [ "$old" != "$url" ]; then
        echo "  !! This Mac's address has changed. Send \"$xml\" to the iPhone"
        echo "  !! again and import it, or the camera cannot reach this Mac."
    fi
    [ "$iface" = "$wifi" ] && echo "  Note: this Mac is on WiFi. An Ethernet cable to the router is more reliable."
fi
echo
echo "  To stop: press Q on the AirFeed picture, or close this window."
echo

caffeinate -dims -w $$ &  # no display or system sleep while this window is open
while :; do
    ./airfeed -port $port "$@"
    rc=$?
    [ $rc = 0 ] && break  # Q or closing the picture ends here
    [ $rc = 126 ] || [ $rc = 127 ] && break  # cannot run at all: retrying will not help
    echo "The receiver stopped unexpectedly. Starting it again in 2 seconds."
    sleep 2
done
echo "AirFeed stopped. You can close this window."
