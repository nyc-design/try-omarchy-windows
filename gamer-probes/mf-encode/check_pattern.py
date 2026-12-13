"""Checks every decoded frame of a gate D4.1 stream against GlPlaneSource's test pattern.

Usage: python check_pattern.py stream.h264 [width] [height]
Needs ffmpeg on PATH. Exits 0 when every frame matches.
"""
import subprocess
import sys

stream_path = sys.argv[1]
width = int(sys.argv[2]) if len(sys.argv) > 2 else 1280
height = int(sys.argv[3]) if len(sys.argv) > 3 else 720
TOLERANCE = 6

raw = subprocess.run(
    ["ffmpeg", "-v", "error", "-i", stream_path, "-f", "rawvideo", "-pix_fmt", "nv12", "-"],
    check=True, capture_output=True).stdout
frame_size = width * height * 3 // 2
frame_count = len(raw) // frame_size
failures = []


def luma(frame, x, y):
    return frame[y * width + x]


def chroma(frame, x, y):
    offset = width * height + y * width + 2 * x
    return frame[offset], frame[offset + 1]


for index in range(frame_count):
    frame = raw[index * frame_size:(index + 1) * frame_size]
    bar_left = 8 * index
    background_x = bar_left + 200 if bar_left + 200 < width else bar_left - 100
    checks = {
        "background": (luma(frame, background_x, height // 2), 16 + index),
        "bar": (luma(frame, bar_left + 32, height // 2), 235),
    }
    marker_x = width // 8
    if not bar_left <= marker_x < bar_left + 64:
        checks["marker_top"] = (luma(frame, marker_x, 16), 128)
        checks["marker_absent_bottom"] = (luma(frame, marker_x, height - 16), 16 + index)
    left_u, left_v = chroma(frame, width // 8, height // 4)
    right_u, right_v = chroma(frame, 3 * width // 8, height // 4)
    checks.update({"left_u": (left_u, 200), "left_v": (left_v, 60), "right_u": (right_u, 60),
                   "right_v": (right_v, 200)})
    for name, (got, expected) in checks.items():
        if abs(got - expected) > TOLERANCE:
            failures.append(f"frame {index} {name}: got {got}, expected {expected}")

print(f"frames={frame_count} failures={len(failures)}")
for line in failures[:20]:
    print(line)
print("PATTERN PASS" if frame_count == 120 and not failures else "PATTERN FAIL")
sys.exit(0 if frame_count == 120 and not failures else 1)
