# test_ios_ps2_mode_app_store.py — PS2 Mode stays out of the App Store build
# SPDX-License-Identifier: GPL-3.0+

import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from ios_source import SWIFT, block, read, swift, without_comments


def outside_gate(text, app_store=True):
    """The lines of a Swift file which the App Store build compiles, or the other builds."""
    kept, stack = [], []
    for line in without_comments(text).split("\n"):
        word = line.strip()
        if word.startswith("#if"):
            stack.append({"#if !ARMSX2_APP_STORE": not app_store, "#if ARMSX2_APP_STORE": app_store}.get(word))
        elif word.startswith("#else") and stack[-1] is not None:
            stack[-1] = not stack[-1]
        elif word.startswith("#endif"):
            stack.pop()
        elif False not in stack:
            kept.append(line)
    return "\n".join(kept)


class TestPS2ModeAppStore(unittest.TestCase):
    def test_gate_reader(self):
        text = "a\n#if !ARMSX2_APP_STORE\nb\n#if os(iOS)\nc\n#endif\n#else\nd\n#endif\ne"
        self.assertEqual(outside_gate(text).split(), ["a", "d", "e"])
        self.assertNotIn("d", outside_gate(text, app_store=False).split())

    def test_sources_are_empty_in_the_app_store_build(self):
        files = sorted((SWIFT / "PS2Mode").glob("*.swift"))
        self.assertGreater(len(files), 5)
        for path in files:
            self.assertEqual(outside_gate(read(path)).strip(), "", path.name)

    def test_nothing_else_names_a_ps2_mode_type_outside_the_gate(self):
        sources = "\n".join(read(p) for p in (SWIFT / "PS2Mode").glob("*.swift"))
        types = set(re.findall(r"^(?:@\w+ )*(?:final )?(?:class|struct|enum) (PS2\w+)", sources, re.M))
        self.assertIn("PS2Mode", types)
        named = re.compile(r"\b(%s)\b" % "|".join(sorted(types)))
        for path in SWIFT.rglob("*.swift"):
            self.assertIsNone(named.search(outside_gate(read(path))), path.name)

    def test_the_button_stands_where_the_app_store_build_has_the_layout_menu(self):
        toolbar = read(swift("GameLibraryToolbar.swift"))
        actions = block(read(swift("GameLibraryControllerFocus.swift")), "enum GameLibraryControllerToolbarAction")
        for app_store, item in ((True, "layout"), (False, "ps2Mode")):
            built = outside_gate(toolbar, app_store)
            self.assertEqual(re.findall(r'ToolbarItem\(id: "menu\.(\w+)"', built), ["gamesBrand", "import", item, "more"])
            self.assertEqual(re.findall(r"case (\w+) = \d", outside_gate(actions, app_store)),
                             ["bootBIOS", "importGames", item, "more"])
            # The layout items are in one menu: their own, or More.
            more = built[built.index('"menu.more"'):built.index("private var layoutItems")]
            self.assertEqual("layoutItems" in more, not app_store)
            self.assertEqual(len(re.findall(r"^\s*layoutItems$", built, re.M)), 1)
            self.assertEqual(built.count("PS2Mode.shared.enter()"), 0 if app_store else 1)

    def test_the_app_store_catalogue_only_loses_ps2_modes_texts(self):
        source = SWIFT.parent / "assets/resources/Localizable.xcstrings"
        with tempfile.TemporaryDirectory() as folder:
            output = Path(folder) / "Localizable.xcstrings"
            subprocess.run([sys.executable, SWIFT.parent / "scripts/app_store_strings.py", source, output], check=True)
            before, after = (json.loads(read(path)) for path in (source, output))
        left_out = before["strings"].keys() - after["strings"].keys()
        self.assertIn("PS2 Mode", left_out)
        self.assertIn("Leave the Browser?", left_out)
        rest = "".join(read(path) for path in SWIFT.rglob("*.swift") if "PS2Mode" not in path.parts)
        self.assertEqual([key for key in left_out if "PS2 Mode" not in key and f'"{key}"' in rest], [])
        self.assertEqual(before | {"strings": {}}, after | {"strings": {}})
        self.assertTrue(all(before["strings"][key] == value for key, value in after["strings"].items()))


if __name__ == "__main__":
    unittest.main()
