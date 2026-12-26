"""Sources of the features that stand down (Feature::HasRenderGraphPort returns false): they never load, so the engine rules' checkers skip them."""

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FEATURES = ROOT / "src" / "Features"
STANDS_DOWN = re.compile(r"HasRenderGraphPort\(\)\s*const\s*override\s*\{\s*return false;\s*\}")
# Sources outside their feature's own folder, by feature.
PARTS = {"SnowCover": ("IceCover",)}


def names():
    found = {p.stem for p in FEATURES.glob("*.h") if STANDS_DOWN.search(p.read_text(encoding="utf-8", errors="replace"))}
    return found | {part for name in found for part in PARTS.get(name, ())}


_names = None


def is_stood_down(path):
    global _names
    if _names is None:
        _names = names()
    try:
        first = Path(path).resolve().relative_to(FEATURES).parts[0]
    except ValueError:
        return False
    return Path(first).stem in _names
