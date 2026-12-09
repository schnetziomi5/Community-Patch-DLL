#!/usr/bin/env python3
"""Compare two save layout logs (Logs/SaveLayout.log, see CvGameCoreDLL_Expansion2/CvSaveLayout.h).

Each log holds the sections of every save the DLL wrote in one game session. The saves are paired in order and
compared section by section; for the first save that differs (or every save with --all) the script lists the
sections that differ while none of their children do, i.e. where the difference starts.

  python scripts/compare_save_layout.py A/Logs/SaveLayout.log B/Logs/SaveLayout.log --dll-a A.dll --dll-b B.dll

With --dll-a/--dll-b (the PDB next to each DLL) the call sites are resolved to source lines with llvm-symbolizer.
"""
import argparse
import os
import shutil
import subprocess
import sys


class Section(object):
    __slots__ = ('path', 'offset', 'size', 'hash', 'site')

    def __init__(self, path, offset, size, hash_, site):
        self.path, self.offset, self.size, self.hash, self.site = path, offset, size, hash_, site


def read_saves(log_path):
    """Returns a list of saves; a save is a dict root -> {'turn': int, 'sections': [Section] (log order)}."""
    saves = []
    current = {}
    pending_root = None
    with open(log_path, 'r', encoding='utf-8', errors='replace') as f:
        for raw in f:
            line = raw.rstrip('\r\n')
            if not line:
                continue
            if line.startswith('#'):
                parts = line.split()
                if len(parts) >= 5 and parts[1] == 'root':
                    root, turn = parts[2], int(parts[4])
                    if root in current:  # each root is written once per save
                        saves.append(current)
                        current = {}
                    current[root] = {'turn': turn, 'sections': []}
                    pending_root = root
                continue
            fields = line.split('\t')
            if len(fields) != 5 or pending_root is None:
                continue
            path, offset, size, hash_, site = fields
            current[pending_root]['sections'].append(Section(path, int(offset), int(size), hash_, site))
    if current:
        saves.append(current)
    return saves


class Symbolizer(object):
    def __init__(self, dll):
        self.dll = dll
        self.cache = {}
        self.tool = shutil.which('llvm-symbolizer') if dll else None
        if dll and not self.tool:
            print('note: llvm-symbolizer not found, call sites stay unresolved', file=sys.stderr)

    def resolve(self, sites):
        todo = sorted(set(s for s in sites if s != '-' and s not in self.cache))
        if not todo or not self.tool:
            return
        # The site is a return address: look up the byte before it, inside the call instruction.
        addrs = ['0x%X' % (int(s, 16) - 1) for s in todo]
        out = subprocess.run([self.tool, '--obj=' + self.dll, '--relative-address', '--no-inlines',
                              '--output-style=GNU', '--functions=short'] + addrs,
                             capture_output=True, text=True).stdout.splitlines()
        # GNU style: function line, then file:line, per address.
        for i, site in enumerate(todo):
            func = out[2 * i] if 2 * i < len(out) else '?'
            loc = out[2 * i + 1] if 2 * i + 1 < len(out) else '?'
            self.cache[site] = '%s (%s)' % (func, short_path(loc))

    def name(self, site):
        if site == '-':
            return ''
        return self.cache.get(site, site)


def short_path(loc):
    norm = loc.replace('\\', '/')
    marker = 'CvGameCoreDLL_Expansion2/'
    i = norm.find(marker)
    return norm[i + len(marker):] if i >= 0 else norm


def leaf_differences(a_sections, b_sections):
    a = dict((s.path, s) for s in a_sections)
    b = dict((s.path, s) for s in b_sections)
    differing = set()
    for path in set(a) | set(b):
        sa, sb = a.get(path), b.get(path)
        if sa is None or sb is None or sa.size != sb.size or sa.hash != sb.hash:
            differing.add(path)
    # A differing section whose children all match is where a difference starts.
    has_differing_child = set()
    for path in differing:
        cut = path.rfind('/')
        if cut > 0:
            has_differing_child.add(path[:cut])
    leaves = [p for p in differing if p not in has_differing_child]
    order = dict((s.path, i) for i, s in enumerate(a_sections))
    order_b = dict((s.path, i) for i, s in enumerate(b_sections))
    leaves.sort(key=lambda p: (order.get(p, order_b.get(p, 0)), p))
    return leaves, a, b, len(differing)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('log_a')
    ap.add_argument('log_b')
    ap.add_argument('--dll-a', help='DLL that wrote log A (its PDB must sit next to it)')
    ap.add_argument('--dll-b', help='DLL that wrote log B')
    ap.add_argument('--all', action='store_true', help='report every differing save, not only the first')
    ap.add_argument('--limit', type=int, default=25, help='differences listed per root (default 25)')
    args = ap.parse_args()

    saves_a, saves_b = read_saves(args.log_a), read_saves(args.log_b)
    sym_a, sym_b = Symbolizer(args.dll_a), Symbolizer(args.dll_b or args.dll_a)
    print('saves: %d in A, %d in B' % (len(saves_a), len(saves_b)))

    found = False
    for index in range(min(len(saves_a), len(saves_b))):
        save_a, save_b = saves_a[index], saves_b[index]
        roots = [r for r in save_a] + [r for r in save_b if r not in save_a]
        report = []
        for root in roots:
            ra, rb = save_a.get(root), save_b.get(root)
            if ra is None or rb is None:
                report.append('  %s: only in %s' % (root, 'B' if ra is None else 'A'))
                continue
            leaves, a, b, n_diff = leaf_differences(ra['sections'], rb['sections'])
            if not leaves:
                continue
            ta, tb = a.get(root), b.get(root)
            report.append('  %s: %s vs %s bytes, %d differing sections, %d where a difference starts' % (
                root, ta.size if ta else '?', tb.size if tb else '?', n_diff, len(leaves)))
            shown = leaves[:args.limit]
            sym_a.resolve([a[p].site for p in shown if p in a])
            sym_b.resolve([b[p].site for p in shown if p in b])
            for path in shown:
                sa, sb = a.get(path), b.get(path)
                desc_a = 'size %d at %d' % (sa.size, sa.offset) if sa else 'missing'
                desc_b = 'size %d at %d' % (sb.size, sb.offset) if sb else 'missing'
                site = sym_a.name(sa.site) if sa else sym_b.name(sb.site)
                report.append('    %-40s A %-22s B %-22s %s' % (path, desc_a, desc_b, site))
            if len(leaves) > len(shown):
                report.append('    ... %d more' % (len(leaves) - len(shown)))
        if report:
            first = next(iter(save_a.values()))
            print('save %d (turn %d) differs:' % (index + 1, first['turn']))
            print('\n'.join(report))
            found = True
            if not args.all:
                break
    if not found:
        print('no differences in the %d paired saves' % min(len(saves_a), len(saves_b)))
    return 1 if found else 0


if __name__ == '__main__':
    sys.exit(main())
