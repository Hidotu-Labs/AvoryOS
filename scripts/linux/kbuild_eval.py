"""Evaluator for the subset of make syntax used by Kbuild files."""

import os
import re


# Flags the generator drops deliberately.  Warnings are governed by the
# central LINUX_CFLAGS in kernel/GNUmakefile (documented in the gap log), and
# CONFIG_FRAME_WARN is not part of the AvoryOS config.
DROP_FLAG_PATTERNS = [
    re.compile(r"^-W"),
]


class MakeError(Exception):
    pass


def split_words(value):
    return value.split()


def split_func_args(body):
    """Split a function body into arguments on top-level commas."""
    args = []
    depth = 0
    current = []
    i = 0
    while i < len(body):
        c = body[i]
        if c == "$" and i + 1 < len(body) and body[i + 1] in "({":
            depth += 1
            current.append(c)
            current.append(body[i + 1])
            i += 2
            continue
        if c in ")" and depth:
            depth -= 1
            current.append(c)
            i += 1
            continue
        if c == "," and depth == 0:
            args.append("".join(current))
            current = []
            i += 1
            continue
        current.append(c)
        i += 1
    args.append("".join(current))
    return args


def match_percent(pattern, word):
    if "%" not in pattern:
        return pattern == word
    prefix, suffix = pattern.split("%", 1)
    return (word.startswith(prefix) and word.endswith(suffix)
            and len(word) >= len(prefix) + len(suffix))


def patsubst(pattern, replacement, text):
    out = []
    for word in split_words(text):
        if not match_percent(pattern, word):
            out.append(word)
            continue
        if "%" not in pattern:
            out.append(replacement)
            continue
        prefix, suffix = pattern.split("%", 1)
        stem = word[len(prefix):len(word) - len(suffix)] if suffix else word[len(prefix):]
        out.append(replacement.replace("%", stem, 1))
    return " ".join(out)


class Evaluator:
    def __init__(self, tree):
        self.tree = tree
        self.vars = {}
        self.cond_stack = []
        self.includes = []
        self.include_stack = []
        self.unknown = []          # unsupported constructs
        self.undefined_used = set()
        self.dropped_flags = []
        self.pushed_files = []

    # -- variable helpers ---------------------------------------------------
    def active(self):
        return all(frame["active"] for frame in self.cond_stack)

    def var_raw(self, name):
        entry = self.vars.get(name)
        if entry is None:
            self.undefined_used.add(name)
            return None
        return entry

    def var_value(self, name):
        entry = self.vars.get(name)
        if entry is None:
            self.undefined_used.add(name)
            return ""
        value, simple = entry
        return value if simple else self.expand(value)

    def set_var(self, name, op, rhs):
        if not name:
            raise MakeError("empty variable name in assignment")
        if op == "?=":
            if name not in self.vars:
                self.vars[name] = [rhs, False]
            return
        if op == "=":
            self.vars[name] = [rhs, False]
            return
        if op == ":=":
            self.vars[name] = [self.expand(rhs), True]
            return
        if op == "+=":
            if name not in self.vars:
                self.vars[name] = [rhs, False]
                return
            value, simple = self.vars[name]
            if simple:
                self.vars[name] = [(value + " " + self.expand(rhs)).strip(), True]
            else:
                self.vars[name] = [(value + " " + rhs).strip(), False]
            return
        raise MakeError("unknown assignment operator %r" % op)

    # -- expansion ----------------------------------------------------------
    def expand(self, text):
        out = []
        i = 0
        while i < len(text):
            c = text[i]
            if c == "$" and i + 1 < len(text):
                nxt = text[i + 1]
                if nxt == "$":
                    out.append("$")
                    i += 2
                    continue
                if nxt in "({":
                    close = ")" if nxt == "(" else "}"
                    j = i + 2
                    depth = 1
                    while j < len(text) and depth:
                        if text[j] == nxt:
                            depth += 1
                        elif text[j] == close:
                            depth -= 1
                        j += 1
                    if depth:
                        raise MakeError("unbalanced reference in %r" % text)
                    out.append(self.eval_ref(text[i + 2:j - 1]))
                    i = j
                    continue
            out.append(c)
            i += 1
        return "".join(out)

    def eval_ref(self, body):
        body = body.strip()
        if not body:
            return ""
        space = body.find(" ")
        if space == -1:
            return self.var_value(body)
        name = body[:space]
        args = split_func_args(body[space + 1:])
        return self.call_function(name, args, body)

    def call_function(self, name, args, full):
        def arg(i, default=""):
            return args[i] if i < len(args) else default

        if name == "addprefix":
            return " ".join(self.expand(arg(0)) + w
                            for w in split_words(self.expand(arg(1))))
        if name == "addsuffix":
            return " ".join(w + self.expand(arg(0))
                            for w in split_words(self.expand(arg(1))))
        if name == "filter":
            patterns = split_words(self.expand(arg(0)))
            return " ".join(w for w in split_words(self.expand(arg(1)))
                            if any(match_percent(p, w) for p in patterns))
        if name == "filter-out":
            patterns = split_words(self.expand(arg(0)))
            return " ".join(w for w in split_words(self.expand(arg(1)))
                            if not any(match_percent(p, w) for p in patterns))
        if name == "patsubst":
            return patsubst(self.expand(arg(0)), self.expand(arg(1)),
                            self.expand(arg(2)))
        if name == "subst":
            return self.expand(arg(2)).replace(self.expand(arg(0)),
                                               self.expand(arg(1)))
        if name == "strip":
            return " ".join(split_words(self.expand(arg(0))))
        if name == "sort":
            return " ".join(sorted(set(split_words(self.expand(arg(0))))))
        if name == "firstword":
            words = split_words(self.expand(arg(0)))
            return words[0] if words else ""
        if name == "word":
            idx = int(self.expand(arg(0)).strip() or "0")
            words = split_words(self.expand(arg(1)))
            return words[idx - 1] if 0 < idx <= len(words) else ""
        if name == "words":
            return str(len(split_words(self.expand(arg(0)))))
        if name == "notdir":
            return " ".join(os.path.basename(w)
                            for w in split_words(self.expand(arg(0))))
        if name == "dir":
            return " ".join(os.path.dirname(w) + "/"
                            for w in split_words(self.expand(arg(0))))
        if name == "basename":
            return " ".join(os.path.splitext(w)[0]
                            for w in split_words(self.expand(arg(0))))
        if name == "if":
            cond = self.expand(arg(0))
            return self.expand(arg(1)) if cond.strip() else self.expand(arg(2))
        if name == "call":
            callee = self.expand(arg(0)).strip()
            rest = ",".join(args[1:])
            return self.call_builtin(callee, rest)
        if name in ("info", "warning"):
            self.expand(arg(0))
            return ""
        if name == "error":
            raise MakeError("$(error %s)" % self.expand(arg(0)))
        if name == "shell":
            raise MakeError("$(shell ...) is not supported: %s" % full)
        self.unknown.append("$(%s ...)" % name)
        return ""

    def call_builtin(self, callee, rest):
        if callee == "test-lt":
            args = split_func_args(rest)
            if len(args) != 2:
                raise MakeError("$(call test-lt,...) requires two operands")
            values = [self.expand(arg).strip() for arg in args]
            # Kbuild's shell test is false for an absent FRAME_WARN value.
            if not all(values):
                return ""
            try:
                return "y" if int(values[0]) < int(values[1]) else ""
            except ValueError:
                raise MakeError("test-lt operands must be integers: %r" % values)
        if callee == "cc-option":
            # Host GCC supports the options these trees probe for.
            return " ".join(split_words(self.expand(rest)))
        if callee == "cc-disable-warning":
            return "-Wno-" + self.expand(rest).strip()
        if callee == "gcc-min-version":
            return "y"
        raise MakeError("$(call %s,...) is not supported" % callee)

    # -- parsing ------------------------------------------------------------
    def push_cond(self, directive, argument):
        parent = self.active()
        value = None
        if directive in ("ifdef", "ifndef"):
            var = self.expand(argument).strip()
            defined = var in self.vars and bool(self.var_value(var).strip())
            value = defined
            if directive == "ifndef":
                value = not value
        elif directive in ("ifeq", "ifneq"):
            a, b = self.parse_ifeq(argument)
            value = self.expand(a).strip() == self.expand(b).strip()
            if directive == "ifneq":
                value = not value
        else:
            raise MakeError("unknown conditional %r" % directive)
        if not parent:
            value = False
        self.cond_stack.append({"active": value, "taken": value,
                                "else_seen": False})

    @staticmethod
    def parse_ifeq(argument):
        argument = argument.strip()
        if argument.startswith("(") and argument.endswith(")"):
            args = split_func_args(argument[1:-1])
            if len(args) == 2:
                return args[0], args[1]
            raise MakeError("cannot parse %r" % argument)
        m = re.match(r'^(["\'])(.*?)\1\s+(["\'])(.*?)\3$', argument)
        if m:
            return m.group(2), m.group(4)
        raise MakeError("cannot parse %r" % argument)

    def handle_else(self, rest):
        if not self.cond_stack:
            raise MakeError("else without conditional")
        frame = self.cond_stack[-1]
        if frame["else_seen"] and not rest.strip():
            raise MakeError("duplicate else")
        if rest.strip():
            # else-if: re-test under the same frame.
            if frame["else_seen"]:
                raise MakeError("else-if after else")
            directive, argument = rest.strip().split(None, 1)
            parent = all(f["active"] for f in self.cond_stack[:-1])
            value = False
            if parent and not frame["taken"]:
                if directive in ("ifdef", "ifndef"):
                    var = self.expand(argument).strip()
                    defined = (var in self.vars
                               and bool(self.var_value(var).strip()))
                    value = defined if directive == "ifdef" else not defined
                elif directive in ("ifeq", "ifneq"):
                    a, b = self.parse_ifeq(argument)
                    value = self.expand(a).strip() == self.expand(b).strip()
                    if directive == "ifneq":
                        value = not value
                else:
                    raise MakeError("unknown else-if %r" % directive)
            frame["active"] = value
            frame["taken"] = frame["taken"] or value
            return
        frame["else_seen"] = True
        frame["active"] = (not frame["taken"]
                           and all(f["active"]
                                   for f in self.cond_stack[:-1]))

    def parse_file(self, rel):
        rel = os.path.normpath(rel).replace(os.sep, "/")
        abs_path = os.path.join(self.tree, rel)
        if not os.path.isfile(abs_path):
            raise MakeError("include not found: %s" % rel)
        if rel in self.include_stack:
            raise MakeError("include cycle: %s" % " -> ".join(
                self.include_stack + [rel]))
        self.include_stack.append(rel)
        self.includes.append(rel)
        with open(abs_path, "r", encoding="utf-8", errors="replace") as f:
            raw_lines = f.read().split("\n")
        i = 0
        while i < len(raw_lines):
            line = raw_lines[i]
            # Recipes have no bearing on the object/include closure collected
            # here. Kbuild-generated sources (cfg80211's certificate objects,
            # for example) may include ordinary recipes in the same file.
            if line.startswith("\t"):
                i += 1
                continue
            while line.endswith("\\") and i + 1 < len(raw_lines):
                i += 1
                line = line[:-1] + " " + raw_lines[i]
            i += 1
            line = self.strip_comment(line)
            stripped = line.strip()
            if not stripped:
                continue

            m = re.match(r"^(ifdef|ifndef|ifeq|ifneq)\b\s*(.*)$", stripped)
            if m:
                self.push_cond(m.group(1), m.group(2))
                continue
            m = re.match(r"^endif\b", stripped)
            if m:
                if not self.cond_stack:
                    raise MakeError("endif without conditional in %s" % rel)
                self.cond_stack.pop()
                continue
            m = re.match(r"^else\b\s*(.*)$", stripped)
            if m:
                self.handle_else(m.group(1))
                continue
            if not self.active():
                continue

            m = re.match(r"^-?include\s+(.*)$", stripped)
            if m:
                for inc in split_words(self.expand(m.group(1))):
                    inc = inc.strip()
                    if not inc:
                        continue
                    if os.path.isabs(inc):
                        inc = inc.lstrip("/")
                    self.parse_file(inc)
                continue

            m = re.match(r"^([^=]*?)\s*(\+=|\?=|:=|=)\s*(.*)$", line, re.S)
            if m:
                name = self.expand(m.group(1)).strip()
                self.set_var(name, m.group(2), m.group(3))
                continue

            # Ignore ordinary prerequisite rules that begin with a computed
            # target. They do not contribute objects, include flags or
            # generated data to this source subset.
            if stripped.startswith("$(") and re.match(r"^\$\([^)]*\).*:", stripped):
                continue

            if stripped.startswith("$("):
                self.expand(stripped)
                continue

            raise MakeError("unsupported line in %s: %r" % (rel, stripped))
        self.include_stack.pop()

    @staticmethod
    def strip_comment(line):
        # The Makefiles in these trees have no '#' inside expansions or
        # values; a plain first-'#' cut matches GNU make closely enough.
        idx = line.find("#")
        return line if idx < 0 else line[:idx]

    # -- collection ---------------------------------------------------------
    def normalize_obj(self, entry, base):
        if not entry.endswith(".o"):
            raise MakeError("object entry without .o: %r" % entry)
        path = os.path.normpath(os.path.join(base, entry[:-2] + ".c"))
        path = path.replace(os.sep, "/")
        if path.startswith("../") or os.path.isabs(path):
            raise MakeError("object escapes the tree: %r" % entry)
        if not os.path.isfile(os.path.join(self.tree, path)):
            raise MakeError("missing source for %r: %s" % (entry, path))
        return path

    def collect_objects(self, var, base):
        raw = self.expand("$(%s)" % var)
        seen = set()
        objects = []
        duplicates = []
        for entry in split_words(raw):
            obj = self.normalize_obj(entry, base)
            if obj in seen:
                duplicates.append(obj)
                continue
            seen.add(obj)
            objects.append(obj)
        return objects, duplicates

    def collect_include_flags(self):
        raw = (self.expand("$(ccflags-y)") + " "
               + self.expand("$(subdir-ccflags-y)"))
        flags = []
        tokens = iter(split_words(raw))
        for token in tokens:
            if token in ("-I", "-D"):
                argument = next(tokens, None)
                if argument is None:
                    raise MakeError("missing argument after %s" % token)
                token += argument
            if token.startswith("-I"):
                path = token[2:]
                if os.path.isabs(path):
                    path = path.lstrip("/")
                path = os.path.normpath(path).replace(os.sep, "/")
                if not os.path.isdir(os.path.join(self.tree, path)):
                    raise MakeError("include directory missing: %s" % path)
                if not os.path.isabs(path):
                    path = self.prefix + "/" + path
                flag = "-I" + path
                if flag not in flags:
                    flags.append(flag)
                continue
            if token.startswith("-D"):
                if token not in flags:
                    flags.append(token)
                continue
            if any(p.match(token) for p in DROP_FLAG_PATTERNS):
                self.dropped_flags.append(token)
                continue
            self.dropped_flags.append(token)
        return flags

    def collect_per_file_flags(self, base, objects=None):
        rules = []
        self.per_file_removals = []
        for name in sorted(self.vars):
            if not name.startswith("CFLAGS_"):
                continue
            remove = name.startswith("CFLAGS_REMOVE_")
            obj = name[len("CFLAGS_REMOVE_" if remove else "CFLAGS_"):]
            if not obj.endswith(".o"):
                continue
            path = os.path.normpath(os.path.join(base, obj[:-2] + ".c"))
            path = path.replace(os.sep, "/")
            if path.startswith("../") or os.path.isabs(path):
                self.unknown.append("CFLAGS_ key escapes the tree: %s" % obj)
                continue
            # Kbuild contains flags for unselected and occasionally renamed
            # objects. They have no effect on this configuration.
            if objects is not None and path not in objects:
                continue
            if not os.path.isfile(os.path.join(self.tree, path)):
                self.unknown.append("CFLAGS_ key has no source: %s" % obj)
                continue
            value = self.expand("$(%s)" % name)
            kept = [t for t in split_words(value)
                    if not any(p.match(t) for p in DROP_FLAG_PATTERNS)
                    and not t.startswith("-Wframe-larger-than")]
            dropped = [t for t in split_words(value) if t not in kept]
            self.dropped_flags.extend(dropped)
            if kept:
                (self.per_file_removals if remove else rules).append(
                    (path, " ".join(kept)))
        return rules
