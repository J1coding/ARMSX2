#!/usr/bin/env python3
"""Copy the string catalogue for an App Store build without PS2 Mode: no texts that name it or that only its code uses.

    python3 app_store_strings.py <Localizable.xcstrings> <output>
"""

import json
import sys
from pathlib import Path

IOS = Path(__file__).resolve().parents[1]
MODE = IOS / "Swift/PS2Mode"


def main(source, output):
    with open(source, encoding="utf-8") as fh:
        catalogue = json.load(fh)
    files = [p for d in ("Swift", "Bridge", "Runtime") for p in (IOS / d).rglob("*") if p.suffix in (".swift", ".mm", ".h")]
    mode, rest = ("\n".join(p.read_text(encoding="utf-8") for p in files if (MODE in p.parents) == inside) for inside in (True, False))

    def is_modes(key):
        literal = '"%s"' % key.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
        return "PS2 Mode" in key or (literal in mode and literal not in rest)

    catalogue["strings"] = {key: value for key, value in catalogue["strings"].items() if not is_modes(key)}
    with open(output, "w", encoding="utf-8") as fh:
        json.dump(catalogue, fh, ensure_ascii=False)


if __name__ == "__main__":
    main(*sys.argv[1:])
