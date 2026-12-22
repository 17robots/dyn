#!/usr/bin/env python3
"""Generate Dyn FFI declarations from C11 headers.

Includes a pure-Python C11 preprocessor (#include, #define/#undef, object and
function-like macros, #if/#elif/#else/#endif/#ifdef/#ifndef, #pragma pack/once)
and a recursive-descent C11 declaration parser mapping structs, packed structs,
align(N) structs, bitfields, untagged unions, enums, typedefs, function
pointers, i128/u128/f16, and extern functions directly to Dyn.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import shlex
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field


INTEGER_TYPES = {
    "char": "c.char",
    "signed char": "i8",
    "unsigned char": "u8",
    "bool": "bool",
    "_Bool": "bool",
    "int8_t": "i8",
    "uint8_t": "u8",
    "int16_t": "i16",
    "uint16_t": "u16",
    "int32_t": "i32",
    "uint32_t": "u32",
    "int64_t": "i64",
    "uint64_t": "u64",
    "__int128": "i128",
    "__int128_t": "i128",
    "signed __int128": "i128",
    "unsigned __int128": "u128",
    "__uint128_t": "u128",
    "int128_t": "i128",
    "uint128_t": "u128",
    "short": "i16",
    "short int": "i16",
    "signed short": "i16",
    "signed short int": "i16",
    "unsigned short": "u16",
    "unsigned short int": "u16",
    "int": "i32",
    "signed": "i32",
    "signed int": "i32",
    "unsigned": "u32",
    "unsigned int": "u32",
    "long": "c.long",
    "long int": "c.long",
    "signed long": "c.long",
    "signed long int": "c.long",
    "unsigned long": "c.unsigned_long",
    "unsigned long int": "c.unsigned_long",
    "long long": "i64",
    "long long int": "i64",
    "signed long long": "i64",
    "signed long long int": "i64",
    "unsigned long long": "u64",
    "unsigned long long int": "u64",
    "size_t": "usize",
    "ssize_t": "isize",
    "ptrdiff_t": "isize",
    "intptr_t": "isize",
    "uintptr_t": "usize",
    "_Float16": "f16",
    "__fp16": "f16",
    "float": "f32",
    "double": "f64",
    "void": "void",
}

KEYWORDS = set("""distinct packed align is union use type struct enum pub fn extern const if else
for in return break continue defer errdefer case true false nil rawptr bool void any string str
i8 i16 i32 i64 i128 u8 u16 u32 u64 u128 f16 f32 f64 usize isize try catch fail thread_local""".split())


def safe_name(name: str) -> str:
    """Prefix C names that Dyn reserves; extern link names keep the C spelling."""
    return "c_" + name if name in KEYWORDS else name


def strip_comments(text: str) -> str:
    text = re.sub(r"\\\r?\n", "", text)
    pattern = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*[\s\S]*?\*/|//[^\n]*')
    return pattern.sub(
        lambda m: m.group() if m.group()[0] in "'\"" else "".join("\n" if c == "\n" else " " for c in m.group()),
        text,
    )


def string_literal(value: str) -> str:
    """Translate ordinary C string escapes to Dyn byte escapes without eval."""
    if not re.fullmatch(r'"(?:[^"\\\n]|\\.)*"', value):
        raise ValueError("not a single ordinary C string literal")
    data = bytearray()
    at = 1
    escapes = {
        "a": 7, "b": 8, "f": 12, "n": 10, "r": 13, "t": 9,
        "v": 11, "\\": 92, '"': 34, "'": 39, "?": 63,
    }
    while at < len(value) - 1:
        if value[at] != "\\":
            data.extend(value[at].encode("utf-8"))
            at += 1
            continue
        at += 1
        char = value[at]
        at += 1
        if char in escapes:
            data.append(escapes[char])
        elif char in "01234567":
            digits = char
            while at < len(value) - 1 and len(digits) < 3 and value[at] in "01234567":
                digits += value[at]
                at += 1
            number = int(digits, 8)
            if number > 255:
                raise ValueError("octal escape outside one byte")
            data.append(number)
        elif char == "x":
            start = at
            while at < len(value) - 1 and value[at] in "0123456789abcdefABCDEF":
                at += 1
            if at == start:
                raise ValueError("empty hex escape")
            number = int(value[start:at], 16)
            if number > 255:
                raise ValueError("hex escape outside one byte")
            data.append(number)
        else:
            raise ValueError("unsupported C string escape")
    escaped = {10: r"\n", 13: r"\r", 9: r"\t", 34: r'\"', 92: r"\\"}
    return '"' + "".join(
        escaped.get(byte, chr(byte) if 32 <= byte < 127 else f"\\x{byte:02x}") for byte in data
    ) + '"'


def parse_c_int(tok: str) -> int:
    m = re.fullmatch(r"(0[xX][0-9a-fA-F]+|0[bB][01]+|0[0-7]*|[1-9][0-9]*)([uUlL]*)", tok)
    if not m:
        raise ValueError(f"bad integer literal {tok!r}")
    digits = m.group(1)
    if digits.lower().startswith("0x"):
        return int(digits, 16)
    if digits.lower().startswith("0b"):
        return int(digits, 2)
    if digits.startswith("0") and len(digits) > 1:
        return int(digits, 8)
    return int(digits, 10)


def parse_c_char(tok: str) -> int:
    inner = tok[1:-1]
    if not inner:
        raise ValueError("empty char literal")
    if inner[0] != "\\":
        return ord(inner[0])
    if len(inner) < 2:
        raise ValueError(f"incomplete escape in char literal: {tok!r}")
    c = inner[1]
    if c in "01234567":
        j = 1
        while j < len(inner) and j < 4 and inner[j] in "01234567":
            j += 1
        return int(inner[1:j], 8)
    esc = {
        "a": 7, "b": 8, "f": 12, "n": 10, "r": 13, "t": 9, "v": 11,
        "\\": 92, "'": 39, '"': 34, "?": 63,
    }
    if c in esc:
        return esc[c]
    if c == "x" and len(inner) >= 3:
        return int(inner[2:], 16)
    return ord(inner[-1])


# ---- Safe C11 Constant Expression Evaluator ----

_EXPR_TOK_RE = re.compile(
    r"\s*(?:(0[xX][0-9a-fA-F]+[uUlL]*|0[bB][01]+[uUlL]*|[0-9]+[uUlL]*)|"
    r"('(?:\\.|[^'\\])+')|"
    r"([A-Za-z_]\w*)|"
    r"(<<|>>|<=|>=|==|!=|&&|\|\||[+\-*/%&|^~!<>=?:()]))"
)


class _ConstExprEval:
    def __init__(self, expr: str, env: dict[str, int] | None = None, *, undefined_zero: bool = False):
        self.tokens: list[tuple[str, str]] = []
        pos = 0
        while pos < len(expr):
            if expr[pos].isspace():
                pos += 1
                continue
            m = _EXPR_TOK_RE.match(expr, pos)
            if not m:
                raise ValueError(f"unexpected char in expr: {expr[pos:]!r}")
            pos = m.end()
            if m.group(1) is not None:
                self.tokens.append(("INT", m.group(1)))
            elif m.group(2) is not None:
                self.tokens.append(("CHAR", m.group(2)))
            elif m.group(3) is not None:
                self.tokens.append(("ID", m.group(3)))
            else:
                self.tokens.append(("OP", m.group(4)))
        self.at = 0
        self.env = env or {}
        self.undefined_zero = undefined_zero

    def peek(self) -> tuple[str, str] | None:
        return self.tokens[self.at] if self.at < len(self.tokens) else None

    def take(self, expected: str | None = None) -> tuple[str, str]:
        tok = self.peek()
        if tok is None or (expected is not None and tok[1] != expected):
            raise ValueError(f"expected {expected!r}, got {tok!r}")
        self.at += 1
        return tok

    def eval(self) -> int:
        val = self.parse_ternary()
        if self.peek() is not None:
            raise ValueError(f"trailing token {self.peek()!r}")
        return val

    def parse_ternary(self) -> int:
        cond = self.parse_lor()
        if self.peek() == ("OP", "?"):
            self.take("?")
            t = self.parse_ternary()
            self.take(":")
            f = self.parse_ternary()
            return t if cond else f
        return cond

    def parse_lor(self) -> int:
        v = self.parse_land()
        while self.peek() == ("OP", "||"):
            self.take()
            r = self.parse_land()
            v = 1 if (v or r) else 0
        return v

    def parse_land(self) -> int:
        v = self.parse_bor()
        while self.peek() == ("OP", "&&"):
            self.take()
            r = self.parse_bor()
            v = 1 if (v and r) else 0
        return v

    def parse_bor(self) -> int:
        v = self.parse_bxor()
        while self.peek() == ("OP", "|"):
            self.take()
            v |= self.parse_bxor()
        return v

    def parse_bxor(self) -> int:
        v = self.parse_band()
        while self.peek() == ("OP", "^"):
            self.take()
            v ^= self.parse_band()
        return v

    def parse_band(self) -> int:
        v = self.parse_eq()
        while self.peek() == ("OP", "&"):
            self.take()
            v &= self.parse_eq()
        return v

    def parse_eq(self) -> int:
        v = self.parse_rel()
        while self.peek() in (("OP", "=="), ("OP", "!=")):
            op = self.take()[1]
            r = self.parse_rel()
            v = int(v == r) if op == "==" else int(v != r)
        return v

    def parse_rel(self) -> int:
        v = self.parse_shift()
        while self.peek() in (("OP", "<"), ("OP", "<="), ("OP", ">"), ("OP", ">=")):
            op = self.take()[1]
            r = self.parse_shift()
            if op == "<":
                v = int(v < r)
            elif op == "<=":
                v = int(v <= r)
            elif op == ">":
                v = int(v > r)
            else:
                v = int(v >= r)
        return v

    def parse_shift(self) -> int:
        v = self.parse_add()
        while self.peek() in (("OP", "<<"), ("OP", ">>")):
            op = self.take()[1]
            r = self.parse_add()
            if r < 0 or r > 63:
                raise ValueError("shift out of range")
            v = (v << r) if op == "<<" else (v >> r)
        return v

    def parse_add(self) -> int:
        v = self.parse_mul()
        while self.peek() in (("OP", "+"), ("OP", "-")):
            op = self.take()[1]
            r = self.parse_mul()
            v = v + r if op == "+" else v - r
        return v

    def parse_mul(self) -> int:
        v = self.parse_unary()
        while self.peek() in (("OP", "*"), ("OP", "/"), ("OP", "%")):
            op = self.take()[1]
            r = self.parse_unary()
            if op == "*":
                v *= r
            else:
                if r == 0:
                    raise ValueError("division by zero")
                q = abs(v) // abs(r)
                if (v < 0) != (r < 0):
                    q = -q
                v = q if op == "/" else (v - q * r)
        return v

    def parse_unary(self) -> int:
        tok = self.peek()
        if tok == ("OP", "+"):
            self.take()
            return +self.parse_unary()
        if tok == ("OP", "-"):
            self.take()
            return -self.parse_unary()
        if tok == ("OP", "~"):
            self.take()
            return ~self.parse_unary()
        if tok == ("OP", "!"):
            self.take()
            return int(not self.parse_unary())
        return self.parse_primary()

    def parse_primary(self) -> int:
        tok = self.peek()
        if tok is None:
            raise ValueError("unexpected end of expression")
        if tok == ("OP", "("):
            self.take("(")
            v = self.parse_ternary()
            self.take(")")
            return v
        if tok[0] == "INT":
            self.take()
            return parse_c_int(tok[1])
        if tok[0] == "CHAR":
            self.take()
            return parse_c_char(tok[1])
        if tok[0] == "ID":
            self.take()
            if tok[1] in self.env:
                return self.env[tok[1]]
            if self.undefined_zero:
                return 0
            raise ValueError(f"unknown identifier {tok[1]!r}")
        raise ValueError(f"unexpected token {tok!r}")


def eval_const_expr(expr: str, env: dict[str, int] | None = None, *, undefined_zero: bool = False) -> int:
    return _ConstExprEval(expr, env, undefined_zero=undefined_zero).eval()


# ---- C11 Preprocessor ----

@dataclass
class Macro:
    name: str
    params: list[str] | None  # None = object-like
    body: str


class CPreprocessor:
    def __init__(self, include_dirs: list[pathlib.Path] | None = None, defines: dict[str, str] | None = None):
        self.include_dirs: list[pathlib.Path] = list(include_dirs or [])
        self.macros: dict[str, Macro] = {}
        self.pragma_once: set[pathlib.Path] = set()
        self.const_macros: list[tuple[str, str]] = []  # (name, raw_body) from root/included files
        self.unsupported_macros: list[str] = []
        self.pack_stack: list[int] = []
        self.current_pack: int = 0
        for name, val in (defines or {}).items():
            self.macros[name] = Macro(name, None, val)

    def _expand_defined(self, expr: str) -> str:
        def repl(m: re.Match[str]) -> str:
            ident = m.group(1) or m.group(2)
            return "1" if ident in self.macros else "0"
        return re.sub(r"\bdefined\s*(?:\(\s*([A-Za-z_]\w*)\s*\)|([A-Za-z_]\w*))", repl, expr)

    def _split_macro_args(self, text: str, start: int) -> tuple[list[str], int] | None:
        if start >= len(text) or text[start] != "(":
            return None
        depth = 0
        cur: list[str] = []
        args: list[str] = []
        i = start
        in_str: str | None = None
        while i < len(text):
            ch = text[i]
            if in_str:
                cur.append(ch)
                if ch == "\\" and i + 1 < len(text):
                    i += 1
                    cur.append(text[i])
                elif ch == in_str:
                    in_str = None
                i += 1
                continue
            if ch in ('"', "'"):
                in_str = ch
                cur.append(ch)
            elif ch == "(":
                if depth > 0:
                    cur.append(ch)
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0:
                    arg = "".join(cur).strip()
                    if arg or args:
                        args.append(arg)
                    return args, i + 1
                cur.append(ch)
            elif ch == "," and depth == 1:
                args.append("".join(cur).strip())
                cur = []
            else:
                cur.append(ch)
            i += 1
        return None

    MAX_EXPAND_STEPS = 50000
    MAX_EXPAND_CHARS = 2 * 1024 * 1024

    def expand(self, text: str, seen: frozenset[str] = frozenset(),
               _budget: list[int] | None = None) -> str:
        budget = _budget if _budget is not None else [self.MAX_EXPAND_STEPS, self.MAX_EXPAND_CHARS]
        out: list[str] = []
        i = 0
        n = len(text)
        while i < n:
            ch = text[i]
            if ch in ('"', "'"):
                q = ch
                j = i + 1
                while j < n:
                    if text[j] == "\\" and j + 1 < n:
                        j += 2
                        continue
                    if text[j] == q:
                        j += 1
                        break
                    j += 1
                chunk = text[i:j]
                budget[1] -= len(chunk)
                if budget[1] < 0:
                    raise ValueError("macro expansion output exceeds limit")
                out.append(chunk)
                i = j
                continue
            if ch.isalpha() or ch == "_":
                j = i + 1
                while j < n and (text[j].isalnum() or text[j] == "_"):
                    j += 1
                ident = text[i:j]
                macro = self.macros.get(ident)
                if macro is not None and ident not in seen:
                    if macro.params is None:
                        budget[0] -= 1
                        if budget[0] < 0:
                            raise ValueError("macro expansion step limit exceeded")
                        out.append(self.expand(macro.body, seen | {ident}, budget))
                        i = j
                        continue
                    k = j
                    while k < n and text[k].isspace():
                        k += 1
                    parsed = self._split_macro_args(text, k)
                    if parsed is not None:
                        args, end_pos = parsed
                        if len(args) == len(macro.params) or (len(macro.params) == 0 and len(args) == 0):
                            budget[0] -= 1
                            if budget[0] < 0:
                                raise ValueError("macro expansion step limit exceeded")
                            body = macro.body
                            arg_map = dict(zip(macro.params, args))
                            # Stringification: single #param (never ## token paste)
                            body = re.sub(
                                r"(?<!#)#(?!#)\s*([A-Za-z_]\w*)",
                                lambda m: json.dumps(arg_map[m.group(1)]) if m.group(1) in arg_map else m.group(0),
                                body,
                            )
                            # Token pasting: a ## b
                            def _subst_ident(m: re.Match[str]) -> str:
                                name = m.group(0)
                                return arg_map.get(name, name)
                            body = re.sub(r"\b[A-Za-z_]\w*\b", _subst_ident, body)
                            body = re.sub(r"\s*##\s*", "", body)
                            if len(body) > budget[1]:
                                raise ValueError("macro expansion output exceeds limit")
                            out.append(self.expand(body, seen | {ident}, budget))
                            i = end_pos
                            continue
                budget[1] -= len(ident)
                if budget[1] < 0:
                    raise ValueError("macro expansion output exceeds limit")
                out.append(ident)
                i = j
                continue
            budget[1] -= 1
            if budget[1] < 0:
                raise ValueError("macro expansion output exceeds limit")
            out.append(ch)
            i += 1
        return "".join(out)

    def _resolve_include(self, name: str, current_dir: pathlib.Path | None, system: bool) -> pathlib.Path | None:
        candidates: list[pathlib.Path] = []
        if not system and current_dir is not None:
            candidates.append(current_dir / name)
        for inc in self.include_dirs:
            candidates.append(inc / name)
        if system and current_dir is not None:
            candidates.append(current_dir / name)
        for cand in candidates:
            if cand.is_file():
                return cand.resolve()
        return None

    def preprocess(self, text: str, current_file: pathlib.Path | None = None, depth: int = 0) -> str:
        if depth > 32:
            raise ValueError("include nesting too deep")
        text = strip_comments(text)
        out_lines: list[str] = []
        # Stack of (parent_active, this_active, any_branch_taken)
        cond_stack: list[tuple[bool, bool, bool]] = []

        def is_active() -> bool:
            return not cond_stack or cond_stack[-1][1]

        current_dir = current_file.parent if current_file else None
        for raw_line in text.splitlines():
            stripped = raw_line.lstrip()
            if stripped.startswith("#"):
                directive = stripped[1:].lstrip()
                parts = directive.split(None, 1)
                cmd = parts[0] if parts else ""
                rest = parts[1].strip() if len(parts) > 1 else ""

                if cmd == "ifdef":
                    parent = is_active()
                    ident = rest.split()[0] if rest else ""
                    taken = parent and (ident in self.macros)
                    cond_stack.append((parent, taken, taken))
                    continue
                if cmd == "ifndef":
                    parent = is_active()
                    ident = rest.split()[0] if rest else ""
                    taken = parent and (ident not in self.macros)
                    cond_stack.append((parent, taken, taken))
                    continue
                if cmd == "if":
                    parent = is_active()
                    taken = False
                    if parent:
                        expanded = self.expand(self._expand_defined(rest))
                        try:
                            taken = bool(eval_const_expr(expanded, undefined_zero=True))
                        except ValueError:
                            taken = False
                    cond_stack.append((parent, taken, taken))
                    continue
                if cmd == "elif":
                    if not cond_stack:
                        continue
                    parent, _, any_taken = cond_stack.pop()
                    taken = False
                    if parent and not any_taken:
                        expanded = self.expand(self._expand_defined(rest))
                        try:
                            taken = bool(eval_const_expr(expanded, undefined_zero=True))
                        except ValueError:
                            taken = False
                    cond_stack.append((parent, taken, any_taken or taken))
                    continue
                if cmd == "else":
                    if not cond_stack:
                        continue
                    parent, _, any_taken = cond_stack.pop()
                    taken = parent and not any_taken
                    cond_stack.append((parent, taken, True))
                    continue
                if cmd == "endif":
                    if cond_stack:
                        cond_stack.pop()
                    continue

                if not is_active():
                    continue

                if cmd == "define":
                    m = re.match(r"([A-Za-z_]\w*)(?:\(([^)]*)\))?(?:\s+(.*))?$", rest)
                    if m:
                        mname, mparams, mbody = m.group(1), m.group(2), (m.group(3) or "").strip()
                        if mparams is not None:
                            plist = [p.strip() for p in mparams.split(",") if p.strip()]
                            self.macros[mname] = Macro(mname, plist, mbody)
                            self.unsupported_macros.append(f"macro {mname}: function-like macros require a C wrapper")
                        else:
                            self.macros[mname] = Macro(mname, None, mbody)
                            if mbody:
                                self.const_macros.append((mname, mbody))
                    continue
                if cmd == "undef":
                    ident = rest.split()[0] if rest else ""
                    self.macros.pop(ident, None)
                    continue
                if cmd == "include":
                    m = re.match(r'(["<])([^">]+)[">]', rest)
                    if m:
                        system = m.group(1) == "<"
                        inc_path = self._resolve_include(m.group(2), current_dir, system)
                        if inc_path is not None and inc_path not in self.pragma_once:
                            inc_text = inc_path.read_text(encoding="utf-8", errors="replace")
                            out_lines.append(self.preprocess(inc_text, inc_path, depth + 1))
                    continue
                if cmd == "pragma":
                    if rest == "once" and current_file is not None:
                        self.pragma_once.add(current_file.resolve())
                    else:
                        pm = re.match(r"pack\s*\((.*)\)", rest)
                        if pm:
                            parg = pm.group(1).strip()
                            if parg.startswith("push"):
                                self.pack_stack.append(self.current_pack)
                                parts_p = [p.strip() for p in parg.split(",")]
                                if len(parts_p) >= 2 and parts_p[-1].isdigit():
                                    self.current_pack = int(parts_p[-1])
                                    out_lines.append(f"__DYN_PACK_SET__({self.current_pack});")
                            elif parg.startswith("pop"):
                                self.current_pack = self.pack_stack.pop() if self.pack_stack else 0
                                out_lines.append(f"__DYN_PACK_SET__({self.current_pack});")
                            elif parg == "":
                                self.current_pack = 0
                                out_lines.append("__DYN_PACK_SET__(0);")
                            elif parg.isdigit():
                                self.current_pack = int(parg)
                                out_lines.append(f"__DYN_PACK_SET__({self.current_pack});")
                    continue
                continue

            if not is_active():
                continue
            out_lines.append(self.expand(raw_line))
        return "\n".join(out_lines)


# ---- C11 Recursive-Descent Parser ----

_TOK_RE = re.compile(
    r'\s*(?:("(?:\\.|[^"\\])*")|'
    r"('(?:\\.|[^'\\])*')|"
    r"(0[xX][0-9a-fA-F]+[uUlL]*|0[bB][01]+[uUlL]*|[0-9]+[uUlL]*)|"
    r"([A-Za-z_]\w*)|"
    r"(\.\.\.|<<|>>|<=|>=|==|!=|&&|\|\||->|[{}()\[\];,:*=+\-/%&|^~<>!?]))"
)


@dataclass
class CField:
    name: str
    dyn_type: str
    bit_width: int | None = None


@dataclass
class CRecord:
    kind: str  # "struct" or "union"
    name: str
    fields: list[CField] = field(default_factory=list)
    packed: bool = False
    alignment: int = 0


@dataclass
class CEnum:
    name: str
    items: list[tuple[str, int]] = field(default_factory=list)


@dataclass
class CFn:
    name: str
    params: list[tuple[str, str]]
    variadic: bool
    ret_type: str


class C11Parser:
    def __init__(self, source: str, const_env: dict[str, int]):
        self.tokens: list[tuple[str, str]] = []
        pos = 0
        while pos < len(source):
            if source[pos].isspace():
                pos += 1
                continue
            m = _TOK_RE.match(source, pos)
            if not m:
                pos += 1
                continue
            pos = m.end()
            if m.group(1) is not None:
                self.tokens.append(("STR", m.group(1)))
            elif m.group(2) is not None:
                self.tokens.append(("CHAR", m.group(2)))
            elif m.group(3) is not None:
                self.tokens.append(("INT", m.group(3)))
            elif m.group(4) is not None:
                self.tokens.append(("ID", m.group(4)))
            else:
                self.tokens.append(("SYM", m.group(5)))
        self.at = 0
        self.const_env: dict[str, int] = dict(const_env)
        self.current_pack: int = 0
        self.records: list[CRecord] = []
        self.record_names: set[str] = set()
        self.enums: list[CEnum] = []
        self.typedefs: list[tuple[str, str]] = []
        self.typedef_map: dict[str, str] = {}
        self.functions: list[CFn] = []
        self.unsupported: list[str] = []

    def peek(self, offset: int = 0) -> tuple[str, str] | None:
        idx = self.at + offset
        return self.tokens[idx] if 0 <= idx < len(self.tokens) else None

    def take(self, expected: str | None = None) -> tuple[str, str]:
        tok = self.peek()
        if tok is None or (expected is not None and tok[1] != expected):
            raise ValueError(f"expected {expected!r}, got {tok!r}")
        self.at += 1
        return tok

    def match(self, sym: str) -> bool:
        tok = self.peek()
        if tok is not None and tok[1] == sym:
            self.at += 1
            return True
        return False

    def skip_balanced(self, open_sym: str, close_sym: str) -> None:
        if not self.match(open_sym):
            return
        depth = 1
        while self.peek() is not None and depth > 0:
            t = self.take()[1]
            if t == open_sym:
                depth += 1
            elif t == close_sym:
                depth -= 1

    def parse_attributes(self) -> tuple[bool, int]:
        """Parse __attribute__((...)), _Alignas(N), __declspec(...) returning (packed, align)."""
        packed = False
        align = 0
        while True:
            tok = self.peek()
            if tok is None:
                break
            if tok[1] in ("__attribute__", "__attribute"):
                self.take()
                if self.match("("):
                    if self.match("("):
                        depth = 2
                        while self.peek() is not None and depth > 0:
                            t = self.take()
                            if t[1] == "(":
                                depth += 1
                            elif t[1] == ")":
                                depth -= 1
                            elif t[1] in ("packed", "__packed__"):
                                packed = True
                            elif t[1] in ("aligned", "__aligned__"):
                                if self.match("("):
                                    depth += 1
                                    expr_toks: list[str] = []
                                    sub = 1
                                    while self.peek() is not None and sub > 0:
                                        st = self.take()
                                        if st[1] == "(":
                                            sub += 1
                                            depth += 1
                                            expr_toks.append("(")
                                        elif st[1] == ")":
                                            sub -= 1
                                            depth -= 1
                                            if sub > 0:
                                                expr_toks.append(")")
                                        else:
                                            expr_toks.append(st[1])
                                    try:
                                        align = max(align, eval_const_expr(" ".join(expr_toks), self.const_env))
                                    except ValueError:
                                        pass
                    else:
                        self.skip_balanced("(", ")")
                continue
            if tok[1] in ("_Alignas", "alignas"):
                self.take()
                if self.match("("):
                    expr_toks = []
                    depth = 1
                    while self.peek() is not None and depth > 0:
                        t = self.take()
                        if t[1] == "(":
                            depth += 1
                            expr_toks.append("(")
                        elif t[1] == ")":
                            depth -= 1
                            if depth > 0:
                                expr_toks.append(")")
                        else:
                            expr_toks.append(t[1])
                    try:
                        align = max(align, eval_const_expr(" ".join(expr_toks), self.const_env))
                    except ValueError:
                        pass
                continue
            if tok[1] in ("__declspec", "__extension__", "__inline", "__inline__", "inline", "register", "__restrict", "restrict"):
                self.take()
                if tok[1] == "__declspec":
                    self.skip_balanced("(", ")")
                continue
            break
        return packed, align

    def parse_const_until(self, stop_syms: set[str]) -> int:
        toks: list[str] = []
        depth = 0
        while self.peek() is not None:
            t = self.peek()
            assert t is not None
            if depth == 0 and t[1] in stop_syms:
                break
            if t[1] in ("(", "["):
                depth += 1
            elif t[1] in (")", "]"):
                if depth == 0:
                    break
                depth -= 1
            toks.append(self.take()[1])
        return eval_const_expr(" ".join(toks), self.const_env)

    def parse_enum_body(self, name: str | None) -> str:
        self.take("{")
        items: list[tuple[str, int]] = []
        current = -1
        ok = True
        while self.peek() is not None and self.peek() != ("SYM", "}"):
            t = self.take()
            if t[0] != "ID":
                ok = False
                break
            ename = t[1]
            if self.match("="):
                try:
                    current = self.parse_const_until({",", "}"})
                except ValueError:
                    ok = False
                    while self.peek() is not None and self.peek()[1] not in (",", "}"):
                        self.take()
            else:
                current += 1
            if not -(1 << 31) <= current < (1 << 31):
                ok = False
            items.append((ename, current))
            self.const_env[ename] = current
            self.match(",")
        self.match("}")
        if name and ok:
            self.enums.append(CEnum(name, items))
        elif name:
            self.unsupported.append(f"enum {name}: requires 32-bit constant enumerators")
        return name if (name and ok) else "i32"

    def parse_record_body(self, kind: str, name: str | None, packed: bool, align: int) -> tuple[str | None, CRecord | None]:
        self.take("{")
        if self.current_pack == 1:
            packed = True
        fields: list[CField] = []
        has_bitfield = False
        ok = True
        while self.peek() is not None and self.peek() != ("SYM", "}"):
            f_packed, f_align = self.parse_attributes()
            base_type, base_ro, _, _ = self.parse_type_specifiers()
            if base_type is None:
                ok = False
                while self.peek() is not None and self.peek()[1] not in (";", "}"):
                    self.take()
                self.match(";")
                continue
            if self.match(";"):
                # Anonymous nested struct/union member not representable directly
                ok = False
                continue
            while True:
                fname, ftype = self.parse_declarator(base_type, base_ro)
                bit_width: int | None = None
                if self.match(":"):
                    try:
                        bit_width = self.parse_const_until({",", ";", "}"})
                        has_bitfield = True
                    except ValueError:
                        ok = False
                f_packed2, f_align2 = self.parse_attributes()
                packed = packed or f_packed or f_packed2
                align = max(align, f_align, f_align2)
                if fname is None or ftype is None:
                    ok = False
                else:
                    fields.append(CField(fname, ftype, bit_width))
                if not self.match(","):
                    break
            self.match(";")
        self.match("}")
        if has_bitfield and kind == "struct":
            packed = True
        p2, a2 = self.parse_attributes()
        packed = packed or p2
        align = max(align, a2)
        if not ok:
            if name:
                self.unsupported.append(f"{kind} {name}: contains unsupported field declaration")
            return None, None
        rec = CRecord(kind=kind, name=name or "", fields=fields, packed=packed, alignment=align)
        if name:
            self._register_record(rec)
            return name, rec
        return None, rec

    def _register_record(self, rec: CRecord) -> None:
        if rec.name and rec.name not in self.record_names:
            self.record_names.add(rec.name)
            self.records.append(rec)

    def parse_type_specifiers(self) -> tuple[str | None, bool, CRecord | None, CEnum | None]:
        """Returns (dyn_base_type, is_const, anon_record, anon_enum)."""
        readonly = False
        words: list[str] = []
        packed = False
        align = 0
        anon_rec: CRecord | None = None
        anon_enum: CEnum | None = None

        while True:
            p, a = self.parse_attributes()
            packed = packed or p
            align = max(align, a)
            tok = self.peek()
            if tok is None or tok[0] != "ID":
                break
            w = tok[1]
            if w in ("const", "__const", "__const__"):
                self.take()
                readonly = True
                continue
            if w in ("volatile", "__volatile__", "_Atomic"):
                self.take()
                return None, readonly, None, None
            if w in ("extern", "static", "auto", "typedef"):
                break
            if w in ("struct", "union"):
                self.take()
                p2, a2 = self.parse_attributes()
                packed = packed or p2
                align = max(align, a2)
                tag: str | None = None
                if self.peek() is not None and self.peek()[0] == "ID":
                    tag = self.take()[1]
                if self.peek() == ("SYM", "{"):
                    rname, rec = self.parse_record_body(w, tag, packed, align)
                    if rname:
                        return rname, readonly, rec, None
                    return None, readonly, rec, None
                if tag:
                    return tag, readonly, None, None
                return None, readonly, None, None
            if w == "enum":
                self.take()
                tag = None
                if self.peek() is not None and self.peek()[0] == "ID":
                    tag = self.take()[1]
                if self.peek() == ("SYM", "{"):
                    ename = self.parse_enum_body(tag)
                    if tag:
                        return ename, readonly, None, None
                    # Anonymous enum: return placeholder enum items in anon_enum
                    return "i32", readonly, None, CEnum("", [])
                return tag if tag else "i32", readonly, None, None
            if w in ("signed", "unsigned", "short", "long", "int", "char", "float", "double", "void",
                     "bool", "_Bool", "__int128", "_Float16", "__fp16"):
                self.take()
                words.append(w)
                continue
            if not words:
                if w in INTEGER_TYPES:
                    self.take()
                    return INTEGER_TYPES[w], readonly, None, None
                if w in self.typedef_map or w in self.record_names or any(e.name == w for e in self.enums):
                    self.take()
                    return w, readonly, None, None
                # Could be an external/forward-declared typedef name if followed by *, ID, or )
                nxt = self.peek(1)
                if nxt is not None and (nxt[0] == "ID" or nxt[1] in ("*", "const", ")", ",", ";", "[")):
                    self.take()
                    return w, readonly, None, None
            break

        if not words:
            return None, readonly, anon_rec, anon_enum
        key = " ".join(words)
        mapped = INTEGER_TYPES.get(key)
        return mapped, readonly, anon_rec, anon_enum

    def parse_declarator(self, base_type: str | None, base_ro: bool) -> tuple[str | None, str | None]:
        """Parse pointer prefixes, identifier or function pointer (*name)(params), and array suffixes."""
        if base_type is None:
            return None, None
        cur_type = base_type
        cur_ro = base_ro
        while self.match("*"):
            ptr_const = False
            while self.peek() is not None and self.peek()[0] == "ID" and self.peek()[1] in (
                "const", "__const", "__const__", "restrict", "__restrict", "__restrict__"
            ):
                if self.take()[1].startswith(("const", "__const")):
                    ptr_const = True
            cur_type = "rawptr" if cur_type == "void" else ("*const " if cur_ro else "*") + cur_type
            cur_ro = ptr_const

        name: str | None = None
        if self.peek() == ("SYM", "(") and self.peek(1) == ("SYM", "*"):
            # Function pointer declarator: ret (*name)(params) or nested (*(*name)(...))(...)
            self.take("(")
            self.take("*")
            if self.peek() == ("SYM", "("):
                # Nested function-pointer-returning-function-pointer (e.g. sqlite3_vfs.xDlSym)
                depth = 1
                while self.peek() is not None and depth > 0:
                    t = self.take()
                    if t == ("SYM", "("):
                        depth += 1
                    elif t == ("SYM", ")"):
                        depth -= 1
                    elif name is None and t[0] == "ID" and t[1] not in ("const", "volatile", "restrict"):
                        name = t[1]
                while self.peek() == ("SYM", "("):
                    self.take("(")
                    self.skip_balanced("(", ")")
                return name, "rawptr"
            if self.peek() is not None and self.peek()[0] == "ID":
                name = self.take()[1]
            if not self.match(")"):
                self.skip_balanced("(", ")")
                while self.peek() == ("SYM", "("):
                    self.take("(")
                    self.skip_balanced("(", ")")
                return name, "rawptr"
            params_types = self.parse_param_list_types()
            if params_types is None:
                return name, None
            ret_suffix = "" if cur_type == "void" else f" {cur_type}"
            cur_type = f"fn({', '.join(params_types)}){ret_suffix}"
        elif self.peek() is not None and self.peek()[0] == "ID":
            name = self.take()[1]

        # Array suffixes [N]
        dims: list[int] = []
        while self.match("["):
            if self.match("]"):
                # Unsized array parameter -> pointer
                cur_type = ("*const " if cur_ro else "*") + cur_type
                dims = []
                break
            try:
                n = self.parse_const_until({"]"})
            except ValueError:
                self.skip_balanced("[", "]")
                return name, None
            self.match("]")
            dims.append(n)
        for n in reversed(dims):
            cur_type = f"[{n}]{cur_type}"
        return name, cur_type

    def parse_param_list_types(self) -> list[str] | None:
        parsed = self.parse_param_list()
        if parsed is None:
            return None
        params, variadic = parsed
        types = [t for _, t in params]
        if variadic:
            types.append("...")
        return types

    def parse_param_list(self) -> tuple[list[tuple[str, str]], bool] | None:
        if not self.match("("):
            return None
        if self.match(")"):
            # Non-prototype () in C
            return None
        if self.peek() == ("ID", "void") and self.peek(1) == ("SYM", ")"):
            self.take("void")
            self.take(")")
            return [], False
        params: list[tuple[str, str]] = []
        variadic = False
        idx = 0
        while self.peek() is not None and self.peek() != ("SYM", ")"):
            if self.match("..."):
                variadic = True
                break
            base_t, base_ro, _, _ = self.parse_type_specifiers()
            pname, ptype = self.parse_declarator(base_t, base_ro)
            self.parse_attributes()
            if ptype is None:
                while self.peek() is not None and self.peek()[1] != ")":
                    self.take()
                self.match(")")
                return None
            params.append((pname or f"arg{idx}", ptype))
            idx += 1
            if not self.match(","):
                break
        if not self.match(")"):
            return None
        return params, variadic

    def parse_all(self) -> None:
        while self.peek() is not None:
            tok = self.peek()
            assert tok is not None
            if tok[1] == ";":
                self.take()
                continue
            if tok[1] == "__DYN_PACK_SET__":
                self.take()
                self.match("(")
                if self.peek() is not None and self.peek()[0] == "INT":
                    self.current_pack = int(self.take()[1])
                self.match(")")
                self.match(";")
                continue
            is_typedef = False
            is_static = False
            while self.peek() is not None and self.peek()[1] in ("extern", "static", "typedef", "inline", "__inline", "__inline__", "__extension__"):
                kw = self.take()[1]
                if kw == "typedef":
                    is_typedef = True
                elif kw == "static":
                    is_static = True
                elif kw == "extern" and self.peek() is not None and self.peek()[0] == "STR":
                    # extern "C" { ... }
                    self.take()
                    self.match("{")
            if self.peek() == ("SYM", "}"):
                self.take()
                continue
            base_t, base_ro, anon_rec, _ = self.parse_type_specifiers()
            if self.match(";"):
                continue
            if is_typedef:
                while True:
                    if anon_rec is not None:
                        # typedef struct { ... } Name;
                        tname, _ = self.parse_declarator("void", False)
                        if tname:
                            anon_rec.name = tname
                            self._register_record(anon_rec)
                    else:
                        tname, ttype = self.parse_declarator(base_t, base_ro)
                        if tname and ttype and tname != ttype:
                            self.typedef_map[tname] = ttype
                            self.typedefs.append((tname, ttype))
                    self.parse_attributes()
                    if not self.match(","):
                        break
                self.match(";")
                continue
            name, decl_type = self.parse_declarator(base_t, base_ro)
            if self.peek() == ("SYM", "("):
                # Function declaration or definition
                params_res = self.parse_param_list()
                self.parse_attributes()
                if self.peek() == ("SYM", "{"):
                    # Inline/static function body — skip cleanly
                    self.skip_balanced("{", "}")
                    continue
                self.match(";")
                if is_static or not name:
                    continue
                if params_res is None or decl_type is None:
                    self.unsupported.append(f"function {name}: parameter or return type is not representable")
                else:
                    params, variadic = params_res
                    self.functions.append(CFn(name=name, params=params, variadic=variadic, ret_type=decl_type))
                continue
            # Variable or unrecognized declaration — skip to ';'
            while self.peek() is not None and self.peek()[1] not in (";", "{"):
                self.take()
            if self.peek() == ("SYM", "{"):
                self.skip_balanced("{", "}")
            else:
                self.match(";")


def generate(
    text: str,
    *,
    header_path: pathlib.Path | None = None,
    include_dirs: list[pathlib.Path] | None = None,
    defines: dict[str, str] | None = None,
) -> str:
    pp = CPreprocessor(include_dirs=include_dirs, defines=defines)
    preprocessed = pp.preprocess(text, current_file=header_path)

    # Evaluate top-level constant macros
    const_env: dict[str, int] = {}
    macro_lines: list[str] = []
    seen_macros: set[str] = set()
    unsupported_macros = list(pp.unsupported_macros)
    for mname, raw_body in pp.const_macros:
        if mname in seen_macros:
            continue
        seen_macros.add(mname)
        expanded = pp.expand(raw_body).strip()
        if re.fullmatch(r'"(?:[^"\\]|\\.)*"', expanded):
            try:
                lit = string_literal(expanded)
            except ValueError as err:
                unsupported_macros.append(f"macro {mname}: {err}")
            else:
                macro_lines.append(f"pub const {safe_name(mname)}: []const u8 = {lit}")
            continue
        try:
            val = eval_const_expr(expanded, const_env)
        except ValueError:
            unsupported_macros.append(f"macro {mname}: expression is not a standalone constant or string")
            continue
        const_env[mname] = val
        if 0 <= val < (1 << 64):
            macro_lines.append(f"pub const {safe_name(mname)}: u64 = {val}")
        elif -(1 << 63) <= val < (1 << 63):
            macro_lines.append(f"pub const {safe_name(mname)}: i64 = {val}")

    parser = C11Parser(preprocessed, const_env)
    parser.parse_all()

    output = ['use "core/c"', ""]
    defined_names: set[str] = set()
    known_types: set[str] = {
        "void", "bool", "i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128",
        "isize", "usize", "f16", "f32", "f64", "rawptr", "any", "str",
        "c.char", "c.schar", "c.uchar", "c.short", "c.ushort", "c.int", "c.uint",
        "c.long", "c.unsigned_long", "c.ulong", "c.longlong", "c.ulonglong", "c.size", "c.ssize",
    }

    for en in parser.enums:
        ename = safe_name(en.name)
        if ename in defined_names:
            continue
        defined_names.add(ename)
        known_types.add(ename)
        output.append(f"pub type {ename} = i32")
        for item_name, val in en.items:
            iname = safe_name(item_name)
            if iname in defined_names:
                continue
            defined_names.add(iname)
            output.append(f"pub const {iname}: {ename} = {val}")
        output.append("")

    # Emit records first (deduplicated by Dyn identifier; align(N) precedes packed).
    emitted_records: list[CRecord] = []
    for rec in parser.records:
        rname = safe_name(rec.name)
        if rname in defined_names:
            continue
        defined_names.add(rname)
        known_types.add(rname)
        emitted_records.append(rec)

    # Collect typedefs (deduplicated; omit self-referential or va_list aliases).
    pending_aliases: list[tuple[str, str]] = []
    seen_alias_names: set[str] = set()
    for alias, target in parser.typedefs:
        aname = safe_name(alias)
        if aname in defined_names or aname in seen_alias_names or aname == target or "va_list" in target:
            continue
        seen_alias_names.add(aname)
        pending_aliases.append((aname, target))

    # Synthesize opaque structs for forward-declared C types referenced behind pointers
    # (e.g. `struct internal_state;` in zlib.h or `typedef struct sqlite3 sqlite3;` in sqlite3.h).
    ptr_target_re = re.compile(r"\*(?:const\s+)?([A-Za-z_]\w*)")
    opaque_types: list[str] = []
    all_declared_alias_names = set(seen_alias_names)

    def _collect_opaque(ty: str) -> None:
        for m in ptr_target_re.finditer(ty):
            cand = m.group(1)
            sc = safe_name(cand)
            if cand not in known_types and sc not in all_declared_alias_names and cand not in ("const", "fn", "va_list", "__builtin_va_list"):
                if sc not in defined_names:
                    defined_names.add(sc)
                    known_types.add(sc)
                    known_types.add(cand)
                    opaque_types.append(sc)

    for rec in emitted_records:
        for f in rec.fields:
            _collect_opaque(f.dyn_type)
    for _, target in pending_aliases:
        _collect_opaque(target)
    for fn in parser.functions:
        _collect_opaque(fn.ret_type)
        for _, ptype in fn.params:
            _collect_opaque(ptype)

    def _type_known(ty: str) -> bool:
        if "va_list" in ty or "__builtin_va_list" in ty:
            return False
        stripped = re.sub(r"\[\d*\]", " ", ty)
        for tok in re.findall(r"c\.[A-Za-z_]\w*|[A-Za-z_]\w*", stripped):
            if tok in ("const", "fn"):
                continue
            if tok not in known_types:
                return False
        return True

    # Iteratively accept typedefs whose targets are fully known (handles chains like uLong -> uLongf).
    emitted_aliases: list[tuple[str, str]] = []
    changed = True
    while changed:
        changed = False
        remaining: list[tuple[str, str]] = []
        for aname, target in pending_aliases:
            if _type_known(target):
                defined_names.add(aname)
                known_types.add(aname)
                emitted_aliases.append((aname, target))
                changed = True
            else:
                remaining.append((aname, target))
        pending_aliases = remaining
    for aname, target in pending_aliases:
        parser.unsupported.append(f"typedef {aname}: references unresolved foreign type {target}")

    if macro_lines:
        filtered_macros = []
        for ml in macro_lines:
            m = re.match(r"pub const (\w+):", ml)
            if m and m.group(1) in defined_names:
                continue
            if m:
                defined_names.add(m.group(1))
            filtered_macros.append(ml)
        if filtered_macros:
            output.extend(filtered_macros)
            output.append("")

    for opq in opaque_types:
        output.append(f"pub struct {opq} {{ _opaque: u8 }}")
    if opaque_types:
        output.append("")

    for rec in emitted_records:
        if any(not _type_known(f.dyn_type) for f in rec.fields):
            parser.unsupported.append(f"record {rec.name}: references unresolved foreign type")
            output.append(f"pub struct {safe_name(rec.name)} {{ _opaque: u8 }}")
            output.append("")
            continue
        mods: list[str] = []
        if rec.alignment > 0:
            mods.append(f"align({rec.alignment})")
        if rec.packed:
            mods.append("packed")
        mod_prefix = (" ".join(mods) + " ") if mods else ""
        output.append(f"pub {mod_prefix}{rec.kind} {safe_name(rec.name)} {{")
        for f in rec.fields:
            if f.bit_width is not None:
                output.append(f"  {safe_name(f.name)}: {f.dyn_type} : {f.bit_width},")
            else:
                output.append(f"  {safe_name(f.name)}: {f.dyn_type},")
        output.extend(["}", ""])

    alias_lines: list[str] = []
    for aname, target in emitted_aliases:
        if not _type_known(target):
            parser.unsupported.append(f"typedef {aname}: references unresolved foreign type {target}")
            continue
        alias_lines.append(f"pub type {aname} = {target}")
    if alias_lines:
        output.extend(alias_lines)
        output.append("")

    for fn in parser.functions:
        fname = safe_name(fn.name)
        if fname in defined_names:
            continue
        if (fn.ret_type != "void" and not _type_known(fn.ret_type)) or any(
            not _type_known(ptype) for _, ptype in fn.params
        ):
            parser.unsupported.append(f"function {fn.name}: uses ABI-opaque or unresolved parameter/return type")
            continue
        defined_names.add(fname)
        plist = [f"{safe_name(pname)}: {ptype}" for pname, ptype in fn.params]
        if fn.variadic:
            plist.append("...")
        ret = "" if fn.ret_type == "void" else f" {fn.ret_type}"
        output.append(f'pub extern fn {fname} "{fn.name}"({", ".join(plist)}){ret}')
    if output and output[-1] != "":
        output.append("")

    comments = parser.unsupported + unsupported_macros
    if comments:
        output.append("// Unsupported declarations (write explicit bindings or a C adapter):")
        output.extend(f"// {c}" for c in comments)
    return "\n".join(output).rstrip() + "\n"


def report(header: pathlib.Path, source: str, generated: str) -> dict:
    omissions = []
    for kind, name, reason in re.findall(r"^// (function|macro|enum|struct|union|typedef|record) ([^:]+): (.+)$", generated, re.M):
        occurrence = re.search(r"\b" + re.escape(name) + r"\b", source)
        omissions.append(
            dict(
                kind=kind,
                name=name,
                reason=reason,
                line=source.count("\n", 0, occurrence.start()) + 1 if occurrence else None,
            )
        )
    return dict(
        schema=1,
        source=str(header),
        frontend="c11-preprocessor-parser",
        completeness="C11 preprocessor + recursive-descent parser (structs, packed, align, bitfields, unions, enums, typedefs, callbacks)",
        unsupported=omissions,
        layout_verification="not requested",
    )


def verify_layout(
    header: pathlib.Path,
    source: str,
    generated: str,
    target: str,
    cc: str,
    dyn: str,
    execute: bool,
    include_dirs: list[pathlib.Path] | None = None,
) -> dict:
    """Compare C sizeof/alignof/offsetof with Dyn in a linked target probe."""
    records = re.findall(r"^pub (?:(?:packed|align\(\d+\))\s+)*(struct|union) (\w+) \{\n(.*?)^\}", generated, re.M | re.S)
    if not records:
        raise ValueError("no generated records to verify")
    with tempfile.TemporaryDirectory(prefix="dyn-bind-layout-") as temporary:
        root = pathlib.Path(temporary)
        (root / "bindings.dyn").write_text(generated)
        c = ["#include <stddef.h>", "#include " + json.dumps(str(header.resolve()))]
        declarations, checks = [], []
        count = 0
        for kind, name, fields in records:
            tagged = re.search(r"\b" + kind + r"\b[^{;]*\b" + re.escape(name) + r"\s*\{", source)
            ctype = f"{kind} {name}" if tagged else name
            variable = "layout_" + name
            checks.append(f"{variable}: {name} = {name}{{}}")
            expressions = [
                (f"sizeof({ctype})", f"#sizeof({name})"),
                (f"_Alignof({ctype})", f"#alignof({name})"),
            ]
            if kind == "struct":
                for line in fields.splitlines():
                    m = re.match(r"^  (\w+):([^:]+),$", line)
                    if m:
                        field_name = m.group(1)
                        c_field = field_name.removeprefix("c_") if field_name.removeprefix("c_") in KEYWORDS else field_name
                        expressions.append(
                            (
                                f"offsetof({ctype},{c_field})",
                                f"(#cast(usize, &{variable}.{field_name}) - #cast(usize, &{variable}))",
                            )
                        )
            for cexpr, dexpr in expressions:
                symbol = f"dyn_binding_layout_{count}"
                c.append(f"size_t {symbol}(void) {{ return {cexpr}; }}")
                declarations.append(f'extern fn {symbol} "{symbol}"() usize')
                checks.append(f'if {symbol}() != {dexpr} {{ #panic("layout: {name} {cexpr}") }}')
                count += 1
        (root / "layout.c").write_text("\n".join(c) + "\n")
        (root / "main.dyn").write_text("\n".join(declarations) + "\nfn main() {\n" + "\n".join(checks) + "\n}\n")
        inc_flags = [f"-I{d}" for d in (include_dirs or [])]
        subprocess.run(
            [*shlex.split(cc), "-std=c11", "-fno-stack-protector", "-fno-sanitize=all", *inc_flags,
             "-c", str(root / "layout.c"), "-o", str(root / "layout.o")],
            check=True,
            timeout=60,
        )
        output = root / "probe"
        subprocess.run(
            [dyn, "build", str(root), "--target", target, "--no-cache", "--quiet",
             "--link", str(root / "layout.o"), "--output", str(output)],
            check=True,
            timeout=120,
        )
        if execute:
            subprocess.run([str(output)], check=True, timeout=15)
        return dict(
            target=target,
            compiler=shlex.split(cc),
            records=len(records),
            checks=count,
            status="executed" if execute else "cross-linked-only",
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("header", type=pathlib.Path)
    parser.add_argument("-o", "--output", type=pathlib.Path)
    parser.add_argument("-I", "--include", action="append", default=[], type=pathlib.Path, help="add include search directory")
    parser.add_argument("-D", "--define", action="append", default=[], help="predefine macro NAME or NAME=VALUE")
    parser.add_argument("--report", type=pathlib.Path, help="write structured omissions and verification status")
    parser.add_argument("--verify-layout", metavar="DYN_TARGET", help="compile a C/Dyn record-layout probe")
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"), help="target C compiler command and flags")
    parser.add_argument("--dyn", default=os.environ.get("DYN", "dyn"), help="Dyn compiler executable")
    parser.add_argument("--run-layout", action="store_true", help="execute the layout probe on a compatible host")
    arguments = parser.parse_args()
    if arguments.run_layout and not arguments.verify_layout:
        parser.error("--run-layout requires --verify-layout")
    defines: dict[str, str] = {}
    for d in arguments.define:
        if "=" in d:
            k, v = d.split("=", 1)
            defines[k.strip()] = v.strip()
        else:
            defines[d.strip()] = "1"
    try:
        source = arguments.header.read_text(encoding="utf-8", errors="replace")
        generated = generate(
            source,
            header_path=arguments.header,
            include_dirs=arguments.include,
            defines=defines,
        )
        details = report(arguments.header, source, generated)
        if arguments.verify_layout:
            try:
                details["layout_verification"] = verify_layout(
                    arguments.header,
                    source,
                    generated,
                    arguments.verify_layout,
                    arguments.cc,
                    arguments.dyn,
                    arguments.run_layout,
                    include_dirs=arguments.include,
                )
            except (ValueError, subprocess.SubprocessError, OSError) as error:
                details["layout_verification"] = dict(status="failed", reason=str(error))
                if arguments.report:
                    arguments.report.write_text(json.dumps(details, indent=2) + "\n")
                raise ValueError(f"layout verification failed: {error}")
        if arguments.report:
            arguments.report.write_text(json.dumps(details, indent=2) + "\n")
    except (OSError, ValueError) as error:
        print(f"dyn-bind: {error}", file=sys.stderr)
        return 1
    try:
        if arguments.output:
            arguments.output.write_text(generated, encoding="utf-8")
        else:
            sys.stdout.write(generated)
    except OSError as error:
        print(f"dyn-bind: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
