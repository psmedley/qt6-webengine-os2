#!/usr/bin/env python3
"""Compare a good and a corrupted download and report where they diverge.

Usage: python3 dlcmp.py good.file bad.file [max_events]

For each divergence it prints the offset, the bytes around it, and how
the corrupted file re-aligns (bytes inserted / dropped), so we can see
whether CR bytes are being inserted before LF (text-mode write) and
whether the damage restarts at regular block boundaries.
"""
import sys

WIN = 32  # bytes that must match to call two positions re-aligned


def realign(g, b, i, j):
    """Find smallest (di, dj) so that g[i+di:] and b[j+dj:] match for WIN bytes."""
    for total in range(0, 4097):
        for dj in range(0, total + 1):
            di = total - dj
            gi, bj = i + di, j + dj
            if gi + WIN > len(g) or bj + WIN > len(b):
                continue
            if g[gi:gi + WIN] == b[bj:bj + WIN]:
                return di, dj
    return None


def main():
    g = open(sys.argv[1], 'rb').read()
    b = open(sys.argv[2], 'rb').read()
    limit = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    print(f"sizes: good {len(g)}  bad {len(b)}")
    i = j = events = 0
    regions = []          # (good_start, good_end, max_delta, events)
    reg = None
    while i < len(g) and j < len(b):
        # fast-forward over identical regions
        step = 65536
        while step >= 1:
            if g[i:i + step] == b[j:j + step] and i + step <= len(g) and j + step <= len(b):
                i += step
                j += step
            else:
                step //= 2
        if i >= len(g) or j >= len(b):
            break
        r = realign(g, b, i, j)
        events += 1
        if r is None:
            print(f"good@{i} bad@{j}: no re-alignment within 4096 bytes; giving up")
            print("  good:", g[i:i + 16].hex(' '))
            print("  bad :", b[j:j + 16].hex(' '))
            break
        di, dj = r
        note = ""
        if di == 0 and b[j:j + dj] == b'\r' * dj and g[i:i + 1] == b'\n':
            note = "  <-- CR inserted before LF (text-mode write)"
        elif dj == 0 and g[i:i + di] == b'\r' * di:
            note = "  <-- CR dropped (text-mode read)"
        if events <= limit:
            print(f"good@{i} (0x{i:x}) bad@{j}: good skips {di}, bad skips {dj}; "
                  f"good {g[i:i+di].hex(' ') or '-'} | bad {b[j:j+dj].hex(' ') or '-'}"
                  f"  offset delta now {j + dj - i - di:+d}{note}")
        if reg is None:
            reg = [i, i, 0, 0]
        i += di
        j += dj
        reg[1] = i
        reg[2] = max(reg[2], j - i)
        reg[3] += 1
        if j == i:  # back in step
            regions.append(tuple(reg))
            reg = None
    if reg is not None:
        regions.append(tuple(reg))
    print("damaged regions (good-file offsets):")
    for (s0, e0, md, ev) in regions:
        print(f"  {s0} (0x{s0:x}) - {e0} (0x{e0:x})  len {e0 - s0}  "
              f"max drift +{md}  events {ev}")
    if i < len(g) or j < len(b):
        print(f"stopped at good@{i} bad@{j}")
    print(f"total divergence events: {events}")


main()
