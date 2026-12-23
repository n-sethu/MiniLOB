#!/usr/bin/env python3
"""Write a small, hand-checkable ITCH 5.0 file for tests.

The byte layouts below are written straight from the Nasdaq TotalView-ITCH 5.0
specification, independently of the C++ decoder, so the test that reads this
file checks the decoder against the spec rather than against itself.

Usage: python3 tools/make_synthetic_itch.py [OUTPUT]   (default tests/data/synthetic.itch)

The expected end state is asserted in tests/test_itch.cpp; change both together.
"""

import struct
import sys
from pathlib import Path

SYNTH, OTHER, SKIP = 1, 2, 3  # stock locate codes


def ts6(ns: int) -> bytes:
    return ns.to_bytes(6, "big")


def header(kind: str, locate: int, ns: int) -> bytes:
    return kind.encode() + struct.pack(">HH", locate, 0) + ts6(ns)


def sym(s: str) -> bytes:
    return s.ljust(8).encode()


def px(dollars: str) -> int:
    whole, _, frac = dollars.partition(".")
    return int(whole) * 10000 + int(frac.ljust(4, "0"))


def system(ns, code):
    return header("S", 0, ns) + code.encode()


def directory(ns, locate, stock, category):
    # stock, market category, financial status, round lot size, round lots only,
    # issue classification, issue subtype(2), authenticity, short sale threshold,
    # IPO flag, LULD tier, ETP flag, ETP leverage factor(4), inverse indicator
    return header("R", locate, ns) + sym(stock) + struct.pack(
        ">ccIcc2scccccIc", category.encode(), b"N", 100, b"N", b"C", b"  ", b"P",
        b"N", b"N", b"1", b"N", 0, b"N")


def trading(ns, locate, stock, state):
    return header("H", locate, ns) + sym(stock) + state.encode() + b" " + b"    "


def add(ns, locate, ref, side, shares, stock, price, mpid=None):
    body = struct.pack(">QcI", ref, side.encode(), shares) + sym(stock) + struct.pack(">I", px(price))
    if mpid is None:
        return header("A", locate, ns) + body
    return header("F", locate, ns) + body + mpid.encode()


def executed(ns, locate, ref, shares, match):
    return header("E", locate, ns) + struct.pack(">QIQ", ref, shares, match)


def executed_px(ns, locate, ref, shares, match, price):
    return header("C", locate, ns) + struct.pack(">QIQcI", ref, shares, match, b"N", px(price))


def cancel(ns, locate, ref, shares):
    return header("X", locate, ns) + struct.pack(">QI", ref, shares)


def delete(ns, locate, ref):
    return header("D", locate, ns) + struct.pack(">Q", ref)


def replace(ns, locate, old, new, shares, price):
    return header("U", locate, ns) + struct.pack(">QQII", old, new, shares, px(price))


def cross(ns, locate, shares, stock, price, match, kind):
    return (header("Q", locate, ns) + struct.pack(">Q", shares) + sym(stock) +
            struct.pack(">IQc", px(price), match, kind.encode()))


def trade(ns, locate, ref, side, shares, stock, price, match):
    # Non-displayable order execution: does not touch the visible book.
    return (header("P", locate, ns) + struct.pack(">QcI", ref, side.encode(), shares) +
            sym(stock) + struct.pack(">IQ", px(price), match))


def noii(ns, locate, stock):
    return (header("I", locate, ns) + struct.pack(">QQc", 1000, 200, b"B") + sym(stock) +
            struct.pack(">IIIcc", px("10"), px("10"), px("10"), b" ", b"O"))


H = 3_600_000_000_000  # one hour in ns
M = 60_000_000_000


def messages():
    t = 3 * H
    yield system(t, "O")
    yield directory(t + 1, SYNTH, "SYNTH", "Q")  # Nasdaq-listed: opens with a cross
    yield directory(t + 2, OTHER, "OTHER", "N")  # NYSE-listed: no Nasdaq opening cross
    yield directory(t + 3, SKIP, "SKIP", "Q")
    yield system(4 * H, "S")
    yield trading(4 * H + 1, SYNTH, "SYNTH", "T")
    yield trading(4 * H + 2, OTHER, "OTHER", "T")
    yield trading(4 * H + 3, SKIP, "SKIP", "T")

    # Pre-market. Ref 4 sells below the bid: the book is crossed, which is
    # allowed before the opening cross.
    t = 8 * H
    yield add(t + 1, SYNTH, 1, "B", 100, "SYNTH", "10.00")
    yield add(t + 2, SYNTH, 2, "S", 200, "SYNTH", "10.01", mpid="GSCO")
    yield add(t + 3, SYNTH, 3, "B", 50, "SYNTH", "10.00")
    yield add(t + 4, SYNTH, 4, "S", 300, "SYNTH", "9.99")
    yield noii(t + 5, SYNTH, "SYNTH")

    t = 9 * H + 30 * M
    yield system(t, "Q")
    yield add(t + 1, SYNTH, 5, "B", 10, "SYNTH", "9.95")  # still crossed, cross not run yet
    # Opening cross at $10.00 for 150 shares: buyers 1 and 3 fill, seller 4 fills 150.
    yield executed_px(t + 2, SYNTH, 1, 100, 1, "10.00")
    yield executed_px(t + 3, SYNTH, 4, 100, 1, "10.00")
    yield executed_px(t + 4, SYNTH, 3, 50, 2, "10.00")
    yield executed_px(t + 5, SYNTH, 4, 50, 2, "10.00")
    yield cross(t + 6, SYNTH, 150, "SYNTH", "10.00", 3, "O")

    # Continuous trading.
    t += M
    yield cancel(t + 1, SYNTH, 4, 50)                    # ref 4: 150 -> 100
    yield replace(t + 2, SYNTH, 2, 6, 250, "10.02")      # ref 2 becomes ref 6
    yield add(t + 3, SYNTH, 7, "B", 25, "SYNTH", "9.95")
    yield executed(t + 4, SYNTH, 5, 10, 4)               # ref 5 fully filled
    yield delete(t + 5, SYNTH, 7)
    yield add(t + 6, SYNTH, 8, "B", 40, "SYNTH", "9.98")
    yield trade(t + 7, SYNTH, 0, "B", 5, "SYNTH", "9.985", 5)

    yield add(t + 10, OTHER, 100, "S", 500, "OTHER", "50.00")
    yield add(t + 11, OTHER, 101, "B", 300, "OTHER", "49.99")
    yield executed(t + 12, OTHER, 100, 200, 6)            # ref 100: 500 -> 300

    yield add(t + 20, SKIP, 200, "B", 10, "SKIP", "1.00")
    yield delete(t + 21, SKIP, 200)

    yield system(16 * H, "M")
    yield system(20 * H, "E")
    yield system(20 * H + 5 * M, "C")


# Message lengths from the spec, including the type byte.
LENGTHS = {"S": 12, "R": 39, "H": 25, "A": 36, "F": 40, "E": 31, "C": 36, "X": 23,
           "D": 19, "U": 35, "Q": 40, "P": 44, "I": 50}


def main():
    out = Path(sys.argv[1] if len(sys.argv) > 1 else "tests/data/synthetic.itch")
    data = bytearray()
    for m in messages():
        kind = chr(m[0])
        assert len(m) == LENGTHS[kind], f"{kind}: {len(m)} bytes, spec says {LENGTHS[kind]}"
        data += struct.pack(">H", len(m)) + m
    out.write_bytes(bytes(data))
    print(f"wrote {out} ({len(data)} bytes)")


if __name__ == "__main__":
    main()
