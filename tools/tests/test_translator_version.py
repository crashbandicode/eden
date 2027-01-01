#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""The version of the shader translator (CMakeModules/HashTranslatorSources.cmake) follows its sources."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "CMakeModules/HashTranslatorSources.cmake"


class TranslatorVersion(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.dir = Path(self.temporary.name)
        self.files = [self.dir / "src" / name for name in ("a.cpp", "b.h")]
        self.files[0].parent.mkdir()
        for path in self.files:
            path.write_text(f"// {path.name}\n")
        self.build = self.dir / "build.txt"
        self.build.write_text("Clang 21 Release\n")

    def version(self, files=None):
        listed = self.dir / "list.txt"
        listed.write_text("".join(f"{path}\n" for path in files or self.files))
        out = self.dir / "translator_version.h"
        subprocess.run(["cmake", f"-DROOT={self.dir}", f"-DLIST={listed}", f"-DBUILD={self.build}",
                        f"-DOUT={out}", "-P", str(SCRIPT)], check=True, capture_output=True)
        return re.search(r'TRANSLATOR_VERSION\[\] = "([0-9a-f]{64})"', out.read_text())[1]

    def test_follows_the_sources(self):
        first = self.version()
        self.assertEqual(first, self.version())
        self.assertEqual(first, self.version(self.files[::-1]), "the order of the list does not matter")
        seen = {first}

        def changed(what, files=None):
            now = self.version(files)
            self.assertNotIn(now, seen, what)
            seen.add(now)

        self.files[1].write_text("// b.h changed\n")
        changed("a changed file")
        self.build.write_text("Clang 22 Release\n")
        changed("another compiler")
        extra = self.dir / "src/c.h"
        extra.write_text("")
        changed("a new file", self.files + [extra])
        moved = self.files[1].rename(self.dir / "src/d.h")
        changed("a renamed file", [self.files[0], moved])

    def test_every_translator_source_is_listed(self):
        """What shader_translation.cpp and the shader recompiler include from other folders is in the list."""
        listed = (ROOT / "src/video_core/CMakeLists.txt").read_text()
        listed = listed[listed.index("GLOB_RECURSE TRANSLATOR_SOURCES"):listed.index("TRANSLATOR_LIST")]
        for name in ("shader_environment.h", "surface.h", "transform_feedback.h", "fixed_pipeline_state.h",
                     "shader_translation.cpp", "vk_graphics_pipeline.h", "maxwell_3d.h"):
            self.assertIn(name, listed)
        modules = set()
        for path in (ROOT / "src/shader_recompiler").rglob("*"):
            if path.suffix in (".cpp", ".h"):
                modules |= set(re.findall(r"^import common\.(\w+);", path.read_text(), re.M))
        # Settings are part of the key by value
        self.assertEqual(modules - {"settings"}, {"types", "bit", "alignment", "container"})
        for name in ("bit/*", "types/*", "container/*", "alignment.ixx"):
            self.assertIn(f"common/{name}", listed)


if __name__ == "__main__":
    unittest.main()
