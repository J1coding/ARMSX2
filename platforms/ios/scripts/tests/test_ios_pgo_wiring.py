"""Tests for PCSX2 core IR PGO CMake wiring, build-ios-core.sh forwarding, and train-pgo.sh."""

import os
import re
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

from ios_source import IOS_ROOT, ROOT, read


def _make_executable(path: Path, body: str) -> None:
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


class TestPcsx2PgoWiring(unittest.TestCase):
    def test_pcsx2_cmake_defines_ir_pgo_options_and_guards(self):
        cmake_text = read(ROOT / "pcsx2/CMakeLists.txt")

        # Options and mutual-exclusion / platform guards
        self.assertIn("option(PCSX2_PGO_GENERATE", cmake_text)
        self.assertIn("set(PCSX2_PGO_PROFILE", cmake_text)
        self.assertIn("PCSX2_PGO_GENERATE AND PCSX2_PGO_PROFILE", cmake_text)
        self.assertIn("PCSX2_PGO_GENERATE AND ARMSX2_APP_STORE", cmake_text)
        self.assertIn('CMAKE_CXX_COMPILER_ID MATCHES "Clang"', cmake_text)

        # Instrumentation flags scoped cleanly to PCSX2_FLAGS / PCSX2
        self.assertIn("target_compile_options(PCSX2_FLAGS INTERFACE -fprofile-generate ${PCSX2_PGO_NAMES})", cmake_text)
        # Training and use must name file-local functions alike, or clang drops their profile without a word.
        self.assertIn("set(PCSX2_PGO_NAMES -mllvm -static-func-full-module-prefix=false)", cmake_text)
        use = cmake_text[cmake_text.index("set(PCSX2_PGO_USE_OPTIONS"):]
        self.assertIn("${PCSX2_PGO_NAMES}", use[:use.index(")\n")])
        self.assertIn("target_link_options(PCSX2 PUBLIC -fprofile-generate)", cmake_text)

        # Profile-use flags: must pass -mllvm -disable-icp and preserve -mno-outline
        self.assertIn("-mno-outline", cmake_text)
        self.assertIn('"-fprofile-use=${PCSX2_PGO_PROFILE}"', cmake_text)
        self.assertIn("-mllvm -disable-icp", cmake_text)
        self.assertIn("-Wno-profile-instr-out-of-date", cmake_text)
        self.assertIn("-Wno-profile-instr-unprofiled", cmake_text)

        # LTO preservation of -mno-outline and -disable-icp on Apple ARM64
        self.assertIn('"SHELL:-Wl,-mllvm,-enable-machine-outliner=never"', cmake_text)
        self.assertIn('"SHELL:-Wl,-mllvm,-disable-icp"', cmake_text)

    def test_build_ios_core_forwards_and_validates_pgo_profile(self):
        script_src = read(IOS_ROOT / "scripts/build-ios-core.sh")
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            scripts_dir = tmp_path / "scripts"
            scripts_dir.mkdir()
            script_copy = scripts_dir / "build-ios-core.sh"
            _make_executable(script_copy, script_src)

            cmake_log = tmp_path / "cmake_calls.log"
            stub_cmake = tmp_path / "stub_cmake"
            _make_executable(
                stub_cmake,
                "#!/usr/bin/env bash\n"
                "set -euo pipefail\n"
                f"printf '%s\\n' \"$*\" >> '{cmake_log}'\n"
                "build_dir=\"\"\n"
                "prev=\"\"\n"
                "for arg in \"$@\"; do\n"
                "  if [ \"$prev\" = \"-B\" ]; then build_dir=\"$arg\"; fi\n"
                "  prev=\"$arg\"\n"
                "done\n"
                "if [ -n \"$build_dir\" ]; then\n"
                "  mkdir -p \"$build_dir\"\n"
                "  : > \"$build_dir/build.ninja\"\n"
                "fi\n",
            )
            stub_ninja = tmp_path / "stub_ninja"
            _make_executable(stub_ninja, "#!/usr/bin/env bash\nexit 0\n")

            base_env = os.environ.copy()
            base_env.pop("ARMSX2_PGO_PROFILE", None)
            base_env.pop("ARMSX2_CORE_LOCKED", None)
            base_env["ARMSX2_CMAKE"] = str(stub_cmake)
            base_env["ARMSX2_NINJA"] = str(stub_ninja)

            # 1. Unset ARMSX2_PGO_PROFILE -> no -DPCSX2_PGO_PROFILE passed
            res = subprocess.run(
                [str(script_copy), "device-appstore", "--configure"],
                cwd=tmp_path,
                env=base_env,
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertEqual(res.returncode, 0)
            calls = cmake_log.read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(calls), 1)
            self.assertNotIn("-DPCSX2_PGO_PROFILE=", calls[0])

            # 2. Nonexistent ARMSX2_PGO_PROFILE -> non-zero exit, stderr message, cmake not called
            bad_env = base_env.copy()
            bad_env["ARMSX2_PGO_PROFILE"] = str(tmp_path / "missing.profdata")
            bad_res = subprocess.run(
                [str(script_copy), "device-appstore", "--configure"],
                cwd=tmp_path,
                env=bad_env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(bad_res.returncode, 0)
            self.assertTrue(bad_res.stderr.strip(), "expected error message on stderr")
            self.assertEqual(len(cmake_log.read_text(encoding="utf-8").splitlines()), 1)

            # 3. Existing relative ARMSX2_PGO_PROFILE -> resolved to abs path, recorded in stamp
            prof_rel = Path("profiles/test.profdata")
            prof_abs = (tmp_path / prof_rel).resolve()
            prof_abs.parent.mkdir(parents=True)
            prof_abs.write_bytes(b"profdata")

            good_env = base_env.copy()
            good_env["ARMSX2_PGO_PROFILE"] = str(prof_rel)
            subprocess.run(
                [str(script_copy), "device-appstore", "--configure"],
                cwd=tmp_path,
                env=good_env,
                capture_output=True,
                text=True,
                check=True,
            )
            calls = cmake_log.read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(calls), 2)
            self.assertIn(f"-DPCSX2_PGO_PROFILE={prof_abs}", calls[1])
            stamp = (tmp_path / "build/core-device-appstore/configure.stamp").read_text(encoding="utf-8")
            self.assertIn(f"-DPCSX2_PGO_PROFILE={prof_abs}", stamp)

            # 4. Subsequently unsetting ARMSX2_PGO_PROFILE -> triggers --fresh reconfigure without flag
            subprocess.run(
                [str(script_copy), "device-appstore", "--configure"],
                cwd=tmp_path,
                env=base_env,
                capture_output=True,
                text=True,
                check=True,
            )
            calls = cmake_log.read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(calls), 3)
            self.assertIn("--fresh", calls[2].split())
            self.assertNotIn("-DPCSX2_PGO_PROFILE=", calls[2])

    def test_train_pgo_script_exists_and_uses_matching_flags(self):
        train_script = ROOT / "tools/train-pgo.sh"
        self.assertTrue(train_script.is_file(), "tools/train-pgo.sh missing")
        self.assertTrue(os.access(train_script, os.X_OK), "tools/train-pgo.sh must be executable")
        text = read(train_script)
        self.assertIn("-DENABLE_RECOMPILER_TEST_HOOKS=OFF", text)
        self.assertIn("-DPCSX2_PGO_GENERATE=ON", text)

        res = subprocess.run([str(train_script)], capture_output=True, text=True)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("usage:", (res.stdout + res.stderr).lower())

    def test_eerunner_guards_recompiler_test_hooks(self):
        main_cpp = read(ROOT / "pcsx2-eerunner/Main.cpp")
        stack = []
        unguarded = []
        target_sym = re.compile(r"\b(?:EERecFallback|g_twinIopSlices|g_twinEeEventTests)\b")

        for lineno, line in enumerate(main_cpp.splitlines(), 1):
            stripped = line.strip()
            if stripped.startswith("#ifdef "):
                tok = stripped.split()[1]
                stack.append("pos" if tok == "PCSX2_RECOMPILER_TESTS" else "other")
                continue
            if stripped.startswith("#ifndef "):
                tok = stripped.split()[1]
                stack.append("neg" if tok == "PCSX2_RECOMPILER_TESTS" else "other")
                continue
            if stripped.startswith("#if "):
                if "!defined(PCSX2_RECOMPILER_TESTS)" in stripped:
                    stack.append("neg")
                elif "defined(PCSX2_RECOMPILER_TESTS)" in stripped and "&&" in stripped or stripped == "#if defined(PCSX2_RECOMPILER_TESTS)":
                    stack.append("pos")
                else:
                    stack.append("other")
                continue
            if stripped.startswith("#elif "):
                if stack:
                    stack[-1] = "pos" if "defined(PCSX2_RECOMPILER_TESTS)" in stripped and "!defined(PCSX2_RECOMPILER_TESTS)" not in stripped else "other"
                continue
            if stripped.startswith("#else"):
                if stack:
                    stack[-1] = "pos" if stack[-1] == "neg" else "other"
                continue
            if stripped.startswith("#endif"):
                if stack:
                    stack.pop()
                continue

            code_only = re.sub(r"//.*", "", line)
            if target_sym.search(code_only) and "pos" not in stack:
                unguarded.append(f"{lineno}: {stripped}")

        self.assertEqual(unguarded, [], "Unguarded test-hook references in pcsx2-eerunner/Main.cpp")


if __name__ == "__main__":
    unittest.main()
