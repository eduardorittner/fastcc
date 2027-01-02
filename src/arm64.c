/*
 * arm64.c is the debug backend: one forward pass over a function's IR,
 * writing arm64 machine code straight into the output object's text
 * section.
 *
 * Frame
 *
 *   x29 + 16 ...   arguments passed on the stack
 *   x29 + 0        the caller's x29 and the return address
 *   x29 - ...      the IR's stack slots: the locals
 *   then           value storage: 8 bytes for each live IR value
 *   sp + 0 ...     outgoing stack arguments
 *
 * Every IR value lives in memory. An instruction loads its operands into
 * scratch registers, computes, and stores its result. A value's storage is
 * freed at its last use, which its use count gives, and reused, so a
 * function needs only as much as it has values live at once. Storage is
 * freed at the last use in program order, which is sound because the
 * frontend's values are expression temporaries: none is used across a loop's
 * back edge, and what must live longer goes through a stack slot.
 *
 * Scratch registers are x9 to x17 and v16 to v18. x0 to x8 and v0 to v7 are
 * touched only by calls, incoming arguments and returns, so an argument
 * stays in its register until the function's ARG instructions store it.
 *
 * The frame's size is known only at the end, so the prologue's stack
 * adjustment is patched then, as are branches to blocks placed later and
 * the outgoing area's size where a VLA's address needs it.
 */

typedef struct {
  u32 pos;   // instruction index in code
  u32 block; // target block
  u8 kind;   // 0 B, 1 B.cond, 2 CBNZ w, 3 block address into x9
} A64Fixup;

typedef struct {
  Buf code;     // u32 instructions
  Buf relocs;   // ObjReloc, offsets relative to the function
  Buf fixups;   // A64Fixup
  Buf block_pos; // u32 per block: instruction index, or UINT32_MAX
  Buf storage;  // u32 per value: frame offset of its storage, or 0
  Buf left;     // u8 per value: uses not yet seen
  Buf free;     // u32 frame offsets free for values
  Buf out_fix;  // u32 positions of add xN, sp, #outgoing
  Buf slot_off; // u32 per slot: its offset below x29
  u32 locals;   // bytes of stack slots
  u32 values;   // bytes of value storage
  u32 out_max;  // bytes of outgoing stack arguments
} A64;

static void a64_init(A64 *a) {
  BufInit(&a->code, (u64)1 << 32);
  BufInit(&a->relocs, (u64)1 << 32);
  BufInit(&a->fixups, (u64)1 << 32);
  BufInit(&a->block_pos, (u64)1 << 32);
  BufInit(&a->storage, (u64)1 << 34);
  BufInit(&a->left, (u64)1 << 32);
  BufInit(&a->free, (u64)1 << 32);
  BufInit(&a->out_fix, (u64)1 << 30);
  BufInit(&a->slot_off, (u64)1 << 32);
}

// --------------------------------------
// Encoding

enum {
  X0 = 0,
  X1 = 1,
  X8 = 8,
  X9 = 9,
  X10 = 10,
  X11 = 11,
  X12 = 12,
  X13 = 13,
  X14 = 14,
  X16 = 16,
  X17 = 17,
  FP = 29,
  LR = 30,
  XZR = 31,
  SP = 31,
  V16 = 16,
  V17 = 17,
};

// Condition codes
enum {
  CC_EQ = 0,
  CC_NE = 1,
  CC_HS = 2,
  CC_LO = 3,
  CC_MI = 4,
  CC_PL = 5,
  CC_HI = 8,
  CC_LS = 9,
  CC_GE = 10,
  CC_LT = 11,
  CC_GT = 12,
  CC_LE = 13,
};

static inline u32 a64_pos(const A64 *a) {
  return (u32)(a->code.len / 4);
}

static inline void a64_put(A64 *a, u32 insn) {
  BufAppend(&a->code, &insn, 4);
}

static inline u32 *a64_code(const A64 *a) {
  return (u32 *)(void *)a->code.data;
}

static void a64_reloc(A64 *a, u32 sym, i32 addend, u8 kind) {
  ObjReloc r = {.offset = a64_pos(a) * 4, .sym = sym, .addend = addend, .kind = kind};
  BufAppend(&a->relocs, &r, sizeof(r));
}

// Loads the 64-bit constant v into register rd
static void a64_mov_imm(A64 *a, u32 rd, u64 v, bool wide) {
  if (!wide) {
    v &= 0xFFFFFFFFu;
  }
  u32 zeros = 0, ones = 0;
  u32 n = wide ? 4 : 2;
  for (u32 k = 0; k < n; k++) {
    u32 h = (u32)(v >> (16 * k)) & 0xFFFF;
    zeros += h == 0;
    ones += h == 0xFFFF;
  }
  u32 sf = wide ? 0x80000000u : 0;
  if (ones > zeros) {
    // MOVN for the first halfword that is not all ones, MOVK for the rest
    bool first = true;
    for (u32 k = 0; k < n; k++) {
      u32 h = (u32)(v >> (16 * k)) & 0xFFFF;
      if (h == 0xFFFF) {
        continue;
      }
      if (first) {
        a64_put(a, sf | 0x12800000u | (k << 21) | ((~h & 0xFFFF) << 5) | rd);
        first = false;
      } else {
        a64_put(a, sf | 0x72800000u | (k << 21) | (h << 5) | rd);
      }
    }
    if (first) {
      a64_put(a, sf | 0x12800000u | rd); // all ones
    }
    return;
  }
  bool first = true;
  for (u32 k = 0; k < n; k++) {
    u32 h = (u32)(v >> (16 * k)) & 0xFFFF;
    if (h == 0) {
      continue;
    }
    if (first) {
      a64_put(a, sf | 0x52800000u | (k << 21) | (h << 5) | rd);
      first = false;
    } else {
      a64_put(a, sf | 0x72800000u | (k << 21) | (h << 5) | rd);
    }
  }
  if (first) {
    a64_put(a, sf | 0x52800000u | rd); // zero
  }
}

// rd = rn + imm, or rn - imm when sub; 64-bit, sp allowed; any size up to 2^24,
// beyond which x17 holds the constant
static void a64_add_imm(A64 *a, u32 rd, u32 rn, u64 imm, bool sub) {
  u32 base = sub ? 0xD1000000u : 0x91000000u;
  if (imm < 4096) {
    a64_put(a, base | ((u32)imm << 10) | (rn << 5) | rd);
  } else if (imm < (1u << 24)) {
    a64_put(a, base | (1u << 22) | ((u32)(imm >> 12) << 10) | (rn << 5) | rd);
    if (imm & 0xFFF) {
      a64_put(a, base | ((u32)(imm & 0xFFF) << 10) | (rd << 5) | rd);
    }
  } else {
    a64_mov_imm(a, X17, imm, true);
    // ADD/SUB (extended register), UXTX, so sp works as rn and rd
    a64_put(a, (sub ? 0xCB206000u : 0x8B206000u) | (X17 << 16) | (rn << 5) | rd);
  }
}

// Load and store forms, by width: unsigned-offset base opcodes
static const u32 A64_LDR[4] = {0x39400000u, 0x79400000u, 0xB9400000u, 0xF9400000u};
static const u32 A64_LDRS[4] = {0x39800000u, 0x79800000u, 0xB9800000u, 0xF9400000u};
static const u32 A64_STR[4] = {0x39000000u, 0x79000000u, 0xB9000000u, 0xF9000000u};
static const u32 A64_LDUR[4] = {0x38400000u, 0x78400000u, 0xB8400000u, 0xF8400000u};
static const u32 A64_LDURS[4] = {0x38800000u, 0x78800000u, 0xB8800000u, 0xF8400000u};
static const u32 A64_STUR[4] = {0x38000000u, 0x78000000u, 0xB8000000u, 0xF8000000u};
// Floating point, for 4 and 8 bytes: index 2 and 3
// s, d and q registers
static const u32 A64_FLDR[5] = {0, 0, 0xBD400000u, 0xFD400000u, 0x3DC00000u};
static const u32 A64_FSTR[5] = {0, 0, 0xBD000000u, 0xFD000000u, 0x3D800000u};
static const u32 A64_FLDUR[5] = {0, 0, 0xBC400000u, 0xFC400000u, 0x3CC00000u};
static const u32 A64_FSTUR[5] = {0, 0, 0xBC000000u, 0xFC000000u, 0x3C800000u};

// The log2 of an element of a floating-point or vector aggregate: 4, 8 or
// 16 bytes
static inline u32 a64_elem_lg(u32 size) {
  return size == 16 ? 4 : size == 8 ? 3 : 2;
}

typedef enum { MEM_LD, MEM_LDS, MEM_ST, MEM_FLD, MEM_FST } A64Mem;

// A load or store of width 1 << lg bytes at base + off, any offset
static void a64_mem(A64 *a, A64Mem m, u32 lg, u32 rt, u32 base, i64 off) {
  const u32 *scaled = m == MEM_LD    ? A64_LDR
                      : m == MEM_LDS ? A64_LDRS
                      : m == MEM_ST  ? A64_STR
                      : m == MEM_FLD ? A64_FLDR
                                     : A64_FSTR;
  const u32 *unscaled = m == MEM_LD    ? A64_LDUR
                        : m == MEM_LDS ? A64_LDURS
                        : m == MEM_ST  ? A64_STUR
                        : m == MEM_FLD ? A64_FLDUR
                                       : A64_FSTUR;
  i64 size = (i64)1 << lg;
  if (off >= 0 && (off & (size - 1)) == 0 && off / size < 4096) {
    a64_put(a, scaled[lg] | ((u32)(off / size) << 10) | (base << 5) | rt);
    return;
  }
  if (off >= -256 && off < 256) {
    a64_put(a, unscaled[lg] | (((u32)off & 0x1FF) << 12) | (base << 5) | rt);
    return;
  }
  a64_add_imm(a, X16, base, (u64)(off < 0 ? -off : off), off < 0);
  a64_put(a, scaled[lg] | (X16 << 5) | rt);
}

// Frame access: the value storage or a slot at x29 - off
static void a64_frame(A64 *a, A64Mem m, u32 lg, u32 rt, u32 off) {
  a64_mem(a, m, lg, rt, FP, -(i64)off);
}

// Register-to-register operations
static inline u32 a64_sf(bool wide) {
  return wide ? 0x80000000u : 0;
}

static void a64_rrr(A64 *a, u32 base32, bool wide, u32 rd, u32 rn, u32 rm) {
  a64_put(a, base32 | a64_sf(wide) | (rm << 16) | (rn << 5) | rd);
}

static void a64_mov(A64 *a, u32 rd, u32 rm) {
  a64_put(a, 0xAA0003E0u | (rm << 16) | rd); // ORR rd, xzr, rm
}

static void a64_cset(A64 *a, u32 rd, u32 cc) {
  a64_put(a, 0x1A9F07E0u | ((cc ^ 1) << 12) | rd);
}

// rd = rn >> sh, logical, 64-bit
static void a64_lsr_imm(A64 *a, u32 rd, u32 rn, u32 sh) {
  a64_put(a, 0xD340FC00u | (sh << 16) | (rn << 5) | rd);
}

// rd |= rm << sh, 64-bit
static void a64_orr_lsl(A64 *a, u32 rd, u32 rm, u32 sh) {
  a64_put(a, 0xAA000000u | (rm << 16) | (sh << 10) | (rd << 5) | rd);
}

// Loads exactly n bytes, 1 to 8, from base + off into rt, using x13
static void a64_load_bytes(A64 *a, u32 rt, u32 base, i64 off, u32 n) {
  static const u8 parts[9][3] = {{0}, {0}, {1}, {1, 0}, {2}, {2, 0}, {2, 1}, {2, 1, 0}, {3}};
  static const u8 counts[9] = {0, 1, 1, 2, 1, 2, 2, 3, 1};
  if (n == 1) {
    a64_mem(a, MEM_LD, 0, rt, base, off);
    return;
  }
  u32 at = 0;
  for (u32 k = 0; k < counts[n]; k++) {
    u32 lg = parts[n][k];
    u32 dst = k == 0 ? rt : X13;
    a64_mem(a, MEM_LD, lg, dst, base, off + at);
    if (k > 0) {
      a64_orr_lsl(a, rt, X13, at * 8);
    }
    at += 1u << lg;
  }
}

// Stores exactly n bytes, 1 to 8, of rt to base + off, using x13
static void a64_store_bytes(A64 *a, u32 rt, u32 base, i64 off, u32 n) {
  u32 at = 0;
  while (at < n) {
    u32 left = n - at;
    u32 lg = left >= 8 ? 3 : left >= 4 ? 2 : left >= 2 ? 1 : 0;
    u32 src = rt;
    if (at > 0) {
      a64_lsr_imm(a, X13, rt, at * 8);
      src = X13;
    }
    a64_mem(a, MEM_ST, lg, src, base, off + at);
    at += 1u << lg;
  }
}

// Copies n bytes from [x11] to [x10]; uses x12 and x13
static void a64_copy(A64 *a, u64 n) {
  u64 words = n / 8;
  if (words > 16) {
    a64_mov_imm(a, X12, words, true);
    u32 loop = a64_pos(a);
    a64_put(a, 0xF8408400u | (X11 << 5) | X13); // ldr x13, [x11], #8
    a64_put(a, 0xF8008400u | (X10 << 5) | X13); // str x13, [x10], #8
    a64_put(a, 0xF1000400u | (X12 << 5) | X12); // subs x12, x12, #1
    a64_put(a, 0x54000000u | (((loop - a64_pos(a)) & 0x7FFFF) << 5) | CC_NE);
    words = 0;
  } else {
    for (u64 k = 0; k < words; k++) {
      a64_mem(a, MEM_LD, 3, X13, X11, (i64)(k * 8));
      a64_mem(a, MEM_ST, 3, X13, X10, (i64)(k * 8));
    }
  }
  u64 at = words * 8;
  if (n / 8 > 16) {
    at = 0; // the loop advanced both pointers
  }
  u64 left = n % 8;
  while (left > 0) {
    u32 lg = left >= 4 ? 2 : left >= 2 ? 1 : 0;
    a64_mem(a, MEM_LD, lg, X13, X11, (i64)at);
    a64_mem(a, MEM_ST, lg, X13, X10, (i64)at);
    at += 1u << lg;
    left -= 1u << lg;
  }
}

// Zeroes n bytes at [x10]; uses x12
static void a64_zero(A64 *a, u64 n) {
  u64 words = n / 8;
  u64 at = 0;
  if (words > 16) {
    a64_mov_imm(a, X12, words, true);
    u32 loop = a64_pos(a);
    a64_put(a, 0xF8008400u | (X10 << 5) | XZR); // str xzr, [x10], #8
    a64_put(a, 0xF1000400u | (X12 << 5) | X12);
    a64_put(a, 0x54000000u | (((loop - a64_pos(a)) & 0x7FFFF) << 5) | CC_NE);
  } else {
    for (u64 k = 0; k < words; k++) {
      a64_mem(a, MEM_ST, 3, XZR, X10, (i64)(k * 8));
    }
    at = words * 8;
  }
  u64 left = n % 8;
  while (left > 0) {
    u32 lg = left >= 4 ? 2 : left >= 2 ? 1 : 0;
    a64_mem(a, MEM_ST, lg, XZR, X10, (i64)at);
    at += 1u << lg;
    left -= 1u << lg;
  }
}

static void a64_branch(A64 *a, u32 block, u8 kind, u32 insn) {
  if (kind == 1 || kind == 2) {
    // A conditional branch reaches 1 MiB, less than a large function: the
    // opposite condition skips an unconditional branch, which reaches 128
    // MiB. b.cond flips its condition's low bit; cbnz and cbz differ in bit
    // 24.
    u32 inverted = kind == 1 ? insn ^ 1 : insn ^ (1u << 24);
    a64_put(a, inverted | (2u << 5));
    kind = 0;
    insn = 0x14000000u;
  }
  A64Fixup f = {.pos = a64_pos(a), .block = block, .kind = kind};
  BufAppend(&a->fixups, &f, sizeof(f));
  a64_put(a, insn);
}

// --------------------------------------
// Values

static inline u32 *a64_storage(const A64 *a) {
  return (u32 *)(void *)a->storage.data;
}

static inline bool a64_wide(u8 ty) {
  return ty == IR_I64 || ty == IR_F64;
}

static inline bool a64_float(u8 ty) {
  return ty == IR_F32 || ty == IR_F64;
}

// Counts a use of value v; its storage is freed at its last
static void a64_consume(A64 *a, u32 v) {
  if (v == 0) {
    return;
  }
  u8 *left = &a->left.data[v];
  if (*left == 255 || *left == 0) {
    return;
  }
  if (--*left == 0) {
    u32 off = a64_storage(a)[v];
    if (off != 0) {
      BufAppend(&a->free, &off, 4);
    }
  }
}

// Loads value v into integer register r
static void a64_get(A64 *a, u32 r, u32 v) {
  u32 off = a64_storage(a)[v];
  if (off == 0) {
    a64_mov_imm(a, r, 0, true); // a value that was never stored
    return;
  }
  a64_frame(a, MEM_LD, 3, r, off);
}

// Loads value v of type ty into floating-point register r
static void a64_getf(A64 *a, u32 r, u32 v, u8 ty) {
  u32 off = a64_storage(a)[v];
  if (off == 0) {
    return;
  }
  a64_frame(a, MEM_FLD, ty == IR_F64 ? 3 : 2, r, off);
}

// Gives value v storage and stores integer register r into it
static u32 a64_alloc(A64 *a, u32 v) {
  u32 off;
  if (a->free.len > 0) {
    a->free.len -= 4;
    memcpy(&off, a->free.data + a->free.len, 4);
  } else {
    a->values += 8;
    off = a->locals + a->values;
  }
  a64_storage(a)[v] = off;
  return off;
}

static void a64_set(A64 *a, u32 v, u32 r) {
  if (a->left.data[v] == 0) {
    return; // never used
  }
  a64_frame(a, MEM_ST, 3, r, a64_alloc(a, v));
}

static void a64_setf(A64 *a, u32 v, u32 r, u8 ty) {
  if (a->left.data[v] == 0) {
    return;
  }
  a64_frame(a, MEM_FST, ty == IR_F64 ? 3 : 2, r, a64_alloc(a, v));
}

// --------------------------------------
// Instructions

static u32 a64_cond(u8 c, bool fl) {
  if (fl) {
    switch (c) {
    case IC_EQ:
      return CC_EQ;
    case IC_NE:
      return CC_NE;
    case IC_SLT:
      return CC_MI;
    case IC_SLE:
      return CC_LS;
    case IC_SGT:
      return CC_GT;
    default:
      return CC_GE;
    }
  }
  static const u8 map[] = {CC_EQ, CC_NE, CC_LT, CC_LE, CC_GT, CC_GE, CC_LO, CC_LS, CC_HI, CC_HS};
  return map[c];
}

// The address of symbol s plus off into register r
static void a64_sym_addr(A64 *a, const Obj *o, u32 r, u32 s, i32 off) {
  const ObjSym *x = obj_sym(o, s);
  if (x->flags & SYM_EXTERN) {
    a64_reloc(a, s, 0, RL_GOT_PAGE21);
    a64_put(a, 0x90000000u | r); // adrp
    a64_reloc(a, s, 0, RL_GOT_PAGEOFF12);
    a64_put(a, 0xF9400000u | (r << 5) | r); // ldr r, [r, #got]
    if (off != 0) {
      a64_add_imm(a, r, r, (u64)(off < 0 ? -(i64)off : off), off < 0);
    }
    return;
  }
  a64_reloc(a, s, off, RL_PAGE21);
  a64_put(a, 0x90000000u | r);
  a64_reloc(a, s, off, RL_PAGEOFF12);
  a64_put(a, 0x91000000u | (r << 5) | r); // add r, r, #pageoff
}

// Arguments of a call, after the stack ones: the register ones
static void a64_call_args(A64 *a, const IrFunc *f, const u32 *e, u32 n, bool stack) {
  const IrInst *xs = ir_insts(f);
  for (u32 k = 0; k < n; k++) {
    u32 v = e[3 * k], w = e[3 * k + 1], aux = e[3 * k + 2];
    u32 kind = IR_LOC_KIND(w), reg = IR_LOC_REG(w), high = IR_LOC_HIGH(w);
    bool is_stack = kind == LOC_STACK || kind == LOC_STACK_AGG;
    if (is_stack != stack) {
      continue;
    }
    switch (kind) {
    case LOC_GPR:
      a64_get(a, reg, v);
      break;
    case LOC_FPR:
      a64_getf(a, reg, v, xs[v].ty);
      break;
    case LOC_STACK: {
      u32 size = aux & 0xFF;
      u32 lg = size >= 8 ? 3 : size >= 4 ? 2 : size >= 2 ? 1 : 0;
      a64_get(a, X9, v);
      a64_mem(a, MEM_ST, lg, X9, SP, high);
      break;
    }
    case LOC_GPR_AGG:
      a64_get(a, X9, v);
      for (u32 at = 0; at < aux; at += 8) {
        a64_load_bytes(a, reg + at / 8, X9, at, aux - at < 8 ? aux - at : 8);
      }
      break;
    case LOC_FPR_AGG: {
      u32 count = high, size = aux;
      a64_get(a, X9, v);
      for (u32 i = 0; i < count; i++) {
        a64_mem(a, MEM_FLD, a64_elem_lg(size), reg + i, X9, (i64)(i * size));
      }
      break;
    }
    case LOC_STACK_AGG:
      a64_get(a, X11, v);
      a64_add_imm(a, X10, SP, high, false);
      a64_copy(a, aux);
      break;
    case LOC_X8:
      a64_get(a, X8, v);
      break;
    default:
      break;
    }
    if (stack) {
      u32 end = high + (kind == LOC_STACK ? (aux & 0xFF) : aux);
      if (end > a->out_max) {
        a->out_max = end;
      }
    }
  }
}

static void a64_call(A64 *a, const IrFunc *f, u32 i, const IrInst *x) {
  const IrInst *xs = ir_insts(f);
  const u32 *e = ir_extra(f) + x->b;
  u32 n = e[0];
  const u32 *args = e + 1;
  const u32 *ret = e + 1 + 3 * n;
  // Stack arguments first, while x9 to x13 are free to use
  a64_call_args(a, f, args, n, true);
  a64_call_args(a, f, args, n, false);
  if (IR_LOC_KIND(ret[0]) == LOC_X8) {
    a64_get(a, X8, ret[2]);
  }
  const IrInst *callee = &xs[x->a];
  bool direct = callee->op == IR_SYM && callee->b == 0;
  if (direct) {
    a64_reloc(a, callee->a, 0, RL_BRANCH26);
    a64_put(a, 0x94000000u); // bl
  } else {
    a64_get(a, X16, x->a);
    a64_put(a, 0xD63F0000u | (X16 << 5)); // blr x16
  }
  for (u32 k = 0; k < n; k++) {
    a64_consume(a, args[3 * k]);
  }
  a64_consume(a, x->a);
  u32 rk = IR_LOC_KIND(ret[0]);
  switch (rk) {
  case LOC_GPR:
    a64_set(a, i, X0);
    break;
  case LOC_FPR:
    a64_setf(a, i, 0, x->ty);
    break;
  case LOC_GPR_AGG:
    a64_mov(a, X14, X0);
    a64_get(a, X9, ret[2]);
    a64_store_bytes(a, X14, X9, 0, ret[1] < 8 ? ret[1] : 8);
    if (ret[1] > 8) {
      a64_store_bytes(a, X1, X9, 8, ret[1] - 8);
    }
    break;
  case LOC_FPR_AGG: {
    u32 count = IR_LOC_HIGH(ret[0]), size = ret[1];
    a64_get(a, X9, ret[2]);
    for (u32 k = 0; k < count; k++) {
      a64_mem(a, MEM_FST, a64_elem_lg(size), k, X9, (i64)(k * size));
    }
    break;
  }
  default:
    break;
  }
  if (rk == LOC_GPR_AGG || rk == LOC_FPR_AGG || rk == LOC_X8) {
    a64_consume(a, ret[2]);
  }
}

static void a64_epilogue(A64 *a) {
  a64_put(a, 0x910003BFu); // mov sp, x29
  a64_put(a, 0xA8C17BFDu); // ldp x29, x30, [sp], #16
  a64_put(a, 0xD65F03C0u); // ret
}

static void a64_ret(A64 *a, const IrFunc *f, const IrInst *x) {
  if (x->b != 0) {
    const u32 *e = ir_extra(f) + x->b;
    u32 kind = IR_LOC_KIND(e[0]);
    u32 v = e[2];
    switch (kind) {
    case LOC_GPR:
      a64_get(a, X0, v);
      break;
    case LOC_FPR:
      a64_getf(a, 0, v, ir_insts(f)[v].ty);
      break;
    case LOC_GPR_AGG:
      a64_get(a, X9, v);
      a64_load_bytes(a, X0, X9, 0, e[1] < 8 ? e[1] : 8);
      if (e[1] > 8) {
        a64_load_bytes(a, 1, X9, 8, e[1] - 8);
      }
      break;
    case LOC_FPR_AGG: {
      u32 count = IR_LOC_HIGH(e[0]);
      a64_get(a, X9, v);
      for (u32 k = 0; k < count; k++) {
        a64_mem(a, MEM_FLD, a64_elem_lg(e[1]), k, X9, (i64)(k * e[1]));
      }
      break;
    }
    default:
      break;
    }
    a64_consume(a, v);
  }
  a64_epilogue(a);
}

static void a64_arg(A64 *a, u32 i, const IrInst *x) {
  u32 w = x->a;
  u32 kind = IR_LOC_KIND(w), reg = IR_LOC_REG(w), high = IR_LOC_HIGH(w);
  switch (kind) {
  case LOC_GPR:
    a64_set(a, i, reg);
    break;
  case LOC_FPR:
    a64_setf(a, i, reg, x->ty);
    break;
  case LOC_X8:
    a64_set(a, i, X8);
    break;
  case LOC_STACK: {
    // flags: the size, 8 for 64-bit values; signed loads extend
    u32 size = x->flags & 0xF;
    bool sg = (x->flags & 0x10) != 0;
    u32 lg = size >= 8 ? 3 : size >= 4 ? 2 : size >= 2 ? 1 : 0;
    if (a64_float(x->ty)) {
      a64_mem(a, MEM_FLD, x->ty == IR_F64 ? 3 : 2, V16, FP, 16 + high);
      a64_setf(a, i, V16, x->ty);
    } else {
      a64_mem(a, sg ? MEM_LDS : MEM_LD, lg, X9, FP, 16 + high);
      a64_set(a, i, X9);
    }
    break;
  }
  case LOC_GPR_AGG: {
    // the aggregate's size is in flags' place: the destination is b
    u32 size = x->flags;
    a64_get(a, X9, x->b);
    for (u32 at = 0; at < size; at += 8) {
      a64_store_bytes(a, reg + at / 8, X9, at, size - at < 8 ? size - at : 8);
    }
    a64_consume(a, x->b);
    break;
  }
  case LOC_FPR_AGG: {
    u32 count = high, size = x->flags;
    a64_get(a, X9, x->b);
    for (u32 k = 0; k < count; k++) {
      a64_mem(a, MEM_FST, a64_elem_lg(size), reg + k, X9, (i64)(k * size));
    }
    a64_consume(a, x->b);
    break;
  }
  case LOC_STACK_AGG: {
    u32 size = x->flags;
    a64_get(a, X10, x->b);
    a64_add_imm(a, X11, FP, 16 + high, false);
    a64_copy(a, size);
    a64_consume(a, x->b);
    break;
  }
  default:
    break;
  }
}

static void a64_switch(A64 *a, const IrFunc *f, const IrInst *x) {
  const u32 *e = ir_extra(f) + x->b;
  u32 n = e[0];
  bool wide = ir_insts(f)[x->a].ty == IR_I64;
  a64_get(a, X9, x->a);
  a64_consume(a, x->a);
  for (u32 k = 0; k < n; k++) {
    const u32 *c = e + 2 + 5 * k;
    u64 lo = (u64)c[0] | ((u64)c[1] << 32);
    u64 hi = (u64)c[2] | ((u64)c[3] << 32);
    if (lo == hi) {
      a64_mov_imm(a, X10, lo, wide);
      a64_rrr(a, 0x6B00001Fu, wide, XZR, X9, X10); // cmp
      a64_branch(a, c[4], 1, 0x54000000u | CC_EQ);
    } else {
      a64_mov_imm(a, X10, lo, wide);
      a64_rrr(a, 0x4B000000u, wide, X11, X9, X10); // sub
      a64_mov_imm(a, X10, hi - lo, wide);
      a64_rrr(a, 0x6B00001Fu, wide, XZR, X11, X10);
      a64_branch(a, c[4], 1, 0x54000000u | CC_LS);
    }
  }
  a64_branch(a, e[1], 0, 0x14000000u);
}

static void a64_atomic(A64 *a, u32 i, const IrInst *x) {
  u32 lg = x->flags & MW_SIZE;
  u32 op = x->flags >> 4;
  static const u32 size_bits[4] = {0x00000000u, 0x40000000u, 0x80000000u, 0xC0000000u};
  a64_get(a, X10, x->a);
  a64_get(a, X9, x->b);
  a64_consume(a, x->a);
  a64_consume(a, x->b);
  if (op == IA_NAND) {
    // A compare-and-swap loop: new = ~(old & v)
    a64_mem(a, MEM_LD, lg, X11, X10, 0);
    u32 loop = a64_pos(a);
    a64_mov(a, X12, X11);
    a64_put(a, 0x8A000000u | (X9 << 16) | (X11 << 5) | X13);  // and x13, x11, x9
    a64_put(a, 0xAA2003E0u | (X13 << 16) | X13);              // mvn x13, x13
    a64_put(a, size_bits[lg] | 0x08E0FC00u | (X11 << 16) | (X10 << 5) | X13); // casal
    a64_put(a, 0xEB00001Fu | (X12 << 16) | (X11 << 5)); // cmp x11, x12
    a64_put(a, 0x54000000u | (((loop - a64_pos(a)) & 0x7FFFF) << 5) | CC_NE);
    a64_set(a, i, X11);
    return;
  }
  u32 base;
  switch (op) {
  case IA_SUB:
    a64_put(a, 0xCB0003E0u | (X9 << 16) | X9); // neg x9, x9
    base = 0x38E00000u;
    break;
  case IA_AND:
    a64_put(a, 0xAA2003E0u | (X9 << 16) | X9); // mvn: ldclr clears the bits set
    base = 0x38E01000u;
    break;
  case IA_OR:
    base = 0x38E03000u;
    break;
  case IA_XOR:
    base = 0x38E02000u;
    break;
  case IA_XCHG:
    base = 0x38E08000u;
    break;
  default:
    base = 0x38E00000u; // add
    break;
  }
  a64_put(a, size_bits[lg] | base | (X9 << 16) | (X10 << 5) | X11);
  a64_set(a, i, X11);
}

// Compiles one function's IR into a64->code. Returns false if the frame is
// too large.
static bool a64_compile(A64 *a, const IrFunc *f, const Obj *o) {
  BufReset(&a->code);
  BufReset(&a->relocs);
  BufReset(&a->fixups);
  BufReset(&a->free);
  BufReset(&a->out_fix);
  BufReset(&a->block_pos);
  u32 n = ir_count(f);
  BufReset(&a->storage);
  BufExtend(&a->storage, (u64)n * 4);
  memset(a->storage.data, 0, (u64)n * 4);
  BufReset(&a->left);
  BufExtend(&a->left, n);
  const IrInst *xs = ir_insts(f);
  for (u32 i = 0; i < n; i++) {
    a->left.data[i] = xs[i].uses;
  }
  u32 nb = ir_block_count(f);
  BufExtend(&a->block_pos, (u64)nb * 4);
  memset(a->block_pos.data, 0xFF, (u64)nb * 4);
  u32 *bpos = (u32 *)(void *)a->block_pos.data;

  // Stack slots
  u32 locals = 0;
  u32 nslots = (u32)(f->slots.len / sizeof(IrSlot));
  BufReset(&a->slot_off);
  u32 *offs = (u32 *)(void *)BufExtend(&a->slot_off, (u64)nslots * 4);
  const IrSlot *slots = ir_slots(f);
  for (u32 s = 0; s < nslots; s++) {
    u32 al = slots[s].align;
    if (al > 16) {
      // x29 is only 16-byte aligned: room to round the address up at run time
      locals += slots[s].size + al - 16;
      al = 16;
    } else {
      locals += slots[s].size;
    }
    locals = (locals + al - 1) & ~(al - 1);
    offs[s] = locals;
  }
  a->locals = (locals + 15) & ~15u;
  a->values = 0;
  a->out_max = 0;

  // Prologue, its stack adjustment patched at the end
  a64_put(a, 0xA9BF7BFDu); // stp x29, x30, [sp, #-16]!
  a64_put(a, 0x910003FDu); // mov x29, sp
  u32 adjust = a64_pos(a);
  a64_put(a, 0xD503201Fu); // nop, patched
  a64_put(a, 0xD503201Fu);
  a64_put(a, 0xD503201Fu);

  for (u32 i = 1; i < n; i++) {
    const IrInst *x = &xs[i];
    bool wide = a64_wide(x->ty);
    switch (x->op) {
    case IR_NOP:
      break;
    case IR_BLOCK:
      bpos[x->a] = a64_pos(a);
      break;
    case IR_CONST:
      a64_mov_imm(a, X9, ir_bits(x), true);
      a64_set(a, i, X9);
      break;
    case IR_SYM:
      a64_sym_addr(a, o, X9, x->a, (i32)x->b);
      a64_set(a, i, X9);
      break;
    case IR_SLOT:
      a64_add_imm(a, X9, FP, offs[x->a], true);
      if (slots[x->a].align > 16) {
        u32 al = slots[x->a].align;
        u32 sh = 0;
        while ((1u << sh) < al) {
          sh++;
        }
        a64_add_imm(a, X9, X9, al - 1, false);
        a64_put(a, 0xD340FC00u | (sh << 16) | (X9 << 5) | X9); // lsr x9, x9, #sh
        a64_put(a, 0xD3400000u | (((64 - sh) & 63) << 16) | ((63 - sh) << 10) | (X9 << 5) |
                       X9); // lsl x9, x9, #sh
      }
      a64_set(a, i, X9);
      break;
    case IR_ARG:
      a64_arg(a, i, x);
      break;
    case IR_LOAD: {
      u32 lg = x->flags & MW_SIZE;
      a64_get(a, X10, x->a);
      a64_consume(a, x->a);
      if (x->flags & MW_ATOMIC) {
        static const u32 ldar[4] = {0x08DFFC00u, 0x48DFFC00u, 0x88DFFC00u, 0xC8DFFC00u};
        a64_put(a, ldar[lg] | (X10 << 5) | X9);
        if (a64_float(x->ty)) {
          a64_put(a, (x->ty == IR_F64 ? 0x9E670000u : 0x1E270000u) | (X9 << 5) | V16);
          a64_setf(a, i, V16, x->ty);
        } else {
          a64_set(a, i, X9);
        }
        break;
      }
      if (a64_float(x->ty)) {
        a64_mem(a, MEM_FLD, x->ty == IR_F64 ? 3 : 2, V16, X10, 0);
        a64_setf(a, i, V16, x->ty);
      } else {
        a64_mem(a, (x->flags & MW_SIGNED) && lg < 3 ? MEM_LDS : MEM_LD, lg, X9, X10, 0);
        a64_set(a, i, X9);
      }
      break;
    }
    case IR_STORE: {
      u32 lg = x->flags & MW_SIZE;
      a64_get(a, X10, x->a);
      a64_get(a, X9, x->b);
      a64_consume(a, x->a);
      a64_consume(a, x->b);
      if (x->flags & MW_ATOMIC) {
        static const u32 stlr[4] = {0x089FFC00u, 0x489FFC00u, 0x889FFC00u, 0xC89FFC00u};
        a64_put(a, stlr[lg] | (X10 << 5) | X9);
      } else {
        a64_mem(a, MEM_ST, lg, X9, X10, 0);
      }
      break;
    }
    case IR_COPY: {
      const u32 *e = ir_extra(f) + x->b;
      a64_get(a, X10, x->a);
      a64_get(a, X11, e[0]);
      a64_consume(a, x->a);
      a64_consume(a, e[0]);
      a64_copy(a, e[1]);
      break;
    }
    case IR_ZERO:
      a64_get(a, X10, x->a);
      a64_consume(a, x->a);
      a64_zero(a, x->b);
      break;
    case IR_ADD:
    case IR_SUB:
    case IR_MUL:
    case IR_UMULH:
    case IR_SDIV:
    case IR_UDIV:
    case IR_SREM:
    case IR_UREM:
    case IR_AND:
    case IR_OR:
    case IR_XOR:
    case IR_SHL:
    case IR_LSHR:
    case IR_ASHR: {
      a64_get(a, X9, x->a);
      a64_get(a, X10, x->b);
      a64_consume(a, x->a);
      a64_consume(a, x->b);
      static const u32 ops[] = {
          [IR_ADD] = 0x0B000000u,  [IR_SUB] = 0x4B000000u,  [IR_MUL] = 0x1B007C00u,
          [IR_UMULH] = 0x1BC07C00u,
          [IR_SDIV] = 0x1AC00C00u, [IR_UDIV] = 0x1AC00800u, [IR_AND] = 0x0A000000u,
          [IR_OR] = 0x2A000000u,   [IR_XOR] = 0x4A000000u,  [IR_SHL] = 0x1AC02000u,
          [IR_LSHR] = 0x1AC02400u, [IR_ASHR] = 0x1AC02800u,
      };
      if (x->op == IR_SREM || x->op == IR_UREM) {
        a64_rrr(a, x->op == IR_SREM ? 0x1AC00C00u : 0x1AC00800u, wide, X11, X9, X10);
        // msub x9, x11, x10, x9
        a64_put(a, 0x1B008000u | a64_sf(wide) | (X10 << 16) | (X9 << 10) | (X11 << 5) | X9);
      } else {
        a64_rrr(a, ops[x->op], wide, X9, X9, X10);
      }
      a64_set(a, i, X9);
      break;
    }
    case IR_NEG:
      a64_get(a, X9, x->a);
      a64_consume(a, x->a);
      a64_rrr(a, 0x4B0003E0u, wide, X9, 0, X9);
      a64_set(a, i, X9);
      break;
    case IR_NOT:
      a64_get(a, X9, x->a);
      a64_consume(a, x->a);
      a64_rrr(a, 0x2A2003E0u, wide, X9, 0, X9);
      a64_set(a, i, X9);
      break;
    case IR_CMP:
      a64_get(a, X9, x->a);
      a64_get(a, X10, x->b);
      a64_consume(a, x->a);
      a64_consume(a, x->b);
      a64_rrr(a, 0x6B00001Fu, wide, XZR, X9, X10);
      a64_cset(a, X9, a64_cond(x->flags, false));
      a64_set(a, i, X9);
      break;
    case IR_EXT: {
      u32 lg = x->flags & MW_SIZE;
      bool sg = (x->flags & MW_SIGNED) != 0;
      a64_get(a, X9, x->a);
      a64_consume(a, x->a);
      if (lg == 3) {
        // 64 to 32 or 64: nothing
      } else if (lg == 2) {
        if (sg) {
          a64_put(a, 0x93407C00u | (X9 << 5) | X9); // sxtw
        } else {
          a64_put(a, 0x2A0003E0u | (X9 << 16) | X9); // mov w9, w9
        }
      } else {
        u32 imms = lg == 0 ? 7 : 15;
        if (sg) {
          a64_put(a, (wide ? 0x93400000u : 0x13000000u) | (imms << 10) | (X9 << 5) | X9);
        } else {
          a64_put(a, 0x53000000u | (imms << 10) | (X9 << 5) | X9);
        }
      }
      a64_set(a, i, X9);
      break;
    }
    case IR_FADD:
    case IR_FSUB:
    case IR_FMUL:
    case IR_FDIV: {
      static const u32 ops[] = {[IR_FADD] = 0x1E202800u, [IR_FSUB] = 0x1E203800u,
                                [IR_FMUL] = 0x1E200800u, [IR_FDIV] = 0x1E201800u};
      a64_getf(a, V16, x->a, x->ty);
      a64_getf(a, V17, x->b, x->ty);
      a64_consume(a, x->a);
      a64_consume(a, x->b);
      a64_put(a, ops[x->op] | (x->ty == IR_F64 ? 0x00400000u : 0) | (V17 << 16) | (V16 << 5) | V16);
      a64_setf(a, i, V16, x->ty);
      break;
    }
    case IR_FNEG:
    case IR_FABS:
    case IR_FSQRT: {
      u32 base = x->op == IR_FNEG ? 0x1E214000u : x->op == IR_FABS ? 0x1E20C000u : 0x1E21C000u;
      a64_getf(a, V16, x->a, x->ty);
      a64_consume(a, x->a);
      a64_put(a, base | (x->ty == IR_F64 ? 0x00400000u : 0) | (V16 << 5) | V16);
      a64_setf(a, i, V16, x->ty);
      break;
    }
    case IR_FCMP:
      a64_getf(a, V16, x->a, x->ty);
      a64_getf(a, V17, x->b, x->ty);
      a64_consume(a, x->a);
      a64_consume(a, x->b);
      a64_put(a, (x->ty == IR_F64 ? 0x1E602000u : 0x1E202000u) | (V17 << 16) | (V16 << 5));
      a64_cset(a, X9, a64_cond(x->flags, true));
      a64_set(a, i, X9);
      break;
    case IR_ITOF: {
      bool sg = x->flags & 1, src64 = (x->flags & 2) != 0;
      a64_get(a, X9, x->a);
      a64_consume(a, x->a);
      u32 base = sg ? 0x1E220000u : 0x1E230000u;
      if (src64) {
        base |= 0x80000000u;
      }
      if (x->ty == IR_F64) {
        base |= 0x00400000u;
      }
      a64_put(a, base | (X9 << 5) | V16);
      a64_setf(a, i, V16, x->ty);
      break;
    }
    case IR_FTOI: {
      bool sg = x->flags & 1, srcd = (x->flags & 2) != 0;
      a64_getf(a, V16, x->a, srcd ? IR_F64 : IR_F32);
      a64_consume(a, x->a);
      u32 base = sg ? 0x1E380000u : 0x1E390000u;
      if (wide) {
        base |= 0x80000000u;
      }
      if (srcd) {
        base |= 0x00400000u;
      }
      a64_put(a, base | (V16 << 5) | X9);
      a64_set(a, i, X9);
      break;
    }
    case IR_FCVT:
      a64_getf(a, V16, x->a, x->ty == IR_F64 ? IR_F32 : IR_F64);
      a64_consume(a, x->a);
      a64_put(a, (x->ty == IR_F64 ? 0x1E22C000u : 0x1E624000u) | (V16 << 5) | V16);
      a64_setf(a, i, V16, x->ty);
      break;
    case IR_CALL:
      a64_call(a, f, i, x);
      break;
    case IR_RET:
      a64_ret(a, f, x);
      break;
    case IR_BR:
      a64_branch(a, x->a, 0, 0x14000000u);
      break;
    case IR_CBR: {
      const u32 *e = ir_extra(f) + x->b;
      a64_get(a, X9, x->a);
      a64_consume(a, x->a);
      a64_branch(a, e[0], 2, 0x35000000u | X9); // cbnz w9
      a64_branch(a, e[1], 0, 0x14000000u);
      break;
    }
    case IR_SWITCH:
      a64_switch(a, f, x);
      break;
    case IR_TRAP:
      a64_put(a, 0xD4200020u); // brk #1
      break;
    case IR_ALLOCA:
      a64_get(a, X9, x->a);
      a64_consume(a, x->a);
      a64_add_imm(a, X9, X9, 15, false);
      a64_put(a, 0xD344FC00u | (X9 << 5) | X9); // lsr x9, x9, #4
      a64_put(a, 0xD37CEC00u | (X9 << 5) | X9); // lsl x9, x9, #4
      a64_put(a, 0xCB2963FFu);                  // sub sp, sp, x9
      {
        u32 at = a64_pos(a);
        BufAppend(&a->out_fix, &at, 4);
      }
      a64_put(a, 0x910003E0u | X9); // add x9, sp, #outgoing, patched
      a64_set(a, i, X9);
      break;
    case IR_SPSAVE:
      a64_put(a, 0x910003E0u | X9); // mov x9, sp
      a64_set(a, i, X9);
      break;
    case IR_SPRESTORE:
      a64_get(a, X9, x->a);
      a64_consume(a, x->a);
      a64_put(a, 0x9100001Fu | (X9 << 5)); // mov sp, x9
      break;
    case IR_VAARGS:
      a64_add_imm(a, X9, FP, 16 + (u64)x->a, false);
      a64_set(a, i, X9);
      break;
    case IR_BLOCKADDR: {
      // adr reaches 1 MiB, less than a large function: x9 takes this
      // instruction's address plus a signed 32-bit offset built in w10
      A64Fixup f = {.pos = a64_pos(a), .block = x->a, .kind = 3};
      BufAppend(&a->fixups, &f, sizeof(f));
      a64_put(a, 0x10000000u | X9);                         // adr x9, .
      a64_put(a, 0x52800000u | X10);                        // movz w10, #lo
      a64_put(a, 0x72A00000u | X10);                        // movk w10, #hi, lsl 16
      a64_put(a, 0x8B20C000u | (X10 << 16) | (X9 << 5) | X9); // add x9, x9, w10, sxtw
      a64_set(a, i, X9);
      break;
    }
    case IR_IJMP:
      a64_get(a, X9, x->a);
      a64_consume(a, x->a);
      a64_put(a, 0xD61F0000u | (X9 << 5)); // br x9
      break;
    case IR_CLZ:
    case IR_CTZ:
    case IR_BSWAP:
      a64_get(a, X9, x->a);
      a64_consume(a, x->a);
      if (x->op == IR_CTZ) {
        a64_put(a, 0x5AC00000u | a64_sf(wide) | (X9 << 5) | X9); // rbit
      }
      if (x->op == IR_BSWAP) {
        a64_put(a, (wide ? 0xDAC00C00u : 0x5AC00800u) | (X9 << 5) | X9); // rev
      } else {
        a64_put(a, 0x5AC01000u | a64_sf(wide) | (X9 << 5) | X9); // clz
      }
      a64_set(a, i, X9);
      break;
    case IR_POPCNT:
      a64_get(a, X9, x->a);
      a64_consume(a, x->a);
      if (!wide) {
        a64_put(a, 0x2A0003E0u | (X9 << 16) | X9); // mov w9, w9
      }
      a64_put(a, 0x9E670000u | (X9 << 5) | V16);  // fmov d16, x9
      a64_put(a, 0x0E205800u | (V16 << 5) | V16); // cnt v16.8b, v16.8b
      a64_put(a, 0x0E31B800u | (V16 << 5) | V16); // addv b16, v16.8b
      a64_put(a, 0x1E260000u | (V16 << 5) | X9);  // fmov w9, s16
      a64_set(a, i, X9);
      break;
    case IR_ATOMIC:
      a64_atomic(a, i, x);
      break;
    case IR_CAS: {
      const u32 *e = ir_extra(f) + x->b;
      static const u32 size_bits[4] = {0x00000000u, 0x40000000u, 0x80000000u, 0xC0000000u};
      a64_get(a, X10, x->a);
      a64_get(a, X9, e[0]);
      a64_get(a, X11, e[1]);
      a64_consume(a, x->a);
      a64_consume(a, e[0]);
      a64_consume(a, e[1]);
      a64_put(a, size_bits[x->flags & MW_SIZE] | 0x08E0FC00u | (X9 << 16) | (X10 << 5) | X11);
      a64_set(a, i, X9);
      break;
    }
    case IR_FENCE:
      a64_put(a, 0xD5033BBFu); // dmb ish
      break;
    case IR_FRAME:
      a64_mov(a, X9, FP);
      a64_set(a, i, X9);
      break;
    case IR_TLS:
      // The descriptor's address, through the linker's table; its first
      // word is a function giving the variable's address in x0, keeping
      // every other register but x30
      a64_reloc(a, x->a, 0, RL_TLV_PAGE21);
      a64_put(a, 0x90000000u | X0); // adrp x0
      a64_reloc(a, x->a, 0, RL_TLV_PAGEOFF12);
      a64_put(a, 0xF9400000u | (X0 << 5) | X0); // ldr x0, [x0, #off]
      a64_mem(a, MEM_LD, 3, X16, X0, 0);
      a64_put(a, 0xD63F0000u | (X16 << 5)); // blr x16
      a64_set(a, i, X0);
      break;
    case IR_RETADDR:
      a64_mem(a, MEM_LD, 3, X9, FP, 8);
      a64_set(a, i, X9);
      break;
    case IR_CRC32: {
      u32 lg = x->flags & MW_SIZE;
      static const u32 crc[4] = {0x1AC04000u, 0x1AC04400u, 0x1AC04800u, 0x9AC04C00u};
      a64_get(a, X9, x->a);
      a64_get(a, X10, x->b);
      a64_consume(a, x->a);
      a64_consume(a, x->b);
      a64_put(a, crc[lg] | ((x->flags & 4) ? 0x1000u : 0) | (X10 << 16) | (X9 << 5) | X9);
      a64_set(a, i, X9);
      break;
    }
    default:
      break;
    }
  }
  if (f->open) {
    a64_epilogue(a);
  }

  // Patches: the frame, branches, VLA addresses
  u32 out = (a->out_max + 15) & ~15u;
  u64 frame = (u64)a->locals + a->values + out;
  frame = (frame + 15) & ~(u64)15;
  if (frame >= (1u << 24) || out >= 4096) {
    return false;
  }
  u32 *code = a64_code(a);
  if (frame < 4096) {
    code[adjust] = 0xD10003FFu | ((u32)frame << 10); // sub sp, sp, #frame
  } else {
    code[adjust] = 0xD14003FFu | ((u32)(frame >> 12) << 10);
    code[adjust + 1] = 0xD10003FFu | ((u32)(frame & 0xFFF) << 10);
  }
  const u32 *fix_out = (const u32 *)(void *)a->out_fix.data;
  for (u32 k = 0; k < (u32)(a->out_fix.len / 4); k++) {
    code[fix_out[k]] |= out << 10;
  }
  const A64Fixup *fx = (const A64Fixup *)(void *)a->fixups.data;
  for (u32 k = 0; k < (u32)(a->fixups.len / sizeof(A64Fixup)); k++) {
    u32 target = bpos[fx[k].block];
    if (target == UINT32_MAX) {
      target = fx[k].pos; // a block never placed: unreachable
    }
    i32 d = (i32)target - (i32)fx[k].pos;
    switch (fx[k].kind) {
    case 0:
      code[fx[k].pos] |= (u32)d & 0x3FFFFFF;
      break;
    case 1:
    case 2:
      code[fx[k].pos] |= ((u32)d & 0x7FFFF) << 5;
      break;
    default: {
      u32 bytes = (u32)d * 4;
      code[fx[k].pos + 1] |= (bytes & 0xFFFF) << 5;
      code[fx[k].pos + 2] |= (bytes >> 16) << 5;
      break;
    }
    }
  }
  return true;
}

// Compiles the function and appends it to the object's text as symbol sym
static bool a64_function(A64 *a, const IrFunc *f, Obj *o, u32 sym) {
  if (!a64_compile(a, f, o)) {
    return false;
  }
  u32 start = obj_define(o, sym, SEC_TEXT, 4);
  obj_sym(o, sym)->flags |= SYM_FUNC;
  BufAppend(&o->bytes[SEC_TEXT], a->code.data, a->code.len);
  const ObjReloc *r = (const ObjReloc *)(void *)a->relocs.data;
  for (u32 k = 0; k < (u32)(a->relocs.len / sizeof(ObjReloc)); k++) {
    obj_reloc(o, SEC_TEXT, start + r[k].offset, r[k].sym, r[k].addend, r[k].kind);
  }
  ObjUnwind u = {.sym = sym, .start = start, .len = (u32)a->code.len};
  BufAppend(&o->unwind, &u, sizeof(u));
  return true;
}
