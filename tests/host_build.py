# SPDX-License-Identifier: MIT
"""Build the host programs for the tests that run them, with the repository's own build script
(host/build.py). Helpers only; no tests here."""
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def build(*programs):
    """Build `programs` (stream, spectrum, recv, soapy); an AssertionError says what failed."""
    result = subprocess.run([sys.executable, os.path.join(ROOT, "host", "build.py"), *programs],
                            capture_output=True, text=True)
    if result.returncode:
        raise AssertionError("build failed:\n" + result.stdout[-3000:] + result.stderr[-6000:])
