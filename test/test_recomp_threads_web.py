"""Guest threads on the web (recomp/runtime/threads.c, WebAssembly branch), built with emcc and run in Node."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).parent
RUNTIME = HERE.parent / "recomp/runtime"
FLAGS = [
    "-w",
    "-O1",
    "-fno-strict-aliasing",
    "-fwrapv",
    "-fsigned-char",
    "-ffp-contract=off",
    f"-I{RUNTIME}",
    f"-I{HERE}",
    "-sASYNCIFY",
    "-sSTACK_SIZE=1MB",
    "-sINITIAL_MEMORY=400MB",
]


@unittest.skipUnless(shutil.which("emcc") and shutil.which("node"), "needs emcc and node")
class WebThreads(unittest.TestCase):
    def test_contexts_switch_across_fibers(self):
        with tempfile.TemporaryDirectory() as folder:
            program = Path(folder) / "threads.js"
            subprocess.run(
                ["emcc", str(HERE / "c/test_threads_web.c"), str(RUNTIME / "threads.c"), *FLAGS, "-o", str(program)],
                check=True,
                capture_output=True,
                text=True,
            )
            result = subprocess.run(["node", str(program)], capture_output=True, text=True, timeout=60)
        # Node exits 0 under Asyncify even when main returns 1, so the final "ok" is the verdict.
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(result.stdout.endswith("ok\n"), result.stdout)


if __name__ == "__main__":
    unittest.main()
