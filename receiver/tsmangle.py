#!/usr/bin/env python3
"""Rewrites a clean MPEG-TS file into adversarial variants for test.sh. Only the TS and PES
packaging of the video changes; the video elementary stream stays byte for byte the same,
so the reference MD5s of the clean file still apply (test.sh checks that with ffmpeg).

usage: tsmangle.py <variant> <in.ts> <out.ts> [N]
  peslen    PES_packet_length filled in for every video PES short enough to carry one
  stuff1st  all adaptation-field stuffing of a PES moved to its first packet, so the last
            packet is always full
  turncoat  first N frames (default 100) untouched; after that every 5th frame has a
            mid-PES packet cut short with adaptation-field stuffing, which looks exactly
            like an end-of-frame marker in the middle of the frame. The PTS of each such
            frame is written to <out.ts>.pts, one per line.
  ccgap     one video TS packet from the middle of every 100th frame (from frame 30) is
            dropped and the continuity counters left as they are: loss inside the camera
            app, before SRT, which only the continuity counter shows. This one does change
            the video, so it must never be shown whole.
  boundary  frames that need at most 32 bytes of stuffing get it as PES header stuffing
            instead, so their payload ends exactly on a TS packet boundary
  hdrsplit  every 30th frame: the PES header is split over the first two TS packets (the
            first carries 8 bytes of it, the rest is stuffing)
  stuff1straw  like stuff1st, but the stuffing stays in the first packet even when the PES
            header then does not fit into it
  multipes  every frame is split over two PES; the second has no time stamp and carries
            on in mid frame
  multipeslen  the same, with PES_packet_length filled in on both
Prints how many frames it changed. Continuity counters of the video PID are renumbered.
"""
import sys

TS = 188


def pid_of(p):
    return ((p[1] & 0x1F) << 8) | p[2]


def split(p):
    """(adaptation field bytes after the length byte or None, payload)"""
    afc = (p[3] >> 4) & 3
    off = 4
    af = None
    if afc & 2:
        af = p[5:5 + p[4]]
        off = 5 + p[4]
    return af, (p[off:] if afc & 1 else b"")


def find_vpid(pkts):
    pmt = None
    for p in pkts:
        if not p[1] & 0x40:
            continue
        _, d = split(p)
        if not d:
            continue
        s = d[1 + d[0]:]
        end = 3 + (((s[1] & 0x0F) << 8) | s[2]) - 4
        if pid_of(p) == 0 and s[0] == 0:
            for i in range(8, end - 3, 4):
                if s[i] << 8 | s[i + 1]:
                    pmt = ((s[i + 2] & 0x1F) << 8) | s[i + 3]
        elif pid_of(p) == pmt and s[0] == 2:
            i = 12 + (((s[10] & 0x0F) << 8) | s[11])
            while i + 5 <= end:
                if s[i] in (0x1B, 0x24):
                    return ((s[i + 1] & 0x1F) << 8) | s[i + 2]
                i += 5 + (((s[i + 3] & 0x0F) << 8) | s[i + 4])
    sys.exit("no video stream found")


def packet(pid, start, af_flags, af_extra, stuffing, payload):
    """One TS packet. af_flags/af_extra: the adaptation field's flag byte and the fields
    after it (PCR), or None for no such field; stuffing: 0xFF bytes in the adaptation
    field (with no flags, the length and flag bytes count as stuffing)."""
    hdr = bytes([0x47, (0x40 if start else 0) | (pid >> 8), pid & 0xFF])
    if af_flags is None and stuffing == 0:
        af, afc = b"", 0x10
    elif af_flags is None and stuffing == 1:
        af, afc = b"\x00", 0x30  # adaptation_field_length 0 is one byte of stuffing
    elif af_flags is None:
        af, afc = bytes([stuffing - 1, 0]) + b"\xff" * (stuffing - 2), 0x30
    else:
        body = bytes([af_flags]) + af_extra + b"\xff" * stuffing
        af, afc = bytes([len(body)]) + body, 0x30
    p = hdr + bytes([afc]) + af + payload  # continuity counter filled in later
    assert len(p) == TS, (len(p), len(af), len(payload), stuffing)
    return p


def af_size(flags, extra, stuffing):
    """Bytes the adaptation field takes in the packet, length byte included."""
    if flags is None:
        return stuffing
    return 2 + len(extra) + stuffing


def pack(pid, pes, flags, extra, layout):
    """Cut pes into TS packets. layout(i, left) -> payload size for packet i given the
    bytes left; the first packet carries flags/extra (PCR, random access) if any."""
    out, pos, i = [], 0, 0
    while pos < len(pes):
        f, e = (flags, extra) if i == 0 else (None, b"")
        room = 184 - (af_size(f, e, 0))
        n = min(layout(i, len(pes) - pos, room), room, len(pes) - pos)
        stuffing = room - n
        out.append(packet(pid, i == 0, f, e, stuffing, pes[pos:pos + n]))
        pos += n
        i += 1
    return out


def main():
    variant, src, dst = sys.argv[1:4]
    n_good = int(sys.argv[4]) if len(sys.argv) > 4 else 100
    data = open(src, "rb").read()
    pkts = [data[i:i + TS] for i in range(0, len(data) - TS + 1, TS)]
    vpid = find_vpid(pkts)

    # Group the video packets into PES: list of (indices of original packets, pes bytes,
    # first packet's adaptation flags and fields without stuffing).
    pes_list, cur = [], None
    for i, p in enumerate(pkts):
        if pid_of(p) != vpid:
            continue
        af, pl = split(p)
        if p[1] & 0x40:
            flags, extra = None, b""
            if af:
                flags = af[0] & 0x50  # keep random access and PCR, drop the rest
                extra = af[1:7] if af[0] & 0x10 else b""
            cur = [[i], bytearray(pl), flags, extra]
            pes_list.append(cur)
        elif cur:
            cur[0].append(i)
            cur[1] += pl

    changed, marked = 0, []
    new_for = {}
    for k, (idx, pes, flags, extra) in enumerate(pes_list):
        pes = bytes(pes)
        hdr_len = 9 + pes[8]
        pts = (pes[9] & 0x0E) << 29 | pes[10] << 22 | (pes[11] & 0xFE) << 14 | pes[12] << 7 | pes[13] >> 1
        new = None
        if variant == "peslen":
            if len(pes) - 6 <= 0xFFFF:
                pes = pes[:4] + (len(pes) - 6).to_bytes(2, "big") + pes[6:]
                new = pack(vpid, pes, flags, extra, lambda i, left, room: room)
        elif variant == "stuff1st":
            # The first packet gets what is left over after filling all others. If that
            # would not hold the whole PES header, the second packet takes the stuffing.
            first_room = 184 - af_size(flags, extra, 0)
            first = (len(pes) - 1) % 184 + 1
            if len(pes) <= first_room:
                pass  # one packet: first and last at once
            elif hdr_len + 1 <= first <= first_room:
                new = pack(vpid, pes, flags, extra, lambda i, left, room: first if i == 0 else room)
            else:
                second = (len(pes) - first_room - 1) % 184 + 1
                new = pack(vpid, pes, flags, extra, lambda i, left, room: second if i == 1 else room)
            assert new is None or not new[-1][3] & 0x20, "last packet should be full"
        elif variant == "turncoat":
            if k >= n_good and (k - n_good) % 5 == 0 and len(idx) >= 4:
                cut_at = len(idx) // 2
                new = pack(vpid, pes, flags, extra, lambda i, left, room: 100 if i == cut_at else room)
                marked.append(pts)
        elif variant == "ccgap":
            if k % 100 == 30 and len(idx) >= 3:
                new = [pkts[i] for i in idx]
                del new[len(new) // 2]
                marked.append(pts)
        elif variant == "boundary":
            room = 184 - af_size(flags, extra, 0)
            stuffing = (room - len(pes)) % 184
            if 0 < stuffing <= 32 and hdr_len + stuffing <= room:
                pes = pes[:8] + bytes([pes[8] + stuffing]) + pes[9:hdr_len] + b"\xff" * stuffing + pes[hdr_len:]
                new = pack(vpid, pes, flags, extra, lambda i, left, room: room)
                assert (len(new[-1]) == TS and (new[-1][3] & 0x20) == 0), "last packet should be full"
        elif variant == "hdrsplit":
            if k % 30 == 7 and len(idx) >= 2:
                new = pack(vpid, pes, flags, extra, lambda i, left, room: 8 if i == 0 else room)
        elif variant == "stuff1straw":
            first_room = 184 - af_size(flags, extra, 0)
            first = (len(pes) - first_room - 1) % 184 + 1 if len(pes) > first_room else None
            if first is not None and first < first_room:
                new = pack(vpid, pes, flags, extra, lambda i, left, room: first if i == 0 else room)
        elif variant in ("multipes", "multipeslen"):
            es = pes[hdr_len:]
            if len(es) > 400:
                half = len(es) // 2
                p1 = bytearray(pes[:hdr_len] + es[:half])
                p2 = bytearray(b"\x00\x00\x01" + pes[3:4] + b"\x00\x00\x80\x00\x00" + es[half:])
                if variant == "multipeslen":
                    for q in (p1, p2):
                        q[4:6] = (len(q) - 6).to_bytes(2, "big") if len(q) - 6 <= 0xFFFF else b"\0\0"
                full = lambda i, left, room: room
                new = pack(vpid, bytes(p1), flags, extra, full) + pack(vpid, bytes(p2), None, b"", full)
        else:
            sys.exit("unknown variant " + variant)
        if new is not None:
            changed += 1
            new_for[idx[0]] = (idx, new)

    # Put the new packets into the old ones' places; extra ones go after the last place.
    place = {}
    for idx, new in new_for.values():
        for j, i in enumerate(idx):
            place[i] = [new[j]] if j < len(new) else []
        place[idx[-1]] = new[len(idx) - 1:]
    out = []
    for i, p in enumerate(pkts):
        out.extend(place.get(i, [p]))

    # Renumber the video continuity counters (except where the gap is the point).
    cc = 0
    res = bytearray()
    for p in out:
        p = bytearray(p)
        if pid_of(p) == vpid and p[3] & 0x10 and variant != "ccgap":
            p[3] = (p[3] & 0xF0) | cc
            cc = (cc + 1) & 15
        res += p
    open(dst, "wb").write(res)
    if marked:
        open(dst + ".pts", "w").write("".join(f"{t}\n" for t in marked))
    print(f"{variant}: {changed} of {len(pes_list)} frames changed")


main()
