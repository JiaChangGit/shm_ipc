#!/usr/bin/env python3
"""PLAN §9.1、§9.6、§7.6 的跨語言參考向量；只使用 Python 標準函式庫。"""

from __future__ import annotations

import argparse
import json
import struct
import sys
from dataclasses import dataclass

U64_MAX = (1 << 64) - 1
HISTOGRAM_BUCKETS = 496
L_MIN = 16
L_MAX = 16384
GOLDEN_VECTORS = (
    (1, 0, 64, False, 64, "183dda66b882c1ec"),
    (1, 1, 256, True, 147, "d1955f24e0c6e02b"),
    (42, 4294967295, 4096, True, 231, "c7045a8bfc0dbc63"),
    (3735928559, 123456789, 4096, False, 4096, "9610133b26af54fa"),
    (7, 65536, 64, True, 24, "370af37d4d8e73bb"),
)


def checked_uint(value: int, maximum: int, name: str) -> int:
    if type(value) is not int or not 0 <= value <= maximum:
        raise ValueError(f"{name} must be an integer in [0, {maximum}]")
    return value


def mix(value: int) -> int:
    """每次乘法與加法都明確截斷為 u64，避免 Python 大整數改變結果。"""
    z = (value + 0x9E3779B97F4A7C15) & U64_MAX
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & U64_MAX
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & U64_MAX
    return z ^ (z >> 31)


def payload(seed: int, seq: int, max_payload: int, varlen: bool = False,
            timestamp_ns: int = 0) -> bytes:
    checked_uint(seed, U64_MAX, "seed")
    checked_uint(seq, U64_MAX, "seq")
    checked_uint(timestamp_ns, U64_MAX, "timestamp_ns")
    if type(max_payload) is not int or not 64 <= max_payload <= 4096:
        raise ValueError("max_payload must be an integer in [64, 4096]")
    base = mix(seed ^ mix(seq))
    length = (16 + mix(base ^ 0x5851F42D4C957F2D) % (max_payload - 15)
              if varlen else max_payload)
    result = bytearray(struct.pack("<QQ", seq, timestamp_ns))
    for k in range((length - 16 + 7) // 8):
        result.extend(struct.pack("<Q", mix((base + k) & U64_MAX)))
    return bytes(result[:length])


def fnv1a64(data: bytes) -> int:
    value = 0xCBF29CE484222325
    for byte in data:
        value = ((value ^ byte) * 0x100000001B3) & U64_MAX
    return value


def histogram_index(value: int) -> int:
    checked_uint(value, U64_MAX, "histogram value")
    if value < 8:
        return value
    exponent = value.bit_length() - 1
    return (exponent - 3) * 8 + 8 + ((value >> (exponent - 3)) & 7)


def histogram_low(index: int) -> int:
    checked_uint(index, HISTOGRAM_BUCKETS - 1, "histogram index")
    if index < 8:
        return index
    exponent = (index - 8) // 8 + 3
    return (8 + (index - 8) % 8) << (exponent - 3)


def histogram_vectors() -> list[dict[str, int]]:
    """每個 bucket 提供下界與上界，涵蓋 0 與 u64 最大值。"""
    return [{"index": i, "low": histogram_low(i),
             "high": (histogram_low(i + 1) - 1
                      if i + 1 < HISTOGRAM_BUCKETS else U64_MAX)}
            for i in range(HISTOGRAM_BUCKETS)]


@dataclass
class AdaptiveSpin:
    """整數除法採向下取整，與三語言的非負整數除法一致。"""

    limit: int = 256
    waits: int = 0

    def spin_limit(self) -> int:
        self.waits += 1
        return L_MAX if self.waits % 32 == 0 else self.limit

    def spin_feedback(self, satisfied: bool, spins: int) -> None:
        checked_uint(spins, L_MAX, "spins")
        if type(satisfied) is not bool:
            raise ValueError("satisfied must be a boolean")
        if satisfied:
            self.limit = min(L_MAX, max(L_MIN,
                                       (3 * self.limit + 2 * spins + 16) // 4))
        else:
            self.limit = max(L_MIN, self.limit // 2)


def spin_vectors() -> dict[str, object]:
    # 第 32 次長探測跨越低上限，接著測整數捨去、上界飽和與回落。
    feedback = ([(False, 0)] * 31
                + [(True, 16384), (True, 8000), (True, 10000),
                   (True, 12000), (True, 15000), (True, 16384)]
                + [(False, 0)] * 26 + [(True, 0)])
    spin = AdaptiveSpin()
    vectors = []
    for satisfied, actual_spins in feedback:
        limit_before = spin.limit
        returned_limit = spin.spin_limit()
        if actual_spins > returned_limit:
            raise ValueError("spin vector exceeds its returned spin limit")
        spin.spin_feedback(satisfied, actual_spins)
        vectors.append({"wait": spin.waits, "limit_before": limit_before,
                        "spin_limit": returned_limit, "satisfied": satisfied,
                        "k": actual_spins, "limit_after": spin.limit})
    return {"initial_limit": 256, "l_min": L_MIN, "l_max": L_MAX,
            "probe_every": 32, "vectors": vectors}


def selftest() -> dict[str, int]:
    for seed, seq, maximum, varlen, length, expected_fnv in GOLDEN_VECTORS:
        data = payload(seed, seq, maximum, varlen)
        actual = (len(data), f"{fnv1a64(data):016x}")
        if actual != (length, expected_fnv):
            raise ValueError(f"golden vector failed: seed={seed} seq={seq}: {actual}")
    checks = ((8, 8), (15, 15), (16, 16), (1000, 63), (U64_MAX, 495))
    for value, expected in checks:
        if histogram_index(value) != expected:
            raise ValueError(f"histogram check failed for value {value}")
    if histogram_low(63) != 960:
        raise ValueError("histogram check failed: low(63) != 960")
    for vector in histogram_vectors():
        for value in (vector["low"], vector["high"]):
            if histogram_index(value) != vector["index"]:
                raise ValueError(f"histogram boundary check failed: {vector}")
    vectors = spin_vectors()["vectors"]
    expected_start = [128, 64, 32, 16, 16]
    expected_growth = [8208, 10160, 12624, 15472, 16384, 16384, 8192, 4096]
    if [v["limit_after"] for v in vectors[:5]] != expected_start:
        raise ValueError("spin lower-bound check failed")
    if [v["limit_after"] for v in vectors[31:39]] != expected_growth:
        raise ValueError("spin growth, rounding, or upper-bound check failed")
    if [v["wait"] for v in vectors
            if v["spin_limit"] == L_MAX and v["limit_before"] < L_MAX] != [32, 64]:
        raise ValueError("spin periodic-probe check failed")
    if vectors[-1]["limit_after"] != L_MIN:
        raise ValueError("spin final lower-bound check failed")
    return {"golden_vectors": len(GOLDEN_VECTORS),
            "histogram_buckets": HISTOGRAM_BUCKETS, "spin_vectors": len(vectors)}


def integer(text: str) -> int:
    try:
        return int(text, 0)
    except ValueError as exc:
        raise argparse.ArgumentTypeError("expected a decimal or 0x-prefixed integer") from exc


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Reference payload, histogram, and adaptive-spin vectors from PLAN.")
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--selftest", action="store_true")
    action.add_argument("--histogram-vectors", action="store_true")
    action.add_argument("--spin-vectors", action="store_true")
    parser.add_argument("--seed", type=integer, default=1)
    parser.add_argument("--seq", type=integer, default=0)
    parser.add_argument("--max-payload", type=integer, default=64)
    parser.add_argument("--varlen", action="store_true")
    args = parser.parse_args(argv)
    try:
        if args.selftest:
            counts = selftest()
            print("PASS " + " ".join(f"{key}={value}" for key, value in counts.items()))
        elif args.histogram_vectors:
            print(json.dumps(histogram_vectors(), indent=2))
        elif args.spin_vectors:
            print(json.dumps(spin_vectors(), indent=2))
        else:
            data = payload(args.seed, args.seq, args.max_payload, args.varlen)
            print(f"len={len(data)} fnv={fnv1a64(data):016x}")
    except ValueError as exc:
        print(f"FAIL {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
