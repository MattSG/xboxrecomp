"""Keep guest registers and x87 slots in C locals between calls.

The lifter's functions work on thread-local globals (g_eax..., g_fp_stack[g_fp_top + i]), so every
instruction is a memory round trip. This pass rewrites a generated chunk: the registers a function
uses become locals, x87 stack positions become named doubles, and both are written back to the
globals only before something that may look at them (a call, a return) and read again after it.

    python localize.py --out-dir DIR [--skip sub_X,sub_Y] CHUNK.c...

Anything not understood is a barrier (written back before, read again after), and a function the
pass cannot follow (setjmp, a goto beside a call, ...) is left as it was. The guest-visible state at
every call and return is the same, apart from popped (dead) x87 slots.
"""
import argparse
import os
import re
from collections import Counter
from concurrent.futures import ProcessPoolExecutor

REGS = ("eax", "ecx", "edx", "ebx", "esi", "edi", "esp")
REG = re.compile(r"\b(?:g_)?(eax|ecx|edx|ebx|esi|edi|esp)\b")
FN = re.compile(r"^(?:static )?void (\w+)\(void\)\s*$")
CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
STRIP = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)
GOTO = re.compile(r"\bgoto (\w+)\s*;")
LABEL = re.compile(r"^\s*(\w+):\s*;?\s*$")
# Looks at no guest register or x87 slot but its arguments.
PURE = re.compile(
    r"^(?:S?MEM(?:8|16|32|64|F|D|FP80)|XBOX_PTR|(?:XMM|MMX)_\w+|CMP_\w+|TEST_\w+|LO8|HI8|LO16|SET_LO8|SET_HI8"
    r"|SET_LO16|ZX8|ZX16|SX8|SX16|PUSH32|POP32|ROL\d+|ROR\d+|RC_ROT|BSWAP32|RECOMP_(?:DF_STEP|FP_PC|FCMP|FCMP_CC"
    r"|PARITY8|ATOMIC_\w+)|if|while|for|switch|sizeof|memcpy|memset|fabs|sqrt|sqrtf|isfinite|recomp_(?:fist|fp_trig_in_range"
    r"|x87_sin|x87_cos|x87_tan|atan2|log2|cvt_si32|f80_load|fscale|frndint|expm1|rsqrtss|fxam|fprem)|fp_\w+"
    r"|u?int\d+_t|int|float|double|volatile|recomp_apu_(?:read|write)32)$")
SAVED = re.compile(r"\bg_fp_stack\[\(g_fp_top \+ (\d)u?\) & 7u?\]")
FPUSE = re.compile(r"\bfp_(?:push|pop|top|st1?)\(|g_fp_top|g_fp_stack")


class Give(Exception):
    """This function stays as generated."""


def group(lines):
    """Lines joined until their braces and parentheses balance: one statement (or one line of them) each."""
    out, buf, depth = [], [], 0
    for line in lines:
        code = STRIP.sub("", line)
        depth += code.count("{") + code.count("(") - code.count("}") - code.count(")")
        buf.append(line)
        if depth < 0:
            raise Give("braces")
        if not depth:
            text = "\n".join(buf)
            code = STRIP.sub("", text).strip()
            if code.startswith("else") and out:
                out[-1] += "\n" + text
            elif code or not out:
                out.append(text)
            buf = []
    if buf:
        raise Give("braces")
    return out


class Line:
    __slots__ = ("text", "code", "label", "succ", "falls", "barrier", "use", "wr", "ret", "fp", "need", "made",
                 "d_in", "d_out", "dirty", "live", "fdirty", "flive")


def split_simple(code):
    """The statements of a brace-free line."""
    return [s.strip() for s in code.split(";") if s.strip()]


def reg_effects(code):
    """(read before written, may be written) of a line, erring towards both."""
    use, wr = set(), set()
    plain = "{" not in code and not re.match(r"\s*(?:if|while|for|do|else)\b", code)
    if not plain:
        for r in REG.findall(code):
            use.add(r)
            if re.search(r"\b(?:g_)?%s\b\s*(?:=(?!=)|[-+*/&|^]=|<<=|>>=|\+\+|--)|(?:\+\+|--|&)\s*(?:g_)?%s\b"
                         r"|\b(?:SET_LO8|SET_HI8|SET_LO16|PUSH32|POP32|RC_ROT)\(" % (r, r), code):
                wr.add(r)
        return use, wr
    for s in split_simple(code):
        m = re.match(r"^(?:g_)?(eax|ecx|edx|ebx|esi|edi|esp)\s*=(?!=)(.*)$", s, re.S)
        if m:
            use |= {r for r in REG.findall(m[2]) if r not in wr}
            wr.add(m[1])
            if "=" in re.sub(r"[=!<>]=", "", m[2]):
                wr |= set(REG.findall(m[2]))
            continue
        m = re.match(r"^POP32\((?:g_)?(\w+), (?:g_)?(\w+)\)$", s)
        if m:
            if m[1] in REGS:
                if m[1] not in wr:
                    use.add(m[1])
                wr.add(m[1])
            if m[2] in REGS:
                wr.add(m[2])
            continue
        m = re.match(r"^PUSH32\((?:g_)?(\w+), (.*)\)$", s, re.S)
        if m and m[1] in REGS and "=" not in m[2]:
            use |= {r for r in [m[1]] + REG.findall(m[2]) if r not in wr}
            wr.add(m[1])
            continue
        named = set(REG.findall(s))
        use |= {r for r in named if r not in wr}
        # A store to memory or to one of the function's own locals writes no register.
        m = re.match(r"^(?:MEM\w+\(.*?\)|MEMF\(.*?\)|_\w+|ebp|g_\w+|fp_top\(\)|fp_st1\(\)|fp_st\(\d\)|\(void\)\w+)\s*"
                     r"(?:=(?!=))?(.*)$", s, re.S)
        rest = re.sub(r"[=!<>]=", "", m[1] if m else s)
        if not m or "=" in rest or "++" in rest or "--" in rest or re.search(r"\b(?:SET_|POP32|PUSH32|RC_ROT)|&\s*(?:g_)?e", rest):
            wr |= named
    return use, wr


def fp_rewrite(code, d):
    """The line with x87 positions named, from depth d: (text, depth after, slots read, slots written, popped)."""
    need, made, popped = set(), set(), set()

    def slot(i):
        return (d + i) & 7

    def take(i):
        k = slot(i)
        if k not in made:
            need.add(k)
        return "f%d" % k

    def expr(s):
        s = SAVED.sub(lambda m: take(int(m[1])), s)
        s = re.sub(r"\bfp_st1\(\)", lambda m: take(1), s)
        s = re.sub(r"\bfp_st\((\d)\)", lambda m: take(int(m[1])), s)
        s = re.sub(r"\bfp_top\(\)", lambda m: take(0), s)
        s = re.sub(r"\bg_fp_top & 7u?", "(ft + %du) & 7u" % (d & 7), s)
        if FPUSE.search(s):
            raise Give("x87 form")
        return s.replace("RECOMP_FP_PC(", "RECOMP_FP_PC_L(")

    code = code.strip()
    wrap = re.match(r"^\{(.*)\}$", code, re.S)
    body = wrap[1] if wrap else code
    if "{" in body or re.match(r"\s*(?:if|while|for|do|else)\b", body):
        # Read-only uses inside a compound statement are fine.
        if re.search(r"fp_(?:push|pop)\(|(?:fp_top\(\)|fp_st1\(\)|fp_st\(\d\)|\])\s*=(?!=)", body):
            raise Give("x87 in a compound statement")
        return expr(code), d, need, made, popped
    out = []
    for s in split_simple(body):
        m = re.match(r"^fp_push\((.*)\)$", s, re.S)
        if m:
            v = expr(m[1])
            d -= 1
            k = slot(0)
            made.add(k)
            popped.discard(k)
            out.append("f%d = (double)(%s)" % (k, v))
        elif s == "fp_pop()":
            popped.add(slot(0))
            made.discard(slot(0))
            d += 1
        else:
            m = re.match(r"^(fp_top\(\)|fp_st1\(\)|fp_st\((\d)\)|g_fp_stack\[\(g_fp_top \+ (\d)u?\) & 7u?\])\s*=(?!=)(.*)$", s, re.S)
            if m:
                i = 0 if m[1] == "fp_top()" else 1 if m[1] == "fp_st1()" else int(m[2] or m[3])
                v = expr(m[4])
                made.add(slot(i))
                popped.discard(slot(i))
                out.append("f%d = %s" % (slot(i), v))
            else:
                out.append(expr(s))
    text = " ".join(x + ";" for x in out)
    return ("{ %s }" % text if wrap else text), d, need, made, popped


def function(name, lines):
    """The body's lines (between the braces) rewritten."""
    if any("setjmp" in x or "longjmp" in x or "g_recomp_resume" in x for x in lines):
        raise Give("setjmp")
    # The lifter's fixed opening: locals and the fp_ macros.
    head = 0
    while head < len(lines) and not LABEL.match(STRIP.sub("", lines[head])):
        head += 1
    if head == len(lines):
        raise Give("no label")
    opening = lines[:head]
    if any(REG.search(STRIP.sub("", x)) for x in opening):
        raise Give("opening")
    closing = [x for x in lines[head:] if x.lstrip().startswith("#undef")]
    body = []
    for text in group([x for x in lines[head:] if STRIP.sub("", x).strip() and x not in closing]):
        n = Line()
        n.text = text
        n.code = STRIP.sub("", text)
        m = LABEL.match(n.code)
        n.label = m[1] if m else None
        names = set(CALL.findall(n.code)) if not m else set()
        n.barrier = any(not PURE.match(x) for x in names)
        n.ret = bool(re.search(r"\breturn\b", n.code))
        gotos = GOTO.findall(n.code)
        if n.barrier and gotos:
            raise Give("goto beside a call")
        if "#" in n.code:
            raise Give("directive")
        if not m and re.search(r"^\s*\w+:", n.code, re.M) or "switch" in names or "case " in n.code:
            raise Give("label in a statement")
        n.falls = not re.match(r"^\s*(?:goto \w+\s*;|return\s*;)", n.code) and not (
            n.ret and "{" not in n.code and not re.search(r"\bif\b", n.code))
        n.succ = gotos
        n.fp = bool(FPUSE.search(n.code)) and not n.barrier
        n.use, n.wr = (set(), set()) if n.label or n.barrier else reg_effects(n.code)
        n.need, n.made = set(), set()
        n.d_in = None
        n.dirty, n.live, n.fdirty, n.flive = frozenset(), frozenset(), frozenset(), frozenset()
        body.append(n)
    at = {n.label: i for i, n in enumerate(body) if n.label}
    for i, n in enumerate(body):
        try:
            n.succ = [at[x] for x in n.succ]
        except KeyError:
            raise Give("goto out")
        if n.falls and i + 1 < len(body):
            n.succ.append(i + 1)

    fp = any(FPUSE.search(n.code) for n in body)
    out_text = [None] * len(body)
    pops = [set() for _ in body]
    if fp:
        try:
            body[0].d_in = 0
            work = [0]
            while work:
                i = work.pop()
                n = body[i]
                if n.barrier:
                    d = 0
                elif n.fp:
                    out_text[i], d, n.need, n.made, pops[i] = fp_rewrite(n.code, n.d_in)
                    if -8 >= d or d >= 8:
                        raise Give("x87 depth")
                else:
                    d = n.d_in
                n.d_out = d
                for s in n.succ:
                    if body[s].d_in is None:
                        body[s].d_in = d
                        work.append(s)
                    elif (body[s].d_in - d) & 7:
                        raise Give("x87 depth differs at a join")
        except Give:
            fp = False      # registers only: the x87 lines keep the globals
            for n in body:
                n.need, n.made, n.fp = set(), set(), False
            out_text = [None] * len(body)
            pops = [set() for _ in body]

    # Forward: what may differ from the globals. Backward: what is read before it is written.
    pred = [[] for _ in body]
    for i, n in enumerate(body):
        for s in n.succ:
            pred[s].append(i)
    work = list(range(len(body)))[::-1]
    out_d = [(frozenset(), frozenset(), False)] * len(body)
    seen = [False] * len(body)
    while work:
        i = work.pop()
        n = body[i]
        dr = frozenset().union(*(out_d[p][0] for p in pred[i])) if pred[i] else frozenset()
        df = frozenset().union(*(out_d[p][1] for p in pred[i])) if pred[i] else frozenset()
        dt = any(out_d[p][2] for p in pred[i])
        n.dirty, n.fdirty = dr, df
        if n.barrier:
            o = (frozenset(), frozenset(), False)
        else:
            o = (dr | n.wr, (df | n.made) - pops[i], dt or bool(n.d_in is not None and fp and n.fp))
        if o != out_d[i] or not seen[i]:
            seen[i] = True
            out_d[i] = o
            work.extend(n.succ)
    live_in = [(frozenset(), frozenset())] * len(body)
    work = list(range(len(body)))
    seen = [False] * len(body)
    while work:
        i = work.pop()
        n = body[i]
        lr = frozenset().union(*(live_in[s][0] for s in n.succ)) if n.succ else frozenset()
        lf = frozenset().union(*(live_in[s][1] for s in n.succ)) if n.succ else frozenset()
        n.live, n.flive = lr, lf
        # What is written back must hold a value: a register dirty on one path only is read on the other.
        if n.barrier:
            r = (frozenset(n.dirty), frozenset(n.fdirty))
        else:
            r = ((lr - n.wr) | n.use, (lf - n.made) | n.need)
            if n.ret or not n.succ:
                r = (r[0] | (n.dirty | n.wr) - (n.wr - n.use), r[1] | (n.fdirty - pops[i] - n.made))
        if r != live_in[i] or not seen[i]:
            seen[i] = True
            live_in[i] = r
            work.extend(pred[i])

    def stores(regs, slots, d, touched):
        s = "".join(" g_%s = l_%s;" % (r, r) for r in REGS if r in regs)
        if fp and touched:
            s += "".join(" g_fp_stack[(ft + %du) & 7u] = f%d;" % (k, k) for k in sorted(slots))
            if d & 7:
                s += " g_fp_top = (ft + %du) & 7u;" % (d & 7)
        return s

    def loads(regs, slots):
        s = "".join(" l_%s = g_%s;" % (r, r) for r in REGS if r in regs)
        if fp:
            s += " ft = g_fp_top; fpc = (g_fp_control_word & 0x300u) != 0;"
            s += "".join(" f%d = g_fp_stack[(ft + %du) & 7u];" % (k, k) for k in sorted(slots))
        return s

    used = sorted({r for n in body for r in n.use | n.wr | n.dirty | n.live}, key=REGS.index)
    if not used and not fp:
        raise Give("nothing to do")
    res = list(opening)
    decl = "".join(" uint32_t l_%s = 0;" % r for r in used)
    if fp:
        decl += " double " + ", ".join("f%d = 0" % k for k in range(8)) + "; uint32_t ft; int fpc; (void)ft; (void)fpc;"
        decl += "".join(" (void)f%d;" % k for k in range(8))
    res.append("   " + decl)
    res.append("   " + loads(live_in[0][0], live_in[0][1]))
    for i, n in enumerate(body):
        if n.label:
            res.append(n.text)
            continue
        if n.barrier:
            s = stores(n.dirty, n.fdirty, n.d_in or 0, True)
            if s:
                res.append("   " + s)
            res.append(n.text)
            if n.succ:
                s = loads(n.live, n.flive)
                if s:
                    res.append("   " + s)
            continue
        text = out_text[i] if out_text[i] is not None else n.code.strip("\n")
        text = REG.sub(r"l_\1", text)
        if fp:
            text = re.sub(r"(g_fp_control_word = [^;]*;)", r"\1 fpc = (g_fp_control_word & 0x300u) != 0;", text)
        if n.ret or not n.succ:
            slots = (n.fdirty | n.made) - pops[i]
            s = stores(n.dirty | n.wr, slots, n.d_out or 0 if fp else 0, True)
            if n.ret:
                text = re.sub(r"\breturn\s*;", lambda m: "{%s return; }" % s, text)
                if n.succ and n.ret and n.d_in is not None and n.fp:
                    raise Give("x87 beside a return")
            else:
                text += s
        res.append("    " + text.strip())
    return res + closing


def rewrite(source, skip=(), report=None):
    out, lines, i, done, left = [], [direct_apu(x) for x in source.split("\n")], 0, 0, {}
    while i < len(lines):
        m = FN.match(lines[i])
        if not m or i + 1 >= len(lines) or lines[i + 1] != "{":
            out.append(lines[i])
            i += 1
            continue
        end = i + 2
        while end < len(lines) and lines[end] != "}":
            end += 1
        body = lines[i + 2:end]
        out += lines[i:i + 2]
        try:
            if re.sub(r"_original$", "", m[1]) in skip:
                raise Give("skipped")
            out += function(m[1], body)
            done += 1
        except Give as e:
            out += body
            left[str(e)] = left.get(str(e), 0) + 1
        i = end
    if report is not None:
        report.update(done=done, left=left)
    return "\n".join(out)


HEADER = """#define RECOMP_FP_PC_L(x) (fpc ? (double)(x) : recomp_fp_round24(x))
extern int apu_direct32(uint32_t guest_address, uint32_t *value, int is_write);
static __inline uint32_t recomp_apu_read32(uint32_t a) { uint32_t v; return apu_direct32(a, &v, 0) ? v : MEM32(a); }
static __inline void recomp_apu_write32(uint32_t a, uint32_t v) { if (!apu_direct32(a, &v, 1)) MEM32(a) = v; }
"""
DEVICE = r"\bMEM32\((-\d{8}|0xFE8[0-9A-F]{5}u?)\)"


def direct_apu(line):
    """Constant APU registers through a call: as memory each access is a page fault."""
    if "MEM32(-2" not in line and "MEM32(0xFE8" not in line:
        return line

    def address(text):
        a = int(text.rstrip("u"), 0) & 0xFFFFFFFF
        return "0x%08Xu" % a if 0xFE800000 <= a < 0xFE880000 else None

    m = re.match(r"^(\s*)" + DEVICE + r" = ([^;{}]*);(.*)$", line)
    if m and address(m[2]):
        line = "%srecomp_apu_write32(%s, %s);%s" % (m[1], address(m[2]), m[3], m[4])
    elif re.search(DEVICE + r"\s*(?:=(?!=)|[-+*/&|^]=|<<=|>>=|\+\+|--)", line):
        return line     # another kind of store: the page fault still serves it
    return re.sub(DEVICE, lambda m: "recomp_apu_read32(%s)" % address(m[1]) if address(m[1]) else m[0], line)


def convert(job):
    """Rewrite one file; an unchanged output is left alone so that it is not compiled again."""
    source, output, skip = job
    with open(source, encoding="utf-8", newline="") as f:
        text = f.read().replace("\r\n", "\n")
    rep = {}
    new = rewrite(text, skip, rep)
    new = re.sub(r"(#include \"recomp_funcs.h\"\n)", lambda m: m[1] + HEADER, new, count=1)
    if HEADER not in new:
        raise SystemExit("%s: not a generated chunk (no recomp_funcs.h)" % source)
    try:
        with open(output, encoding="utf-8", newline="") as f:
            same = f.read() == new
    except OSError:
        same = False
    if not same:
        with open(output, "w", encoding="utf-8", newline="\n") as f:
            f.write(new)
    return rep


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("input", nargs="+")
    p.add_argument("--out-dir", required=True, help="where the rewritten files go, under their own names")
    p.add_argument("--skip", default="", help="comma-separated functions to leave alone")
    a = p.parse_args()
    os.makedirs(a.out_dir, exist_ok=True)
    skip = frozenset(a.skip.split(","))
    jobs = [(x, os.path.join(a.out_dir, os.path.basename(x)), skip) for x in a.input]
    with ProcessPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
        reports = list(pool.map(convert, jobs))
    left = Counter()
    for r in reports:
        left.update(r["left"])
    print("localize: %d functions rewritten, %d left alone %s" % (sum(r["done"] for r in reports), sum(left.values()), dict(left)))


if __name__ == "__main__":
    main()
