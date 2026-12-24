"""Paired singles in two registers (abi_opt.py's last step over a function's lines).

The translator keeps a pair packed in one double. The host can't put two singles together in a register, so each
operation stored both halves, loaded the double, and the next one took it apart the same way: load-hit-stores all along.
Here every register that holds a pair also has one as two singles (ps_N, XnP in xenon_fx.h), and the operations, the
loads and the stores work on those. The packed double is still kept (XnPackP); the compiler drops it wherever nothing
reads it, so whatever isn't recognised here still sees what it did before."""
import re

OPS = {'Mul': 2, 'Madd': 3, 'Msub': 3, 'Nmsub': 3, 'Nmadd': 3, 'Muls0': 2, 'Muls1': 2, 'Madds0': 3, 'Madds1': 3,
       'Sum0': 3, 'Sum1': 3, 'Merge00': 2, 'Merge01': 2, 'Merge10': 2, 'Merge11': 2, 'Add': 2, 'Sub': 2, 'Neg': 1}
re_set = re.compile(r'^(\s*)PpcSetPairedFprInline\(f(\d+), (.*)\);$')
re_op = re.compile(r'^PPC_Ps(\w+?)Inline\((.*)\)$')
re_ld = re.compile(r'^PPC_PsqL(?:Stack|Gqr)Inline<([01])u, 0u>\((.*)\)$')
re_st = re.compile(r'^(\s*)PPC_PsqSt(?:Stack|Gqr)Inline<([01])u, 0u>\((.*)\);$')
re_to = re.compile(r'PPC_PsToScalarInline\(f(\d+)\.d\)')
re_copy = re.compile(r'^\s*f(\d+)\.d = f(\d+)\.d;$')
re_back = re.compile(r'^\s*f(\d+) = ctx->fpr\[\1\];$')
re_start = re.compile(r'^\s*goto \w+;$|^\w+:$')
re_fifo = re.compile(r'0xC[CD]0|-87\d{7}\b|-85\d{7}\b')


def split(s):
    """Top-level commas."""
    out, depth, last = [], 0, 0
    for i, c in enumerate(s):
        if c in '(<': depth += 1
        elif c in ')>': depth -= 1
        elif c == ',' and depth == 0:
            out.append(s[last:i].strip())
            last = i + 1
    out.append(s[last:].strip())
    return out


def operand(s):
    """A pair's expression and the register it reads, or None."""
    m = re.match(r'^f(\d+)\.d$', s)
    if m: return 'ps_' + m[1]
    m = re.match(r'^PPC_PsFromScalarInline\((.*)\)$', s)
    if m and m[1].count('(') == m[1].count(')'): return 'XnFS(%s)' % to_scalar(m[1])
    return None


def to_scalar(s):
    return re_to.sub(lambda m: 'static_cast<double>(ps_%s.a)' % m[1], s)


def lift(addr, lines):
    text = '\n'.join(lines)
    if 'PpcSetPairedFprInline(f' not in text or re_fifo.search(text) or 0x801C5000 <= addr < 0x801CB000:
        return lines, 0
    used = {int(n) for n in re.findall(r'PpcSetPairedFprInline\(f(\d+),', text)}
    for s in lines:
        if 'PPC_Ps' in s: used.update(int(n) for n in re.findall(r'(?<![\w.])f(\d+)\.d', s))
    out, n, started = [], 0, False
    for s in lines:
        if not started and re_start.match(s):
            started = True
            out.extend('    XnP ps_%d = XnUnpackP(f%d.d);' % (k, k) for k in sorted(used))
        m = re_set.match(s)
        if m:
            e, d = m[3], int(m[2])
            new = operand(e)
            op, ld = re_op.match(e), re_ld.match(e)
            if op and op[1] in OPS:
                args = [operand(a) for a in split(op[2])]
                if len(args) == OPS[op[1]] and None not in args: new = 'XnPs%s(%s)' % (op[1], ', '.join(args))
            elif ld:
                new = 'XnPsqL<%s>(%s)' % (ld[1], split(ld[2])[-1])
            if new:
                n += 1
                out.append('%sps_%d = %s; f%d.d = XnPackP(ps_%d);' % (m[1], d, new, d, d))
            else:
                out.append(s)
                out.append('%sps_%d = XnUnpackP(f%d.d);' % (m[1], d, d))
            continue
        m = re_st.match(s)
        if m:
            args = split(m[3])
            v = operand(args[-1])
            if v:
                n += 1
                out.append('%sXnPsqSt<%s>(%s, %s);' % (m[1], m[2], args[-2], v))
                continue
        s2 = to_scalar(s) if 'PPC_PsToScalarInline' in s and 'ctx->fpr' not in s else s
        out.append(s2)
        m = re_copy.match(s)
        if m and int(m[1]) in used:
            out.append('    ps_%s = %s;' % (m[1], 'ps_' + m[2] if int(m[2]) in used else 'XnUnpackP(f%s.d)' % m[1]))
        m = re_back.match(s)
        if m and started and int(m[1]) in used: out.append('    ps_%s = XnUnpackP(f%s.d);' % (m[1], m[1]))
    return (out, n) if started else (lines, 0)
