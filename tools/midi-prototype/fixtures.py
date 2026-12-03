"""Generate original SMF/PCM fixtures. Pass a disposable output directory."""
import math
import struct
import sys
import wave
from pathlib import Path


def vlq(n):
    assert 0 <= n <= 0x0FFFFFFF
    data = [n & 127]
    while n > 127:
        n >>= 7
        data.append(128 | (n & 127))
    return bytes(reversed(data))


def events(*records):
    prev = 0
    data = bytearray()
    for tick, event in records:
        data += vlq(tick - prev)
        data += event
        prev = tick
    return bytes(data)


def midi(fmt, division, *tracks):
    return (b"MThd" + struct.pack(">IHHH", 6, fmt, len(tracks), division)
            + b"".join(b"MTrk" + struct.pack(">I", len(t)) + t for t in tracks))


def tempo(us_per_beat):
    return b"\xff\x51\x03" + us_per_beat.to_bytes(3, "big")


def chan(*b):
    return bytes(b)


def generate(output):
    output.mkdir(parents=True, exist_ok=True)
    eot = b"\xff\x2f\x00"
    note = chan(0x90, 72, 96)
    off = chan(0x80, 72, 0)
    dense = [(20 * i, tempo(520000 if i % 2 else 500000)) for i in range(1, 1001)]
    dense += [(20000, note), (20100, off), (20110, eot)]
    samples = {
        "dense.mid": midi(0, 480, events(*dense)),
        "onset.mid": midi(0, 480, events((0, note), (100, off), (110, eot))),
        # Start an organ on another track. Compare with program data sent earlier at an
        # internal 64-frame boundary (one tick at 375 PPQN).
        "organ.mid": midi(0, 375, events((0, chan(0xC0, 19)), (1, note), (30, eot))),
        "多轨.mid": midi(1, 480,
            events((960, tempo(1_000_000)), (3360, eot)),
            events((0, chan(0xC0, 19)), (50, chan(0xB0, 64, 127)),
                   (720, chan(0xB0, 64, 0)), (1240, chan(0xB0, 0, 0)),
                   (1240, chan(0xC0, 0)), (3360, eot)),
            events((0, note), (240, off), (1680, chan(0x99, 36, 110)),
                   (1750, chan(0x89, 36, 0)), (2256, note), (2600, off),
                   (3336, note), (3360, eot))),
        "format2.mid": midi(2, 480, events((0, eot))),
        "smpte.mid": midi(0, 0xE728, events((0, eot))),
        "zero-ppqn.mid": midi(0, 0, events((0, eot))),
        "no-eot.mid": midi(0, 480, events((0, note))),
        "truncated.mid": midi(0, 480, events((0, chan(0x90, 60)))),
        "tracks129.mid": midi(1, 480, *(events((0, eot)),) * 129),
        "tracks128.mid": midi(1, 480, *(events((0, eot)),) * 128),
        "too-long.mid": midi(0, 1, events((0, tempo(0xFFFFFF)), (0x0FFFFFFF, eot))),
    }
    # Three-minute sequence with polyphony; a non-zero first block and repeated attacks.
    long = []
    for i in range(360):
        start = i * 480
        pitches = [60 + (i % 7), 65 + (i % 5), 72 + (i % 3)]
        long.extend((start, chan(0x90, p, 90)) for p in pitches)
        long.extend((start + 456, chan(0x80, p, 0)) for p in pitches)
    samples["long.mid"] = midi(0, 480, events(*long, (360 * 480, eot)))
    # The short device-latency probe has an immediate attack and a distinct late marker.
    samples["device.mid"] = midi(0, 480, events((0, note), (160, off),
        (672, chan(0x90, 84, 112)), (864, eot)))
    # Hard-cut two bursts at 0/700 ms after the requested target. The middle
    # is otherwise silent even for SoundFonts with long release envelopes.
    cut = chan(0xb0, 120, 0)
    marker = [(0, chan(0xc0, 19)), (0, note), (144, cut),
              (672, chan(0x90, 84, 112)), (864, cut)]
    samples["pcm-first.mid"] = midi(0, 480, events(*marker, (1056, eot)))
    samples["pcm-missing.mid"] = midi(0, 480, events(*marker[:3], (1056, eot)))
    samples["pcm-stale.mid"] = midi(0, 480, events(*marker[:3],
        (384, note), (480, cut), *marker[3:], (1056, eot)))
    seek = 175 * 960
    lead_in = [(at, data) for at, data in long if at < seek - 2 * 960]
    samples["pcm-seek.mid"] = midi(0, 480, events(*lead_in, (seek - 960, cut),
        *((seek + at, data) for at, data in marker), (360 * 480, eot)))
    for name, data in samples.items():
        (output / name).write_bytes(data)
    with wave.open(str(output / "test.wav"), "wb") as writer:
        writer.setparams((1, 2, 48000, 0, "NONE", "not compressed"))
        writer.writeframes(b"".join(struct.pack("<h", int(1024 * math.sin(2 * math.pi * 440 * n / 48000)))
                                    for n in range(6000)))


if __name__ == "__main__":
    generate(Path(sys.argv[1]))
