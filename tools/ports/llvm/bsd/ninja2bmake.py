#!/usr/bin/env python3
"""ninja2bmake.py: turn a configured LLVM CMake/Ninja tree into a bmake recipe.

uBixOS has no CMake, Ninja or Python, so the in-OS (Stage 1) build of clang and
lld cannot run LLVM's own build.  FreeBSD has the same problem in its base
system and solves it with hand-kept bmake makefiles plus pre-generated config
headers (lib/clang/).  This script does the same mechanically: it reads the
build.ninja of a configure-only Stage-0 cross tree (tools/ports/llvm/build.sh
--configure-only) and writes

  Makefile.gen     every build edge needed for the requested targets (tblgen
                   runs, compiles, thin archives, links), with host paths
                   replaced by make variables so the same file drives a host
                   cross build and the in-OS build;
  gen/             the configure-time headers CMake wrote (llvm/Config/*.h,
                   *.def, VCS/version headers), copied as-is.

Edges that only re-run CMake are dropped.  Any host path left after the
substitutions is an error, so a new leak shows up at generation time instead of
as a missing file inside uBixOS.

Usage:
  ninja2bmake.py --build <cross build dir> --src <llvm-project dir>
                 --subst VAR=PATH ... --out <dir> TARGET...
"""

import argparse
import os
import re
import shutil
import sys

# ---------------------------------------------------------------- ninja parse


class Edge:
    """One `build` statement: outputs, inputs and the expanded command."""

    __slots__ = ("outs", "ins", "implicit", "order", "rule", "vars", "command")

    def __init__(self):
        self.outs = []
        self.ins = []
        self.implicit = []
        self.order = []
        self.rule = None
        self.vars = {}
        self.command = None


def _split_escaped(text):
    """Split ninja path lists on unescaped spaces; keep `$ `/`$:`/`$$` escapes."""
    parts, cur, i = [], [], 0
    while i < len(text):
        c = text[i]
        if c == "$" and i + 1 < len(text):
            cur.append(text[i : i + 2])
            i += 2
            continue
        if c == " ":
            if cur:
                parts.append("".join(cur))
                cur = []
            i += 1
            continue
        cur.append(c)
        i += 1
    if cur:
        parts.append("".join(cur))
    return parts


_VAR_RE = re.compile(r"\$(\$|:| |\{([A-Za-z0-9_.-]+)\}|([A-Za-z0-9_-]+))")


def expand(text, lookup):
    """Expand ninja `$var`/`${var}` references and escapes via lookup(name)."""

    def rep(m):
        tok = m.group(1)
        if tok in ("$", ":", " "):
            return tok
        name = m.group(2) or m.group(3)
        return lookup(name)

    return _VAR_RE.sub(rep, text)


def _logical_lines(path):
    """Yield (indented, text) lines with `$\\n` continuations joined."""
    with open(path, encoding="utf-8") as fh:
        buf = ""
        for raw in fh:
            line = raw.rstrip("\n")
            if line.endswith("$") and not line.endswith("$$"):
                buf += line[:-1]
                continue
            if buf:
                line = buf + line.lstrip()
                buf = ""
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            yield (line[0] in " \t", line.strip())


def parse_ninja(path, rules=None, globs=None, edges=None):
    """Parse build.ninja (following include/subninja) into rules/globals/edges."""
    rules = {} if rules is None else rules
    globs = {} if globs is None else globs
    edges = [] if edges is None else edges
    base = os.path.dirname(path)
    cur_rule, cur_edge = None, None
    for indented, text in _logical_lines(path):
        if indented:
            key, _, val = text.partition("=")
            key, val = key.strip(), val.strip()
            if cur_rule is not None:
                rules[cur_rule][key] = val
            elif cur_edge is not None:
                cur_edge.vars[key] = expand(val, lambda n: globs.get(n, ""))
            continue
        cur_rule, cur_edge = None, None
        if text.startswith("rule "):
            cur_rule = text[5:].strip()
            rules[cur_rule] = {}
        elif text.startswith("build "):
            cur_edge = _parse_build(text[6:], globs)
            edges.append(cur_edge)
        elif text.startswith("include ") or text.startswith("subninja "):
            inc = expand(text.split(None, 1)[1], lambda n: globs.get(n, ""))
            parse_ninja(os.path.join(base, inc), rules, globs, edges)
        elif text.startswith(("default ", "pool ")):
            pass
        elif "=" in text:
            key, _, val = text.partition("=")
            globs[key.strip()] = expand(val.strip(), lambda n: globs.get(n, ""))
    return rules, globs, edges


def _parse_build(text, globs):
    """Parse the body of a `build` line (after the keyword)."""
    # Split at the first unescaped colon.
    i, depth = 0, 0
    while i < len(text):
        if text[i] == "$":
            i += 2
            continue
        if text[i] == ":":
            break
        i += 1
    lhs, rhs = text[:i], text[i + 1 :]
    edge = Edge()
    unesc = lambda s: expand(s, lambda n: globs.get(n, ""))
    outs = _split_escaped(lhs)
    if "|" in outs:
        k = outs.index("|")
        edge.outs = [unesc(o) for o in outs[:k]] + [unesc(o) for o in outs[k + 1 :]]
    else:
        edge.outs = [unesc(o) for o in outs]
    toks = _split_escaped(rhs)
    edge.rule = toks[0]
    mode = "ins"
    for t in toks[1:]:
        if t == "|":
            mode = "implicit"
        elif t == "||":
            mode = "order"
        elif t == "|@":
            mode = "validation"
        elif mode != "validation":
            getattr(edge, mode).append(unesc(t))
    return edge


def edge_command(edge, rules, globs):
    """Fully expand an edge's command with ninja's scoping rules."""
    rule = rules.get(edge.rule, {})

    def lookup(name):
        if name == "in":
            return " ".join(edge.ins)
        if name == "out":
            return " ".join(edge.outs)
        if name in edge.vars:
            return edge.vars[name]
        if name in rule:
            return expand(rule[name], lookup)
        return globs.get(name, "")

    return expand(rule.get("command", ""), lookup)


# ---------------------------------------------------------------- graph walk

_COMPILE_RE = re.compile(r"^(C|CXX|ASM)_COMPILER__(.+?)(?:_unscanned)?_(Release|Debug|RelWithDebInfo|MinSizeRel)$")
_ARCHIVE_RE = re.compile(r"^(C|CXX)_STATIC_LIBRARY_LINKER__")
_LINK_RE = re.compile(r"^(C|CXX)_EXECUTABLE_LINKER__")


def closure(targets, by_out):
    """Return the edges needed to build targets, in dependency-first order."""
    state, order = {}, []  # id(edge) -> 1 visiting / 2 done
    for t in targets:
        root = by_out.get(t)
        if root is None or id(root) in state:
            continue
        state[id(root)] = 1
        stack = [(root, iter(root.ins + root.implicit + root.order))]
        while stack:
            edge, deps = stack[-1]
            for dep in deps:
                child = by_out.get(dep)
                if child is not None and id(child) not in state:
                    state[id(child)] = 1
                    stack.append((child, iter(child.ins + child.implicit + child.order)))
                    break
            else:
                state[id(edge)] = 2
                order.append(edge)
                stack.pop()
    return order


def use_bootstrap_tool(spec, by_out):
    """Make the steps a tool depends on run its bootstrap twin instead.

    spec is TOOL:MINTOOL:TARGET (llvm-tblgen:llvm-min-tblgen:bin/llvm-tblgen).
    A cross configure runs every TableGen step with the host's full tool, so
    the steps that build TARGET's own prerequisites (GenVT.inc, Attributes.inc,
    the Intrinsics headers) name TOOL too.  Built in-OS that is a cycle: TARGET
    needs those files and they need TARGET.  LLVM's native build uses MINTOOL
    for them; do the same.  Returns the number of steps rewritten.
    """
    tool, mintool, target = spec.split(":")
    pat = re.compile(r"(/bin/)" + re.escape(tool) + r"(?=\s|$)")
    n = 0
    for edge in closure([target], by_out):
        if edge.rule != "CUSTOM_COMMAND" or edge.outs[0] == target:
            continue
        cmd = edge.vars.get("COMMAND", "")
        if not pat.search(cmd):
            continue
        edge.vars["COMMAND"] = pat.sub(r"\1" + mintool, cmd)
        edge.ins = [pat.sub(r"\1" + mintool, x) for x in edge.ins]
        edge.implicit = [pat.sub(r"\1" + mintool, x) for x in edge.implicit]
        n += 1
    return n


def resolve_phony(paths, by_out, memo):
    """Replace phony outputs with the real files they stand for (deduplicated)."""
    res, seen = [], set()
    for p in paths:
        edge = by_out.get(p)
        if edge is not None and edge.rule == "phony":
            if p not in memo:
                memo[p] = ()  # cycle guard
                memo[p] = tuple(resolve_phony(edge.ins + edge.implicit + edge.order, by_out, memo))
            items = memo[p]
        else:
            items = (p,)
        for q in items:
            if q not in seen:
                seen.add(q)
                res.append(q)
    return res


# ---------------------------------------------------------------- substitution


# An absolute path containing a "/../" segment.
_DOTDOT_PATH = re.compile(r"/[^\s'\";=]*/\.\./[^\s'\";=]*")


class Subst:
    """Rewrite host paths to make variables; escape `$` for bmake."""

    def __init__(self, pairs, build_dir, pre_pairs=()):
        # Longest path first so nested prefixes (build-rt under the source
        # tree) win over their parents.
        self.pairs = sorted(pairs, key=lambda kv: -len(kv[1]))
        self.build_dir = build_dir.rstrip("/")
        # Prerequisite-only rewrites (checked before self.pairs): the host
        # tblgen dir becomes ${TBLGEN_PRE}, which in-OS is the relative bin/ so
        # bmake ties each tblgen run to the rule that links that tblgen.
        self.pre_pairs = sorted(pre_pairs, key=lambda kv: -len(kv[1]))

    def _fold(self, m):
        """Normalize a "/../" path that resolves under a substituted root.

        Paths in the build tree are left alone, so spellings such as
        ./lib/../lib/clang stay byte-for-byte what the rule targets use.
        """
        p = m.group(0)
        if p.startswith(self.build_dir + "/"):
            return p
        n = os.path.normpath(p)
        if any(n == path or n.startswith(path + "/") for _, path in self.pairs):
            return n
        return p

    def text(self, s):
        # Fold "dir/.." in absolute paths first: a tree configured with an
        # unnormalized source root (.../tools/ports/llvm/../../..) would
        # otherwise miss every substitution and bake host paths in.
        if "/../" in s:
            s = _DOTDOT_PATH.sub(self._fold, s)
        s = s.replace("$", "$$")
        for var, path in self.pairs:
            s = s.replace(path, "${" + var + "}")
        return s

    def path(self, p):
        """A target/prerequisite path: build-relative stays relative."""
        if p.startswith(self.build_dir + "/"):
            p = p[len(self.build_dir) + 1 :]
        for var, path in self.pre_pairs:
            if p.startswith(path + "/"):
                return "${" + var + "}" + self.text(p[len(path) :])
        return self.text(p)


_LEAK_RE = re.compile(r"(/Users/|/opt/homebrew|/private/|/Applications/|/Library/)")


def check_leaks(s, what):
    m = _LEAK_RE.search(s)
    if m:
        lo = max(0, m.start() - 60)
        sys.exit("ninja2bmake: host path leaked into %s:\n  ...%s..." % (what, s[lo : m.start() + 80]))


# ---------------------------------------------------------------- emit

_CD_RE = re.compile(r"^cd (\S+) && ")


def rule_driver_flags(rule):
    """Flags a CMake rule puts between the compiler and its first $VAR (--target=...)."""
    cmd = rule.get("command", "")
    m = re.search(r"(?:clang\+\+|clang) ((?:[^$ ]+ )*)\$(?:DEFINES|FLAGS)", cmd)
    return m.group(1).strip() if m else ""


def _strip_restat(cmd):
    """tblgen --write-if-changed keeps old mtimes, which bmake would re-run forever."""
    return cmd.replace(" --write-if-changed", "")


def emit(order, by_out, rules, globs, sub, build_dir, out_dir, arflags="qcST"):
    memo = {}
    lines = []
    w = lines.append
    groups = {}  # compile target name -> list of (edge, defines, includes, flags)
    stamps = {}  # order-only phony -> stamp file
    depfiles = []
    pregen = []
    dirs = set()
    kinds = {"compile": 0, "archive": 0, "link": 0, "custom": 0}

    def stamp_for(phony):
        if phony not in stamps:
            stamps[phony] = ".stamp/" + re.sub(r"[^A-Za-z0-9_.-]", "_", phony)
        return stamps[phony]

    def prereqs(edge):
        real = resolve_phony(edge.ins + edge.implicit, by_out, memo)
        pre = [sub.path(p) for p in real]
        for o in edge.order:
            e = by_out.get(o)
            if e is not None and e.rule == "phony":
                files = resolve_phony([o], by_out, memo)
                if files:
                    pre.append(stamp_for(o))
            else:
                pre.append(sub.path(o))
        return pre

    body = []
    b = body.append
    for edge in order:
        if edge.rule == "phony":
            continue
        if any(o.endswith("build.ninja") for o in edge.outs):
            continue
        outs = []
        for o in edge.outs:
            o = sub.path(o)
            if o not in outs:
                outs.append(o)
        for o in outs:
            d = os.path.dirname(o)
            if d:
                dirs.add(d)
        pre = prereqs(edge)
        m = _COMPILE_RE.match(edge.rule)
        if m:
            kinds["compile"] += 1
            tgt = m.group(2)
            lang = m.group(1)
            v = edge.vars
            g = groups.setdefault((lang, tgt), {"lang": lang, "objs": [],
                                        "driver": rule_driver_flags(rules.get(edge.rule, {}))})
            g["objs"].append((outs[0], pre, sub.text(v.get("DEFINES", "")),
                              sub.text(v.get("INCLUDES", "")), sub.text(v.get("FLAGS", ""))))
            depfiles.append(outs[0] + ".d")
            continue
        cmd = edge_command(edge, rules, globs)
        if _ARCHIVE_RE.match(edge.rule):
            kinds["archive"] += 1
            objs = " ".join(sub.path(p) for p in edge.ins)
            b("%s: %s" % (outs[0], " ".join(pre)))
            b("\t@echo \"  AR      %s\"" % outs[0])
            b("\t@rm -f ${.TARGET} && ${LLVM_AR} %s ${.TARGET} %s && ${LLVM_RANLIB} ${.TARGET}" % (arflags, objs))
            b("")
            continue
        if _LINK_RE.match(edge.rule):
            kinds["link"] += 1
            v = edge.vars
            objs = " ".join(sub.path(p) for p in edge.ins)
            b("%s: %s" % (outs[0], " ".join(pre)))
            b("\t@echo \"  LINK    %s\"" % outs[0])
            b("\t${LLVM_CXX} %s %s %s %s -o ${.TARGET} %s %s" % (
                rule_driver_flags(rules.get(edge.rule, {})), sub.text(v.get("FLAGS", "")), sub.text(v.get("LINK_FLAGS", "")), objs,
                sub.text(v.get("LINK_PATH", "")), sub.text(v.get("LINK_LIBRARIES", ""))))
            b("")
            continue
        # Custom command (tblgen, version headers, symlinks...).
        kinds["custom"] += 1
        cmd = _strip_restat(cmd)
        text = sub.text(cmd)
        if "GenerateVersionFromVCS.cmake" in cmd:
            # Reads the host's git state: generate it here, ship it in gen/.
            pregen.extend(o for o in edge.outs if not os.path.isabs(o))
            b("%s:" % outs[0])
            b("\t@cp -f ${LLVM_GEN}/%s ${.TARGET}" % outs[0])
            b("")
            continue
        if re.search(r"cmake -E (copy_if_different|copy) ", cmd):
            m2 = re.search(r"cmake -E copy(?:_if_different)? (\S+) (\S+)", cmd)
            text = "cp -f %s %s" % (sub.text(m2.group(1)), sub.text(m2.group(2)))
        elif re.search(r"cmake -E (create_symlink|cmake_symlink_executable) ", cmd):
            # The pool filesystem stages plain files: copy instead of linking.
            src = sub.path(edge.ins[0])
            text = " && ".join("cp -f %s %s" % (src, o) for o in outs)
        if "cmake" in text:
            sys.exit("ninja2bmake: untranslated cmake step for %s:\n  %s" % (outs[0], text[:300]))
        for o in outs:
            if o.endswith(".d") and "-d " in cmd:
                depfiles.append(o)
        # Multi-output edges: hang the command on the first output; the others
        # depend on it (bmake has no grouped targets in this version).
        b("%s: %s" % (outs[0], " ".join(pre)))
        desc = edge.vars.get("DESC", "")
        if desc:
            b("\t@echo \"  GEN     %s\"" % sub.text(desc).replace('"', "'"))
        b("\t@%s" % text)
        for o in outs[1:]:
            b("%s: %s" % (o, outs[0]))
        b("")

    # Compile groups: factor shared flags per CMake target.
    gb = []
    g = gb.append
    for (lang, tgt), grp in sorted(groups.items()):
        var = "T_" + re.sub(r"[^A-Za-z0-9_]", "_", tgt) + ("" if lang == "CXX" else "_" + lang)
        # The most common (defines, includes, flags) set becomes the target's
        # variable; the few objects CMake gives extra flags spell theirs out.
        import collections
        common = collections.Counter(o[2:] for o in grp["objs"]).most_common(1)[0][0]
        comp = {"C": "${LLVM_CC}", "CXX": "${LLVM_CXX}", "ASM": "${LLVM_CC}"}[grp["lang"]]
        g("%s_FLAGS = %s %s %s %s" % (var, grp["driver"], common[0], common[1], common[2]))
        for obj, pre, d, i, f in grp["objs"]:
            g("%s: %s" % (obj, " ".join(pre)))
            g("\t@echo \"  %-7s %s\"" % (grp["lang"], obj))
            flags = "${%s_FLAGS}" % var if (d, i, f) == common else "%s %s %s %s" % (grp["driver"], d, i, f)
            g("\t@%s %s -MD -MT ${.TARGET} -MF ${.TARGET}.d -o ${.TARGET} -c ${.ALLSRC:[1]}" % (comp, flags))
        g("")

    sb = []
    for phony, st in sorted(stamps.items()):
        files = [sub.path(p) for p in resolve_phony([phony], by_out, memo)]
        sb.append("%s: %s" % (st, " ".join(files)))
        sb.append("\t@touch ${.TARGET}")
        sb.append("")

    w("# Generated by tools/ports/llvm/bsd/ninja2bmake.py -- do not edit.")
    w("# %d compiles, %d archives, %d links, %d generator steps." % (
        kinds["compile"], kinds["archive"], kinds["link"], kinds["custom"]))
    w("")
    w("GEN_DIRS = .stamp " + " ".join(sorted(dirs)))
    w("GEN_DEPFILES = " + " ".join(depfiles))
    w("")
    out = "\n".join(lines + gb + body + sb) + "\n"
    check_leaks(out, "Makefile.gen")
    with open(os.path.join(out_dir, "Makefile.gen"), "w", encoding="utf-8") as fh:
        fh.write(out)
    return kinds, pregen


def copy_config_headers(build_dir, out_dir, built):
    """Copy the headers CMake wrote at configure time (not by a build edge)."""
    gen = os.path.join(out_dir, "gen")
    if os.path.isdir(gen):
        shutil.rmtree(gen)
    n = 0
    for root, _dirs, files in os.walk(build_dir):
        rel = os.path.relpath(root, build_dir)
        if "CMakeFiles" in rel.split(os.sep):
            continue
        for f in files:
            if f.endswith((".h", ".def", ".inc", ".modulemap")) and "/include" in "/" + rel:
                if os.path.normpath(os.path.join(rel, f)) in built:
                    continue  # produced by a build edge, not by configure
                src = os.path.join(root, f)
                dst = os.path.join(gen, rel, f)
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                shutil.copy2(src, dst)
                n += 1
    return n


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--build", required=True, help="configured cross build dir")
    ap.add_argument("--subst", action="append", default=[], help="VAR=PATH")
    ap.add_argument("--pre-subst", action="append", default=[], help="VAR=PATH, prerequisites only")
    ap.add_argument("--out", required=True)
    ap.add_argument("--bootstrap-tool", action="append", default=[], help="TOOL:MINTOOL:TARGET")
    ap.add_argument("--full-archives", action="store_true",
                    help="real archives (installed libraries) instead of thin ones")
    ap.add_argument("targets", nargs="+")
    a = ap.parse_args()
    build = os.path.abspath(a.build)
    rules, globs, edges = parse_ninja(os.path.join(build, "build.ninja"))
    by_out = {}
    for e in edges:
        for o in e.outs:
            by_out[o] = e
    missing = [t for t in a.targets if t not in by_out]
    if missing:
        sys.exit("ninja2bmake: unknown targets: " + " ".join(missing))
    for spec in a.bootstrap_tool:
        print("ninja2bmake: %s: %d steps use the bootstrap tool" % (spec, use_bootstrap_tool(spec, by_out)))
    order = closure(a.targets, by_out)
    pairs = [tuple(s.split("=", 1)) for s in a.subst]
    pairs.append(("LLVM_OBJTOP", build))
    sub = Subst(pairs, build, [tuple(s.split("=", 1)) for s in a.pre_subst])
    os.makedirs(a.out, exist_ok=True)
    kinds, pregen = emit(order, by_out, rules, globs, sub, build, a.out,
                         "qcS" if a.full_archives else "qcST")
    nhdr = copy_config_headers(build, a.out, {os.path.normpath(o) for o in by_out if not os.path.isabs(o)})
    # Build-tree files that are inputs to an edge but made by no edge were
    # written by CMake at configure time (clang-driver.cpp, ...): ship them.
    nin = 0
    for e in order:
        for p in e.ins + e.implicit:
            rel = p[len(build) + 1 :] if p.startswith(build + "/") else p
            if os.path.isabs(rel) or rel in by_out or not os.path.isfile(os.path.join(build, rel)):
                continue
            dst = os.path.join(a.out, "gen", rel)
            if not os.path.exists(dst):
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                shutil.copy2(os.path.join(build, rel), dst)
                nin += 1
    print("ninja2bmake: %d configure-time inputs copied to gen/" % nin)
    if pregen:
        # Version headers come from a CMake script reading the host's git
        # state; build them here with ninja and ship the results in gen/.
        import subprocess
        for o in pregen:
            subprocess.run(edge_command(by_out[o], rules, globs), shell=True, check=True)
        for o in pregen:
            dst = os.path.join(a.out, "gen", o)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copy2(os.path.join(build, o), dst)
        print("ninja2bmake: %d version headers pre-generated: %s" % (len(pregen), " ".join(pregen)))
    print("ninja2bmake: %d configure-time headers copied to gen/" % nhdr)
    print("ninja2bmake: %(compile)d compiles, %(archive)d archives, %(link)d links, %(custom)d custom" % kinds)


if __name__ == "__main__":
    main()
