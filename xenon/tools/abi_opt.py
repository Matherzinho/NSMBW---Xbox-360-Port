#!/usr/bin/env python3
"""Rewrites the translator's shards for the Xbox 360 (build/shards -> generated_nsmbw/build_shards).

The translator passes every guest register through CpuContext: ~22 stores and ~22 loads per call, each load right
behind its store (a load-hit-store on Xenon, ~40 cycles). This pass uses what the guest's own ABI promises instead:

- fx_ADDR(ctx, r1, r3..r8, f1..f4) -> r3:r4. Those registers travel in the host's; f1 returns through ctx.
- r0, r9-r12, f0, f5-f13 go through ctx only when the callee reads them before writing them (worked out over the
  whole program); none comes back.
- r14-r31 and f14-f31 stay in the caller's locals. The callee's saves of them to the guest stack store garbage, so
  they go too, as does the saved LR; _savegpr/_restgpr calls disappear.
- CR, XER and CTR never cross a call (cr1.eq, "float varargs", reads as set). r2 and r13 are constants.

Functions that break the ABI (they read r14-r31 from their caller, change them without saving, or use helpers that
look into ctx) keep the translator's code ("old"), and calls to them pass everything as before.
func_ADDR(ctx) still exists for every function: natives and the registry use it."""
import re, os, sys, glob, shutil, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ps_lift

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = ROOT + "/build/shards"
DST = ROOT + '/generated_nsmbw/build_shards'
VERBOSE = '-v' in sys.argv
NOMEM = '-nomem' in sys.argv

R = lambda n: 1 << n
F = lambda n: 1 << (32 + n)
def mask(*ns):
    m = 0
    for n in ns: m |= n
    return m
NONVOL = mask(*[R(n) for n in range(14, 32)], *[F(n) for n in range(14, 32)])
CTXARG = mask(R(0), *[R(n) for n in range(9, 13)], F(0), *[F(n) for n in range(5, 14)])
VOLATILE = mask(R(0), *[R(n) for n in range(5, 13)], F(0), *[F(n) for n in range(1, 14)])
UNKNOWN_USES = mask(R(9), R(10), *[F(n) for n in range(5, 9)], F(1))
TRACK = NONVOL | CTXARG | F(1)
# The reverbs' set-up, parameters and shutdown (the SDK's, then the sound library's).
REVERB_SYNC = {0x801A34F0, 0x801A3560, 0x801A3630, 0x801A37D0, 0x801A38A0, 0x801A3960, 0x8026BF30, 0x8026BF40,
               0x8026BF50, 0x8026C010, 0x8026C080, 0x8026C560, 0x8026C570, 0x8026C580, 0x8026C6B0, 0x8026C730}
# the effect functions the game calls from outside. EF_FULL ones also need a step not begun yet.
EF_FULL = {0x80285E20, 0x80285EF0, 0x80286C90, 0x80286D50, 0x80294C60, 0x80295110, 0x802D8C40, 0x802D8CD0, 0x802D90D0, 0x802D9160,
           0x802D97C0, 0x802D97F0, 0x802D9920, 0x80162F50}
EF_SYNC = {0x802863E0, 0x802863F0, 0x80286400, 0x80286570, 0x80287D50, 0x80296890, 0x802968A0, 0x802968C0, 0x802968F0, 0x80296920,
           0x802D9960, 0x802D9A40, 0x802D9A70, 0x802DA600, 0x802DA880, 0x802DA9E0, 0x802DB9B0, 0x802DBA00, 0x802DBA40, 0x802DBBB0,
           0x802DBC60, 0x802DBE60, 0x802DBF10, 0x802DBF90, 0x802DBFE0, 0x802DC040, 0x802DC090, 0x802DC0E0, 0x802DC130, 0x802DC190,
           0x802DC1F0, 0x802DC250, 0x802DC2B0, 0x802DC310, 0x802DC380, 0x802DC400, 0x802DC4C0, 0x802DC540, 0x802DC5A0, 0x802DC600,
           0x802DC670, 0x802DC6E0, 0x802DC780}
# the sound engine's functions called from outside it, and its virtual ones.
SND_SYNC = {0x8019F008, 0x8019F02C, 0x8019F09C, 0x8019F0A4, 0x8019F0D0, 0x8019F150, 0x8019F190, 0x8019F1D0, 0x8019F1F0, 0x8019F240, 0x8019F2F0, 0x8019F310, 0x8019F320, 0x8019F330, 0x8019F7A0, 0x8019F840, 0x8019FAF0, 0x8019FB40, 0x8019FF90, 0x8019FFB0, 0x8019FFC0, 0x8019FFD0, 0x8019FFE0, 0x801A0040, 0x801A00C0, 0x801A0180, 0x801A0190, 0x801A01F0, 0x801A0440, 0x801A04C0, 0x801A0DE0, 0x801A0F30, 0x801A19F0, 0x801A1A00, 0x801A1A10, 0x801A1A20, 0x801A1A50, 0x801A1A60, 0x801A1A70, 0x801A2110, 0x801A34F0, 0x801A3560, 0x802609A0, 0x802610E0, 0x802611F0, 0x80261200, 0x80261430, 0x80261620, 0x80261C60, 0x80261E60, 0x802660A0, 0x802660E0, 0x802660F0, 0x80266210, 0x80266370, 0x80266390, 0x80266580, 0x80266800, 0x80266910, 0x80266EC0, 0x80266F00, 0x802672D0, 0x802674D0, 0x80267530, 0x80267560, 0x802675F0, 0x80267600, 0x80267610, 0x80267620, 0x80267630, 0x80267650, 0x802678A0, 0x802678E0, 0x80267920, 0x80267930, 0x80267940, 0x802679D0, 0x80267A60, 0x80267B00, 0x80267BA0, 0x80267C40, 0x80267C80, 0x80267CC0, 0x80267D00, 0x80267D40, 0x80268760, 0x80268A40, 0x80268B90, 0x80268D80, 0x80269130, 0x80269180, 0x80269210, 0x80269360, 0x802693B0, 0x80269460, 0x80269520, 0x80269530, 0x802695C0, 0x80269650, 0x80269680, 0x80269700, 0x80269710, 0x80269720, 0x80269730, 0x80269740, 0x802699E0, 0x80269A00, 0x80269A20, 0x80269AC0, 0x80269AD0, 0x8026A790, 0x8026A7A0, 0x8026A7B0, 0x8026A840, 0x8026A870, 0x8026A880, 0x8026A890, 0x8026A950, 0x8026A9C0, 0x8026AB70, 0x8026ABD0, 0x8026AC50, 0x8026ACE0, 0x8026AD40, 0x8026AD50, 0x8026AD60, 0x8026AE90, 0x8026AF10, 0x8026B110, 0x8026B1B0, 0x8026B220, 0x8026B2A0, 0x8026B330, 0x8026B360, 0x8026B370, 0x8026B380, 0x8026B440, 0x8026B4B0, 0x8026B6A0, 0x8026B700, 0x8026B780, 0x8026B810, 0x8026B870, 0x8026B880, 0x8026B890, 0x8026B9C0, 0x8026BA40, 0x8026BCA0, 0x8026BD40, 0x8026BDB0, 0x8026BE30, 0x8026BF00, 0x8026BF30, 0x8026BF40, 0x8026BF50, 0x8026C010, 0x8026C080, 0x8026C350, 0x8026C3B0, 0x8026C430, 0x8026C500, 0x8026C560, 0x8026C570, 0x8026C580, 0x8026C6B0, 0x8026C730, 0x8026CA90, 0x8026CB30, 0x8026CBA0, 0x8026CC20, 0x8026CCF0, 0x8026CD20, 0x8026CD30, 0x8026CD40, 0x8026CE00, 0x8026CE70, 0x8026D110, 0x8026D170, 0x8026D1F0, 0x8026D2C0, 0x8026D320, 0x8026D330, 0x8026D340, 0x8026D470, 0x8026D4F0, 0x8026D810, 0x8026D8B0, 0x8026D920, 0x8026DEA0, 0x8026DEF0, 0x8026DF50, 0x8026DFD0, 0x8026DFE0, 0x8026E090, 0x8026E140, 0x8026E1A0, 0x8026E1B0, 0x8026E1C0, 0x8026E1E0, 0x8026E240, 0x8026E290, 0x8026E2A0, 0x8026E2B0, 0x8026E2C0, 0x8026E2D0, 0x8026E2E0, 0x8026E2F0, 0x8026E300, 0x8026E340, 0x8026E350, 0x8026E360, 0x8026E370, 0x8026E380, 0x8026E390, 0x8026E3A0, 0x8026E3B0, 0x8026E3C0, 0x8026E3D0, 0x8026E3E0, 0x8026EA80, 0x8026EAE0, 0x8026EB00, 0x8026EB08, 0x8026EB20, 0x8026EB30, 0x8026EB7C, 0x8026EB84, 0x8026EB8C, 0x8026EB94, 0x8026EB9C, 0x8026EBF4, 0x8026EBFC, 0x8026EC58, 0x8026EC64, 0x8026ECBC, 0x8026ECC4, 0x8026ECD8, 0x8026ECE0, 0x8026ED04, 0x8026ED28, 0x8026ED30, 0x8026ED38, 0x8026ED48, 0x8026ED6C, 0x8026ED74, 0x8026ED7C, 0x8026ED84, 0x8026ED8C, 0x8026ED98, 0x8026EDB4, 0x8026EDD8, 0x8026EE00, 0x8026EE2C, 0x8026EE44, 0x8026EE58, 0x8026EE80, 0x8026EE88, 0x8026EEAC, 0x8026EEB4, 0x8026EEBC, 0x8026EEC4, 0x8026EECC, 0x8026EF78, 0x8026EFB8, 0x8026EFC8, 0x8026F008, 0x8026F058, 0x8026F090, 0x8026F3CC, 0x8026F3F0, 0x8026F600, 0x8026F620, 0x8026F680, 0x8026F6F0, 0x8026F780, 0x8026F790, 0x8026F7D0, 0x8026F820, 0x8026F8B0, 0x8026FA70, 0x8026FAC0, 0x8026FB80, 0x8026FC60, 0x8026FCC0, 0x8026FD90, 0x8026FE40, 0x8026FEF0, 0x8026FF80, 0x80270000, 0x80270010, 0x80270020, 0x80270030, 0x80270070, 0x80270170, 0x802702E0, 0x802703A0, 0x80270450, 0x80270C10, 0x80270CB0, 0x80271140, 0x80271710, 0x80271780, 0x802718D0, 0x80271B10, 0x802724B0, 0x802724C0, 0x802724D0, 0x80272580, 0x802725E0, 0x80272890, 0x80272970, 0x80272A10, 0x80272B00, 0x80272B50, 0x80272B80, 0x80272BA0, 0x80272BC0, 0x80272BD0, 0x80272CD0, 0x80272D00, 0x80272D30, 0x80272D40, 0x80272D50, 0x80272D60, 0x80272D70, 0x80272D80, 0x80272E80, 0x80272F70, 0x80273C90, 0x80274E20, 0x80274FE0, 0x80275050, 0x80275130, 0x80275140, 0x80275200, 0x80275210, 0x80275220, 0x80275230, 0x80275290, 0x802752F0, 0x80275330, 0x80275380, 0x802753C0, 0x80275400, 0x80275470, 0x80275490, 0x802754F0, 0x80275500, 0x80275510, 0x80275520, 0x80275530, 0x802755F0, 0x802756A0, 0x802756B0, 0x802756D0, 0x802756F0, 0x80275710, 0x80275750, 0x80275770, 0x802757B0, 0x80275860, 0x80275870, 0x80275880, 0x802758A0, 0x802758B0, 0x802758C0, 0x80275920, 0x802777F0, 0x80277910, 0x80277950, 0x80277B10, 0x80277BD0, 0x80277BF0, 0x80277D00, 0x80277E30, 0x80277F80, 0x80278500, 0x802788C0, 0x80278BF0, 0x80279CB0, 0x80279E20, 0x80279E90, 0x80279EE0, 0x80279F90, 0x8027A040, 0x8027A170, 0x8027A270, 0x8027A280, 0x8027A290, 0x8027A2A0, 0x8027A340, 0x8027A390, 0x8027A3E0, 0x8027A450, 0x8027A460, 0x8027A470, 0x8027A4E0, 0x8027A550, 0x8027A5B0, 0x8027A910, 0x8027A990, 0x8027AA30, 0x8027B2A0, 0x8027B300, 0x8027B3B0, 0x8027B3D0, 0x8027B420, 0x8027B4A0, 0x8027B660, 0x8027B6E0, 0x8027B730, 0x8027C9F0, 0x8027CA50, 0x8027CAB0, 0x8027CF40, 0x8027D2A0, 0x8027D470, 0x8027D4E0, 0x8027D580, 0x8027F180, 0x8027F1D0, 0x8027F1E0, 0x8027F2E0, 0x8027F3B0, 0x8027F440, 0x8027F4F0, 0x8027F500, 0x8027F510, 0x8027F520, 0x8027F530, 0x8027F540, 0x8027F550, 0x8027F560, 0x8027F570, 0x8027F580, 0x8027F650, 0x8027F870, 0x8027F8F0, 0x8027F9D0, 0x8027FB20, 0x8027FBC0, 0x8027FC20, 0x8027FD10, 0x8027FD30, 0x8027FD40, 0x8027FD50, 0x8027FD60, 0x8027FD70, 0x8027FD80, 0x8027FD90, 0x8027FE90, 0x80280870, 0x80281910, 0x80282578, 0x80282580, 0x80282590, 0x802825A4, 0x802825B0, 0x802825C0, 0x802825D4, 0x802825E0, 0x802825F4, 0x80282ED0, 0x80283020, 0x80283C38, 0x80283FC0, 0x802840A0, 0x80284140, 0x802841A0, 0x80284290, 0x802842B0, 0x802842C0, 0x802842D0, 0x802842E0, 0x802842F0, 0x80284300, 0x802849E0, 0x80284A50, 0x80284B80, 0x80284C60, 0x80284DC0}
# who waits for all the models handed over, and who for the one it is given.
MDL_JOIN = {0x80249C00, 0x80168C60, 0x8016A030, 0x80169E60}
MDL_TOUCH = {0x801683C0, 0x80168660, 0x8016A080, 0x8016A0C0, 0x8025A900, 0x8025AC50, 0x8025B560}
PARAMS = [3, 4, 5, 6, 7, 8]
JT_OK = (0x80292DD0, 0x800ECBF0, 0x80282320)
JT_ALL = '-jtall' in sys.argv   # all 227 gave no measurable gain; off (an earlier build = JT_OK only)
# Registers a path reads before setting only where the guest never goes. 80292DD0: r19 is read after its particle
# loop only when r22 != 0, and r22 (0 before the loop) is set in the same block as r19.
LI_NOT = {0x80292DD0: 1 << 19, 0x809DE930: 1 << 61, 0x80282320: 3 << 27, 0x801C7A10: 3 << 24}   # see main(): jump tables made plain
TRACE = {int(a, 16) for a in sys.argv[1:] if re.fullmatch('[0-9A-F]{8}', a)}
SDA = {2: '0x80433360u', 13: '0x8042F980u'}

re_func = re.compile(r'^extern "C" void func_([0-9A-F]{8})\(CpuContext\* MKW_RESTRICT ctx\)$')
re_decl = re.compile(r'^    (?:uint32_t|PPC_FPR) (?:(r|f)(\d+) = ctx->[gf]pr\[\d+\]|(cr|xer|ctr) = ctx->(?:cr|xer|ctr));$')
re_sync = re.compile(r'^\s*(?:ctx->gpr\[(\d+)\] = r\1|ctx->fpr\[(\d+)\] = f\2|ctx->(cr|xer|ctr) = \3);$')
re_load = re.compile(r'^\s*(?:r(\d+) = ctx->gpr\[\1\]|f(\d+) = ctx->fpr\[\2\]|(cr|xer|ctr) = ctx->\3);$')
re_static = re.compile(r'^(\s*)MKW_STATIC_TRANSLATED_CALL\(0x([0-9A-F]{8})u, func_([0-9A-F]{8}), ctx\);$')
re_direct = re.compile(r'^(\s*)InvokeDirectCpu<0x([0-9A-F]{8})u>\(ctx\);$')
re_ind = re.compile(r'^(\s*)InvokeIndirect(Cpu|Jump)\((\w+), ctx\);$')
re_reg = re.compile(r'(?<![\w.])([rf])(\d+)(?!\w)')
re_def = re.compile(r'^\s*([rf])(\d+)(?:\.d|\.raw)? = (.*)$')
re_setp = re.compile(r'^\s*PpcSetPairedFprInline\(f(\d+), (.*)$')
re_lrset = re.compile(r'^\s*ctx->lr = (0x[0-9A-F]+u|r\d+);$')
re_lrget = re.compile(r'^(\s*)(r\d+) = ctx->lr;$')
re_label = re.compile(r'^(\w+):$')
re_goto = re.compile(r'^goto (\w+);$')
re_write = re.compile(r'^\s*MemoryInline::(?:FlatWrite|WriteResolved)\w*\(')
re_psqst = re.compile(r'^\s*PPC_PsqSt\w*<')
re_oddctx = re.compile(r'ctx->(gpr|fpr|cr|xer|ctr|lr|srr|hid|pc|fpscr)\b')
BAD = re.compile(r'\b(PPC_WriteSpr|PPC_ReadSpr|PPC_Mtfsf|PPC_Mffs|OSSystemCall|PPC_TrapWord|PPC_Mtfsb1|PPC_Rfi|\w*LoadString\w*|\w*StoreString\w*|GetCRBitResident|PPC_PsqLInline|PPC_PsqStInline)\b')


def regs(s):
    m = 0
    for k, n in re_reg.findall(s):
        n = int(n)
        if n < 32: m |= R(n) if k == 'r' else F(n)
    return m


class Fn:
    __slots__ = ('addr', 'lines', 'head', 'old', 'why', 'blocks', 'li', 'w1', 'owndef', 'saved', 'mention', 'callees',
                 'helper', 'decls')


def items(fn):
    """Every line as (kind, use, def, extra)."""
    out = []
    for s in fn.lines:
        if re_decl.match(s) or re_sync.match(s) or re_load.match(s):
            out.append(('skip', 0, 0, None)); continue
        m = re_static.match(s)
        if m: out.append(('call', 0, 0, ('T', int(m[2], 16)))); continue
        m = re_direct.match(s)
        if m: out.append(('call', 0, 0, ('D', int(m[2], 16)))); continue
        m = re_ind.match(s)
        if m: out.append(('call', 0, 0, ('I', m[3]))); continue
        if re_lrset.match(s): out.append(('lrset', 0, 0, None)); continue
        m = re_lrget.match(s)
        if m: out.append(('lrget', 0, regs(m[2]), None)); continue
        m = re_def.match(s)
        if m and not s.lstrip().startswith('for'):
            n = int(m[2])
            d = (R(n) if m[1] == 'r' else F(n))
            out.append(('op', regs(m[3]), d, None)); continue
        m = re_setp.match(s)
        if m: out.append(('op', regs(m[2]), F(int(m[1])), None)); continue
        u = regs(s)
        kind = 'op'
        if (u & NONVOL) or (u & R(0)):
            if re_write.match(s) and re.search(r'\b(r1|r11)\b', s): kind = 'save'
            elif re_psqst.match(s) and (u >> 46): kind = 'save'
            elif re.match(r'^\s*leaf_stack_saved_[rf]\d+_entry = [rf]\d+(\.d)?;$', s): kind = 'save'
        out.append((kind, u, 0, None))
    return out


def cfg(fn, its):
    """Basic blocks over the lines: [(first, last+1, succs)]."""
    L = [s.strip() for s in fn.lines]
    n = len(L)
    labels = {}
    for i, s in enumerate(L):
        m = re_label.match(s)
        if m and s != 'default:': labels[m[1]] = i
    stack, close, opener = [], {}, {}
    for i, s in enumerate(L):
        if s.startswith('}') and stack:
            o = stack.pop(); close[o] = i; opener[i] = o
        if s.endswith('{'): stack.append(i)
    cases = collections.defaultdict(list)
    sw = []
    brk = {}
    for i, s in enumerate(L):
        while sw and i > close.get(sw[-1], n): sw.pop()
        if s.startswith('switch'): sw.append(i)
        elif sw and (s.startswith('case ') or s.startswith('default:')): cases[sw[-1]].append(i)
        elif s == 'break;':
            if not sw: raise ValueError('break outside a switch')
            brk[i] = close[sw[-1]]
        elif re.match(r'(for|while|do)\b', s): raise ValueError('loop')
    succ = [None] * n
    for i, s in enumerate(L):
        nx = [i + 1] if i + 1 < n else []
        m = re_goto.match(s)
        if m: succ[i] = [labels[m[1]]]
        elif s == 'return;': succ[i] = []
        elif s.startswith('return'): raise ValueError('return value')
        elif s in ('break;',): succ[i] = [brk[i]]
        elif s.startswith('if') and s.endswith('{'):
            c = close[i]
            succ[i] = nx + [c + 1 if L[c].startswith('} else') else c]
        elif s.startswith('} else'):
            if s != '} else {': raise ValueError('else if')
            succ[i] = [close[i]]
        elif s.startswith('switch'):
            succ[i] = cases[i] + [close[i]]
        elif 'goto ' in s or 'return' in s.split('//')[0].split() or re.match(r'if\b', s):
            if s.startswith('//'): succ[i] = nx
            else: raise ValueError('inline jump: ' + s[:60])
        else: succ[i] = nx
    lead = {0}
    for i in range(n):
        if succ[i] != ([i + 1] if i + 1 < n else []):
            lead.update(succ[i]); lead.add(i + 1)
    lead = sorted(x for x in lead if x < n)
    idx = {x: k for k, x in enumerate(lead)}
    blocks = []
    for k, a in enumerate(lead):
        b = lead[k + 1] if k + 1 < len(lead) else n
        blocks.append((a, b, [idx[x] for x in succ[b - 1] if x < n]))
    return blocks


def unpair(L):
    """Two 32-bit accesses the translator joined into a 64-bit one, apart again: a 64-bit load after 32-bit stores
    (or the reverse) is a load-hit-store on Xenon, and the range's host pointer is never null here."""
    out, i, n = [], 0, len(L)
    while i < n:
        s = L[i].strip()
        if s.startswith('if (!MemoryInline::WriteResolvedPair') and s.endswith('{'):
            j = i + 1
            while L[j].strip() != '}':
                assert '{' not in L[j]
                out.append(L[j]); j += 1
            i = j + 1; continue
        if s.startswith('const auto resolved_pair = MemoryInline::ReadResolvedPair') and L[i + 1].strip() == 'if (resolved_pair.valid) {':
            j = i + 2
            while L[j].strip() != '} else {': j += 1
            j += 1
            while L[j].strip() != '}':
                assert '{' not in L[j]
                out.append(L[j]); j += 1
            i = j + 1; continue
        out.append(L[i]); i += 1
    return out


def f1_scalar(L):
    """ctx->fpr[1].d = PPC_PsToScalarInline(ctx->fpr[1].d) after a call: done on the local once the result is loaded."""
    out, i = list(L), 0
    S = 'ctx->fpr[1].d = PPC_PsToScalarInline(ctx->fpr[1].d);'
    while i < len(out):
        if out[i].strip() == S:
            for j in range(i + 1, min(i + 40, len(out))):
                t = out[j].strip()
                if t == 'f1 = ctx->fpr[1];':
                    out.insert(j + 1, '    f1.d = PPC_PsToScalarInline(f1.d);'); del out[i]; i -= 1; break
                if not re.match(r'[rf]\d+ = ctx->[gf]pr\[\d+\];$', t): break
        if i >= 0 and out[i].strip() == S:   # before one: its argument
            for j in range(i - 1, max(-1, i - 60), -1):
                t = out[j].strip()
                if t == 'ctx->fpr[1] = f1;':
                    del out[i]; out.insert(j, '    f1.d = PPC_PsToScalarInline(f1.d);'); break
                if not re.match(r'ctx->([gf]pr\[\d+\]|cr|ctr|xer|lr) = ', t): break
        i += 1
    return out


re_b0 = re.compile(r'mkw_fifo_burst_(\d+)\[')
re_bend = re.compile(r'^(\s*)GX_HLE_FIFO_WriteBurst\(mkw_fifo_burst_(\d+), (\d+)u\);$')
def burst_direct(out, stats):
    """The packets' bytes into the decoder's buffer (xenon_fx.h, XnFifoSpace)."""
    start, ok = {}, {}
    ends = []
    for i, s in enumerate(out):
        if 'alignas' in s and 'mkw_fifo_burst_' in s: continue
        m = re_bend.match(s)
        if m:
            k = m[2]
            if k in start: ends.append((start.pop(k), i, k, m[3], m[1]))
            continue
        m = re_b0.search(s)
        if m and m[1] not in start: start[m[1]] = i
    decl = []
    for a, b, k, n, ind in sorted(ends, reverse=True):
        body = out[a:b]
        if any(re.search(r'GX_HLE_FIFO_|\bfx_|func_|Invoke|XnFind|goto |^loc_|return', s) for s in body): stats['bursts left'] += 1; continue
        if any(int(x) & 3 for s in body for x in re.findall(r'XN_STFS\(&mkw_fifo_burst_\d+\[(\d+)\]', s)): stats['bursts left'] += 1; continue
        out[a:b + 1] = ['    xb_%s = XnFifoSpace(mkw_fifo_burst_%s, %su);' % (k, k, n)] + [s.replace('mkw_fifo_burst_%s[' % k, 'xb_%s[' % k) for s in body] + \
                       ['%sXN_BURST_END(xb_%s, mkw_fifo_burst_%s, %su);' % (ind, k, k, n)]
        stats['bursts direct'] += 1; decl.append(k)
    if decl:
        i = next(i for i, s in enumerate(out) if 'alignas' in s and 'mkw_fifo_burst_' in s)
        out[i:i] = ['    uint8_t* xb_%s;' % k for k in sorted(set(decl))]
    return out


re_w8 = re.compile(r'^(\s*)GX_HLE_FIFO_Write8\(static_cast<uint8_t>\((.*)\)\);$')
re_wn = re.compile(r'^(\s*)GX_HLE_FIFO_Write(32|16)\(static_cast<uint(?:32|16)_t>\((.*)\)\);$')
re_stop = re.compile(r'GX_HLE_FIFO_|XnFifo|XN_BURST|PsqSt|\bfx_|func_|Invoke|XnFind|goto |^loc_|return|switch|[{}]')


def fifo_words(out, stats):
    """A command byte and what follows it in one call; the other words through the cursor (xenon_fx.h, XnFifo32)."""
    n = 0
    for i, s in enumerate(out):
        m = re_w8.match(s)
        if not m: continue
        for j in range(i + 1, min(i + 60, len(out))):
            w = re_wn.match(out[j])
            if w:
                out[i] = '%sxw = static_cast<uint8_t>(%s);' % (m[1], m[2])
                out[j] = '%sXnFifoPut%s(xw, static_cast<uint%s_t>(%s));' % (w[1], '5' if w[2] == '32' else '3', w[2], w[3])
                n += 1; break
            if re_stop.search(out[j]): break
    if n:
        i = next(i for i, s in enumerate(out) if 'uint64_t xr; (void)xr;' in s)
        out.insert(i + 1, '    uint32_t xw;')
        stats['fifo pairs'] += n
    for i, s in enumerate(out):
        for a, b in (('GX_HLE_FIFO_Write32(', 'XnFifo32('), ('GX_HLE_FIFO_Write16(', 'XnFifo16('), ('GX_HLE_FIFO_Write8(', 'XnFifo8('), ('GX_HLE_FIFO_WriteFloat(', 'XnFifoF(')):
            if a in s: out[i] = s = s.replace(a, b); stats['fifo words'] += 1
    return out


SIN = {0x80237D10: 'XnSinIdx(f1.d)', 0x80237D80: 'XnCosIdx(f1.d)',
       0x80240240: 'XnKey96(ctx, r1, r3, f1.d)', 0x80240380: 'XnKey48(ctx, r1, r3, f1.d)', 0x80240500: 'XnKey32(ctx, r1, r3, f1.d)'}


def parse(path):
    """The shard as a list of raw text lines and Fn."""
    parts, cur = [], None
    for s in open(path, errors='replace').read().split('\n'):
        if cur is None:
            m = re_func.match(s)
            if m:
                cur = Fn(); cur.addr = int(m[1], 16); cur.lines = []; cur.old = False; cur.why = ''; cur.helper = None
                state = 0
            else: parts.append(s)
        else:
            c = s.split('//')[0]
            if state == 0: assert s == '{'; state = 1; continue
            state += c.count('{') - c.count('}')
            if state == 0:
                assert s == '}'
                cur.lines = f1_scalar(unpair(cur.lines))
                parts.append(cur); cur = None
            else: cur.lines.append(s)
    assert cur is None
    return parts


def main():
    files = sorted(glob.glob(SRC + '/nsmbw_all/shard_*.cpp'))
    shards = {f: parse(f) for f in files}
    fns = {}
    for ps in shards.values():
        for p in ps:
            if isinstance(p, Fn): fns[p.addr] = p
    # switches whose table the translator resolved completely (every case a label in the function; the table is
    # const data): the default's fallback to the interpreter is unreachable. A trap there lets the ABI pass take them.
    # every function of that shape, not only JT_OK: one InvokeIndirectJump, alone in the default of a
    # switch (ctr) whose cases are all gotos to its own labels. Anything else keeps the old way. zjt0: JT_OK only.
    jt = 0
    for a, f in fns.items():
        if not JT_ALL and a not in JT_OK: continue
        while True:   # each table
            L = f.lines
            try:
                j = next(k for k, s in enumerate(L) if s.strip() == 'InvokeIndirectJump(ctr, ctx);')
                i = max(k for k in range(j) if L[k].strip() == 'default:')
            except (StopIteration, ValueError): break
            if not all(s.strip().startswith('ctx->') for s in L[i + 1:j]) or L[j + 1].strip() != 'return;': break
            sw = max((k for k in range(i) if L[k].strip() == 'switch (static_cast<uint32_t>(ctr)) {'), default=None)
            if sw is None: break
            body = [s.strip() for s in L[sw + 1:i]]
            labels = {s[:-1] for s in L if s.startswith('loc_') and s.endswith(':')}
            ok = body and all(s == 'break;' or re.fullmatch(r'case 0x([0-9A-F]{8})u:', s) or
                              (s.startswith('goto loc_') and s[5:-1] in labels) for s in body)
            if not ok: break
            f.lines = L[:i + 1] + ['        __builtin_trap();'] + L[j + 2:]
            jt += 1
    print('jump tables made plain', jt)
    translated = set()
    for h in glob.glob(SRC + '/nsmbw_all/*_traits.h'):
        for m in re.finditer(r'MKW_TRANSLATED_TRAIT\(([0-9A-F]{8})', open(h).read()): translated.add(int(m[1], 16))
    print('functions', len(fns), 'with traits', len(translated))

    info = {}
    why = collections.Counter()
    for a, f in fns.items():
        its = items(f)
        text = '\n'.join(f.lines)
        f.mention = 0
        for s in f.lines:
            m = re_decl.match(s)
            if m and m[1]: f.mention |= R(int(m[2])) if m[1] == 'r' else F(int(m[2]))
        f.owndef = 0
        f.saved = 0
        f.callees = set()
        for k, u, d, x in its:
            f.owndef |= d
            if k == 'save': f.saved |= u & NONVOL
            if k == 'call' and x[0] != 'I':
                t = x[1]
                f.callees.add(t)
        # _savegpr_N / _restgpr_N and the float ones: one run of stores or loads off r11.
        body = [i for i in its if i[0] not in ('skip', 'lrset') and (i[1] or i[2] or i[0] != 'op')]
        if body and not any(i[0] == 'call' for i in body) and 0x802DC000 <= a < 0x802DF000:
            if all(i[0] == 'save' and (i[1] & R(11)) and not i[2] for i in body): f.helper = 'save'
            elif all(i[0] == 'op' and i[2] & NONVOL and (i[1] & ~i[2]) == R(11) for i in body): f.helper = 'rest'
        try:
            f.blocks = cfg(f, its)
        except Exception as e:
            f.blocks = None; f.old = True; f.why = 'cfg ' + str(e)[:40]
        m = BAD.search(text)
        if a < 0x80004364: f.old = True; f.why = 'start'
        elif m: f.old = True; f.why = 'helper ' + m[1]
        elif f.owndef & (R(2) | R(13)): f.old = True; f.why = 'r2/r13'
        elif 'InvokeIndirectJump(' in text and (f.owndef & R(1) or f.mention & NONVOL):
            f.old = True; f.why = 'jump table'   # its cases are functions, on its frame and with its registers
        elif re.search(r'^\s*r1 = ', text, re.M) and not re.search(r'^\s*r1 = \(r1 \+ -|^\s*r1 = .*(FlatRead|ReadResolved|r11|r1 \+ r|_addr)|addr.*r1 \+', text, re.M):
            f.old = True; f.why = 'pops only'
        else:
            for s, (k, u, d, x) in zip(f.lines, its):
                if k == 'op' and re_oddctx.search(s): f.old = True; f.why = 'odd ctx'; break
        info[a] = its
    helpers = {a for a, f in fns.items() if f.helper}
    print('save/restore helpers', len(helpers), '%08X-%08X' % (min(helpers), max(helpers)) if helpers else '')
    for a, f in fns.items():
        for t in f.callees:
            if t in helpers and fns[t].helper == 'save':
                for k, u, d, x in info[t]: f.saved |= u & NONVOL
        if not f.old and not f.helper:
            bad = f.owndef & NONVOL & ~f.saved
            if bad: f.old = True; f.why = 'changes r14+ unsaved'

    # A piece of a function that ends in one that pops its frame is on that frame too.
    again = True
    while again:
        again = False
        for a, f in fns.items():
            if not f.old and any(t in fns and fns[t].why == 'pops only' for t in f.callees):
                f.old = True; f.why = 'pops only'; again = True

    def callee(x):
        """('fx'|'old'|'helper'|'unknown', Fn)."""
        if x[0] == 'I': return 'unknown', None
        t = x[1]
        g = fns.get(t)
        if g is None or (x[0] == 'D' and t not in translated): return 'unknown', None
        if t in helpers: return 'helper', g
        return ('old' if g.old else 'fx'), g

    # f1 may change, over the whole program (unknown callees: yes).
    for f in fns.values():
        f.w1 = bool(f.owndef & F(1)) or any(i[0] == 'call' and callee(i[3])[0] in ('unknown', 'old') for i in info[f.addr]) or f.old
    callers = collections.defaultdict(set)
    for f in fns.values():
        for t in f.callees: callers[t].add(f.addr)
    work = [a for a, f in fns.items() if f.w1]
    while work:
        a = work.pop()
        for c in callers[a]:
            if not fns[c].w1: fns[c].w1 = True; work.append(c)

    def step_back(f, it, live, exitlive=0):
        k, u, d, x = it
        if k == 'skip' or k == 'lrset': return live
        if k == 'save': return (live & ~d) | (u & ~NONVOL)
        if k == 'lrget': return live & ~d
        if k == 'op': return (live & ~d) | u
        kind, g = callee(x)
        if kind == 'helper': return live
        if kind == 'unknown': return (live & ~(VOLATILE)) | UNKNOWN_USES
        if kind == 'old': return live | (f.mention & ~NONVOL) | (g.li & (NONVOL | CTXARG | F(1)))
        w = VOLATILE if g.w1 else VOLATILE & ~F(1)
        return (live & ~w) | (g.li & (CTXARG | F(1)))

    def live_out(f, its, exituse):
        """Live sets at each block's start; exituse(line) = what a return there reads."""
        B = f.blocks
        ins = [0] * len(B)
        changed = True
        while changed:
            changed = False
            for k in range(len(B) - 1, -1, -1):
                a, b, sc = B[k]
                live = 0
                for s in sc: live |= ins[s]
                if not sc: live = exituse(b - 1)
                for i in range(b - 1, a - 1, -1): live = step_back(f, its[i], live)
                live &= TRACK
                if live != ins[k]: ins[k] = live; changed = True
        return ins

    # Live-ins, to a fixpoint. f1 at a return: read when the function itself may have set it (see emit).
    for f in fns.values(): f.li = 0
    work = list(fns)
    inq = set(work)
    n = 0
    while work:
        a = work.pop(); inq.discard(a); n += 1
        f = fns[a]
        if f.blocks is None: li = TRACK & (NONVOL | CTXARG | F(1)) & f.mention
        else:
            li = live_out(f, info[a], lambda i, f=f: F(1) if f.owndef & F(1) else 0)[0] if f.blocks else 0
        if f.old and f.blocks is None: pass
        li &= ~LI_NOT.get(a, 0)
        if li | f.li != f.li:
            f.li |= li
            for c in callers[a]:
                if c not in inq: inq.add(c); work.append(c)
    print('live-in passes', n)
    # Who reads r14+ from the caller (through callees too) keeps the old way; its callers' live-ins were included.
    for f in fns.values():
        if not f.old and not f.helper and f.li & NONVOL: f.old = True; f.why = 'reads r14+'
        if f.helper: f.old = True; f.why = 'helper'
    for f in fns.values():
        if f.old: why[f.why] += 1
    print('old way:', sum(f.old for f in fns.values()), dict(why.most_common(30)))
    if VERBOSE:
        for a, f in sorted(fns.items()):
            if f.why == 'reads r14+':
                own = 0
                for k, u, d, x in info[a]:
                    if k == 'op': own |= u & NONVOL
                miss = f.li & NONVOL & ~f.mention
                src = [('%08X' % i[3][1]) for i in info[a] if i[0] == 'call' and callee(i[3])[0] == 'old' and fns[i[3][1]].li & NONVOL]
                f.why += ' unmentioned %X old callees %s' % (miss, sorted(set(src))[:4])
        for a, f in sorted(fns.items()):
            if f.old and not f.helper: print('  %08X %s %X' % (a, f.why, f.li & NONVOL))

    stats = collections.Counter()
    oldc = collections.Counter()

    def mem_fast(addr, text):
        """The hardware-register check in front of every load and store: only the SDK and code that names them needs it."""
        return not NOMEM and not (addr < 0x80006780 or 0x80198000 <= addr < 0x80238000 or ps_lift.re_fifo.search(text))

    re_mem = re.compile(r'MemoryInline::(FlatRead|FlatWriteRam|FlatWrite|ResolveRangeHost)(?=[A-Z0-9(])(?!Ram)')
    re_split = re.compile(r'XnMem::(Read|Write)(\w+)\(\((r\d+) \+ (-?\d+)\)')
    def fast_mem(s):
        return re_split.sub(lambda m: 'XnMem::%sO%s(%s, %s' % (m[1][0], m[2], m[3], m[4]), fast_mem1(s))
    def fast_mem1(s):
        return re_mem.sub(lambda m: 'XnMem::' + {'FlatRead': 'Read', 'FlatWrite': 'Write', 'FlatWriteRam': 'Write',
                                                 'ResolveRangeHost': 'Range'}[m[1]], s)

    def emit(f, used):
        its = info[f.addr]
        B = f.blocks
        out = []
        # Which registers may hold a real value (not one a call has clobbered), forward over the lines.
        ALL = (1 << 64) - 1
        def fwd(reload):
            start = [0] * len(B); seen = [False] * len(B)
            start[0] = ALL & ~NONVOL; seen[0] = True
            todo = [0]; st = {}
            while todo:
                k = todo.pop()
                a, b, sc = B[k]
                v = start[k]
                for i in range(a, b):
                    st[i] = v
                    kd, u, d, x = its[i]
                    if kd == 'lrget': v &= ~d
                    elif kd in ('op', 'save'): v |= d
                    elif kd == 'call':
                        kind, g = callee(x)
                        if kind == 'helper': pass
                        elif kind == 'old': v |= f.mention & NONVOL
                        else:
                            v &= ~VOLATILE
                            if i in reload: v |= F(1)
                            if kind == 'fx' and not g.w1: v |= st[i] & F(1)
                for s in sc:
                    if not seen[s] or (start[s] | v) != start[s]:
                        start[s] |= v; seen[s] = True; todo.append(s)
            return st
        st0 = fwd(())
        own1 = bool(f.owndef & F(1))
        rets = {i for i, s in enumerate(f.lines) if s.strip() == 'return;'}
        exituse = lambda i: F(1) if own1 and i in rets and st0.get(i, 0) & F(1) else 0
        ins = live_out(f, its, exituse)
        reload = set()
        for k, (a, b, sc) in enumerate(B):
            live = 0
            for s in sc: live |= ins[s]
            if not sc: live = exituse(b - 1)
            for i in range(b - 1, a - 1, -1):
                if its[i][0] == 'call':
                    kind, g = callee(its[i][3])
                    if live & F(1) and (kind in ('unknown', 'old') or (kind == 'fx' and g.w1)): reload.add(i)
                live = step_back(f, its[i], live)
        st = fwd(reload)
        addr = f.addr
        name = 'fx_%08X' % addr
        text = '\n'.join(f.lines)
        fm = mem_fast(addr, text)
        stats['fast memory'] += fm
        out.append('XN_FX(%s)' % name)
        out.append('{')
        out.append('    uint64_t xr; (void)xr;')
        out.append('    PPC_FPR f1; f1.d = d1;')
        for nn in (2, 3, 4):
            if f.mention & F(nn): out.append('    PPC_FPR f%d; f%d.d = d%d;' % (nn, nn, nn))
        argf = lambda nn: 'f1.d' if nn == 1 else ('f%d.d' % nn if f.mention & F(nn) else 'd%d' % nn)

        def call_args(v):
            a = ['ctx', 'r1']
            for nn in PARAMS: a.append('r%d' % nn if nn < 5 or v & R(nn) else 'XN_UNDEF32')
            for nn in (1, 2, 3, 4): a.append(argf(nn) if v & F(nn) else 'XN_UNDEFD')
            return ', '.join(a)

        if addr == 0x801A39C0:
            out.append('    if (XnReverbDefer(ctx, r3, r4)) return XN_RET(r3, r4);')
        if addr in EF_FULL: out.append('    XnEfJoin(ctx, r1);'); stats['effects join'] += 1
        if addr in EF_SYNC: out.append('    XN_EF_SYNC();'); stats['effects sync'] += 1
        if addr == 0x80286CB0: out.append('    if (XnEfDefer(ctx, r3, r4, r5)) return XN_RET(r3, r4);')
        if addr in MDL_JOIN: out.append('    XN_MDL_JOIN();'); stats['models join'] += 1
        if addr in MDL_TOUCH or 0x80247F50 <= addr < 0x80249C00 or 0x800D30A0 <= addr < 0x800D6100 or 0x800BCB00 <= addr < 0x800BD900 or 0x800C9F00 <= addr < 0x800CAD00: out.append('    XN_MDL_TOUCH(r3);'); stats['models touch'] += 1
        if addr == 0x8025A660: out.append('    XN_MDL_TOUCH(r3); if (XnMdlDefer(ctx, r1, r3, r4, r5)) return XN_RET(r3, r4);')
        if addr in (0x800D37D0, 0x800CA4E0): out.append('    if (XnMdlPlayer(ctx, r1, 0x%08Xu, r3)) return XN_RET(r3, r4);' % addr)
        if addr in SND_SYNC: out.append('    XN_SND_SYNC();'); stats['sound sync'] += 1
        if addr in (0x801B2530, 0x801B5EC0): out.append('    if (ctx == g_sndCtxPtr && XnSndKeep(ctx, 0x%08Xu, r3, r4, r5)) return XN_RET(1u, r4);' % addr)
        if addr in (0x801B2FA0, 0x801B3080): out.append('    if (ctx == g_sndCtxPtr) return XN_RET(r3, r4);')
        if addr == 0x800E47D0: out.append('    ctx->gpr[1] = r1; XnMdlFrame(ctx); XnEfLaunch(ctx); XnSndHold();')
        if addr == 0x80164E90: out.append('    XnSndLaunch(ctx, r1);')
        if addr in REVERB_SYNC: out.append('    XnReverbSync();')
        if addr == 0x801C9BC0: out.append('    if (XnTexMtxImm(r3, r4, r5)) return XN_RET(r3, r4);')
        if addr == 0x802383F0: out.append('    if (XN_ROT_NATIVE) { XnRotXYZ(r3, d1, d2, d3); return XN_RET(r3, r4); }')
        if addr == 0x801C5430: out.append('    if (XnSetDirtyState(ctx, r1)) return XN_RET(r3, r4);')
        if addr in TRACE: out.append('    const uint32_t xnT = r3; XnTrace(0x%08Xu, r3, r4, r5);' % addr)
        for i, s in enumerate(f.lines):
            kd, u, d, x = its[i]
            m = re_decl.match(s)
            if m:
                if m[3]:
                    out.append('    uint32_t %s = %s;' % (m[3], '0x02000000u' if m[3] == 'cr' else '0'))
                    continue
                nn = int(m[2])
                if m[1] == 'r':
                    if nn == 1 or 3 <= nn <= 8: continue
                    if nn in SDA: out.append('    const uint32_t r%d = %s;' % (nn, SDA[nn]))
                    elif f.li & R(nn): out.append('    uint32_t r%d = ctx->gpr[%d];' % (nn, nn)); stats['entry loads'] += 1
                    elif nn == 0 or nn >= 14: out.append('    uint32_t r%d = XN_UNDEF32;' % nn)
                    else: out.append('    uint32_t r%d = 0;' % nn)
                else:
                    if nn <= 4 and nn >= 1: continue
                    if f.li & F(nn): out.append('    PPC_FPR f%d = ctx->fpr[%d];' % (nn, nn)); stats['entry loads'] += 1
                    else: out.append('    PPC_FPR f%d; f%d.d = XN_UNDEFD;' % (nn, nn))
                continue
            v = st.get(i)
            if kd == 'skip': continue
            if v is None and kd in ('call', 'save'):   # not reachable
                if kd == 'call':
                    out.append('    __builtin_unreachable();'); continue
            if kd == 'lrset': continue
            if kd == 'lrget':
                out.append('    %s = XN_UNDEF32;' % re_lrget.match(s)[2]); continue
            if kd == 'save':
                # Nothing but registers this function never set: the caller's, which its locals keep.
                val = u & ~(R(1) | R(11))
                if val and not (val & v) and not (val & ~(NONVOL | R(0))):
                    stats['saves dropped'] += 1
                    continue
            if kd == 'call':
                kind, g = callee(x)
                stats['calls ' + kind] += 1
                if kind == 'old': oldc[g.addr] += 1
                if kind == 'helper': continue
                lr = None
                for j in range(i - 1, max(-1, i - 80), -1):
                    mm = re_lrset.match(f.lines[j])
                    if mm: lr = mm[1]; break
                    if its[j][0] not in ('skip', 'lrset'): break
                put = lambda m: out.extend(['    ctx->gpr[%d] = r%d;' % (n, n) for n in range(32) if m & R(n)] +
                                           ['    ctx->fpr[%d] = f%d;' % (n, n) for n in range(32) if m & F(n)])
                if kind == 'fx' and g.addr in SIN and f.mention & F(1):
                    out.append('    f1.d = %s;' % SIN[g.addr]); stats['sines inline'] += 1
                    continue
                if kind == 'fx':
                    need = g.li & CTXARG & f.mention & v
                    put(need)
                    stats['ctx args'] += bin(need).count('1')
                    used.add('fx_%08X' % g.addr)
                    out.append('    xr = fx_%08X(%s);' % (g.addr, call_args(v)))
                    out.append('    r3 = XN_R3(xr); r4 = XN_R4(xr);')
                elif kind == 'unknown' and x[0] == 'I':
                    put(mask(R(9), R(10), *[F(n) for n in range(5, 9)]) & f.mention & v)
                    if f.mention & R(12): out.append('    ctx->gpr[12] = r12;')
                    if lr and lr.startswith('0x'): out.append('    ctx->lr = %s;' % lr)
                    out.append('    ctx->ctr = %s;' % x[1])
                    out.append('    xr = XnFind(%s)(%s);' % (x[1], call_args(v)))
                    out.append('    r3 = XN_R3(xr); r4 = XN_R4(xr);')
                elif kind == 'unknown':
                    if lr and lr.startswith('0x'): out.append('    ctx->lr = %s;' % lr)
                    args = mask(*[R(n) for n in range(3, 9)]) & (v | R(3) | R(4))
                    args |= mask(R(9), R(10), R(11), R(12), *[F(n) for n in range(5, 9)]) & f.mention & v
                    args |= mask(*[F(n) for n in (2, 3, 4)]) & f.mention & v
                    if v & F(1): args |= F(1)
                    out.append('    ctx->gpr[1] = r1;')
                    put(args)
                    for n in (2, 3, 4):
                        if not f.mention & F(n) and v & F(n): out.append('    ctx->fpr[%d].d = d%d;' % (n, n))
                    out.append('    { const XnTimed timed(0x%08Xu); InvokeDirectCpu<0x%08Xu>(ctx); }' % (x[1], x[1]))
                    out.append('    r3 = ctx->gpr[3]; r4 = ctx->gpr[4];')
                else:
                    if lr and lr.startswith('0x'): out.append('    ctx->lr = %s;' % lr)
                    every = (f.mention & ~(R(2) | R(13))) | mask(R(1), *[R(n) for n in range(3, 9)], F(1))
                    # An old function further up the stack may have its r14-r31 in ctx: back as they were afterwards.
                    nv = every & NONVOL
                    out.append('    {')
                    out.extend('    const uint32_t keep_r%d = ctx->gpr[%d];' % (n, n) for n in range(32) if nv & R(n))
                    out.extend('    const PPC_FPR keep_f%d = ctx->fpr[%d];' % (n, n) for n in range(32) if nv & F(n))
                    put(every)
                    for n in (2, 3, 4):
                        if not f.mention & F(n): out.append('    ctx->fpr[%d].d = d%d;' % (n, n))
                    out.append('    func_%08X(ctx);' % g.addr)
                    used.add('old_%08X' % g.addr)
                    out.extend('    r%d = ctx->gpr[%d];' % (n, n) for n in range(32) if every & R(n) and n != 1)
                    out.extend('    f%d = ctx->fpr[%d];' % (n, n) for n in range(32) if every & F(n) and n != 1)
                    out.extend('    ctx->gpr[%d] = keep_r%d;' % (n, n) for n in range(32) if nv & R(n))
                    out.extend('    ctx->fpr[%d] = keep_f%d;' % (n, n) for n in range(32) if nv & F(n))
                    out.append('    }')
                if i in reload:
                    out.append('    f1 = ctx->fpr[1];'); stats['f1 reloads'] += 1
                continue
            if i in rets:
                if exituse(i): out.append('    ctx->fpr[1] = f1;'); stats['f1 returned'] += 1
                if addr in TRACE: out.append('    XnTrace(0x%08Xu, xnT, r3, r4);' % (addr | 1))
                out.append('    return XN_RET(r3, r4);'); continue
            out.append(fast_mem(s) if fm else s)
        if '-nops' not in sys.argv:
            out, lifted = ps_lift.lift(addr, out)
            stats['pair operations lifted'] += lifted
        out = fifo_words(burst_direct(out, stats), stats)
        out.append('    __builtin_unreachable();')
        out.append('}')
        out.append('extern "C" void func_%08X(CpuContext* MKW_RESTRICT ctx) { XnWrap(%s, ctx); }' % (addr, name))
        return out

    # The result, in a new folder that then takes the place of the shards.
    tmp = DST + '.new'
    shutil.rmtree(tmp, ignore_errors=True)
    shutil.copytree(SRC, tmp)
    for path, ps in shards.items():
        out, used = [], set()
        for p in ps:
            if isinstance(p, str): out.append(p); continue
            if p.old:
                text = '\n'.join(p.lines)
                fm = mem_fast(p.addr, text)
                out.append('extern "C" void func_%08X(CpuContext* MKW_RESTRICT ctx)' % p.addr); out.append('{')
                if p.addr == 0x802CD7A0: out.append('    if (XnLightTex(ctx)) return;'); stats['light textures'] += 1
                out.extend(fast_mem(s) if fm else s for s in p.lines); out.append('}')
            else: out.extend(emit(p, used))
        t = '\n'.join(out)
        decl = ('extern "C" void XnTrace(uint32_t, uint32_t, uint32_t, uint32_t);' + chr(10) if TRACE else '') + ''.join('XN_FX(%s);\n' % u if u.startswith('fx_') else 'extern "C" void func_%s(CpuContext* ctx);\n' % u[4:] for u in sorted(used))
        key = '#define MKW_STATIC_TRANSLATED_CALL'
        assert t.count(key) == 1
        t = t.replace(key, '#include "xenon/xenon_fx.h"\n' + decl + key)
        open(tmp + '/nsmbw_all/' + os.path.basename(path), 'w').write(t)
    for p in glob.glob(tmp + '/nsmbw_dispatch/*.cpp'):
        t = open(p).read()
        fx = []
        t = re.sub(r'^    \{0x([0-9A-F]{8}u), &func_[0-9A-F]{8}, (\w+), (true|false)\},', lambda m: rec_fix(m, fns, fx), t, flags=re.M)
        t = t.replace('#include <iterator>', '#include <iterator>\nextern "C" { typedef uint64_t XnEntry(CpuContext*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, double, double, double, double);\n' + ''.join('extern XnEntry fx_%08X;\n' % a for a in fx) + '}', 1)
        open(p, 'w').write(t)
        print('dispatch entries with a direct entry', len(fx))
    # Only files whose text changed, so that an unchanged shard isn't compiled again.
    os.makedirs(DST, exist_ok=True)
    want = set()
    changed = 0
    for root, _, fs in os.walk(tmp):
        for x in fs:
            s = os.path.join(root, x); rel = os.path.relpath(s, tmp); d = os.path.join(DST, rel)
            want.add(rel)
            new = open(s, 'rb').read()
            if os.path.exists(d) and open(d, 'rb').read() == new: continue
            os.makedirs(os.path.dirname(d), exist_ok=True)
            open(d, 'wb').write(new); changed += 1
    for root, _, fs in os.walk(DST):
        for x in fs:
            rel = os.path.relpath(os.path.join(root, x), DST)
            if rel not in want: os.remove(os.path.join(root, x)); print('gone', rel)
    shutil.rmtree(tmp)
    print('files written', changed)
    print('old callees', [('%08X' % a, n, fns[a].why) for a, n in oldc.most_common(14)])
    print(dict(stats))


def rec_fix(m, fns, fx):
    a = int(m[1][:8], 16)
    g = fns.get(a)
    if g is None or g.old: return m[0]
    fx.append(a)
    return '    {0x%s, &func_%08X, %s, %s, &fx_%08X},' % (m[1], a, m[2], m[3], a)


main()
import glob as _g
_n = 0
for _f in _g.glob(DST + '/nsmbw_all/*.cpp'):
    _t = open(_f, errors='surrogateescape').read()
    _u = _t
    for _a in ('80250FB0', '80251580'):
        _i = _u.find('XN_FX(fx_%s)\n{' % _a)
        if _i < 0: continue
        _e = _u.index('\n}\n', _u.index('\n{', _i)); _e = _u.find('\nXN_FX(', _i + 10); _e = len(_u) if _e < 0 else _e
        _b = _u[_i:_e]; _n += _b.count('    r3 = (r3 + 18432);')
        _u = _u[:_i] + _b.replace('    r3 = (r3 + 18432);', '    r3 = ctx == g_mdlCtxPtr ? 0x93FE0800u : (r3 + 18432);') + _u[_e:]
    if _u != _t: open(_f, 'w', errors='surrogateescape').write(_u)
assert _n == 3, _n

# the particles' loop (8029D480) hands the rest of an emitter's over once it has drawn one (xenon_pt.cpp).
_n = 0
for _f in _g.glob(DST + '/nsmbw_all/*.cpp'):
    _t = open(_f, errors='surrogateescape').read()
    _i = _t.find('XN_FX(fx_8029D480)\n{')
    if _i < 0: continue
    _k = '\nloc_8029DDB0:\n{\n'; _j = _t.index(_k, _i) + len(_k)
    assert _j < _t.index('\nXN_FX(', _i + 10)
    _t = _t[:_j] + '    if (r19 == 0 && XnPtDefer(r1, r15, r16, r17, r18, r20, r22, f21.d, f20.d, f22.d, f23.d)) { r18 = 0; goto loc_8029DDC8; }\n' + _t[_j:]
    open(_f, 'w', errors='surrogateescape').write(_t); _n += 1
assert _n == 1, _n

# the lava's strips (8000B530/BA70/C020/C5C0/CA50, 6 vertices a column): after the first column GXBegin only
# writes its 3 bytes (nothing dirties the state in the loop; its empty "dummy" strip is skipped). zlava0.txt: old path.
_n = 0
for _f in _g.glob(DST + '/nsmbw_all/*.cpp'):
    _t = open(_f, errors='surrogateescape').read(); _u = _t
    for _a, _c in (('8000B530', 'r22'), ('8000BA70', 'r20'), ('8000C020', 'r22'), ('8000C5C0', 'r25'), ('8000CA50', 'r20')):
        _i = _u.find('XN_FX(fx_%s)\n{' % _a)
        if _i < 0: continue
        _e = _u.find('\nXN_FX(', _i + 10); _e = len(_u) if _e < 0 else _e
        _b = _u[_i:_e]
        _m = re.findall(r'    xr = fx_801C56B0\(ctx, r1, r3, r4, r5, [^\n]*\);\n    r3 = XN_R3\(xr\); r4 = XN_R4\(xr\);\n', _b)
        if len(_m) != 1: print('lava: no begin in', _a, len(_m)); continue
        _k = _m[0]
        _b = re.sub(r'(    r0 = )(MemoryInline::FlatRead32\(\(r\d+ \+ -12656\)\));', r'\1g_xnLavaNoLoop ? 0u : \2;', _b)
        _x = {'8000BA70': '8000BFEC', '8000CA50': '8000CFCC'}.get(_a)
        if _x: _b = _b.replace(_k, '    if (r20 != 0 && g_xnLavaNative) { XnLavaCols6(r24, r23, r22, r21, r20, MemoryInline::FlatRead32(r26 + -12656), r26 + -12648, f31.d); goto loc_%s; }\n' % _x + _k)
        _m = re.findall(r'    xr = fx_801C56B0\(ctx, r1, r3, r4, r5, [^\n]*\);\n    r3 = XN_R3\(xr\); r4 = XN_R4\(xr\);\n', _b); _k = _m[-1]
        _b = _b.replace(_k, '    if (%s != 0 && !g_xnLavaOld) { XnFifo8(static_cast<uint8_t>(r3 | r4)); XnFifo16(static_cast<uint16_t>(r5)); }\n    else {\n' % _c + _k.replace('\n    r3', '\n        r3').replace('    xr', '        xr', 1) + '    }\n')
        _u = _u[:_i] + _b + _u[_e:]; _n += 1
    if _u != _t: open(_f, 'w', errors='surrogateescape').write(_u)
print('lava strips', _n)

# the language the port chose (xenon_lang.cpp): SCGetLanguage (801DD460) answers it, not the Wii's settings.
_n = 0
for _f in _g.glob(DST + '/nsmbw_all/*.cpp'):
    _t = open(_f, errors='surrogateescape').read()
    _i = _t.find('XN_FX(fx_801DD460)\n{')
    if _i < 0: continue
    _k = '\nloc_801DD460:\n{\n'; _j = _t.index(_k, _i) + len(_k)
    if 'XnSCLanguage' in _t[_j:_j + 200]: _n += 1; continue
    _t = _t[:_j] + '    { const uint32_t xl = XnSCLanguage(); if (xl != 0xFFu) return XN_RET(xl, r4); }\n' + _t[_j:]
    open(_f, 'w', errors='surrogateescape').write(_t); _n += 1
print('language', _n)

# zlavaoff.txt skips the lava's drawing (8000AFA0, 8000D000), to see what it costs.
_n = 0
for _f in _g.glob(DST + '/nsmbw_all/*.cpp'):
    _t = open(_f, errors='surrogateescape').read(); _u = _t
    for _a in ('8000AFA0', '8000D000'):
        _i = _u.find('XN_FX(fx_%s)\n{' % _a)
        if _i < 0: continue
        _k = '\nloc_%s:\n{\n' % _a; _j = _u.index(_k, _i) + len(_k)
        _u = _u[:_j] + '    if (g_xnLavaOff) return XN_RET(r3, r4);\n' + _u[_j:]; _n += 1
    if _u != _t: open(_f, 'w', errors='surrogateescape').write(_u)
print('lava off', _n)

# -stage: a measuring build (xenon_stage.cpp).
STAGES = ('800E4F50', '80162CF0', '80152850', '80052880', '80009220', '80009400', '800099D0', '80009BD0', '8000A0C0', '8000A3D0', '8000AA70', '8000AB50', '8000AE50', '8000AEC0', '8000AFA0', '8000B320', '8000B370', '8000D000', '8000D0A0', '8000D0D0', '8000D190', '8000D260', '8000D3B0', '8000D500', '8000D5B0', '8000D660', '8000D8A0', '8000D930', '8000DE70', '8000DF60') if '-stagelava' in sys.argv else tuple('8006A130 801022C0 801967D0 80196960 80196970 80196AF0 801B1280 801B12C0 801B24D0 801B2F60 801B2FA0 801B3080 801B4C60 801B4C70 801B4DA0 801B4F90 801B5DD0 801B5EC0 80266910 80271AF0 80271B00 80272B00 80272B50 80272D80 80272E80 802758A0 802767A0 802768B0 80276D20 80276E20 8027B730 8027D580 8027FD90 8027FE90 80281B10 80283BA0 802DC98C 802DCA70 802DD05C 802DD0A8 802E1CE8 802E1D58'.split()) + ('800E4910', '802BB010', '800E4F50', '80162CF0', '80163140', '80165000', '80164E90', '801077C0', '800E47D0', '802BB8C0', '80162F50', '800E1ED0') if '-stagesnd' in sys.argv else ('800E4F50', '8025A320', '8000AFA0', '8000B530', '8000BA70', '8000C020', '8000C5C0', '8000CA50') if '-stagemdl' in sys.argv else tuple('%08X' % a for a in range(0x80249C00, 0x80254200, 16)) + ('800E4F50', '8025A290', '8025A320', '80259420', '802594A0') if '-stagedraw' in sys.argv else tuple('%08X' % a for a in range(0x8029AF00, 0x802A4000, 16)) + ('800E4F50', '8025A320') if '-stageef' in sys.argv else ('800E4F50', '80162CF0', '80163140', '80165000', '80164E90', '801077C0', '800E47D0', '802BB8C0', '80917990', '8091A320', '8091BA80', '8091CBA0', '80922090', '80923D80', '80926770', '80927DD0', '800067A0', '80259420', '802594A0', '80163440', '80163560', '801633C0', '801634D0', '8025A290', '8025A320', '8024DE20', '80092CB0', '80287D50', '802863F0', '80296890', '802968A0', '802968C0', '80297210', '80297430', '80297780', '80297AC0', '80298000', '80298860', '80299010', '80014380') if '-stage' in sys.argv else ()
_n = 0
for _f in _g.glob(DST + '/nsmbw_all/*.cpp') if STAGES else ():
    _t = open(_f, errors='surrogateescape').read(); _u = _t
    for _a in STAGES:
        _i = _u.find('XN_FX(fx_%s)\n{' % _a)
        if _i < 0: continue
        _e = _u.find('\nXN_FX(', _i + 10); _e = len(_u) if _e < 0 else _e
        def _w(m):
            global _n; _n += 1; l = m[0]
            k = re.search(r'fx_([0-9A-F]{8})\(ctx|InvokeDirectCpu<0x([0-9A-F]{8})u', l)
            if k and (k[1] or k[2]) != '802DCEEC': key = '0x%su' % (k[1] or k[2])
            elif k: key = '(XnMem::Read32(0x8042F980u - 25136u) << 16 | (XnMem::Read32(r3 + 8) >> 16))' if _a == '80162CF0' else '0x990000u'
            elif _a in ('8025A290', '8025A320'): key = 'r3%s' % (' | 1u' if _a == '8025A320' else '')
            else: key = 'ctr'
            return '    { const uint32_t xnK = %s, xnT = XnTb();\n%s\n    XnStageAdd(xnK, xnT); }' % (key, l)
        _b = re.sub(r'^    (?:xr = (?:fx_\w+|XnFind\(ctr\))\(ctx.*;|\{ const XnTimed.*\})$', _w, _u[_i:_e], flags=re.M)
        _u = _u[:_i] + _b + _u[_e:]
    if _u != _t: open(_f, 'w', errors='surrogateescape').write(_u)
print('stages', _n)
