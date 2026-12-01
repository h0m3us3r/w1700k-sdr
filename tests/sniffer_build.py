# SPDX-License-Identifier: MIT
"""Compile the sniffer and its C test programs for the host, once per run (helpers only)."""
import atexit
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SNIFFER = ROOT / 'services/sniffer'
COMMON = ROOT / 'services/common'
sys.path.insert(0, str(ROOT / 'tools'))
import cbuild                                   # noqa: E402

# The program's own build script (services/sniffer/build.py): its sources and options are the ones here.
_spec = importlib.util.spec_from_file_location('sniffer_build_script', SNIFFER / 'build.py')
script = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(script)

CC = cbuild.tool('CC', 'cc')
INCLUDES = [f'-I{ROOT / path}' for path in script.INCLUDES]
# As the program is built, but for the tests' eyes: debug information, and less optimisation so
# that the sanitizers' reports name the line.
CFLAGS = [flag for flag in script.CFLAGS if flag != '-O3'] + ['-O2', '-g']
SANITIZE = ['-fsanitize=undefined,address', '-fno-sanitize-recover=all']
PHY = [SNIFFER / 'src/phy.c', SNIFFER / 'src/ofdm.c', SNIFFER / 'src/dsss.c', SNIFFER / 'src/crc.c',
       COMMON / 'src/viterbi.c']
DAEMON = [SNIFFER / 'src' / f for f in script.SOURCES] + [ROOT / p for p in script.COMMON_SOURCES]
ENV = dict(os.environ, ASAN_OPTIONS='detect_leaks=0')
_built = {}
_dir = None


def have_compiler():
    return cbuild.have(CC)


def have_numpy():
    try:
        import numpy  # noqa: F401
        return True
    except ImportError:
        return False


def _out():
    global _dir
    if _dir is None:
        _dir = tempfile.mkdtemp(prefix='w1700k-sniffer-test-')
        atexit.register(shutil.rmtree, _dir, True)
    return Path(_dir)


def _cc(name, sources, flags=()):
    """One program from services/sniffer/ and services/common/ sources (KISS FFT and minmea are compiled without our warnings)."""
    if name in _built:
        return _built[name]
    out = _out() / name
    limited = cbuild.first_accepted(CC, script.CX_LIMITED)
    vendored = [(_out() / f'{name}.{Path(source).stem}.o', ROOT / source) for source in script.VENDORED]
    steps = [[*CC, '-O2', '-w', *flags, *INCLUDES, '-c', str(source), '-o', str(obj)] for obj, source in vendored]
    steps += [[*CC, *CFLAGS, *limited, *flags, *INCLUDES, *map(str, sources), *(str(obj) for obj, _ in vendored), '-lm',
               '-o', str(out)]]
    for step in steps:
        result = subprocess.run(step, capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(f'{name} does not compile:\n{result.stderr}')
    _built[name] = str(out)
    return _built[name]


def phy_check():
    """The receiver over a 20 Msps recording of one channel, with the sanitizers."""
    return _cc('phy_check', [SNIFFER / 'tests/phy_check.c', *PHY], SANITIZE)


def sniffd(sanitize=True):
    """The daemon itself; --replay runs it over a recording."""
    return _cc('w1700k-sniffd' + ('-san' if sanitize else ''), DAEMON,
               SANITIZE if sanitize else ())


def sniffd_own_clock():
    """The daemon with a clock of its own in place of the system's (services/sniffer/tests/fake_clock.c):
    for how it sets the clock by the GPS receiver, which a test must not do to its machine."""
    return _cc('w1700k-sniffd-clock', [SNIFFER / 'tests/fake_clock.c', *DAEMON],
               SANITIZE + ['-Dclock_settime=fake_clock_settime', '-Dclock_gettime=fake_clock_gettime'])


def sniffd_live():
    """The daemon with a device of its own in place of the kernel's (services/sniffer/tests/fake_device.c):
    for its life on a unit (a session, a stream, its end, the next), which a machine without
    the radio can then run, and with what can go wrong there made to."""
    return _cc('w1700k-sniffd-live', [SNIFFER / 'tests/fake_device.c', *DAEMON],
               SANITIZE + ['-Dioctl=fake_ioctl', '-Dmmap=fake_mmap', '-Dmunmap=fake_munmap',
                           '-Dpthread_create=fake_pthread_create'])


def gps_check():
    """The GPS reader over what a receiver sent, its fixes printed."""
    return _cc('gps_check', [SNIFFER / 'tests/gps_check.c', COMMON / 'src/gps.c'], SANITIZE)


def ddc_check():
    """The down-converter over a recording, its stream written out."""
    return _cc('ddc_check', [SNIFFER / 'tests/ddc_check.c', SNIFFER / 'src/ddc.c'], SANITIZE)


def radio_check():
    return _cc('radio_check', [SNIFFER / 'tests/radio_check.c', COMMON / 'src/radio.c'], SANITIZE)


def server_check(threads=False):
    """server.c on its own. threads: with the thread sanitizer in place of the others, which
    says where two threads use one thing without an order between them (None: this compiler
    has none)."""
    spy = ['-Dsetsockopt=spy_setsockopt']
    if not threads:
        return _cc('server_check', [SNIFFER / 'tests/server_check.c', COMMON / 'src/server.c'], SANITIZE + spy)
    try:
        return _cc('server_check-threads', [SNIFFER / 'tests/server_check.c', COMMON / 'src/server.c'],
                   ['-fsanitize=thread'] + spy)
    except AssertionError:
        return None


def viterbi_check(scalar):
    return _cc('viterbi_check' + ('-scalar' if scalar else ''),
               [SNIFFER / 'tests/viterbi_check.c', COMMON / 'src/viterbi.c'],
               SANITIZE + (['-DVITERBI_SCALAR'] if scalar else []))


def released(kind='host'):
    """The program as services/sniffer/build.py makes it: 'host' for this machine, 'unit' for the unit's
    processor with whatever cross compiler is there. None where it cannot be built."""
    if kind == 'unit':
        prefix = os.environ.get('CROSS_COMPILE') or str(script.CROSS_DEFAULT)
        if not cbuild.have(prefix + 'gcc'):
            prefix = 'aarch64-linux-gnu-'           # a distribution's, for a look at the same code
        if not cbuild.have(prefix + 'gcc'):
            return None
        env = dict(os.environ, CROSS_COMPILE=prefix)
    else:
        env = dict(os.environ)
    result = subprocess.run([sys.executable, str(SNIFFER / 'build.py'), kind], capture_output=True, text=True, env=env)
    if result.returncode:
        raise AssertionError(f'services/sniffer/build.py {kind}:\n{result.stderr}')
    return str(SNIFFER / 'build' / kind / script.NAME)
