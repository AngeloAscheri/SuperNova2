"""Write runtime/romfs_files.h: both games' romfs files and their sizes (names and sizes only): v1.2.0's whole, the newer
versions' where they differ from it.

Run from the repo root, with the five extracted romfs folders:
tools/venv/Scripts/python.exe tools/romfs_list.py <smg1 v1.2.0> <smg1 v1.3.1> <smg2 v1.2.0> <smg2 v1.3.1> <smg2 v1.4.0>
"""
import os
import sys

GAMES = (('smg1', 'Super Mario Galaxy', ('1.3.1',)), ('smg2', 'Super Mario Galaxy 2', ('1.3.1', '1.4.0')))


def tree(root):
    files = {}
    for d, _, names in os.walk(root):
        for n in names:
            p = os.path.join(d, n)
            files[os.path.relpath(p, root).replace(os.sep, '/')] = os.path.getsize(p)
    assert files, f'{root}: no files'
    return files


roots = sys.argv[1:]
assert len(roots) == sum(1 + len(newer) for _, _, newer in GAMES), __doc__
with open('runtime/romfs_files.h', 'w', newline='\n', encoding='utf8') as f:
    f.write("// Super Mario Galaxy's and Super Mario Galaxy 2's game data: their romfs files and sizes (names and sizes only; made by\n"
            "// tools/romfs_list.py). runtime/romfs_build.c romfs_check_files checks a romfs folder against it. v1.2.0's, then what's\n"
            '// different in each newer version: files of another size, new ones, and ones it no longer has (ROMFS_GONE).\n'
            '#pragma once\n\ntypedef struct { const char *path; unsigned long long size; } RomfsFile;\n#define ROMFS_GONE (~0ull)\n')
    for game, name, newer in GAMES:
        a = tree(roots.pop(0))
        f.write(f'\n// {name}\nstatic const RomfsFile k_romfs_{game}[] = {{\n')
        f.writelines(f'    {{"{p}", {s}ull}},\n' for p, s in sorted(a.items()))
        f.write('};\n')
        print(game, len(a), 'files')
        for version in newer:
            b = tree(roots.pop(0))
            diff = sorted((p, b.get(p)) for p in a.keys() | b.keys() if a.get(p) != b.get(p))
            f.write(f'// {name} v{version}\nstatic const RomfsFile k_romfs_{game}_{version.replace(".", "_")}[] = {{\n')
            f.writelines(f'    {{"{p}", {"ROMFS_GONE" if s is None else f"{s}ull"}}},\n' for p, s in diff)
            f.write('};\n')
            print(f'  v{version}:', len(b), 'files,', len(diff), 'different in size, new or gone')
