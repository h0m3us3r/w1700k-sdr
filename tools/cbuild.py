# SPDX-License-Identifier: MIT
"""Compile and link C and C++ programs from Python, as far as this repository's own programs
need it: what `make` did for them (helpers only; the entry points are build.py, host/build.py
and platform/linux/sdr.py).

An object is compiled again when its source, any header the compiler said it read (-MMD) or its
command line changed; a program is linked again when an object or its command line did. The
compilers are GCC or Clang by their usual driver names, on any host that has them. Standard
library only.
"""
import concurrent.futures
import hashlib
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess


class BuildFailed(RuntimeError):
    """A compiler or linker said no; str() is what it printed."""


def jobs():
    """Parallel compile jobs: JOBS from the environment, or every CPU."""
    try:
        return max(1, int(os.environ.get('JOBS', '') or os.cpu_count() or 1))
    except ValueError:
        return os.cpu_count() or 1


def words(name, default=''):
    """An environment variable as command-line words (CFLAGS, LDLIBS, ...)."""
    return shlex.split(os.environ.get(name, default))


def tool(name, default):
    """A compiler from the environment (CC, CXX) as words, or its default."""
    return shlex.split(os.environ.get(name) or default)


def have(command):
    return shutil.which(command[0] if isinstance(command, (list, tuple)) else command) is not None


_accepted = {}


def first_accepted(compiler, choices):
    """The first of `choices` (each a list of options) that `compiler` takes without a word,
    warnings being errors; the last one if it takes none. For options that not every compiler
    has, or has under another name."""
    key = (tuple(compiler), tuple(map(tuple, choices)))
    if key not in _accepted:
        picked = list(choices[-1])
        for options in choices:
            result = subprocess.run([*compiler, '-Werror', *options, '-x', 'c', '-fsyntax-only', '-'],
                                    input='int main(void) { return 0; }\n', capture_output=True, text=True)
            if result.returncode == 0 and not result.stderr.strip():
                picked = list(options)
                break
        _accepted[key] = picked
    return _accepted[key]


def _digest(command):
    return hashlib.sha256('\0'.join(map(str, command)).encode()).hexdigest()


def _dependencies(depfile):
    """The prerequisites a compiler's -MMD file lists (make syntax: `target: a b \\` ...), or
    None when there is no such file yet."""
    try:
        text = Path(depfile).read_text()
    except OSError:
        return None
    out = []
    for line in text.replace('\\\r\n', ' ').replace('\\\n', ' ').splitlines():
        colon = re.search(r':(\s|$)', line)             # not the colon of a drive letter
        if colon:
            # a path with a space is written `a\ b`
            out += [part.replace('\x00', ' ') for part in line[colon.end():].replace('\\ ', '\x00').split()]
    return out


def _stale(target, command, inputs):
    """True when `target` must be made again: it is missing, its command changed, or an input is
    newer than it or gone."""
    target = Path(target)
    stamp = target.with_name(target.name + '.cmd')
    try:
        made = target.stat().st_mtime_ns
        if stamp.read_text() != _digest(command):
            return True
    except OSError:
        return True
    for path in inputs:
        try:
            if os.stat(path).st_mtime_ns > made:
                return True
        except OSError:
            return True
    return False


def _run(command, what):
    result = subprocess.run([str(c) for c in command], capture_output=True, text=True)
    if result.returncode:
        raise BuildFailed(f'{what}:\n$ {" ".join(shlex.quote(str(c)) for c in command)}\n{result.stderr}{result.stdout}')
    return result


def compile_one(compiler, flags, source, obj):
    """One object from one source; returns True if it was compiled."""
    source, obj = Path(source), Path(obj)
    depfile = obj.with_suffix('.d')
    command = [*compiler, *flags, '-MMD', '-MF', depfile, '-c', source, '-o', obj]
    deps = _dependencies(depfile)
    if deps is not None and not _stale(obj, command, [source, *deps]):
        return False
    obj.parent.mkdir(parents=True, exist_ok=True)
    _run(command, f'compiling {source}')
    obj.with_name(obj.name + '.cmd').write_text(_digest(command))
    return True


def compile_all(compiler, flags, sources, objdir, names=None):
    """Objects for `sources` under `objdir`, in parallel; returns their paths in order. `names`
    gives object names where two sources share a stem."""
    objdir = Path(objdir)
    objects = [objdir / ((names[i] if names else Path(s).stem) + '.o') for i, s in enumerate(sources)]
    if len(set(objects)) != len(objects):
        raise BuildFailed('two sources would make the same object: ' + ', '.join(map(str, sources)))
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs()) as pool:
        futures = [pool.submit(compile_one, compiler, flags, s, o) for s, o in zip(sources, objects)]
        errors = []
        for future in futures:
            try:
                future.result()
            except BuildFailed as error:
                errors.append(str(error))
    if errors:
        raise BuildFailed('\n'.join(errors))
    return objects


def link(linker, flags, objects, libs, out):
    """A program (or shared object) from objects; returns True if it was linked."""
    out = Path(out)
    command = [*linker, *flags, *objects, *libs, '-o', out]
    if not _stale(out, command, objects):
        return False
    out.parent.mkdir(parents=True, exist_ok=True)
    _run(command, f'linking {out}')
    out.with_name(out.name + '.cmd').write_text(_digest(command))
    return True


def program(compiler, flags, sources, out, libs=(), ldflags=(), objdir=None, names=None):
    """Compile `sources` and link them into `out`. Returns True if anything was built."""
    out = Path(out)
    objects = compile_all(compiler, flags, sources, objdir or out.parent / (out.name + '.o.d'), names)
    return link(compiler, list(ldflags), objects, list(libs), out)


def install(source, target, mode):
    """Copy a built file to where it is installed (as `install -D -m`)."""
    target = Path(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)
    target.chmod(mode)
