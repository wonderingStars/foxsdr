#!/usr/bin/env python3
"""e39-fleet.wav - a generated ADS-B fleet for the map drives (lane E39, 0.99.118): 10 aircraft, 2 of them parked, flying at 10 different heights.

Each aircraft sends an aircraft identification (callsign FOX000 ... FOX009) and an even/odd airborne position pair (DF17, TC 11) every 0.5 s for 14 s, moving about
250 m/s on its own heading and climbing, descending or level, so each has a trail of about 28 fixes that crosses several altitude bands; the two parked ones
(FOX000, FOX001) never move, so they have a marker and no trail. 2.4 MS/s, centre 1090 MHz, PCM16 (I, Q), 134 MB (git-ignored, made on demand by the drive runner).
The encoder is make_adsb-decoder.py's (the plugin's own test encoder), imported from beside this script.

    python -I make_e39-fleet.py                          writes e39-fleet.wav beside this script
    python -I make_e39-fleet.py <out.wav> <aircraft> <parked> <seconds>     another fleet (the lane's 120-aircraft run)
Standard library only."""
import importlib.util
import math
import struct
import sys
import wave
from pathlib import Path

here = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("adsb_encoder", here / "make_adsb-decoder.py")
enc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(enc)

out = sys.argv[1] if len(sys.argv) > 1 else str(here / "e39-fleet.wav")
n_ac = int(sys.argv[2]) if len(sys.argv) > 2 else 10
n_parked = int(sys.argv[3]) if len(sys.argv) > 3 else 2
secs = float(sys.argv[4]) if len(sys.argv) > 4 else 14.0

RATE = enc.RATE
PERIOD = 0.5
cycles = int(secs / PERIOD)
n = int(RATE * secs)
buf = bytearray(4 * n)
LAT0, LON0 = 51.50, -0.10
ALTS = [500, 2500, 5000, 8000, 12000, 18000, 24000, 30000, 36000, 40000]
frames = 0
for i in range(n_ac):
    icao = 0x4D3000 + i
    parked = i < n_parked
    ang = 2 * math.pi * ((i * 37) % 360) / 360.0
    r0 = 0.05 + 0.25 * ((i * 53) % 100) / 100.0
    lat = LAT0 + r0 * math.sin(ang) * 0.6
    lon = LON0 + r0 * math.cos(ang)
    hdg = 2 * math.pi * ((i * 91) % 360) / 360.0
    step = 0.0 if parked else 0.0011                      # degrees per half second
    alt0 = 0 if parked else ALTS[i % len(ALTS)]
    climb = 0 if parked else (1500 if i % 3 == 0 else -800 if i % 3 == 1 else 0)   # ft per second
    ident = enc.build_ident(icao, "FOX%03d" % i)
    for c in range(cycles):
        t = c * PERIOD
        la = lat + step * c * math.sin(hdg)
        lo = lon + step * c * math.cos(hdg)
        al = max(0, min(45000, int(alt0 + climb * t) // 25 * 25))
        start = int(t * RATE) + int((i / n_ac) * 0.40 * RATE) + int(0.02 * RATE)
        even = enc.build_position(icao, la, lo, al, False)
        odd = enc.build_position(icao, la, lo, al, True)
        for k, (msg, off) in enumerate(((ident, 0), (even, 800), (odd, 1600))):
            pos = start + off
            for j, (i_, q_) in enumerate(enc.burst(msg, (0.3 * (c + k)) % 1.0)):
                p = (pos + j) * 4
                if 0 <= p < len(buf) - 3:
                    struct.pack_into("<hh", buf, p, i_, q_)
            frames += 1
with wave.open(out, "wb") as w:
    w.setnchannels(2)
    w.setsampwidth(2)
    w.setframerate(RATE)
    w.writeframes(bytes(buf))
print(f"wrote {out} ({n} frames, {RATE} S/s, {frames} Mode S frames, {n_ac} aircraft, {n_parked} parked)")
