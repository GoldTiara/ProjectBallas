#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reads a capture made with `ballas --trace-frame` and prints what the
renderer did: the call tree under a function, the RenderWare pipelines that
ran (with who called them and their PS2All callbacks), and the atomics in
memory.

The capture is game-derived: keep it under build/ and never commit it. This
script only prints addresses and counts (and, with --names, texture names,
which are game data: do not paste those anywhere public).

  analyze.py <capture-dir> tree [--root 0x246c00] [--depth 3]
  analyze.py <capture-dir> pipelines
  analyze.py <capture-dir> atomics [--names]
"""
import argparse
import collections
import struct
import sys

# Kept in step with src/game/sa_engine.h.
RENDER_FRAME = 0x246C00
PIPELINE_EXECUTE = 0x36B878
PS2ALL_NODE_BODY = 0x3912A8
ATOMIC_SYNC_FRAME = 0x38CAC8
PS2ALL_CALLBACK_SITES = {  # return address in the node body -> callback role
    0x39135C: "object setup",
    0x39143C: "object finalize",
    0x39157C: "instance",
    0x3915E8: "mesh (bridge)",
    0x3915FC: "mesh post",
}


class Capture:
    def __init__(self, path):
        with open(path + "/calls.bin", "rb") as f:
            self.calls = list(struct.iter_unpack("<7I", f.read()))  # addr ra sp a0 a1 a2 a3
        with open(path + "/ram.bin", "rb") as f:
            self.ram = f.read()
        # A call's parent is the nearest earlier call with a higher stack
        # pointer (the stack grows down; a callee enters with its caller's sp).
        n = len(self.calls)
        self.parent = [-1] * n
        self.depth = [0] * n
        stack = []
        for i, c in enumerate(self.calls):
            while stack and self.calls[stack[-1]][2] <= c[2]:
                stack.pop()
            self.parent[i] = stack[-1] if stack else -1
            self.depth[i] = len(stack)
            stack.append(i)
        self.size = [1] * n  # calls in each subtree
        for i in range(n - 1, 0, -1):
            if self.parent[i] >= 0:
                self.size[self.parent[i]] += self.size[i]

    def word(self, a):
        return struct.unpack_from("<I", self.ram, a & 0x1FFFFFF)[0]

    def floats(self, a, k):
        return struct.unpack_from("<%df" % k, self.ram, a & 0x1FFFFFF)

    def cstr(self, a, k=32):
        a &= 0x1FFFFFF
        return self.ram[a:a + k].split(b"\0")[0].decode("latin-1")

    def chain(self, i, k=8):
        out = []
        while i >= 0 and k:
            out.append("%x" % self.calls[i][0])
            i = self.parent[i]
            k -= 1
        return " < ".join(out)

    def children(self, i):
        return [k for k in range(i + 1, i + self.size[i]) if self.parent[k] == i]


def cmd_tree(cap, args):
    roots = [i for i, c in enumerate(cap.calls) if c[0] == args.root]
    if not roots:
        sys.exit("no call to %x in the capture" % args.root)
    pipes = [0] * len(cap.calls)
    for i in range(len(cap.calls) - 1, -1, -1):
        if cap.calls[i][0] == PIPELINE_EXECUTE:
            pipes[i] += 1
        if cap.parent[i] >= 0:
            pipes[cap.parent[i]] += pipes[i]

    def show(i, d):
        c = cap.calls[i]
        print("%s%x (ra %x a0 %x) calls %d pipelines %d" % ("  " * d, c[0], c[1], c[3], cap.size[i], pipes[i]))
        if d >= args.depth:
            return
        groups = collections.OrderedDict()  # repeated calls to one function fold into a line
        for k in cap.children(i):
            g = groups.setdefault(cap.calls[k][0], [k, 0, 0, 0])
            g[1] += 1
            g[2] += cap.size[k]
            g[3] += pipes[k]
        for f, (k, n, s, p) in groups.items():
            if s < args.min_calls and not p:
                continue
            if n == 1:
                show(k, d + 1)
            else:
                print("%s%x x%d calls %d pipelines %d" % ("  " * (d + 1), f, n, s, p))

    print("%d call(s) to %x; the first one:" % (len(roots), args.root))
    show(roots[0], 0)


def cmd_pipelines(cap, args):
    runs = collections.defaultdict(list)
    for i, c in enumerate(cap.calls):
        if c[0] == PIPELINE_EXECUTE:
            runs[c[3]].append(i)
    for p, idx in sorted(runs.items(), key=lambda kv: -len(kv[1])):
        print("pipeline %x: %d run(s), first from %s" % (p, len(idx), cap.chain(idx[0])))
        node = collections.Counter()
        cbs = collections.Counter()
        for i in idx:
            for k in cap.children(i):
                node[cap.calls[k][0]] += 1
                if cap.calls[k][0] == PS2ALL_NODE_BODY:
                    for m in cap.children(k):
                        cbs[(PS2ALL_CALLBACK_SITES.get(cap.calls[m][1], "ra %x" % cap.calls[m][1]),
                             cap.calls[m][0])] += 1
        for f, n in node.items():
            print("  node body %x x%d" % (f, n))
        for (role, f), n in sorted(cbs.items()):
            print("    %-16s %x x%d" % (role, f, n))


def cmd_atomics(cap, args):
    words = struct.unpack("<%dI" % (len(cap.ram) // 4), cap.ram)
    ats = set(4 * i - 0x10 for i, w in enumerate(words)
              if w == ATOMIC_SYNC_FRAME and i >= 4 and words[i - 4] & 0xFF == 1)
    print("%d atomics in RAM" % len(ats))
    by = collections.Counter((cap.word(a + 0x48), cap.word(a + 0x6C)) for a in ats)
    print("render callback / pipeline:")
    for (cb, pipe), n in by.most_common():
        print("  %8x %8x x%d" % (cb, pipe, n))
    shown = 0
    for i, c in enumerate(cap.calls):
        if c[0] != PIPELINE_EXECUTE or c[4] not in ats or shown >= args.limit:
            continue
        shown += 1
        a = c[4]
        frame, geo = cap.word(a + 0x04), cap.word(a + 0x18)
        pos = cap.floats(frame + 0x80, 3)
        print("atomic %x pipe %x geometry %x flags %08x tris %d verts %d at (%.1f %.1f %.1f)" %
              (a, c[3], geo, cap.word(geo + 0x08), cap.word(geo + 0x10), cap.word(geo + 0x14), *pos))
        mats, n = cap.word(geo + 0x20), cap.word(geo + 0x24)
        for k in range(min(n, 8)):
            m = cap.word(mats + 4 * k)
            tex = cap.word(m)
            line = "  material %x colour %08x texture %x" % (m, cap.word(m + 4), tex)
            if tex:
                r = cap.word(tex)
                line += " raster %x %dx%d %dbpp" % (r, cap.word(r + 0x0C), cap.word(r + 0x10), cap.word(r + 0x14))
                if args.names:
                    line += " '%s'" % cap.cstr(tex + 0x10)
            print(line)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture")
    sub = ap.add_subparsers(dest="cmd", required=True)
    t = sub.add_parser("tree")
    t.add_argument("--root", type=lambda s: int(s, 0), default=RENDER_FRAME)
    t.add_argument("--depth", type=int, default=3)
    t.add_argument("--min-calls", type=int, default=30)
    sub.add_parser("pipelines")
    a = sub.add_parser("atomics")
    a.add_argument("--names", action="store_true")
    a.add_argument("--limit", type=int, default=10)
    args = ap.parse_args()
    cap = Capture(args.capture)
    {"tree": cmd_tree, "pipelines": cmd_pipelines, "atomics": cmd_atomics}[args.cmd](cap, args)


if __name__ == "__main__":
    main()
