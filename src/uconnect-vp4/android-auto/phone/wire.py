# SPDX-License-Identifier: GPL-2.0-or-later
"""Protobuf by hand, as far as the messages of Android Auto need it."""
import re


def varint(v):
    out = bytearray()
    v &= (1 << 64) - 1
    while True:
        out.append(v & 0x7f | (0x80 if v > 0x7f else 0))
        v >>= 7
        if not v:
            return bytes(out)


def pack(*fields):
    """A protobuf from (number, value): value is a number, text or bytes. A value of None is left out"""
    out = b""
    for number, value in fields:
        if value is None:
            continue
        if isinstance(value, int):
            out += varint(number << 3) + varint(value)
        else:
            value = value.encode() if isinstance(value, str) else value
            out += varint(number << 3 | 2) + varint(len(value)) + value
    return out


def unpack(data):
    """[(number, value)] of a protobuf; nested ones stay bytes, numbers of a fixed size are skipped"""
    out, at = [], 0

    def number():
        nonlocal at
        v = shift = 0
        while True:
            b = data[at]
            at += 1
            v |= (b & 0x7f) << shift
            shift += 7
            if not b & 0x80:
                return v
    while at < len(data):
        tag = number()
        if tag & 7 == 0:
            out.append((tag >> 3, number()))
        elif tag & 7 == 2:
            size = number()
            if size > len(data) - at:
                raise ValueError("a field longer than its message")
            out.append((tag >> 3, data[at:at + size]))
            at += size
        elif tag & 7 in (1, 5):
            at += 8 if tag & 7 == 1 else 4
        else:
            raise ValueError("field type %d" % (tag & 7))
    return out


def first(fields, number, otherwise=0):
    return next((v for n, v in fields if n == number), otherwise)


def signed(v):
    """A negative number travels as 2^64 - n"""
    return v - (1 << 64) if v >> 63 else v


def numbers(fields, number):
    """A list of numbers, one by one or packed"""
    out = []
    for n, v in fields:
        if n == number and isinstance(v, int):
            out.append(v)
        elif n == number:
            value = shift = 0
            for b in v:
                value |= (b & 0x7f) << shift
                shift += 7
                if not b & 0x80:
                    out.append(value)
                    value = shift = 0
    return out


def pictures(stream):
    """The access units of an H.264 stream with access unit delimiters"""
    starts = [m.start() for m in re.finditer(rb"\x00\x00\x00\x01\x09", stream)] + [len(stream)]
    return [stream[a:b] for a, b in zip(starts, starts[1:])]
