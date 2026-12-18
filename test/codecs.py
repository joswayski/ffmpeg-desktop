"""Decodes the test inputs through caper-codecs.dll the way Caper's media
helper does: HEVC (Annex B access units) and VP9 (IVF frames), checking
sizes, frame counts, times and the HDR colour.

    python codecs.py <caper-codecs.dll> <inputs>
"""
import ctypes as C
import os
import struct
import sys


class Frame(C.Structure):
    _fields_ = [("width", C.c_int32), ("height", C.c_int32), ("depth", C.c_int32), ("layout", C.c_int32),
                ("semi_planar", C.c_int32), ("bytes", C.c_int32), ("strides", C.c_int32 * 3),
                ("planes", C.c_void_p * 3), ("pts", C.c_int64), ("full_range", C.c_int32),
                ("primaries", C.c_int32), ("transfer", C.c_int32), ("matrix", C.c_int32),
                ("hardware", C.c_int32)]


def hevc_units(data):
    """Annex B HEVC split at the start of each picture."""
    starts, at = [], 0
    while (at := data.find(b"\x00\x00\x01", at)) >= 0:
        starts.append(at + 3)
        at += 3
    units, begin, vcl = [], None, False
    for index, start in enumerate(starts):
        kind = (data[start] >> 1) & 0x3F
        new = kind in (32, 33, 34, 35, 39) or (kind < 32 and data[start + 2] & 0x80)
        if new and begin is not None and vcl:
            units.append(data[begin:start - 3])
            begin, vcl = None, False
        if begin is None:
            begin = start - 3
        vcl |= kind < 32
    units.append(data[begin:])
    return units


def ivf_frames(data):
    frames, at = [], 32
    while at + 12 <= len(data):
        size = struct.unpack_from("<I", data, at)[0]
        frames.append(data[at + 12:at + 12 + size])
        at += 12 + size
    return frames


def decode(codecs, name, units, gpu, shrink=None):
    decoder = codecs.caper_codecs_open(name.encode(), None, 0, 0, gpu)
    assert decoder, f"{name}: open"
    if shrink:
        codecs.caper_codecs_set_output(decoder, *shrink)
    frames, frame = [], Frame()

    def drain():
        while (result := codecs.caper_codecs_receive(decoder, C.byref(frame))) == 1:
            frames.append((frame.pts, frame.width, frame.height, frame.depth, frame.transfer, frame.hardware))
        return result
    for index, unit in enumerate(units):
        while codecs.caper_codecs_send(decoder, unit, len(unit), index * 333_333) == 1:
            drain()
        drain()
    codecs.caper_codecs_send(decoder, None, 0, 0)
    while drain() != -1:
        pass
    hardware = codecs.caper_codecs_hardware(decoder)
    codecs.caper_codecs_close(decoder)
    print(f"{name} gpu={gpu}: {len(frames)} frames, first {frames[0] if frames else None}, hardware {hardware}")
    return frames


def main(library, inputs):
    codecs = C.CDLL(os.path.abspath(library))
    codecs.caper_codecs_open.restype = C.c_void_p
    codecs.caper_codecs_open.argtypes = [C.c_char_p, C.c_char_p, C.c_int, C.c_int, C.c_int]
    codecs.caper_codecs_send.argtypes = [C.c_void_p, C.c_char_p, C.c_int, C.c_int64]
    codecs.caper_codecs_receive.argtypes = [C.c_void_p, C.POINTER(Frame)]
    codecs.caper_codecs_set_output.argtypes = [C.c_void_p, C.c_int, C.c_int]
    for name in ("hardware", "close"):
        getattr(codecs, f"caper_codecs_{name}").argtypes = [C.c_void_p]
    assert codecs.caper_codecs_version() == 1
    hevc = hevc_units(open(os.path.join(inputs, "phone.hevc"), "rb").read())
    vp9 = ivf_frames(open(os.path.join(inputs, "browser.ivf"), "rb").read())
    for gpu in (0, 1):
        frames = decode(codecs, "hevc", hevc, gpu)
        # A second of 4K 10-bit HLG in display order, every picture out.
        assert len(frames) == len(hevc) == 30, len(frames)
        assert all(f[1:5] == (3840, 2160, 10, 18) for f in frames), frames[0]
        assert sorted(f[0] for f in frames) == [index * 333_333 for index in range(len(hevc))]
        frames = decode(codecs, "vp9", vp9, gpu)
        assert len(frames) == len(vp9) == 30 and frames[0][1:4] == (640, 360, 8), frames[:1]
        # Asked for 1280x720: the graphics card shrinks its pictures, keeping
        # depth and colour; the processor's keep their size.
        frames = decode(codecs, "hevc", hevc, gpu, (1280, 720))
        assert len(frames) == 30, len(frames)
        for frame in frames:
            size = (1280, 720) if frame[5] else (3840, 2160)
            assert frame[1:5] == (*size, 10, 18), frame
    print("caper-codecs: ok")


if __name__ == "__main__":
    main(*sys.argv[1:])
