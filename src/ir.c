/*
 * ir.c holds the frontend IR, which the parser builds one function at a
 * time, and the output object, which collects a translation unit's code,
 * data, symbols and relocations until the object writer lays them out.
 *
 * Frontend IR
 *
 * A function is an array of 12-byte instructions: opcode, type, flags, a
 * use count, and two 32-bit operands. A value is the index of the
 * instruction that makes it; instruction 0 is a NOP, so 0 is no value.
 * What the operands hold depends on the opcode: values, an immediate, a
 * block, a symbol or slot, or an index into the extra array, which holds
 * what does not fit, such as a call's arguments. Source locations are a
 * parallel array, read only for diagnostics.
 *
 * Types are those of the machine: 32-bit and 64-bit integers, pointers
 * among them, and 32-bit and 64-bit floats. Narrower integers exist only in
 * memory: a load says its width and whether it sign-extends, and a store
 * how many bytes it writes. Structs and arrays are memory too, moved by
 * COPY and cleared by ZERO.
 *
 * Every local lives in a stack slot, reached through its address, so the
 * frontend never needs to know whether a local's address is taken. Values
 * never live across blocks: a value made in one block is used only there,
 * and what a later block needs goes through a slot. The debug backend
 * relies on it to free a value's storage at its last use.
 *
 * Blocks are ranges of the instruction array, each opened by a BLOCK
 * instruction and closed by a terminator. A block's id is made before the
 * block is placed, so a forward jump names it; ids map to their BLOCK
 * instruction once placed. Instructions are only appended: code that turns
 * out not to be needed, as in sizeof, is never emitted, since the parser
 * turns emission off.
 *
 * Calls are lowered for the ABI by the frontend: each argument says where
 * it goes, so a backend knows nothing about C types.
 *
 * Output object
 *
 * A translation unit's output is a set of sections, each a byte buffer with
 * relocations, and a symbol table. Functions append their machine code to
 * the text section; static data is written straight into the data
 * sections. The object writer in macho.c turns them into a Mach-O file.
 */

// --------------------------------------
// Instructions

typedef enum {
  IR_VOID,
  IR_I32,
  IR_I64,
  IR_F32,
  IR_F64,
} IrType;

// Memory access flags: log2 of the width in bits 0-1, then the rest
enum {
  MW_8 = 0,
  MW_16 = 1,
  MW_32 = 2,
  MW_64 = 3,
  MW_SIZE = 3,
  MW_SIGNED = 1 << 2,   // a load sign-extends
  MW_VOLATILE = 1 << 3,
  MW_ATOMIC = 1 << 4,   // an acquire load or a release store
};

// Comparison conditions, in CMP's and FCMP's flags
typedef enum {
  IC_EQ,
  IC_NE,
  IC_SLT,
  IC_SLE,
  IC_SGT,
  IC_SGE,
  IC_ULT,
  IC_ULE,
  IC_UGT,
  IC_UGE,
} IrCond;

// Atomic read-modify-write operations, in ATOMIC's flags above the width
enum {
  IA_ADD,
  IA_SUB,
  IA_AND,
  IA_OR,
  IA_XOR,
  IA_XCHG,
  IA_NAND,
};

// Which operands of an opcode are values, for use counts: bit 0 for a,
// bit 1 for b
#define IR_OPS(X)                                                              \
  X(NOP, 0)          /* nothing */                                             \
  X(BLOCK, 0)        /* a: block id; starts a block */                         \
  X(CONST, 0)        /* a, b: the low and high halves of the bits */           \
  X(SYM, 0)          /* a: symbol; b: offset; its address */                   \
  X(SLOT, 0)         /* a: slot; its address */                                \
  X(ARG, 2)          /* a: location; b: an aggregate's address; incoming */    \
  X(LOAD, 1)         /* a: address; flags: width, sign */                      \
  X(STORE, 3)        /* a: address; b: value; flags: width */                  \
  X(COPY, 1)         /* a: destination; b: extra: source, size */              \
  X(ZERO, 1)         /* a: destination; b: size */                             \
  X(ADD, 3)                                                                    \
  X(SUB, 3)                                                                    \
  X(MUL, 3)                                                                    \
  X(UMULH, 3)        /* the high 64 bits of an unsigned 64 by 64 product */    \
  X(SDIV, 3)                                                                   \
  X(UDIV, 3)                                                                   \
  X(SREM, 3)                                                                   \
  X(UREM, 3)                                                                   \
  X(AND, 3)                                                                    \
  X(OR, 3)                                                                     \
  X(XOR, 3)                                                                    \
  X(SHL, 3)                                                                    \
  X(LSHR, 3)                                                                   \
  X(ASHR, 3)                                                                   \
  X(NEG, 1)                                                                    \
  X(NOT, 1)                                                                    \
  X(CMP, 3)          /* flags: condition; ty: the operands'; gives I32 */      \
  X(EXT, 1)          /* flags: source width, signed; ty: the result */         \
  X(FADD, 3)                                                                   \
  X(FSUB, 3)                                                                   \
  X(FMUL, 3)                                                                   \
  X(FDIV, 3)                                                                   \
  X(FNEG, 1)                                                                   \
  X(FCMP, 3)         /* flags: condition, EQ to SGE; ty: the operands' */      \
  X(ITOF, 1)         /* flags: 1 signed, 2 the source is 64-bit */             \
  X(FTOI, 1)         /* flags: 1 signed, 2 the source is F64 */                \
  X(FCVT, 1)         /* between F32 and F64 */                                 \
  X(CALL, 1)         /* a: callee; b: extra: arguments and result */           \
  X(RET, 0)          /* b: extra: the result, or 0 */                          \
  X(BR, 0)           /* a: block */                                            \
  X(CBR, 1)          /* a: condition; b: extra: true block, false block */     \
  X(SWITCH, 1)       /* a: value; b: extra: count, default, cases */           \
  X(TRAP, 0)                                                                   \
  X(ALLOCA, 1)       /* a: size; a VLA's memory */                             \
  X(SPSAVE, 0)                                                                 \
  X(SPRESTORE, 1)                                                              \
  X(VAARGS, 0)       /* a: named stack bytes; the first variadic argument */   \
  X(BLOCKADDR, 0)    /* a: block */                                            \
  X(IJMP, 1)         /* a: address */                                          \
  X(CLZ, 1)                                                                    \
  X(CTZ, 1)                                                                    \
  X(POPCNT, 1)                                                                 \
  X(BSWAP, 1)                                                                  \
  X(ATOMIC, 3)       /* a: address; b: operand; flags: width, op << 4 */       \
  X(CAS, 1)          /* a: address; b: extra: expected, desired; flags: width;  \
                        gives the old value */                                 \
  X(FENCE, 0)                                                                  \
  X(FRAME, 0)        /* the frame pointer */                                   \
  X(RETADDR, 0)      /* the return address */                                  \
  X(FABS, 1)                                                                   \
  X(FSQRT, 1)                                                                  \
  X(CRC32, 3)        /* flags: width, 4 for the Castagnoli polynomial */    \
  X(TLS, 0)          /* a: a thread-local variable's symbol; its address */

typedef enum {
#define IR_ENUM(name, uses) IR_##name,
  IR_OPS(IR_ENUM)
#undef IR_ENUM
  IR_OP_COUNT
} IrOp;

static const u8 IR_OPERANDS[] = {
#define IR_USES(name, uses) uses,
    IR_OPS(IR_USES)
#undef IR_USES
};

static const char *const IR_NAMES[] = {
#define IR_NAME(name, uses) #name,
    IR_OPS(IR_NAME)
#undef IR_NAME
};

typedef struct {
  u8 op;
  u8 ty;
  u8 flags;
  u8 uses; // saturating at 255
  u32 a, b;
} IrInst;

_Static_assert(sizeof(IrInst) == 12, "an instruction is 12 bytes");

typedef struct {
  u32 size;
  u32 align;
} IrSlot;

// Argument and result locations, for CALL, ARG and RET. A location word
// holds the kind in its low byte, a register in the next, and a stack offset
// or count in the high half; the word after it, aux, holds a size.
typedef enum {
  LOC_NONE,
  LOC_GPR,     // a scalar in xN
  LOC_FPR,     // a scalar in vN
  LOC_STACK,   // a scalar at the offset; aux: its size, 8 for a pointer
  LOC_GPR_AGG, // aux bytes of an aggregate at the address, in xN onwards
  LOC_FPR_AGG, // count floats of aux bytes each, in vN onwards
  LOC_STACK_AGG, // aux bytes of an aggregate, copied to the offset
  LOC_X8,      // the address where a large result goes
} IrLocKind;

static inline u32 ir_loc(IrLocKind kind, u32 reg, u32 high) {
  return (u32)kind | (reg << 8) | (high << 16);
}
#define IR_LOC_KIND(w) ((w)&0xFF)
#define IR_LOC_REG(w) (((w) >> 8) & 0xFF)
#define IR_LOC_HIGH(w) ((w) >> 16)

// A call's extra words: the argument count, then for each argument its
// value, location and aux; then the result's location, aux and the address
// an aggregate result goes to, or 0. RET's: the location, aux and value.

typedef struct {
  Buf insts;  // IrInst
  Buf locs;   // u32 per instruction
  Buf extra;  // u32
  Buf blocks; // u32: block id → its BLOCK instruction, or UINT32_MAX
  Buf slots;  // IrSlot
  bool open;  // the current block has no terminator yet
  u32 loc;    // the location new instructions get
  u32 cur_block; // the block being filled
} IrFunc;

#define IR_RESERVE ((u64)1 << 32)

static void ir_init(IrFunc *f) {
  BufInit(&f->insts, IR_RESERVE);
  BufInit(&f->locs, IR_RESERVE);
  BufInit(&f->extra, IR_RESERVE);
  BufInit(&f->blocks, IR_RESERVE);
  BufInit(&f->slots, IR_RESERVE);
}

static inline IrInst *ir_insts(const IrFunc *f) {
  return (IrInst *)(void *)f->insts.data;
}

static inline u32 ir_count(const IrFunc *f) {
  return (u32)(f->insts.len / sizeof(IrInst));
}

static inline u32 *ir_extra(const IrFunc *f) {
  return (u32 *)(void *)f->extra.data;
}

static inline u32 *ir_blocks(const IrFunc *f) {
  return (u32 *)(void *)f->blocks.data;
}

static inline u32 ir_block_count(const IrFunc *f) {
  return (u32)(f->blocks.len / 4);
}

static inline IrSlot *ir_slots(const IrFunc *f) {
  return (IrSlot *)(void *)f->slots.data;
}

static inline bool ir_is_term(u8 op) {
  return op == IR_RET || op == IR_BR || op == IR_CBR || op == IR_SWITCH ||
         op == IR_TRAP || op == IR_IJMP;
}

static inline void ir_use(IrFunc *f, u32 v) {
  if (v != 0) {
    IrInst *x = &ir_insts(f)[v];
    if (x->uses < 255) {
      x->uses++;
    }
  }
}

static u32 ir_block_new(IrFunc *f) {
  u32 none = UINT32_MAX;
  BufAppend(&f->blocks, &none, 4);
  return ir_block_count(f) - 1;
}

static u32 ir_raw(IrFunc *f, u8 op, u8 ty, u8 flags, u32 a, u32 b) {
  IrInst x = {.op = op, .ty = ty, .flags = flags, .a = a, .b = b};
  u32 v = ir_count(f);
  BufAppend(&f->insts, &x, sizeof(x));
  BufAppend(&f->locs, &f->loc, 4);
  return v;
}

// Starts block id here; a block left open falls through to it
static void ir_place(IrFunc *f, u32 id) {
  if (f->open) {
    ir_raw(f, IR_BR, IR_VOID, 0, id, 0);
  }
  ir_blocks(f)[id] = ir_raw(f, IR_BLOCK, IR_VOID, 0, id, 0);
  f->open = true;
  f->cur_block = id;
}

// Appends an instruction and returns its value. After a terminator, the
// code that follows is unreachable and gets a block of its own.
static u32 ir_emit(IrFunc *f, u8 op, u8 ty, u8 flags, u32 a, u32 b) {
  if (!f->open) {
    ir_place(f, ir_block_new(f));
  }
  u8 uses = IR_OPERANDS[op];
  if (uses & 1) {
    ir_use(f, a);
  }
  if (uses & 2) {
    ir_use(f, b);
  }
  u32 v = ir_raw(f, op, ty, flags, a, b);
  if (ir_is_term(op)) {
    f->open = false;
  }
  return v;
}

// Appends n words to the extra array and returns where they start
static u32 ir_extra_add(IrFunc *f, const u32 *w, u32 n) {
  u32 at = (u32)(f->extra.len / 4);
  BufAppend(&f->extra, w, (u64)n * 4);
  return at;
}

static u32 ir_slot(IrFunc *f, u64 size, u32 align) {
  if (align < 1) {
    align = 1;
  }
  IrSlot s = {.size = (u32)(size ? size : 1), .align = align};
  BufAppend(&f->slots, &s, sizeof(s));
  return (u32)(f->slots.len / sizeof(IrSlot)) - 1;
}

// Starts a function: instruction 0 is the NOP that stands for no value,
// block 0 the entry
static void ir_begin(IrFunc *f, u32 loc) {
  BufReset(&f->insts);
  BufReset(&f->locs);
  BufReset(&f->extra);
  BufReset(&f->blocks);
  BufReset(&f->slots);
  f->loc = loc;
  f->open = false;
  u32 zero = 0;
  BufAppend(&f->extra, &zero, 4); // extra index 0 means none
  ir_raw(f, IR_NOP, IR_VOID, 0, 0, 0);
  ir_place(f, ir_block_new(f));
}

static u32 ir_const(IrFunc *f, u8 ty, u64 bits) {
  return ir_emit(f, IR_CONST, ty, 0, (u32)bits, (u32)(bits >> 32));
}

static u32 ir_br(IrFunc *f, u32 block) {
  return ir_emit(f, IR_BR, IR_VOID, 0, block, 0);
}

static void ir_cbr(IrFunc *f, u32 cond, u32 t, u32 e) {
  u32 w[2] = {t, e};
  ir_emit(f, IR_CBR, IR_VOID, 0, cond, ir_extra_add(f, w, 2));
}

static inline u64 ir_bits(const IrInst *x) {
  return (u64)x->a | ((u64)x->b << 32);
}

// --------------------------------------
// Output object

typedef enum {
  SEC_TEXT,    // __TEXT,__text
  SEC_CONST,   // __TEXT,__const: read-only data with no relocations
  SEC_CSTRING, // __TEXT,__cstring: string literals
  SEC_DATA,    // __DATA,__data
  SEC_DCONST,  // __DATA,__const: read-only data with relocations
  SEC_TVARS,   // __DATA,__thread_vars: thread-local variables' descriptors
  SEC_TDATA,   // __DATA,__thread_data: their initial values
  SEC_BSS,     // __DATA,__bss: zero-filled
  SEC_TBSS,    // __DATA,__thread_bss: zero-filled initial values
  SEC_COUNT,
} ObjSection;

// Whether a section is zero-filled: sized, with no bytes
static inline bool obj_zerofill(u32 sec) {
  return sec == SEC_BSS || sec == SEC_TBSS;
}

typedef enum {
  RL_BRANCH26,
  RL_PAGE21,
  RL_PAGEOFF12,
  RL_GOT_PAGE21,
  RL_GOT_PAGEOFF12,
  RL_ABS64,
  RL_TLV_PAGE21,    // a thread-local variable's descriptor, through the
  RL_TLV_PAGEOFF12, // linker's table of them
} ObjRelocKind;

typedef struct {
  u32 offset;
  u32 sym;
  i32 addend;
  u8 kind;
} ObjReloc;

enum {
  SYM_DEFINED = 1 << 0,
  SYM_EXTERN = 1 << 1,   // visible to other objects
  SYM_WEAK = 1 << 2,
  SYM_HIDDEN = 1 << 3,   // private extern
  SYM_USED = 1 << 4,     // referenced: an undefined one goes in the table
  SYM_TENTATIVE = 1 << 5, // only a tentative definition so far
  SYM_FUNC = 1 << 6,
  SYM_KEEP = 1 << 7, // kept even if nothing refers to it: the used attribute
};

typedef struct {
  u32 name;  // offset in names, of a NUL-terminated string
  u32 value; // offset in its section
  u8 sec;
  u8 flags;
  u16 align; // a tentative definition's
  u32 size;  // a tentative definition's
} ObjSym;

typedef struct {
  u32 sym;
  u32 start; // in text
  u32 len;
} ObjUnwind;

typedef struct {
  Buf bytes[SEC_COUNT];
  Buf relocs[SEC_COUNT];
  u32 align[SEC_COUNT];
  u64 zero_size[SEC_COUNT]; // of the zero-filled sections
  Buf syms;   // ObjSym; symbol 0 is unused
  Buf names;  // NUL-terminated strings
  Buf unwind; // ObjUnwind
  u32 anon;   // counts local symbols made up for literals
} Obj;

static void obj_init(Obj *o) {
  for (u32 s = 0; s < SEC_COUNT; s++) {
    BufInit(&o->bytes[s], (u64)1 << 34);
    BufInit(&o->relocs[s], (u64)1 << 32);
  }
  BufInit(&o->syms, (u64)1 << 32);
  BufInit(&o->names, (u64)1 << 32);
  BufInit(&o->unwind, (u64)1 << 30);
}

static void obj_reset(Obj *o) {
  for (u32 s = 0; s < SEC_COUNT; s++) {
    BufReset(&o->bytes[s]);
    BufReset(&o->relocs[s]);
    o->align[s] = 1;
  }
  o->align[SEC_TEXT] = 4;
  memset(o->zero_size, 0, sizeof(o->zero_size));
  BufReset(&o->syms);
  BufReset(&o->names);
  BufReset(&o->unwind);
  ObjSym none = {0};
  BufAppend(&o->syms, &none, sizeof(none));
  BufAppend(&o->names, "", 1);
  o->anon = 0;
}

static inline ObjSym *obj_sym(const Obj *o, u32 s) {
  return &((ObjSym *)(void *)o->syms.data)[s];
}

static inline u32 obj_sym_count(const Obj *o) {
  return (u32)(o->syms.len / sizeof(ObjSym));
}

static inline const char *obj_sym_name(const Obj *o, u32 s) {
  return (const char *)o->names.data + obj_sym(o, s)->name;
}

// The length of a symbol's name: names are stored in the order symbols are made
static inline u32 obj_sym_name_len(const Obj *o, u32 s) {
  u32 end = s + 1 < obj_sym_count(o) ? obj_sym(o, s + 1)->name : (u32)o->names.len;
  return end - obj_sym(o, s)->name - 1;
}

// A new symbol named by the n bytes at name; flags as above
static u32 obj_sym_new(Obj *o, const char *name, u32 n, u8 flags) {
  ObjSym s = {.name = (u32)o->names.len, .flags = flags};
  BufAppend(&o->names, name, n);
  BufAppend(&o->names, "", 1);
  BufAppend(&o->syms, &s, sizeof(s));
  return obj_sym_count(o) - 1;
}

// A new symbol named prefix then the n bytes at name
static u32 obj_sym_new2(Obj *o, const char *prefix, u32 plen, const u8 *name, u32 n, u8 flags) {
  ObjSym s = {.name = (u32)o->names.len, .flags = flags};
  BufAppend(&o->names, prefix, plen);
  BufAppend(&o->names, name, n);
  BufAppend(&o->names, "", 1);
  BufAppend(&o->syms, &s, sizeof(s));
  return obj_sym_count(o) - 1;
}

// A local symbol for a literal or a static local, named prefix.N
static u32 obj_sym_anon(Obj *o, const char *prefix) {
  char name[96];
  int n = snprintf(name, sizeof(name), "%s.%u", prefix, o->anon++);
  return obj_sym_new(o, name, (u32)n, 0);
}

// Pads section sec to align and returns its size
static u32 obj_align(Obj *o, ObjSection sec, u32 align) {
  if (align > o->align[sec]) {
    o->align[sec] = align;
  }
  if (obj_zerofill(sec)) {
    o->zero_size[sec] = (o->zero_size[sec] + align - 1) & ~(u64)(align - 1);
    return (u32)o->zero_size[sec];
  }
  Buf *b = &o->bytes[sec];
  while (b->len & (align - 1)) {
    BufAppend(b, sec == SEC_TEXT ? "\0" : "\0", 1);
  }
  return (u32)b->len;
}

// The size of section sec
static u64 obj_size(const Obj *o, u32 sec) {
  return obj_zerofill(sec) ? o->zero_size[sec] : o->bytes[sec].len;
}

// Drops the functions no other object can see that nothing kept refers to,
// as static inline functions from headers mostly are: they would refer to
// what the program may not have. Functions sit one after another in the
// text section, each with its unwind entry, and refer to each other only
// through relocations, so dropping one moves those after it down.
static void obj_drop_unused(Obj *o) {
  u32 nf = (u32)(o->unwind.len / sizeof(ObjUnwind));
  if (nf == 0) {
    return;
  }
  ObjUnwind *u = (ObjUnwind *)(void *)o->unwind.data;
  u32 ns = obj_sym_count(o);
  // fn[s]: the function symbol s defines, plus 1; live[k]: function k is kept
  Buf tmp;
  BufInit(&tmp, (u64)1 << 32);
  u32 *fn = (u32 *)BufExtend(&tmp, (u64)ns * 4);
  memset(fn, 0, (u64)ns * 4);
  u32 *live = (u32 *)BufExtend(&tmp, (u64)nf * 4);
  u32 *work = (u32 *)BufExtend(&tmp, (u64)nf * 4);
  u32 nwork = 0;
  for (u32 k = 0; k < nf; k++) {
    fn[u[k].sym] = k + 1;
    const ObjSym *x = obj_sym(o, u[k].sym);
    bool visible = (x->flags & SYM_EXTERN) && !((x->flags & SYM_WEAK) && (x->flags & SYM_HIDDEN));
    live[k] = visible || (x->flags & SYM_KEEP);
    if (live[k]) {
      work[nwork++] = k;
    }
  }
  // What the data refers to is kept
  for (u32 sec = 0; sec < SEC_COUNT; sec++) {
    if (sec == SEC_TEXT) {
      continue;
    }
    const ObjReloc *r = (const ObjReloc *)(void *)o->relocs[sec].data;
    for (u32 j = 0; j < (u32)(o->relocs[sec].len / sizeof(ObjReloc)); j++) {
      u32 k = fn[r[j].sym];
      if (k != 0 && !live[k - 1]) {
        live[k - 1] = 1;
        work[nwork++] = k - 1;
      }
    }
  }
  // And what kept functions refer to. Text relocations come in the order of
  // the functions, so each function's are found by a binary search.
  const ObjReloc *tr = (const ObjReloc *)(void *)o->relocs[SEC_TEXT].data;
  u32 ntr = (u32)(o->relocs[SEC_TEXT].len / sizeof(ObjReloc));
  while (nwork > 0) {
    u32 k = work[--nwork];
    u32 lo = 0, hi = ntr;
    while (lo < hi) {
      u32 mid = (lo + hi) / 2;
      if (tr[mid].offset < u[k].start) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    for (u32 j = lo; j < ntr && tr[j].offset < u[k].start + u[k].len; j++) {
      u32 t = fn[tr[j].sym];
      if (t != 0 && !live[t - 1]) {
        live[t - 1] = 1;
        work[nwork++] = t - 1;
      }
    }
  }
  u32 dead = 0;
  for (u32 k = 0; k < nf; k++) {
    dead += !live[k];
  }
  if (dead == 0) {
    BufRelease(&tmp);
    return;
  }
  // Moves the kept code down, with its relocations, symbols and unwind
  // entries
  u8 *text = o->bytes[SEC_TEXT].data;
  u32 at = 0, nu = 0, nr = 0, j = 0;
  ObjReloc *wr = (ObjReloc *)(void *)o->relocs[SEC_TEXT].data;
  for (u32 k = 0; k < nf; k++) {
    ObjUnwind f = u[k];
    u32 end = f.start + f.len;
    if (!live[k]) {
      ObjSym *x = obj_sym(o, f.sym);
      x->flags &= (u8) ~(SYM_DEFINED | SYM_USED);
      x->sec = 0;
      while (j < ntr && tr[j].offset < end) {
        j++;
      }
      continue;
    }
    while (j < ntr && tr[j].offset < end) {
      ObjReloc r = tr[j++];
      r.offset = r.offset - f.start + at;
      wr[nr++] = r;
    }
    memmove(text + at, text + f.start, f.len);
    obj_sym(o, f.sym)->value = at;
    f.start = at;
    u[nu++] = f;
    at += f.len;
  }
  o->bytes[SEC_TEXT].len = at;
  o->relocs[SEC_TEXT].len = (u64)nr * sizeof(ObjReloc);
  o->unwind.len = (u64)nu * sizeof(ObjUnwind);
  // Undefined symbols only the dropped code used leave the table
  for (u32 s = 1; s < ns; s++) {
    ObjSym *x = obj_sym(o, s);
    if (!(x->flags & SYM_DEFINED)) {
      x->flags &= (u8)~SYM_USED;
    }
  }
  for (u32 sec = 0; sec < SEC_COUNT; sec++) {
    const ObjReloc *r = (const ObjReloc *)(void *)o->relocs[sec].data;
    for (u32 i = 0; i < (u32)(o->relocs[sec].len / sizeof(ObjReloc)); i++) {
      obj_sym(o, r[i].sym)->flags |= SYM_USED;
    }
  }
  BufRelease(&tmp);
}

// Defines symbol s at the current end of sec, after aligning it
static u32 obj_define(Obj *o, u32 s, ObjSection sec, u32 align) {
  u32 at = obj_align(o, sec, align);
  ObjSym *x = obj_sym(o, s);
  x->sec = (u8)(sec + 1);
  x->value = at;
  x->flags |= SYM_DEFINED;
  x->flags &= (u8)~SYM_TENTATIVE;
  return at;
}

static void obj_reloc(Obj *o, ObjSection sec, u32 offset, u32 sym, i32 addend, u8 kind) {
  ObjReloc r = {.offset = offset, .sym = sym, .addend = addend, .kind = kind};
  BufAppend(&o->relocs[sec], &r, sizeof(r));
  obj_sym(o, sym)->flags |= SYM_USED;
}

// --------------------------------------
// Printing, for --fastcc-ir and tests

static const char *const IR_TYPE_NAMES[] = {"void", "i32", "i64", "f32", "f64"};
static const char *const IR_COND_NAMES[] = {"eq", "ne", "slt", "sle", "sgt",
                                            "sge", "ult", "ule", "ugt", "uge"};

static void ir_printf(Buf *out, const char *fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  if (n > 0) {
    BufAppend(out, line, (u64)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
  }
}

static void ir_print_loc(Buf *out, const u32 *e) {
  u32 w = e[0];
  static const char *const kinds[] = {"none", "x", "v", "stack", "xagg", "vagg", "sagg", "x8"};
  u32 k = IR_LOC_KIND(w);
  ir_printf(out, " %s%u/%u:%u", k < 8 ? kinds[k] : "?", IR_LOC_REG(w), IR_LOC_HIGH(w), e[1]);
}

static void ir_print(const IrFunc *f, const Obj *o, const char *name, Buf *out) {
  ir_printf(out, "func %s\n", name);
  const IrSlot *slots = ir_slots(f);
  for (u32 s = 0; s < (u32)(f->slots.len / sizeof(IrSlot)); s++) {
    ir_printf(out, "  slot %u: %u align %u\n", s, slots[s].size, slots[s].align);
  }
  const IrInst *xs = ir_insts(f);
  const u32 *e = ir_extra(f);
  for (u32 i = 1; i < ir_count(f); i++) {
    const IrInst *x = &xs[i];
    if (x->op == IR_BLOCK) {
      ir_printf(out, "b%u:\n", x->a);
      continue;
    }
    if (x->ty != IR_VOID) {
      ir_printf(out, "  %%%u = %s %s", i, IR_TYPE_NAMES[x->ty], IR_NAMES[x->op]);
    } else {
      ir_printf(out, "  %s", IR_NAMES[x->op]);
    }
    switch (x->op) {
    case IR_CONST:
      ir_printf(out, " %lld", (long long)ir_bits(x));
      break;
    case IR_SYM:
      ir_printf(out, " %s%+d", o ? obj_sym_name(o, x->a) : "?", (i32)x->b);
      break;
    case IR_TLS:
      ir_printf(out, " %s", o ? obj_sym_name(o, x->a) : "?");
      break;
    case IR_SLOT:
      ir_printf(out, " slot%u", x->a);
      break;
    case IR_BR:
    case IR_BLOCKADDR:
      ir_printf(out, " b%u", x->a);
      break;
    case IR_CBR:
      ir_printf(out, " %%%u b%u b%u", x->a, e[x->b], e[x->b + 1]);
      break;
    case IR_CMP:
    case IR_FCMP:
      ir_printf(out, " %s %s %%%u, %%%u", IR_COND_NAMES[x->flags], IR_TYPE_NAMES[x->ty], x->a, x->b);
      break;
    case IR_LOAD:
    case IR_STORE:
      ir_printf(out, ".%u%s %%%u", 8u << (x->flags & MW_SIZE),
                (x->flags & MW_SIGNED) ? "s" : "", x->a);
      if (x->op == IR_STORE) {
        ir_printf(out, ", %%%u", x->b);
      }
      break;
    case IR_COPY:
      ir_printf(out, " %%%u, %%%u, %u", x->a, e[x->b], e[x->b + 1]);
      break;
    case IR_ZERO:
      ir_printf(out, " %%%u, %u", x->a, x->b);
      break;
    case IR_ARG:
      ir_print_loc(out, (const u32[]){x->a, 0});
      if (x->b) {
        ir_printf(out, " -> %%%u", x->b);
      }
      break;
    case IR_CALL: {
      u32 n = e[x->b];
      ir_printf(out, " %%%u (", x->a);
      for (u32 k = 0; k < n; k++) {
        ir_printf(out, "%s%%%u", k ? ", " : "", e[x->b + 1 + 3 * k]);
        ir_print_loc(out, &e[x->b + 2 + 3 * k]);
      }
      ir_printf(out, ") ->");
      ir_print_loc(out, &e[x->b + 1 + 3 * n]);
      break;
    }
    case IR_RET:
      if (x->b) {
        ir_print_loc(out, &e[x->b]);
        ir_printf(out, " %%%u", e[x->b + 2]);
      }
      break;
    case IR_SWITCH: {
      u32 n = e[x->b];
      ir_printf(out, " %%%u default b%u", x->a, e[x->b + 1]);
      for (u32 k = 0; k < n; k++) {
        const u32 *c = &e[x->b + 2 + 5 * k];
        i64 lo = (i64)((u64)c[0] | ((u64)c[1] << 32));
        i64 hi = (i64)((u64)c[2] | ((u64)c[3] << 32));
        ir_printf(out, ", %lld..%lld b%u", (long long)lo, (long long)hi, c[4]);
      }
      break;
    }
    default: {
      u8 uses = IR_OPERANDS[x->op];
      if (uses & 1) {
        ir_printf(out, " %%%u", x->a);
      } else if (x->a) {
        ir_printf(out, " %u", x->a);
      }
      if (uses & 2) {
        ir_printf(out, ", %%%u", x->b);
      } else if (x->b) {
        ir_printf(out, ", %u", x->b);
      }
      if (x->flags) {
        ir_printf(out, " [%u]", x->flags);
      }
      break;
    }
    }
    ir_printf(out, "\n");
  }
}
