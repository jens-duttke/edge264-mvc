#!/usr/bin/env python3
# Generate tests/liveness/mvc_3d_to_2d.264: the committed stereo stream
# conformance/mvc-synthetic/mvc_display_ordering.264, followed by its base view
# alone (every NAL unit but the prefix, subset SPS and dependent-view slices -
# types 14, 15 and 20) four times over, without an end of sequence in between.
#
# This is a stream switching from 3D to 2D, as a broadcast or a playlist does.
# The decoder held every base picture after the switch for a dependent view that
# could not come any more, until its output queue filled or the stream ended, so
# a player received nothing for a long time and then everything at once. A base
# view without a dependent view by the time the next base view starts is now
# output alone at once.
import os

here = os.path.dirname(os.path.abspath(__file__))
src = os.path.join(here, "conformance", "mvc-synthetic", "mvc_display_ordering.264")
dst = os.path.join(here, "liveness", "mvc_3d_to_2d.264")

data = open(src, "rb").read()
starts = []
i = data.find(b"\x00\x00\x01")
while i >= 0:
	starts.append(i)
	i = data.find(b"\x00\x00\x01", i + 3)
nals = [data[s:e] for s, e in zip(starts, starts[1:] + [len(data)])]
stereo = [n for n in nals if n[3] & 0x1f not in (10, 11)]
base = [n for n in stereo if n[3] & 0x1f not in (14, 15, 20)]
out = b"".join(stereo + base * 4)
open(dst, "wb").write(out)
print("wrote %s (%d bytes)" % (dst, len(out)))
