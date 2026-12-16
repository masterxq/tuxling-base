#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Generates the message sounds that the feedbackd device theme plays
# (devices/lisbon/files/usr/share/sounds/lisbon/*.oga,
# devices/lisbon/files/usr/share/feedbackd/themes/motorola,lisbon.json).
#
# The loudspeaker reproduces little below about 800 Hz (measured speaker-to-microphone
# response relative to 1 kHz: 466 Hz -18 dB or less, 600 Hz -12 dB, 800 Hz -4 dB, 1-4 kHz within
# +6/-4 dB). The freedesktop message sound has 95 % of its energy at 200-500 Hz, so it is
# close to inaudible on it. These sounds keep all partials between 1.3 and 3.6 kHz.
#
# Usage: meldetoene.py <output directory>   (needs ffmpeg with libvorbis)
import math
import os
import struct
import subprocess
import sys
import tempfile

RATE = 48000
PEAK = 0.8          # -1.9 dBFS sample peak
ATTACK = 0.003      # s
DECAY = 0.09        # s, exponential time constant of each note


def note(freq, start, length, buf):
    """Bell-like note: fundamental plus a weaker second partial, fast attack, exponential decay."""
    a = int(start * RATE)
    for i in range(int(length * RATE)):
        t = i / RATE
        env = min(1.0, t / ATTACK) * math.exp(-t / DECAY)
        tail = min(1.0, (length - t) / 0.01)
        v = math.sin(2 * math.pi * freq * t) + 0.35 * math.sin(2 * math.pi * 2 * freq * t)
        buf[a + i] += env * tail * v


def render(notes, length):
    buf = [0.0] * int(length * RATE)
    for freq, start, dur in notes:
        note(freq, start, dur, buf)
    peak = max(abs(v) for v in buf)
    return [v * PEAK / peak for v in buf]


SOUNDS = {
    # rising fourth E6 -> A6
    'message-new-instant': ([(1318.5, 0.0, 0.30), (1760.0, 0.11, 0.34)], 0.45),
    # falling fourth A6 -> E6
    'message-new-email': ([(1760.0, 0.0, 0.30), (1318.5, 0.11, 0.34)], 0.45),
}


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, (notes, length) in SOUNDS.items():
        samples = render(notes, length)
        with tempfile.NamedTemporaryFile(suffix='.raw') as raw:
            raw.write(struct.pack('<%dh' % len(samples), *[round(v * 32767) for v in samples]))
            raw.flush()
            subprocess.run(['ffmpeg', '-loglevel', 'error', '-y', '-f', 's16le', '-ar', str(RATE),
                            '-ac', '1', '-i', raw.name, '-c:a', 'libvorbis', '-q:a', '6',
                            '-fflags', '+bitexact', '-flags:a', '+bitexact',
                            os.path.join(out, name + '.oga')], check=True)


if __name__ == '__main__':
    main()
