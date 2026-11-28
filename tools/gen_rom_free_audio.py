#!/usr/bin/env python3
"""Generate ROM-free placeholder audio inputs for the Android build.

The Android port loads every real asset (textures, models, samples, music
sequences, ...) from the user-provided ROM at runtime. The only things the
build historically needed the ROM for were the audio *metadata* tables:

  * sound/samples/<bank>/<name>.aiff  -> compressed to .aifc so assemble_sound.py
    can lay out the CTL/TBL tables (sample lengths, codebooks, loops, tuning).
  * sound/sequences/<ver>/<name>.m64  -> so assemble_sound.py knows sequence lengths.

This script recreates those inputs WITHOUT a ROM:

  * Vanilla samples get a synthetic .aiff whose compressed length matches the
    real sample (the length is public metadata already present in
    sound/samples_assets.c). The codebook/loop/tuning are placeholders; the real
    values are patched in from the ROM at runtime (see src/pc/rom_audio.c).
  * Vanilla sequences get a zero-filled .m64 of the correct length (the real
    sequence bytes are loaded from the ROM at runtime).
  * A manifest mapping each vanilla sample to its ROM address is emitted so
    assemble_sound.py can build the runtime patch list.

Custom samples (sound/samples/sfx_custom_*) and the custom 00_sound_player
sequence are committed to the repo and are left untouched.
"""
import json
import os
import re
import struct
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def f80(rate):
    """Encode a sample rate as an 80-bit IEEE extended float (AIFF COMM)."""
    if rate == 0:
        return b"\0" * 10
    exp = 16383 + 63
    mant = int(rate)
    while mant < (1 << 63):
        mant <<= 1
        exp -= 1
    return struct.pack(">HQ", exp, mant)


def chunk(tp, data):
    return tp + struct.pack(">I", len(data)) + data + (b"\0" if len(data) % 2 else b"")


def make_placeholder_aiff(num_frames):
    """A silent AIFF whose VADPCM-compressed length is deterministic.

    vadpcm_enc emits ceil(frames/16)*9 bytes (padded to even). Choosing
    frames = (rom_size//9)*16 reproduces the real sample's stored length.
    The codebook is all zeros (order 2, npredictors 2); it is replaced at
    runtime. No loop is present; assemble_sound.py reserves loop space for
    vanilla samples so the real loop can be patched in.
    """
    comm = struct.pack(">hIh", 1, num_frames, 16) + f80(32000)
    book = struct.pack(">hhh", 1, 2, 2) + struct.pack(">32h", *([0] * 32))
    appl = b"stoc" + bytes([11]) + b"VADPCMCODES" + book
    ssnd = struct.pack(">II", 0, 0) + b"\0" * (num_frames * 2)
    body = chunk(b"COMM", comm) + chunk(b"APPL", appl) + chunk(b"SSND", ssnd)
    return b"FORM" + struct.pack(">I", 4 + len(body)) + b"AIFF" + body


def sample_key(path):
    """Match the naming used by samples_offsets.inc.c / samples_assets.c."""
    return (
        path.replace(".aiff", ".aifc")
        .split("/samples/")[-1]
        .replace("/", "_")
        .replace(".", "_")
        .replace("-", "_")
    )


def parse_samples_assets():
    txt = open(os.path.join(REPO, "sound/samples_assets.c")).read()
    pat = re.compile(
        r"ROM_ASSET_LOAD_SAMPLE\((\w+),\s*&gSoundDataRaw\[\w+\],\s*"
        r"(0x[0-9a-fA-F]+),\s*(\d+),\s*(0x[0-9a-fA-F]+),\s*(\d+)\)"
    )
    out = {}
    for name, addr, psize, _saddr, ssize in pat.findall(txt):
        out[name] = (int(addr, 16), int(psize))
    return out


def main():
    os.chdir(REPO)
    assets = json.load(open("assets.json"))
    samples = parse_samples_assets()

    # Manifest: vanilla sample name -> ROM address (used by assemble_sound.py).
    manifest = {name: addr for name, (addr, _size) in samples.items()}
    with open("sound/rom_audio_manifest.json", "w") as f:
        json.dump(manifest, f, indent=0, sort_keys=True)

    made_aiff = 0
    for path, meta in assets.items():
        if not path.endswith(".aiff"):
            continue
        # meta == [0, {"us": ["@sound", idx], ...}]; only build US samples.
        if not isinstance(meta, list) or len(meta) < 2 or "us" not in meta[1]:
            continue
        key = sample_key(path)
        if key not in samples:
            continue
        _addr, rom_size = samples[key]
        if os.path.exists(path):
            continue
        num_frames = (rom_size // 9) * 16
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(make_placeholder_aiff(num_frames))
        made_aiff += 1

    # Placeholder US sequences (real bytes come from the ROM at runtime).
    made_m64 = 0
    for path, meta in assets.items():
        if not path.endswith(".m64") or "/us/" not in path:
            continue
        size = meta[0]
        if os.path.exists(path):
            continue
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(b"\0" * size)
        made_m64 += 1

    print(
        "gen_rom_free_audio: %d placeholder samples, %d placeholder sequences, "
        "%d manifest entries" % (made_aiff, made_m64, len(manifest)),
        file=sys.stderr,
    )


if __name__ == "__main__":
    main()
