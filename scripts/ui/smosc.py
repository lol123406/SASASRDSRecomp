"""smosc: a small C-like language compiled to smos listings (scripts/ui/smos.py assembles them).

Writing new front-end screens as bytecode by hand is error-prone; this compiles readable sources
(scripts/ui/fe/*.smc) to the listing format, which `smos.py pack` then builds into
FrontEndScripts.sbn next to the edited original listings. Language (docs/SMOS_FORMAT.md "smosc"):

    module FE_VideoOptions;            // module name (new or existing)
    base FE_Race_rules;                // new module: borrow this module's data block + exports
    global g_ScreenStackDepth = 0xcbfbea43;   // a script global (getglobal/setglobal) by hash
    const ROWS = ["A", "B"];           // constant table entry (smos listing literal syntax)
    var cursor, done;                  // module variables (all state lives here; no locals)

    func Exit() { ... }                // functions; parameters are read-only (pusharg)
    func f(a, b) { return a + b; }
    main { ... }                       // top-level code, runs when the screen starts

`#include "file.smh"` pastes a shared file (once). Statements: `x = e;` `g = e;` (global), `x[i] = e;` `g[i] = e;` (one level), `if (e) {..} else if (e) {..} else {..}`,
`while (e) {..}`, `break;` `continue;`, `return [e];`, `yield [e];` (one frame: pushi e; exit;
default 0), `e;`. Expressions: ints (`12`, `0x1f`, `-3`; 8-digit hex like 0x0000abcd = a hash, pushed
as uint like the original compiler did), `u"NAME"` (uint lookup2 hash of NAME,
like the listing's u:NAME), `"text"` (string), `nil`, `true`/`false`, names, `a[i]`,
`[a, b, c]` (array built at run time), calls `f(x)` (functions), natives by name from
smos_natives.txt or `n<lib>_<fn>(..)`, and the builtins hashof tostring toint touint tofloat
len. Operators (C precedence): || && | ^ & == != < <= > >= << >> + - * / % and unary - ! ~.
&& and || are not short-circuit (both sides run), as in the VM.

Usage: smosc.py <src.smc ...> --out <dir>   (writes <dir>/<module>.txt)
"""
import argparse
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import smos  # noqa: E402


class CompileError(Exception):
    pass


TOKEN = re.compile(r'''
    (?P<ws>\s+|//[^\n]*|/\*.*?\*/)
  | (?P<hash>u"(?:[^"\\]|\\.)*")
  | (?P<str>"(?:[^"\\]|\\.)*")
  | (?P<num>0x[0-9a-fA-F]+|\d+)
  | (?P<name>[A-Za-z_][A-Za-z_0-9]*)
  | (?P<op>\|\||&&|==|!=|<=|>=|<<|>>|[-+*/%<>!~&|^=()\[\]{},;])
''', re.S | re.X)


def tokenize(src):
    out, i, line = [], 0, 1
    while i < len(src):
        m = TOKEN.match(src, i)
        if not m:
            raise CompileError('line %d: bad character %r' % (line, src[i]))
        k = m.lastgroup
        if k != 'ws':
            out.append((k, m.group(), line))
        line += m.group().count('\n')
        i = m.end()
    out.append(('eof', '', line))
    return out


def unquote(s):
    return bytes(s[1:-1], 'latin1').decode('unicode_escape')


BUILTIN_UNARY = {'hashof', 'tostring', 'toint', 'touint', 'tofloat'}
BINPREC = [['||'], ['&&'], ['|'], ['^'], ['&'], ['==', '!='], ['<', '<=', '>', '>='],
           ['<<', '>>'], ['+', '-'], ['*', '/', '%']]
BINOP = {'||': 'lor', '&&': 'land', '|': 'bor', '^': 'bxor', '&': 'band', '==': 'eq', '!=': 'ne',
         '<': 'lt', '<=': 'le', '>': 'gt', '>=': 'ge', '<<': 'shl', '>>': 'shr', '+': 'add',
         '-': 'sub', '*': 'mul', '/': 'div', '%': 'mod'}


EXPORTS = {'Exit', 'OnUpdate', 'OnDebugRender', 'OnNetworkMessage', 'OnNetworkError'}


def flabel(nm):
    """Listing label of a function: exported names (the module's function table) as they are."""
    return nm if nm in EXPORTS else 'F_' + nm


class Compiler:
    def __init__(self, src, natives):
        self.t = tokenize(src)
        self.p = 0
        self.natives = natives
        self.module = self.base = None
        self.globals, self.consts, self.vars, self.funcs = {}, {}, {}, {}
        self.const_lits = []
        self.out = []
        self.nlabel = 0
        self.loops = []
        self.args = {}

    # ---- tokens
    def peek(self, k=0):
        return self.t[self.p + k]

    def next(self):
        tok = self.t[self.p]
        self.p += 1
        return tok

    def accept(self, v):
        if self.peek()[1] == v and self.peek()[0] in ('op', 'name'):
            self.p += 1
            return True
        return False

    def expect(self, v):
        tok = self.next()
        if tok[1] != v:
            raise CompileError('line %d: expected %r, got %r' % (tok[2], v, tok[1]))
        return tok

    def name(self):
        tok = self.next()
        if tok[0] != 'name':
            raise CompileError('line %d: expected a name, got %r' % (tok[2], tok[1]))
        return tok[1]

    def err(self, msg):
        raise CompileError('line %d: %s' % (self.peek()[2], msg))

    # ---- output
    def emit(self, s):
        self.out.append('  ' + s)

    def label(self, name):
        self.out.append(name + ':')

    def newlabel(self, hint):
        self.nlabel += 1
        return 'L_%s%d' % (hint, self.nlabel)

    # ---- top level
    def compile(self):
        body_start = None
        while self.peek()[0] != 'eof':
            kw = self.name()
            if kw == 'module':
                self.module = self.name(); self.expect(';')
            elif kw == 'base':
                self.base = self.name(); self.expect(';')
            elif kw == 'global':
                nm = self.name(); self.expect('=')
                tok = self.next()
                self.globals[nm] = int(tok[1], 0) if tok[0] == 'num' else smos.lookup2(unquote(tok[1][1:]).encode('latin1'))
                self.expect(';')
            elif kw == 'const':
                nm = self.name(); self.expect('=')
                # the literal runs to the next top-level ';' (listing literal syntax)
                start = self.p
                depth = 0
                while True:
                    tok = self.next()
                    if tok[1] in '([{': depth += 1
                    elif tok[1] in ')]}': depth -= 1
                    elif tok[1] == ';' and depth == 0: break
                    if tok[0] == 'eof': self.err('unterminated const')
                parts = []
                for i in range(start, self.p - 1):
                    k2, v2, _ = self.t[i]
                    if k2 == 'hash': parts.append('u:0x%08x' % smos.lookup2(unquote(v2[1:]).encode('latin1')))
                    elif k2 == 'str': parts.append(smos.qstr(unquote(v2)))
                    elif k2 == 'num' and re.fullmatch(r'0x[0-9a-fA-F]{8}', v2): parts.append('u:' + v2)
                    elif v2 == ',': parts.append(', ')
                    else: parts.append(v2)
                lit = ''.join(parts)
                self.consts[nm] = len(self.const_lits)
                self.const_lits.append(lit)
            elif kw == 'var':
                while True:
                    nm = self.name()
                    if nm in self.vars: self.err('variable %s twice' % nm)
                    self.vars[nm] = len(self.vars)
                    if not self.accept(','): break
                self.expect(';')
            elif kw == 'func':
                nm = self.name()
                self.expect('(')
                params = []
                if not self.accept(')'):
                    while True:
                        params.append(self.name())
                        if self.accept(')'): break
                        self.expect(',')
                start = self.p
                self.skip_block()
                self.funcs[nm] = (params, start)
            elif kw == 'main':
                body_start = self.p
                self.skip_block()
            else:
                self.err('unexpected %r' % kw)
        if not self.module:
            self.err('missing module')
        if body_start is None:
            self.err('missing main')
        hdr = ['; compiled by smosc.py: do not edit, edit the .smc source', '.module ' + self.module]
        if self.base:
            hdr.append('.base ' + self.base)
        hdr.append('.vars %d' % len(self.vars))
        hdr += ['.const k%d = %s' % (i, lit) for i, lit in enumerate(self.const_lits)]
        hdr.append('')
        self.args = {}
        self.p = body_start
        self.block()
        self.emit('jmp L_end')
        for nm, (params, start) in self.funcs.items():
            self.label(flabel(nm))
            self.args = {a: i + 1 for i, a in enumerate(params)}
            self.p = start
            self.block()
            self.emit('push0')
            self.emit('ret')
        self.label('L_end')
        self.emit('end')
        return '\n'.join(hdr + self.out) + '\n'

    def skip_block(self):
        self.expect('{')
        depth = 1
        while depth:
            tok = self.next()
            if tok[1] == '{': depth += 1
            elif tok[1] == '}': depth -= 1
            elif tok[0] == 'eof': self.err('unterminated block')

    # ---- statements
    def block(self):
        self.expect('{')
        while not self.accept('}'):
            self.statement()

    def statement(self):
        tok = self.peek()
        if tok[0] == 'name':
            kw = tok[1]
            if kw == 'if':
                self.next(); return self.if_stmt()
            if kw == 'while':
                self.next(); return self.while_stmt()
            if kw in ('break', 'continue'):
                self.next(); self.expect(';')
                if not self.loops: self.err('%s outside a loop' % kw)
                self.emit('jmp ' + self.loops[-1][0 if kw == 'continue' else 1])
                return
            if kw == 'return':
                self.next()
                if self.accept(';'):
                    self.emit('push0')
                else:
                    self.expr(); self.expect(';')
                self.emit('ret')
                return
            if kw == 'yield':
                self.next()
                if self.accept(';'):
                    self.emit('pushi 0')
                else:
                    self.expr(); self.expect(';')
                self.emit('exit')
                return
            if self.peek(1)[1] == '[' and (tok[1] in self.vars or tok[1] in self.globals):
                # element assignment, one level: value, key, setpathv/setglobalpath
                save = self.p
                nm = self.name(); self.next()
                depth, kstart = 1, self.p
                while depth:
                    t2 = self.next()
                    if t2[1] == '[': depth += 1
                    elif t2[1] == ']': depth -= 1
                    elif t2[0] == 'eof': self.err('unterminated [')
                kend = self.p - 1
                if self.peek()[1] == '=' and self.peek()[0] == 'op':
                    self.next()
                    self.expr(); self.expect(';')
                    after = self.p
                    self.p = kstart
                    self.expr()
                    if self.p != kend: self.err('bad index expression')
                    self.p = after
                    if nm in self.vars:
                        self.emit('setpathv 1 %d' % self.vars[nm])
                    else:
                        self.emit('setglobalpath 1 0x%08x' % self.globals[nm])
                    return
                self.p = save
            if self.peek(1)[1] == '=' and self.peek(1)[0] == 'op':
                nm = self.name(); self.next()
                self.expr(); self.expect(';')
                if nm in self.vars:
                    self.emit('setvar %d' % self.vars[nm])
                elif nm in self.globals:
                    self.emit('setglobal 0x%08x' % self.globals[nm])
                else:
                    self.err('cannot assign to %s' % nm)
                return
        self.expr()
        self.expect(';')
        self.emit('pop')

    def if_stmt(self):
        end = self.newlabel('endif')
        while True:
            self.expect('('); self.expr(); self.expect(')')
            nxt = self.newlabel('else')
            self.emit('jf ' + nxt)
            self.block()
            self.emit('jmp ' + end)
            self.label(nxt)
            if self.accept('else'):
                if self.accept('if'):
                    continue
                self.block()
            break
        self.label(end)

    def while_stmt(self):
        top, end = self.newlabel('while'), self.newlabel('wend')
        self.label(top)
        self.expect('('); self.expr(); self.expect(')')
        self.emit('jf ' + end)
        self.loops.append((top, end))
        self.block()
        self.loops.pop()
        self.emit('jmp ' + top)
        self.label(end)

    # ---- expressions
    def expr(self, level=0):
        if level == len(BINPREC):
            return self.unary()
        self.expr(level + 1)
        while self.peek()[0] == 'op' and self.peek()[1] in BINPREC[level]:
            op = self.next()[1]
            self.expr(level + 1)
            self.emit(BINOP[op])

    def unary(self):
        if self.accept('-'):
            if self.peek()[0] == 'num':
                self.emit('pushi %d' % -int(self.next()[1], 0)); return self.postfix()
            self.unary(); self.emit('neg'); return
        if self.accept('!'):
            self.unary(); self.emit('not'); return
        if self.accept('~'):
            self.unary(); self.emit('bnot'); return
        self.primary()
        self.postfix()

    def postfix(self):
        while self.accept('['):
            self.expr(); self.expect(']')
            self.emit('index')

    def call_args(self):
        self.expect('(')
        n = 0
        if not self.accept(')'):
            while True:
                self.expr(); n += 1
                if self.accept(')'): break
                self.expect(',')
        return n

    def primary(self):
        tok = self.next()
        k, v = tok[0], tok[1]
        if k == 'num':
            n = int(v, 0)
            if re.fullmatch(r'0x[0-9a-fA-F]{8}', v) or n >= 0x80000000:
                self.emit('pushu 0x%08x' % n)      # 8-digit hex = a hash (uint), as the compiler did
            else:
                self.emit('pushi %d' % n)
            return
        if k == 'hash':
            self.emit('pushu 0x%08x' % smos.lookup2(unquote(v[1:]).encode('latin1'))); return
        if k == 'str':
            s = unquote(v)
            self.emit('pushs ' + smos.qstr(s)); return
        if v == '(':
            self.expr(); self.expect(')'); return
        if v == '[':
            n = 0
            if not self.accept(']'):
                while True:
                    self.expr(); n += 1
                    if self.accept(']'): break
                    self.expect(',')
            self.emit('new array %d' % n); return
        if k != 'name':
            raise CompileError('line %d: unexpected %r' % (tok[2], v))
        if v == 'nil': self.emit('pushnil'); return
        if v == 'true': self.emit('pushi 1'); return
        if v == 'false': self.emit('pushi 0'); return
        if self.peek()[1] == '(':
            if v in BUILTIN_UNARY or v == 'len':
                if self.call_args() != 1: self.err('%s takes one argument' % v)
                self.emit(v); return
            if v in self.funcs:
                params = self.funcs[v][0]
                self.emit('push0')
                n = self.call_args()
                if n != len(params): self.err('%s takes %d arguments' % (v, len(params)))
                self.emit('call %s %d' % (flabel(v), n)); return
            if v in self.natives or re.fullmatch(r'n\d+_\d+', v):
                n = self.call_args()
                self.emit('native %s %d' % (v, n)); return
            raise CompileError('line %d: unknown function %s' % (tok[2], v))
        if v in self.args: self.emit('pusharg %d' % self.args[v]); return
        if v in self.vars: self.emit('getvar %d' % self.vars[v]); return
        if v in self.globals: self.emit('getglobal 0x%08x' % self.globals[v]); return
        if v in self.consts: self.emit('pushk k%d' % self.consts[v]); return
        raise CompileError('line %d: unknown name %s' % (tok[2], v))


def preprocess(path, seen=None):
    """#include "file" (relative to the including file), once per file."""
    seen = set() if seen is None else seen
    path = os.path.abspath(path)
    if path in seen:
        return ''
    seen.add(path)
    out = []
    for line in open(path, encoding='utf-8').read().split('\n'):
        m = re.match(r'\s*#include\s+"([^"]+)"\s*$', line)
        if m:
            out.append(preprocess(os.path.join(os.path.dirname(path), m.group(1)), seen))
        else:
            out.append(line)
    return '\n'.join(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('src', nargs='+')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    natives = set(smos.load_natives().values())
    os.makedirs(a.out, exist_ok=True)
    for f in a.src:
        try:
            text = Compiler(preprocess(f), natives).compile()
        except CompileError as e:
            sys.exit('%s: %s' % (f, e))
        mod = re.search(r'^\.module\s+(\S+)', text, re.M).group(1)
        p = os.path.join(a.out, mod + '.txt')
        open(p, 'w', encoding='utf-8').write(text)
        print('wrote', p)


if __name__ == '__main__':
    main()
