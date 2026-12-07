#!/usr/bin/env python3
"""
NeolyxOS - application bundle icon builder

Renders the icons of application bundles (desktop/apps/Name.app) that have
no icon art of their own, from art already in this repository, into NXIB
bitmaps (the format of System/Desktop/Icons). Each line of
resources/icons/pack/bundles.manifest names one icon:

    <name> <size> <mode> <source> [tile=#TOP:#BOTTOM] [scale=] [color=] out=<bundle icon path>

The fields and modes are those of resources/icons/pack/iconpack.manifest
(see tools/build_icon_pack.py, whose renderer this script reuses); out= is
the file written, relative to the repository root, and must lie inside a
desktop/apps/*.app/resources/ folder.

The outputs are committed; the image build never runs Python.

Usage:  python3 tools/build_bundle_icons.py [--check]
        --check  render in memory and fail if any committed icon differs

Requires: Pillow, cairosvg (as tools/build_icon_pack.py).

Copyright (c) 2025-2026 KetiveeAI
"""

import os
import re
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build_icon_pack as pack  # noqa: E402  (renderer and manifest parser)

ROOT = pack.ROOT
MANIFEST = os.path.join(ROOT, "resources/icons/pack/bundles.manifest")
OUT_RE = re.compile(r"^desktop/apps/[A-Za-z0-9_-]+\.app/resources/[a-z0-9_-]+\.nxi$")


def load(path):
    """Split out= from each line, then parse the rest with the pack parser."""
    outs, lines = [], []
    with open(path, encoding="utf-8") as f:
        for lineno, raw in enumerate(f, 1):
            body = re.sub(r"(^|\s)#.*$", "", raw).strip()
            if not body:
                lines.append("\n")
                continue
            toks = body.split()
            out = [t for t in toks if t.startswith("out=")]
            if len(out) != 1:
                raise pack.PackError(f"{path}:{lineno}: exactly one out=<path> needed")
            rel = out[0][4:]
            if not OUT_RE.match(rel):
                raise pack.PackError(f"{path}:{lineno}: out= must be desktop/apps/<Name>.app/resources/<name>.nxi")
            if rel in outs:
                raise pack.PackError(f"{path}:{lineno}: {rel} written twice")
            outs.append(rel)
            lines.append(" ".join(t for t in toks if not t.startswith("out=")) + "\n")
    with tempfile.NamedTemporaryFile("w", suffix=".manifest", delete=False, encoding="utf-8") as tmp:
        tmp.writelines(lines)
        tmp_path = tmp.name
    try:
        entries = pack.parse_manifest(tmp_path)
    finally:
        os.unlink(tmp_path)
    if len(entries) != len(outs):
        raise pack.PackError(f"{path}: internal mismatch between entries and outputs")
    return list(zip(entries, outs))


def main(argv):
    check = "--check" in argv[1:]
    try:
        items = load(MANIFEST)
        outputs = {os.path.join(ROOT, rel): pack.encode_nxib(pack.build_icon(e)) for e, rel in items}
    except pack.PackError as exc:
        print(f"build_bundle_icons: error: {exc}", file=sys.stderr)
        return 1
    if check:
        stale = []
        for path, data in outputs.items():
            try:
                with open(path, "rb") as f:
                    if f.read() != data:
                        stale.append(path)
            except OSError:
                stale.append(path)
        for p in stale:
            print(f"build_bundle_icons: stale: {os.path.relpath(p, ROOT)}", file=sys.stderr)
        return 1 if stale else 0
    for path, data in outputs.items():
        if not os.path.isdir(os.path.dirname(os.path.dirname(path))):
            print(f"build_bundle_icons: error: no bundle for {path}", file=sys.stderr)
            return 1
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
        print(f"  wrote {os.path.relpath(path, ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
