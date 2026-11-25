"""Regression tests for the exfatprogs Android.bp validator."""

import subprocess
import tempfile
import unittest
from pathlib import Path

from android_bp_to_ninja import (
    BlueprintError, BuildGraph, Lexer, NinjaGenerator, shared_lib_mappings,
)


LIB = 'cc_library_static { name: "libtest", srcs: ["first.c", "second.c"], }'


class BlueprintTests(unittest.TestCase):
    def setUp(self):
        out = Path(__file__).resolve().parents[1] / "android_out"
        out.mkdir(exist_ok=True)
        temp = tempfile.TemporaryDirectory(dir=out)
        self.addCleanup(temp.cleanup)
        self.cwd = Path(temp.name)
        self.root = self.cwd / "source tree"
        self.root.mkdir()
        self.out = self.cwd / "build"
        (self.root / "first.c").write_text("int first;\n")
        (self.root / "second.c").write_text("int second;\n")

    def load(self, text, extra=()):
        (self.root / "Android.bp").write_text(text)
        self.graph = BuildGraph(self.root)
        self.libs = shared_lib_mappings(extra)
        self.graph.load(self.libs)

    def build(self, name):
        ninja = NinjaGenerator(
            self.graph, self.out, "clang", "ar", "x86_64-linux-gnu",
            self.libs, [name],
        ).generate()
        subprocess.run(["ninja", "-f", ninja], cwd=self.cwd, check=True)

    def test_invalid_modules(self):
        for text, error in [
            ('cc_binary { name: "a", srcs: ["missing.c"], }', "source does not exist"),
            (LIB + LIB, "duplicate module"),
            ('cc_binary { name: "a", typo: [], }', "unsupported properties"),
            ('cc_defaults { name: "a", defaults: ["a"], }', "defaults dependency cycle"),
        ]:
            with self.subTest(error=error), self.assertRaisesRegex(BlueprintError, error):
                self.load(text)

    def test_static_cycle(self):
        self.load('cc_library_static { name: "a", static_libs: ["a"], }')
        with self.assertRaisesRegex(BlueprintError, "static library cycle"):
            self.build("a")

    def test_shared_libraries(self):
        text = LIB + 'cc_binary { name: "app", shared_libs: ["libext2_blkid"], }'
        self.load(text)
        with self.assertRaisesRegex(BlueprintError, "not supplied"):
            self.build("app")
        typo = text.replace("libext2_blkid", "libunknown")
        with self.assertRaisesRegex(BlueprintError, "unknown shared library"):
            self.load(typo)
        self.load(typo, ["libunknown=-lunknown"])

    def test_mapped_library_inputs(self):
        self.load(LIB + """
            cc_binary {
                name: "app", srcs: ["first.c"], static_libs: ["libtest"],
                shared_libs: ["libext2_blkid"],
            }
        """)
        headers = self.cwd / "headers"
        headers.mkdir()
        library = self.cwd / "libext2_blkid.so"
        library.touch()
        self.libs["libext2_blkid"] = [str(library)]
        ninja = NinjaGenerator(
            self.graph, self.out, "clang", "ar", "x86_64-linux-gnu",
            self.libs, ["app"], {"libext2_blkid": [headers]},
        ).generate()
        commands = subprocess.check_output(
            ["ninja", "-f", ninja, "-t", "commands"], cwd=self.cwd, text=True,
        ).splitlines()
        users = [line for line in commands if f"-I{headers}" in line]
        self.assertEqual(len(users), 1)
        self.assertIn("/obj/app/", users[0])
        inputs = subprocess.check_output(
            ["ninja", "-f", ninja, "-t", "query", self.out / "bin/app"],
            cwd=self.cwd, text=True,
        )
        self.assertIn(str(library), inputs)

    def test_token_position(self):
        token = Lexer("// comment\n\n  cc_binary", Path("Android.bp")).tokens()[0]
        self.assertEqual((token.line, token.column), (3, 3))

    def test_static_archive_drops_removed_sources(self):
        archive = self.out / "lib/libtest.a"
        for text, expected in [(LIB, 2), (LIB.replace(', "second.c"', ''), 1)]:
            self.load(text)
            self.build("libtest")
            members = subprocess.check_output(["ar", "t", archive], text=True)
            self.assertEqual(len(members.splitlines()), expected)
            self.assertIn("first.c.o", members)

    def test_build_outside_root(self):
        (self.root / "include").mkdir()
        (self.root / "include/test.h").write_text("#define OK 0\n")
        (self.root / "first.c").write_text(
            "#include <test.h>\nint main(void) { return OK; }\n"
        )
        self.load("""
            cc_library_headers { name: "headers", export_include_dirs: ["include"], }
            cc_binary { name: "app", srcs: ["first.c"], header_libs: ["headers"], }
        """)
        self.build("app")
        self.assertTrue((self.out / "bin/app").is_file())


if __name__ == "__main__":
    unittest.main()
