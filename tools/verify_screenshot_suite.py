#!/usr/bin/env python3
"""Validate real device captures against every declared fixture suite state."""
import hashlib
import json
import struct
import sys
from pathlib import Path


def verify(suite_path: Path, output: Path) -> None:
    suite = json.loads(suite_path.read_text())
    expected = {step["name"] + ".png": step.get("store", False)
                for step in suite["steps"] if step["action"] == "capture"}
    manifest = json.loads((output / "screenshots.json").read_text())
    assert manifest["suite"] == suite["name"], "Wrong capture suite"
    rows = manifest["screenshots"]
    actual = {row["file"]: row for row in rows}
    assert len(actual) == len(rows), "Duplicate manifest names"
    assert set(actual) == set(expected), "Missing or unexpected screenshots"
    seen = set()
    for filename, store in expected.items():
        row = actual[filename]
        data = (output / filename).read_bytes()
        assert data.startswith(b"\x89PNG\r\n\x1a\n"), filename
        width, height = struct.unpack(">II", data[16:24])
        assert (width, height) == (row["width"], row["height"]), filename
        assert (width, height) == (1920, 1080), filename
        assert len(data) == row["bytes"], filename
        digest = hashlib.sha256(data).hexdigest()
        assert digest == row["sha256"], filename
        assert digest not in seen, f"Duplicate capture: {filename}"
        seen.add(digest)
        assert row["store"] == store, filename
    print(f"Verified {len(actual)} native screenshots")


if __name__ == "__main__":
    verify(Path(sys.argv[1]), Path(sys.argv[2]))
