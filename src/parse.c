/*
 * parse.c is the parser: it reads the preprocessor's tokens, resolves names
 * and checks types, one top-level declaration at a time. For now it ends
 * there, as -fsyntax-only does; IR comes next, built by these same
 * functions, as VISION.md describes.
 *
 * Tokens
 *
 * The parser pulls tokens from pp_next and keeps a few ahead, which is all C
 * needs: one token of lookahead, two for a label. Identifiers that are
 * keywords in the dialect become keyword tokens as they arrive: their payload
 * stays the identifier id, as spelled, and aux holds the canonical keyword,
 * so __inline__ and inline both read as ID_INLINE. Pragmas come as a line of
 * tokens starting with a # marked PP_PRAGMA; the parser runs the ones that
 * change code, such as #pragma pack, and drops the rest.
 *
 * Names
 *
 * Each namespace is a flat array indexed by identifier id: one for ordinary
 * identifiers, one for tags. An entry is the index of the declaration the
 * name means in the current scope. Binding a name records its previous entry
 * in an undo log, and leaving a scope restores the entries its part of the
 * log recorded, so a lookup is one load and a scope costs only what it
 * declares. The arrays are reserved for every identifier id and touched
 * sparsely; the operating system backs only the pages used.
 *
 * Expressions
 *
 * Parsing an expression returns an Operand: its type and what is known about
 * its value. A value known when parsing, an integer, a floating value or an
 * address such as &x + 4, is folded as it is built, so array sizes, case
 * labels, enumerators and static initializers need no separate evaluator.
 *
 * Diagnostics
 *
 * Errors are reported where Clang reports them, with Clang's severity, so
 * that the two compilers can be compared over real projects; the wording is
 * our own. A token from a macro's body is reported at the invocation, one
 * from a macro argument where the argument was written, which is the
 * location each token already carries.
 */

// --------------------------------------
// Tokens

// A token kind past the preprocessor's: an identifier that is a keyword
enum { PS_TOK_KW = PP_TOK_KIND_COUNT };

_Static_assert(PS_TOK_KW < 256, "token kinds fit in a byte");

#define PS_LOOK 8 // tokens read ahead, a power of 2
#define PS_ERROR_LIMIT 20
#define PS_NAMES_RESERVE ((u64)IDENT_MAX * 4)
#define PS_BUF_RESERVE ((u64)1 << 32)
#define PS_GEN_RESERVE ((u64)1 << 30)

// --------------------------------------
// Declarations

typedef enum {
  DK_NONE,
  DK_VAR,
  DK_FUNC,
  DK_TYPEDEF,
  DK_ENUM_CONST,
  DK_PARAM,
} DeclKind;

typedef enum {
  SC_NONE,
  SC_TYPEDEF,
  SC_EXTERN,
  SC_STATIC,
  SC_AUTO,
  SC_REGISTER,
  SC_PRIVATE_EXTERN,
} StorageClass;

enum {
  DF_DEFINED = 1 << 0,  // a function with a body, a variable with an initializer
  DF_INLINE = 1 << 1,
  DF_IMPLICIT = 1 << 2, // a function called before any declaration
  DF_BUILTIN = 1 << 3,  // a builtin function, declared on first use
  DF_TENTATIVE = 1 << 4,
  DF_OVERLOADABLE = 1 << 5,
  DF_UNAVAILABLE = 1 << 6,
  DF_THREAD = 1 << 7,
  DF_INVALID = 1 << 8, // its type had an error: uses of it say nothing more
  DF_CONST_INIT = 1 << 9, // a const integer with a constant initializer
  DF_CONST_WIDE = 1 << 10, // and its value is in Parser.wide_consts
};

typedef enum {
  LINK_NONE,
  LINK_INTERNAL,
  LINK_EXTERNAL,
} Linkage;

typedef struct {
  u32 name;
  TypeId type;
  u32 loc;
  u8 kind;
  u8 storage;
  u8 linkage;
  u8 spare8;
  u16 flags;
  u32 depth;  // the scope it was declared in
  u32 shadow; // the declaration the name meant before it
  i64 value;  // an enumerator's value, a DF_CONST_INIT object's, or with
              // DF_CONST_WIDE its index in Parser.wide_consts
  u32 builtin; // a builtin function's index in PS_BUILTINS, plus 1
  u32 spare;   // code generation: an automatic object's slot or a static
               // local's symbol, plus 1
} Decl;

// Decl.spare8: what code generation needs from a function's declarations
enum {
  PS_DECL_EXTDEF = 1 << 0, // one without inline, or with extern: an external
                           // definition
  PS_DECL_WEAK = 1 << 1,
  PS_DECL_USED = 1 << 2, // the used attribute
};

typedef struct {
  TypeId type;
  u32 name;
  u32 loc;
  u32 depth;
  u32 shadow;
} TagBind;

typedef struct {
  u32 name;
  u32 prev;
  u32 ns; // 0: ordinary, 1: tag
} Undo;

// A label in the function being parsed
typedef struct {
  u32 loc;      // where it was defined, or first used
  bool defined;
  bool used;
  u32 block;    // the IR block it starts, plus 1
  u32 sym;      // the symbol its address is taken through, plus 1
} Label;

// --------------------------------------
// Attributes

enum {
  AT_PACKED = 1 << 0,
  AT_TRANSPARENT_UNION = 1 << 1,
  AT_NORETURN = 1 << 2,
  AT_OVERLOADABLE = 1 << 3,
  AT_UNAVAILABLE = 1 << 4,
  AT_ALIGNED = 1 << 5, // an aligned attribute or _Alignas was seen
  AT_WEAK = 1 << 6,
  AT_MAY_ALIAS = 1 << 7,
  AT_ANY = 1 << 8, // any attribute at all
  AT_GNU_INLINE = 1 << 9,
  AT_USED = 1 << 10, // kept in the object though nothing refers to it
};

typedef struct {
  u32 flags;
  u32 aligned;     // bytes
  u32 vector_size; // bytes
  u32 ext_vector;  // elements
  u8 mode;         // a PsMode
  u32 cleanup;     // the cleanup function's identifier
} Attrs;

typedef enum {
  MODE_NONE,
  MODE_QI,
  MODE_HI,
  MODE_SI,
  MODE_DI,
  MODE_TI,
  MODE_SF,
  MODE_DF,
  MODE_WORD,
  MODE_POINTER,
} PsMode;

// --------------------------------------
// Operands

typedef enum {
  OK_ERROR, // an error was reported: nothing more is said about it
  OK_RVAL,  // a value known only when the program runs
  OK_LVAL,  // an object or a function; sym and v.i give its address if known
  OK_CONST, // an arithmetic value known now: v.i, v.u or v.f
  OK_ADDR,  // a pointer whose value is known now: sym and the offset v.i
} OperandKind;

enum {
  OF_ICE = 1 << 0,       // an integer constant expression in C's terms
  OF_ADDR_KNOWN = 1 << 1, // an lvalue whose address is known now
  OF_BITFIELD = 1 << 2,
  OF_STRING = 1 << 3,    // a string literal
  OF_ANY = 1 << 4,       // from something not modelled: converts silently
  OF_NPC = 1 << 5,       // a null pointer constant
  OF_REGISTER = 1 << 6,  // an lvalue declared register
  OF_PAREN = 1 << 7,     // in parentheses
  OF_RUNTIME = 1 << 8,   // depends on what an object holds or a call returns
  OF_WIDE = 1 << 9,      // a 128-bit constant whose high half is hi
};

typedef struct {
  TypeId type;
  u8 kind;
  u8 bit_width;
  u16 flags;
  u32 sym; // an address's symbol: a declaration index, or 0 for an absolute
           // address, or PS_SYM_ANON and an object symbol
  union {
    i64 i;
    u64 u;
    double f;
  } v;
  i64 hi;  // a 128-bit constant's high half, when OF_WIDE: else v.i's sign
  u32 loc; // where the expression starts
  u32 decl; // the declaration an identifier named, or 0
  u32 val;  // its IR, as ps_val describes
  u8 bit_off;  // a bit-field's bit in its storage unit
  u8 bit_unit; // a bit-field's storage unit, in bytes
} Operand;

// A 128-bit constant's value
static u128 ps_const128(const Operand *op) {
  i64 hi = (op->flags & OF_WIDE) ? op->hi : (op->v.i < 0 ? -1 : 0);
  return ((u128)(u64)hi << 64) | op->v.u;
}

// Stores a 128-bit constant's value
static void ps_set128(Operand *op, u128 v) {
  op->v.u = (u64)v;
  op->hi = (i64)(u64)(v >> 64);
  if (op->hi == (op->v.i < 0 ? -1 : 0)) {
    op->flags &= (u16)~OF_WIDE;
  } else {
    op->flags |= OF_WIDE;
  }
}

// --------------------------------------
// The parser

// A scope's place in the undo log, and the switch or loop it is in
typedef struct {
  u32 undo;
  u32 kind;
} Scope;

typedef struct {
  u32 start;  // first case value in cases
  bool has_default;
  TypeId type; // the controlling expression's promoted type
  u32 dflt;    // the default label's block
} SwitchCtx;

// The object an initializer is filling, for code generation
typedef struct {
  bool on;         // writing or storing what the initializer gives
  bool is_static;  // into p->data; otherwise stores into slot
  bool saved_emit;
  u32 slot;
  u64 data_start;  // where the object starts in p->data
  u64 reloc_start; // its first relocation in p->data_relocs
  u64 base;        // the offset of the braced list being parsed
  u64 cur;         // the offset of the next scalar, from base
  const Field *field; // the bit-field the next scalar goes to, or NULL
  u32 bit_back;    // how far before the field its storage unit starts
  u8 bit_off, bit_unit;
  u32 zero;        // the ZERO that clears the automatic object
} PsInit;

typedef struct {
  PP *pp;
  TypeTable tt;
  const Target *target;
  KeywordTable kw;
  Dialect dialect;
  LitConfig lits;
  const IdentTable *idents;

  // Tokens
  PPToken tok;   // the current token
  PPToken prev;  // the one before it
  PPToken look[PS_LOOK];
  u32 look_head, look_count;
  bool stop;     // too many errors, or the preprocessor's fatal error
  u32 errors;

  // Names
  u32 *ord;  // ordinary namespace: identifier id to declaration index
  u32 *tags; // tag namespace: identifier id to tag binding index
  Label *labels; // labels of the function being parsed, by identifier id
  Buf decls;  // Decl, index 0 unused
  Buf tagbs;  // TagBind, index 0 unused
  Buf undo;   // Undo
  Buf scopes; // Scope
  Buf label_ids; // u32: labels touched in this function
  u32 depth;  // 0: file scope

  // Declarations being parsed
  Buf params;  // u32 pairs of parameter type and declaration, for declarators
  Buf derivs;  // PsDeriv, for declarators
  Buf drafts;  // FieldDraft, for record bodies
  Buf cases;   // i64 pairs of case ranges, for switches
  Buf switches; // SwitchCtx
  Buf strings;  // string literal bytes, scratch
  Buf str_parts; // const u8 *: the spellings of a literal's pieces, scratch
  Buf wide_consts; // u128: the values of const objects too wide for Decl.value
  Buf scratch;  // literal decoding

  // The function being parsed
  TypeId fn_ret;
  u32 fn_decl;
  bool in_fn;
  bool in_block; // a block literal's body: returns are not checked
  bool implicit_pending; // the next declarator's type has no specifier
  bool invalid_pending;  // the next declarator's specifiers had an error
  bool init_const;       // the last scalar initializer was a constant
  u128 init_value;       // and its value
  bool maybe_cast;       // the next primary starts a parenthesized expression
  u32 typos;             // typo corrections tried, which Clang caps at 50
  u32 typo_failed;       // where the last one failed: it is not tried again
  u32 loops;    // loops around the statement being parsed
  u32 breaks;   // loops and switches around it

  // #pragma pack
  u32 pack;     // bytes, or 0
  u32 pack_stack[64];
  u32 pack_depth;

  Buf builtin_names; // u32: builtins bound at file scope without an undo
  Buf implicits;     // u32: implicitly declared functions, which Clang
                     // remembers at file scope when their block ends
  bool last_dropped;
  // Tokens are pulled from the preprocessor in batches when timed, so that
  // the clock is read twice a batch
  bool timed;
  u64 pp_ns;
  PPToken *batch;
  u32 batch_pos, batch_len;
  bool batch_eof;
  u32 stmt_expr_depth;
  Operand stmt_expr_last; // the last expression statement's value, in ({ })

  // Code generation, when there is an output object
  Obj *obj;
  Obj own_obj;
  IrFunc ir;
  A64 a64;
  bool emit;      // making instructions
  bool gen_fn;    // the function being parsed is being compiled
  bool fn_is_main;
  u32 *syms;      // identifier id to the object symbol of the name
  Buf sym_names;  // u32: identifiers with an entry in syms
  Buf call_args;  // Operand pairs of the calls being parsed: before and
                  // after lvalue conversion
  Buf call_words; // u32: a call's lowered arguments
  Buf data;       // static data being written
  Buf data_relocs; // PsReloc
  Buf tentatives; // u32: declarations of tentative definitions
  Buf label_syms; // u32 pairs: a label's symbol and block
  Buf case_blocks; // u32 per case range: its block
  Buf asm_label;  // the asm label of the declarator being declared
  u32 tlv_boot;   // the symbol of the runtime's thread-local setup, or 0
  u32 rt_syms[12]; // the runtime's 128-bit integer functions' symbols, plus
                   // 1, or 0
  bool tls_def;   // the static object being defined is a thread-local's
  PsInit init;
  u32 brk, cont;  // where break and continue go
  u32 ret_slot;   // the slot holding the address of a big result
  u32 va_named;   // stack bytes of named parameters, for va_start
  Buf *print_ir;  // --fastcc-ir: where IR text goes
} Parser;

// --------------------------------------
// Tokens

static inline bool ps_is(const Parser *p, u8 kind) {
  return p->tok.kind == kind;
}

static inline bool ps_is_kw(const Parser *p, u32 kw) {
  return p->tok.kind == PS_TOK_KW && p->tok.aux == kw;
}

static void ps_pragma(Parser *p, PPToken *line, u32 n);

#define PS_BATCH 256

// The preprocessor's next token
static void ps_pull(Parser *p, PPToken *t) {
  if (!p->timed) {
    pp_next(p->pp, t);
    return;
  }
  if (p->batch_pos == p->batch_len) {
    if (p->batch_eof) {
      t->kind = PP_TOK_EOF;
      return;
    }
    u64 t0 = platform_time_ns();
    u32 n = 0;
    while (n < PS_BATCH) {
      pp_next(p->pp, &p->batch[n]);
      if (p->batch[n++].kind == PP_TOK_EOF) {
        p->batch_eof = true;
        break;
      }
    }
    p->pp_ns += platform_time_ns() - t0;
    p->batch_pos = 0;
    p->batch_len = n;
  }
  *t = p->batch[p->batch_pos++];
}

// The next token from the preprocessor, with keywords told apart and
// pragmas run
static void ps_fetch(Parser *p, PPToken *t) {
  for (;;) {
    if (p->stop) {
      t->kind = PP_TOK_EOF;
      return;
    }
    ps_pull(p, t);
    if (p->pp->fatal) {
      p->stop = true;
      t->kind = PP_TOK_EOF;
      return;
    }
    if (t->kind == TOK_IDENT && t->payload < ID_KEYWORD_END) {
      u8 kw = p->kw.of[t->payload];
      if (kw != KW_NONE) {
        t->kind = PS_TOK_KW;
        t->aux = kw;
      }
      return;
    }
    if (t->kind == TOK_HASH && (t->flags & PP_PRAGMA)) {
      PPToken line[64];
      u32 n = 0;
      for (;;) {
        PPToken x;
        ps_pull(p, &x);
        if (x.kind == PP_TOK_EOL || x.kind == PP_TOK_EOF) {
          break;
        }
        if (n < 64) {
          line[n++] = x;
        }
      }
      ps_pragma(p, line, n);
      continue;
    }
    if (t->kind == PP_TOK_ENTER || t->kind == PP_TOK_LEAVE ||
        t->kind == PP_TOK_EOL) {
      continue;
    }
    return;
  }
}

static void ps_advance(Parser *p) {
  p->prev = p->tok;
  if (p->look_count > 0) {
    p->tok = p->look[p->look_head];
    p->look_head = (p->look_head + 1) & (PS_LOOK - 1);
    p->look_count--;
  } else {
    ps_fetch(p, &p->tok);
  }
}

// The token k places after the current one, k >= 1
static const PPToken *ps_peek(Parser *p, u32 k) {
  while (p->look_count < k) {
    ps_fetch(p, &p->look[(p->look_head + p->look_count) & (PS_LOOK - 1)]);
    p->look_count++;
  }
  return &p->look[(p->look_head + k - 1) & (PS_LOOK - 1)];
}

static bool ps_accept(Parser *p, u8 kind) {
  if (p->tok.kind == kind) {
    ps_advance(p);
    return true;
  }
  return false;
}

static bool ps_accept_kw(Parser *p, u32 kw) {
  if (ps_is_kw(p, kw)) {
    ps_advance(p);
    return true;
  }
  return false;
}

// A token's length in the source, as written
static u32 ps_tok_len(const Parser *p, const PPToken *t) {
  if (t->kind == TOK_IDENT || t->kind == PS_TOK_KW) {
    return StrLen(ident_name(p->idents, t->payload));
  }
  if (t->kind >= TOK_LBRACKET && t->kind < TOK_KIND_COUNT) {
    if (t->payload == 1) {
      return (u32)strlen(lex_digraph_spelling(t->kind));
    }
    return pp_punct_len[t->kind];
  }
  if (t->kind == TOK_NUMBER || t->kind == TOK_CHAR || t->kind == TOK_STRING ||
      t->kind == TOK_OTHER) {
    u32 len;
    pp_spelling(p->pp, t, &len);
    return len;
  }
  return 0;
}

static u32 ps_root_expansion(const Parser *p, u32 e) {
  while (e != 0) {
    const PPExpansion *x = &PP_AT(p->pp->expansions, PPExpansion, e);
    if (x->parent == 0) {
      return e;
    }
    e = x->parent;
  }
  return 0;
}

// Where the token before the current one ends, as Clang finds it for an
// "expected ';'" error, or LEX_NONE if it has no such place: inside a macro
// expansion, but at its end
static u32 ps_prev_end(const Parser *p) {
  const PPToken *t = &p->prev;
  if (t->kind == PP_TOK_EOF) {
    return LEX_NONE;
  }
  if (t->expansion == 0) {
    return t->loc + ps_tok_len(p, t);
  }
  u32 root = ps_root_expansion(p, t->expansion);
  if (p->tok.expansion != 0 && ps_root_expansion(p, p->tok.expansion) == root &&
      p->tok.kind != PP_TOK_EOF) {
    return LEX_NONE;
  }
  const PPExpansion *x = &PP_AT(p->pp->expansions, PPExpansion, root);
  const PPMacro *m = pp_macro(p->pp, x->macro);
  if (x->end_loc == x->loc) {
    return x->loc + StrLen(ident_name(p->idents, m->name));
  }
  return x->end_loc + 1;
}

// --------------------------------------
// Diagnostics

static void ps_vdiag(Parser *p, u32 loc, const char *severity, const char *fmt,
                     va_list ap) {
  if (p->stop || p->pp->fatal_seen) {
    return; // after a fatal error, nothing more is reported
  }
  // The fatal error takes the place of the limit's last error, as in Clang
  if (severity[0] == 'e' && p->pp->errors >= PS_ERROR_LIMIT - 1) {
    pp_diag(p->pp, LEX_NONE, "fatal error", "too many errors emitted, stopping now");
    p->stop = true;
    return;
  }
  if (severity[0] == 'n' && p->last_dropped) {
    return; // the note of an error not shown
  }
  char msg[1024];
  vsnprintf(msg, sizeof(msg), fmt, ap);
  pp_diag(p->pp, loc, severity, "%s", msg);
  if (severity[0] == 'e') {
    p->errors++;
  }
}

static void ps_error(Parser *p, u32 loc, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  ps_vdiag(p, loc, "error", fmt, ap);
  va_end(ap);
}

static void ps_knr_error(Parser *p, u32 loc) {
  ps_error(p, loc, "a parameter list without types is only allowed in a function definition");
}


static void ps_note(Parser *p, u32 loc, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  ps_vdiag(p, loc, "note", fmt, ap);
  va_end(ap);
}

// Reports that what was expected is missing: after the previous token when
// that has a place, else at the current token, as Clang does
static void ps_expected_after(Parser *p, const char *what) {
  u32 end = ps_prev_end(p);
  ps_error(p, end != LEX_NONE ? end : p->tok.loc, "expected %s", what);
}

// Reports that what was expected is missing, at the current token
static void ps_expected(Parser *p, const char *what) {
  ps_error(p, p->tok.loc, "expected %s", what);
}

static const char *ps_name(const Parser *p, u32 id) {
  return (const char *)ident_name(p->idents, id);
}

// Formats a name for a message: identifiers are internal strings
#define PS_NAME(p, id) (int)StrLen(ident_name((p)->idents, (id))), ps_name((p), (id))

static const char *ps_type_str(Parser *p, TypeId t, char *buf, u32 cap) {
  type_print(&p->tt, p->idents, t, buf, cap);
  return buf;
}

// Expects a punctuator, reporting it missing after the previous token
static bool ps_expect(Parser *p, u8 kind) {
  if (ps_accept(p, kind)) {
    return true;
  }
  char what[16];
  snprintf(what, sizeof(what), "'%s'", TOK_SPELLINGS[kind]);
  ps_expected_after(p, what);
  return false;
}

// Skips tokens up to one of the kinds in stop, at bracket depth 0. Stops at
// the token without consuming it, unless consume.
static void ps_skip_until(Parser *p, u32 stop_mask, bool consume);

enum {
  SKIP_SEMI = 1 << 0,
  SKIP_RBRACE = 1 << 1,
  SKIP_RPAREN = 1 << 2,
  SKIP_COMMA = 1 << 3,
  SKIP_RBRACKET = 1 << 4,
  SKIP_LBRACE = 1 << 5,
};

static bool ps_skip_stop(const Parser *p, u32 mask) {
  switch (p->tok.kind) {
  case TOK_SEMI:
    return mask & SKIP_SEMI;
  case TOK_RBRACE:
    return mask & SKIP_RBRACE;
  case TOK_RPAREN:
    return mask & SKIP_RPAREN;
  case TOK_COMMA:
    return mask & SKIP_COMMA;
  case TOK_RBRACKET:
    return mask & SKIP_RBRACKET;
  case TOK_LBRACE:
    return mask & SKIP_LBRACE;
  default:
    return false;
  }
}

static void ps_skip_until(Parser *p, u32 mask, bool consume) {
  for (;;) {
    if (ps_is(p, PP_TOK_EOF)) {
      return;
    }
    if (ps_skip_stop(p, mask)) {
      if (consume) {
        ps_advance(p);
      }
      return;
    }
    switch (p->tok.kind) {
    case TOK_LPAREN:
      ps_advance(p);
      ps_skip_until(p, SKIP_RPAREN, true);
      break;
    case TOK_LBRACKET:
      ps_advance(p);
      ps_skip_until(p, SKIP_RBRACKET, true);
      break;
    case TOK_LBRACE:
      ps_advance(p);
      ps_skip_until(p, SKIP_RBRACE, true);
      break;
    case TOK_RPAREN:
    case TOK_RBRACKET:
    case TOK_RBRACE:
      // An unmatched closer: Clang stops at it too, unless at depth 0 it
      // is not wanted
      if (mask & (SKIP_RPAREN | SKIP_RBRACKET | SKIP_RBRACE)) {
        ps_advance(p);
        break;
      }
      if (p->tok.kind == TOK_RBRACE) {
        return;
      }
      ps_advance(p);
      break;
    default:
      ps_advance(p);
      break;
    }
  }
}

// --------------------------------------
// Names and scopes

static inline Decl *ps_decl(const Parser *p, u32 d) {
  return &((Decl *)(void *)p->decls.data)[d];
}

static inline TagBind *ps_tagb(const Parser *p, u32 t) {
  return &((TagBind *)(void *)p->tagbs.data)[t];
}

static u32 ps_new_decl(Parser *p, Decl d) {
  u32 index = (u32)(p->decls.len / sizeof(Decl));
  BufAppend(&p->decls, &d, sizeof(d));
  return index;
}

static void ps_bind(Parser *p, u32 ns, u32 name, u32 index) {
  u32 *table = ns == 0 ? p->ord : p->tags;
  Undo u = {.name = name, .prev = table[name], .ns = ns};
  BufAppend(&p->undo, &u, sizeof(u));
  table[name] = index;
}

static void ps_scope_push(Parser *p, u32 kind) {
  Scope s = {.undo = (u32)(p->undo.len / sizeof(Undo)), .kind = kind};
  BufAppend(&p->scopes, &s, sizeof(s));
  p->depth++;
}

static void ps_scope_pop(Parser *p) {
  p->scopes.len -= sizeof(Scope);
  const Scope *s = (const Scope *)(void *)(p->scopes.data + p->scopes.len);
  const Undo *u = (const Undo *)(void *)p->undo.data;
  for (u32 k = (u32)(p->undo.len / sizeof(Undo)); k-- > s->undo;) {
    u32 *table = u[k].ns == 0 ? p->ord : p->tags;
    table[u[k].name] = u[k].prev;
  }
  p->undo.len = (u64)s->undo * sizeof(Undo);
  p->depth--;
}

static inline u32 ps_lookup(const Parser *p, u32 name) {
  return p->ord[name];
}

// Whether the identifier names a typedef in the current scope
static bool ps_is_typedef_name(const Parser *p, u32 name) {
  u32 d = p->ord[name];
  return d != 0 && ps_decl(p, d)->kind == DK_TYPEDEF;
}

// --------------------------------------
// Pragmas

static bool ps_pragma_word(const Parser *p, const PPToken *t, const char *w) {
  if (t->kind != TOK_IDENT && t->kind != PS_TOK_KW) {
    return false;
  }
  const u8 *s = ident_name(p->idents, t->payload);
  u32 n = (u32)strlen(w);
  return StrLen(s) == n && memcmp(s, w, n) == 0;
}

static u32 ps_pragma_number(Parser *p, const PPToken *t, bool *ok) {
  *ok = false;
  if (t->kind != TOK_NUMBER) {
    return 0;
  }
  u32 len;
  const u8 *sp = pp_spelling(p->pp, t, &len);
  LitNumber num;
  lit_number(sp, len, &p->scratch, &num);
  if (num.status.error != LIT_OK || num.kind != LIT_INT) {
    return 0;
  }
  *ok = true;
  return (u32)num.value;
}

// #pragma pack: (n), (), (push[, id][, n]), (pop[, id][, n]), (show)
static void ps_pragma(Parser *p, PPToken *t, u32 n) {
  if (n >= 1 && ps_pragma_word(p, &t[0], "pragma")) {
    t++; // the line starts with the word pragma
    n--;
  }
  if (n < 1 || !ps_pragma_word(p, &t[0], "pack")) {
    return;
  }
  if (n < 3 || t[1].kind != TOK_LPAREN) {
    return;
  }
  u32 i = 2;
  bool ok;
  if (t[i].kind == TOK_RPAREN) {
    p->pack = 0;
    return;
  }
  if (t[i].kind == TOK_NUMBER) {
    u32 v = ps_pragma_number(p, &t[i], &ok);
    if (ok) {
      p->pack = v;
    }
    return;
  }
  bool push = ps_pragma_word(p, &t[i], "push");
  bool pop = ps_pragma_word(p, &t[i], "pop");
  if (!push && !pop) {
    return;
  }
  i++;
  u32 value = UINT32_MAX;
  while (i + 1 < n && t[i].kind == TOK_COMMA) {
    i++;
    if (t[i].kind == TOK_NUMBER) {
      u32 v = ps_pragma_number(p, &t[i], &ok);
      if (ok) {
        value = v;
      }
    }
    i++;
  }
  if (push) {
    if (p->pack_depth < 64) {
      p->pack_stack[p->pack_depth++] = p->pack;
    }
    if (value != UINT32_MAX) {
      p->pack = value;
    }
  } else {
    if (p->pack_depth > 0) {
      p->pack = p->pack_stack[--p->pack_depth];
    }
    if (value != UINT32_MAX) {
      p->pack = value;
    }
  }
}

// --------------------------------------
// Forward declarations

static void ps_expr(Parser *p, Operand *op);
static void ps_assign(Parser *p, Operand *op);
static void ps_cond_expr(Parser *p, Operand *op);
static void ps_rvalue(Parser *p, Operand *op);
static bool ps_convert(Parser *p, Operand *op, TypeId to, u32 ctx);
static bool ps_fold_int(Parser *p, const Operand *op, i64 *out);
static void ps_compound_stmt(Parser *p, bool new_scope);
static const u32 *ps_param_pairs(const Parser *p);
static SwitchCtx *ps_switch_top(Parser *p);
static bool ps_starts_type_name(Parser *p);
static TypeId ps_type_name(Parser *p);
static void ps_attributes(Parser *p, Attrs *a);
static bool ps_initializer(Parser *p, TypeId *type, bool is_static, u32 loc);
static bool ps_builtin_conflicts(Parser *p, u32 name, TypeId t);
static bool ps_foreign_builtin(Parser *p, u32 name);

// Contexts for implicit conversions, which change the messages
enum {
  CV_ASSIGN,
  CV_INIT,
  CV_ARG,
  CV_RETURN,
  CV_CAST,
};

// --------------------------------------
// Code generation
//
// With an output object (p->obj), the parser builds each function's IR as
// it checks the function's body, and writes static data as it checks
// initializers. p->emit says whether instructions are being made: it is off
// at file scope and where C evaluates nothing, as in sizeof, so the IR
// helpers return 0 there.
//
// An Operand carries its IR beside what the checks know about it:
//
//   OK_RVAL   val is the value; for a struct, union or array, the address of
//             memory that holds it
//   OK_LVAL   with OF_ADDR_KNOWN the address is sym plus v.i, made when
//             needed; otherwise val is the address
//   OK_CONST, OK_ADDR   made into values when needed, by ps_val
//
// A bit-field lvalue's address is that of the storage unit it is read and
// written through: bit_unit bytes, the field at bit bit_off of it.
//
// An operand's sym with PS_SYM_ANON set is an object symbol, not a
// declaration: a string literal, a compound literal or a label.

#define PS_SYM_ANON 0x80000000u

static void ps_rvalue_check(Parser *p, Operand *op);
static bool ps_convert_check(Parser *p, Operand *op, TypeId to, u32 ctx);
static void ps_apply_binary_check(Parser *p, u8 k, Operand *a, Operand *b, u32 oploc);

static u32 ps_e(Parser *p, u8 op, u8 ty, u8 flags, u32 a, u32 b) {
  return p->emit ? ir_emit(&p->ir, op, ty, flags, a, b) : 0;
}

static u32 ps_k(Parser *p, u8 ty, u64 bits) {
  return p->emit ? ir_const(&p->ir, ty, bits) : 0;
}

static u32 ps_k_f64(Parser *p, double d) {
  u64 b;
  memcpy(&b, &d, 8);
  return ps_k(p, IR_F64, b);
}

// Reports what the code generator cannot do yet
static void ps_unsupported(Parser *p, u32 loc, const char *what) {
  ps_error(p, loc, "fastcc cannot compile %s yet", what);
}

// t without qualifiers or _Atomic
static TypeId ps_strip(Parser *p, TypeId t) {
  t = TY_UNQUAL(t);
  if (type_kind(&p->tt, t) == TY_ATOMIC) {
    t = TY_UNQUAL(type_base(&p->tt, t));
  }
  return t;
}

// The IR type of a value of C type t; IR_VOID for void and for the types
// whose values live in memory
static u8 ps_irty(Parser *p, TypeId t) {
  t = ps_strip(p, t);
  u8 k = type_kind(&p->tt, t);
  if (k == TY_ENUM) {
    k = type_int_kind(&p->tt, t);
  }
  switch (k) {
  case TY_POINTER:
  case TY_NULLPTR:
  case TY_LONG:
  case TY_ULONG:
  case TY_LLONG:
  case TY_ULLONG:
    return IR_I64;
  case TY_BOOL:
  case TY_CHAR:
  case TY_SCHAR:
  case TY_UCHAR:
  case TY_SHORT:
  case TY_USHORT:
  case TY_INT:
  case TY_UINT:
    return IR_I32;
  case TY_FLOAT:
  case TY_FLOAT16:
  case TY_BF16:
    return IR_F32;
  case TY_DOUBLE:
  case TY_LDOUBLE:
    return IR_F64;
  default:
    return IR_VOID;
  }
}

// Whether a value of type t is held in memory and handled by its address
static bool ps_is_mem(Parser *p, TypeId t) {
  t = ps_strip(p, t);
  u8 k = type_kind(&p->tt, t);
  if (k == TY_ENUM) {
    k = type_int_kind(&p->tt, t);
  }
  return k == TY_STRUCT || k == TY_UNION || k == TY_ARRAY || k == TY_COMPLEX ||
         k == TY_VECTOR || k == TY_INT128 || k == TY_UINT128;
}

// Whether t is __int128 or unsigned __int128
static bool ps_is_i128(Parser *p, TypeId t) {
  t = ps_strip(p, t);
  u8 k = type_kind(&p->tt, t);
  if (k == TY_ENUM) {
    k = type_int_kind(&p->tt, t);
  }
  return k == TY_INT128 || k == TY_UINT128;
}

static bool ps_is_float_ir(u8 ty) {
  return ty == IR_F32 || ty == IR_F64;
}

// An integer or pointer type's width in bits, and whether it is signed
static u32 ps_bits(Parser *p, TypeId t) {
  t = ps_strip(p, t);
  if (type_is_integer(&p->tt, t)) {
    return type_int_bits(&p->tt, t);
  }
  return 64;
}

static bool ps_signed(Parser *p, TypeId t) {
  t = ps_strip(p, t);
  return type_is_integer(&p->tt, t) && type_is_signed(&p->tt, t);
}

static u8 ps_lg(u64 size) {
  return size >= 8 ? 3 : size >= 4 ? 2 : size >= 2 ? 1 : 0;
}

// The flags of a load or store of type t
static u8 ps_mw(Parser *p, TypeId t) {
  TypeId st = ps_strip(p, t);
  u8 fl = ps_lg(type_size(&p->tt, st));
  if (ps_signed(p, st) && type_int_kind(&p->tt, st) != TY_BOOL) {
    fl |= MW_SIGNED;
  }
  if (TY_QUALS(t) & TQ_VOLATILE) {
    fl |= MW_VOLATILE;
  }
  if (type_kind(&p->tt, TY_UNQUAL(t)) == TY_ATOMIC) {
    fl |= MW_ATOMIC;
  }
  return fl;
}

static u32 ps_slot_addr(Parser *p, u32 slot) {
  return ps_e(p, IR_SLOT, IR_I64, 0, slot, 0);
}

// A stack slot for an object of type t, and its address
static u32 ps_temp(Parser *p, TypeId t) {
  if (!p->emit) {
    return 0;
  }
  u32 s = ir_slot(&p->ir, type_size(&p->tt, t), type_align(&p->tt, t));
  return ps_slot_addr(p, s);
}

static void ps_copy(Parser *p, u32 dst, u32 src, u64 size) {
  if (!p->emit || size == 0) {
    return;
  }
  ir_use(&p->ir, src);
  u32 w[2] = {src, (u32)size};
  ir_emit(&p->ir, IR_COPY, IR_VOID, 0, dst, ir_extra_add(&p->ir, w, 2));
}

static u32 ps_add_off(Parser *p, u32 addr, i64 off) {
  if (off == 0) {
    return addr;
  }
  return ps_e(p, IR_ADD, IR_I64, 0, addr, ps_k(p, IR_I64, (u64)off));
}

// --------------------------------------
// Symbols

static u32 ps_name_sym(Parser *p, u32 name, u8 flags) {
  u32 s = p->syms[name];
  if (s == 0) {
    const u8 *nm = ident_name(p->idents, name);
    s = obj_sym_new2(p->obj, "_", 1, nm, StrLen(nm), flags);
    p->syms[name] = s;
    BufAppend(&p->sym_names, &name, sizeof(name));
  }
  return s;
}

// The object symbol of a declaration with static storage
static u32 ps_decl_sym(Parser *p, u32 d) {
  Decl *x = ps_decl(p, d);
  if (x->linkage == LINK_NONE) {
    // A static local: a symbol of its own, named after it
    if (x->spare == 0) {
      const u8 *nm = ident_name(p->idents, x->name);
      x->spare = obj_sym_new2(p->obj, "_", 1, nm, StrLen(nm), 0) + 1;
    }
    return x->spare - 1;
  }
  u32 s = ps_name_sym(p, x->name, x->linkage == LINK_EXTERNAL ? SYM_EXTERN : 0);
  if (x->linkage == LINK_EXTERNAL) {
    obj_sym(p->obj, s)->flags |= SYM_EXTERN;
  }
  if (x->spare8 & PS_DECL_WEAK) {
    obj_sym(p->obj, s)->flags |= SYM_WEAK;
  }
  return s;
}

static u32 ps_sym(Parser *p, u32 sym) {
  if (sym & PS_SYM_ANON) {
    return sym & ~PS_SYM_ANON;
  }
  return ps_decl_sym(p, sym);
}

// A new local symbol holding n bytes of read-only data
static u32 ps_const_data(Parser *p, const void *data, u64 n, u32 align, const char *prefix) {
  u32 s = obj_sym_anon(p->obj, prefix);
  obj_define(p->obj, s, SEC_CONST, align);
  BufAppend(&p->obj->bytes[SEC_CONST], data, n);
  return s;
}

// The bytes of a string literal operand, from its symbol's data
static const u8 *ps_string_bytes(Parser *p, const Operand *op) {
  u32 s = op->sym & ~PS_SYM_ANON;
  const ObjSym *x = obj_sym(p->obj, s);
  return p->obj->bytes[x->sec - 1].data + x->value;
}

// Whether an operand's sym is a thread-local variable
static bool ps_sym_tls(Parser *p, u32 sym) {
  return sym != 0 && !(sym & PS_SYM_ANON) && (ps_decl(p, sym)->flags & DF_THREAD);
}

// The symbol for a thread-local variable's initial value
static u32 ps_tls_init_sym(Parser *p, u32 sym) {
  Obj *o = p->obj;
  return obj_sym_new2(o, obj_sym_name(o, sym), obj_sym_name_len(o, sym),
                      (const u8 *)"$tlv$init", 9, 0);
}

// Defines thread-local variable sym: its descriptor, which the linker and
// the runtime use to find each thread's copy, made from init
static void ps_tls_descriptor(Parser *p, u32 sym, u32 init) {
  Obj *o = p->obj;
  u32 at = obj_define(o, sym, SEC_TVARS, 8);
  u8 zero[24] = {0};
  BufAppend(&o->bytes[SEC_TVARS], zero, sizeof(zero));
  if (p->tlv_boot == 0) {
    p->tlv_boot = obj_sym_new(o, "__tlv_bootstrap", 15, SYM_EXTERN);
  }
  obj_reloc(o, SEC_TVARS, at, p->tlv_boot, 0, RL_ABS64);
  obj_reloc(o, SEC_TVARS, at + 16, init, 0, RL_ABS64);
}

// --------------------------------------
// Values

// The address of the object an operand's sym names, plus off
static u32 ps_sym_addr(Parser *p, u32 sym, i64 off) {
  if (ps_sym_tls(p, sym)) {
    return ps_add_off(p, ps_e(p, IR_TLS, IR_I64, 0, ps_sym(p, sym), 0), off);
  }
  return ps_e(p, IR_SYM, IR_I64, 0, ps_sym(p, sym), (u32)off);
}

static u32 ps_addr(Parser *p, const Operand *op) {
  if (!p->emit) {
    return 0;
  }
  if (op->flags & OF_ADDR_KNOWN) {
    if (op->sym == 0) {
      return ps_k(p, IR_I64, op->v.u);
    }
    return ps_sym_addr(p, op->sym, op->v.i);
  }
  return op->val;
}

// The value of an rvalue operand
// --------------------------------------
// 128-bit integers
//
// An __int128 value is held in memory, like an aggregate: its value is the
// address of 16 bytes, the low half first. Its operators are made from
// 64-bit ones, and from the runtime's functions for division and for
// conversions to and from floating point.

static u32 ps_cvt(Parser *p, u32 v, TypeId from, TypeId to);
static u32 ps_gen_call(Parser *p, u32 callee, TypeId ft, const Operand *args, u32 n);
static u32 ps_select64(Parser *p, u32 m, u32 x, u32 y);

static u32 ps_i128_lo(Parser *p, u32 a) {
  return ps_e(p, IR_LOAD, IR_I64, MW_64, a, 0);
}

static u32 ps_i128_hi(Parser *p, u32 a) {
  return ps_e(p, IR_LOAD, IR_I64, MW_64, ps_add_off(p, a, 8), 0);
}

static u32 ps_i128_make(Parser *p, u32 lo, u32 hi) {
  u32 t = ps_temp(p, T_INT128);
  ps_e(p, IR_STORE, IR_VOID, MW_64, t, lo);
  ps_e(p, IR_STORE, IR_VOID, MW_64, ps_add_off(p, t, 8), hi);
  return t;
}

// The runtime's functions, by their symbol names
enum {
  PS_RT_DIVTI3,
  PS_RT_UDIVTI3,
  PS_RT_MODTI3,
  PS_RT_UMODTI3,
  PS_RT_FLOATTIDF,
  PS_RT_FLOATUNTIDF,
  PS_RT_FLOATTISF,
  PS_RT_FLOATUNTISF,
  PS_RT_FIXDFTI,
  PS_RT_FIXUNSDFTI,
  PS_RT_FIXSFTI,
  PS_RT_FIXUNSSFTI,
  PS_RT_COUNT
};

#define PS_RT_NAME(s) {s, sizeof(s) - 1}
static const struct {
  const char *name;
  u32 len;
} PS_RT_NAMES[PS_RT_COUNT] = {
    PS_RT_NAME("___divti3"),    PS_RT_NAME("___udivti3"),    PS_RT_NAME("___modti3"),
    PS_RT_NAME("___umodti3"),   PS_RT_NAME("___floattidf"),  PS_RT_NAME("___floatuntidf"),
    PS_RT_NAME("___floattisf"), PS_RT_NAME("___floatuntisf"), PS_RT_NAME("___fixdfti"),
    PS_RT_NAME("___fixunsdfti"), PS_RT_NAME("___fixsfti"),   PS_RT_NAME("___fixunssfti"),
};
#undef PS_RT_NAME
_Static_assert(PS_RT_COUNT == sizeof(((Parser *)0)->rt_syms) / sizeof(u32),
               "a symbol for each runtime function");

// Calls runtime function f with the values v of the types pt; returns its
// result, of type ret
static u32 ps_rt_call(Parser *p, u32 f, TypeId ret, const TypeId *pt, const u32 *v, u32 n) {
  if (p->rt_syms[f] == 0) {
    p->rt_syms[f] = obj_sym_new(p->obj, PS_RT_NAMES[f].name, PS_RT_NAMES[f].len, SYM_EXTERN) + 1;
  }
  Operand args[2];
  for (u32 i = 0; i < n; i++) {
    memset(&args[i], 0, sizeof(args[i]));
    args[i].kind = OK_RVAL;
    args[i].type = pt[i];
    args[i].val = v[i];
  }
  TypeId ft = type_func(&p->tt, ret, pt, n, true, false);
  u32 callee = ps_e(p, IR_SYM, IR_I64, 0, p->rt_syms[f] - 1, 0);
  return ps_gen_call(p, callee, ft, args, n);
}

// A 128-bit value made from v, a value of integer or pointer type from
static u32 ps_i128_from(Parser *p, u32 v, TypeId from) {
  bool fs = type_is_integer(&p->tt, from) && ps_signed(p, from);
  u32 x = ps_cvt(p, v, from, fs ? T_LONG : T_ULONG);
  u32 hi = fs ? ps_e(p, IR_ASHR, IR_I64, 0, x, ps_k(p, IR_I64, 63)) : ps_k(p, IR_I64, 0);
  return ps_i128_make(p, x, hi);
}

// A constant: its 64-bit value sign-extended, as the folder keeps it
static u32 ps_i128_const(Parser *p, u64 v) {
  u64 hi = (i64)v < 0 ? UINT64_MAX : 0;
  return ps_i128_make(p, ps_k(p, IR_I64, v), ps_k(p, IR_I64, hi));
}

// Whether a 128-bit value is not zero, as an I32
static u32 ps_i128_truth(Parser *p, u32 v) {
  u32 o = ps_e(p, IR_OR, IR_I64, 0, ps_i128_lo(p, v), ps_i128_hi(p, v));
  return ps_e(p, IR_CMP, IR_I64, IC_NE, o, ps_k(p, IR_I64, 0));
}

// Converts v from type from to type to, one of them 128-bit
static u32 ps_i128_cvt(Parser *p, u32 v, TypeId from, TypeId to) {
  bool fw = ps_is_i128(p, from), tw = ps_is_i128(p, to);
  if (fw && tw) {
    return v;
  }
  if (tw) {
    u8 fi = ps_irty(p, from);
    if (fi == IR_F64 || fi == IR_F32) {
      bool sg = ps_signed(p, to);
      u32 f = fi == IR_F64 ? (sg ? PS_RT_FIXDFTI : PS_RT_FIXUNSDFTI)
                           : (sg ? PS_RT_FIXSFTI : PS_RT_FIXUNSSFTI);
      TypeId pt = fi == IR_F64 ? T_DOUBLE : T_FLOAT;
      return ps_rt_call(p, f, sg ? T_INT128 : T_UINT128, &pt, &v, 1);
    }
    return ps_i128_from(p, v, from);
  }
  u8 ti = ps_irty(p, to);
  if (type_is_integer(&p->tt, to) && type_int_kind(&p->tt, to) == TY_BOOL) {
    return ps_i128_truth(p, v);
  }
  if (ti == IR_F64 || ti == IR_F32) {
    bool sg = ps_signed(p, from);
    u32 f = ti == IR_F64 ? (sg ? PS_RT_FLOATTIDF : PS_RT_FLOATUNTIDF)
                         : (sg ? PS_RT_FLOATTISF : PS_RT_FLOATUNTISF);
    TypeId pt = sg ? T_INT128 : T_UINT128;
    return ps_rt_call(p, f, ti == IR_F64 ? T_DOUBLE : T_FLOAT, &pt, &v, 1);
  }
  if (ti == IR_VOID) {
    return 0;
  }
  return ps_cvt(p, ps_i128_lo(p, v), ps_signed(p, from) ? T_LONG : T_ULONG, to);
}

// A comparison of 128-bit values, as an I32
static u32 ps_i128_cmp(Parser *p, u8 cc, u32 x, u32 y) {
  u32 al = ps_i128_lo(p, x), ah = ps_i128_hi(p, x);
  u32 bl = ps_i128_lo(p, y), bh = ps_i128_hi(p, y);
  if (cc == IC_EQ || cc == IC_NE) {
    u32 d = ps_e(p, IR_OR, IR_I64, 0, ps_e(p, IR_XOR, IR_I64, 0, al, bl),
                 ps_e(p, IR_XOR, IR_I64, 0, ah, bh));
    return ps_e(p, IR_CMP, IR_I64, cc, d, ps_k(p, IR_I64, 0));
  }
  // The high halves decide, unless they are equal
  u8 strict, low;
  switch (cc) {
  case IC_SLT:
  case IC_SLE:
    strict = IC_SLT;
    low = cc == IC_SLT ? IC_ULT : IC_ULE;
    break;
  case IC_SGT:
  case IC_SGE:
    strict = IC_SGT;
    low = cc == IC_SGT ? IC_UGT : IC_UGE;
    break;
  case IC_ULT:
  case IC_ULE:
    strict = IC_ULT;
    low = cc;
    break;
  default:
    strict = IC_UGT;
    low = cc;
    break;
  }
  u32 hs = ps_e(p, IR_CMP, IR_I64, strict, ah, bh);
  u32 he = ps_e(p, IR_CMP, IR_I64, IC_EQ, ah, bh);
  u32 lc = ps_e(p, IR_CMP, IR_I64, low, al, bl);
  return ps_e(p, IR_OR, IR_I32, 0, hs, ps_e(p, IR_AND, IR_I32, 0, he, lc));
}

// x shifted by n, an I64 below 128
static u32 ps_i128_shift(Parser *p, u8 k, u32 x, u32 n, bool sg) {
  u32 l = ps_i128_lo(p, x), h = ps_i128_hi(p, x);
  u32 s = ps_e(p, IR_AND, IR_I64, 0, n, ps_k(p, IR_I64, 63));
  u32 inv = ps_e(p, IR_SUB, IR_I64, 0, ps_k(p, IR_I64, 63), s);
  u32 big = ps_e(p, IR_CMP, IR_I64, IC_NE, ps_e(p, IR_AND, IR_I64, 0, n, ps_k(p, IR_I64, 64)),
                 ps_k(p, IR_I64, 0));
  u32 one = ps_k(p, IR_I64, 1);
  if (k == TOK_SHL) {
    // The bits that cross into the high half, in two steps: s may be 0
    u32 cross = ps_e(p, IR_LSHR, IR_I64, 0, ps_e(p, IR_LSHR, IR_I64, 0, l, one), inv);
    u32 tl = ps_e(p, IR_SHL, IR_I64, 0, l, s);
    u32 th = ps_e(p, IR_OR, IR_I64, 0, ps_e(p, IR_SHL, IR_I64, 0, h, s), cross);
    return ps_i128_make(p, ps_select64(p, big, ps_k(p, IR_I64, 0), tl), ps_select64(p, big, tl, th));
  }
  u32 cross = ps_e(p, IR_SHL, IR_I64, 0, ps_e(p, IR_SHL, IR_I64, 0, h, one), inv);
  u32 tl = ps_e(p, IR_OR, IR_I64, 0, ps_e(p, IR_LSHR, IR_I64, 0, l, s), cross);
  u32 th = ps_e(p, sg ? IR_ASHR : IR_LSHR, IR_I64, 0, h, s);
  u32 fill = sg ? ps_e(p, IR_ASHR, IR_I64, 0, h, ps_k(p, IR_I64, 63)) : ps_k(p, IR_I64, 0);
  return ps_i128_make(p, ps_select64(p, big, th, tl), ps_select64(p, big, fill, th));
}

// An arithmetic or bitwise operator on 128-bit values
static u32 ps_i128_binary(Parser *p, u8 k, u32 x, u32 y, bool sg) {
  if (k == TOK_SLASH || k == TOK_PERCENT) {
    u32 f = k == TOK_SLASH ? (sg ? PS_RT_DIVTI3 : PS_RT_UDIVTI3) : (sg ? PS_RT_MODTI3 : PS_RT_UMODTI3);
    TypeId t = sg ? T_INT128 : T_UINT128;
    TypeId pt[2] = {t, t};
    u32 v[2] = {x, y};
    return ps_rt_call(p, f, t, pt, v, 2);
  }
  u32 al = ps_i128_lo(p, x), ah = ps_i128_hi(p, x);
  u32 bl = ps_i128_lo(p, y), bh = ps_i128_hi(p, y);
  u32 lo, hi;
  switch (k) {
  case TOK_PLUS: {
    lo = ps_e(p, IR_ADD, IR_I64, 0, al, bl);
    u32 c = ps_e(p, IR_EXT, IR_I64, MW_32, ps_e(p, IR_CMP, IR_I64, IC_ULT, lo, al), 0);
    hi = ps_e(p, IR_ADD, IR_I64, 0, ps_e(p, IR_ADD, IR_I64, 0, ah, bh), c);
    break;
  }
  case TOK_MINUS: {
    lo = ps_e(p, IR_SUB, IR_I64, 0, al, bl);
    u32 b = ps_e(p, IR_EXT, IR_I64, MW_32, ps_e(p, IR_CMP, IR_I64, IC_ULT, al, bl), 0);
    hi = ps_e(p, IR_SUB, IR_I64, 0, ps_e(p, IR_SUB, IR_I64, 0, ah, bh), b);
    break;
  }
  case TOK_STAR: {
    lo = ps_e(p, IR_MUL, IR_I64, 0, al, bl);
    hi = ps_e(p, IR_UMULH, IR_I64, 0, al, bl);
    hi = ps_e(p, IR_ADD, IR_I64, 0, hi, ps_e(p, IR_MUL, IR_I64, 0, al, bh));
    hi = ps_e(p, IR_ADD, IR_I64, 0, hi, ps_e(p, IR_MUL, IR_I64, 0, ah, bl));
    break;
  }
  default: {
    u8 op = k == TOK_AMP ? IR_AND : k == TOK_CARET ? IR_XOR : IR_OR;
    lo = ps_e(p, op, IR_I64, 0, al, bl);
    hi = ps_e(p, op, IR_I64, 0, ah, bh);
    break;
  }
  }
  return ps_i128_make(p, lo, hi);
}

// -x and ~x
static u32 ps_i128_unary(Parser *p, u8 k, u32 x) {
  if (k == TOK_MINUS) {
    return ps_i128_binary(p, TOK_MINUS, ps_i128_const(p, 0), x, true);
  }
  if (k == TOK_TILDE) {
    return ps_i128_make(p, ps_e(p, IR_NOT, IR_I64, 0, ps_i128_lo(p, x), 0),
                        ps_e(p, IR_NOT, IR_I64, 0, ps_i128_hi(p, x), 0));
  }
  return x;
}

static u32 ps_val(Parser *p, const Operand *op) {
  if (!p->emit) {
    return 0;
  }
  u8 ty = ps_irty(p, op->type);
  switch (op->kind) {
  case OK_CONST:
    if (ty == IR_F64) {
      return ps_k_f64(p, op->v.f);
    }
    if (ty == IR_F32) {
      float f = (float)op->v.f;
      u32 b;
      memcpy(&b, &f, 4);
      return ps_k(p, IR_F32, b);
    }
    if (ps_is_i128(p, op->type)) {
      u128 c = ps_const128(op);
      return ps_i128_make(p, ps_k(p, IR_I64, (u64)c), ps_k(p, IR_I64, (u64)(c >> 64)));
    }
    if (ty == IR_VOID) {
      return 0;
    }
    return ps_k(p, ty, op->v.u);
  case OK_ADDR:
    if (ps_is_i128(p, op->type)) {
      // An address cast to a 128-bit integer
      u32 a = op->sym == 0 ? ps_k(p, IR_I64, op->v.u) : ps_sym_addr(p, op->sym, op->v.i);
      return ps_i128_make(p, a, ps_k(p, IR_I64, 0));
    }
    if (op->sym == 0) {
      return ps_k(p, ty == IR_I32 ? IR_I32 : IR_I64, op->v.u);
    }
    return ps_sym_addr(p, op->sym, op->v.i);
  case OK_LVAL:
    return ps_addr(p, op);
  case OK_RVAL:
    if (op->val == 0 && (ty != IR_VOID || ps_is_mem(p, op->type))) {
      ps_error(p, op->loc, "internal error: fastcc has no value for this expression");
    }
    return op->val;
  default:
    return 0;
  }
}

// Converts value v from type from to type to
static u32 ps_cvt(Parser *p, u32 v, TypeId from, TypeId to) {
  if (!p->emit) {
    return 0;
  }
  from = ps_strip(p, from);
  to = ps_strip(p, to);
  if (from == to) {
    return v;
  }
  if (ps_is_i128(p, from) || ps_is_i128(p, to)) {
    return ps_i128_cvt(p, v, from, to);
  }
  u8 fi = ps_irty(p, from), ti = ps_irty(p, to);
  if (ti == IR_VOID) {
    return ps_is_mem(p, to) ? v : 0;
  }
  if (fi == IR_VOID) {
    return v;
  }
  bool ff = ps_is_float_ir(fi), tf = ps_is_float_ir(ti);
  if (type_int_kind(&p->tt, to) == TY_BOOL && type_is_integer(&p->tt, to)) {
    if (ff) {
      u32 z = fi == IR_F64 ? ps_k_f64(p, 0) : ps_k(p, IR_F32, 0);
      return ps_e(p, IR_FCMP, fi, IC_NE, v, z);
    }
    if (type_is_integer(&p->tt, from) && type_int_kind(&p->tt, from) == TY_BOOL) {
      return v;
    }
    return ps_e(p, IR_CMP, fi, IC_NE, v, ps_k(p, fi, 0));
  }
  if (tf) {
    if (ff) {
      return fi == ti ? v : ps_e(p, IR_FCVT, ti, 0, v, 0);
    }
    u8 fl = (ps_signed(p, from) ? 1 : 0) | (fi == IR_I64 ? 2 : 0);
    return ps_e(p, IR_ITOF, ti, fl, v, 0);
  }
  u32 tb = ps_bits(p, to);
  bool ts = ps_signed(p, to);
  if (ff) {
    u32 r = ps_e(p, IR_FTOI, ti, (ts ? 1 : 0) | (fi == IR_F64 ? 2 : 0), v, 0);
    if (tb < 32) {
      r = ps_e(p, IR_EXT, IR_I32, ps_lg(tb / 8) | (ts ? MW_SIGNED : 0), r, 0);
    }
    return r;
  }
  u32 fb = ps_bits(p, from);
  bool fs = ps_signed(p, from);
  if (tb == 64) {
    if (fi == IR_I64) {
      return v;
    }
    return ps_e(p, IR_EXT, IR_I64, MW_32 | (fs ? MW_SIGNED : 0), v, 0);
  }
  if (tb == 32) {
    return fi == IR_I64 ? ps_e(p, IR_EXT, IR_I32, MW_64, v, 0) : v;
  }
  if (fb < tb && (!fs || ts)) {
    return v; // every value of from fits
  }
  if (fb == tb && fs == ts) {
    return v;
  }
  return ps_e(p, IR_EXT, IR_I32, ps_lg(tb / 8) | (ts ? MW_SIGNED : 0), v, 0);
}

static u32 ps_load(Parser *p, u32 addr, TypeId t) {
  if (!p->emit) {
    return 0;
  }
  if (ps_is_mem(p, t) || type_kind(&p->tt, ps_strip(p, t)) == TY_FUNC) {
    return addr;
  }
  u8 ty = ps_irty(p, t);
  if (ty == IR_VOID) {
    return 0;
  }
  return ps_e(p, IR_LOAD, ty, ps_mw(p, t), addr, 0);
}

// Extracts a w-bit field at bit off of the unit value raw, of IR type ty
static u32 ps_bits_extract(Parser *p, u32 raw, u8 rty, u32 off, u32 w, bool sg, u8 ty) {
  u8 wt = (rty == IR_I64 || ty == IR_I64) ? IR_I64 : IR_I32;
  u32 W = wt == IR_I64 ? 64 : 32;
  if (rty != wt) {
    raw = ps_e(p, IR_EXT, IR_I64, MW_32, raw, 0);
  }
  u32 l = W - off - w;
  if (l != 0) {
    raw = ps_e(p, IR_SHL, wt, 0, raw, ps_k(p, wt, l));
  }
  if (W - w != 0) {
    raw = ps_e(p, sg ? IR_ASHR : IR_LSHR, wt, 0, raw, ps_k(p, wt, W - w));
  }
  if (wt != ty) {
    raw = ps_e(p, IR_EXT, IR_I32, MW_64, raw, 0);
  }
  return raw;
}

static u32 ps_load_bits(Parser *p, u32 addr, const Operand *op) {
  if (!p->emit) {
    return 0;
  }
  TypeId t = ps_strip(p, op->type);
  u8 uty = op->bit_unit == 8 ? IR_I64 : IR_I32;
  u32 raw = ps_e(p, IR_LOAD, uty, ps_lg(op->bit_unit), addr, 0);
  bool sg = ps_signed(p, t) && type_int_kind(&p->tt, t) != TY_BOOL;
  return ps_bits_extract(p, raw, uty, op->bit_off, op->bit_width, sg, ps_irty(p, t));
}

// Stores v into a bit-field; returns the field's new value
static u32 ps_store_bits(Parser *p, u32 addr, const Operand *op, u32 v) {
  if (!p->emit) {
    return 0;
  }
  TypeId t = ps_strip(p, op->type);
  u8 ty = ps_irty(p, t);
  u8 uty = op->bit_unit == 8 ? IR_I64 : IR_I32;
  u8 wt = (uty == IR_I64 || ty == IR_I64) ? IR_I64 : IR_I32;
  u32 w = op->bit_width, off = op->bit_off;
  u64 ones = w >= 64 ? UINT64_MAX : ((u64)1 << w) - 1;
  u32 raw = ps_e(p, IR_LOAD, uty, ps_lg(op->bit_unit), addr, 0);
  if (uty != wt) {
    raw = ps_e(p, IR_EXT, IR_I64, MW_32, raw, 0);
  }
  u32 vv = ty != wt ? ps_e(p, IR_EXT, IR_I64, MW_32, v, 0) : v;
  vv = ps_e(p, IR_AND, wt, 0, vv, ps_k(p, wt, ones));
  if (off != 0) {
    vv = ps_e(p, IR_SHL, wt, 0, vv, ps_k(p, wt, off));
  }
  raw = ps_e(p, IR_AND, wt, 0, raw, ps_k(p, wt, ~(ones << off)));
  raw = ps_e(p, IR_OR, wt, 0, raw, vv);
  ps_e(p, IR_STORE, IR_VOID, ps_lg(op->bit_unit), addr, raw);
  bool sg = ps_signed(p, t) && type_int_kind(&p->tt, t) != TY_BOOL;
  return ps_bits_extract(p, v, ty, 0, w, sg, ty);
}

// Stores v, a value of the lvalue's type, into the lvalue; returns the
// value the assignment gives
static u32 ps_store(Parser *p, const Operand *lv, u32 v) {
  if (!p->emit) {
    return 0;
  }
  u32 addr = ps_addr(p, lv);
  if (lv->flags & OF_BITFIELD) {
    return ps_store_bits(p, addr, lv, v);
  }
  if (ps_is_mem(p, lv->type)) {
    ps_copy(p, addr, v, type_size(&p->tt, ps_strip(p, lv->type)));
    return addr;
  }
  if (ps_irty(p, lv->type) != IR_VOID) {
    ps_e(p, IR_STORE, IR_VOID, ps_mw(p, lv->type), addr, v);
  }
  return v;
}

// The value of op compared with zero, as an I32 0 or 1
static u32 ps_truth_val(Parser *p, const Operand *op) {
  if (!p->emit) {
    return 0;
  }
  u8 ty = ps_irty(p, op->type);
  u32 v = ps_val(p, op);
  if (ps_is_i128(p, op->type)) {
    return ps_i128_truth(p, v);
  }
  if (ty == IR_F64) {
    return ps_e(p, IR_FCMP, ty, IC_NE, v, ps_k_f64(p, 0));
  }
  if (ty == IR_F32) {
    return ps_e(p, IR_FCMP, ty, IC_NE, v, ps_k(p, IR_F32, 0));
  }
  if (ty == IR_VOID) {
    return ps_k(p, IR_I32, 1);
  }
  return ps_e(p, IR_CMP, ty, IC_NE, v, ps_k(p, ty, 0));
}

static bool ps_truth(Parser *p, const Operand *op, bool *known);

// Branches on a condition
static void ps_branch(Parser *p, const Operand *c, u32 t, u32 f) {
  if (!p->emit) {
    return;
  }
  bool known = false;
  bool v = c->kind != OK_ERROR && ps_truth(p, c, &known);
  if (known) {
    ir_br(&p->ir, v ? t : f);
    return;
  }
  ir_cbr(&p->ir, ps_truth_val(p, c), t, f);
}

static u32 ps_block(Parser *p) {
  return p->emit ? ir_block_new(&p->ir) : 0;
}

static void ps_place(Parser *p, u32 b) {
  if (p->emit) {
    ir_place(&p->ir, b);
  }
}

static void ps_jump(Parser *p, u32 b) {
  if (p->emit) {
    ir_br(&p->ir, b);
  }
}

// --------------------------------------
// Operators

static u32 ps_elem_size(Parser *p, TypeId ptr) {
  TypeId e = type_base(&p->tt, ps_strip(p, ptr));
  if (type_is_void(e) || type_kind(&p->tt, e) == TY_FUNC || !type_is_complete(&p->tt, e)) {
    return 1;
  }
  return (u32)type_size(&p->tt, e);
}

static u8 ps_cond_code(u8 k, bool sg) {
  switch (k) {
  case TOK_EQ:
    return IC_EQ;
  case TOK_NE:
    return IC_NE;
  case TOK_LT:
    return sg ? IC_SLT : IC_ULT;
  case TOK_GT:
    return sg ? IC_SGT : IC_UGT;
  case TOK_LE:
    return sg ? IC_SLE : IC_ULE;
  default:
    return sg ? IC_SGE : IC_UGE;
  }
}

// A binary operator's value: a and b as the checks saw them, rt the
// result's type
static u32 ps_gen_binary(Parser *p, u8 k, const Operand *a, const Operand *b, TypeId rt, u32 loc) {
  TypeId ta = ps_strip(p, a->type), tb = ps_strip(p, b->type);
  u8 ka = type_kind(&p->tt, ta), kb = type_kind(&p->tt, tb);
  bool pa = ka == TY_POINTER || ka == TY_NULLPTR, pb = kb == TY_POINTER || kb == TY_NULLPTR;
  if (ka == TY_COMPLEX || kb == TY_COMPLEX || ka == TY_VECTOR || kb == TY_VECTOR) {
    ps_unsupported(p, loc, "complex and vector arithmetic");
    return 0;
  }
  switch (k) {
  case TOK_EQ:
  case TOK_NE:
  case TOK_LT:
  case TOK_GT:
  case TOK_LE:
  case TOK_GE: {
    if (!pa && !pb) {
      TypeId ct = type_common(&p->tt, ta, tb);
      u32 x = ps_cvt(p, ps_val(p, a), ta, ct), y = ps_cvt(p, ps_val(p, b), tb, ct);
      if (ps_is_i128(p, ct)) {
        return ps_i128_cmp(p, ps_cond_code(k, ps_signed(p, ct)), x, y);
      }
      u8 ty = ps_irty(p, ct);
      if (ps_is_float_ir(ty)) {
        return ps_e(p, IR_FCMP, ty, ps_cond_code(k, true), x, y);
      }
      return ps_e(p, IR_CMP, ty, ps_cond_code(k, ps_signed(p, ct)), x, y);
    }
    u32 x = pa ? ps_val(p, a) : ps_cvt(p, ps_val(p, a), ta, T_LONG);
    u32 y = pb ? ps_val(p, b) : ps_cvt(p, ps_val(p, b), tb, T_LONG);
    return ps_e(p, IR_CMP, IR_I64, ps_cond_code(k, false), x, y);
  }
  case TOK_PLUS:
  case TOK_MINUS:
    if (pa && pb) {
      u32 d = ps_e(p, IR_SUB, IR_I64, 0, ps_val(p, a), ps_val(p, b));
      u32 sz = ps_elem_size(p, ta);
      if (sz != 1) {
        d = ps_e(p, IR_SDIV, IR_I64, 0, d, ps_k(p, IR_I64, sz));
      }
      return d;
    }
    if (pa || pb) {
      const Operand *ptr = pa ? a : b, *n = pa ? b : a;
      u32 idx = ps_cvt(p, ps_val(p, n), n->type, ps_signed(p, n->type) ? T_LONG : T_ULONG);
      u32 sz = ps_elem_size(p, ptr->type);
      if (sz != 1) {
        idx = ps_e(p, IR_MUL, IR_I64, 0, idx, ps_k(p, IR_I64, sz));
      }
      return ps_e(p, k == TOK_MINUS ? IR_SUB : IR_ADD, IR_I64, 0, ps_val(p, ptr), idx);
    }
    break;
  default:
    break;
  }
  TypeId ct = ps_strip(p, rt);
  u8 ty = ps_irty(p, ct);
  u32 x = ps_cvt(p, ps_val(p, a), ta, ct);
  bool sg = ps_signed(p, ct);
  if (ps_is_i128(p, ct)) {
    if (k == TOK_SHL || k == TOK_SHR) {
      u32 n = ps_cvt(p, ps_val(p, b), tb, T_ULONG);
      return ps_i128_shift(p, k, x, n, sg);
    }
    return ps_i128_binary(p, k, x, ps_cvt(p, ps_val(p, b), tb, ct), sg);
  }
  u32 y = ps_cvt(p, ps_val(p, b), tb, ct);
  if (ps_is_float_ir(ty)) {
    u8 op = k == TOK_PLUS ? IR_FADD : k == TOK_MINUS ? IR_FSUB : k == TOK_STAR ? IR_FMUL : IR_FDIV;
    return ps_e(p, op, ty, 0, x, y);
  }
  u8 op;
  switch (k) {
  case TOK_PLUS:
    op = IR_ADD;
    break;
  case TOK_MINUS:
    op = IR_SUB;
    break;
  case TOK_STAR:
    op = IR_MUL;
    break;
  case TOK_SLASH:
    op = sg ? IR_SDIV : IR_UDIV;
    break;
  case TOK_PERCENT:
    op = sg ? IR_SREM : IR_UREM;
    break;
  case TOK_SHL:
    op = IR_SHL;
    break;
  case TOK_SHR:
    op = sg ? IR_ASHR : IR_LSHR;
    break;
  case TOK_AMP:
    op = IR_AND;
    break;
  case TOK_CARET:
    op = IR_XOR;
    break;
  default:
    op = IR_OR;
    break;
  }
  return ps_e(p, op, ty, 0, x, y);
}

static void ps_apply_binary(Parser *p, u8 k, Operand *a, Operand *b, u32 oploc) {
  Operand a0 = *a, b0 = *b;
  ps_apply_binary_check(p, k, a, b, oploc);
  if (p->emit && a->kind == OK_RVAL && k != TOK_ANDAND && k != TOK_OROR) {
    a->val = ps_gen_binary(p, k, &a0, &b0, a->type, oploc);
  }
}

// Lvalue conversion and decay, with the load they make
static void ps_rvalue(Parser *p, Operand *op) {
  if (!p->emit || op->kind != OK_LVAL) {
    ps_rvalue_check(p, op);
    return;
  }
  Operand before = *op;
  ps_rvalue_check(p, op);
  if (op->kind != OK_RVAL) {
    return;
  }
  u8 k = type_kind(&p->tt, before.type);
  u32 addr = ps_addr(p, &before);
  if (k == TY_ARRAY || k == TY_FUNC) {
    op->val = addr;
  } else if (before.flags & OF_BITFIELD) {
    op->val = ps_load_bits(p, addr, &before);
  } else {
    op->val = ps_load(p, addr, before.type);
  }
}

// An implicit conversion, with the instructions it makes
static bool ps_convert(Parser *p, Operand *op, TypeId to, u32 ctx) {
  Operand before = *op;
  bool ok = ps_convert_check(p, op, to, ctx);
  if (ok && p->emit && op->kind == OK_RVAL) {
    TypeId tu = ps_strip(p, to);
    if (type_kind(&p->tt, tu) == TY_UNION && !ps_is_mem(p, before.type)) {
      // A transparent union: the value in a union of its own
      u32 tmp = ps_temp(p, tu);
      Operand lv = {.type = before.type, .kind = OK_LVAL, .val = tmp};
      ps_store(p, &lv, ps_val(p, &before));
      op->val = tmp;
    } else {
      op->val = ps_cvt(p, ps_val(p, &before), before.type, op->type);
    }
  }
  return ok;
}

// --------------------------------------
// Calls
//
// Calls follow Apple's arm64 ABI. An argument goes in the next general or
// floating-point register, or on the stack at its natural size and
// alignment once they run out. A struct of up to 4 floats or doubles goes in
// floating-point registers; another of up to 16 bytes in general ones; a
// bigger one by reference, to a copy. Variadic arguments all go on the
// stack, 8 bytes each.

typedef struct {
  u32 ngrn, nsrn, nsaa;
} PsAbi;

static bool ps_hfa_rec(Parser *p, TypeId t, TypeId *base, u32 *count) {
  t = ps_strip(p, t);
  u8 k = type_kind(&p->tt, t);
  if (k == TY_VECTOR) {
    // A short vector: an element of a homogeneous aggregate of vectors of
    // its size
    u64 size = type_size(&p->tt, t);
    if (size != 8 && size != 16) {
      return false;
    }
    if (*base != 0 && (type_kind(&p->tt, *base) != TY_VECTOR ||
                       type_size(&p->tt, *base) != size)) {
      return false;
    }
    *base = t;
    *count += 1;
    return *count <= 4;
  }
  if (k == TY_FLOAT || k == TY_DOUBLE || k == TY_LDOUBLE) {
    TypeId b = k == TY_FLOAT ? T_FLOAT : T_DOUBLE;
    if (*base != 0 && *base != b) {
      return false;
    }
    *base = b;
    *count += 1;
    return *count <= 4;
  }
  if (k == TY_ARRAY) {
    if (!type_is_complete(&p->tt, t)) {
      return false;
    }
    u64 n = type_array_length(&p->tt, t);
    u32 c = 0;
    if (!ps_hfa_rec(p, type_base(&p->tt, t), base, &c)) {
      return false;
    }
    *count += c * (u32)n;
    return n <= 4 && *count <= 4;
  }
  if (k == TY_STRUCT || k == TY_UNION) {
    if (!type_is_complete(&p->tt, t)) {
      return false;
    }
    const TagInfo *info = type_tag(&p->tt, t);
    const Field *fs = type_fields(&p->tt);
    u32 most = 0;
    for (u32 i = 0; i < info->field_count; i++) {
      const Field *f = &fs[info->field_start + i];
      if (f->flags & FF_BITFIELD) {
        return false;
      }
      u32 c = 0;
      if (!ps_hfa_rec(p, f->type, base, &c)) {
        return false;
      }
      if (k == TY_STRUCT) {
        *count += c;
      } else if (c > most) {
        most = c;
      }
    }
    *count += most;
    return *count <= 4;
  }
  return false;
}

// Whether t is a homogeneous floating-point aggregate: count members of
// type *elem
static bool ps_hfa(Parser *p, TypeId t, TypeId *elem, u32 *count) {
  TypeId base = 0;
  u32 c = 0;
  if (!ps_hfa_rec(p, t, &base, &c) || c == 0 || c > 4) {
    return false;
  }
  if (type_size(&p->tt, ps_strip(p, t)) != c * type_size(&p->tt, base)) {
    return false;
  }
  *elem = base;
  *count = c;
  return true;
}

static u32 ps_align_up(u32 v, u32 a) {
  return (v + a - 1) & ~(a - 1);
}

// Where an argument or parameter of type t goes: its location word, *aux
// its size, *byref when a struct goes by reference
static u32 ps_abi_place(Parser *p, PsAbi *s, TypeId t, bool anon, u32 *aux, bool *byref) {
  t = ps_strip(p, t);
  *byref = false;
  u32 size = (u32)type_size(&p->tt, t);
  if (ps_is_mem(p, t)) {
    TypeId e;
    u32 cnt;
    if (!anon && ps_hfa(p, t, &e, &cnt)) {
      u32 es = (u32)type_size(&p->tt, e);
      if (s->nsrn + cnt <= 8) {
        u32 w = ir_loc(LOC_FPR_AGG, s->nsrn, cnt);
        s->nsrn += cnt;
        *aux = es;
        return w;
      }
      s->nsrn = 8;
      s->nsaa = ps_align_up(s->nsaa, 8);
      u32 w = ir_loc(LOC_STACK_AGG, 0, s->nsaa);
      *aux = size;
      s->nsaa += ps_align_up(size, 8);
      return w;
    }
    if (size > 16) {
      *byref = true;
      size = 8;
      goto scalar;
    }
    u32 n = (size + 7) / 8;
    if (!anon) {
      // Apple's variant of the procedure call standard does not start
      // 16-byte aligned aggregates at an even register
      if (s->ngrn + n <= 8) {
        u32 w = ir_loc(LOC_GPR_AGG, s->ngrn, 0);
        s->ngrn += n;
        *aux = size;
        return w;
      }
      s->ngrn = 8;
    }
    s->nsaa = ps_align_up(s->nsaa, type_align(&p->tt, t) == 16 ? 16 : 8);
    u32 w = ir_loc(LOC_STACK_AGG, 0, s->nsaa);
    *aux = size;
    s->nsaa += ps_align_up(size, 8);
    return w;
  }
scalar:
  if (anon) {
    s->nsaa = ps_align_up(s->nsaa, 8);
    u32 w = ir_loc(LOC_STACK, 0, s->nsaa);
    *aux = 8;
    s->nsaa += 8;
    return w;
  }
  bool fl = !*byref && ps_is_float_ir(ps_irty(p, t));
  if (fl && s->nsrn < 8) {
    *aux = size;
    return ir_loc(LOC_FPR, s->nsrn++, 0);
  }
  if (!fl && s->ngrn < 8) {
    *aux = size;
    return ir_loc(LOC_GPR, s->ngrn++, 0);
  }
  if (size == 0) {
    size = 1;
  }
  s->nsaa = ps_align_up(s->nsaa, size > 8 ? 8 : size);
  u32 w = ir_loc(LOC_STACK, 0, s->nsaa);
  *aux = size;
  s->nsaa += size;
  return w;
}

// Where a result of type t comes back: the location word and *aux
static u32 ps_abi_ret(Parser *p, TypeId t, u32 *aux) {
  t = ps_strip(p, t);
  *aux = 0;
  if (type_is_void(t)) {
    return ir_loc(LOC_NONE, 0, 0);
  }
  if (ps_is_mem(p, t)) {
    TypeId e;
    u32 cnt;
    u32 size = (u32)type_size(&p->tt, t);
    if (ps_hfa(p, t, &e, &cnt)) {
      *aux = (u32)type_size(&p->tt, e);
      return ir_loc(LOC_FPR_AGG, 0, cnt);
    }
    *aux = size;
    return size > 16 ? ir_loc(LOC_X8, 0, 0) : ir_loc(LOC_GPR_AGG, 0, 0);
  }
  *aux = (u32)type_size(&p->tt, t);
  return ps_is_float_ir(ps_irty(p, t)) ? ir_loc(LOC_FPR, 0, 0) : ir_loc(LOC_GPR, 0, 0);
}

// The default argument promotions
static TypeId ps_arg_promote(Parser *p, TypeId t) {
  t = ps_strip(p, t);
  if (type_is_integer(&p->tt, t)) {
    return type_promote(&p->tt, t);
  }
  if (TY_UNQUAL(t) == T_FLOAT) {
    return T_DOUBLE;
  }
  return t;
}

// Emits a call of callee, a pointer to a function of type ft, with the n
// rvalue arguments; returns the result's value
static u32 ps_gen_call(Parser *p, u32 callee, TypeId ft, const Operand *args, u32 n) {
  if (!p->emit) {
    return 0;
  }
  const Type *fr = type_rec(&p->tt, ft);
  bool proto = (fr->flags & TF_PROTO) != 0;
  bool variadic = (fr->flags & TF_VARIADIC) != 0;
  const u32 *pp = (const u32 *)(void *)p->tt.params.data + fr->extra;
  u32 nparams = pp[0];
  const u32 *params = pp + 1;
  PsAbi s = {0};
  u64 start = p->call_words.len;
  BufAppend(&p->call_words, &n, 4);
  for (u32 i = 0; i < n; i++) {
    TypeId t;
    u32 v = ps_val(p, &args[i]);
    if (proto && i < nparams) {
      t = params[i];
    } else {
      t = ps_arg_promote(p, args[i].type);
      v = ps_cvt(p, v, args[i].type, t);
    }
    bool anon = variadic && i >= nparams;
    u32 aux;
    bool byref;
    u32 w = ps_abi_place(p, &s, t, anon, &aux, &byref);
    if (byref) {
      u32 tmp = ps_temp(p, ps_strip(p, t));
      ps_copy(p, tmp, v, type_size(&p->tt, ps_strip(p, t)));
      v = tmp;
    } else if (anon && !ps_is_mem(p, t) && ps_irty(p, t) == IR_I32) {
      v = ps_cvt(p, v, t, ps_signed(p, t) ? T_LONG : T_ULONG);
    }
    ir_use(&p->ir, v);
    u32 words[3] = {v, w, aux};
    BufAppend(&p->call_words, words, sizeof(words));
  }
  TypeId rt = ps_strip(p, fr->base);
  u32 raux;
  u32 rw = ps_abi_ret(p, rt, &raux);
  u32 dest = 0;
  if (ps_is_mem(p, rt)) {
    dest = ps_temp(p, rt);
    ir_use(&p->ir, dest);
  }
  u32 rwords[3] = {rw, raux, dest};
  BufAppend(&p->call_words, rwords, sizeof(rwords));
  u32 at = ir_extra_add(&p->ir, (const u32 *)(void *)(p->call_words.data + start),
                        (u32)((p->call_words.len - start) / 4));
  p->call_words.len = start;
  u32 r = ir_emit(&p->ir, IR_CALL, ps_is_mem(p, rt) ? IR_VOID : ps_irty(p, rt), 0, callee, at);
  if (dest != 0) {
    return dest;
  }
  if (type_is_integer(&p->tt, rt) && ps_bits(p, rt) < 32) {
    // The callee need not extend a narrow result
    if (type_int_kind(&p->tt, rt) == TY_BOOL) {
      r = ps_e(p, IR_AND, IR_I32, 0, r, ps_k(p, IR_I32, 1));
    } else {
      r = ps_e(p, IR_EXT, IR_I32, ps_lg(ps_bits(p, rt) / 8) | (ps_signed(p, rt) ? MW_SIGNED : 0), r, 0);
    }
  }
  return r;
}

// return, with the value op converted to the result type, or none
static void ps_gen_return(Parser *p, const Operand *op) {
  if (!p->emit) {
    return;
  }
  TypeId t = ps_strip(p, p->fn_ret);
  if (op == NULL || type_is_void(t) || op->kind == OK_ERROR) {
    if (p->fn_is_main && type_is_integer(&p->tt, t)) {
      u32 v = ps_k(p, IR_I32, 0);
      ir_use(&p->ir, v);
      u32 w[3] = {ir_loc(LOC_GPR, 0, 0), 4, v};
      ir_emit(&p->ir, IR_RET, IR_VOID, 0, 0, ir_extra_add(&p->ir, w, 3));
      return;
    }
    ir_emit(&p->ir, IR_RET, IR_VOID, 0, 0, 0);
    return;
  }
  u32 v = ps_val(p, op);
  u32 aux;
  u32 rw = ps_abi_ret(p, t, &aux);
  if (IR_LOC_KIND(rw) == LOC_X8) {
    u32 dst = ps_e(p, IR_LOAD, IR_I64, MW_64, ps_slot_addr(p, p->ret_slot), 0);
    ps_copy(p, dst, v, type_size(&p->tt, t));
    ir_emit(&p->ir, IR_RET, IR_VOID, 0, 0, 0);
    return;
  }
  ir_use(&p->ir, v);
  u32 w[3] = {rw, aux, v};
  ir_emit(&p->ir, IR_RET, IR_VOID, 0, 0, ir_extra_add(&p->ir, w, 3));
}

// --------------------------------------
// Static data
//
// An initializer of static storage is written into p->data, from the
// offset its object starts at, with its relocations in p->data_relocs, and
// copied into the object once the object's size is known.

typedef struct {
  u32 offset; // in the object
  u32 sym;
  i64 addend;
} PsReloc;

// Writes n bytes at off in the static object being initialized
static void ps_data_put(Parser *p, u64 off, const void *src, u64 n) {
  u64 at = p->init.data_start + off;
  if (p->data.len < at + n) {
    u64 old = p->data.len;
    BufExtend(&p->data, at + n - old);
    memset(p->data.data + old, 0, at + n - old);
  }
  memcpy(p->data.data + at, src, n);
}

// Writes the value of a converted scalar initializer at off in the object
// being initialized, or stores it there for an automatic object
static void ps_init_write(Parser *p, Operand *op, TypeId t) {
  if (!p->init.on || op->kind == OK_ERROR) {
    return;
  }
  u64 off = p->init.base + p->init.cur;
  const Field *bf = p->init.field;
  TypeId st = ps_strip(p, t);
  if (!p->init.is_static) {
    if (!p->emit) {
      return;
    }
    u32 base = ps_add_off(p, ps_slot_addr(p, p->init.slot), (i64)off);
    Operand lv = {.type = t, .kind = OK_LVAL, .val = base};
    if (bf != NULL) {
      lv.flags = OF_BITFIELD;
      lv.bit_width = bf->bit_width;
      lv.bit_off = p->init.bit_off;
      lv.bit_unit = p->init.bit_unit;
      lv.val = ps_add_off(p, ps_slot_addr(p, p->init.slot), (i64)(off - p->init.bit_back));
    }
    ps_store(p, &lv, ps_val(p, op));
    return;
  }
  u64 size = type_size(&p->tt, st);
  if (op->kind == OK_CONST) {
    u8 ty = ps_irty(p, st);
    u8 bytes[8] = {0};
    if (ty == IR_F64) {
      memcpy(bytes, &op->v.f, 8);
    } else if (ty == IR_F32) {
      float f = (float)op->v.f;
      memcpy(bytes, &f, 4);
    } else {
      memcpy(bytes, &op->v.u, 8);
    }
    if (bf != NULL) {
      // Merge the field's bits into what is there
      u64 v = op->v.u;
      for (u32 i = 0; i < bf->bit_width; i++) {
        u32 pos = bf->bit_offset + i;
        u64 at = off + pos / 8;
        u8 cur = 0;
        if (p->init.data_start + at < p->data.len) {
          cur = p->data.data[p->init.data_start + at];
        }
        u8 bit = (u8)(1u << (pos % 8));
        cur = (u8)(((v >> i) & 1) ? (cur | bit) : (cur & ~bit));
        ps_data_put(p, at, &cur, 1);
      }
      return;
    }
    ps_data_put(p, off, bytes, size > 8 ? 8 : size);
    if (size == 16 && ps_is_i128(p, st)) {
      u64 hi = (u64)(ps_const128(op) >> 64);
      ps_data_put(p, off + 8, &hi, 8);
    }
    return;
  }
  if (op->kind == OK_ADDR) {
    u64 v = op->sym == 0 ? op->v.u : 0;
    ps_data_put(p, off, &v, size > 8 ? 8 : size);
    if (op->sym != 0) {
      PsReloc r = {.offset = (u32)off, .sym = ps_sym(p, op->sym), .addend = op->v.i};
      BufAppend(&p->data_relocs, &r, sizeof(r));
    }
    return;
  }
  if (op->kind == OK_RVAL && !(op->flags & OF_RUNTIME)) {
    ps_unsupported(p, op->loc, "this static initializer");
  }
}

// Writes a string literal into a char array at the current offset
static void ps_init_write_string(Parser *p, TypeId array, const Operand *op) {
  if (!p->init.on || p->obj == NULL) {
    return;
  }
  u64 n = type_size(&p->tt, op->type);
  if (type_is_complete(&p->tt, array) && type_size(&p->tt, array) < n) {
    n = type_size(&p->tt, array);
  }
  u64 off = p->init.base + p->init.cur;
  if (p->init.is_static) {
    ps_data_put(p, off, ps_string_bytes(p, op), n);
    return;
  }
  if (!p->emit) {
    return;
  }
  u32 dst = ps_add_off(p, ps_slot_addr(p, p->init.slot), (i64)off);
  ps_copy(p, dst, ps_e(p, IR_SYM, IR_I64, 0, op->sym & ~PS_SYM_ANON, 0), n);
}

// Starts writing the static object for sym; returns the saved state
static PsInit ps_static_begin(Parser *p) {
  PsInit saved = p->init;
  p->init = (PsInit){.on = p->obj != NULL,
                     .is_static = true,
                     .data_start = p->data.len,
                     .reloc_start = p->data_relocs.len,
                     .saved_emit = p->emit};
  p->emit = false;
  return saved;
}

// Ends a static object of type t: defines sym with its bytes
static void ps_static_end(Parser *p, PsInit saved, u32 sym, TypeId t) {
  bool on = p->init.on;
  u64 start = p->init.data_start, rstart = p->init.reloc_start;
  p->emit = p->init.saved_emit;
  p->init = saved;
  if (!on || p->errors > 0) {
    p->data.len = start;
    p->data_relocs.len = rstart;
    return;
  }
  u64 size = type_is_complete(&p->tt, t) ? type_size(&p->tt, t) : 0;
  if (p->data.len < start + size) {
    u64 old = p->data.len;
    BufExtend(&p->data, start + size - old);
    memset(p->data.data + old, 0, start + size - old);
  }
  bool relocs = p->data_relocs.len > rstart;
  bool is_const = (TY_QUALS(t) & TQ_CONST) != 0;
  if (type_kind(&p->tt, t) == TY_ARRAY) {
    TypeId e = t;
    while (type_kind(&p->tt, e) == TY_ARRAY) {
      e = type_base(&p->tt, e);
    }
    is_const = (TY_QUALS(e) & TQ_CONST) != 0;
  }
  ObjSection sec = is_const ? (relocs ? SEC_DCONST : SEC_CONST) : SEC_DATA;
  if (p->tls_def) {
    sec = SEC_TDATA;
  }
  u32 align = type_is_complete(&p->tt, t) ? type_align(&p->tt, t) : 1;
  u32 at = obj_define(p->obj, sym, sec, align);
  BufAppend(&p->obj->bytes[sec], p->data.data + start, size);
  const PsReloc *r = (const PsReloc *)(void *)(p->data_relocs.data + rstart);
  u32 nr = (u32)((p->data_relocs.len - rstart) / sizeof(PsReloc));
  for (u32 k = 0; k < nr; k++) {
    if (r[k].offset + 8 <= size) {
      obj_reloc(p->obj, sec, at + r[k].offset, r[k].sym, (i32)r[k].addend, RL_ABS64);
    }
  }
  p->data.len = start;
  p->data_relocs.len = rstart;
}

// Defines sym as a zero-filled object of type t
static void ps_define_bss(Parser *p, u32 sym, TypeId t) {
  if (p->obj == NULL || (obj_sym(p->obj, sym)->flags & SYM_DEFINED)) {
    return;
  }
  u64 size = type_is_complete(&p->tt, t) ? type_size(&p->tt, t) : 0;
  u32 align = type_is_complete(&p->tt, t) ? type_align(&p->tt, t) : 1;
  ObjSection sec = p->tls_def ? SEC_TBSS : SEC_BSS;
  u32 at = obj_align(p->obj, sec, align);
  ObjSym *x = obj_sym(p->obj, sym);
  x->sec = (u8)(sec + 1);
  x->value = at;
  x->flags |= SYM_DEFINED;
  p->obj->zero_size[sec] += size ? size : 1;
}

// Defines the variable of declaration di as zeros of type t
static void ps_define_zero(Parser *p, u32 di, TypeId t) {
  u32 sym = ps_decl_sym(p, di);
  if (!(ps_decl(p, di)->flags & DF_THREAD)) {
    ps_define_bss(p, sym, t);
    return;
  }
  if (obj_sym(p->obj, sym)->flags & SYM_DEFINED) {
    return;
  }
  u32 init = ps_tls_init_sym(p, sym);
  p->tls_def = true;
  ps_define_bss(p, init, t);
  p->tls_def = false;
  ps_tls_descriptor(p, sym, init);
}

// Starts initializing an automatic object in slot; returns the saved state
static PsInit ps_auto_begin(Parser *p, u32 slot, TypeId t) {
  PsInit saved = p->init;
  p->init = (PsInit){.on = p->emit, .slot = slot};
  if (p->emit && ps_is_mem(p, t)) {
    u32 addr = ps_slot_addr(p, slot);
    p->init.zero = ps_e(p, IR_ZERO, IR_VOID, 0, addr,
                        type_is_complete(&p->tt, t) ? (u32)type_size(&p->tt, t) : 0);
  }
  return saved;
}

// Ends an automatic object's initializer; t is its type, now complete
static void ps_auto_end(Parser *p, PsInit saved, TypeId t) {
  if (p->emit && type_is_complete(&p->tt, t)) {
    u32 size = (u32)type_size(&p->tt, t);
    ir_slots(&p->ir)[p->init.slot].size = size ? size : 1;
    if (p->init.zero) {
      ir_insts(&p->ir)[p->init.zero].b = size;
    }
  }
  p->init = saved;
}

// The storage unit a bit-field at byte off of a record of type rec is
// accessed through: its offset back from off, its size, and the field's bit
// in it
static void ps_bit_unit(Parser *p, TypeId rec, u32 off, const Field *f, u32 *back,
                        u8 *unit, u8 *bit) {
  u32 s = (u32)type_size(&p->tt, ps_strip(p, f->type));
  u64 total = (u64)off * 8 + f->bit_offset;
  u64 rsize = type_size(&p->tt, ps_strip(p, rec));
  if (s >= 1 && s <= 8) {
    u64 ustart = total / (s * 8) * s;
    if (total + f->bit_width <= (ustart + s) * 8 && ustart + s <= rsize) {
      *back = off - (u32)ustart;
      *unit = (u8)s;
      *bit = (u8)(total - ustart * 8);
      return;
    }
  }
  u32 need = (f->bit_offset + f->bit_width + 7) / 8;
  u32 u = need <= 1 ? 1 : need <= 2 ? 2 : need <= 4 ? 4 : 8;
  *back = 0;
  *unit = (u8)u;
  *bit = f->bit_offset;
}

// --------------------------------------
// Functions

// The block a label starts
static u32 ps_label_block(Parser *p, u32 name) {
  Label *l = &p->labels[name];
  if (l->block == 0 && p->gen_fn) {
    l->block = ir_block_new(&p->ir) + 1;
  }
  return l->block - 1;
}

// The symbol a label's address is taken through
static u32 ps_label_sym(Parser *p, u32 name) {
  Label *l = &p->labels[name];
  if (l->sym == 0 && p->obj != NULL) {
    l->sym = obj_sym_anon(p->obj, "l_fcc.label") + 1;
    u32 pair[2] = {l->sym - 1, ps_label_block(p, name)};
    BufAppend(&p->label_syms, pair, sizeof(pair));
  }
  return l->sym ? l->sym - 1 : 0;
}

// Starts a function's IR: its parameters stored in slots of their own
static void ps_gen_begin(Parser *p, u32 fn, TypeId ft, u32 pstart, u32 pcount) {
  ir_begin(&p->ir, ps_decl(p, fn)->loc);
  BufReset(&p->label_syms);
  p->emit = true;
  p->gen_fn = true;
  p->brk = p->cont = 0;
  const Decl *fd = ps_decl(p, fn);
  const u8 *nm = ident_name(p->idents, fd->name);
  p->fn_is_main = StrLen(nm) == 4 && memcmp(nm, "main", 4) == 0;
  PsAbi s = {0};
  TypeId rt = ps_strip(p, type_base(&p->tt, ft));
  u32 raux;
  if (IR_LOC_KIND(ps_abi_ret(p, rt, &raux)) == LOC_X8) {
    p->ret_slot = ir_slot(&p->ir, 8, 8);
    u32 v = ps_e(p, IR_ARG, IR_I64, 0, ir_loc(LOC_X8, 0, 0), 0);
    ps_e(p, IR_STORE, IR_VOID, MW_64, ps_slot_addr(p, p->ret_slot), v);
  }
  for (u32 k = 0; k < pcount; k++) {
    u32 di = ps_param_pairs(p)[pstart + 2 * k + 1];
    Decl *x = ps_decl(p, di);
    TypeId t = ps_strip(p, x->type);
    u64 size = type_is_complete(&p->tt, t) ? type_size(&p->tt, t) : 8;
    u32 slot = ir_slot(&p->ir, size, type_is_complete(&p->tt, t) ? type_align(&p->tt, t) : 8);
    x->spare = slot + 1;
    u32 aux;
    bool byref;
    u32 w = ps_abi_place(p, &s, t, false, &aux, &byref);
    u32 kind = IR_LOC_KIND(w);
    u32 dst = ps_slot_addr(p, slot);
    if (byref) {
      u32 ptr;
      if (kind == LOC_STACK) {
        ptr = ps_e(p, IR_ARG, IR_I64, 8, w, 0);
      } else {
        ptr = ps_e(p, IR_ARG, IR_I64, 0, w, 0);
      }
      ps_copy(p, dst, ptr, size);
    } else if (kind == LOC_GPR_AGG || kind == LOC_FPR_AGG || kind == LOC_STACK_AGG) {
      ps_e(p, IR_ARG, IR_VOID, kind == LOC_FPR_AGG ? (u8)aux : (u8)size, w, dst);
    } else {
      u8 ty = ps_irty(p, t);
      u8 fl = 0;
      if (kind == LOC_STACK) {
        fl = (u8)(aux | (ps_signed(p, t) ? 0x10 : 0));
      }
      u32 v = ps_e(p, IR_ARG, ty, fl, w, 0);
      ps_e(p, IR_STORE, IR_VOID, ps_mw(p, t) & ~MW_VOLATILE, dst, v);
    }
  }
  p->va_named = s.nsaa;
}

// Ends a function: compiles its IR into the object
static void ps_gen_end(Parser *p, u32 fn) {
  if (p->ir.open) {
    ps_gen_return(p, NULL);
  }
  p->emit = false;
  p->gen_fn = false;
  if (p->errors > 0 || p->obj == NULL) {
    return;
  }
  u32 sym = ps_decl_sym(p, fn);
  Decl *fd = ps_decl(p, fn);
  ObjSym *x = obj_sym(p->obj, sym);
  if (fd->spare8 & PS_DECL_USED) {
    x->flags |= SYM_KEEP;
  }
  if (fd->linkage == LINK_EXTERNAL) {
    x->flags |= SYM_EXTERN;
    if ((fd->flags & DF_INLINE) && !(fd->spare8 & PS_DECL_EXTDEF)) {
      // C99's inline definition: one copy per program, which the linker
      // picks
      x->flags |= SYM_WEAK | SYM_HIDDEN;
    }
  }
  if (p->print_ir != NULL) {
    const u8 *nm = ident_name(p->idents, fd->name);
    char name[256];
    u32 n = StrLen(nm) < 255 ? StrLen(nm) : 255;
    memcpy(name, nm, n);
    name[n] = 0;
    ir_print(&p->ir, p->obj, name, p->print_ir);
  }
  if (!a64_function(&p->a64, &p->ir, p->obj, sym)) {
    ps_error(p, fd->loc, "function '%.*s' has a frame too large for fastcc",
             PS_NAME(p, fd->name));
    return;
  }
  // Labels whose addresses are taken: what refers to them refers to the
  // function, at their offset. A symbol of their own would split the
  // function in two for the linker.
  u32 nl = (u32)(p->label_syms.len / 8);
  if (nl == 0) {
    return;
  }
  const u32 *ls = (const u32 *)(void *)p->label_syms.data;
  const u32 *bpos = (const u32 *)(void *)p->a64.block_pos.data;
  for (u32 sec = 0; sec < SEC_COUNT; sec++) {
    ObjReloc *r = (ObjReloc *)(void *)p->obj->relocs[sec].data;
    u32 nr = (u32)(p->obj->relocs[sec].len / sizeof(ObjReloc));
    for (u32 j = 0; j < nr; j++) {
      for (u32 k = 0; k < nl; k++) {
        if (r[j].sym == ls[2 * k]) {
          u32 pos = bpos[ls[2 * k + 1]];
          r[j].sym = sym;
          r[j].addend += (i32)(pos == UINT32_MAX ? 0 : pos * 4);
          break;
        }
      }
    }
  }
}

// At the end of a unit: tentative definitions that got no initializer
static void ps_gen_unit_end(Parser *p) {
  if (p->obj == NULL || p->errors > 0) {
    return;
  }
  const u32 *td = (const u32 *)(void *)p->tentatives.data;
  for (u32 k = 0; k < (u32)(p->tentatives.len / 4); k++) {
    Decl *x = ps_decl(p, td[k]);
    u32 s = ps_decl_sym(p, td[k]);
    if (!(obj_sym(p->obj, s)->flags & SYM_DEFINED)) {
      ps_define_zero(p, td[k], x->type);
    }
  }
  obj_drop_unused(p->obj);
}

// --------------------------------------
// Declaration specifiers

typedef enum {
  TS_NONE,
  TS_VOID,
  TS_CHAR,
  TS_INT,
  TS_FLOAT,
  TS_DOUBLE,
  TS_BOOL,
  TS_INT128,
  TS_FLOAT16,
  TS_FP16,
  TS_BF16,
  TS_TYPE, // a typedef name, a tag, typeof or __auto_type: in type
  TS_ERROR,
} TypeSpecKind;

typedef enum { TW_NONE, TW_SHORT, TW_LONG, TW_LONGLONG } TypeSpecWidth;
typedef enum { TSIGN_NONE, TSIGN_SIGNED, TSIGN_UNSIGNED } TypeSpecSign;

typedef struct {
  TypeId type;    // the result, after ps_specs_finish
  u8 storage;
  bool thread;
  bool is_inline;
  bool noreturn;
  bool auto_type; // __auto_type: the type comes from the initializer
  u8 ts, width, sign;
  bool complex;
  u32 quals;
  u32 align;      // _Alignas, bytes
  Attrs attrs;    // attributes on the declaration
  u32 loc;        // the first token
  u32 ts_loc;
  bool any;       // any specifier at all
  bool tag_only;  // a struct, union or enum specifier: may declare a tag
  bool tag_defined;
  bool anon_record; // an untagged struct or union definition
  bool implicit_int;
} DeclSpec;

// Specifier contexts
enum {
  DS_FILE,   // file scope
  DS_BLOCK,  // a declaration in a block
  DS_PARAM,  // a parameter
  DS_MEMBER, // a struct or union member
  DS_TYPE,   // a type name: no storage classes
};

static const char *ps_ts_name(const DeclSpec *ds) {
  switch (ds->ts) {
  case TS_VOID:
    return "void";
  case TS_CHAR:
    return "char";
  case TS_INT:
    return "int";
  case TS_FLOAT:
    return "float";
  case TS_DOUBLE:
    return "double";
  case TS_BOOL:
    return "_Bool";
  case TS_INT128:
    return "__int128";
  case TS_FLOAT16:
    return "_Float16";
  case TS_FP16:
    return "__fp16";
  case TS_BF16:
    return "__bf16";
  default:
    return "type name";
  }
}

static void ps_set_ts(Parser *p, DeclSpec *ds, u8 ts, u32 loc) {
  if (ds->ts != TS_NONE && ds->ts != TS_ERROR) {
    ps_error(p, loc, "cannot combine with previous '%s' declaration specifier",
             ps_ts_name(ds));
    return;
  }
  ds->ts = ts;
  ds->ts_loc = loc;
}

static bool ps_has_type_spec(const DeclSpec *ds) {
  return ds->ts != TS_NONE || ds->width != TW_NONE || ds->sign != TSIGN_NONE ||
         ds->complex;
}

static void ps_record_spec(Parser *p, DeclSpec *ds, u8 kind, u32 ctx);
static void ps_enum_spec(Parser *p, DeclSpec *ds, u32 ctx);

// Applies a mode attribute to an integer or floating type
static TypeId ps_apply_mode(Parser *p, TypeId t, u8 mode, u32 loc) {
  if (mode == MODE_NONE) {
    return t;
  }
  bool is_signed = type_is_integer(&p->tt, t) ? type_is_signed(&p->tt, t) : true;
  TypeId q = TY_QUALS(t);
  switch (mode) {
  case MODE_QI:
    return (is_signed ? T_SCHAR : T_UCHAR) | q;
  case MODE_HI:
    return (is_signed ? T_SHORT : T_USHORT) | q;
  case MODE_SI:
    return (is_signed ? T_INT : T_UINT) | q;
  case MODE_DI:
  case MODE_WORD:
  case MODE_POINTER:
    return (is_signed ? T_LONG : T_ULONG) | q;
  case MODE_TI:
    return (is_signed ? T_INT128 : T_UINT128) | q;
  case MODE_SF:
    return T_FLOAT | q;
  case MODE_DF:
    return T_DOUBLE | q;
  default:
    (void)loc;
    return t;
  }
}

// A copy of type t with another alignment, as an aligned attribute on a
// typedef makes. It is compatible with t: compatibility compares basic types
// by kind and records by their tag.
static TypeId ps_realign(Parser *p, TypeId t, u32 align) {
  if (align == 0 || align == type_align(&p->tt, t)) {
    return t;
  }
  Type r = *type_rec(&p->tt, t);
  if (r.kind == TY_FUNC || r.kind == TY_VOID) {
    return t;
  }
  r.align_log2 = (u8)bits_ctz64(align);
  return types_push(&p->tt, r) | TY_QUALS(t);
}

// Applies the attributes that change a type: vector_size, ext_vector_type
// and mode
static TypeId ps_apply_type_attrs(Parser *p, TypeId t, const Attrs *a, u32 loc) {
  if (a->mode != MODE_NONE) {
    t = ps_apply_mode(p, t, a->mode, loc);
  }
  if (a->vector_size != 0) {
    u64 es = type_size(&p->tt, t);
    if (es == 0 || a->vector_size % es != 0) {
      ps_error(p, loc, "vector size not an integral multiple of component size");
    } else {
      t = type_vector(&p->tt, TY_UNQUAL(t), (u32)(a->vector_size / es)) |
          TY_QUALS(t);
    }
  }
  if (a->ext_vector != 0) {
    t = type_vector(&p->tt, TY_UNQUAL(t), a->ext_vector) | TY_QUALS(t);
  }
  return t;
}

// Works out the type the specifiers name
static void ps_specs_finish(Parser *p, DeclSpec *ds) {
  TypeId t = T_INT;
  u32 loc = ds->ts_loc ? ds->ts_loc : ds->loc;
  switch (ds->ts) {
  case TS_NONE:
    t = T_INT;
    if (ds->width == TW_NONE && ds->sign == TSIGN_NONE && !ds->complex) {
      ds->implicit_int = true;
    }
    if (ds->complex && ds->width == TW_NONE && ds->sign == TSIGN_NONE) {
      t = T_DOUBLE; // _Complex alone is _Complex double, a GNU extension
    }
    break;
  case TS_VOID:
    t = T_VOID;
    break;
  case TS_CHAR:
    t = ds->sign == TSIGN_SIGNED     ? T_SCHAR
        : ds->sign == TSIGN_UNSIGNED ? T_UCHAR
                                     : T_CHAR;
    break;
  case TS_INT:
    break;
  case TS_FLOAT:
    t = T_FLOAT;
    break;
  case TS_DOUBLE:
    t = ds->width == TW_LONG ? T_LDOUBLE : T_DOUBLE;
    break;
  case TS_BOOL:
    t = T_BOOL;
    break;
  case TS_INT128:
    t = ds->sign == TSIGN_UNSIGNED ? T_UINT128 : T_INT128;
    break;
  case TS_FLOAT16:
  case TS_FP16:
    t = T_FLOAT16;
    break;
  case TS_BF16:
    t = T_BF16;
    break;
  case TS_TYPE:
    t = ds->type;
    break;
  case TS_ERROR:
    t = T_INT;
    break;
  }
  if (ds->ts == TS_NONE || ds->ts == TS_INT) {
    bool u = ds->sign == TSIGN_UNSIGNED;
    switch (ds->width) {
    case TW_SHORT:
      t = u ? T_USHORT : T_SHORT;
      break;
    case TW_LONG:
      t = u ? T_ULONG : T_LONG;
      break;
    case TW_LONGLONG:
      t = u ? T_ULLONG : T_LLONG;
      break;
    default:
      if (!(ds->ts == TS_NONE && ds->complex && ds->sign == TSIGN_NONE)) {
        t = u ? T_UINT : T_INT;
      }
      break;
    }
  } else if (ds->ts != TS_TYPE && ds->ts != TS_ERROR) {
    // Widths and signs go only with char, int and double
    if (ds->width != TW_NONE &&
        !(ds->ts == TS_DOUBLE && ds->width == TW_LONG)) {
      const char *w = ds->width == TW_SHORT ? "short"
                      : ds->width == TW_LONG ? "long"
                                             : "long long";
      ps_error(p, loc, "'%s %s' is invalid", w, ps_ts_name(ds));
    }
    if (ds->sign != TSIGN_NONE && ds->ts != TS_CHAR && ds->ts != TS_INT128) {
      ps_error(p, loc, "'%s' cannot be signed or unsigned", ps_ts_name(ds));
    }
  } else if (ds->ts == TS_TYPE &&
             (ds->width != TW_NONE || ds->sign != TSIGN_NONE)) {
    ps_error(p, loc, "cannot combine with previous declaration specifier");
  }
  if (ds->complex) {
    if (type_is_arith(&p->tt, t) && type_kind(&p->tt, t) != TY_COMPLEX) {
      t = type_complex(&p->tt, TY_UNQUAL(t));
    }
  }
  t |= ds->quals;
  t = ps_apply_type_attrs(p, t, &ds->attrs, loc);
  ds->type = t;
}

static TypeId ps_typeof(Parser *p, bool unqual) {
  u32 loc = p->tok.loc;
  ps_advance(p);
  if (!ps_expect(p, TOK_LPAREN)) {
    return T_INT;
  }
  TypeId t;
  if (ps_starts_type_name(p)) {
    t = ps_type_name(p);
  } else {
    Operand op;
    bool saved = p->emit;
    p->emit = false;
    ps_expr(p, &op);
    p->emit = saved;
    t = op.type;
    if (op.flags & OF_BITFIELD) {
      ps_error(p, loc, "invalid application of 'typeof' to bit-field");
    }
  }
  ps_expect(p, TOK_RPAREN);
  if (unqual) {
    t = TY_UNQUAL(t);
  }
  return t;
}

// _Alignas(type) or _Alignas(expression): the alignment in bytes
static u32 ps_alignas(Parser *p) {
  ps_advance(p);
  if (!ps_expect(p, TOK_LPAREN)) {
    return 0;
  }
  u32 align = 0;
  if (ps_starts_type_name(p)) {
    TypeId t = ps_type_name(p);
    align = type_align(&p->tt, t);
  } else {
    Operand op;
    u32 loc = p->tok.loc;
    ps_cond_expr(p, &op);
    i64 v;
    if (op.kind == OK_ERROR) {
    } else if (!ps_fold_int(p, &op, &v)) {
      ps_error(p, loc, "expression is not an integer constant expression");
    } else if (v != 0 && (v < 0 || (v & (v - 1)) != 0)) {
      ps_error(p, loc, "requested alignment is not a power of 2");
    } else {
      align = (u32)v;
    }
  }
  ps_expect(p, TOK_RPAREN);
  return align;
}

// Whether the token can follow a declarator's name, so an unknown identifier
// before it is the name, with the type missing
static bool ps_valid_after_name(const PPToken *t) {
  switch (t->kind) {
  case TOK_LBRACKET:
  case TOK_LPAREN:
  case TOK_RPAREN:
  case TOK_SEMI:
  case TOK_COMMA:
  case TOK_ASSIGN:
  case TOK_LBRACE:
  case TOK_COLON:
    return true;
  case PS_TOK_KW:
    return t->aux == ID_ASM;
  default:
    return false;
  }
}

// --------------------------------------
// Typo correction
//
// Where Clang finds no declaration for a name, it looks for a visible one,
// or a keyword, within a small edit distance, says "did you mean", and
// carries on as if the name had been spelled that way. What is tried
// depends on where the name is, so the callers pass flags.

enum {
  TY_TYPES = 1 << 0,      // typedef names
  TY_VALUES = 1 << 1,     // variables, functions, enumerators
  TY_VARS_ONLY = 1 << 2,  // of the values, variables and parameters alone
  TY_OBJECTS = 1 << 3,    // of the values, no functions
  TY_KW_TYPES = 1 << 4,   // type specifiers and storage classes
  TY_KW_EXPR = 1 << 5,    // sizeof, _Alignof
  TY_KW_REST = 1 << 6,    // statements in a function, typedef outside one
};

#define PS_TYPO_LIMIT 50

// The Levenshtein distance of a and b, or a number over bound once it is
// sure to be
static u32 ps_edit_distance(const u8 *a, u32 n, const u8 *b, u32 m, u32 bound) {
  u32 row[257];
  if (m > 256) {
    return bound + 1;
  }
  for (u32 j = 0; j <= m; j++) {
    row[j] = j;
  }
  for (u32 i = 1; i <= n; i++) {
    u32 diag = row[0];
    row[0] = i;
    u32 best = row[0];
    for (u32 j = 1; j <= m; j++) {
      u32 up = row[j];
      u32 v = diag + (a[i - 1] != b[j - 1]);
      if (row[j - 1] + 1 < v) {
        v = row[j - 1] + 1;
      }
      if (up + 1 < v) {
        v = up + 1;
      }
      row[j] = v;
      diag = up;
      if (v < best) {
        best = v;
      }
    }
    if (best > bound) {
      return bound + 1;
    }
  }
  return row[m];
}

typedef struct {
  const u8 *name;
  u32 len;
  u32 bound;
  u32 best;  // edit distance of the best so far
  u32 ties;  // how many share it
  u32 decl;  // the best: a declaration
  u32 kw;    // or a keyword
} Typo;

static void ps_typo_try(Typo *t, const u8 *c, u32 m, u32 decl, u32 kw) {
  u32 diff = m > t->len ? m - t->len : t->len - m;
  if (diff != 0 && t->len / diff < 3) {
    return;
  }
  u32 ed = ps_edit_distance(t->name, t->len, c, m, t->bound);
  if (ed > t->bound || ed == 0) {
    return;
  }
  if (ed < t->best) {
    t->best = ed;
    t->ties = 1;
    t->decl = decl;
    t->kw = kw;
  } else if (ed == t->best) {
    t->ties++;
  }
}

static void ps_typo_kw(Parser *p, Typo *t, u32 id) {
  if (p->kw.of[id] != KW_NONE) {
    const u8 *c = ident_name(p->idents, id);
    ps_typo_try(t, c, StrLen(c), 0, id);
  }
}

// Looks for what name may be a typo of. Returns false if nothing is close
// enough, or two things are equally close; otherwise *decl is the
// declaration meant, or 0 and *kw the keyword.
static bool ps_typo(Parser *p, u32 name, u32 loc, u32 flags, u32 *decl, u32 *kw) {
  if (p->typos >= PS_TYPO_LIMIT || p->typo_failed == loc) {
    return false;
  }
  p->typos++;
  Typo t = {.name = ident_name(p->idents, name)};
  t.len = StrLen(t.name);
  t.bound = (t.len + 2) / 3;
  t.best = UINT32_MAX;
  u32 n = (u32)(p->decls.len / sizeof(Decl));
  for (u32 d = 1; d < n; d++) {
    const Decl *x = ps_decl(p, d);
    if (x->name == 0 || ps_lookup(p, x->name) != d) {
      continue; // shadowed or out of scope
    }
    bool ok;
    switch (x->kind) {
    case DK_TYPEDEF:
      ok = (flags & TY_TYPES) && !(x->flags & DF_INVALID);
      break;
    case DK_VAR:
    case DK_PARAM:
      ok = (flags & TY_VALUES) != 0;
      break;
    case DK_ENUM_CONST:
      ok = (flags & TY_VALUES) && !(flags & TY_VARS_ONLY);
      break;
    case DK_FUNC:
      ok = (flags & TY_VALUES) && !(flags & (TY_VARS_ONLY | TY_OBJECTS));
      break;
    default:
      ok = false;
    }
    if (ok) {
      const u8 *c = ident_name(p->idents, x->name);
      ps_typo_try(&t, c, StrLen(c), d, 0);
    }
  }
  if (flags & TY_KW_TYPES) {
    static const u16 kws[] = {ID_CHAR,   ID_CONST,    ID_DOUBLE,   ID_ENUM,     ID_FLOAT,
                              ID_INT,    ID_LONG,     ID_SHORT,    ID_SIGNED,   ID_STRUCT,
                              ID_UNION,  ID_UNSIGNED, ID_VOID,     ID_VOLATILE, ID__COMPLEX,
                              ID__IMAGINARY, ID_EXTERN, ID_INLINE, ID_STATIC,   ID_TYPEDEF,
                              ID_RESTRICT, ID_TYPEOF};
    for (u32 i = 0; i < LEX_COUNT(kws); i++) {
      ps_typo_kw(p, &t, kws[i]);
    }
    ps_typo_kw(p, &t, p->kw.of[ID_BOOL] != KW_NONE ? ID_BOOL : ID__BOOL);
  }
  if (flags & TY_KW_EXPR) {
    ps_typo_kw(p, &t, ID_SIZEOF);
    ps_typo_kw(p, &t, ID__ALIGNOF);
  }
  if (flags & TY_KW_REST) {
    if (p->fn_decl != 0) {
      static const u16 kws[] = {ID_DO, ID_ELSE, ID_FOR, ID_GOTO, ID_IF, ID_RETURN, ID_SWITCH, ID_WHILE};
      for (u32 i = 0; i < LEX_COUNT(kws); i++) {
        ps_typo_kw(p, &t, kws[i]);
      }
      if (p->breaks > 0) {
        ps_typo_kw(p, &t, ID_BREAK);
      }
      if (p->loops > 0) {
        ps_typo_kw(p, &t, ID_CONTINUE);
      }
      if (p->switches.len > 0) {
        ps_typo_kw(p, &t, ID_CASE);
        ps_typo_kw(p, &t, ID_DEFAULT);
      }
    } else {
      ps_typo_kw(p, &t, ID_TYPEDEF);
    }
  }
  if (t.best == UINT32_MAX || t.len / t.best < 3 || t.ties > 1) {
    p->typo_failed = loc;
    return false;
  }
  *decl = t.decl;
  *kw = t.kw;
  return true;
}

// Makes the current token the keyword a typo was taken for
static void ps_become_kw(Parser *p, u32 kw) {
  p->tok.kind = PS_TOK_KW;
  p->tok.aux = p->kw.of[kw];
  p->tok.payload = kw;
}

// The name a typo correction found, for the message
static const u8 *ps_typo_name(Parser *p, u32 decl, u32 kw) {
  return ident_name(p->idents, decl != 0 ? ps_decl(p, decl)->name : kw);
}

static bool ps_tag_name_kind(Parser *p, u32 name, u8 *kind) {
  u32 b = p->tags[name];
  if (b == 0) {
    return false;
  }
  *kind = type_kind(&p->tt, ps_tagb(p, b)->type);
  return true;
}

// Parses declaration specifiers into ds. Returns false if there were none.
static bool ps_decl_specs(Parser *p, DeclSpec *ds, u32 ctx) {
  memset(ds, 0, sizeof(*ds));
  ds->loc = p->tok.loc;
  for (;;) {
    u32 loc = p->tok.loc;
    if (ps_is(p, TOK_IDENT)) {
      if (ps_has_type_spec(ds)) {
        break;
      }
      u32 name = p->tok.payload;
      u32 d = ps_lookup(p, name);
      if (d != 0 && ps_decl(p, d)->kind == DK_TYPEDEF) {
        // A typedef name, unless it is being redeclared as a parameter
        // name after the type: handled by ps_has_type_spec above
        ds->ts = (ps_decl(p, d)->flags & DF_INVALID) ? TS_ERROR : TS_TYPE;
        ds->type = ps_decl(p, d)->type;
        ds->ts_loc = loc;
        ds->any = true;
        ps_advance(p);
        continue;
      }
      if (ctx == DS_TYPE && !ds->any) {
        break;
      }
      if (ctx == DS_TYPE) {
        // A type name with qualifiers and no type: Clang takes the
        // identifier for a type it does not know
        u32 td, tk;
        if (ps_typo(p, name, loc, TY_TYPES | TY_KW_TYPES, &td, &tk)) {
          ps_error(p, loc, "unknown type name '%.*s'; did you mean '%s'?", PS_NAME(p, name),
                   (const char *)ps_typo_name(p, td, tk));
          if (td != 0) {
            ds->ts = TS_TYPE;
            ds->type = ps_decl(p, td)->type;
            ds->ts_loc = loc;
            ps_advance(p);
          } else {
            ps_become_kw(p, tk);
          }
          continue;
        }
        ps_error(p, loc, "unknown type name '%.*s'", PS_NAME(p, name));
        ds->ts = TS_ERROR;
        ds->ts_loc = loc;
        ps_advance(p);
        continue;
      }
      // Not a type: either the declarator's name with the type missing, or
      // a type name that is not declared
      const PPToken *next = ps_peek(p, 1);
      if (ps_valid_after_name(next) &&
          !(ctx == DS_PARAM && next->kind == TOK_LPAREN && 0)) {
        break;
      }
      u8 tk;
      if (ps_tag_name_kind(p, name, &tk)) {
        const char *kw = tk == TY_STRUCT ? "struct" : tk == TY_UNION ? "union" : "enum";
        ps_error(p, loc, "must use '%s' tag to refer to type '%.*s'", kw,
                 PS_NAME(p, name));
        ds->ts = TS_TYPE;
        ds->type = ps_tagb(p, p->tags[name])->type;
        ds->ts_loc = loc;
        ds->any = true;
        ps_advance(p);
        continue;
      }
      if (next->kind == TOK_LPAREN) {
        break; // x(...): the declarator, a function with its type missing
      }
      u32 td, tkw;
      if (ps_typo(p, name, loc, TY_TYPES | TY_KW_TYPES, &td, &tkw)) {
        ps_error(p, loc, "unknown type name '%.*s'; did you mean '%s'?", PS_NAME(p, name),
                 (const char *)ps_typo_name(p, td, tkw));
        if (td != 0) {
          ds->ts = TS_TYPE;
          ds->type = ps_decl(p, td)->type;
          ds->ts_loc = loc;
          ds->any = true;
          ps_advance(p);
        } else {
          ps_become_kw(p, tkw); // read again, as the keyword
        }
        continue;
      }
      ps_error(p, loc, "unknown type name '%.*s'", PS_NAME(p, name));
      ds->ts = TS_ERROR;
      ds->ts_loc = loc;
      ds->any = true;
      ps_advance(p);
      continue;
    }
    if (ps_is(p, TOK_LBRACKET) && ps_peek(p, 1)->kind == TOK_LBRACKET) {
      ps_attributes(p, &ds->attrs);
      ds->any = true;
      continue;
    }
    if (!ps_is(p, PS_TOK_KW)) {
      break;
    }
    u32 kw = p->tok.aux;
    switch (kw) {
    case ID_TYPEDEF:
    case ID_EXTERN:
    case ID_STATIC:
    case ID_AUTO:
    case ID_REGISTER:
    case ID___PRIVATE_EXTERN__: {
      if (ctx == DS_TYPE || ctx == DS_MEMBER) {
        if (ctx == DS_MEMBER) {
          ps_error(p, loc, "type name does not allow storage class to be specified");
        } else {
          ps_error(p, loc, "type name does not allow storage class to be specified");
        }
        ps_advance(p);
        continue;
      }
      u8 sc = kw == ID_TYPEDEF    ? SC_TYPEDEF
              : kw == ID_EXTERN   ? SC_EXTERN
              : kw == ID_STATIC   ? SC_STATIC
              : kw == ID_AUTO     ? SC_AUTO
              : kw == ID_REGISTER ? SC_REGISTER
                                  : SC_PRIVATE_EXTERN;
      if (ds->storage != SC_NONE && ds->storage != sc) {
        ps_error(p, loc, "cannot combine with previous '%s' declaration specifier",
                 ds->storage == SC_TYPEDEF  ? "typedef"
                 : ds->storage == SC_EXTERN ? "extern"
                 : ds->storage == SC_STATIC ? "static"
                 : ds->storage == SC_AUTO   ? "auto"
                 : ds->storage == SC_REGISTER ? "register"
                                              : "__private_extern__");
      } else {
        ds->storage = sc;
      }
      break;
    }
    case ID__THREAD_LOCAL:
    case ID___THREAD:
      ds->thread = true;
      break;
    case ID_INLINE:
      ds->is_inline = true;
      break;
    case ID__NORETURN:
      ds->noreturn = true;
      break;
    case ID_CONST:
      ds->quals |= TQ_CONST;
      break;
    case ID_VOLATILE:
      ds->quals |= TQ_VOLATILE;
      break;
    case ID_RESTRICT:
      ds->quals |= TQ_RESTRICT;
      break;
    case ID__NONNULL:
    case ID__NULLABLE:
    case ID__NULLABLE_RESULT:
    case ID__NULL_UNSPECIFIED:
    case ID___EXTENSION__:
      break;
    case ID__ATOMIC:
      if (ps_peek(p, 1)->kind == TOK_LPAREN) {
        ps_advance(p);
        ps_advance(p);
        TypeId t = ps_type_name(p);
        ps_expect(p, TOK_RPAREN);
        ps_set_ts(p, ds, TS_TYPE, loc);
        ds->type = type_atomic(&p->tt, t);
        ds->any = true;
        continue;
      }
      // _Atomic as a qualifier: applied when the specifiers are done
      ds->attrs.flags |= AT_ANY;
      break;
    case ID_VOID:
      ps_set_ts(p, ds, TS_VOID, loc);
      break;
    case ID_CHAR:
      ps_set_ts(p, ds, TS_CHAR, loc);
      break;
    case ID_INT:
      ps_set_ts(p, ds, TS_INT, loc);
      break;
    case ID_FLOAT:
      ps_set_ts(p, ds, TS_FLOAT, loc);
      break;
    case ID_DOUBLE:
      ps_set_ts(p, ds, TS_DOUBLE, loc);
      break;
    case ID__BOOL:
      ps_set_ts(p, ds, TS_BOOL, loc);
      break;
    case ID___INT128:
      ps_set_ts(p, ds, TS_INT128, loc);
      break;
    case ID__FLOAT16:
      ps_set_ts(p, ds, TS_FLOAT16, loc);
      break;
    case ID___FP16:
      ps_set_ts(p, ds, TS_FP16, loc);
      break;
    case ID___BF16:
      ps_set_ts(p, ds, TS_BF16, loc);
      break;
    case ID_SHORT:
      if (ds->width != TW_NONE) {
        ps_error(p, loc, "cannot combine with previous '%s' declaration specifier",
                 ds->width == TW_SHORT ? "short" : ds->width == TW_LONG ? "long" : "long long");
      } else {
        ds->width = TW_SHORT;
      }
      break;
    case ID_LONG:
      if (ds->width == TW_NONE) {
        ds->width = TW_LONG;
      } else if (ds->width == TW_LONG) {
        ds->width = TW_LONGLONG;
      } else {
        ps_error(p, loc, "cannot combine with previous '%s' declaration specifier",
                 ds->width == TW_SHORT ? "short" : "long long");
      }
      break;
    case ID_SIGNED:
    case ID_UNSIGNED: {
      u8 s = kw == ID_SIGNED ? TSIGN_SIGNED : TSIGN_UNSIGNED;
      if (ds->sign != TSIGN_NONE && ds->sign != s) {
        ps_error(p, loc, "cannot combine with previous '%s' declaration specifier",
                 ds->sign == TSIGN_SIGNED ? "signed" : "unsigned");
      } else {
        ds->sign = s;
      }
      break;
    }
    case ID__COMPLEX:
      ds->complex = true;
      break;
    case ID__IMAGINARY:
      ps_error(p, loc, "imaginary types are not supported");
      break;
    case ID_STRUCT:
    case ID_UNION:
      if (ps_has_type_spec(ds) && ds->ts != TS_ERROR) {
        ps_set_ts(p, ds, TS_TYPE, loc); // reports it
      }
      ps_record_spec(p, ds, kw == ID_STRUCT ? TY_STRUCT : TY_UNION, ctx);
      ds->any = true;
      continue;
    case ID_ENUM:
      if (ps_has_type_spec(ds) && ds->ts != TS_ERROR) {
        ps_set_ts(p, ds, TS_TYPE, loc);
      }
      ps_enum_spec(p, ds, ctx);
      ds->any = true;
      continue;
    case ID_TYPEOF:
    case ID_TYPEOF_UNQUAL: {
      TypeId t = ps_typeof(p, kw == ID_TYPEOF_UNQUAL);
      ps_set_ts(p, ds, TS_TYPE, loc);
      ds->type = t;
      ds->any = true;
      continue;
    }
    case ID___AUTO_TYPE:
      ps_set_ts(p, ds, TS_TYPE, loc);
      ds->type = T_INT;
      ds->auto_type = true;
      break;
    case ID__ALIGNAS: {
      u32 a = ps_alignas(p);
      if (a > ds->align) {
        ds->align = a;
      }
      ds->attrs.flags |= AT_ALIGNED;
      ds->any = true;
      continue;
    }
    case ID___ATTRIBUTE__:
      ps_attributes(p, &ds->attrs);
      ds->any = true;
      continue;
    default:
      goto done;
    }
    ds->any = true;
    ps_advance(p);
  }
done:
  if (!ds->any) {
    return false;
  }
  ps_specs_finish(p, ds);
  return true;
}

// --------------------------------------
// Attributes

// An attribute's name without surrounding __, as in __packed__
static void ps_attr_name(const Parser *p, u32 id, char *out, u32 cap) {
  const u8 *s = ident_name(p->idents, id);
  u32 n = StrLen(s);
  if (n > 4 && s[0] == '_' && s[1] == '_' && s[n - 1] == '_' && s[n - 2] == '_') {
    s += 2;
    n -= 4;
  }
  if (n >= cap) {
    n = cap - 1;
  }
  memcpy(out, s, n);
  out[n] = 0;
}

static u32 ps_attr_int(Parser *p, bool *ok) {
  Operand op;
  u32 loc = p->tok.loc;
  ps_assign(p, &op);
  i64 v;
  *ok = false;
  if (op.kind == OK_ERROR) {
    return 0;
  }
  if (!ps_fold_int(p, &op, &v)) {
    ps_error(p, loc, "expression is not an integer constant expression");
    return 0;
  }
  *ok = true;
  return (u32)v;
}

static u8 ps_mode_of(const char *m) {
  static const struct {
    const char *name;
    u8 mode;
  } modes[] = {{"QI", MODE_QI},     {"HI", MODE_HI}, {"SI", MODE_SI},
               {"DI", MODE_DI},     {"TI", MODE_TI}, {"SF", MODE_SF},
               {"DF", MODE_DF},     {"word", MODE_WORD},
               {"pointer", MODE_POINTER}, {"byte", MODE_QI}};
  for (u32 k = 0; k < sizeof(modes) / sizeof(modes[0]); k++) {
    if (strcmp(m, modes[k].name) == 0) {
      return modes[k].mode;
    }
  }
  return MODE_NONE;
}

// One attribute, its name at the current token
static void ps_attribute(Parser *p, Attrs *a) {
  char name[64];
  ps_attr_name(p, p->tok.payload, name, sizeof(name));
  u32 loc = p->tok.loc;
  ps_advance(p);
  // [[gnu::packed]] and the like
  if (ps_is(p, TOK_SCOPE) || (ps_is(p, TOK_COLON) && ps_peek(p, 1)->kind == TOK_COLON)) {
    if (ps_is(p, TOK_SCOPE)) {
      ps_advance(p);
    } else {
      ps_advance(p);
      ps_advance(p);
    }
    if (ps_is(p, TOK_IDENT) || ps_is(p, PS_TOK_KW)) {
      ps_attr_name(p, p->tok.payload, name, sizeof(name));
      ps_advance(p);
    }
  }
  a->flags |= AT_ANY;
  bool args = ps_is(p, TOK_LPAREN);
  if (strcmp(name, "packed") == 0) {
    a->flags |= AT_PACKED;
  } else if (strcmp(name, "transparent_union") == 0) {
    a->flags |= AT_TRANSPARENT_UNION;
  } else if (strcmp(name, "noreturn") == 0) {
    a->flags |= AT_NORETURN;
  } else if (strcmp(name, "overloadable") == 0) {
    a->flags |= AT_OVERLOADABLE;
  } else if (strcmp(name, "weak") == 0) {
    a->flags |= AT_WEAK;
  } else if (strcmp(name, "gnu_inline") == 0) {
    a->flags |= AT_GNU_INLINE;
  } else if (strcmp(name, "used") == 0) {
    a->flags |= AT_USED;
  } else if (strcmp(name, "may_alias") == 0) {
    a->flags |= AT_MAY_ALIAS;
  } else if (strcmp(name, "unavailable") == 0) {
    a->flags |= AT_UNAVAILABLE;
  } else if (strcmp(name, "aligned") == 0 || strcmp(name, "align") == 0) {
    a->flags |= AT_ALIGNED;
    if (!args) {
      if (p->target->max_align > a->aligned) {
        a->aligned = p->target->max_align;
      }
      return;
    }
    ps_advance(p);
    bool ok;
    u32 loc2 = p->tok.loc;
    u32 v = ps_attr_int(p, &ok);
    if (ok) {
      if (v == 0 || (v & (v - 1)) != 0) {
        ps_error(p, loc2, "requested alignment is not a power of 2");
      } else if (v > a->aligned) {
        a->aligned = v;
      }
    }
    ps_expect(p, TOK_RPAREN);
    return;
  } else if (strcmp(name, "vector_size") == 0 && args) {
    ps_advance(p);
    bool ok;
    u32 v = ps_attr_int(p, &ok);
    if (ok) {
      a->vector_size = v;
    }
    ps_expect(p, TOK_RPAREN);
    return;
  } else if ((strcmp(name, "ext_vector_type") == 0 || strcmp(name, "neon_vector_type") == 0 ||
              strcmp(name, "neon_polyvector_type") == 0) &&
             args) {
    // NEON's vector types are vectors of that many elements, as
    // ext_vector_type's
    ps_advance(p);
    bool ok;
    u32 v = ps_attr_int(p, &ok);
    if (ok) {
      a->ext_vector = v;
    }
    ps_expect(p, TOK_RPAREN);
    return;
  } else if (strcmp(name, "mode") == 0 && args) {
    ps_advance(p);
    if (ps_is(p, TOK_IDENT) || ps_is(p, PS_TOK_KW)) {
      char m[32];
      ps_attr_name(p, p->tok.payload, m, sizeof(m));
      a->mode = ps_mode_of(m);
      if (a->mode == MODE_NONE) {
        ps_error(p, p->tok.loc, "unknown machine mode '%s'", m);
      }
      ps_advance(p);
    }
    ps_expect(p, TOK_RPAREN);
    return;
  } else if (strcmp(name, "cleanup") == 0 && args) {
    ps_advance(p);
    if (ps_is(p, TOK_IDENT)) {
      a->cleanup = p->tok.payload;
      if (ps_lookup(p, p->tok.payload) == 0) {
        ps_error(p, p->tok.loc, "use of undeclared identifier '%.*s'",
                 PS_NAME(p, p->tok.payload));
      }
      ps_advance(p);
    }
    ps_expect(p, TOK_RPAREN);
    return;
  } else if (strcmp(name, "availability") == 0 && args) {
    // availability(macos, unavailable) makes uses errors
    ps_advance(p);
    bool macos = false;
    if (ps_is(p, TOK_IDENT)) {
      char plat[32];
      ps_attr_name(p, p->tok.payload, plat, sizeof(plat));
      macos = strcmp(plat, "macos") == 0 || strcmp(plat, "macosx") == 0;
    }
    u32 depth = 0;
    while (!ps_is(p, PP_TOK_EOF) && !(depth == 0 && ps_is(p, TOK_RPAREN))) {
      if (ps_is(p, TOK_LPAREN)) {
        depth++;
      } else if (ps_is(p, TOK_RPAREN)) {
        depth--;
      } else if (macos && ps_is(p, TOK_IDENT)) {
        char w[32];
        ps_attr_name(p, p->tok.payload, w, sizeof(w));
        if (strcmp(w, "unavailable") == 0) {
          a->flags |= AT_UNAVAILABLE;
        }
      }
      ps_advance(p);
    }
    ps_expect(p, TOK_RPAREN);
    return;
  }
  (void)loc;
  if (args) {
    ps_advance(p);
    ps_skip_until(p, SKIP_RPAREN, true);
  }
}

// Any number of __attribute__((...)) and [[...]]
static void ps_attributes(Parser *p, Attrs *a) {
  for (;;) {
    if (ps_is_kw(p, ID___ATTRIBUTE__)) {
      ps_advance(p);
      if (!ps_expect(p, TOK_LPAREN) || !ps_expect(p, TOK_LPAREN)) {
        ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI, true);
        continue;
      }
      while (!ps_is(p, TOK_RPAREN) && !ps_is(p, PP_TOK_EOF)) {
        if (ps_is(p, TOK_IDENT) || ps_is(p, PS_TOK_KW)) {
          ps_attribute(p, a);
        } else if (!ps_is(p, TOK_COMMA)) {
          ps_expected(p, "identifier");
          ps_skip_until(p, SKIP_RPAREN, false);
          break;
        }
        if (!ps_accept(p, TOK_COMMA)) {
          break;
        }
      }
      ps_expect(p, TOK_RPAREN);
      ps_expect(p, TOK_RPAREN);
      continue;
    }
    if (ps_is(p, TOK_LBRACKET) && ps_peek(p, 1)->kind == TOK_LBRACKET) {
      ps_advance(p);
      ps_advance(p);
      while (!ps_is(p, TOK_RBRACKET) && !ps_is(p, PP_TOK_EOF)) {
        if (ps_is(p, TOK_IDENT) || ps_is(p, PS_TOK_KW)) {
          ps_attribute(p, a);
        }
        if (!ps_accept(p, TOK_COMMA)) {
          break;
        }
      }
      ps_expect(p, TOK_RBRACKET);
      ps_expect(p, TOK_RBRACKET);
      continue;
    }
    return;
  }
}

// GNU asm labels: __asm__("name"), after a declarator
// asm("name") after a declarator: the name the object file gives it, kept
// in asm_label
static void ps_asm_label(Parser *p) {
  BufReset(&p->asm_label);
  if (!ps_is_kw(p, ID_ASM)) {
    return;
  }
  ps_advance(p);
  ps_expect(p, TOK_LPAREN);
  if (!ps_is(p, TOK_STRING)) {
    ps_expected(p, "string literal");
  }
  while (ps_is(p, TOK_STRING)) {
    u32 len;
    const u8 *sp = pp_spelling(p->pp, &p->tok, &len);
    // A plain literal: the spelling between its quotes
    if (len >= 2 && sp[0] == '"') {
      BufAppend(&p->asm_label, sp + 1, len - 2);
    }
    ps_advance(p);
  }
  ps_expect(p, TOK_RPAREN);
}

// Gives the name declared with an asm label that symbol name
static void ps_apply_asm_label(Parser *p, u32 name) {
  if (p->asm_label.len == 0 || p->obj == NULL || name == 0 || p->syms[name] != 0) {
    return;
  }
  p->syms[name] = obj_sym_new2(p->obj, "", 0, p->asm_label.data, (u32)p->asm_label.len, 0);
  BufAppend(&p->sym_names, &name, sizeof(name));
}

// --------------------------------------
// Declarators

typedef enum { DV_PTR, DV_ARRAY, DV_FUNC } DerivKind;

enum {
  DVF_PROTO = 1 << 0,
  DVF_VARIADIC = 1 << 1,
  DVF_KNR = 1 << 2,    // an identifier list
  DVF_VLA = 1 << 3,
  DVF_STATIC = 1 << 4, // [static n], allowed only in parameters
  DVF_STAR = 1 << 5,
  DVF_INVALID = 1 << 6, // a parameter's type had an error
  DVF_NEGATIVE = 1 << 7, // an array size that is negative
};

typedef struct {
  u8 kind;
  u8 quals;
  u8 flags;
  u8 spare;
  u32 loc;
  u64 len;    // an array's length, or UINT64_MAX
  u32 pstart; // a function's parameters: pairs of type and declaration
  u32 pcount; // in params
} PsDeriv;

typedef enum {
  D_NAMED,    // a name is required
  D_ABSTRACT, // no name
  D_EITHER,   // a parameter: either
} DeclaratorMode;

typedef struct {
  u32 name; // 0 if none
  u32 loc;  // the name's, or where it would be
  TypeId type;
  Attrs attrs;
  bool is_fn;   // the outermost derivation is a function: may be defined
  u32 pstart, pcount; // that function's parameters
  bool knr;
  bool proto;
  bool invalid;
  bool implicit_deferred; // implicit int, reported if it is not a definition
  u32 knr_loc;            // the identifier list's first name
} Declarator;

static PsDeriv *ps_deriv(const Parser *p, u32 i) {
  return &((PsDeriv *)(void *)p->derivs.data)[i];
}

static u32 ps_deriv_count(const Parser *p) {
  return (u32)(p->derivs.len / sizeof(PsDeriv));
}

static const u32 *ps_param_pairs(const Parser *p) {
  return (const u32 *)(void *)p->params.data;
}

// Whether the current token can start declaration specifiers
static bool ps_starts_specs(Parser *p) {
  if (ps_is(p, TOK_IDENT)) {
    return ps_is_typedef_name(p, p->tok.payload);
  }
  if (ps_is(p, TOK_LBRACKET)) {
    return ps_peek(p, 1)->kind == TOK_LBRACKET;
  }
  if (!ps_is(p, PS_TOK_KW)) {
    return false;
  }
  switch (p->tok.aux) {
  case ID_TYPEDEF:
  case ID_EXTERN:
  case ID_STATIC:
  case ID_AUTO:
  case ID_REGISTER:
  case ID___PRIVATE_EXTERN__:
  case ID__THREAD_LOCAL:
  case ID___THREAD:
  case ID_INLINE:
  case ID__NORETURN:
  case ID_CONST:
  case ID_VOLATILE:
  case ID_RESTRICT:
  case ID__ATOMIC:
  case ID_VOID:
  case ID_CHAR:
  case ID_SHORT:
  case ID_INT:
  case ID_LONG:
  case ID_FLOAT:
  case ID_DOUBLE:
  case ID_SIGNED:
  case ID_UNSIGNED:
  case ID__BOOL:
  case ID__COMPLEX:
  case ID__IMAGINARY:
  case ID___INT128:
  case ID__FLOAT16:
  case ID___FP16:
  case ID___BF16:
  case ID_STRUCT:
  case ID_UNION:
  case ID_ENUM:
  case ID_TYPEOF:
  case ID_TYPEOF_UNQUAL:
  case ID___AUTO_TYPE:
  case ID__ALIGNAS:
  case ID___ATTRIBUTE__:
  case ID__NONNULL:
  case ID__NULLABLE:
  case ID__NULLABLE_RESULT:
  case ID__NULL_UNSPECIFIED:
  case ID___EXTENSION__:
    return true;
  default:
    return false;
  }
}

static void ps_declarator_rec(Parser *p, Declarator *d, u32 mode);
static void ps_declarator(Parser *p, Declarator *d, u32 mode, TypeId base);

// Type qualifiers and attributes after a *
static u8 ps_ptr_quals(Parser *p, Attrs *a) {
  u8 q = 0;
  for (;;) {
    if (ps_is_kw(p, ID_CONST)) {
      q |= TQ_CONST;
    } else if (ps_is_kw(p, ID_VOLATILE)) {
      q |= TQ_VOLATILE;
    } else if (ps_is_kw(p, ID_RESTRICT)) {
      q |= TQ_RESTRICT;
    } else if (ps_is_kw(p, ID__NONNULL) || ps_is_kw(p, ID__NULLABLE) ||
               ps_is_kw(p, ID__NULLABLE_RESULT) ||
               ps_is_kw(p, ID__NULL_UNSPECIFIED) || ps_is_kw(p, ID__ATOMIC)) {
    } else if (ps_is_kw(p, ID___ATTRIBUTE__) ||
               (ps_is(p, TOK_LBRACKET) && ps_peek(p, 1)->kind == TOK_LBRACKET)) {
      ps_attributes(p, a);
      continue;
    } else {
      return q;
    }
    ps_advance(p);
  }
}

// Parses a parameter list after its (, up to and including its )
static void ps_param_list(Parser *p, PsDeriv *dv) {
  dv->kind = DV_FUNC;
  dv->flags = 0;
  ps_scope_push(p, 0);
  u32 local_cap = 256;
  u32 pairs[512];
  u32 n = 0;
  if (ps_is(p, TOK_RPAREN)) {
    ps_advance(p);
    ps_scope_pop(p);
    dv->pstart = (u32)(p->params.len / 4);
    dv->pcount = 0;
    return;
  }
  // An identifier list, as in an old-style definition
  if (ps_is(p, TOK_IDENT) && !ps_is_typedef_name(p, p->tok.payload) &&
      (ps_peek(p, 1)->kind == TOK_COMMA || ps_peek(p, 1)->kind == TOK_RPAREN)) {
    dv->flags |= DVF_KNR;
    for (;;) {
      if (!ps_is(p, TOK_IDENT)) {
        // Clang skips to the ')' and forgets the list
        ps_expected(p, "identifier");
        ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI, false);
        n = 0;
        break;
      }
      Decl pd = {.name = p->tok.payload,
                 .type = T_INT,
                 .loc = p->tok.loc,
                 .kind = DK_PARAM,
                 .depth = p->depth};
      u32 di = ps_new_decl(p, pd);
      if (n < local_cap) {
        pairs[2 * n] = T_INT;
        pairs[2 * n + 1] = di;
        n++;
      }
      ps_advance(p);
      if (!ps_accept(p, TOK_COMMA)) {
        break;
      }
    }
    ps_expect(p, TOK_RPAREN);
    ps_scope_pop(p);
    dv->pstart = (u32)(p->params.len / 4);
    dv->pcount = n;
    BufAppend(&p->params, pairs, (u64)n * 8);
    return;
  }
  dv->flags |= DVF_PROTO;
  for (;;) {
    if (ps_is(p, TOK_ELLIPSIS)) {
      if (n == 0) {
        // (...) alone is C23's; Clang takes it in earlier C as an extension
      }
      dv->flags |= DVF_VARIADIC;
      ps_advance(p);
      break;
    }
    u32 loc = p->tok.loc;
    DeclSpec ds;
    if (!ps_decl_specs(p, &ds, DS_PARAM)) {
      if (!ps_is(p, TOK_IDENT) && !ps_is(p, TOK_STAR) && !ps_is(p, TOK_LPAREN) &&
          !ps_is(p, TOK_CARET)) {
        // Clang gives up on the list here
        ps_expected(p, "parameter declarator");
        ps_expected(p, "')'");
        ps_note(p, dv->loc, "to match this '('");
        ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI, false);
        ps_accept(p, TOK_RPAREN);
        ps_scope_pop(p);
        dv->pstart = (u32)(p->params.len / 4);
        dv->pcount = n;
        BufAppend(&p->params, pairs, (u64)n * 8);
        return;
      }
      // A parameter with no type: implicit int
      memset(&ds, 0, sizeof(ds));
      ds.type = T_INT;
      ds.implicit_int = true;
    }
    if (ds.storage != SC_NONE && ds.storage != SC_REGISTER) {
      ps_error(p, loc, "invalid storage class specifier in function declarator");
    }
    Declarator d;
    p->implicit_pending = ds.implicit_int;
    p->invalid_pending = ds.ts == TS_ERROR;
    ps_declarator(p, &d, D_EITHER, ds.type);
    if (d.knr && d.pcount > 0) {
      ps_knr_error(p, d.knr_loc);
    }
    ps_attributes(p, &d.attrs);
    TypeId t = d.type;
    if (ds.ts == TS_ERROR) {
      dv->flags |= DVF_INVALID;
    }
    // void alone means no parameters
    if (TY_UNQUAL(t) == T_VOID && d.name == 0 && n == 0 &&
        ps_is(p, TOK_RPAREN)) {
      if (TY_QUALS(t)) {
        ps_error(p, loc, "'void' as parameter must not have type qualifiers");
      }
      ps_advance(p);
      ps_scope_pop(p);
      dv->pstart = (u32)(p->params.len / 4);
      dv->pcount = 0;
      return;
    }
    if (TY_UNQUAL(t) == T_VOID) {
      if (d.name != 0) {
        ps_error(p, d.loc, "argument may not have 'void' type");
      } else {
        ps_error(p, loc, "'void' must be the first and only parameter if specified");
      }
      t = T_INT;
    }
    // Arrays and functions as parameters are pointers
    u8 k = type_kind(&p->tt, t);
    if (k == TY_ARRAY) {
      t = type_pointer(&p->tt, type_base(&p->tt, t));
    } else if (k == TY_FUNC) {
      t = type_pointer(&p->tt, t);
    }
    Decl pd = {.name = d.name,
               .type = t,
               .loc = d.name ? d.loc : loc,
               .kind = DK_PARAM,
               .storage = ds.storage,
               .flags = (ds.ts == TS_ERROR || d.invalid) ? DF_INVALID : 0,
               .depth = p->depth};
    u32 di = ps_new_decl(p, pd);
    if (d.name != 0) {
      u32 prev = ps_lookup(p, d.name);
      if (prev != 0 && ps_decl(p, prev)->depth == p->depth) {
        ps_error(p, d.loc, "redefinition of parameter '%.*s'", PS_NAME(p, d.name));
      } else {
        ps_bind(p, 0, d.name, di);
      }
    }
    if (n < local_cap) {
      pairs[2 * n] = t;
      pairs[2 * n + 1] = di;
      n++;
    }
    if (!ps_accept(p, TOK_COMMA)) {
      break;
    }
  }
  if (!ps_is(p, TOK_RPAREN)) {
    ps_expected(p, "')'");
    ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI | SKIP_LBRACE, false);
    ps_accept(p, TOK_RPAREN);
  } else {
    ps_advance(p);
  }
  ps_scope_pop(p);
  dv->pstart = (u32)(p->params.len / 4);
  dv->pcount = n;
  BufAppend(&p->params, pairs, (u64)n * 8);
}

// [ ... ] after its [, up to and including its ]
static void ps_array_suffix(Parser *p, PsDeriv *dv) {
  dv->kind = DV_ARRAY;
  dv->len = UINT64_MAX;
  dv->flags = 0;
  for (;;) {
    if (ps_is_kw(p, ID_STATIC)) {
      dv->flags |= DVF_STATIC;
    } else if (ps_is_kw(p, ID_CONST)) {
      dv->quals |= TQ_CONST;
    } else if (ps_is_kw(p, ID_VOLATILE)) {
      dv->quals |= TQ_VOLATILE;
    } else if (ps_is_kw(p, ID_RESTRICT)) {
      dv->quals |= TQ_RESTRICT;
    } else if (ps_is_kw(p, ID__ATOMIC) || ps_is_kw(p, ID__NONNULL) ||
               ps_is_kw(p, ID__NULLABLE) || ps_is_kw(p, ID__NULL_UNSPECIFIED)) {
    } else {
      break;
    }
    ps_advance(p);
  }
  if (ps_is(p, TOK_RBRACKET)) {
    ps_advance(p);
    return;
  }
  if (ps_is(p, TOK_STAR) && ps_peek(p, 1)->kind == TOK_RBRACKET) {
    dv->flags |= DVF_STAR | DVF_VLA;
    ps_advance(p);
    ps_advance(p);
    return;
  }
  Operand op;
  u32 loc = p->tok.loc;
  ps_assign(p, &op);
  if (op.kind == OK_ERROR) {
    dv->flags |= DVF_INVALID; // the declaration is invalid, as in Clang
  } else {
    ps_rvalue(p, &op);
    if (!type_is_integer(&p->tt, op.type) && !(op.flags & OF_ANY)) {
      char b[200];
      ps_error(p, loc, "size of array has non-integer type '%s'",
               ps_type_str(p, op.type, b, sizeof(b)));
    } else {
      i64 v;
      if (ps_fold_int(p, &op, &v)) {
        bool neg = type_is_signed(&p->tt, op.type) ? v < 0 : false;
        if (neg) {
          dv->len = 0;
          dv->flags |= DVF_NEGATIVE; // marks the error, reported below
          ps_error(p, loc, "array size is negative");
        } else {
          dv->len = (u64)v;
        }
      } else {
        dv->flags |= DVF_VLA;
      }
    }
  }
  if (!ps_is(p, TOK_RBRACKET)) {
    ps_expected(p, "']'");
    ps_skip_until(p, SKIP_RBRACKET | SKIP_SEMI, false);
    ps_accept(p, TOK_RBRACKET);
  } else {
    ps_advance(p);
  }
}

// Whether a ( in a declarator starts a parameter list, not a nested
// declarator
static bool ps_paren_is_params(Parser *p, u32 mode) {
  if (mode == D_NAMED) {
    return false;
  }
  const PPToken *n = ps_peek(p, 1);
  if (n->kind == TOK_RPAREN || n->kind == TOK_ELLIPSIS) {
    return true;
  }
  if (n->kind == TOK_IDENT) {
    return ps_is_typedef_name(p, n->payload);
  }
  if (n->kind == PS_TOK_KW) {
    switch (n->aux) {
    case ID___ATTRIBUTE__:
      return false; // (__attribute__((...)) *p): a nested declarator
    default:
      break;
    }
    // A keyword that starts specifiers
    PPToken save = p->tok;
    p->tok = *n;
    bool r = ps_starts_specs(p);
    p->tok = save;
    return r;
  }
  return false;
}

static void ps_rotate_derivs(Parser *p, u32 start, u32 inner_start,
                             u32 suffix_start) {
  // [start, inner_start): pointers, [inner_start, suffix_start): the nested
  // declarator's, [suffix_start, end): suffixes in source order. The order
  // to apply them is pointers, suffixes from the last, then the nested.
  u32 end = ps_deriv_count(p);
  u32 ni = suffix_start - inner_start, ns = end - suffix_start;
  if (ni == 0 && ns <= 1) {
    return;
  }
  PsDeriv tmp[128];
  PsDeriv *buf = ni + ns <= 128 ? tmp : malloc((u64)(ni + ns) * sizeof(PsDeriv));
  for (u32 k = 0; k < ns; k++) {
    buf[k] = *ps_deriv(p, end - 1 - k);
  }
  for (u32 k = 0; k < ni; k++) {
    buf[ns + k] = *ps_deriv(p, inner_start + k);
  }
  memcpy(ps_deriv(p, inner_start), buf, (u64)(ni + ns) * sizeof(PsDeriv));
  if (buf != tmp) {
    free(buf);
  }
  (void)start;
}

static void ps_declarator_rec(Parser *p, Declarator *d, u32 mode) {
  u32 start = ps_deriv_count(p);
  while (ps_is(p, TOK_STAR) || ps_is(p, TOK_CARET)) {
    // ^ is a block pointer, which Apple's Clang enables by default: kept
    // as a plain pointer
    PsDeriv dv = {.kind = DV_PTR, .loc = p->tok.loc};
    ps_advance(p);
    dv.quals = ps_ptr_quals(p, &d->attrs);
    BufAppend(&p->derivs, &dv, sizeof(dv));
  }
  u32 inner_start = ps_deriv_count(p);
  ps_attributes(p, &d->attrs);
  if (ps_is(p, TOK_LPAREN) && !ps_paren_is_params(p, mode)) {
    u32 lp = p->tok.loc;
    ps_advance(p);
    ps_attributes(p, &d->attrs);
    ps_declarator_rec(p, d, mode);
    if (!ps_accept(p, TOK_RPAREN)) {
      ps_expected(p, "')'"); // at the token, as Clang's closing delimiters
      ps_note(p, lp, "to match this '('");
      d->invalid = true;
      // Clang skips to the matching ')'
      ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI, false);
      ps_accept(p, TOK_RPAREN);
    }
  } else if (ps_is(p, TOK_IDENT) && mode != D_ABSTRACT) {
    d->name = p->tok.payload;
    d->loc = p->tok.loc;
    ps_advance(p);
  } else {
    d->loc = p->tok.loc;
  }
  u32 suffix_start = ps_deriv_count(p);
  for (;;) {
    if (ps_is(p, TOK_LBRACKET) && ps_peek(p, 1)->kind != TOK_LBRACKET) {
      PsDeriv dv = {.loc = p->tok.loc};
      ps_advance(p);
      ps_array_suffix(p, &dv);
      BufAppend(&p->derivs, &dv, sizeof(dv));
    } else if (ps_is(p, TOK_LPAREN)) {
      PsDeriv dv = {.loc = p->tok.loc};
      ps_advance(p);
      ps_param_list(p, &dv);
      BufAppend(&p->derivs, &dv, sizeof(dv));
    } else {
      break;
    }
  }
  ps_rotate_derivs(p, start, inner_start, suffix_start);
}

// Builds the declarator's type from the derivations since start
static void ps_apply_derivs(Parser *p, Declarator *d, u32 start, bool quiet) {
  TypeId t = d->type;
  u32 errors_before = p->stop ? 0 : 0;
  (void)errors_before;
  u32 end = ps_deriv_count(p);
  d->is_fn = false;
  for (u32 i = start; i < end; i++) {
    PsDeriv dv = *ps_deriv(p, i);
    d->is_fn = false;
    if (dv.kind == DV_ARRAY && (dv.flags & DVF_INVALID)) {
      d->invalid = true;
    }
    switch (dv.kind) {
    case DV_PTR:
      t = type_pointer(&p->tt, t) | dv.quals;
      break;
    case DV_ARRAY: {
      u8 k = type_kind(&p->tt, t);
      char b[200];
      if (k == TY_FUNC) {
        if (d->name) {
          if (!quiet) ps_error(p, d->loc, "'%.*s' declared as array of functions of type '%s'",
                   PS_NAME(p, d->name), ps_type_str(p, t, b, sizeof(b)));
        } else {
          if (!quiet) ps_error(p, dv.loc, "array of functions is not allowed");
        }
        d->invalid = true;
        t = T_INT;
      } else if (!type_is_complete(&p->tt, t)) {
        if (!quiet) ps_error(p, dv.loc, "array has incomplete element type '%s'",
                 ps_type_str(p, t, b, sizeof(b)));
        d->invalid = true;
        t = T_INT;
      }
      u8 f = 0;
      if (dv.flags & DVF_VLA) {
        f |= TF_VLA;
      }
      if (dv.flags & DVF_STAR) {
        f |= TF_STAR;
      }
      t = type_array(&p->tt, t, dv.len, f) | dv.quals;
      break;
    }
    case DV_FUNC: {
      u8 k = type_kind(&p->tt, t);
      if (k == TY_ARRAY) {
        if (!quiet) ps_error(p, dv.loc, "function cannot return array type '%s'", "array");
        t = T_INT;
        d->invalid = true;
      } else if (k == TY_FUNC) {
        if (!quiet) ps_error(p, dv.loc, "function cannot return function type");
        t = T_INT;
        d->invalid = true;
      }
      TypeId buf[256];
      u32 n = dv.pcount < 256 ? dv.pcount : 256;
      for (u32 k2 = 0; k2 < n; k2++) {
        buf[k2] = TY_UNQUAL(ps_param_pairs(p)[dv.pstart + 2 * k2]);
      }
      t = type_func(&p->tt, t, buf, n, (dv.flags & DVF_PROTO) != 0,
                    (dv.flags & DVF_VARIADIC) != 0);
      d->is_fn = true;
      if (dv.flags & DVF_INVALID) {
        d->invalid = true;
      }
      d->pstart = dv.pstart;
      d->pcount = dv.pcount;
      d->knr = (dv.flags & DVF_KNR) != 0;
      if (d->knr && dv.pcount > 0) {
        d->knr_loc = ps_decl(p, ps_param_pairs(p)[dv.pstart + 1])->loc;
        if (i + 1 != end) {
          // Only the function a definition defines may have one
          ps_knr_error(p, d->knr_loc);
        }
      }
      d->proto = (dv.flags & DVF_PROTO) != 0;
      break;
    }
    }
  }
  d->type = t;
}

// Parses a declarator for a declaration whose specifiers gave base
static void ps_implicit_int(Parser *p, u32 loc) {
  ps_error(p, loc, "type specifier missing, defaults to 'int'; ISO C99 and later do not support implicit int");
}

static bool ps_is_decl_after_declarator(Parser *p);


static void ps_declarator(Parser *p, Declarator *d, u32 mode, TypeId base) {
  memset(d, 0, sizeof(*d));
  d->type = base;
  bool implicit = p->implicit_pending;
  bool quiet = p->invalid_pending;
  p->implicit_pending = false;
  p->invalid_pending = false;
  u32 start = ps_deriv_count(p);
  ps_declarator_rec(p, d, mode);
  u32 end = ps_deriv_count(p);
  if (implicit && mode != D_EITHER && end > start && ps_deriv(p, end - 1)->kind == DV_FUNC &&
      !ps_is_decl_after_declarator(p)) {
    // A function definition, maybe: Clang reports it when the definition
    // starts, and not at all if it does not
    d->implicit_deferred = true;
  } else if (implicit) {
    // Clang reports it once the declarator is parsed, at its name: after
    // what its parameters say, before what its type says
    ps_implicit_int(p, d->name != 0 ? d->loc : p->tok.loc);
  }
  ps_apply_derivs(p, d, start, quiet);
  p->derivs.len = (u64)start * sizeof(PsDeriv);
}

// A type name, as in a cast or sizeof
static TypeId ps_type_name(Parser *p) {
  DeclSpec ds;
  if (!ps_decl_specs(p, &ds, DS_TYPE)) {
    ps_expected(p, "type");
    return T_INT;
  }
  Declarator d;
  ps_declarator(p, &d, D_ABSTRACT, ds.type);
  ps_attributes(p, &d.attrs);
  return d.type;
}

// Whether the current token starts a type name, for ( type ) and sizeof
static bool ps_starts_type_name(Parser *p) {
  if (ps_is(p, TOK_IDENT)) {
    return ps_is_typedef_name(p, p->tok.payload);
  }
  if (!ps_is(p, PS_TOK_KW)) {
    return false;
  }
  switch (p->tok.aux) {
  case ID_TYPEDEF:
  case ID_EXTERN:
  case ID_STATIC:
  case ID_AUTO:
  case ID_REGISTER:
  case ID_INLINE:
  case ID___THREAD:
  case ID__THREAD_LOCAL:
  case ID___EXTENSION__:
    return false;
  default:
    return ps_starts_specs(p);
  }
}

// --------------------------------------
// Structs, unions and enums

// Finds or makes the tag named name of the kind given. defining: the tag
// is being defined, or declared alone, in this scope.
static TypeId ps_tag(Parser *p, u8 kind, u32 name, u32 loc, bool here) {
  u32 b = p->tags[name];
  if (b != 0) {
    TagBind *tb = ps_tagb(p, b);
    if (!here || tb->depth == p->depth) {
      u8 k = type_kind(&p->tt, tb->type);
      if (k != kind) {
        ps_error(p, loc, "use of '%.*s' with tag type that does not match previous declaration",
                 PS_NAME(p, name));
        ps_note(p, tb->loc, "previous use is here");
        // Clang goes on with a new tag of the kind asked for
      } else {
        return tb->type;
      }
    }
  }
  TypeId t = type_tagged(&p->tt, kind, name, loc);
  TagBind nb = {.type = t, .name = name, .loc = loc, .depth = p->depth};
  u32 index = (u32)(p->tagbs.len / sizeof(TagBind));
  BufAppend(&p->tagbs, &nb, sizeof(nb));
  ps_bind(p, 1, name, index);
  return t;
}

static void ps_static_assert(Parser *p);

static bool ps_is_char_kind(u8 k) {
  return k == TY_CHAR || k == TY_SCHAR || k == TY_UCHAR;
}

// The members of a struct or union, after its {, up to and including its }
static void ps_record_body(Parser *p, TypeId rec, Attrs *ra) {
  u32 mark = (u32)(p->drafts.len / sizeof(FieldDraft));
  bool is_union = type_kind(&p->tt, rec) == TY_UNION;
  u32 pack = p->pack;
  u32 named = 0;
  while (!ps_is(p, TOK_RBRACE) && !ps_is(p, PP_TOK_EOF)) {
    if (ps_accept(p, TOK_SEMI)) {
      continue; // an extra ;, which Clang warns about
    }
    if (ps_is_kw(p, ID__STATIC_ASSERT)) {
      ps_static_assert(p);
      continue;
    }
    u32 loc = p->tok.loc;
    DeclSpec ds;
    if (!ps_decl_specs(p, &ds, DS_MEMBER)) {
      ps_error(p, loc, "type name requires a specifier or qualifier");
      if (!ps_is(p, TOK_IDENT) && !ps_is(p, TOK_STAR) && !ps_is(p, TOK_LPAREN)) {
        ps_skip_until(p, SKIP_SEMI | SKIP_RBRACE, false);
        ps_accept(p, TOK_SEMI);
        continue;
      }
      // Clang goes on with the declarators, which are invalid
      memset(&ds, 0, sizeof(ds));
      ds.ts = TS_ERROR;
      ds.type = T_INT;
    }
    if (ps_is(p, TOK_SEMI)) {
      if (ds.anon_record) {
        FieldDraft f = {.name = 0, .type = ds.type, .bit_width = -1,
                        .align = ds.align > ds.attrs.aligned ? ds.align : ds.attrs.aligned,
                        .packed = (ds.attrs.flags & AT_PACKED) != 0, .anon = true};
        BufAppend(&p->drafts, &f, sizeof(f));
        named++;
      }
      ps_advance(p);
      continue;
    }
    for (;;) {
      Declarator d;
      FieldDraft f = {.bit_width = -1};
      if (ps_is(p, TOK_COLON)) {
        memset(&d, 0, sizeof(d));
        d.type = ds.type;
        d.loc = p->tok.loc;
      } else {
        p->invalid_pending = ds.ts == TS_ERROR;
        ps_declarator(p, &d, D_NAMED, ds.type);
        if (d.knr && d.pcount > 0) {
          ps_knr_error(p, d.knr_loc);
          d.invalid = true;
        }
        if (d.name == 0 && !d.invalid) {
          ps_expected(p, "member name or ';' after declaration specifiers");
          ps_skip_until(p, SKIP_SEMI | SKIP_RBRACE, false);
          break;
        }
      }
      ps_attributes(p, &d.attrs);
      TypeId t = d.type;
      char b[200];
      if (ps_accept(p, TOK_COLON)) {
        Operand op;
        u32 wloc = p->tok.loc;
        ps_cond_expr(p, &op);
        i64 w = 0;
        if (op.kind == OK_ERROR) {
          w = 1;
        } else if (!ps_fold_int(p, &op, &w)) {
          ps_error(p, wloc, "expression is not an integer constant expression");
          w = 1;
        }
        bool ok = true;
        if (!type_is_integer(&p->tt, t)) {
          if (d.name) {
            ps_error(p, d.loc, "bit-field '%.*s' has non-integral type '%s'",
                     PS_NAME(p, d.name), ps_type_str(p, t, b, sizeof(b)));
          } else {
            ps_error(p, wloc, "anonymous bit-field has non-integral type '%s'",
                     ps_type_str(p, t, b, sizeof(b)));
          }
          ok = false;
        } else if (w < 0) {
          if (d.name) {
            ps_error(p, wloc, "bit-field '%.*s' has negative width (%lld)",
                     PS_NAME(p, d.name), (long long)w);
          } else {
            ps_error(p, wloc, "anonymous bit-field has negative width (%lld)",
                     (long long)w);
          }
          ok = false;
        } else if (w == 0 && d.name) {
          ps_error(p, d.loc, "named bit-field '%.*s' has zero width", PS_NAME(p, d.name));
          ok = false;
        } else if ((u64)w > type_int_bits(&p->tt, t) &&
                   type_int_kind(&p->tt, t) != TY_BOOL) {
          if (d.name) {
            ps_error(p, wloc, "width of bit-field '%.*s' (%lld bits) exceeds the width of its type (%u bits)",
                     PS_NAME(p, d.name), (long long)w, type_int_bits(&p->tt, t));
          } else {
            ps_error(p, wloc, "width of anonymous bit-field (%lld bits) exceeds the width of its type (%u bits)",
                     (long long)w, type_int_bits(&p->tt, t));
          }
          ok = false;
        } else if (type_int_kind(&p->tt, t) == TY_BOOL && w > 1) {
          if (d.name) {
            ps_error(p, wloc, "width of bit-field '%.*s' (%lld bits) exceeds the width of its type (1 bit)",
                     PS_NAME(p, d.name), (long long)w);
          }
          ok = false;
        }
        f.bit_width = ok ? (i32)w : -1;
        if (!ok && w > 0) {
          f.bit_width = -1;
        }
      } else if (ds.ts != TS_ERROR && !d.invalid) {
        u8 k = type_kind(&p->tt, t);
        if (k == TY_FUNC) {
          ps_error(p, d.loc, "field '%.*s' declared as a function", PS_NAME(p, d.name));
          t = type_pointer(&p->tt, t);
        } else if (!type_is_complete(&p->tt, t) &&
                   !(k == TY_ARRAY && !(type_rec(&p->tt, t)->flags & TF_VLA))) {
          ps_error(p, d.loc, "field has incomplete type '%s'",
                   ps_type_str(p, t, b, sizeof(b)));
          t = T_INT;
        } else if (k == TY_ARRAY && (type_rec(&p->tt, t)->flags & TF_VLA)) {
          ps_error(p, d.loc, "fields must have a constant size: 'variable length array in structure' extension will never be supported");
          t = T_INT;
        }
      }
      // A duplicate member name
      if (d.name != 0) {
        FieldDraft *all = (FieldDraft *)(void *)p->drafts.data;
        u32 count = (u32)(p->drafts.len / sizeof(FieldDraft));
        for (u32 k = mark; k < count; k++) {
          if (all[k].name == d.name) {
            ps_error(p, d.loc, "duplicate member '%.*s'", PS_NAME(p, d.name));
            break;
          }
        }
      }
      f.name = d.name;
      f.invalid = ds.ts == TS_ERROR || d.invalid;
      if (f.invalid) {
        t = T_INT;
        f.bit_width = -1;
      }
      f.type = ps_apply_type_attrs(p, t, &d.attrs, d.loc);
      u32 al = ds.align;
      if (ds.attrs.aligned > al) {
        al = ds.attrs.aligned;
      }
      if (d.attrs.aligned > al) {
        al = d.attrs.aligned;
      }
      f.align = al;
      f.packed = ((ds.attrs.flags | d.attrs.flags) & AT_PACKED) != 0;
      // A flexible array member must come last
      u32 count = (u32)(p->drafts.len / sizeof(FieldDraft));
      if (count > mark && !f.invalid) {
        FieldDraft *last = &((FieldDraft *)(void *)p->drafts.data)[count - 1];
        TypeId lt = last->type;
        if (type_kind(&p->tt, lt) == TY_ARRAY && !type_is_complete(&p->tt, lt) &&
            last->bit_width < 0) {
          ps_error(p, last->name ? d.loc : d.loc,
                   "flexible array member '%.*s' with type '%s' is not at the end of struct",
                   last->name ? (int)StrLen(ident_name(p->idents, last->name)) : 0,
                   last->name ? ps_name(p, last->name) : "",
                   ps_type_str(p, lt, b, sizeof(b)));
          last->type = type_array(&p->tt, type_base(&p->tt, lt), 0, 0);
        }
      }
      BufAppend(&p->drafts, &f, sizeof(f));
      if (d.name) {
        named++;
      }
      if (!ps_accept(p, TOK_COMMA)) {
        break;
      }
    }
    if (!ps_accept(p, TOK_SEMI)) {
      if (ps_is(p, TOK_RBRACE)) {
        // Clang warns about the missing ;
      } else {
        ps_expected_after(p, "';' at end of declaration list");
        ps_skip_until(p, SKIP_SEMI | SKIP_RBRACE, false);
        ps_accept(p, TOK_SEMI);
      }
    }
  }
  u32 count = (u32)(p->drafts.len / sizeof(FieldDraft));
  FieldDraft *all = (FieldDraft *)(void *)p->drafts.data + mark;
  u32 n = count - mark;
  if (n > 0) {
    FieldDraft *last = &all[n - 1];
    if (type_kind(&p->tt, last->type) == TY_ARRAY &&
        !type_is_complete(&p->tt, last->type) && last->bit_width < 0) {
      if (named <= 1 && !is_union) {
        ps_error(p, p->tok.loc, "flexible array member '%.*s' not allowed in otherwise empty struct",
                 last->name ? (int)StrLen(ident_name(p->idents, last->name)) : 0,
                 last->name ? ps_name(p, last->name) : "");
      }
    }
  }
  ps_expect(p, TOK_RBRACE);
  ps_attributes(p, ra);
  RecordAttrs attrs = {.packed = (ra->flags & AT_PACKED) != 0,
                       .align = ra->aligned,
                       .max_align = pack};
  type_layout(&p->tt, rec, all, n, attrs);
  p->drafts.len = (u64)mark * sizeof(FieldDraft);
}

static void ps_record_spec(Parser *p, DeclSpec *ds, u8 kind, u32 ctx) {
  u32 loc = p->tok.loc;
  ps_advance(p);
  Attrs ra = {0};
  ps_attributes(p, &ra);
  u32 name = 0;
  u32 name_loc = p->tok.loc;
  if (ps_is(p, TOK_IDENT)) {
    name = p->tok.payload;
    ps_advance(p);
  } else if (!ps_is(p, TOK_LBRACE)) {
    ps_expected(p, "identifier or '{'");
    ds->ts = TS_ERROR;
    return;
  }
  ps_attributes(p, &ra);
  TypeId t;
  if (ps_is(p, TOK_LBRACE)) {
    if (name != 0) {
      t = ps_tag(p, kind, name, name_loc, true);
      if (type_is_complete(&p->tt, t)) {
        ps_error(p, name_loc, "redefinition of '%.*s'", PS_NAME(p, name));
        ps_note(p, type_tag(&p->tt, t)->def_loc, "previous definition is here");
        t = type_tagged(&p->tt, kind, name, name_loc);
      }
    } else {
      t = type_tagged(&p->tt, kind, 0, loc);
      ds->anon_record = true;
    }
    type_tag(&p->tt, t)->def_loc = name_loc;
    ps_advance(p);
    ps_record_body(p, t, &ra);
    ds->tag_defined = true;
  } else {
    bool alone = ps_is(p, TOK_SEMI) && !ps_has_type_spec(ds) &&
                 ctx != DS_PARAM && ctx != DS_TYPE;
    t = ps_tag(p, kind, name, name_loc, alone);
  }
  ds->tag_only = true;
  if (ds->ts == TS_NONE) {
    ds->ts = TS_TYPE;
    ds->ts_loc = loc;
  }
  ds->type = t;
}

static void ps_enum_spec(Parser *p, DeclSpec *ds, u32 ctx) {
  u32 loc = p->tok.loc;
  ps_advance(p);
  Attrs ea = {0};
  ps_attributes(p, &ea);
  u32 name = 0;
  u32 name_loc = p->tok.loc;
  if (ps_is(p, TOK_IDENT)) {
    name = p->tok.payload;
    ps_advance(p);
  } else if (!ps_is(p, TOK_LBRACE) && !ps_is(p, TOK_COLON)) {
    ps_expected(p, "identifier or '{'");
    ds->ts = TS_ERROR;
    return;
  }
  ps_attributes(p, &ea);
  TypeId fixed = 0;
  if (ps_is(p, TOK_COLON) && ctx != DS_MEMBER) {
    ps_advance(p);
    fixed = TY_UNQUAL(ps_type_name(p));
  }
  TypeId t;
  if (ps_is(p, TOK_LBRACE)) {
    if (name != 0) {
      t = ps_tag(p, TY_ENUM, name, name_loc, true);
      if (type_is_complete(&p->tt, t)) {
        ps_error(p, name_loc, "redefinition of '%.*s'", PS_NAME(p, name));
        ps_note(p, type_tag(&p->tt, t)->def_loc, "previous definition is here");
        t = type_tagged(&p->tt, TY_ENUM, name, name_loc);
      }
    } else {
      t = type_tagged(&p->tt, TY_ENUM, 0, loc);
    }
    type_tag(&p->tt, t)->def_loc = name_loc;
    ps_advance(p);
    i64 next = 0;
    bool next_ok = true;
    i64 lo = 0, hi = 0;
    bool any = false;
    u32 first = (u32)(p->decls.len / sizeof(Decl));
    while (!ps_is(p, TOK_RBRACE) && !ps_is(p, PP_TOK_EOF)) {
      if (!ps_is(p, TOK_IDENT)) {
        ps_expected(p, "identifier");
        ps_skip_until(p, SKIP_RBRACE | SKIP_SEMI, false);
        break;
      }
      u32 en = p->tok.payload;
      u32 eloc = p->tok.loc;
      ps_advance(p);
      Attrs ca = {0};
      ps_attributes(p, &ca);
      i64 v = next;
      if (ps_accept(p, TOK_ASSIGN)) {
        Operand op;
        u32 vloc = p->tok.loc;
        ps_cond_expr(p, &op);
        if (op.kind != OK_ERROR) {
          ps_rvalue(p, &op);
          if (!ps_fold_int(p, &op, &v)) {
            ps_error(p, vloc, "expression is not an integer constant expression");
            v = next;
          } else if (!type_is_signed(&p->tt, op.type) && v < 0 &&
                     type_int_bits(&p->tt, op.type) == 64) {
            // A large unsigned value: kept as its bits
          }
        }
      } else if (!next_ok) {
        ps_error(p, eloc, "overflow in enumeration value");
      }
      u32 prev = ps_lookup(p, en);
      if (prev != 0 && ps_decl(p, prev)->depth == p->depth) {
        Decl *pd = ps_decl(p, prev);
        if (pd->kind == DK_ENUM_CONST) {
          ps_error(p, eloc, "redefinition of enumerator '%.*s'", PS_NAME(p, en));
        } else {
          ps_error(p, eloc, "redefinition of '%.*s' as different kind of symbol",
                   PS_NAME(p, en));
        }
        ps_note(p, pd->loc, "previous definition is here");
      }
      TypeId ct = (v >= INT32_MIN && v <= INT32_MAX) ? T_INT
                  : (v >= 0 && v <= (i64)UINT32_MAX) ? T_UINT
                                                     : T_LONG;
      Decl ed = {.name = en,
                 .type = ct,
                 .loc = eloc,
                 .kind = DK_ENUM_CONST,
                 .depth = p->depth,
                 .value = v};
      u32 di = ps_new_decl(p, ed);
      ps_bind(p, 0, en, di);
      if (!any || v < lo) {
        lo = v;
      }
      if (!any || v > hi) {
        hi = v;
      }
      any = true;
      next_ok = v != INT64_MAX;
      next = v + (next_ok ? 1 : 0);
      if (!ps_accept(p, TOK_COMMA)) {
        break;
      }
    }
    ps_expect(p, TOK_RBRACE);
    ps_attributes(p, &ea);
    // The underlying type, as GCC and Clang pick it
    TypeId ut;
    if (fixed != 0) {
      ut = fixed;
    } else if (ea.flags & AT_PACKED) {
      if (lo >= 0) {
        ut = hi <= 0xFF ? T_UCHAR : hi <= 0xFFFF ? T_USHORT : hi <= (i64)UINT32_MAX ? T_UINT : T_ULONG;
      } else {
        ut = (lo >= -128 && hi <= 127) ? T_SCHAR
             : (lo >= -32768 && hi <= 32767) ? T_SHORT
             : (lo >= INT32_MIN && hi <= INT32_MAX) ? T_INT : T_LONG;
      }
    } else if (lo >= 0) {
      ut = hi <= (i64)UINT32_MAX ? T_UINT : T_ULONG;
    } else {
      ut = (lo >= INT32_MIN && hi <= INT32_MAX) ? T_INT : T_LONG;
    }
    Type *r = type_rec(&p->tt, t);
    r->base = ut;
    r->flags |= TF_COMPLETE;
    r->size = (u32)type_size(&p->tt, ut);
    r->align_log2 = type_rec(&p->tt, ut)->align_log2;
    // Enumerators that do not fit int take the enum's type
    u32 last = (u32)(p->decls.len / sizeof(Decl));
    for (u32 k = first; k < last; k++) {
      Decl *e = ps_decl(p, k);
      if (e->kind == DK_ENUM_CONST && e->type != T_INT) {
        e->type = ut;
      }
    }
    ds->tag_defined = true;
  } else {
    bool alone = ps_is(p, TOK_SEMI) && !ps_has_type_spec(ds) &&
                 ctx != DS_PARAM && ctx != DS_TYPE;
    t = ps_tag(p, TY_ENUM, name, name_loc, alone);
    if (fixed != 0 && !type_is_complete(&p->tt, t)) {
      Type *r = type_rec(&p->tt, t);
      r->base = fixed;
      r->flags |= TF_COMPLETE;
      r->size = (u32)type_size(&p->tt, fixed);
      r->align_log2 = type_rec(&p->tt, fixed)->align_log2;
    } else if (!type_is_complete(&p->tt, t)) {
      // A forward reference to an enum: Clang allows it as an extension
      // with the size of int
      Type *r = type_rec(&p->tt, t);
      r->size = 4;
      r->align_log2 = 2;
    }
  }
  ds->tag_only = true;
  if (ds->ts == TS_NONE) {
    ds->ts = TS_TYPE;
    ds->ts_loc = loc;
  }
  ds->type = t;
}

// --------------------------------------
// Declarations

// The declaration with linkage that a block-scope extern declaration
// refers to, following the names it hides
static u32 ps_linked_decl(const Parser *p, u32 d) {
  while (d != 0) {
    const Decl *x = ps_decl(p, d);
    if (x->linkage != LINK_NONE) {
      return d;
    }
    d = x->shadow;
  }
  return 0;
}

// Declares what a declarator names. Returns the declaration's index.
// The PS_DECL_* bits a declaration gives
static u8 ps_decl_bits(const DeclSpec *ds, u8 sc, const Attrs *attrs) {
  u8 bits = 0;
  if (attrs->flags & AT_GNU_INLINE) {
    // GNU's inline: extern inline makes no external definition
    if (!(ds->is_inline && sc == SC_EXTERN)) {
      bits |= PS_DECL_EXTDEF;
    }
  } else if (!ds->is_inline || sc == SC_EXTERN) {
    bits |= PS_DECL_EXTDEF;
  }
  if (attrs->flags & AT_USED) {
    bits |= PS_DECL_USED;
  }
  if (attrs->flags & AT_WEAK) {
    bits |= PS_DECL_WEAK;
  }
  return bits;
}

static u32 ps_declare(Parser *p, const DeclSpec *ds, Declarator *d,
                      bool has_init, bool is_def) {
  char b1[200], b2[200];
  u32 name = d->name;
  TypeId t = d->type;
  u8 kind = ds->storage == SC_TYPEDEF ? DK_TYPEDEF
            : type_kind(&p->tt, t) == TY_FUNC ? DK_FUNC
                                              : DK_VAR;
  if (d->invalid || ds->ts == TS_ERROR) {
    // Clang declares it as invalid, which silences what follows from it
    if (name == 0) {
      return 0;
    }
    u32 prev = ps_lookup(p, name);
    if (prev != 0 && ps_decl(p, prev)->depth == p->depth) {
      return prev;
    }
    // A typedef whose specifiers were right keeps the type it recovered
    // to: Clang's uses of it see that type
    bool typed = kind == DK_TYPEDEF && ds->ts != TS_ERROR;
    Decl x = {.name = name,
              .type = kind == DK_FUNC || typed ? t : T_INT,
              .loc = d->loc,
              .kind = kind,
              .storage = ds->storage,
              .flags = typed ? 0 : DF_INVALID,
              .linkage = kind == DK_TYPEDEF ? LINK_NONE : LINK_EXTERNAL,
              .depth = p->depth,
              .shadow = prev};
    u32 di = ps_new_decl(p, x);
    ps_bind(p, 0, name, di);
    return di;
  }
  Attrs attrs = ds->attrs;
  attrs.flags |= d->attrs.flags;
  if (d->attrs.aligned > attrs.aligned) {
    attrs.aligned = d->attrs.aligned;
  }
  if (d->attrs.mode != MODE_NONE) {
    attrs.mode = d->attrs.mode;
  }
  if (d->attrs.vector_size) {
    attrs.vector_size = d->attrs.vector_size;
  }
  if (d->attrs.ext_vector) {
    attrs.ext_vector = d->attrs.ext_vector;
  }
  if (kind != DK_FUNC && (d->attrs.mode || d->attrs.vector_size || d->attrs.ext_vector)) {
    t = ps_apply_type_attrs(p, t, &d->attrs, d->loc);
  }
  if (kind == DK_TYPEDEF && (attrs.flags & AT_ALIGNED) && attrs.aligned) {
    // An aligned attribute on a typedef can lower the alignment too
    t = ps_realign(p, t, attrs.aligned);
  }
  u8 sc = ds->storage;
  if (kind == DK_FUNC) {
    if (ds->thread) {
      ps_error(p, d->loc, "'_Thread_local' is only allowed on variable declarations");
    }
    if (p->depth > 0 && sc == SC_STATIC) {
      ps_error(p, d->loc, "function declared in block scope cannot have 'static' storage class");
      sc = SC_EXTERN;
    }
    if (p->depth > 0 && (sc == SC_AUTO || sc == SC_REGISTER)) {
      ps_error(p, d->loc, "illegal storage class on function");
    }
    if (has_init) {
      ps_error(p, d->loc, "illegal initializer (only variables can be initialized)");
    }
  } else {
    if (ds->is_inline && kind != DK_TYPEDEF) {
      ps_error(p, ds->loc, "'inline' can only appear on functions");
    }
    if (ds->is_inline && kind == DK_TYPEDEF) {
      ps_error(p, ds->loc, "'inline' can only appear on functions");
    }
    if (ds->noreturn) {
      ps_error(p, ds->loc, "'_Noreturn' can only appear on functions");
    }
    if (kind == DK_TYPEDEF && has_init) {
      ps_error(p, d->loc, "illegal initializer (only variables can be initialized)");
    }
  }
  if (kind == DK_VAR) {
    if (p->depth == 0 && (sc == SC_AUTO || sc == SC_REGISTER)) {
      ps_error(p, d->loc, "illegal storage class on file-scoped variable");
      sc = SC_NONE;
    }
    if (p->depth > 0 && sc == SC_EXTERN && has_init) {
      ps_error(p, d->loc, "declaration of block scope identifier with linkage cannot have an initializer");
    }
    if (ds->thread && p->depth > 0 && sc != SC_STATIC && sc != SC_EXTERN) {
      ps_error(p, d->loc, "'_Thread_local' variables must have global storage");
    }
    if (TY_UNQUAL(t) == T_VOID && sc != SC_EXTERN) {
      ps_error(p, d->loc, "variable has incomplete type 'void'");
      d->invalid = true;
    }
  }
  // Linkage
  u8 linkage = LINK_NONE;
  u32 prev = name != 0 ? ps_lookup(p, name) : 0;
  Decl *pd = prev != 0 ? ps_decl(p, prev) : NULL;
  bool same_scope = pd != NULL && pd->depth == p->depth;
  if (kind == DK_FUNC || (kind == DK_VAR && (p->depth == 0 || sc == SC_EXTERN))) {
    if (sc == SC_STATIC) {
      linkage = LINK_INTERNAL;
    } else if (sc == SC_EXTERN || sc == SC_PRIVATE_EXTERN || kind == DK_FUNC) {
      u32 linked = ps_linked_decl(p, prev);
      if (linked != 0 && ps_decl(p, linked)->linkage == LINK_INTERNAL &&
          (same_scope || p->depth > 0)) {
        linkage = LINK_INTERNAL;
      } else {
        linkage = LINK_EXTERNAL;
      }
    } else {
      linkage = LINK_EXTERNAL;
    }
  }
  if (name == 0) {
    return 0;
  }
  // A declaration with linkage in a block refers to the one outside
  if (p->depth > 0 && linkage != LINK_NONE && !same_scope) {
    u32 linked = ps_linked_decl(p, prev);
    if (linked != 0) {
      Decl *ld = ps_decl(p, linked);
      if ((ld->kind == DK_FUNC || ld->kind == DK_VAR) &&
          !type_compatible(&p->tt, ld->type, t) &&
          !(ld->flags & DF_OVERLOADABLE)) {
        if (kind == DK_FUNC) {
          ps_error(p, d->loc, "conflicting types for '%.*s'", PS_NAME(p, name));
        } else {
          ps_error(p, d->loc, "redeclaration of '%.*s' with a different type: '%s' vs '%s'",
                   PS_NAME(p, name), ps_type_str(p, t, b1, sizeof(b1)),
                   ps_type_str(p, ld->type, b2, sizeof(b2)));
        }
        ps_note(p, ld->loc, "previous declaration is here");
      }
    }
  }
  // A builtin redeclared: Clang requires its own type
  if (prev == 0 && kind == DK_FUNC && ps_builtin_conflicts(p, name, t)) {
    ps_error(p, d->loc, "conflicting types for '%.*s'", PS_NAME(p, name));
  }
  // A function declared implicitly in a block that has ended
  if (prev == 0 && p->depth == 0 && p->implicits.len > 0) {
    const u32 *im = (const u32 *)(void *)p->implicits.data;
    for (u32 k = 0; k < (u32)(p->implicits.len / 4); k++) {
      const Decl *id = ps_decl(p, im[k]);
      if (id->name != name) {
        continue;
      }
      if (kind != DK_FUNC) {
        ps_error(p, d->loc, "redefinition of '%.*s' as different kind of symbol",
                 PS_NAME(p, name));
        ps_note(p, id->loc, "previous definition is here");
      } else if (!type_compatible(&p->tt, id->type, t)) {
        ps_error(p, d->loc, "conflicting types for '%.*s'", PS_NAME(p, name));
        ps_note(p, id->loc, "previous implicit declaration is here");
      }
      break;
    }
  }
  if (same_scope) {
    if (pd->kind != kind) {
      bool params = pd->kind == DK_PARAM && kind == DK_VAR;
      if (params) {
        ps_error(p, d->loc, "redefinition of '%.*s'", PS_NAME(p, name));
      } else {
        ps_error(p, d->loc, "redefinition of '%.*s' as different kind of symbol",
                 PS_NAME(p, name));
      }
      ps_note(p, pd->loc, "previous definition is here");
      // Clang keeps the earlier declaration
      return prev;
    }
    if (kind == DK_TYPEDEF) {
      if (!type_compatible(&p->tt, pd->type, t) ||
          TY_QUALS(pd->type) != TY_QUALS(t)) {
        ps_error(p, d->loc, "typedef redefinition with different types ('%s' vs '%s')",
                 ps_type_str(p, t, b1, sizeof(b1)),
                 ps_type_str(p, pd->type, b2, sizeof(b2)));
        ps_note(p, pd->loc, "previous definition is here");
      }
      return prev;
    }
    if (linkage == LINK_NONE || pd->linkage == LINK_NONE) {
      // Two declarations in a block, at least one without linkage
      if (sc == SC_EXTERN && pd->linkage == LINK_NONE) {
        ps_error(p, d->loc, "extern declaration of '%.*s' follows non-extern declaration",
                 PS_NAME(p, name));
      } else if (pd->linkage != LINK_NONE && linkage == LINK_NONE) {
        ps_error(p, d->loc, "non-extern declaration of '%.*s' follows extern declaration",
                 PS_NAME(p, name));
      } else {
        ps_error(p, d->loc, "redefinition of '%.*s'", PS_NAME(p, name));
      }
      ps_note(p, pd->loc, "previous definition is here");
      return prev;
    }
    bool overloadable = ((pd->flags & DF_OVERLOADABLE) != 0) ||
                        (attrs.flags & AT_OVERLOADABLE);
    if (overloadable) {
      // Clang overloads these by type: each is its own function
      u32 di = ps_new_decl(p, (Decl){.name = name, .type = t, .loc = d->loc,
                                     .kind = kind, .storage = sc,
                                     .flags = DF_OVERLOADABLE,
                                     .linkage = linkage, .depth = p->depth,
                                     .shadow = prev});
      ps_bind(p, 0, name, di);
      return di;
    }
    if (!type_compatible(&p->tt, pd->type, t)) {
      if (pd->flags & DF_BUILTIN) {
        // A library function redeclared otherwise: Clang warns
        pd->type = t;
        pd->flags &= (u16)~DF_BUILTIN;
      } else if (kind == DK_FUNC) {
        ps_error(p, d->loc, "conflicting types for '%.*s'", PS_NAME(p, name));
        ps_note(p, pd->loc, "previous declaration is here");
        return prev;
      } else {
        ps_error(p, d->loc, "redefinition of '%.*s' with a different type: '%s' vs '%s'",
                 PS_NAME(p, name), ps_type_str(p, t, b1, sizeof(b1)),
                 ps_type_str(p, pd->type, b2, sizeof(b2)));
        ps_note(p, pd->loc, "previous definition is here");
        return prev;
      }
    } else {
      pd->type = type_composite(&p->tt, pd->type, t);
    }
    if (pd->linkage == LINK_EXTERNAL && sc == SC_STATIC) {
      ps_error(p, d->loc, "static declaration of '%.*s' follows non-static declaration",
               PS_NAME(p, name));
      ps_note(p, pd->loc, "previous declaration is here");
    } else if (pd->linkage == LINK_INTERNAL && kind == DK_VAR && sc == SC_NONE) {
      ps_error(p, d->loc, "non-static declaration of '%.*s' follows static declaration",
               PS_NAME(p, name));
      ps_note(p, pd->loc, "previous declaration is here");
    }
    if (kind == DK_VAR && ((pd->flags & DF_THREAD) != 0) != ds->thread) {
      if (ds->thread) {
        ps_error(p, d->loc, "thread-local declaration of '%.*s' follows non-thread-local declaration",
                 PS_NAME(p, name));
      } else {
        ps_error(p, d->loc, "non-thread-local declaration of '%.*s' follows thread-local declaration",
                 PS_NAME(p, name));
      }
      ps_note(p, pd->loc, "previous declaration is here");
    }
    if (is_def && (pd->flags & DF_DEFINED)) {
      ps_error(p, d->loc, "redefinition of '%.*s'", PS_NAME(p, name));
      ps_note(p, pd->loc, "previous definition is here");
    }
    if (is_def) {
      pd->flags |= DF_DEFINED;
      pd->loc = d->loc;
    }
    pd->flags &= (u16)~DF_IMPLICIT;
    if (ds->is_inline) {
      pd->flags |= DF_INLINE;
    }
    if (attrs.flags & AT_UNAVAILABLE) {
      pd->flags |= DF_UNAVAILABLE;
    }
    pd->spare8 |= ps_decl_bits(ds, sc, &attrs);
    return prev;
  }
  if (kind == DK_FUNC && (pd == NULL || p->depth == 0)) {
    // A function declared before only implicitly, or in a block
    u32 linked = ps_linked_decl(p, prev);
    if (linked != 0 && ps_decl(p, linked)->kind == DK_FUNC && p->depth == 0) {
      Decl *ld = ps_decl(p, linked);
      if (!type_compatible(&p->tt, ld->type, t)) {
        if (!(ld->flags & DF_BUILTIN)) {
          ps_error(p, d->loc, "conflicting types for '%.*s'", PS_NAME(p, name));
          ps_note(p, ld->loc, "previous declaration is here");
        }
      } else {
        t = type_composite(&p->tt, ld->type, t);
      }
    }
  }
  u8 flags = 0;
  if (is_def) {
    flags |= DF_DEFINED;
  }
  if (ds->is_inline) {
    flags |= DF_INLINE;
  }
  if (attrs.flags & AT_OVERLOADABLE) {
    flags |= DF_OVERLOADABLE;
  }
  if (attrs.flags & AT_UNAVAILABLE) {
    flags |= DF_UNAVAILABLE;
  }
  if (ds->thread) {
    flags |= DF_THREAD;
  }
  u32 di = ps_new_decl(p, (Decl){.name = name,
                                 .type = t,
                                 .loc = d->loc,
                                 .kind = kind,
                                 .storage = sc,
                                 .flags = flags,
                                 .linkage = linkage,
                                 .depth = p->depth,
                                 .shadow = prev});
  ps_decl(p, di)->spare8 = ps_decl_bits(ds, sc, &attrs);
  if (linkage != LINK_NONE && prev != 0 && !same_scope) {
    // The same object or function as one declared elsewhere: its bits too
    u32 linked = ps_linked_decl(p, prev);
    if (linked != 0) {
      ps_decl(p, di)->spare8 |= ps_decl(p, linked)->spare8;
    }
  }
  ps_bind(p, 0, name, di);
  return di;
}

static void ps_static_assert(Parser *p) {
  u32 loc = p->tok.loc;
  ps_advance(p);
  if (!ps_expect(p, TOK_LPAREN)) {
    ps_skip_until(p, SKIP_SEMI, true);
    return;
  }
  Operand op;
  u32 eloc = p->tok.loc;
  ps_cond_expr(p, &op);
  i64 v = 1;
  bool known = false;
  if (op.kind != OK_ERROR) {
    ps_rvalue(p, &op);
    if (!ps_fold_int(p, &op, &v)) {
      ps_error(p, eloc, "static assertion expression is not an integral constant expression");
    } else {
      known = true;
    }
  }
  if (ps_accept(p, TOK_COMMA)) {
    if (!ps_is(p, TOK_STRING)) {
      ps_expected(p, "string literal");
    }
    while (ps_is(p, TOK_STRING)) {
      ps_advance(p);
    }
  }
  ps_expect(p, TOK_RPAREN);
  if (known && v == 0) {
    ps_error(p, eloc, "static assertion failed");
  }
  (void)loc;
  if (!ps_accept(p, TOK_SEMI)) {
    ps_expected_after(p, "';' after static_assert");
  }
}

static void ps_function_def(Parser *p, DeclSpec *ds, Declarator *d);

// Skips a declaration that went wrong, as Clang does
static void ps_skip_malformed(Parser *p) {
  for (;;) {
    switch (p->tok.kind) {
    case TOK_LBRACE:
      ps_advance(p);
      ps_skip_until(p, SKIP_RBRACE, true);
      if (ps_is(p, TOK_COMMA) || ps_is(p, TOK_LBRACE)) {
        continue;
      }
      ps_accept(p, TOK_SEMI);
      return;
    case TOK_LBRACKET:
      ps_advance(p);
      ps_skip_until(p, SKIP_RBRACKET, true);
      continue;
    case TOK_LPAREN:
      ps_advance(p);
      ps_skip_until(p, SKIP_RPAREN, true);
      continue;
    case TOK_RBRACE:
    case PP_TOK_EOF:
      return;
    case TOK_SEMI:
      ps_advance(p);
      return;
    default:
      ps_advance(p);
      break;
    }
  }
}

// Parses an initializer without checking it against a type, for a
// declaration that is invalid
static void ps_init_skip(Parser *p) {
  if (!ps_is(p, TOK_LBRACE)) {
    Operand op;
    ps_assign(p, &op);
    return;
  }
  ps_advance(p);
  while (!ps_is(p, TOK_RBRACE) && !ps_is(p, PP_TOK_EOF) && !p->stop) {
    while (ps_is(p, TOK_DOT) || ps_is(p, TOK_LBRACKET)) {
      if (ps_accept(p, TOK_DOT)) {
        ps_accept(p, TOK_IDENT);
      } else {
        ps_advance(p);
        Operand op;
        ps_cond_expr(p, &op);
        if (ps_accept(p, TOK_ELLIPSIS)) {
          ps_cond_expr(p, &op);
        }
        ps_expect(p, TOK_RBRACKET);
      }
    }
    ps_accept(p, TOK_ASSIGN);
    u32 errors = p->pp->errors;
    ps_init_skip(p);
    if (!ps_accept(p, TOK_COMMA)) {
      if (p->pp->errors != errors) {
        // After a bad element, Clang skips to the '}' without a word
        ps_skip_until(p, SKIP_RBRACE | SKIP_SEMI, false);
      }
      break;
    }
  }
  if (!ps_accept(p, TOK_RBRACE)) {
    ps_expected_after(p, "'}'");
    ps_skip_until(p, SKIP_RBRACE | SKIP_SEMI, false);
    ps_accept(p, TOK_RBRACE);
  }
}

// Whether the token after a function declarator makes the declaration not a
// definition, as Clang decides
static bool ps_is_decl_after_declarator(Parser *p) {
  return ps_is(p, TOK_ASSIGN) || ps_is(p, TOK_COMMA) || ps_is(p, TOK_SEMI) ||
         ps_is_kw(p, ID_ASM) || ps_is_kw(p, ID___ATTRIBUTE__);
}

// After an initializer with an error, Clang skips to the next declarator or
// the end of the declaration without a word
static void ps_skip_bad_init(Parser *p, u32 errors_before) {
  if (p->pp->errors != errors_before && !ps_is(p, TOK_COMMA) && !ps_is(p, TOK_SEMI)) {
    ps_skip_until(p, SKIP_COMMA | SKIP_SEMI, false);
  }
}

// The slot of an automatic variable, made at its declaration
static u32 ps_local_slot(Parser *p, u32 di) {
  Decl *x = ps_decl(p, di);
  if (x->spare == 0) {
    TypeId t = ps_strip(p, x->type);
    if (type_kind(&p->tt, t) == TY_ARRAY && (type_rec(&p->tt, t)->flags & TF_VLA)) {
      ps_unsupported(p, x->loc, "variable-length arrays");
    }
    bool complete = type_is_complete(&p->tt, t);
    u64 size = complete ? type_size(&p->tt, t) : 1;
    u32 align = complete ? type_align(&p->tt, t) : 1;
    x->spare = ir_slot(&p->ir, size ? size : 1, align) + 1;
  }
  return x->spare - 1;
}

// The declarators of a declaration whose specifiers are parsed
static void ps_init_declarators(Parser *p, DeclSpec *ds, bool file) {
  bool first = true;
  for (;;) {
    Declarator d;
    p->implicit_pending = first && ds->implicit_int;
    p->invalid_pending = ds->ts == TS_ERROR;
    ps_declarator(p, &d, D_NAMED, ds->type);
    if (d.name == 0) {
      if (!d.invalid) {
        ps_error(p, p->tok.loc, "expected identifier or '('");
      }
      ps_skip_malformed(p);
      return;
    }
    if (first && d.is_fn && file && ps_is_kw(p, ID___ATTRIBUTE__)) {
      // GNU attributes may come between a definition's declarator and its
      // body
      ps_attributes(p, &d.attrs);
      if (ps_is(p, TOK_LBRACE)) {
        if (d.implicit_deferred) {
          ps_implicit_int(p, d.loc);
        }
        ps_function_def(p, ds, &d);
        return;
      }
    }
    if (first && d.is_fn && !ps_is_decl_after_declarator(p)) {
      if (!file) {
        if (ps_is(p, TOK_LBRACE)) {
          ps_error(p, p->tok.loc, "function definition is not allowed here");
          ps_advance(p);
          ps_skip_until(p, SKIP_RBRACE, true);
          return;
        }
      } else {
        if (!ps_is(p, TOK_LBRACE) && !(d.knr && ps_starts_specs(p))) {
          ps_error(p, p->tok.loc, "expected function body after function declarator");
          ps_skip_until(p, SKIP_LBRACE | SKIP_SEMI, false);
          if (!ps_is(p, TOK_LBRACE)) {
            return;
          }
        }
        if (d.implicit_deferred) {
          ps_implicit_int(p, d.loc);
        }
        ps_function_def(p, ds, &d);
        return;
      }
    }
    if (d.implicit_deferred) {
      ps_implicit_int(p, d.loc);
    }
    if (d.knr && d.pcount > 0) {
      ps_knr_error(p, d.knr_loc);
    }
    ps_attributes(p, &d.attrs);
    ps_asm_label(p);
    ps_attributes(p, &d.attrs);
    first = false;
    bool has_init = ps_is(p, TOK_ASSIGN);
    if (ds->auto_type && !has_init) {
      ps_error(p, d.loc, "declaration of variable '%.*s' with deduced type '__auto_type' requires an initializer",
               PS_NAME(p, d.name));
    }
    u32 di = 0;
    if (!ds->auto_type) {
      di = ps_declare(p, ds, &d, has_init, has_init && ds->storage != SC_EXTERN);
    }
    if (di != 0 && ps_decl(p, di)->linkage != LINK_NONE) {
      ps_apply_asm_label(p, d.name);
    }
    Decl *x = di ? ps_decl(p, di) : NULL;
    u32 init_errors = p->pp->errors;
    if (has_init && (d.invalid || ds->ts == TS_ERROR)) {
      ps_advance(p);
      ps_init_skip(p);
      ps_skip_bad_init(p, init_errors);
    } else if (has_init) {
      u32 iloc = p->tok.loc;
      ps_advance(p);
      bool is_static = p->depth == 0 || ds->storage == SC_STATIC ||
                       ds->storage == SC_EXTERN;
      if (ds->auto_type) {
        Operand op;
        ps_assign(p, &op);
        if (op.kind != OK_ERROR) {
          ps_rvalue(p, &op);
        }
        d.type = TY_UNQUAL(op.type) | ds->quals;
        di = ps_declare(p, ds, &d, true, true);
        if (di != 0 && op.kind != OK_ERROR) {
          if (is_static) {
            ps_unsupported(p, d.loc, "static __auto_type variables");
          } else if (p->emit) {
            u32 slot = ps_local_slot(p, di);
            Operand lv = {.type = d.type, .kind = OK_LVAL, .val = ps_slot_addr(p, slot)};
            ps_store(p, &lv, ps_val(p, &op));
          }
        }
      } else {
        TypeId t = x ? x->type : d.type;
        bool bad = x == NULL || x->kind != DK_VAR || d.invalid;
        if (!bad && !type_is_complete(&p->tt, t) &&
            type_kind(&p->tt, t) != TY_ARRAY) {
          char b[200];
          ps_error(p, d.loc, "variable has incomplete type '%s'",
                   ps_type_str(p, t, b, sizeof(b)));
          bad = true;
        }
        if (!bad && type_kind(&p->tt, t) == TY_ARRAY &&
            (type_rec(&p->tt, t)->flags & TF_VLA)) {
          ps_error(p, iloc, "variable-sized object may not be initialized");
          bad = true;
        }
        (void)iloc;
        p->init_const = false;
        // Where the initializer writes
        bool gen_static = !bad && is_static && p->obj != NULL && ds->storage != SC_EXTERN;
        bool gen_auto = !bad && !is_static && p->emit;
        u32 gsym = 0;
        PsInit saved = {0};
        bool tls = gen_static && (ps_decl(p, di)->flags & DF_THREAD);
        if (gen_static) {
          gsym = ps_decl_sym(p, di);
          if (tls) {
            gsym = ps_tls_init_sym(p, gsym);
          }
          saved = ps_static_begin(p);
        } else if (gen_auto) {
          saved = ps_auto_begin(p, ps_local_slot(p, di), t);
        }
        bool done = ps_initializer(p, &t, is_static, d.loc);
        if (gen_static) {
          p->tls_def = tls;
          ps_static_end(p, saved, gsym, t);
          p->tls_def = false;
          if (tls && p->errors == 0) {
            ps_tls_descriptor(p, ps_decl_sym(p, di), gsym);
          }
        } else if (gen_auto) {
          ps_auto_end(p, saved, t);
        }
        if (done && !bad && x != NULL) {
          ps_decl(p, di)->type = t;
          // Clang folds reads of it where a constant is needed
          if (p->init_const && (TY_QUALS(t) & TQ_CONST) && !(TY_QUALS(t) & TQ_VOLATILE) &&
              type_is_integer(&p->tt, t)) {
            Decl *d = ps_decl(p, di);
            d->flags |= DF_CONST_INIT;
            d->value = (i64)(u64)p->init_value;
            if ((u128)(i128)d->value != p->init_value) {
              d->flags |= DF_CONST_WIDE;
              d->value = (i64)(p->wide_consts.len / sizeof(u128));
              BufAppend(&p->wide_consts, &p->init_value, sizeof(u128));
            }
          }
        }
      }
      ps_skip_bad_init(p, init_errors);
    } else if (x != NULL && x->kind == DK_VAR && !(x->flags & DF_INVALID)) {
      TypeId t = x->type;
      char b[200];
      if (p->depth > 0 && ds->storage != SC_STATIC && ds->storage != SC_EXTERN) {
        if (p->emit) {
          ps_local_slot(p, di);
        }
      } else if (p->obj != NULL && ds->storage != SC_EXTERN) {
        if (p->depth > 0) {
          ps_define_zero(p, di, t);
        } else {
          BufAppend(&p->tentatives, &di, sizeof(di));
        }
      }
      if (!type_is_complete(&p->tt, t) && ds->storage != SC_EXTERN &&
          TY_UNQUAL(t) != T_VOID && !(type_rec(&p->tt, t)->flags & TF_VLA)) {
        if (type_kind(&p->tt, t) == TY_ARRAY) {
          if (p->depth > 0) {
            ps_error(p, d.loc, "definition of variable with array type needs an explicit size or an initializer");
          }
        } else if (p->depth > 0 || ds->storage == SC_STATIC) {
          ps_error(p, d.loc, "variable has incomplete type '%s'",
                   ps_type_str(p, t, b, sizeof(b)));
        } else {
          x->flags |= DF_TENTATIVE;
        }
      }
      if (type_kind(&p->tt, t) == TY_ARRAY &&
          (type_rec(&p->tt, t)->flags & TF_VLA)) {
        if (p->depth == 0) {
          ps_error(p, d.loc, "variable length array declaration not allowed at file scope");
        } else if (ds->storage == SC_STATIC) {
          ps_error(p, d.loc, "variable length array declaration cannot have 'static' storage duration");
        } else if (ds->storage == SC_EXTERN) {
          ps_error(p, d.loc, "variable length array declaration cannot have 'extern' linkage");
        }
      }
    } else if (x != NULL && x->kind == DK_TYPEDEF && p->depth == 0 &&
               type_kind(&p->tt, x->type) == TY_ARRAY &&
               (type_rec(&p->tt, x->type)->flags & TF_VLA)) {
      ps_error(p, d.loc, "variably modified type declaration not allowed at file scope");
    }
    if (ps_accept(p, TOK_COMMA)) {
      continue;
    }
    break;
  }
  if (!ps_accept(p, TOK_SEMI)) {
    if (ps_is(p, TOK_RPAREN) || ps_is(p, TOK_RBRACKET)) {
      ps_error(p, p->tok.loc, "extraneous '%s' before ';'",
               ps_is(p, TOK_RPAREN) ? ")" : "]");
      ps_advance(p);
      ps_accept(p, TOK_SEMI);
      return;
    }
    ps_expected_after(p, file ? "';' after top level declarator"
                              : "';' at end of declaration");
    if (!ps_starts_specs(p)) {
      ps_skip_malformed(p);
    }
  }
}

// A declaration at file scope or in a block, the current token starting it
static void ps_declaration(Parser *p, bool file) {
  if (ps_is_kw(p, ID__STATIC_ASSERT)) {
    ps_static_assert(p);
    return;
  }
  u32 loc = p->tok.loc;
  DeclSpec ds;
  if (!ps_decl_specs(p, &ds, file ? DS_FILE : DS_BLOCK)) {
    // Only reached at file scope: an identifier starting a declaration
    // without a type
    memset(&ds, 0, sizeof(ds));
    ds.loc = loc;
    ds.implicit_int = true;
    ds.type = T_INT;
    if (!ps_is(p, TOK_IDENT) && !ps_is(p, TOK_STAR) && !ps_is(p, TOK_LPAREN)) {
      ps_error(p, loc, "expected identifier or '('");
      ps_skip_malformed(p);
      return;
    }
  }
  if (ps_is(p, TOK_SEMI)) {
    // No declarators: a tag declaration, or nothing at all, which Clang
    // warns about
    if (ds.storage != SC_NONE && ds.tag_only && !ds.implicit_int) {
      // 'static struct S {...};': the storage class is ignored, a warning
    }
    if (ds.implicit_int && !ds.tag_only && ds.ts == TS_NONE &&
        ds.width == TW_NONE && ds.sign == TSIGN_NONE) {
      // 'static;' or 'const;'
    }
    ps_advance(p);
    return;
  }
  ps_init_declarators(p, &ds, file);
}

// --------------------------------------
// Function definitions

static void ps_resolve_labels(Parser *p) {
  const u32 *ids = (const u32 *)(void *)p->label_ids.data;
  u32 n = (u32)(p->label_ids.len / 4);
  for (u32 k = 0; k < n; k++) {
    Label *l = &p->labels[ids[k]];
    if (l->used && !l->defined) {
      ps_error(p, l->loc, "use of undeclared label '%.*s'", PS_NAME(p, ids[k]));
    }
    memset(l, 0, sizeof(*l));
  }
  BufReset(&p->label_ids);
}

static void ps_function_def(Parser *p, DeclSpec *ds, Declarator *d) {
  TypeId ret = type_base(&p->tt, d->type);
  char b[200];
  if (!type_is_void(ret) && !type_is_complete(&p->tt, ret)) {
    ps_error(p, d->loc, "incomplete result type '%s' in function definition",
             ps_type_str(p, ret, b, sizeof(b)));
  }
  u32 pstart = d->pstart, pcount = d->pcount;
  // An old-style definition: the parameters' declarations before the body
  if (d->knr) {
    ps_scope_push(p, 0);
    while (ps_starts_specs(p)) {
      DeclSpec pds;
      ps_decl_specs(p, &pds, DS_BLOCK);
      for (;;) {
        Declarator pd;
        ps_declarator(p, &pd, D_NAMED, pds.type);
        bool found = false;
        for (u32 k = 0; k < pcount; k++) {
          u32 di = ps_param_pairs(p)[pstart + 2 * (pstart * 0 + k) + 1];
          Decl *x = ps_decl(p, di);
          if (x->name == pd.name && pd.name != 0) {
            TypeId t = pd.type;
            u8 k2 = type_kind(&p->tt, t);
            if (k2 == TY_ARRAY) {
              t = type_pointer(&p->tt, type_base(&p->tt, t));
            } else if (k2 == TY_FUNC) {
              t = type_pointer(&p->tt, t);
            }
            x->type = t;
            ((u32 *)(void *)p->params.data)[pstart + 2 * k] = t;
            found = true;
          }
        }
        if (!found && pd.name != 0) {
          ps_error(p, pd.loc, "parameter named '%.*s' is missing", PS_NAME(p, pd.name));
        }
        if (!ps_accept(p, TOK_COMMA)) {
          break;
        }
      }
      ps_expect(p, TOK_SEMI);
    }
    ps_scope_pop(p);
    for (u32 k = 0; k < pcount; k++) {
      u32 di = ps_param_pairs(p)[pstart + 2 * k + 1];
      Decl *x = ps_decl(p, di);
      if (x->type == T_INT && x->spare == 0) {
        // Not declared: int, which C99 and later do not allow
      }
    }
    // The function's type keeps no prototype
  }
  u32 fn = ps_declare(p, ds, d, false, true);
  if (!ps_is(p, TOK_LBRACE)) {
    ps_expected(p, "function body after function declarator");
    ps_skip_malformed(p);
    return;
  }
  TypeId saved_ret = p->fn_ret;
  u32 saved_fn = p->fn_decl;
  bool saved_in = p->in_fn;
  p->fn_ret = ret;
  p->fn_decl = fn;
  p->in_fn = true;
  ps_scope_push(p, 0);
  for (u32 k = 0; k < pcount; k++) {
    u32 di = ps_param_pairs(p)[pstart + 2 * k + 1];
    Decl *x = ps_decl(p, di);
    if (x->name != 0) {
      x->depth = p->depth;
      u32 prev = ps_lookup(p, x->name);
      x->shadow = prev;
      ps_bind(p, 0, x->name, di);
    }
    if (!type_is_complete(&p->tt, x->type)) {
      ps_error(p, x->loc, "variable has incomplete type '%s'",
               ps_type_str(p, x->type, b, sizeof(b)));
    }
  }
  bool gen = p->obj != NULL && !p->in_block && !p->gen_fn;
  if (gen) {
    ps_gen_begin(p, fn, d->type, pstart, pcount);
  }
  ps_compound_stmt(p, false);
  if (gen) {
    ps_gen_end(p, fn);
  }
  ps_scope_pop(p);
  ps_resolve_labels(p);
  p->fn_ret = saved_ret;
  p->fn_decl = saved_fn;
  p->in_fn = saved_in;
}

// --------------------------------------
// Initializers
//
// An initializer list is checked against the object with a stack of
// frames, one per aggregate being filled. Braces push an explicit frame; an
// element that does not fit the subobject it meets descends into it, which
// pushes implicit frames, popped again when they are full: that is brace
// elision. A designator goes back to the innermost explicit frame and walks
// down from there.

typedef struct {
  TypeId type;
  u64 index;    // the next member or element
  u64 count;    // members, or the array's length, or UINT64_MAX
  u64 max;      // the highest index filled, plus one
  bool brace;   // an explicit frame
} InitFrame;

static u64 ps_init_count(Parser *p, TypeId t) {
  u8 k = type_kind(&p->tt, t);
  if (k == TY_ARRAY) {
    return type_is_complete(&p->tt, t) ? type_array_length(&p->tt, t) : UINT64_MAX;
  }
  if (k == TY_VECTOR) {
    return type_rec(&p->tt, t)->extra;
  }
  if (k == TY_STRUCT || k == TY_UNION) {
    // Unnamed bit-fields are skipped, which ps_init_sub does
    return type_tag(&p->tt, t)->field_count;
  }
  return 1;
}

static bool ps_is_aggregate(Parser *p, TypeId t) {
  u8 k = type_kind(&p->tt, t);
  return k == TY_ARRAY || k == TY_STRUCT || k == TY_UNION || k == TY_VECTOR;
}

// The type of a frame's subobject at its index; skips unnamed bit-fields
static TypeId ps_init_sub(Parser *p, InitFrame *f) {
  u8 k = type_kind(&p->tt, f->type);
  if (k == TY_ARRAY || k == TY_VECTOR) {
    return type_base(&p->tt, f->type);
  }
  const TagInfo *info = type_tag(&p->tt, f->type);
  const Field *fs = type_fields(&p->tt);
  while (f->index < info->field_count) {
    const Field *x = &fs[info->field_start + f->index];
    if (x->name != 0 || (x->flags & FF_ANON)) {
      return x->type;
    }
    f->index++;
  }
  return T_INT;
}

// The offset of the subobject a frame's index is at, in the frame's object;
// sets *bf to the member when it is a bit-field
static u64 ps_init_suboff(Parser *p, const InitFrame *f, const Field **bf) {
  *bf = NULL;
  u8 k = type_kind(&p->tt, f->type);
  if (k == TY_ARRAY || k == TY_VECTOR) {
    TypeId e = type_base(&p->tt, f->type);
    return type_is_complete(&p->tt, e) ? f->index * type_size(&p->tt, e) : 0;
  }
  if (k != TY_STRUCT && k != TY_UNION) {
    return 0;
  }
  const TagInfo *info = type_tag(&p->tt, f->type);
  if (f->index >= info->field_count) {
    return 0;
  }
  const Field *x = &type_fields(&p->tt)[info->field_start + f->index];
  if (x->flags & FF_BITFIELD) {
    *bf = x;
  }
  return x->offset;
}

// The offset of the element the cursor is at, from the list's object
static u64 ps_init_offset(Parser *p, const InitFrame *stack, u32 depth) {
  u64 off = 0;
  const Field *bf;
  for (u32 k = 0; k < depth; k++) {
    off += ps_init_suboff(p, &stack[k], &bf);
  }
  return off;
}

// Points the initializer state at the element the cursor is at
static void ps_init_cursor(Parser *p, const InitFrame *stack, u32 depth) {
  if (!p->init.on) {
    return;
  }
  p->init.cur = ps_init_offset(p, stack, depth);
  const Field *bf;
  ps_init_suboff(p, &stack[depth - 1], &bf);
  p->init.field = bf;
  if (bf != NULL) {
    u32 back;
    u8 unit, bit;
    ps_bit_unit(p, stack[depth - 1].type, bf->offset, bf, &back, &unit, &bit);
    p->init.bit_back = back;
    p->init.bit_unit = unit;
    p->init.bit_off = bit;
  }
}

// Whether a char or wide array can be initialized by the string operand
static bool ps_string_fits(Parser *p, TypeId array, const Operand *op) {
  if (!(op->flags & OF_STRING) || type_kind(&p->tt, array) != TY_ARRAY) {
    return false;
  }
  TypeId elem = TY_UNQUAL(type_base(&p->tt, array));
  TypeId selem = TY_UNQUAL(type_base(&p->tt, op->type));
  u8 ek = type_kind(&p->tt, elem), sk = type_kind(&p->tt, selem);
  if (ps_is_char_kind(sk)) {
    return ps_is_char_kind(ek);
  }
  if (!type_is_integer(&p->tt, elem)) {
    return false;
  }
  return type_size(&p->tt, elem) == type_size(&p->tt, selem);
}

static void ps_init_string(Parser *p, TypeId *array, const Operand *op) {
  u64 units = type_array_length(&p->tt, op->type);
  if (!type_is_complete(&p->tt, *array)) {
    *array = type_array(&p->tt, type_base(&p->tt, *array), units, 0) |
             TY_QUALS(*array);
  }
  // A string longer than the array is a warning in C
}

// Checks one scalar element against type t
// conv_loc is where a conversion error goes: Clang puts a scalar
// declaration's at its name
static void ps_init_scalar_at(Parser *p, Operand *op, TypeId t, bool is_static, u32 conv_loc) {
  if (op->kind == OK_ERROR) {
    return;
  }
  ps_rvalue(p, op);
  u32 expr_loc = op->loc;
  op->loc = conv_loc;
  if (!ps_convert(p, op, t, CV_INIT)) {
    return;
  }
  if (is_static && (op->flags & OF_RUNTIME) && !(op->flags & OF_ANY)) {
    ps_error(p, expr_loc, "initializer element is not a compile-time constant");
    return;
  }
  ps_init_write(p, op, t);
}

static void ps_init_scalar(Parser *p, Operand *op, TypeId t, bool is_static) {
  ps_init_scalar_at(p, op, t, is_static, op->loc);
}

static void ps_init_braced(Parser *p, TypeId *type, bool is_static);

// Moves the cursor to the designated subobject. Returns false on an error.
static bool ps_designation(Parser *p, InitFrame *stack, u32 *depth,
                           u32 base, bool is_static) {
  (void)is_static;
  // Back to the innermost explicit frame
  *depth = base + 1;
  bool first = true;
  for (;;) {
    if (!ps_is(p, TOK_DOT) && !ps_is(p, TOK_LBRACKET)) {
      break;
    }
    InitFrame *f = &stack[*depth - 1];
    if (!first) {
      // Descend into the subobject the previous designator chose
      TypeId sub = ps_init_sub(p, f);
      if (!ps_is_aggregate(p, sub)) {
        char b[200];
        ps_error(p, p->tok.loc, "%s designator cannot initialize a non-%s type '%s'",
                 ps_is(p, TOK_DOT) ? "field" : "array",
                 ps_is(p, TOK_DOT) ? "struct/union" : "array",
                 ps_type_str(p, sub, b, sizeof(b)));
        return false;
      }
      if (*depth >= 64) {
        return false;
      }
      stack[*depth] = (InitFrame){.type = sub, .count = ps_init_count(p, sub)};
      (*depth)++;
      f = &stack[*depth - 1];
    }
    first = false;
    if (ps_is(p, TOK_DOT)) {
      ps_advance(p);
      if (!ps_is(p, TOK_IDENT)) {
        ps_expected(p, "a field designator, such as '.field = 4'");
        return false;
      }
      u32 name = p->tok.payload;
      u32 nloc = p->tok.loc;
      ps_advance(p);
      if (!type_is_record(&p->tt, f->type)) {
        char b[200];
        ps_error(p, nloc, "field designator cannot initialize a non-struct, non-union type '%s'",
                 ps_type_str(p, f->type, b, sizeof(b)));
        return false;
      }
      // A member of an anonymous member is reached through it
      const TagInfo *info = type_tag(&p->tt, f->type);
      const Field *fs = type_fields(&p->tt);
      bool found = false;
      for (u32 k = 0; k < info->field_count && !found; k++) {
        const Field *x = &fs[info->field_start + k];
        if (x->name == name) {
          f->index = k;
          found = true;
        } else if ((x->flags & FF_ANON) && type_is_record(&p->tt, x->type)) {
          u32 off;
          if (type_find_field(&p->tt, x->type, name, &off) != UINT32_MAX) {
            f->index = k;
            // Walk into the anonymous member
            TypeId at = x->type;
            for (;;) {
              if (*depth >= 64) {
                return false;
              }
              stack[*depth] = (InitFrame){.type = at, .count = ps_init_count(p, at)};
              (*depth)++;
              InitFrame *g = &stack[*depth - 1];
              const TagInfo *gi = type_tag(&p->tt, at);
              bool direct = false;
              for (u32 j = 0; j < gi->field_count; j++) {
                const Field *y = &fs[gi->field_start + j];
                if (y->name == name) {
                  g->index = j;
                  direct = true;
                  break;
                }
                if ((y->flags & FF_ANON) && type_is_record(&p->tt, y->type) &&
                    type_find_field(&p->tt, y->type, name, &off) != UINT32_MAX) {
                  g->index = j;
                  at = y->type;
                  break;
                }
              }
              if (direct) {
                break;
              }
            }
            found = true;
          }
        }
      }
      if (!found) {
        char b[200];
        ps_error(p, nloc, "field designator '%.*s' does not refer to any field in type '%s'",
                 PS_NAME(p, name), ps_type_str(p, f->type, b, sizeof(b)));
        return false;
      }
    } else if (ps_is(p, TOK_LBRACKET)) {
      u32 lb = p->tok.loc;
      ps_advance(p);
      Operand op;
      u32 iloc = p->tok.loc;
      ps_cond_expr(p, &op);
      i64 lo = 0, hi = 0;
      bool ok = op.kind != OK_ERROR;
      if (ok) {
        ps_rvalue(p, &op);
        if (!ps_fold_int(p, &op, &lo)) {
          ps_error(p, iloc, "expression is not an integer constant expression");
          ok = false;
        }
      }
      hi = lo;
      if (ps_accept(p, TOK_ELLIPSIS)) {
        Operand op2;
        u32 iloc2 = p->tok.loc;
        ps_cond_expr(p, &op2);
        if (op2.kind != OK_ERROR) {
          ps_rvalue(p, &op2);
          if (!ps_fold_int(p, &op2, &hi)) {
            ps_error(p, iloc2, "expression is not an integer constant expression");
            ok = false;
          }
        }
      }
      ps_expect(p, TOK_RBRACKET);
      u8 k = type_kind(&p->tt, f->type);
      if (k != TY_ARRAY && k != TY_VECTOR) {
        char b[200];
        ps_error(p, lb, "array designator cannot initialize non-array type '%s'",
                 ps_type_str(p, f->type, b, sizeof(b)));
        return false;
      }
      if (ok && lo < 0) {
        ps_error(p, iloc, "array designator value '%lld' is negative", (long long)lo);
        return false;
      }
      if (ok && f->count != UINT64_MAX && (u64)hi >= f->count) {
        ps_error(p, iloc, "array designator index (%lld) exceeds array bounds (%llu)",
                 (long long)hi, (unsigned long long)f->count);
        return false;
      }
      f->index = ok ? (u64)hi : f->index;
      if (ok && (u64)hi + 1 > f->max) {
        f->max = (u64)hi + 1;
      }
    } else {
      break;
    }
  }
  if (!ps_accept(p, TOK_ASSIGN)) {
    // GNU's old [n] x form takes no =; Clang warns
  }
  return true;
}

// Pops frames that are full, moving their parents on
static void ps_init_pop_full(Parser *p, InitFrame *stack, u32 *depth) {
  while (*depth > 1) {
    InitFrame *g = &stack[*depth - 1];
    if (g->index < g->count) {
      return;
    }
    (*depth)--;
    InitFrame *f = &stack[*depth - 1];
    f->index++;
    if (f->index > f->max) {
      f->max = f->index;
    }
    if (type_kind(&p->tt, f->type) == TY_UNION) {
      f->index = f->count;
    }
  }
}

// One element of a list: an expression, already parsed if pre is set, or a
// braced list
static void ps_init_element(Parser *p, InitFrame *stack, u32 *depth,
                            Operand *pre, bool is_static) {
  InitFrame *f = &stack[*depth - 1];
  while (f->index >= f->count && *depth > 1) {
    (*depth)--;
    f = &stack[*depth - 1];
    f->index++;
    if (f->index > f->max) {
      f->max = f->index;
    }
  }
  if (f->index >= f->count) {
    // Excess elements: a warning; parse and drop
    if (pre == NULL) {
      if (ps_is(p, TOK_LBRACE)) {
        TypeId tmp = T_INT;
        ps_init_braced(p, &tmp, is_static);
      } else {
        Operand op;
        ps_assign(p, &op);
      }
    }
    return;
  }
  if (pre == NULL && ps_is(p, TOK_LBRACE)) {
    TypeId sub = ps_init_sub(p, f);
    u64 saved_base = p->init.base;
    if (p->init.on) {
      p->init.base += ps_init_offset(p, stack, *depth);
    }
    ps_init_braced(p, &sub, is_static);
    p->init.base = saved_base;
  } else {
    Operand op;
    if (pre != NULL) {
      op = *pre;
    } else {
      ps_assign(p, &op);
    }
    TypeId sub = ps_init_sub(p, f);
    while (op.kind != OK_ERROR && ps_is_aggregate(p, sub) &&
           !ps_string_fits(p, sub, &op) &&
           !((type_is_record(&p->tt, sub) || type_kind(&p->tt, sub) == TY_VECTOR) &&
             type_compatible(&p->tt, TY_UNQUAL(op.type), TY_UNQUAL(sub))) &&
           *depth < 64) {
      u64 count = ps_init_count(p, sub);
      if (count == 0 || count == UINT64_MAX) {
        break; // an empty struct, or a flexible array member
      }
      stack[*depth] = (InitFrame){.type = sub, .count = count};
      (*depth)++;
      f = &stack[*depth - 1];
      sub = ps_init_sub(p, f);
    }
    ps_init_cursor(p, stack, *depth);
    if (ps_string_fits(p, sub, &op)) {
      if (type_is_complete(&p->tt, sub)) {
        ps_init_write_string(p, sub, &op);
      }
    } else if (ps_is_aggregate(p, sub) && op.kind != OK_ERROR &&
               !type_compatible(&p->tt, TY_UNQUAL(op.type), TY_UNQUAL(sub))) {
      // A flexible array member or empty struct met by a scalar
      char b1[200], b2[200];
      ps_rvalue(p, &op);
      ps_error(p, op.loc, "initializing '%s' with an expression of incompatible type '%s'",
               ps_type_str(p, sub, b1, sizeof(b1)), ps_type_str(p, op.type, b2, sizeof(b2)));
    } else {
      ps_init_scalar(p, &op, sub, is_static);
    }
    p->init.cur = 0;
    p->init.field = NULL;
  }
  f->index++;
  if (f->index > f->max) {
    f->max = f->index;
  }
  if (type_kind(&p->tt, f->type) == TY_UNION) {
    f->index = f->count;
  }
  ps_init_pop_full(p, stack, depth);
}

static void ps_init_braced(Parser *p, TypeId *type, bool is_static) {
  bool bad = false;
  u32 lb = p->tok.loc;
  ps_advance(p); // {
  TypeId t = *type;
  char b[200];
  if (!ps_is_aggregate(p, t)) {
    if (ps_is(p, TOK_RBRACE)) {
      ps_advance(p); // {} for a scalar: C23, and a GNU extension
      return;
    }
    if (ps_is(p, TOK_LBRACE)) {
      ps_init_braced(p, type, is_static); // too many braces: a warning
    } else {
      Operand op;
      ps_assign(p, &op);
      if (type_is_complete(&p->tt, t)) {
        ps_init_scalar(p, &op, t, is_static);
      }
    }
    while (ps_accept(p, TOK_COMMA) && !ps_is(p, TOK_RBRACE)) {
      // Excess elements in a scalar initializer: a warning
      if (ps_is(p, TOK_LBRACE)) {
        TypeId tmp = t;
        ps_init_braced(p, &tmp, is_static);
      } else {
        Operand op;
        ps_assign(p, &op);
      }
    }
    if (!ps_accept(p, TOK_RBRACE)) {
      ps_expected_after(p, "'}'");
      ps_note(p, lb, "to match this '{'");
      ps_skip_until(p, SKIP_RBRACE | SKIP_SEMI, false);
      ps_accept(p, TOK_RBRACE);
    }
    return;
  }
  if (!type_is_complete(&p->tt, t) && type_kind(&p->tt, t) != TY_ARRAY) {
    ps_error(p, lb, "variable has incomplete type '%s'", ps_type_str(p, t, b, sizeof(b)));
    ps_skip_until(p, SKIP_RBRACE, true);
    return;
  }
  InitFrame stack[64];
  stack[0] = (InitFrame){.type = t, .count = ps_init_count(p, t), .brace = true};
  u32 depth = 1;
  // { "string" } for a char array
  if (type_kind(&p->tt, t) == TY_ARRAY && ps_is(p, TOK_STRING)) {
    Operand op;
    ps_assign(p, &op);
    if (ps_string_fits(p, t, &op) &&
        (ps_is(p, TOK_RBRACE) ||
         (ps_is(p, TOK_COMMA) && ps_peek(p, 1)->kind == TOK_RBRACE))) {
      ps_init_string(p, type, &op);
      ps_init_write_string(p, *type, &op);
      ps_accept(p, TOK_COMMA);
      ps_expect(p, TOK_RBRACE);
      return;
    }
    u32 errors = p->pp->errors;
    ps_init_element(p, stack, &depth, &op, is_static);
    if (!ps_accept(p, TOK_COMMA)) {
      bad = p->pp->errors != errors;
      goto close;
    }
  }
  for (;;) {
    if (ps_is(p, TOK_RBRACE) || ps_is(p, PP_TOK_EOF)) {
      break;
    }
    if (ps_is(p, TOK_IDENT) && ps_peek(p, 1)->kind == TOK_COLON &&
        type_is_record(&p->tt, stack[0].type)) {
      // GNU's old field: value form
      PPToken name = p->tok;
      ps_advance(p);
      ps_advance(p);
      depth = 1;
      u32 off;
      u32 fi = type_find_field(&p->tt, stack[0].type, name.payload, &off);
      if (fi == UINT32_MAX) {
        ps_error(p, name.loc, "field designator '%.*s' does not refer to any field in type '%s'",
                 PS_NAME(p, name.payload), ps_type_str(p, stack[0].type, b, sizeof(b)));
      } else {
        stack[0].index = fi - type_tag(&p->tt, stack[0].type)->field_start;
      }
    } else if (ps_is(p, TOK_DOT) || ps_is(p, TOK_LBRACKET)) {
      if (!ps_designation(p, stack, &depth, 0, is_static)) {
        ps_skip_until(p, SKIP_RBRACE | SKIP_COMMA, false);
        if (!ps_accept(p, TOK_COMMA)) {
          break;
        }
        continue;
      }
    }
    u32 errors = p->pp->errors;
    ps_init_element(p, stack, &depth, NULL, is_static);
    if (!ps_accept(p, TOK_COMMA)) {
      bad = p->pp->errors != errors;
      break;
    }
  }
close:
  if (bad && !ps_is(p, TOK_RBRACE)) {
    // After a bad element, Clang skips to the '}' without a word
    ps_skip_until(p, SKIP_RBRACE | SKIP_SEMI, false);
  }
  if (!ps_accept(p, TOK_RBRACE)) {
    ps_expected_after(p, "'}'");
    ps_note(p, lb, "to match this '{'");
    ps_skip_until(p, SKIP_RBRACE | SKIP_SEMI, false);
    ps_accept(p, TOK_RBRACE);
  }
  if (type_kind(&p->tt, t) == TY_ARRAY && !type_is_complete(&p->tt, t)) {
    *type = type_array(&p->tt, type_base(&p->tt, t), stack[0].max, 0) | TY_QUALS(t);
  }
}

static void ps_const_convert(Parser *p, Operand *op, TypeId to);

// Parses the initializer after =, for an object of type *type, which an
// incomplete array's initializer completes. Returns whether *type is set.
static bool ps_initializer(Parser *p, TypeId *type, bool is_static, u32 loc) {
  TypeId t = *type;
  if (ps_is(p, TOK_LBRACE)) {
    ps_init_braced(p, type, is_static);
    return true;
  }
  Operand op;
  ps_assign(p, &op);
  if (op.kind == OK_ERROR) {
    return false;
  }
  u8 k = type_kind(&p->tt, t);
  if (k == TY_ARRAY) {
    if (ps_string_fits(p, t, &op)) {
      ps_init_string(p, type, &op);
      ps_init_write_string(p, *type, &op);
      return true;
    }
    if (op.flags & OF_STRING) {
      ps_error(p, op.loc, "initializing wide char array with non-wide string literal");
      return false;
    }
    ps_error(p, op.loc, "array initializer must be an initializer list");
    return false;
  }
  if (!type_is_complete(&p->tt, t)) {
    return false;
  }
  // Clang reports the conversion at the declarator's name
  ps_init_scalar_at(p, &op, t, is_static, loc);
  p->init_const = false;
  if (op.kind == OK_CONST && type_is_integer(&p->tt, t)) {
    // The value the object holds
    Operand c = op;
    ps_const_convert(p, &c, t);
    p->init_const = c.kind == OK_CONST;
    p->init_value = ps_is_i128(p, t) ? ps_const128(&c) : (u128)(i128)c.v.i;
  }
  return true;
}

// --------------------------------------
// Operands

static void ps_op_error(Operand *op, u32 loc) {
  memset(op, 0, sizeof(*op));
  op->type = T_INT;
  op->kind = OK_ERROR;
  op->loc = loc;
}

static void ps_op_int(Operand *op, TypeId t, i64 v, bool ice, u32 loc) {
  memset(op, 0, sizeof(*op));
  op->type = t;
  op->kind = OK_CONST;
  op->flags = ice ? OF_ICE : 0;
  op->v.i = v;
  op->loc = loc;
}

static void ps_op_rval(Operand *op, TypeId t) {
  op->type = t;
  op->kind = OK_RVAL;
  op->flags &= OF_ANY | OF_RUNTIME;
  op->sym = 0;
  op->v.i = 0;
}

// Wraps v to the width and signedness of integer type t
static i64 ps_wrap(Parser *p, TypeId t, u64 v) {
  u32 bits = type_int_bits(&p->tt, t);
  if (type_int_kind(&p->tt, t) == TY_BOOL) {
    return v != 0;
  }
  if (bits >= 64) {
    return (i64)v;
  }
  u64 mask = ((u64)1 << bits) - 1;
  v &= mask;
  if (type_is_signed(&p->tt, t) && (v >> (bits - 1)) & 1) {
    v |= ~mask;
  }
  return (i64)v;
}

static bool ps_is_float_type(Parser *p, TypeId t) {
  return type_is_real_float(&p->tt, t);
}

static bool ps_fold_int(Parser *p, const Operand *op, i64 *out) {
  if (op->kind == OK_CONST && (op->flags & OF_WIDE)) {
    return false; // more than 64 bits
  }
  if (op->kind == OK_CONST && type_is_integer(&p->tt, op->type)) {
    *out = op->v.i;
    return true;
  }
  if (op->kind == OK_CONST && ps_is_float_type(p, op->type)) {
    return false;
  }
  if (op->kind == OK_ADDR && op->sym == 0) {
    *out = op->v.i;
    return true;
  }
  return false;
}

// Converts a constant's value to type to; the kind stays OK_CONST
static void ps_const_convert(Parser *p, Operand *op, TypeId to) {
  TypeId from = op->type;
  bool ff = ps_is_float_type(p, from), tf = ps_is_float_type(p, to);
  if (type_kind(&p->tt, to) == TY_COMPLEX || type_kind(&p->tt, from) == TY_COMPLEX) {
    op->kind = OK_RVAL;
    op->flags &= (u8)~OF_ICE;
  } else if (tf) {
    bool single = TY_UNQUAL(to) == T_FLOAT;
    double v = ff ? op->v.f
               : type_is_signed(&p->tt, from) ? (double)op->v.i
                                              : (double)op->v.u;
    if (!ff && ps_is_i128(p, from)) {
      u128 c = ps_const128(op);
      bool sg = type_is_signed(&p->tt, from);
      v = single ? (sg ? (double)(float)(i128)c : (double)(float)c)
                 : (sg ? (double)(i128)c : (double)c);
    }
    if (single) {
      v = (double)(float)v;
    }
    op->v.f = v;
    op->flags &= (u8)~OF_ICE;
  } else if (type_is_integer(&p->tt, to)) {
    bool wide = ps_is_i128(p, to);
    if (ff) {
      double v = op->v.f;
      bool sg = type_is_signed(&p->tt, to);
      if (type_int_kind(&p->tt, to) == TY_BOOL) {
        op->v.i = v != 0;
      } else if (wide) {
        // 2^127 and 2^128
        double top = sg ? 170141183460469231731687303715884105728.0
                        : 340282366920938463463374607431768211456.0;
        if (v != v || v >= top || (sg ? v < -top : v <= -1.0)) {
          op->kind = OK_RVAL;
        } else {
          ps_set128(op, v < 0 ? (u128)(i128)v : (u128)v);
        }
      } else if (v != v || v >= 18446744073709551616.0 || v <= -9223372036854775809.0) {
        op->kind = OK_RVAL; // out of range: not a constant
      } else if (v >= 9223372036854775808.0) {
        op->v.i = ps_wrap(p, to, (u64)v);
      } else {
        op->v.i = ps_wrap(p, to, (u64)(i64)v);
      }
    } else {
      u128 c = ps_is_i128(p, from)                ? ps_const128(op)
               : type_is_signed(&p->tt, from) ? (u128)(i128)op->v.i
                                              : (u128)op->v.u;
      if (wide) {
        ps_set128(op, c);
      } else {
        op->v.i = type_int_kind(&p->tt, to) == TY_BOOL ? c != 0 : ps_wrap(p, to, (u64)c);
      }
    }
    if (op->kind != OK_CONST) {
      op->flags &= (u16)~OF_ICE;
    }
  } else if (type_is_pointer(&p->tt, to)) {
    // An integer constant as a pointer: an absolute address
    op->kind = OK_ADDR;
    op->sym = 0;
  }
  if (op->kind != OK_CONST || !ps_is_i128(p, to) || !type_is_integer(&p->tt, to)) {
    op->flags &= (u16)~OF_WIDE;
  }
  op->type = TY_UNQUAL(to);
}

// Lvalue conversion and decay: what reading the operand gives
static void ps_rvalue_check(Parser *p, Operand *op) {
  if (op->kind == OK_ERROR) {
    return;
  }
  TypeId t = op->type;
  u8 k = type_kind(&p->tt, t);
  if (k == TY_ARRAY) {
    TypeId pt = type_pointer(&p->tt, type_base(&p->tt, t));
    bool known = op->kind == OK_LVAL && (op->flags & OF_ADDR_KNOWN);
    op->kind = known ? OK_ADDR : OK_RVAL;
    op->type = pt;
    op->flags &= OF_ANY | OF_STRING | (known ? 0 : OF_RUNTIME);
    if (!known) {
      op->flags |= OF_RUNTIME;
    }
    return;
  }
  if (k == TY_FUNC) {
    TypeId pt = type_pointer(&p->tt, t);
    op->kind = (op->flags & OF_ADDR_KNOWN) ? OK_ADDR : OK_RVAL;
    op->type = pt;
    op->flags &= OF_ANY;
    return;
  }
  if (op->kind == OK_LVAL) {
    op->kind = OK_RVAL;
    bool folds = op->decl != 0 && (ps_decl(p, op->decl)->flags & DF_CONST_INIT);
    if (folds && k != TY_ATOMIC) {
      // Its value, though not an integer constant expression
      const Decl *d = ps_decl(p, op->decl);
      ps_op_int(op, TY_UNQUAL(t), d->value, false, op->loc);
      if (d->flags & DF_CONST_WIDE) {
        u128 v;
        memcpy(&v, p->wide_consts.data + (u64)d->value * sizeof(u128), sizeof(v));
        ps_set128(op, v);
      }
      return;
    }
    op->flags = (u16)((op->flags & OF_ANY) | (folds ? 0 : OF_RUNTIME));
    op->sym = 0;
  }
  if (k == TY_ATOMIC) {
    op->type = type_base(&p->tt, t);
  }
  op->type = TY_UNQUAL(op->type);
}

static bool ps_is_npc(Parser *p, const Operand *op) {
  if (op->kind == OK_CONST && (op->flags & OF_ICE) &&
      type_is_integer(&p->tt, op->type) && op->v.i == 0 && !(op->flags & OF_WIDE)) {
    return true;
  }
  return (op->flags & OF_NPC) != 0;
}

static const char *ps_cv_what(u32 ctx) {
  switch (ctx) {
  case CV_ASSIGN:
    return "assigning to";
  case CV_INIT:
    return "initializing";
  case CV_ARG:
    return "passing to parameter of type";
  case CV_RETURN:
    return "returning from a function with result type";
  default:
    return "converting to";
  }
}

static bool ps_is_transparent_union(Parser *p, TypeId t) {
  return type_kind(&p->tt, t) == TY_UNION && (type_rec(&p->tt, t)->spare & 1);
}

// The implicit conversion of an assignment, initialization, argument or
// return. op is an rvalue. Returns false after an error.
static bool ps_convert_check(Parser *p, Operand *op, TypeId to, u32 ctx) {
  if (op->kind == OK_ERROR) {
    return false;
  }
  u32 loc = op->loc;
  if (op->flags & OF_ANY) {
    op->type = TY_UNQUAL(to);
    return true;
  }
  TypeId from = TY_UNQUAL(op->type);
  TypeId tu = TY_UNQUAL(to);
  if (type_kind(&p->tt, tu) == TY_ATOMIC) {
    tu = type_base(&p->tt, tu);
  }
  char b1[200], b2[200];
  const char *what = ps_cv_what(ctx);
  if (type_is_arith(&p->tt, tu) && type_is_arith(&p->tt, from)) {
    if (op->kind == OK_CONST) {
      ps_const_convert(p, op, tu);
    } else if (op->kind == OK_ADDR) {
      // An absolute address converted back to an integer
      if (type_size(&p->tt, tu) < p->target->pointer_size) {
        op->kind = OK_RVAL;
      }
      op->type = tu;
    } else {
      op->type = tu;
    }
    return true;
  }
  u8 tk = type_kind(&p->tt, tu), fk = type_kind(&p->tt, from);
  if (tk == TY_BOOL || (tk == TY_ENUM && 0)) {
  }
  if (TY_UNQUAL(tu) == T_BOOL && (fk == TY_POINTER || fk == TY_NULLPTR)) {
    op->kind = OK_RVAL;
    op->type = T_BOOL;
    return true;
  }
  if (tk == TY_POINTER) {
    if (fk == TY_POINTER) {
      TypeId tp = type_base(&p->tt, tu), fp = type_base(&p->tt, from);
      u8 tpk = type_kind(&p->tt, tp), fpk = type_kind(&p->tt, fp);
      if (TY_UNQUAL(tp) == T_VOID || TY_UNQUAL(fp) == T_VOID) {
      } else if (type_compatible(&p->tt, TY_UNQUAL(tp), TY_UNQUAL(fp))) {
      } else if (tpk == TY_FUNC && fpk == TY_FUNC) {
        ps_error(p, loc, "incompatible function pointer types %s '%s' with an expression of type '%s'",
                 what, ps_type_str(p, to, b1, sizeof(b1)),
                 ps_type_str(p, from, b2, sizeof(b2)));
        return false;
      } else {
        // Incompatible pointer types: a warning
      }
      op->type = tu;
      if (op->kind == OK_CONST) {
        op->kind = OK_RVAL;
      }
      return true;
    }
    if (fk == TY_NULLPTR) {
      op->type = tu;
      op->kind = OK_ADDR;
      op->sym = 0;
      op->v.i = 0;
      return true;
    }
    if (type_is_integer(&p->tt, from)) {
      if (ps_is_npc(p, op)) {
        op->kind = OK_ADDR;
        op->sym = 0;
        op->v.i = 0;
        op->type = tu;
        op->flags |= OF_NPC;
        return true;
      }
      ps_error(p, loc, "incompatible integer to pointer conversion %s '%s' with an expression of type '%s'",
               what, ps_type_str(p, to, b1, sizeof(b1)),
               ps_type_str(p, from, b2, sizeof(b2)));
      return false;
    }
  }
  if (type_is_integer(&p->tt, tu) && fk == TY_POINTER) {
    ps_error(p, loc, "incompatible pointer to integer conversion %s '%s' with an expression of type '%s'",
             what, ps_type_str(p, to, b1, sizeof(b1)),
             ps_type_str(p, from, b2, sizeof(b2)));
    return false;
  }
  if (tk == TY_NULLPTR && (fk == TY_NULLPTR || ps_is_npc(p, op))) {
    op->type = tu;
    return true;
  }
  if ((tk == TY_STRUCT || tk == TY_UNION || tk == TY_VECTOR) &&
      type_compatible(&p->tt, tu, from)) {
    op->type = tu;
    return true;
  }
  if (tk == TY_VECTOR && fk == TY_VECTOR &&
      type_size(&p->tt, tu) == type_size(&p->tt, from)) {
    op->type = tu;
    return true;
  }
  if (ctx == CV_ARG && ps_is_transparent_union(p, tu)) {
    const TagInfo *info = type_tag(&p->tt, tu);
    const Field *fs = type_fields(&p->tt);
    for (u32 k = 0; k < info->field_count; k++) {
      TypeId mt = TY_UNQUAL(fs[info->field_start + k].type);
      if (type_compatible(&p->tt, mt, from) ||
          (type_is_pointer(&p->tt, mt) && (type_is_pointer(&p->tt, from) || ps_is_npc(p, op)))) {
        op->type = tu;
        return true;
      }
    }
  }
  if (TY_UNQUAL(tu) == T_VOID) {
    op->type = T_VOID;
    return true;
  }
  const char *verb = ctx == CV_ASSIGN ? "assigning to"
                     : ctx == CV_INIT ? "initializing"
                     : ctx == CV_ARG  ? "passing"
                                      : "returning";
  if (ctx == CV_ARG) {
    ps_error(p, loc, "passing '%s' to parameter of incompatible type '%s'",
             ps_type_str(p, from, b2, sizeof(b2)), ps_type_str(p, to, b1, sizeof(b1)));
  } else if (ctx == CV_RETURN) {
    ps_error(p, loc, "returning '%s' from a function with incompatible result type '%s'",
             ps_type_str(p, from, b2, sizeof(b2)), ps_type_str(p, to, b1, sizeof(b1)));
  } else {
    ps_error(p, loc, "%s '%s' with an expression of incompatible type '%s'", verb,
             ps_type_str(p, to, b1, sizeof(b1)), ps_type_str(p, from, b2, sizeof(b2)));
  }
  return false;
}

// --------------------------------------
// Builtin functions
//
// A builtin is declared the first time its name is used, from a signature
// written as C. The type-generic ones, whose result depends on their
// arguments, are marked and typed at the call.

enum {
  BI_NONE,
  BI_GENERIC, // type-generic: the result is worked out at the call
  BI_VA_START,
  BI_CONSTANT_P,
  BI_ANY,     // not modelled: arguments and result are not checked
};

typedef struct {
  const char *name;
  const char *sig; // "ret(args)" in C, or NULL for type-generic ones
  u8 kind;
} PsBuiltin;

static const PsBuiltin PS_BUILTINS[] = {
    {"__builtin_expect", "long(long,long)", 0},
    {"__builtin_expect_with_probability", "long(long,long,double)", 0},
    {"__builtin_unreachable", "void()", 0},
    {"__builtin_trap", "void()", 0},
    {"__builtin_debugtrap", "void()", 0},
    {"__builtin_assume", "void(int)", 0},
    {"__builtin_bswap16", "unsigned short(unsigned short)", 0},
    {"__builtin_bswap32", "unsigned int(unsigned int)", 0},
    {"__builtin_bswap64", "unsigned long long(unsigned long long)", 0},
    {"__builtin_clz", "int(unsigned int)", 0},
    {"__builtin_clzl", "int(unsigned long)", 0},
    {"__builtin_clzll", "int(unsigned long long)", 0},
    {"__builtin_clzs", "int(unsigned short)", 0},
    {"__builtin_ctz", "int(unsigned int)", 0},
    {"__builtin_ctzl", "int(unsigned long)", 0},
    {"__builtin_ctzll", "int(unsigned long long)", 0},
    {"__builtin_ctzs", "int(unsigned short)", 0},
    {"__builtin_popcount", "int(unsigned int)", 0},
    {"__builtin_popcountl", "int(unsigned long)", 0},
    {"__builtin_popcountll", "int(unsigned long long)", 0},
    {"__builtin_parity", "int(unsigned int)", 0},
    {"__builtin_parityl", "int(unsigned long)", 0},
    {"__builtin_parityll", "int(unsigned long long)", 0},
    {"__builtin_ffs", "int(int)", 0},
    {"__builtin_ffsl", "int(long)", 0},
    {"__builtin_ffsll", "int(long long)", 0},
    {"__builtin_clrsb", "int(int)", 0},
    {"__builtin_abs", "int(int)", 0},
    {"__builtin_labs", "long(long)", 0},
    {"__builtin_llabs", "long long(long long)", 0},
    {"__builtin_memcpy", "void*(void*,const void*,size_t)", 0},
    {"__builtin_memmove", "void*(void*,const void*,size_t)", 0},
    {"__builtin_memset", "void*(void*,int,size_t)", 0},
    {"__builtin_memcmp", "int(const void*,const void*,size_t)", 0},
    {"__builtin_memchr", "void*(const void*,int,size_t)", 0},
    {"__builtin_bzero", "void(void*,size_t)", 0},
    {"__builtin_strlen", "size_t(const char*)", 0},
    {"__builtin_strcpy", "char*(char*,const char*)", 0},
    {"__builtin_strncpy", "char*(char*,const char*,size_t)", 0},
    {"__builtin_strcmp", "int(const char*,const char*)", 0},
    {"__builtin_strncmp", "int(const char*,const char*,size_t)", 0},
    {"__builtin_strcat", "char*(char*,const char*)", 0},
    {"__builtin_strncat", "char*(char*,const char*,size_t)", 0},
    {"__builtin_strchr", "char*(const char*,int)", 0},
    {"__builtin_strrchr", "char*(const char*,int)", 0},
    {"__builtin_strstr", "char*(const char*,const char*)", 0},
    {"__builtin_strdup", "char*(const char*)", 0},
    {"__builtin_strndup", "char*(const char*,size_t)", 0},
    {"__builtin_malloc", "void*(size_t)", 0},
    {"__builtin_calloc", "void*(size_t,size_t)", 0},
    {"__builtin_realloc", "void*(void*,size_t)", 0},
    {"__builtin_free", "void(void*)", 0},
    {"__builtin_abort", "void()", 0},
    {"__builtin_printf", "int(const char*,...)", 0},
    {"__builtin_sprintf", "int(char*,const char*,...)", 0},
    {"__builtin_snprintf", "int(char*,size_t,const char*,...)", 0},
    {"__builtin_vsnprintf", "int(char*,size_t,const char*,va_list)", 0},
    {"__builtin_vsprintf", "int(char*,const char*,va_list)", 0},
    {"__builtin___memcpy_chk", "void*(void*,const void*,size_t,size_t)", 0},
    {"__builtin___memmove_chk", "void*(void*,const void*,size_t,size_t)", 0},
    {"__builtin___memset_chk", "void*(void*,int,size_t,size_t)", 0},
    {"__builtin___memccpy_chk", "void*(void*,const void*,int,size_t,size_t)", 0},
    {"__builtin___strcpy_chk", "char*(char*,const char*,size_t)", 0},
    {"__builtin___stpcpy_chk", "char*(char*,const char*,size_t)", 0},
    {"__builtin___strcat_chk", "char*(char*,const char*,size_t)", 0},
    {"__builtin___strncpy_chk", "char*(char*,const char*,size_t,size_t)", 0},
    {"__builtin___stpncpy_chk", "char*(char*,const char*,size_t,size_t)", 0},
    {"__builtin___strncat_chk", "char*(char*,const char*,size_t,size_t)", 0},
    {"__builtin___strlcpy_chk", "size_t(char*,const char*,size_t,size_t)", 0},
    {"__builtin___strlcat_chk", "size_t(char*,const char*,size_t,size_t)", 0},
    {"__builtin___sprintf_chk", "int(char*,int,size_t,const char*,...)", 0},
    {"__builtin___snprintf_chk", "int(char*,size_t,int,size_t,const char*,...)", 0},
    {"__builtin___vsprintf_chk", "int(char*,int,size_t,const char*,va_list)", 0},
    {"__builtin___vsnprintf_chk", "int(char*,size_t,int,size_t,const char*,va_list)", 0},
    {"__builtin_object_size", "size_t(const void*,int)", 0},
    {"__builtin_dynamic_object_size", "size_t(const void*,int)", 0},
    {"__builtin_alloca", "void*(size_t)", 0},
    {"__builtin_alloca_with_align", "void*(size_t,size_t)", 0},
    {"__builtin_frame_address", "void*(unsigned int)", 0},
    {"__builtin_return_address", "void*(unsigned int)", 0},
    {"__builtin_extract_return_addr", "void*(void*)", 0},
    {"__builtin_huge_val", "double()", 0},
    {"__builtin_huge_valf", "float()", 0},
    {"__builtin_huge_vall", "long double()", 0},
    {"__builtin_inf", "double()", 0},
    {"__builtin_inff", "float()", 0},
    {"__builtin_infl", "long double()", 0},
    {"__builtin_nan", "double(const char*)", 0},
    {"__builtin_nanf", "float(const char*)", 0},
    {"__builtin_nanl", "long double(const char*)", 0},
    {"__builtin_nans", "double(const char*)", 0},
    {"__builtin_nansf", "float(const char*)", 0},
    {"__builtin_fabs", "double(double)", 0},
    {"__builtin_fabsf", "float(float)", 0},
    {"__builtin_fabsl", "long double(long double)", 0},
    {"__builtin_copysign", "double(double,double)", 0},
    {"__builtin_copysignf", "float(float,float)", 0},
    {"__builtin_copysignl", "long double(long double,long double)", 0},
    {"__builtin_sqrt", "double(double)", 0},
    {"__builtin_sqrtf", "float(float)", 0},
    {"__builtin_floor", "double(double)", 0},
    {"__builtin_ceil", "double(double)", 0},
    {"__builtin_va_start", "void(va_list,...)", BI_VA_START},
    {"__builtin_va_end", "void(va_list)", 0},
    {"__builtin_va_copy", "void(va_list,va_list)", 0},
    {"__builtin_c23_va_start", "void(va_list,...)", BI_VA_START},
    {"__builtin_prefetch", "void(const void*,...)", 0},
    {"__builtin_constant_p", NULL, BI_CONSTANT_P},
    {"__builtin_classify_type", "int(...)", 0},
    {"__builtin_isnan", "int(...)", 0},
    {"__builtin_isinf", "int(...)", 0},
    {"__builtin_isfinite", "int(...)", 0},
    {"__builtin_isnormal", "int(...)", 0},
    {"__builtin_isinf_sign", "int(...)", 0},
    {"__builtin_signbit", "int(...)", 0},
    {"__builtin_fpclassify", "int(int,int,int,int,int,...)", 0},
    {"__builtin_isgreater", "int(...)", 0},
    {"__builtin_isgreaterequal", "int(...)", 0},
    {"__builtin_isless", "int(...)", 0},
    {"__builtin_islessequal", "int(...)", 0},
    {"__builtin_islessgreater", "int(...)", 0},
    {"__builtin_isunordered", "int(...)", 0},
    {"__builtin_assume_aligned", "void*(const void*,size_t,...)", 0},
    {"__builtin_readcyclecounter", "unsigned long long()", 0},
    {"__builtin_sadd_overflow", "_Bool(int,int,int*)", 0},
    {"__builtin_saddl_overflow", "_Bool(long,long,long*)", 0},
    {"__builtin_saddll_overflow", "_Bool(long long,long long,long long*)", 0},
    {"__builtin_uadd_overflow", "_Bool(unsigned int,unsigned int,unsigned int*)", 0},
    {"__builtin_uaddl_overflow", "_Bool(unsigned long,unsigned long,unsigned long*)", 0},
    {"__builtin_uaddll_overflow", "_Bool(unsigned long long,unsigned long long,unsigned long long*)", 0},
    {"__builtin_ssub_overflow", "_Bool(int,int,int*)", 0},
    {"__builtin_ssubl_overflow", "_Bool(long,long,long*)", 0},
    {"__builtin_ssubll_overflow", "_Bool(long long,long long,long long*)", 0},
    {"__builtin_usub_overflow", "_Bool(unsigned int,unsigned int,unsigned int*)", 0},
    {"__builtin_usubl_overflow", "_Bool(unsigned long,unsigned long,unsigned long*)", 0},
    {"__builtin_usubll_overflow", "_Bool(unsigned long long,unsigned long long,unsigned long long*)", 0},
    {"__builtin_smul_overflow", "_Bool(int,int,int*)", 0},
    {"__builtin_smull_overflow", "_Bool(long,long,long*)", 0},
    {"__builtin_smulll_overflow", "_Bool(long long,long long,long long*)", 0},
    {"__builtin_umul_overflow", "_Bool(unsigned int,unsigned int,unsigned int*)", 0},
    {"__builtin_umull_overflow", "_Bool(unsigned long,unsigned long,unsigned long*)", 0},
    {"__builtin_umulll_overflow", "_Bool(unsigned long long,unsigned long long,unsigned long long*)", 0},
};

#define PS_BUILTIN_COUNT (sizeof(PS_BUILTINS) / sizeof(PS_BUILTINS[0]))

// A tiny parser of the C in builtin signatures
static TypeId ps_sig_type(Parser *p, const char **s) {
  TypeId t = T_INT;
  bool u = false, any = false;
  u32 longs = 0;
  TypeId q = 0;
  for (;;) {
    while (**s == ' ') {
      (*s)++;
    }
    const char *w = *s;
    u32 n = 0;
    while ((w[n] >= 'a' && w[n] <= 'z') || w[n] == '_' || (w[n] >= 'A' && w[n] <= 'Z')) {
      n++;
    }
    if (n == 0) {
      break;
    }
#define W(x) (n == sizeof(x) - 1 && memcmp(w, x, n) == 0)
    if (W("const")) {
      q |= TQ_CONST;
    } else if (W("unsigned")) {
      u = true;
      any = true;
    } else if (W("long")) {
      longs++;
      any = true;
    } else if (W("int")) {
      any = true;
    } else if (W("short")) {
      t = T_SHORT;
      any = true;
    } else if (W("char")) {
      t = T_CHAR;
      any = true;
    } else if (W("void")) {
      t = T_VOID;
    } else if (W("double")) {
      t = longs ? T_LDOUBLE : T_DOUBLE;
      longs = 0;
    } else if (W("float")) {
      t = T_FLOAT;
    } else if (W("_Bool")) {
      t = T_BOOL;
    } else if (W("size_t")) {
      t = p->target->size_type;
    } else if (W("va_list")) {
      t = type_pointer(&p->tt, T_CHAR);
    }
#undef W
    *s += n;
  }
  if (any) {
    if (t == T_CHAR) {
      t = u ? T_UCHAR : T_CHAR;
    } else if (t == T_SHORT) {
      t = u ? T_USHORT : T_SHORT;
    } else {
      t = longs >= 2 ? (u ? T_ULLONG : T_LLONG)
          : longs == 1 ? (u ? T_ULONG : T_LONG)
                       : (u ? T_UINT : T_INT);
    }
  }
  t |= q;
  for (;;) {
    while (**s == ' ') {
      (*s)++;
    }
    if (**s != '*') {
      break;
    }
    (*s)++;
    t = type_pointer(&p->tt, t);
  }
  return t;
}

static TypeId ps_sig(Parser *p, const char *sig) {
  const char *s = sig;
  TypeId ret = ps_sig_type(p, &s);
  if (*s == '(') {
    s++;
  }
  TypeId params[16];
  u32 n = 0;
  bool variadic = false;
  while (*s && *s != ')') {
    if (s[0] == '.' && s[1] == '.' && s[2] == '.') {
      variadic = true;
      s += 3;
      continue;
    }
    if (*s == ',') {
      s++;
      continue;
    }
    TypeId t = ps_sig_type(p, &s);
    if (n < 16) {
      params[n++] = t;
    }
  }
  return type_func(&p->tt, ret, params, n, true, variadic);
}

static bool ps_has_prefix(const u8 *s, u32 len, const char *pre) {
  u32 n = (u32)strlen(pre);
  return len >= n && memcmp(s, pre, n) == 0;
}

// Declares the builtin named name at file scope, if it is one
// The C library functions Clang knows: calling one undeclared declares it
// with this type, at file scope
static const PsBuiltin PS_LIBFUNCS[] = {
    {"abort", "void()", 0},
    {"calloc", "void *(unsigned long,unsigned long)", 0},
    {"exit", "void(int)", 0},
    {"_Exit", "void(int)", 0},
    {"malloc", "void *(unsigned long)", 0},
    {"realloc", "void *(void *,unsigned long)", 0},
    {"free", "void(void *)", 0},
    {"strtod", "double(const char *,char **)", 0},
    {"strtof", "float(const char *,char **)", 0},
    {"strtold", "long double(const char *,char **)", 0},
    {"strtol", "long(const char *,char **,int)", 0},
    {"strtoll", "long long(const char *,char **,int)", 0},
    {"strtoul", "unsigned long(const char *,char **,int)", 0},
    {"strtoull", "unsigned long long(const char *,char **,int)", 0},
    {"abs", "int(int)", 0},
    {"labs", "long(long)", 0},
    {"llabs", "long long(long long)", 0},
    {"alloca", "void *(unsigned long)", 0},
    {"memcpy", "void *(void *,const void *,unsigned long)", 0},
    {"memcmp", "int(const void *,const void *,unsigned long)", 0},
    {"memmove", "void *(void *,const void *,unsigned long)", 0},
    {"memset", "void *(void *,int,unsigned long)", 0},
    {"memchr", "void *(const void *,int,unsigned long)", 0},
    {"strcpy", "char *(char *,const char *)", 0},
    {"strncpy", "char *(char *,const char *,unsigned long)", 0},
    {"strcmp", "int(const char *,const char *)", 0},
    {"strncmp", "int(const char *,const char *,unsigned long)", 0},
    {"strcat", "char *(char *,const char *)", 0},
    {"strncat", "char *(char *,const char *,unsigned long)", 0},
    {"strxfrm", "unsigned long(char *,const char *,unsigned long)", 0},
    {"strchr", "char *(const char *,int)", 0},
    {"strcspn", "unsigned long(const char *,const char *)", 0},
    {"strpbrk", "char *(const char *,const char *)", 0},
    {"strrchr", "char *(const char *,int)", 0},
    {"strspn", "unsigned long(const char *,const char *)", 0},
    {"strstr", "char *(const char *,const char *)", 0},
    {"strtok", "char *(char *,const char *)", 0},
    {"strerror", "char *(int)", 0},
    {"strlen", "unsigned long(const char *)", 0},
    {"strdup", "char *(const char *)", 0},
    {"strndup", "char *(const char *,unsigned long)", 0},
    {"bzero", "void(void *,unsigned long)", 0},
    {"bcmp", "int(const void *,const void *,unsigned long)", 0},
    {"bcopy", "void(const void *,void *,unsigned long)", 0},
    {"index", "char *(const char *,int)", 0},
    {"rindex", "char *(const char *,int)", 0},
    {"stpcpy", "char *(char *,const char *)", 0},
    {"stpncpy", "char *(char *,const char *,unsigned long)", 0},
    {"strcasecmp", "int(const char *,const char *)", 0},
    {"strncasecmp", "int(const char *,const char *,unsigned long)", 0},
    {"strlcpy", "unsigned long(char *,const char *,unsigned long)", 0},
    {"strlcat", "unsigned long(char *,const char *,unsigned long)", 0},
    {"printf", "int(const char *,...)", 0},
    {"snprintf", "int(char *restrict,unsigned long,const char *restrict,...)", 0},
    {"sprintf", "int(char *restrict,const char *restrict,...)", 0},
    {"vprintf", "int(const char *restrict,va_list)", 0},
    {"vsnprintf", "int(char *restrict,unsigned long,const char *restrict,va_list)", 0},
    {"vsprintf", "int(char *restrict,const char *restrict,va_list)", 0},
    {"scanf", "int(const char *restrict,...)", 0},
    {"sscanf", "int(const char *restrict,const char *restrict,...)", 0},
    {"vscanf", "int(const char *restrict,va_list)", 0},
    {"vsscanf", "int(const char *restrict,const char *restrict,va_list)", 0},
    {"isalnum", "int(int)", 0},
    {"isalpha", "int(int)", 0},
    {"isblank", "int(int)", 0},
    {"iscntrl", "int(int)", 0},
    {"isdigit", "int(int)", 0},
    {"isgraph", "int(int)", 0},
    {"islower", "int(int)", 0},
    {"isprint", "int(int)", 0},
    {"ispunct", "int(int)", 0},
    {"isspace", "int(int)", 0},
    {"isupper", "int(int)", 0},
    {"isxdigit", "int(int)", 0},
    {"tolower", "int(int)", 0},
    {"toupper", "int(int)", 0},
    {"vfork", "int()", 0},
    {"_exit", "void(int)", 0},
    {"sqrt", "double(double)", 0},
    {"sqrtf", "float(float)", 0},
    {"sqrtl", "long double(long double)", 0},
    {"sin", "double(double)", 0},
    {"sinf", "float(float)", 0},
    {"sinl", "long double(long double)", 0},
    {"cos", "double(double)", 0},
    {"cosf", "float(float)", 0},
    {"cosl", "long double(long double)", 0},
    {"tan", "double(double)", 0},
    {"tanf", "float(float)", 0},
    {"tanl", "long double(long double)", 0},
    {"pow", "double(double,double)", 0},
    {"powf", "float(float,float)", 0},
    {"powl", "long double(long double,long double)", 0},
    {"fabs", "double(double)", 0},
    {"fabsf", "float(float)", 0},
    {"fabsl", "long double(long double)", 0},
    {"floor", "double(double)", 0},
    {"floorf", "float(float)", 0},
    {"floorl", "long double(long double)", 0},
    {"ceil", "double(double)", 0},
    {"ceilf", "float(float)", 0},
    {"ceill", "long double(long double)", 0},
    {"round", "double(double)", 0},
    {"roundf", "float(float)", 0},
    {"roundl", "long double(long double)", 0},
    {"trunc", "double(double)", 0},
    {"truncf", "float(float)", 0},
    {"truncl", "long double(long double)", 0},
    {"fmod", "double(double,double)", 0},
    {"fmodf", "float(float,float)", 0},
    {"fmodl", "long double(long double,long double)", 0},
    {"exp", "double(double)", 0},
    {"expf", "float(float)", 0},
    {"expl", "long double(long double)", 0},
    {"exp2", "double(double)", 0},
    {"exp2f", "float(float)", 0},
    {"exp2l", "long double(long double)", 0},
    {"log", "double(double)", 0},
    {"logf", "float(float)", 0},
    {"logl", "long double(long double)", 0},
    {"log2", "double(double)", 0},
    {"log2f", "float(float)", 0},
    {"log2l", "long double(long double)", 0},
    {"log10", "double(double)", 0},
    {"log10f", "float(float)", 0},
    {"log10l", "long double(long double)", 0},
    {"atan", "double(double)", 0},
    {"atanf", "float(float)", 0},
    {"atanl", "long double(long double)", 0},
    {"atan2", "double(double,double)", 0},
    {"atan2f", "float(float,float)", 0},
    {"atan2l", "long double(long double,long double)", 0},
    {"asin", "double(double)", 0},
    {"asinf", "float(float)", 0},
    {"asinl", "long double(long double)", 0},
    {"acos", "double(double)", 0},
    {"acosf", "float(float)", 0},
    {"acosl", "long double(long double)", 0},
    {"sinh", "double(double)", 0},
    {"cosh", "double(double)", 0},
    {"tanh", "double(double)", 0},
    {"asinh", "double(double)", 0},
    {"acosh", "double(double)", 0},
    {"atanh", "double(double)", 0},
    {"fmin", "double(double,double)", 0},
    {"fminf", "float(float,float)", 0},
    {"fminl", "long double(long double,long double)", 0},
    {"fmax", "double(double,double)", 0},
    {"fmaxf", "float(float,float)", 0},
    {"fmaxl", "long double(long double,long double)", 0},
    {"copysign", "double(double,double)", 0},
    {"copysignf", "float(float,float)", 0},
    {"copysignl", "long double(long double,long double)", 0},
    {"frexp", "double(double,int *)", 0},
    {"frexpf", "float(float,int *)", 0},
    {"frexpl", "long double(long double,int *)", 0},
    {"ldexp", "double(double,int)", 0},
    {"ldexpf", "float(float,int)", 0},
    {"ldexpl", "long double(long double,int)", 0},
    {"modf", "double(double,double *)", 0},
    {"modff", "float(float,float *)", 0},
    {"modfl", "long double(long double,long double *)", 0},
    {"cbrt", "double(double)", 0},
    {"cbrtf", "float(float)", 0},
    {"cbrtl", "long double(long double)", 0},
    {"hypot", "double(double,double)", 0},
    {"hypotf", "float(float,float)", 0},
    {"hypotl", "long double(long double,long double)", 0},
    {"lround", "long(double)", 0},
    {"lroundf", "long(float)", 0},
    {"lroundl", "long(long double)", 0},
    {"llround", "long long(double)", 0},
    {"llroundf", "long long(float)", 0},
    {"llroundl", "long long(long double)", 0},
    {"lrint", "long(double)", 0},
    {"lrintf", "long(float)", 0},
    {"lrintl", "long(long double)", 0},
    {"llrint", "long long(double)", 0},
    {"rint", "double(double)", 0},
    {"rintf", "float(float)", 0},
    {"rintl", "long double(long double)", 0},
    {"nearbyint", "double(double)", 0},
    {"nearbyintf", "float(float)", 0},
    {"nearbyintl", "long double(long double)", 0},
    {"fma", "double(double,double,double)", 0},
    {"fmaf", "float(float,float,float)", 0},
    {"fmal", "long double(long double,long double,long double)", 0},
    {"expm1", "double(double)", 0},
    {"expm1f", "float(float)", 0},
    {"expm1l", "long double(long double)", 0},
    {"log1p", "double(double)", 0},
    {"log1pf", "float(float)", 0},
    {"log1pl", "long double(long double)", 0},
    {"erf", "double(double)", 0},
    {"erff", "float(float)", 0},
    {"erfl", "long double(long double)", 0},
    {"erfc", "double(double)", 0},
    {"erfcf", "float(float)", 0},
    {"erfcl", "long double(long double)", 0},
    {"tgamma", "double(double)", 0},
    {"tgammaf", "float(float)", 0},
    {"lgamma", "double(double)", 0},
    {"lgammaf", "float(float)", 0},
    {"ilogb", "int(double)", 0},
    {"logb", "double(double)", 0},
    {"nextafter", "double(double,double)", 0},
    {"nextafterf", "float(float,float)", 0},
    {"remainder", "double(double,double)", 0},
    {"remainderf", "float(float,float)", 0},
    {"remquo", "double(double,double,int *)", 0},
    {"scalbn", "double(double,int)", 0},
    {"scalbnf", "float(float,int)", 0},
    {"scalbln", "double(double,long)", 0},
    {"fdim", "double(double,double)", 0},
    {"fdimf", "float(float,float)", 0},
    {"nan", "double(const char *)", 0},
    {"nanf", "float(const char *)", 0},
    {"nanl", "long double(const char *)", 0},
    {"wcslen", "unsigned long(const int *)", 0},
    {"wcschr", "int *(const int *,int)", 0},
    {"wcscmp", "int(const int *,const int *)", 0},
    {"wcsncmp", "int(const int *,const int *,unsigned long)", 0},
    {"wmemchr", "int *(const int *,int,unsigned long)", 0},
    {"wmemcmp", "int(const int *,const int *,unsigned long)", 0},
    {"wmemcpy", "int *(int *,const int *,unsigned long)", 0},
    {"wmemmove", "int *(int *,const int *,unsigned long)", 0},
    {"memccpy", "void *(void *,const void *,int,unsigned long)", 0},
    {"mempcpy", "void *(void *,const void *,unsigned long)", 0},
};

static const u32 PS_LIBFUNC_COUNT = LEX_COUNT(PS_LIBFUNCS);

// The library function name is, or NULL
static const PsBuiltin *ps_libfunc(Parser *p, u32 name) {
  const u8 *s = ident_name(p->idents, name);
  u32 len = StrLen(s);
  for (u32 k = 0; k < PS_LIBFUNC_COUNT; k++) {
    const char *n = PS_LIBFUNCS[k].name;
    if (strlen(n) == len && memcmp(n, s, len) == 0) {
      return &PS_LIBFUNCS[k];
    }
  }
  return NULL;
}

// Whether name is a builtin of a target other than arm64, which Clang does
// not know when compiling for arm64
static bool ps_foreign_builtin(Parser *p, u32 name) {
  static const char *const targets[] = {
      "__builtin_ia32_",  "__builtin_ve_",     "__builtin_lasx_",   "__builtin_lsx_",
      "__builtin_msa_",   "__builtin_amdgcn_", "__builtin_altivec_", "__builtin_s390_",
      "__builtin_ppc_",   "__builtin_mips_",   "__builtin_wasm_",   "__builtin_vsx_",
      "__builtin_mma_",   "__builtin_riscv_",  "__builtin_hlsl_",   "__builtin_loongarch_",
      "__builtin_spirv_", "__builtin_ptx_",    "__builtin_r600_",   "__builtin_bpf_",
      "__builtin_nvvm_",  "__builtin_hexagon_", "__builtin_xcore_",
  };
  const u8 *s = ident_name(p->idents, name);
  u32 len = StrLen(s);
  if (!ps_has_prefix(s, len, "__builtin_")) {
    return false;
  }
  for (u32 i = 0; i < LEX_COUNT(targets); i++) {
    if (ps_has_prefix(s, len, targets[i])) {
      return true;
    }
  }
  return false;
}

// Whether t is not the type of the builtin function name
static bool ps_builtin_conflicts(Parser *p, u32 name, TypeId t) {
  const u8 *s = ident_name(p->idents, name);
  u32 len = StrLen(s);
  if (!ps_has_prefix(s, len, "__builtin_")) {
    return false;
  }
  for (u32 k = 0; k < PS_BUILTIN_COUNT; k++) {
    if (strlen(PS_BUILTINS[k].name) == len && memcmp(PS_BUILTINS[k].name, s, len) == 0) {
      return PS_BUILTINS[k].sig != NULL &&
             !type_compatible(&p->tt, ps_sig(p, PS_BUILTINS[k].sig), t);
    }
  }
  return false;
}

static u32 ps_builtin_decl(Parser *p, u32 name) {
  const u8 *s = ident_name(p->idents, name);
  u32 len = StrLen(s);
  if (!ps_has_prefix(s, len, "__builtin_") && !ps_has_prefix(s, len, "__sync_") &&
      !ps_has_prefix(s, len, "__atomic_") && !ps_has_prefix(s, len, "__c11_atomic_") &&
      !ps_has_prefix(s, len, "__arm_")) {
    return 0;
  }
  u32 index = 0;
  for (u32 k = 0; k < PS_BUILTIN_COUNT; k++) {
    if (strlen(PS_BUILTINS[k].name) == len && memcmp(PS_BUILTINS[k].name, s, len) == 0) {
      index = k + 1;
      break;
    }
  }
  TypeId t;
  if (index != 0 && PS_BUILTINS[index - 1].sig != NULL) {
    t = ps_sig(p, PS_BUILTINS[index - 1].sig);
  } else {
    t = type_func(&p->tt, T_INT, NULL, 0, false, false);
  }
  Decl d = {.name = name,
            .type = t,
            .kind = DK_FUNC,
            .flags = DF_BUILTIN,
            .linkage = LINK_EXTERNAL,
            .depth = 0,
            .builtin = index != 0 ? index : UINT32_MAX};
  u32 di = ps_new_decl(p, d);
  // Bound at file scope, under whatever blocks are open: no undo entry, so
  // leaving a block keeps it; ps_unit_end clears it
  if (p->ord[name] == 0) {
    p->ord[name] = di;
    BufAppend(&p->builtin_names, &name, sizeof(name));
  }
  return di;
}

// The result type of a type-generic atomic or sync builtin
static TypeId ps_generic_result(Parser *p, const u8 *name, u32 len,
                                const Operand *args, u32 n) {
  char buf[64];
  u32 m = len < 63 ? len : 63;
  memcpy(buf, name, m);
  buf[m] = 0;
  if (strstr(buf, "compare_exchange") || strstr(buf, "bool_compare") ||
      strstr(buf, "test_and_set") || strstr(buf, "lock_free") ||
      strstr(buf, "_overflow")) {
    return T_BOOL;
  }
  if (strstr(buf, "store") || strstr(buf, "clear") || strstr(buf, "fence") ||
      strstr(buf, "release") || strstr(buf, "synchronize") ||
      strstr(buf, "c11_atomic_init")) {
    return T_VOID;
  }
  if ((strcmp(buf, "__atomic_load") == 0 || strcmp(buf, "__atomic_exchange") == 0)) {
    return T_VOID;
  }
  if (n > 0 && type_is_pointer(&p->tt, args[0].type)) {
    TypeId t = TY_UNQUAL(type_base(&p->tt, args[0].type));
    if (type_kind(&p->tt, t) == TY_ATOMIC) {
      t = type_base(&p->tt, t);
    }
    return TY_UNQUAL(t);
  }
  return T_INT;
}

// --------------------------------------
// Builtin calls

static bool ps_str_is(const char *a, const char *b) {
  while (*a != 0 && *a == *b) {
    a++;
    b++;
  }
  return *a == *b;
}

static bool ps_str_prefix(const char *s, const char *pre) {
  while (*pre != 0) {
    if (*s++ != *pre++) {
      return false;
    }
  }
  return true;
}

static u32 ps_cstr_len(const char *s) {
  u32 n = 0;
  while (s[n] != 0) {
    n++;
  }
  return n;
}

// The object symbol of the external function named s
static u32 ps_extern_sym(Parser *p, const char *s) {
  u32 len = ps_cstr_len(s);
  u32 id = ident_intern(p->pp->lx->idents, (const u8 *)s, len, ident_hash((const u8 *)s, len));
  return ps_name_sym(p, id, SYM_EXTERN);
}

// A float value's bits, as an integer of its size
static u32 ps_fbits(Parser *p, u32 v, u8 ty) {
  u32 slot = ir_slot(&p->ir, 8, 8);
  u8 lg = ty == IR_F64 ? 3 : 2;
  ps_e(p, IR_STORE, IR_VOID, lg, ps_slot_addr(p, slot), v);
  return ps_e(p, IR_LOAD, ty == IR_F64 ? IR_I64 : IR_I32, lg, ps_slot_addr(p, slot), 0);
}

// The element type an atomic builtin's pointer argument points to
static TypeId ps_atomic_elem(Parser *p, const Operand *ptr) {
  TypeId t = ps_strip(p, ptr->type);
  if (!type_is_pointer(&p->tt, t)) {
    return T_INT;
  }
  return ps_strip(p, type_base(&p->tt, t));
}

// Extends an atomic operation's result, zero-extended from its width, to
// the element's canonical value
static u32 ps_atomic_result(Parser *p, u32 v, TypeId e) {
  if (type_is_integer(&p->tt, e) && ps_bits(p, e) < 32 && ps_signed(p, e)) {
    return ps_e(p, IR_EXT, IR_I32, ps_lg(ps_bits(p, e) / 8) | MW_SIGNED, v, 0);
  }
  return v;
}

// a OP b in the IR type ty, for the read-modify-write builtins
static u32 ps_atomic_apply(Parser *p, u8 op, u8 ty, u32 a, u32 b) {
  switch (op) {
  case IA_ADD:
    return ps_e(p, IR_ADD, ty, 0, a, b);
  case IA_SUB:
    return ps_e(p, IR_SUB, ty, 0, a, b);
  case IA_AND:
    return ps_e(p, IR_AND, ty, 0, a, b);
  case IA_OR:
    return ps_e(p, IR_OR, ty, 0, a, b);
  case IA_XOR:
    return ps_e(p, IR_XOR, ty, 0, a, b);
  case IA_NAND:
    return ps_e(p, IR_NOT, ty, 0, ps_e(p, IR_AND, ty, 0, a, b), 0);
  default:
    return b;
  }
}

static bool ps_atomic_op(const char *s, u8 *op) {
  static const struct {
    const char *name;
    u8 op;
  } ops[] = {{"add", IA_ADD}, {"sub", IA_SUB}, {"and", IA_AND},  {"or", IA_OR},
             {"xor", IA_XOR}, {"nand", IA_NAND}, {"max", 255}, {"min", 255}};
  for (u32 i = 0; i < LEX_COUNT(ops); i++) {
    if (ps_str_is(s, ops[i].name)) {
      *op = ops[i].op;
      return ops[i].op != 255;
    }
  }
  return false;
}

static u32 ps_gen_overflow(Parser *p, char kind, const Operand *a, const Operand *b,
                           const Operand *res) {
  TypeId r = ps_atomic_elem(p, res);
  u8 ty = ps_irty(p, r);
  bool sg = ps_signed(p, r);
  u32 out;
  u32 ov;
  if (ps_bits(p, r) <= 32 && ps_bits(p, a->type) <= 32 && ps_bits(p, b->type) <= 32) {
    // Exact in 64 bits
    u32 x = ps_cvt(p, ps_val(p, a), a->type, ps_signed(p, a->type) ? T_LONG : T_ULONG);
    u32 y = ps_cvt(p, ps_val(p, b), b->type, ps_signed(p, b->type) ? T_LONG : T_ULONG);
    u8 op = kind == '+' ? IR_ADD : kind == '-' ? IR_SUB : IR_MUL;
    u32 wide = ps_e(p, op, IR_I64, 0, x, y);
    out = ps_cvt(p, wide, T_LONG, r);
    u32 back = ps_cvt(p, out, r, T_LONG);
    ov = ps_e(p, IR_CMP, IR_I64, IC_NE, back, wide);
  } else {
    u32 x = ps_cvt(p, ps_val(p, a), a->type, r);
    u32 y = ps_cvt(p, ps_val(p, b), b->type, r);
    u32 zero = ps_k(p, ty, 0);
    if (kind == '+' || kind == '-') {
      out = ps_e(p, kind == '+' ? IR_ADD : IR_SUB, ty, 0, x, y);
      if (sg) {
        u32 t1 = kind == '+' ? ps_e(p, IR_XOR, ty, 0, x, out) : ps_e(p, IR_XOR, ty, 0, x, y);
        u32 t2 = kind == '+' ? ps_e(p, IR_XOR, ty, 0, y, out) : ps_e(p, IR_XOR, ty, 0, x, out);
        ov = ps_e(p, IR_CMP, ty, IC_SLT, ps_e(p, IR_AND, ty, 0, t1, t2), zero);
      } else {
        ov = kind == '+' ? ps_e(p, IR_CMP, ty, IC_ULT, out, x) : ps_e(p, IR_CMP, ty, IC_ULT, x, y);
      }
    } else {
      out = ps_e(p, IR_MUL, ty, 0, x, y);
      u32 q = ps_e(p, sg ? IR_SDIV : IR_UDIV, ty, 0, out, x);
      u32 nz = ps_e(p, IR_CMP, ty, IC_NE, x, zero);
      ov = ps_e(p, IR_AND, IR_I32, 0, nz, ps_e(p, IR_CMP, ty, IC_NE, q, y));
      if (sg) {
        u64 min = ty == IR_I64 ? (u64)1 << 63 : (u64)1 << 31;
        u32 m1 = ps_k(p, ty, UINT64_MAX), mn = ps_k(p, ty, min);
        u32 c1 = ps_e(p, IR_AND, IR_I32, 0, ps_e(p, IR_CMP, ty, IC_EQ, x, m1),
                      ps_e(p, IR_CMP, ty, IC_EQ, y, mn));
        u32 c2 = ps_e(p, IR_AND, IR_I32, 0, ps_e(p, IR_CMP, ty, IC_EQ, y, m1),
                      ps_e(p, IR_CMP, ty, IC_EQ, x, mn));
        ov = ps_e(p, IR_OR, IR_I32, 0, ov, ps_e(p, IR_OR, IR_I32, 0, c1, c2));
      }
    }
  }
  ps_e(p, IR_STORE, IR_VOID, ps_mw(p, r), ps_val(p, res), out);
  return ov;
}

// Emits a call of a builtin; returns its value
static u32 ps_gen_builtin(Parser *p, const Operand *fn, u32 builtin, const Operand *pairs, u32 n,
                          u32 loc) {
  char nm[128];
  if (builtin == UINT32_MAX) {
    const u8 *s = ident_name(p->idents, ps_decl(p, fn->decl)->name);
    u32 len = StrLen(s) < 127 ? StrLen(s) : 127;
    memcpy(nm, s, len);
    nm[len] = 0;
  } else {
    const char *s = PS_BUILTINS[builtin - 1].name;
    u32 len = ps_cstr_len(s) < 127 ? ps_cstr_len(s) : 127;
    memcpy(nm, s, len);
    nm[len] = 0;
  }
#define ARG(i) (&pairs[2 * (i) + 1])
#define PRE(i) (&pairs[2 * (i)])
  TypeId ft = type_base(&p->tt, ps_strip(p, fn->type));
  TypeId rt = ps_strip(p, type_base(&p->tt, ft));
  u8 rty = ps_irty(p, rt);
  if (ps_str_is(nm, "__builtin_expect") || ps_str_is(nm, "__builtin_expect_with_probability") ||
      ps_str_is(nm, "__builtin_assume_aligned") || ps_str_is(nm, "__builtin_extract_return_addr")) {
    return n > 0 ? ps_val(p, ARG(0)) : 0;
  }
  if (ps_str_is(nm, "__builtin_constant_p")) {
    return 0; // the call folds to a constant once made
  }
  if (ps_str_is(nm, "__builtin_unreachable") || ps_str_is(nm, "__builtin_trap") ||
      ps_str_is(nm, "__builtin_debugtrap")) {
    ps_e(p, IR_TRAP, IR_VOID, 0, 0, 0);
    return 0;
  }
  if (ps_str_is(nm, "__builtin_assume") || ps_str_is(nm, "__builtin_prefetch") ||
      ps_str_is(nm, "__builtin_va_end") || ps_str_is(nm, "__atomic_signal_fence") ||
      ps_str_is(nm, "__c11_atomic_signal_fence")) {
    return 0;
  }
  if (ps_str_is(nm, "__builtin_va_start") || ps_str_is(nm, "__builtin_c23_va_start")) {
    ps_store(p, PRE(0), ps_e(p, IR_VAARGS, IR_I64, 0, p->va_named, 0));
    return 0;
  }
  if (ps_str_is(nm, "__builtin_va_copy")) {
    ps_store(p, PRE(0), ps_val(p, ARG(1)));
    return 0;
  }
  if (ps_str_prefix(nm, "__builtin_bswap")) {
    u32 v = ps_val(p, ARG(0));
    if (rty == IR_I64) {
      return ps_e(p, IR_BSWAP, IR_I64, 0, v, 0);
    }
    v = ps_e(p, IR_BSWAP, IR_I32, 0, v, 0);
    if (ps_str_is(nm, "__builtin_bswap16")) {
      v = ps_e(p, IR_LSHR, IR_I32, 0, v, ps_k(p, IR_I32, 16));
    }
    return v;
  }
  if (ps_str_prefix(nm, "__builtin_clz") || ps_str_prefix(nm, "__builtin_ctz") ||
      ps_str_prefix(nm, "__builtin_popcount") || ps_str_prefix(nm, "__builtin_parity") ||
      ps_str_prefix(nm, "__builtin_ffs")) {
    const Operand *a = ARG(0);
    u8 ty = ps_irty(p, a->type);
    u32 v = ps_val(p, a);
    bool shorts = nm[ps_cstr_len(nm) - 1] == 's' && !ps_str_prefix(nm, "__builtin_ffs");
    u32 r;
    if (ps_str_prefix(nm, "__builtin_clz")) {
      r = ps_e(p, IR_CLZ, ty, 0, v, 0);
      if (shorts) {
        r = ps_e(p, IR_SUB, IR_I32, 0, r, ps_k(p, IR_I32, 16));
      }
    } else if (ps_str_prefix(nm, "__builtin_ctz")) {
      if (shorts) {
        v = ps_e(p, IR_OR, IR_I32, 0, v, ps_k(p, IR_I32, 0x10000));
      }
      r = ps_e(p, IR_CTZ, ty, 0, v, 0);
    } else if (ps_str_prefix(nm, "__builtin_ffs")) {
      u32 c = ps_e(p, IR_ADD, ty, 0, ps_e(p, IR_CTZ, ty, 0, v, 0), ps_k(p, ty, 1));
      u32 nz = ps_e(p, IR_CMP, ty, IC_NE, v, ps_k(p, ty, 0));
      u32 mask = ps_e(p, IR_SUB, ty, 0, ps_k(p, ty, 0),
                      ty == IR_I64 ? ps_e(p, IR_EXT, IR_I64, MW_32, nz, 0) : nz);
      r = ps_e(p, IR_AND, ty, 0, c, mask);
    } else {
      r = ps_e(p, IR_POPCNT, ty, 0, v, 0);
      if (ps_str_prefix(nm, "__builtin_parity")) {
        r = ps_e(p, IR_AND, ty, 0, r, ps_k(p, ty, 1));
      }
    }
    return ty == IR_I64 ? ps_e(p, IR_EXT, IR_I32, MW_64, r, 0) : r;
  }
  if (ps_str_is(nm, "__builtin_abs") || ps_str_is(nm, "__builtin_labs") ||
      ps_str_is(nm, "__builtin_llabs")) {
    u32 v = ps_val(p, ARG(0));
    u32 m = ps_e(p, IR_ASHR, rty, 0, v, ps_k(p, rty, rty == IR_I64 ? 63 : 31));
    return ps_e(p, IR_SUB, rty, 0, ps_e(p, IR_XOR, rty, 0, v, m), m);
  }
  if (ps_str_is(nm, "__builtin_object_size") || ps_str_is(nm, "__builtin_dynamic_object_size")) {
    i64 t = 0;
    ps_fold_int(p, ARG(1), &t);
    return ps_k(p, IR_I64, (t & 2) ? 0 : UINT64_MAX);
  }
  if (ps_str_is(nm, "__builtin_alloca") || ps_str_is(nm, "__builtin_alloca_with_align")) {
    return ps_e(p, IR_ALLOCA, IR_I64, 0, ps_val(p, ARG(0)), 0);
  }
  if (ps_str_is(nm, "__builtin_frame_address")) {
    return ps_e(p, IR_FRAME, IR_I64, 0, 0, 0);
  }
  if (ps_str_is(nm, "__builtin_return_address")) {
    return ps_e(p, IR_RETADDR, IR_I64, 0, 0, 0);
  }
  if (ps_str_prefix(nm, "__builtin_huge_val") || ps_str_prefix(nm, "__builtin_inf")) {
    return rty == IR_F32 ? ps_k(p, IR_F32, 0x7F800000u) : ps_k(p, IR_F64, 0x7FF0000000000000ull);
  }
  if (ps_str_prefix(nm, "__builtin_nan")) {
    return rty == IR_F32 ? ps_k(p, IR_F32, 0x7FC00000u) : ps_k(p, IR_F64, 0x7FF8000000000000ull);
  }
  if (ps_str_prefix(nm, "__builtin_fabs")) {
    return ps_e(p, IR_FABS, rty, 0, ps_val(p, ARG(0)), 0);
  }
  if (ps_str_is(nm, "__builtin_sqrt") || ps_str_is(nm, "__builtin_sqrtf")) {
    return ps_e(p, IR_FSQRT, rty, 0, ps_val(p, ARG(0)), 0);
  }
  if (ps_str_is(nm, "__builtin_isnan") || ps_str_is(nm, "__builtin_isinf") ||
      ps_str_is(nm, "__builtin_isfinite") || ps_str_is(nm, "__builtin_isnormal") ||
      ps_str_is(nm, "__builtin_signbit")) {
    const Operand *a = ARG(0);
    u8 ty = ps_irty(p, a->type);
    if (!ps_is_float_ir(ty)) {
      ps_unsupported(p, loc, "this classification builtin");
      return 0;
    }
    u32 v = ps_val(p, a);
    if (ps_str_is(nm, "__builtin_isnan")) {
      return ps_e(p, IR_FCMP, ty, IC_NE, v, v);
    }
    if (ps_str_is(nm, "__builtin_signbit")) {
      u32 b = ps_fbits(p, v, ty);
      u8 bt = ty == IR_F64 ? IR_I64 : IR_I32;
      b = ps_e(p, IR_LSHR, bt, 0, b, ps_k(p, bt, ty == IR_F64 ? 63 : 31));
      return bt == IR_I64 ? ps_e(p, IR_EXT, IR_I32, MW_64, b, 0) : b;
    }
    u32 inf = ty == IR_F32 ? ps_k(p, IR_F32, 0x7F800000u) : ps_k(p, IR_F64, 0x7FF0000000000000ull);
    u32 ab = ps_e(p, IR_FABS, ty, 0, v, 0);
    if (ps_str_is(nm, "__builtin_isinf")) {
      return ps_e(p, IR_FCMP, ty, IC_EQ, ab, inf);
    }
    u32 fin = ps_e(p, IR_FCMP, ty, IC_SLT, ab, inf);
    if (ps_str_is(nm, "__builtin_isfinite")) {
      return fin;
    }
    u32 min = ty == IR_F32 ? ps_k(p, IR_F32, 0x00800000u) : ps_k(p, IR_F64, 0x0010000000000000ull);
    return ps_e(p, IR_AND, IR_I32, 0, fin, ps_e(p, IR_FCMP, ty, IC_SGE, ab, min));
  }
  if (ps_str_prefix(nm, "__builtin_isgreater") || ps_str_prefix(nm, "__builtin_isless") ||
      ps_str_is(nm, "__builtin_isunordered")) {
    TypeId ct = type_common(&p->tt, ps_strip(p, ARG(0)->type), ps_strip(p, ARG(1)->type));
    u8 ty = ps_irty(p, ct);
    u32 x = ps_cvt(p, ps_val(p, ARG(0)), ARG(0)->type, ct);
    u32 y = ps_cvt(p, ps_val(p, ARG(1)), ARG(1)->type, ct);
    if (ps_str_is(nm, "__builtin_isunordered")) {
      return ps_e(p, IR_OR, IR_I32, 0, ps_e(p, IR_FCMP, ty, IC_NE, x, x),
                  ps_e(p, IR_FCMP, ty, IC_NE, y, y));
    }
    if (ps_str_is(nm, "__builtin_islessgreater")) {
      return ps_e(p, IR_OR, IR_I32, 0, ps_e(p, IR_FCMP, ty, IC_SLT, x, y),
                  ps_e(p, IR_FCMP, ty, IC_SGT, x, y));
    }
    u8 c = ps_str_is(nm, "__builtin_isgreater")        ? IC_SGT
           : ps_str_is(nm, "__builtin_isgreaterequal") ? IC_SGE
           : ps_str_is(nm, "__builtin_isless")         ? IC_SLT
                                                       : IC_SLE;
    return ps_e(p, IR_FCMP, ty, c, x, y);
  }
  // Overflow checks
  {
    const char *s = nm + 10;
    if (ps_str_prefix(nm, "__builtin_") && n == 3) {
      char kind = 0;
      if (ps_str_is(s, "add_overflow") || ps_str_is(s, "sadd_overflow") ||
          ps_str_is(s, "saddl_overflow") || ps_str_is(s, "saddll_overflow") ||
          ps_str_is(s, "uadd_overflow") || ps_str_is(s, "uaddl_overflow") ||
          ps_str_is(s, "uaddll_overflow")) {
        kind = '+';
      } else if (ps_str_is(s, "sub_overflow") || ps_str_is(s, "ssub_overflow") ||
                 ps_str_is(s, "ssubl_overflow") || ps_str_is(s, "ssubll_overflow") ||
                 ps_str_is(s, "usub_overflow") || ps_str_is(s, "usubl_overflow") ||
                 ps_str_is(s, "usubll_overflow")) {
        kind = '-';
      } else if (ps_str_is(s, "mul_overflow") || ps_str_is(s, "smul_overflow") ||
                 ps_str_is(s, "smull_overflow") || ps_str_is(s, "smulll_overflow") ||
                 ps_str_is(s, "umul_overflow") || ps_str_is(s, "umull_overflow") ||
                 ps_str_is(s, "umulll_overflow")) {
        kind = '*';
      }
      if (kind != 0) {
        return ps_gen_overflow(p, kind, ARG(0), ARG(1), ARG(2));
      }
    }
  }
  // Atomics
  if (ps_str_prefix(nm, "__sync_") || ps_str_prefix(nm, "__atomic_") ||
      ps_str_prefix(nm, "__c11_atomic_")) {
    bool c11 = ps_str_prefix(nm, "__c11_atomic_");
    const char *s = c11 ? nm + 13 : ps_str_prefix(nm, "__sync_") ? nm + 7 : nm + 9;
    bool sync = ps_str_prefix(nm, "__sync_");
    if (ps_str_is(s, "synchronize") || ps_str_is(s, "thread_fence")) {
      ps_e(p, IR_FENCE, IR_VOID, 0, 0, 0);
      return 0;
    }
    if (ps_str_is(s, "is_lock_free") || ps_str_is(s, "always_lock_free")) {
      return ps_k(p, IR_I32, 1);
    }
    if (n == 0) {
      ps_unsupported(p, loc, "this atomic builtin");
      return 0;
    }
    const Operand *ptr = ARG(0);
    TypeId e = ps_atomic_elem(p, ptr);
    u8 ty = ps_irty(p, e);
    if (ty == IR_VOID || ps_is_float_ir(ty)) {
      ty = type_size(&p->tt, e) == 8 ? IR_I64 : IR_I32;
    }
    u8 lg = ps_lg(type_size(&p->tt, e));
    u32 addr = ps_val(p, ptr);
    u8 op;
    // A value argument, converted to the element type
#define VAL(i) ps_cvt(p, ps_val(p, ARG(i)), ARG(i)->type, e)
    if (ps_str_is(s, "init")) {
      ps_e(p, IR_STORE, IR_VOID, lg, addr, VAL(1));
      return 0;
    }
    if (ps_str_is(s, "load_n") || (c11 && ps_str_is(s, "load"))) {
      return ps_atomic_result(p, ps_e(p, IR_LOAD, ty, lg | MW_ATOMIC, addr, 0), e);
    }
    if (ps_str_is(s, "load")) {
      TypeId pe = e;
      u32 v = ps_e(p, IR_LOAD, ty, lg | MW_ATOMIC, addr, 0);
      ps_e(p, IR_STORE, IR_VOID, ps_lg(type_size(&p->tt, pe)), ps_val(p, ARG(1)), v);
      return 0;
    }
    if (ps_str_is(s, "store_n") || (c11 && ps_str_is(s, "store"))) {
      ps_e(p, IR_STORE, IR_VOID, lg | MW_ATOMIC, addr, VAL(1));
      return 0;
    }
    if (ps_str_is(s, "store")) {
      u32 v = ps_e(p, IR_LOAD, ty, lg, ps_val(p, ARG(1)), 0);
      ps_e(p, IR_STORE, IR_VOID, lg | MW_ATOMIC, addr, v);
      return 0;
    }
    if (ps_str_is(s, "lock_release") || ps_str_is(s, "clear")) {
      ps_e(p, IR_STORE, IR_VOID, (ps_str_is(s, "clear") ? 0 : lg) | MW_ATOMIC, addr,
           ps_k(p, ty, 0));
      return 0;
    }
    if (ps_str_is(s, "test_and_set")) {
      u32 old = ps_e(p, IR_ATOMIC, IR_I32, (u8)(0 | (IA_XCHG << 4)), addr, ps_k(p, IR_I32, 1));
      return ps_e(p, IR_CMP, IR_I32, IC_NE, old, ps_k(p, IR_I32, 0));
    }
    if (ps_str_is(s, "lock_test_and_set") || ps_str_is(s, "exchange_n") ||
        (c11 && ps_str_is(s, "exchange"))) {
      return ps_atomic_result(
          p, ps_e(p, IR_ATOMIC, ty, (u8)(lg | (IA_XCHG << 4)), addr, VAL(1)), e);
    }
    if (ps_str_is(s, "exchange")) {
      u32 v = ps_e(p, IR_LOAD, ty, lg, ps_val(p, ARG(1)), 0);
      u32 old = ps_e(p, IR_ATOMIC, ty, (u8)(lg | (IA_XCHG << 4)), addr, v);
      ps_e(p, IR_STORE, IR_VOID, lg, ps_val(p, ARG(2)), old);
      return 0;
    }
    if (ps_str_is(s, "val_compare_and_swap") || ps_str_is(s, "bool_compare_and_swap")) {
      u32 expect = VAL(1);
      u32 w[2] = {expect, VAL(2)};
      ir_use(&p->ir, w[0]);
      ir_use(&p->ir, w[1]);
      u32 old = ps_e(p, IR_CAS, ty, lg, addr, ir_extra_add(&p->ir, w, 2));
      if (ps_str_is(s, "val_compare_and_swap")) {
        return ps_atomic_result(p, old, e);
      }
      return ps_e(p, IR_CMP, ty, IC_EQ, old, expect);
    }
    if (ps_str_prefix(s, "compare_exchange")) {
      // (ptr, expected*, desired or desired*, ...)
      u32 eptr = ps_val(p, ARG(1));
      u32 expect = ps_e(p, IR_LOAD, ty, lg, eptr, 0);
      bool by_ptr = !c11 && !ps_str_is(s, "compare_exchange_n");
      u32 desired = by_ptr ? ps_e(p, IR_LOAD, ty, lg, ps_val(p, ARG(2)), 0) : VAL(2);
      u32 w[2] = {expect, desired};
      ir_use(&p->ir, expect);
      ir_use(&p->ir, desired);
      u32 old = ps_e(p, IR_CAS, ty, lg, addr, ir_extra_add(&p->ir, w, 2));
      u32 ok = ps_e(p, IR_CMP, ty, IC_EQ, old, expect);
      ps_e(p, IR_STORE, IR_VOID, lg, eptr, old);
      return ok;
    }
    // fetch_OP, OP_fetch, fetch_and_OP, OP_and_fetch
    bool fetch_first = ps_str_prefix(s, "fetch_");
    char word[16] = {0};
    const char *w0 = fetch_first ? s + (sync ? 10 : 6) : s;
    u32 wl = 0;
    while (w0[wl] != 0 && w0[wl] != '_' && wl < 15) {
      word[wl] = w0[wl];
      wl++;
    }
    if (ps_atomic_op(word, &op)) {
      u32 v = VAL(1);
      if (c11 && type_is_pointer(&p->tt, e) && (op == IA_ADD || op == IA_SUB)) {
        u32 sz = ps_elem_size(p, e);
        v = ps_e(p, IR_MUL, IR_I64, 0, ps_cvt(p, ps_val(p, ARG(1)), ARG(1)->type, T_LONG),
                 ps_k(p, IR_I64, sz));
      }
      u32 old = ps_e(p, IR_ATOMIC, ty, (u8)(lg | (op << 4)), addr, v);
      old = ps_atomic_result(p, old, e);
      if (fetch_first) {
        return old;
      }
      return ps_atomic_result(p, ps_atomic_apply(p, op, ty, old, v), e);
    }
#undef VAL
    ps_unsupported(p, loc, "this atomic builtin");
    return 0;
  }
  // ARM CRC32
  if (ps_str_prefix(nm, "__builtin_arm_crc32")) {
    const char *s = nm + 19;
    bool c = *s == 'c';
    if (c) {
      s++;
    }
    u8 lg = *s == 'b' ? 0 : *s == 'h' ? 1 : *s == 'w' ? 2 : 3;
    u32 crc = ps_val(p, ARG(0));
    u32 data = ps_val(p, ARG(1));
    return ps_e(p, IR_CRC32, IR_I32, (u8)(lg | (c ? 4 : 0)), crc, data);
  }
  // A library function under a builtin's name
  if (ps_str_prefix(nm, "__builtin_") && builtin != UINT32_MAX && PS_BUILTINS[builtin - 1].sig &&
      !ps_str_prefix(nm, "__builtin_neon") && !ps_str_prefix(nm, "__builtin_arm")) {
    u32 at = (u32)p->call_args.len;
    for (u32 i = 0; i < n; i++) {
      BufAppend(&p->call_args, ARG(i), sizeof(Operand));
    }
    const Operand *as = (const Operand *)(void *)(p->call_args.data + at);
    u32 callee = ps_e(p, IR_SYM, IR_I64, 0, ps_extern_sym(p, nm + 10), 0);
    u32 r = ps_gen_call(p, callee, ft, as, n);
    p->call_args.len = at;
    return r;
  }
#undef ARG
#undef PRE
  char what[160];
  snprintf(what, sizeof(what), "the builtin '%s'", nm);
  ps_unsupported(p, loc, what);
  return 0;
}

// va_arg(ap, t): Apple's arm64 passes variadic arguments on the stack, each
// in 8-byte slots, an aggregate over 16 bytes by its address
static u32 ps_gen_va_arg(Parser *p, const Operand *ap, TypeId t) {
  TypeId st = ps_strip(p, t);
  u64 size = type_is_complete(&p->tt, st) ? type_size(&p->tt, st) : 8;
  u32 cur = ps_load(p, ps_addr(p, ap), ap->type);
  u32 addr = cur;
  u64 step = (size + 7) / 8 * 8;
  if (ps_is_mem(p, st) && size > 16) {
    addr = ps_e(p, IR_LOAD, IR_I64, MW_64, cur, 0);
    step = 8;
  }
  Operand lv = *ap;
  ps_store(p, &lv, ps_add_off(p, cur, (i64)step));
  if (ps_is_mem(p, st)) {
    return addr;
  }
  return ps_load(p, addr, st);
}

// --------------------------------------
// NEON intrinsics
//
// <arm_neon.h> gives the intrinsics as prototypes. A call of one is made
// here into scalar code over the lanes, which sit in memory like the
// elements of an array: slow, but each intrinsic is a few lines.

typedef struct {
  TypeId elem;
  u32 lanes;
  u32 esize;
} PsLanes;

static bool ps_lanes(Parser *p, TypeId t, PsLanes *l) {
  t = ps_strip(p, t);
  if (type_kind(&p->tt, t) != TY_VECTOR) {
    return false;
  }
  l->elem = ps_strip(p, type_base(&p->tt, t));
  l->esize = (u32)type_size(&p->tt, l->elem);
  l->lanes = l->esize ? (u32)(type_size(&p->tt, t) / l->esize) : 0;
  return l->lanes > 0;
}

// Lane i of the vector at addr, as an I64 extended by its signedness, or
// as its float value
static u32 ps_lane_get(Parser *p, u32 addr, const PsLanes *l, u32 i) {
  u32 v = ps_load(p, ps_add_off(p, addr, (i64)i * l->esize), l->elem);
  if (ps_is_float_ir(ps_irty(p, l->elem))) {
    return v;
  }
  return ps_cvt(p, v, l->elem, T_LONG);
}

// Stores v, an I64 or a float of the lane's type, in lane i
static void ps_lane_set(Parser *p, u32 addr, const PsLanes *l, u32 i, u32 v) {
  if (!ps_is_float_ir(ps_irty(p, l->elem))) {
    v = ps_cvt(p, v, T_LONG, l->elem);
  }
  Operand lv = {.type = l->elem, .kind = OK_LVAL,
                .val = ps_add_off(p, addr, (i64)i * l->esize)};
  ps_store(p, &lv, v);
}

// x when m, an I32 0 or 1, is 1, else y; on I64s
static u32 ps_select64(Parser *p, u32 m, u32 x, u32 y) {
  u32 mask = ps_e(p, IR_NEG, IR_I64, 0, ps_e(p, IR_EXT, IR_I64, MW_32, m, 0), 0);
  u32 d = ps_e(p, IR_AND, IR_I64, 0, ps_e(p, IR_XOR, IR_I64, 0, x, y), mask);
  return ps_e(p, IR_XOR, IR_I64, 0, y, d);
}

// v, an I64, clamped to the range of integer type t
static u32 ps_saturate(Parser *p, u32 v, TypeId t) {
  u32 bits = ps_bits(p, t);
  if (bits >= 64) {
    return v;
  }
  i64 lo = ps_signed(p, t) ? -((i64)1 << (bits - 1)) : 0;
  i64 hi = ps_signed(p, t) ? ((i64)1 << (bits - 1)) - 1 : ((i64)1 << bits) - 1;
  u32 klo = ps_k(p, IR_I64, (u64)lo), khi = ps_k(p, IR_I64, (u64)hi);
  v = ps_select64(p, ps_e(p, IR_CMP, IR_I64, IC_SLT, v, klo), klo, v);
  khi = ps_k(p, IR_I64, (u64)hi);
  return ps_select64(p, ps_e(p, IR_CMP, IR_I64, IC_SGT, v, khi), khi, v);
}

// Whether a call is of an intrinsic of <arm_neon.h> or <arm_acle.h>
static bool ps_is_neon(Parser *p, const Operand *fn) {
  if (fn->decl == 0) {
    return false;
  }
  const Decl *d = ps_decl(p, fn->decl);
  return d->kind == DK_FUNC && !(d->flags & DF_DEFINED) && pp_loc_in_arm_header(p->pp, d->loc);
}

// The constant an intrinsic needs for argument a, such as a lane or a shift
static bool ps_neon_imm(Parser *p, const Operand *a, i64 *v, u32 loc) {
  if (!ps_fold_int(p, a, v)) {
    ps_error(p, loc, "argument to the intrinsic must be a constant integer");
    return false;
  }
  return true;
}

// Makes the code of a call of NEON intrinsic fn; returns its value
static u32 ps_gen_neon(Parser *p, const Operand *fn, TypeId ft, const Operand *as, u32 n,
                       u32 loc) {
  const u8 *full = ident_name(p->idents, ps_decl(p, fn->decl)->name);
  if (full[0] == '_') {
    // <arm_acle.h>
    const char *a = (const char *)full;
    TypeId rt = ps_strip(p, type_base(&p->tt, ft));
    if (ps_str_prefix(a, "__crc32") && n == 2) {
      const char *s = a + 7;
      bool c = *s == 'c';
      s += c;
      u8 lg = *s == 'b' ? 0 : *s == 'h' ? 1 : *s == 'w' ? 2 : 3;
      return ps_e(p, IR_CRC32, IR_I32, (u8)(lg | (c ? 4 : 0)), ps_val(p, &as[0]), ps_val(p, &as[1]));
    }
    if ((ps_str_is(a, "__clz") || ps_str_is(a, "__clzl") || ps_str_is(a, "__clzll") ||
         ps_str_is(a, "__rev") || ps_str_is(a, "__revl") || ps_str_is(a, "__revll")) &&
        n == 1) {
      TypeId at = ps_strip(p, as[0].type);
      u8 ty = ps_irty(p, at);
      u32 v = ps_e(p, a[2] == 'c' ? IR_CLZ : IR_BSWAP, ty, 0, ps_val(p, &as[0]), 0);
      return ps_cvt(p, v, at, rt);
    }
    char what[96];
    snprintf(what, sizeof(what), "the intrinsic '%s'", a);
    ps_unsupported(p, loc, what);
    return 0;
  }
  // The operation: the name between v and the first _, without a final q
  char op[24];
  u32 len = 0;
  while (full[1 + len] != 0 && full[1 + len] != '_' && len < sizeof(op) - 1) {
    op[len] = (char)full[1 + len];
    len++;
  }
  if (len > 1 && op[len - 1] == 'q') {
    len--;
  }
  op[len] = 0;
  const u8 *rest = full + 1 + len;
  while (*rest != 0 && *rest != '_') {
    rest++;
  }
  bool high = ps_str_prefix((const char *)rest, "_high");
  const Type *fr = type_rec(&p->tt, ft);
  TypeId rt = ps_strip(p, fr->base);
  const u32 *params = (const u32 *)(void *)p->tt.params.data + fr->extra + 1;
  PsLanes r = {0}, a = {0}, b = {0};
  bool rv = ps_lanes(p, rt, &r);
  bool av = n > 0 && ps_lanes(p, params[0], &a);
  bool bv = n > 1 && ps_lanes(p, params[1], &b);
  u32 x = n > 0 ? ps_val(p, &as[0]) : 0;
  u32 y = n > 1 ? ps_val(p, &as[1]) : 0;
  u32 res = rv || ps_is_mem(p, rt) ? ps_temp(p, rt) : 0;
  i64 imm = 0;
  bool fl = (rv && ps_is_float_ir(ps_irty(p, r.elem))) || (av && ps_is_float_ir(ps_irty(p, a.elem)));
  u32 vsize = rv ? (u32)type_size(&p->tt, rt) : 0;

  // Moving data
  if (ps_str_is(op, "reinterpret")) {
    ps_copy(p, res, x, vsize);
    return res;
  }
  if (ps_str_is(op, "ld1") && rv) {
    ps_copy(p, res, x, vsize);
    return res;
  }
  if (ps_str_is(op, "st1") && bv) {
    ps_copy(p, x, y, type_size(&p->tt, params[1]));
    return 0;
  }
  if ((ps_str_is(op, "st2") || ps_str_is(op, "st3") || ps_str_is(op, "st4")) && n == 2) {
    // Interleaved: the struct's vectors in turn, lane by lane
    u32 k = (u32)(op[2] - '0');
    TypeId vt;
    u32 cnt;
    if (!ps_hfa(p, params[1], &vt, &cnt) || !ps_lanes(p, vt, &b)) {
      goto unsupported;
    }
    u32 vs = (u32)type_size(&p->tt, vt);
    for (u32 i = 0; i < b.lanes; i++) {
      for (u32 j = 0; j < k; j++) {
        u32 v = ps_lane_get(p, ps_add_off(p, y, (i64)j * vs), &b, i);
        ps_lane_set(p, x, &b, i * k + j, v);
      }
    }
    return 0;
  }
  if (ps_str_is(op, "dup") && rv) {
    u32 v = fl ? ps_cvt(p, x, params[0], r.elem) : ps_cvt(p, x, params[0], T_LONG);
    for (u32 i = 0; i < r.lanes; i++) {
      ps_lane_set(p, res, &r, i, v);
    }
    return res;
  }
  if (ps_str_is(op, "get") && ps_str_prefix((const char *)rest, "_lane") && av) {
    if (!ps_neon_imm(p, &as[1], &imm, loc)) {
      return 0;
    }
    return ps_load(p, ps_add_off(p, x, imm * a.esize), a.elem);
  }
  if (ps_str_is(op, "get") && rv) {
    // _low and _high: half of the vector
    ps_copy(p, res, ps_add_off(p, x, high ? vsize : 0), vsize);
    return res;
  }
  if (ps_str_is(op, "set") && rv && n == 3) {
    if (!ps_neon_imm(p, &as[2], &imm, loc)) {
      return 0;
    }
    ps_copy(p, res, y, vsize);
    Operand lv = {.type = r.elem, .kind = OK_LVAL, .val = ps_add_off(p, res, imm * r.esize)};
    ps_store(p, &lv, ps_cvt(p, x, params[0], r.elem));
    return res;
  }
  if (ps_str_is(op, "combine") && rv && av) {
    u32 half = (u32)type_size(&p->tt, params[0]);
    ps_copy(p, res, x, half);
    ps_copy(p, ps_add_off(p, res, half), y, half);
    return res;
  }
  if (ps_str_is(op, "ext") && rv && n == 3) {
    if (!ps_neon_imm(p, &as[2], &imm, loc)) {
      return 0;
    }
    for (u32 i = 0; i < r.lanes; i++) {
      u32 j = i + (u32)imm;
      u32 v = j < r.lanes ? ps_lane_get(p, x, &r, j) : ps_lane_get(p, y, &r, j - r.lanes);
      ps_lane_set(p, res, &r, i, v);
    }
    return res;
  }
  if ((ps_str_is(op, "zip1") || ps_str_is(op, "zip2")) && rv) {
    u32 base = op[3] == '2' ? r.lanes / 2 : 0;
    for (u32 i = 0; i < r.lanes / 2; i++) {
      ps_lane_set(p, res, &r, 2 * i, ps_lane_get(p, x, &r, base + i));
      ps_lane_set(p, res, &r, 2 * i + 1, ps_lane_get(p, y, &r, base + i));
    }
    return res;
  }
  if (ps_str_is(op, "trn") && av && !rv) {
    // A pair: the even lanes of both, then the odd ones
    u32 vs = (u32)type_size(&p->tt, params[0]);
    for (u32 i = 0; i < a.lanes; i += 2) {
      ps_lane_set(p, res, &a, i, ps_lane_get(p, x, &a, i));
      ps_lane_set(p, res, &a, i + 1, ps_lane_get(p, y, &a, i));
      u32 r1 = ps_add_off(p, res, vs);
      ps_lane_set(p, r1, &a, i, ps_lane_get(p, x, &a, i + 1));
      r1 = ps_add_off(p, res, vs);
      ps_lane_set(p, r1, &a, i + 1, ps_lane_get(p, y, &a, i + 1));
    }
    return res;
  }
  if (fl) {
    goto unsupported;
  }

  // Across the lanes
  if ((ps_str_is(op, "maxv") || ps_str_is(op, "minv") || ps_str_is(op, "addv")) && av) {
    u32 acc = ps_lane_get(p, x, &a, 0);
    u8 c = ps_signed(p, a.elem) ? (op[1] == 'a' ? IC_SGT : IC_SLT)
                                : (op[1] == 'a' ? IC_UGT : IC_ULT);
    for (u32 i = 1; i < a.lanes; i++) {
      u32 v = ps_lane_get(p, x, &a, i);
      if (op[0] == 'a') {
        acc = ps_e(p, IR_ADD, IR_I64, 0, acc, v);
      } else {
        acc = ps_select64(p, ps_e(p, IR_CMP, IR_I64, c, v, acc), v, acc);
      }
    }
    return ps_cvt(p, acc, T_LONG, rt);
  }

  // Shifts by a constant, which narrow or widen some
  bool shift_n = ps_str_prefix((const char *)rest, "_n") &&
                 (ps_str_prefix(op, "sh") || ps_str_prefix(op, "rsh") || ps_str_prefix(op, "qrsh") ||
                  ps_str_prefix(op, "qsh"));
  if (shift_n && rv && av) {
    if (!ps_neon_imm(p, &as[1], &imm, loc)) {
      return 0;
    }
    bool left = ps_str_is(op, "shl") || ps_str_is(op, "shll");
    bool round = op[0] == 'r' || (op[0] == 'q' && op[1] == 'r');
    bool sat = op[0] == 'q';
    for (u32 i = 0; i < r.lanes; i++) {
      u32 v = ps_lane_get(p, x, &a, i);
      if (left) {
        v = ps_e(p, IR_SHL, IR_I64, 0, v, ps_k(p, IR_I64, (u64)imm));
      } else {
        if (round && imm > 0) {
          v = ps_e(p, IR_ADD, IR_I64, 0, v, ps_k(p, IR_I64, (u64)1 << (imm - 1)));
        }
        bool arith = ps_signed(p, a.elem) || a.esize < 8;
        v = ps_e(p, arith ? IR_ASHR : IR_LSHR, IR_I64, 0, v, ps_k(p, IR_I64, (u64)imm));
      }
      if (sat) {
        v = ps_saturate(p, v, r.elem);
      }
      ps_lane_set(p, res, &r, i, v);
    }
    return res;
  }

  // Lane by lane, widening when the result's lanes are wider
  if (rv && av) {
    static const struct {
      const char *name;
      u8 ir;
    } ops[] = {{"add", IR_ADD},  {"sub", IR_SUB},  {"mul", IR_MUL},   {"and", IR_AND},
               {"orr", IR_OR},   {"eor", IR_XOR},  {"addl", IR_ADD},  {"subl", IR_SUB},
               {"mull", IR_MUL}, {"qadd", IR_ADD}, {"qsub", IR_SUB},  {"mlal", IR_MUL},
               {"mlsl", IR_MUL}, {"mla", IR_MUL},  {"mls", IR_MUL},   {"max", 0},
               {"min", 0},       {"ceq", 0},       {"cgt", 0},        {"cge", 0},
               {"clt", 0},       {"cle", 0},       {"neg", IR_NEG},   {"mvn", IR_NOT},
               {"abs", 0},       {"qmovun", 0},    {"qmovn", 0},      {"movn", 0},
               {"movl", 0},      {"qdmulh", 0}};
    u32 which = UINT32_MAX;
    for (u32 k = 0; k < LEX_COUNT(ops); k++) {
      if (ps_str_is(op, ops[k].name)) {
        which = k;
        break;
      }
    }
    if (which == UINT32_MAX) {
      goto unsupported;
    }
    const char *name = ops[which].name;
    bool acc = name[0] == 'm' && name[1] == 'l'; // mla, mls, mlal, mlsl
    // The operands' lanes: after an accumulator, for the multiply-adds
    PsLanes la = a, lb = b;
    u32 ox = x, oy = y;
    u32 z = 0;
    if (acc) {
      if (n < 3 || !ps_lanes(p, params[1], &la) || !ps_lanes(p, params[2], &lb)) {
        goto unsupported;
      }
      ox = y;
      oy = ps_val(p, &as[2]);
      z = x;
    }
    bool unary = ps_str_is(name, "neg") || ps_str_is(name, "mvn") || ps_str_is(name, "abs") ||
                 ps_str_prefix(name, "qmov") || ps_str_prefix(name, "mov");
    bool sg = ps_signed(p, la.elem);
    for (u32 i = 0; i < r.lanes; i++) {
      u32 u = ps_lane_get(p, ox, &la, i);
      u32 w = unary ? 0 : ps_lane_get(p, oy, bv || acc ? &lb : &la, i);
      u32 v;
      if (ps_str_is(name, "qdmulh")) {
        // The high half of twice the product, saturated
        v = ps_e(p, IR_SHL, IR_I64, 0, ps_e(p, IR_MUL, IR_I64, 0, u, w), ps_k(p, IR_I64, 1));
        v = ps_e(p, IR_ASHR, IR_I64, 0, v, ps_k(p, IR_I64, la.esize * 8));
      } else if (ops[which].ir != 0 && !unary) {
        v = ps_e(p, ops[which].ir, IR_I64, 0, u, w);
      } else if (ps_str_is(name, "neg") || ps_str_is(name, "mvn")) {
        v = ps_e(p, ops[which].ir, IR_I64, 0, u, 0);
      } else if (ps_str_is(name, "abs")) {
        v = ps_select64(p, ps_e(p, IR_CMP, IR_I64, IC_SLT, u, ps_k(p, IR_I64, 0)),
                        ps_e(p, IR_NEG, IR_I64, 0, u, 0), u);
      } else if (unary) {
        v = u; // the moves: narrowed or widened by the store
      } else if (ps_str_is(name, "max") || ps_str_is(name, "min")) {
        u8 c = name[1] == 'a' ? (sg ? IC_SGT : IC_UGT) : (sg ? IC_SLT : IC_ULT);
        v = ps_select64(p, ps_e(p, IR_CMP, IR_I64, c, u, w), u, w);
      } else {
        // The comparisons: all ones when true
        u8 c = ps_str_is(name, "ceq")   ? IC_EQ
               : ps_str_is(name, "cgt") ? (sg ? IC_SGT : IC_UGT)
               : ps_str_is(name, "cge") ? (sg ? IC_SGE : IC_UGE)
               : ps_str_is(name, "clt") ? (sg ? IC_SLT : IC_ULT)
                                        : (sg ? IC_SLE : IC_ULE);
        u32 m = ps_e(p, IR_EXT, IR_I64, MW_32, ps_e(p, IR_CMP, IR_I64, c, u, w), 0);
        v = ps_e(p, IR_NEG, IR_I64, 0, m, 0);
      }
      if (acc) {
        u32 base = ps_lane_get(p, z, &r, i);
        v = ps_e(p, name[2] == 'a' ? IR_ADD : IR_SUB, IR_I64, 0, base, v);
      }
      if (name[0] == 'q') {
        v = ps_saturate(p, v, r.elem);
      }
      ps_lane_set(p, res, &r, i, v);
    }
    return res;
  }
unsupported: {
  char what[96];
  snprintf(what, sizeof(what), "the intrinsic '%s'", (const char *)full);
  ps_unsupported(p, loc, what);
  return 0;
}
}

// --------------------------------------
// Primary expressions

static void ps_unary(Parser *p, Operand *op);
static void ps_cast(Parser *p, Operand *op);
static void ps_binary(Parser *p, Operand *op, int min_prec);

static void ps_number(Parser *p, Operand *op) {
  u32 len;
  const u8 *sp = pp_spelling(p->pp, &p->tok, &len);
  u32 loc = p->tok.loc;
  ps_advance(p);
  LitNumber num;
  lit_number(sp, len, &p->scratch, &num);
  if (num.status.error != LIT_OK) {
    u32 at = loc + (p->prev.expansion == 0 ? num.status.error_at : 0);
    switch (num.status.error) {
    case LIT_ERR_DIGIT:
      ps_error(p, at, "invalid digit in constant");
      break;
    case LIT_ERR_SUFFIX:
      ps_error(p, at, "invalid suffix on constant");
      break;
    case LIT_ERR_EXPONENT:
      ps_error(p, at, "exponent has no digits");
      break;
    default:
      ps_error(p, loc, "invalid numeric constant");
      break;
    }
    ps_op_error(op, loc);
    return;
  }
  bool imag = (num.suffix & LIT_SUFFIX_IMAG) != 0;
  if (num.kind == LIT_FLOAT) {
    TypeId t = (num.suffix & LIT_SUFFIX_F) ? T_FLOAT
               : (num.suffix & LIT_SUFFIX_L) ? T_LDOUBLE
               : (num.suffix & LIT_SUFFIX_F16) ? T_FLOAT16
                                              : T_DOUBLE;
    memset(op, 0, sizeof(*op));
    op->type = t;
    op->kind = OK_CONST;
    op->v.f = num.fvalue;
    op->loc = loc;
    if (imag) {
      op->type = type_complex(&p->tt, t);
      op->kind = OK_RVAL;
    }
    return;
  }
  // An integer: the first type that holds it, as C lists them
  u64 v = num.value;
  bool dec = num.base == 10;
  bool u = (num.suffix & LIT_SUFFIX_U) != 0;
  u32 longs = (num.suffix & LIT_SUFFIX_LL) ? 2 : (num.suffix & LIT_SUFFIX_L) ? 1 : 0;
  static const TypeId order_s[] = {T_INT, T_LONG, T_LLONG};
  TypeId t = T_ULLONG;
  for (u32 k = longs; k < 3; k++) {
    TypeId st = order_s[k];
    TypeId ut = type_unsigned_of(type_kind(&p->tt, st));
    u32 bits = type_int_bits(&p->tt, st);
    u64 smax = bits >= 64 ? (u64)INT64_MAX : ((u64)1 << (bits - 1)) - 1;
    u64 umax = bits >= 64 ? UINT64_MAX : ((u64)1 << bits) - 1;
    if (!u && v <= smax) {
      t = st;
      break;
    }
    if ((u || !dec) && v <= umax) {
      t = ut;
      break;
    }
  }
  ps_op_int(op, t, (i64)v, true, loc);
  if (imag) {
    op->type = type_complex(&p->tt, t);
    op->kind = OK_RVAL;
    op->flags = 0;
  }
}

static void ps_char(Parser *p, Operand *op) {
  u32 len;
  const u8 *sp = pp_spelling(p->pp, &p->tok, &len);
  u32 loc = p->tok.loc;
  ps_advance(p);
  LitChar ch;
  lit_char(sp, len, &p->lits, &p->scratch, &ch);
  if (ch.status.error != LIT_OK) {
    if (ch.status.error == LIT_ERR_EMPTY_CHAR) {
      ps_error(p, loc, "empty character constant");
    } else if (ch.status.error == LIT_ERR_CHAR_TOO_LONG) {
      ps_error(p, loc, "character too large for enclosing character literal type");
    } else if (ch.status.error == LIT_ERR_ESCAPE_RANGE) {
      ps_error(p, loc, "escape sequence out of range");
    } else if (ch.status.error == LIT_ERR_NO_HEX_DIGITS) {
      ps_error(p, loc, "\\x used with no following hex digits");
    } else {
      ps_error(p, loc, "invalid character constant");
    }
    ps_op_error(op, loc);
    return;
  }
  TypeId t = T_INT;
  switch (ch.encoding) {
  case LIT_ENC_WIDE:
    t = p->target->wchar_type;
    break;
  case LIT_ENC_UTF16:
    t = p->target->char16_type;
    break;
  case LIT_ENC_UTF32:
    t = p->target->char32_type;
    break;
  case LIT_ENC_UTF8:
    t = p->dialect.version >= STD_C23 ? T_UCHAR : T_INT;
    break;
  default:
    break;
  }
  ps_op_int(op, t, ch.value, true, loc);
}

static void ps_string(Parser *p, Operand *op) {
  u32 loc = p->tok.loc;
  BufReset(&p->str_parts);
  while (ps_is(p, TOK_STRING)) {
    u32 len;
    const u8 *sp = pp_spelling(p->pp, &p->tok, &len);
    BufAppend(&p->str_parts, &sp, sizeof(sp));
    ps_advance(p);
  }
  LitString ls;
  BufReset(&p->strings);
  lit_string((const u8 *const *)(void *)p->str_parts.data, (u32)(p->str_parts.len / sizeof(u8 *)),
             &p->lits, &p->strings, &ls);
  TypeId elem = T_CHAR;
  switch (ls.encoding) {
  case LIT_ENC_WIDE:
    elem = p->target->wchar_type;
    break;
  case LIT_ENC_UTF16:
    elem = p->target->char16_type;
    break;
  case LIT_ENC_UTF32:
    elem = p->target->char32_type;
    break;
  case LIT_ENC_UTF8:
    elem = p->dialect.version >= STD_C23 ? T_UCHAR : T_CHAR;
    break;
  default:
    break;
  }
  if (ls.status.error == LIT_ERR_CONCAT) {
    ps_error(p, loc, "unsupported non-standard concatenation of string literals");
  }
  memset(op, 0, sizeof(*op));
  op->type = type_array(&p->tt, elem, ls.units ? ls.units : 1, 0);
  op->kind = OK_LVAL;
  op->flags = OF_ADDR_KNOWN | OF_STRING;
  op->sym = PS_SYM_ANON;
  op->loc = loc;
  if (p->obj != NULL) {
    u64 size = type_size(&p->tt, op->type);
    if (p->strings.len < size) {
      u64 old = p->strings.len;
      BufExtend(&p->strings, size - old);
      memset(p->strings.data + old, 0, size - old);
    }
    op->sym |= ps_const_data(p, p->strings.data, size, type_align(&p->tt, elem), "l_.str");
  }
}

static void ps_identifier(Parser *p, Operand *op) {
  u32 name = p->tok.payload;
  u32 loc = p->tok.loc;
  bool maybe_cast = p->maybe_cast;
  p->maybe_cast = false;
  ps_advance(p);
  u32 d = ps_lookup(p, name);
  if (d == 0 && ps_is(p, TOK_LPAREN) && ps_foreign_builtin(p, name)) {
    // Another target's builtin: Clang declares it implicitly, in the block
    ps_error(p, loc, "use of unknown builtin '%.*s'", PS_NAME(p, name));
    Decl x = {.name = name,
              .type = type_func(&p->tt, T_INT, NULL, 0, false, false),
              .loc = loc,
              .kind = DK_FUNC,
              .flags = DF_IMPLICIT,
              .linkage = LINK_EXTERNAL,
              .depth = p->depth};
    d = ps_new_decl(p, x);
    ps_bind(p, 0, name, d);
  }
  if (d == 0) {
    d = ps_builtin_decl(p, name);
  }
  if (d == 0) {
    const PsBuiltin *lib = ps_is(p, TOK_LPAREN) ? ps_libfunc(p, name) : NULL;
    if (lib != NULL) {
      // A library function: declared with its type, at file scope
      TypeId t = ps_sig(p, lib->sig);
      char b[200];
      ps_error(p, loc, "call to undeclared library function '%.*s' with type '%s'; ISO C99 and later do not support implicit function declarations",
               PS_NAME(p, name), ps_type_str(p, t, b, sizeof(b)));
      Decl x = {.name = name,
                .type = t,
                .loc = loc,
                .kind = DK_FUNC,
                .flags = DF_IMPLICIT,
                .linkage = LINK_EXTERNAL,
                .depth = 0};
      d = ps_new_decl(p, x);
      if (p->ord[name] == 0) {
        p->ord[name] = d;
        BufAppend(&p->builtin_names, &name, sizeof(name));
      }
    } else if (ps_is(p, TOK_LPAREN)) {
      // An implicit declaration: an error in C99 and later. Clang tries a
      // typo correction for a note, which counts against its limit.
      if (p->typos < PS_TYPO_LIMIT) {
        p->typos++;
      }
      ps_error(p, loc, "call to undeclared function '%.*s'; ISO C99 and later do not support implicit function declarations",
               PS_NAME(p, name));
      TypeId t = type_func(&p->tt, T_INT, NULL, 0, false, false);
      Decl x = {.name = name,
                .type = t,
                .loc = loc,
                .kind = DK_FUNC,
                .flags = DF_IMPLICIT,
                .linkage = LINK_EXTERNAL,
                .depth = p->depth};
      d = ps_new_decl(p, x);
      ps_bind(p, 0, name, d);
      BufAppend(&p->implicits, &d, sizeof(d));
    } else {
      u32 flags = TY_VALUES | TY_KW_EXPR | TY_KW_REST | (maybe_cast ? TY_TYPES | TY_KW_TYPES : 0);
      if (ps_is(p, TOK_ASSIGN) || ps_is(p, TOK_ARROW) || ps_is(p, TOK_DOT)) {
        flags |= TY_OBJECTS;
      }
      u32 td, kw;
      if (!ps_typo(p, name, loc, flags, &td, &kw)) {
        ps_error(p, loc, "use of undeclared identifier '%.*s'", PS_NAME(p, name));
        ps_op_error(op, loc);
        return;
      }
      ps_error(p, loc, "use of undeclared identifier '%.*s'; did you mean '%s'?", PS_NAME(p, name),
               (const char *)ps_typo_name(p, td, kw));
      if (td == 0 || ps_decl(p, td)->kind == DK_TYPEDEF) {
        ps_op_error(op, loc); // Clang does not recover from these
        return;
      }
      d = td;
    }
  }
  Decl *x = ps_decl(p, d);
  memset(op, 0, sizeof(*op));
  op->loc = loc;
  op->decl = d;
  if (x->flags & DF_INVALID) {
    op->type = T_INT;
    op->kind = OK_LVAL;
    op->flags = OF_ANY;
    return;
  }
  switch (x->kind) {
  case DK_ENUM_CONST:
    ps_op_int(op, x->type, x->value, true, loc);
    op->decl = d;
    return;
  case DK_TYPEDEF:
    ps_error(p, loc, "unexpected type name '%.*s': expected expression", PS_NAME(p, name));
    ps_op_error(op, loc);
    return;
  case DK_FUNC:
    if (x->flags & DF_UNAVAILABLE) {
      ps_error(p, loc, "'%.*s' is unavailable", PS_NAME(p, name));
    }
    op->type = x->type;
    op->kind = OK_LVAL;
    op->flags = OF_ADDR_KNOWN;
    op->sym = d;
    return;
  default:
    op->type = x->type;
    op->kind = OK_LVAL;
    if (x->kind == DK_VAR && (x->depth == 0 || x->storage == SC_STATIC ||
                              x->storage == SC_EXTERN)) {
      op->flags = OF_ADDR_KNOWN;
      op->sym = d;
    } else if (p->emit && x->spare != 0) {
      op->val = ps_slot_addr(p, x->spare - 1);
    }
    if (x->storage == SC_REGISTER) {
      op->flags |= OF_REGISTER;
    }
    if (x->flags & DF_UNAVAILABLE) {
      ps_error(p, loc, "'%.*s' is unavailable", PS_NAME(p, name));
    }
    return;
  }
}

// _Generic ( expr , type : expr , ... default : expr )
static void ps_generic(Parser *p, Operand *op) {
  u32 loc = p->tok.loc;
  ps_advance(p);
  if (!ps_expect(p, TOK_LPAREN)) {
    ps_op_error(op, loc);
    return;
  }
  Operand ctl;
  bool saved = p->emit;
  p->emit = false;
  ps_assign(p, &ctl);
  bool bad = ctl.kind == OK_ERROR;
  if (!bad) {
    ps_rvalue(p, &ctl);
  }
  p->emit = saved;
  // Only the chosen association is evaluated. Whether that is the default
  // is known only at the end, so its code goes in a block of its own,
  // jumped over, and jumped to at the end if it is chosen
  u32 def_block = 0, join = 0;
  TypeId ct = TY_UNQUAL(ctl.type);
  Operand chosen, def;
  bool have = false, have_def = false;
  ps_op_error(&chosen, loc);
  ps_op_error(&def, loc);
  while (ps_accept(p, TOK_COMMA)) {
    bool is_def = false;
    TypeId t = 0;
    u32 tloc = p->tok.loc;
    if (ps_accept_kw(p, ID_DEFAULT)) {
      is_def = true;
    } else {
      t = ps_type_name(p);
    }
    ps_expect(p, TOK_COLON);
    Operand e;
    bool match = !is_def && !bad && !have && type_compatible(&p->tt, TY_UNQUAL(t), ct);
    if (is_def && saved && !have_def) {
      u32 after = ps_block(p);
      def_block = ps_block(p);
      join = ps_block(p);
      ps_jump(p, after);
      ps_place(p, def_block);
      p->emit = true;
      ps_assign(p, &e);
      if (e.kind != OK_ERROR) {
        ps_rvalue(p, &e);
        if (e.kind == OK_CONST || e.kind == OK_ADDR) {
          e.val = ps_val(p, &e);
          e.kind = OK_RVAL;
          e.flags &= (u16)~(OF_ICE | OF_NPC);
        }
      }
      ps_jump(p, join);
      ps_place(p, after);
    } else {
      p->emit = saved && match;
      ps_assign(p, &e);
    }
    p->emit = saved;
    if (is_def) {
      if (have_def) {
        ps_error(p, tloc, "duplicate default generic association");
      }
      def = e;
      have_def = true;
    } else if (!bad && !have && type_compatible(&p->tt, TY_UNQUAL(t), ct)) {
      chosen = e;
      have = true;
    }
  }
  ps_expect(p, TOK_RPAREN);
  if (join != 0 || def_block != 0) {
    if (!have) {
      ps_jump(p, def_block);
    }
    ps_place(p, join);
  }
  if (bad) {
    ps_op_error(op, loc);
  } else if (have) {
    *op = chosen;
  } else if (have_def) {
    *op = def;
  } else {
    char b[200];
    ps_error(p, ctl.loc, "controlling expression type '%s' not compatible with any generic association type",
             ps_type_str(p, ct, b, sizeof(b)));
    ps_op_error(op, loc);
  }
}

static void ps_stmt_expr(Parser *p, Operand *op);

// __builtin_offsetof ( type , designator )
static void ps_offsetof(Parser *p, Operand *op) {
  u32 loc = p->tok.loc;
  ps_advance(p);
  ps_expect(p, TOK_LPAREN);
  TypeId t = ps_type_name(p);
  ps_expect(p, TOK_COMMA);
  u64 off = 0;
  bool ok = true, known = true;
  bool first = true;
  char b[200];
  for (;;) {
    if (first || ps_is(p, TOK_DOT)) {
      if (!first) {
        ps_advance(p);
      }
      first = false;
      if (!ps_is(p, TOK_IDENT)) {
        ps_expected(p, "identifier");
        ok = false;
        break;
      }
      u32 name = p->tok.payload;
      u32 nloc = p->tok.loc;
      ps_advance(p);
      if (!type_is_record(&p->tt, t)) {
        ps_error(p, loc, "offsetof requires struct, union, or class type, '%s' invalid",
                 ps_type_str(p, t, b, sizeof(b)));
        ok = false;
        break;
      }
      if (!type_is_complete(&p->tt, t)) {
        ps_error(p, loc, "offsetof of incomplete type '%s'", ps_type_str(p, t, b, sizeof(b)));
        ok = false;
        break;
      }
      u32 foff;
      u32 fi = type_find_field(&p->tt, t, name, &foff);
      if (fi == UINT32_MAX) {
        ps_error(p, nloc, "no member named '%.*s' in '%s'", PS_NAME(p, name),
                 ps_type_str(p, t, b, sizeof(b)));
        ok = false;
        break;
      }
      const Field *f = &type_fields(&p->tt)[fi];
      if (f->flags & FF_BITFIELD) {
        ps_error(p, nloc, "cannot compute offset of bit-field '%.*s'", PS_NAME(p, name));
        ok = false;
      }
      off += foff;
      t = f->type;
    } else if (ps_is(p, TOK_LBRACKET)) {
      ps_advance(p);
      Operand idx;
      ps_expr(p, &idx);
      ps_expect(p, TOK_RBRACKET);
      if (type_kind(&p->tt, t) != TY_ARRAY) {
        ps_error(p, loc, "subscripted value is not an array");
        ok = false;
        break;
      }
      t = type_base(&p->tt, t);
      i64 v;
      if (idx.kind != OK_ERROR) {
        ps_rvalue(p, &idx);
      }
      if (ps_fold_int(p, &idx, &v)) {
        off += (u64)v * type_size(&p->tt, t);
      } else {
        known = false;
      }
    } else {
      break;
    }
  }
  if (!ok) {
    ps_skip_until(p, SKIP_RPAREN, false);
  }
  ps_expect(p, TOK_RPAREN);
  if (!ok) {
    ps_op_error(op, loc);
    return;
  }
  ps_op_int(op, p->target->size_type, (i64)off, true, loc);
  if (!known) {
    ps_op_rval(op, p->target->size_type);
  }
}

static void ps_primary(Parser *p, Operand *op) {
  u32 loc = p->tok.loc;
  switch (p->tok.kind) {
  case TOK_IDENT:
    ps_identifier(p, op);
    return;
  case TOK_NUMBER:
    ps_number(p, op);
    return;
  case TOK_CHAR:
    ps_char(p, op);
    return;
  case TOK_STRING:
    ps_string(p, op);
    return;
  case TOK_LPAREN: {
    if (ps_peek(p, 1)->kind == TOK_LBRACE) {
      ps_stmt_expr(p, op);
      return;
    }
    ps_advance(p);
    p->maybe_cast = true; // what a typo may be taken for includes types
    ps_expr(p, op);
    if (!ps_accept(p, TOK_RPAREN)) {
      if (op->kind != OK_ERROR) {
        ps_expected_after(p, "')'");
        ps_note(p, loc, "to match this '('");
      } else {
        ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI, false);
        ps_accept(p, TOK_RPAREN);
      }
      ps_op_error(op, loc);
      return;
    }
    op->flags |= OF_PAREN;
    op->loc = loc;
    return;
  }
  case PS_TOK_KW:
    switch (p->tok.aux) {
    case ID__GENERIC:
      ps_generic(p, op);
      return;
    case ID___BUILTIN_OFFSETOF:
      ps_offsetof(p, op);
      return;
    case ID___BUILTIN_VA_ARG: {
      ps_advance(p);
      ps_expect(p, TOK_LPAREN);
      Operand ap;
      ps_assign(p, &ap);
      ps_expect(p, TOK_COMMA);
      TypeId t = ps_type_name(p);
      ps_expect(p, TOK_RPAREN);
      u32 val = 0;
      if (p->emit && ap.kind == OK_LVAL) {
        val = ps_gen_va_arg(p, &ap, t);
      }
      memset(op, 0, sizeof(*op));
      op->type = t;
      op->kind = OK_RVAL;
      op->loc = loc;
      op->val = val;
      return;
    }
    case ID___BUILTIN_TYPES_COMPATIBLE_P: {
      ps_advance(p);
      ps_expect(p, TOK_LPAREN);
      TypeId a = ps_type_name(p);
      ps_expect(p, TOK_COMMA);
      TypeId b = ps_type_name(p);
      ps_expect(p, TOK_RPAREN);
      ps_op_int(op, T_INT, type_compatible(&p->tt, TY_UNQUAL(a), TY_UNQUAL(b)), true, loc);
      return;
    }
    case ID___BUILTIN_CHOOSE_EXPR: {
      ps_advance(p);
      ps_expect(p, TOK_LPAREN);
      Operand c, a, b;
      u32 cloc = p->tok.loc;
      bool saved = p->emit;
      p->emit = false;
      ps_assign(p, &c);
      p->emit = saved;
      i64 v = 0;
      bool cok = c.kind != OK_ERROR;
      if (cok) {
        ps_rvalue(p, &c);
        if (!ps_fold_int(p, &c, &v)) {
          ps_error(p, cloc, "'__builtin_choose_expr' requires a constant expression");
        }
      }
      // Only the chosen operand is evaluated
      ps_expect(p, TOK_COMMA);
      p->emit = saved && v != 0;
      ps_assign(p, &a);
      ps_expect(p, TOK_COMMA);
      p->emit = saved && v == 0;
      ps_assign(p, &b);
      p->emit = saved;
      ps_expect(p, TOK_RPAREN);
      if (!cok) {
        ps_op_error(op, loc);
        return;
      }
      *op = v ? a : b;
      return;
    }
    case ID___BUILTIN_CONVERTVECTOR: {
      ps_advance(p);
      ps_expect(p, TOK_LPAREN);
      Operand a;
      ps_assign(p, &a);
      ps_expect(p, TOK_COMMA);
      TypeId t = ps_type_name(p);
      ps_expect(p, TOK_RPAREN);
      if (p->emit) {
        ps_unsupported(p, loc, "vector conversions");
      }
      memset(op, 0, sizeof(*op));
      op->type = t;
      op->kind = OK_RVAL;
      op->loc = loc;
      return;
    }
    case ID___BUILTIN_BIT_CAST: {
      ps_advance(p);
      ps_expect(p, TOK_LPAREN);
      TypeId t = ps_type_name(p);
      ps_expect(p, TOK_COMMA);
      Operand a;
      ps_assign(p, &a);
      ps_expect(p, TOK_RPAREN);
      u32 val = 0;
      if (p->emit && a.kind != OK_ERROR) {
        // Through memory: stored as its own type, loaded as t
        ps_rvalue(p, &a);
        u32 tmp = ps_temp(p, ps_is_mem(p, a.type) || type_size(&p->tt, a.type) >
                                 type_size(&p->tt, t) ? a.type : t);
        Operand lv = {.type = a.type, .kind = OK_LVAL, .val = tmp};
        ps_store(p, &lv, ps_val(p, &a));
        val = ps_load(p, tmp, t);
      }
      memset(op, 0, sizeof(*op));
      op->type = t;
      op->kind = OK_RVAL;
      op->loc = loc;
      op->val = val;
      return;
    }
    case ID___BUILTIN_AVAILABLE: {
      ps_advance(p);
      ps_expect(p, TOK_LPAREN);
      ps_skip_until(p, SKIP_RPAREN, true);
      ps_op_rval(op, T_INT);
      op->loc = loc;
      op->val = p->emit ? ps_k(p, IR_I32, 1) : 0;
      return;
    }
    case ID___FUNC__:
    case ID___FUNCTION__:
    case ID___PRETTY_FUNCTION__: {
      ps_advance(p);
      u32 len = 1;
      const u8 *fname = (const u8 *)"";
      if (p->in_fn && p->fn_decl != 0) {
        fname = ident_name(p->idents, ps_decl(p, p->fn_decl)->name);
        len = StrLen(fname) + 1;
      }
      memset(op, 0, sizeof(*op));
      op->type = type_array(&p->tt, T_CHAR | TQ_CONST, len, 0);
      op->kind = OK_LVAL;
      op->flags = OF_ADDR_KNOWN;
      op->sym = PS_SYM_ANON;
      op->loc = loc;
      if (p->obj != NULL) {
        BufReset(&p->scratch);
        BufAppend(&p->scratch, fname, len - 1);
        BufAppend(&p->scratch, "", 1);
        op->sym |= ps_const_data(p, p->scratch.data, len, 1, "l___func__");
      }
      return;
    }
    case ID_TRUE:
    case ID_FALSE:
      ps_advance(p);
      ps_op_int(op, T_BOOL, p->prev.aux == ID_TRUE, true, loc);
      return;
    case ID_NULLPTR:
      ps_advance(p);
      memset(op, 0, sizeof(*op));
      op->type = T_NULLPTR;
      op->kind = OK_ADDR;
      op->flags = OF_NPC;
      op->loc = loc;
      return;
    default:
      break;
    }
    break;
  default:
    break;
  }
  ps_expected(p, "expression");
  ps_op_error(op, loc);
}

// --------------------------------------
// Postfix expressions

static void ps_check_incdec(Parser *p, Operand *op, bool inc, u32 loc);
static void ps_incdec(Parser *p, Operand *op, bool inc, u32 loc, bool post);

static bool ps_is_scalar_op(Parser *p, const Operand *op) {
  return (op->flags & OF_ANY) || type_is_scalar(&p->tt, op->type);
}

// The members a member access names, through anonymous members
static bool ps_member(Parser *p, Operand *op, bool arrow, u32 op_loc) {
  char b[200];
  ps_advance(p); // . or ->
  if (!ps_is(p, TOK_IDENT)) {
    ps_expected(p, "identifier");
    ps_op_error(op, op_loc);
    return false;
  }
  u32 name = p->tok.payload;
  u32 nloc = p->tok.loc;
  ps_advance(p);
  if (op->kind == OK_ERROR) {
    return false;
  }
  if (op->flags & OF_ANY) {
    ps_op_rval(op, T_INT);
    op->flags |= OF_ANY;
    return true;
  }
  TypeId base = op->type;
  bool via_ptr = false;
  if (arrow) {
    ps_rvalue(p, op);
    base = op->type;
    if (!type_is_pointer(&p->tt, base)) {
      if (type_is_record(&p->tt, base)) {
        ps_error(p, op_loc, "member reference type '%s' is not a pointer; did you mean to use '.'?",
                 ps_type_str(p, base, b, sizeof(b)));
        // Clang goes on as if it were .
      } else {
        ps_error(p, op_loc, "member reference type '%s' is not a pointer",
                 ps_type_str(p, base, b, sizeof(b)));
        ps_op_error(op, op_loc);
        return false;
      }
    } else {
      base = type_base(&p->tt, base);
      via_ptr = true;
    }
  } else if (type_is_pointer(&p->tt, base) &&
             type_is_record(&p->tt, type_base(&p->tt, base))) {
    ps_error(p, op_loc, "member reference type '%s' is a pointer; did you mean to use '->'?",
             ps_type_str(p, base, b, sizeof(b)));
    ps_rvalue(p, op);
    base = type_base(&p->tt, op->type);
    via_ptr = true;
  }
  if (!type_is_record(&p->tt, base)) {
    if (type_kind(&p->tt, base) == TY_VECTOR) {
      // An ext_vector_type swizzle such as v.x or v.xy
      ps_op_rval(op, type_base(&p->tt, base));
      return true;
    }
    ps_error(p, op_loc, "member reference base type '%s' is not a structure or union",
             ps_type_str(p, base, b, sizeof(b)));
    ps_op_error(op, op_loc);
    return false;
  }
  if (!type_is_complete(&p->tt, base)) {
    ps_error(p, op_loc, "incomplete definition of type '%s'",
             ps_type_str(p, base, b, sizeof(b)));
    ps_op_error(op, op_loc);
    return false;
  }
  u32 off;
  u32 fi = type_find_field(&p->tt, base, name, &off);
  if (fi == UINT32_MAX) {
    ps_error(p, nloc, "no member named '%.*s' in '%s'", PS_NAME(p, name),
             ps_type_str(p, TY_UNQUAL(base), b, sizeof(b)));
    ps_op_error(op, op_loc);
    return false;
  }
  const Field *f = &type_fields(&p->tt)[fi];
  if (f->flags & FF_INVALID) {
    ps_op_rval(op, T_INT);
    op->kind = OK_LVAL;
    op->flags = OF_ANY;
    return true;
  }
  u32 quals = TY_QUALS(base);
  bool known;
  if (via_ptr) {
    known = op->kind == OK_ADDR;
  } else {
    known = op->kind == OK_LVAL && (op->flags & OF_ADDR_KNOWN);
  }
  bool lval = via_ptr || op->kind == OK_LVAL;
  u16 keep = op->flags & (OF_ANY | OF_RUNTIME);
  // The member's address, or the unit a bit-field is reached through
  u32 back = 0;
  u8 unit = 0, bit = 0;
  if (f->flags & FF_BITFIELD) {
    ps_bit_unit(p, base, off, f, &back, &unit, &bit);
  }
  u32 addr = 0;
  if (p->emit && !known) {
    u32 b0 = via_ptr ? ps_val(p, op) : op->val;
    addr = ps_add_off(p, b0, (i64)off - back);
  }
  op->type = type_qualify(&p->tt, f->type, quals);
  op->kind = lval ? OK_LVAL : OK_RVAL;
  op->flags = keep;
  op->val = addr;
  if (known) {
    op->flags |= OF_ADDR_KNOWN;
    op->v.i += off - back;
  }
  if (f->flags & FF_BITFIELD) {
    op->flags |= OF_BITFIELD;
    op->bit_width = f->bit_width;
    op->bit_off = bit;
    op->bit_unit = unit;
    if (unit > 8 || (unit == 8 && bit + f->bit_width > 64)) {
      ps_unsupported(p, nloc, "this bit-field");
    }
  }
  if (!lval && p->emit) {
    // A member of a struct that is a value: read it from the struct's memory
    Operand m = *op;
    m.kind = OK_LVAL;
    if (m.flags & OF_BITFIELD) {
      op->val = ps_load_bits(p, addr, &m);
    } else {
      op->val = ps_load(p, addr, m.type);
    }
  }
  if (!lval) {
    op->flags |= OF_RUNTIME;
  }
  op->decl = 0;
  return true;
}

static void ps_call(Parser *p, Operand *op) {
  u32 lp = p->tok.loc;
  ps_advance(p); // (
  Operand fn = *op;
  bool bad = fn.kind == OK_ERROR;
  TypeId ft = 0;
  u32 builtin = 0;
  char b[200];
  if (!bad) {
    if (fn.decl != 0 && ps_decl(p, fn.decl)->kind == DK_FUNC) {
      builtin = ps_decl(p, fn.decl)->builtin;
    }
    if (fn.flags & OF_ANY) {
      ft = 0;
    } else {
      ps_rvalue(p, &fn);
      if (type_is_pointer(&p->tt, fn.type) &&
          type_kind(&p->tt, type_base(&p->tt, fn.type)) == TY_FUNC) {
        ft = type_base(&p->tt, fn.type);
      } else {
        ps_error(p, lp, "called object type '%s' is not a function or function pointer",
                 ps_type_str(p, fn.type, b, sizeof(b)));
        bad = true;
      }
    }
  }
  const Type *fr = ft ? type_rec(&p->tt, ft) : NULL;
  bool proto = fr && (fr->flags & TF_PROTO);
  bool variadic = fr && (fr->flags & TF_VARIADIC);
  const u32 *params = NULL;
  u32 nparams = 0;
  if (fr) {
    const u32 *pp = (const u32 *)(void *)p->tt.params.data + fr->extra;
    nparams = pp[0];
    params = pp + 1;
  }
  bool generic = builtin == UINT32_MAX ||
                 (builtin != 0 && PS_BUILTINS[builtin - 1].sig == NULL);
  if (builtin != 0 && builtin != UINT32_MAX && PS_BUILTINS[builtin - 1].kind == BI_VA_START) {
    generic = true;
  }
  // The arguments, kept in call_args as pairs: before lvalue conversion,
  // which some builtins need, and after
  u64 args_start = p->call_args.len;
  u32 n = 0;
  u32 extra_loc = 0;
  bool any_error = false;
  // Some builtins never evaluate their arguments
  bool saved_emit = p->emit;
  if (builtin != 0 && builtin != UINT32_MAX) {
    const char *bn = PS_BUILTINS[builtin - 1].name;
    if (PS_BUILTINS[builtin - 1].kind == BI_CONSTANT_P || ps_str_is(bn, "__builtin_object_size") ||
        ps_str_is(bn, "__builtin_dynamic_object_size")) {
      p->emit = false;
    }
  }
  if (!ps_is(p, TOK_RPAREN)) {
    for (;;) {
      Operand a;
      u32 aloc = p->tok.loc;
      ps_assign(p, &a);
      Operand pre = a;
      if (a.kind == OK_ERROR) {
        any_error = true;
        if (!ps_is(p, TOK_COMMA) && !ps_is(p, TOK_RPAREN)) {
          // Clang skips the rest of the call without another error
          ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI, false);
          ps_accept(p, TOK_RPAREN);
          ps_op_error(op, op->loc);
          p->call_args.len = args_start;
          p->emit = saved_emit;
          return;
        }
      } else {
        ps_rvalue(p, &a);
        a.loc = aloc;
        if (!bad && !generic && proto && n < nparams) {
          ps_convert(p, &a, params[n], CV_ARG);
        } else if (!bad && proto && !variadic && !generic && n == nparams && !extra_loc) {
          extra_loc = aloc;
        }
      }
      BufAppend(&p->call_args, &pre, sizeof(pre));
      BufAppend(&p->call_args, &a, sizeof(a));
      n++;
      if (!ps_accept(p, TOK_COMMA)) {
        break;
      }
    }
  }
  p->emit = saved_emit;
  const Operand *pairs = (const Operand *)(void *)(p->call_args.data + args_start);
  Operand args[16];
  for (u32 i = 0; i < n && i < 16; i++) {
    args[i] = pairs[2 * i + 1];
  }
  u32 rp = p->tok.loc;
  if (!ps_accept(p, TOK_RPAREN)) {
    ps_expected_after(p, "')'");
    ps_note(p, lp, "to match this '('");
    ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI | SKIP_RBRACE, false);
    ps_accept(p, TOK_RPAREN);
    ps_op_error(op, op->loc);
    p->call_args.len = args_start;
    return;
  }
  if (bad || any_error) {
    ps_op_error(op, op->loc);
    p->call_args.len = args_start;
    return;
  }
  if (!generic && proto) {
    if (n < nparams) {
      ps_error(p, rp, "too few arguments to function call, expected %s%u, have %u",
               variadic ? "at least " : "", nparams, n);
    } else if (extra_loc) {
      ps_error(p, extra_loc, "too many arguments to function call, expected %u, have %u",
               nparams, n);
    }
  }
  u32 loc = op->loc;
  u32 val = 0;
  if (p->emit && fr != NULL) {
    if (builtin != 0) {
      val = ps_gen_builtin(p, &fn, builtin, pairs, n, lp);
    } else if (ps_is_neon(p, &fn)) {
      u64 at = p->call_args.len;
      for (u32 i = 0; i < n; i++) {
        BufAppend(&p->call_args, &pairs[2 * i + 1], sizeof(Operand));
      }
      val = ps_gen_neon(p, &fn, ft, (const Operand *)(void *)(p->call_args.data + at), n, lp);
    } else {
      // The arguments again, in a buffer the call's own does not overwrite
      u64 at = p->call_args.len;
      for (u32 i = 0; i < n; i++) {
        BufAppend(&p->call_args, &pairs[2 * i + 1], sizeof(Operand));
      }
      const Operand *as = (const Operand *)(void *)(p->call_args.data + at);
      val = ps_gen_call(p, ps_val(p, &fn), ft, as, n);
    }
  }
  p->call_args.len = args_start;
  memset(op, 0, sizeof(*op));
  op->loc = loc;
  op->kind = OK_RVAL;
  op->flags = OF_RUNTIME;
  op->val = val;
  if (fr == NULL) {
    op->type = T_INT;
    op->flags |= OF_ANY;
    if (p->emit) {
      ps_unsupported(p, loc, "this call");
    }
    return;
  }
  op->type = TY_UNQUAL(fr->base);
  if (builtin != 0) {
    // Builtin calls fold in Clang where it matters: initializers of
    // statics and constant expressions. Code being made needs the type.
    op->flags = p->emit ? OF_RUNTIME : OF_ANY;
    if (builtin == UINT32_MAX) {
      const Decl *d = ps_decl(p, fn.decl);
      const u8 *nm = ident_name(p->idents, d->name);
      op->type = ps_generic_result(p, nm, StrLen(nm), args, n < 16 ? n : 16);
    } else if (PS_BUILTINS[builtin - 1].kind == BI_CONSTANT_P) {
      // Always a constant: whether the argument folds
      bool c = n > 0 && (args[0].kind == OK_CONST ||
                         (args[0].kind == OK_ADDR &&
                          (args[0].sym == 0 || (args[0].sym & PS_SYM_ANON))));
      ps_op_int(op, T_INT, c, true, loc);
    } else if (PS_BUILTINS[builtin - 1].sig != NULL) {
      const char *nm = PS_BUILTINS[builtin - 1].name;
      // Folding the few whose values constant expressions use
      if (n == 1 && args[0].kind == OK_CONST && type_is_integer(&p->tt, args[0].type)) {
        u64 x = args[0].v.u;
        i64 r = 0;
        bool folded = true;
        if (strcmp(nm, "__builtin_bswap16") == 0) {
          r = (i64)(((x & 0xFF) << 8) | ((x >> 8) & 0xFF));
        } else if (strcmp(nm, "__builtin_bswap32") == 0) {
          r = (i64)__builtin_bswap32((u32)x);
        } else if (strcmp(nm, "__builtin_bswap64") == 0) {
          r = (i64)__builtin_bswap64(x);
        } else if (strcmp(nm, "__builtin_popcount") == 0 || strcmp(nm, "__builtin_popcountl") == 0 ||
                   strcmp(nm, "__builtin_popcountll") == 0) {
          r = __builtin_popcountll(x);
        } else if (strcmp(nm, "__builtin_expect") == 0) {
          r = (i64)x;
        } else {
          folded = false;
        }
        if (folded) {
          ps_op_int(op, op->type, ps_wrap(p, op->type, (u64)r), true, loc);
        }
      } else if (n == 2 && strcmp(nm, "__builtin_expect") == 0 && args[0].kind == OK_CONST) {
        ps_op_int(op, T_LONG, args[0].v.i, (args[0].flags & OF_ICE) != 0, loc);
      }
    }
  }
}

static void ps_postfix_ops(Parser *p, Operand *op) {
  char b[200];
  for (;;) {
    u32 loc = p->tok.loc;
    switch (p->tok.kind) {
    case TOK_LBRACKET: {
      ps_advance(p);
      Operand idx;
      ps_expr(p, &idx);
      if (!ps_accept(p, TOK_RBRACKET)) {
        ps_expected_after(p, "']'");
        ps_note(p, loc, "to match this '['");
        ps_op_error(op, op->loc);
        ps_skip_until(p, SKIP_RBRACKET | SKIP_SEMI | SKIP_RBRACE, false);
        ps_accept(p, TOK_RBRACKET);
        continue;
      }
      if (op->kind == OK_ERROR || idx.kind == OK_ERROR) {
        ps_op_error(op, op->loc);
        continue;
      }
      if (op->flags & OF_ANY) {
        ps_op_rval(op, T_INT);
        op->kind = OK_LVAL;
        op->flags = OF_ANY;
        continue;
      }
      // A vector element
      if (type_kind(&p->tt, op->type) == TY_VECTOR) {
        u32 start = op->loc;
        bool lv = op->kind == OK_LVAL;
        op->type = type_base(&p->tt, op->type);
        op->kind = lv ? OK_LVAL : OK_RVAL;
        op->flags = OF_RUNTIME;
        op->loc = start;
        continue;
      }
      ps_rvalue(p, op);
      ps_rvalue(p, &idx);
      Operand *ptr = op, *ix = &idx;
      if (!type_is_pointer(&p->tt, op->type) && type_is_pointer(&p->tt, idx.type)) {
        ptr = &idx;
        ix = op;
      }
      if (!type_is_pointer(&p->tt, ptr->type)) {
        ps_error(p, op->loc, "subscripted value is not an array, pointer, or vector");
        ps_op_error(op, op->loc);
        continue;
      }
      if (!type_is_integer(&p->tt, ix->type) && !(ix->flags & OF_ANY)) {
        ps_error(p, ix->loc, "array subscript is not an integer");
        ps_op_error(op, op->loc);
        continue;
      }
      TypeId elem = type_base(&p->tt, ptr->type);
      if (type_kind(&p->tt, elem) == TY_FUNC) {
        ps_error(p, op->loc, "subscript of pointer to function type '%s'",
                 ps_type_str(p, elem, b, sizeof(b)));
        ps_op_error(op, op->loc);
        continue;
      }
      if (!type_is_complete(&p->tt, elem) && !type_is_void(elem)) {
        ps_error(p, op->loc, "subscript of pointer to incomplete type '%s'",
                 ps_type_str(p, elem, b, sizeof(b)));
        ps_op_error(op, op->loc);
        continue;
      }
      u32 start = op->loc;
      bool known = ptr->kind == OK_ADDR && ix->kind == OK_CONST;
      i64 off = known ? ptr->v.i + ix->v.i * (i64)type_size(&p->tt, elem) : 0;
      u32 sym = ptr->sym;
      u16 rt = (ptr->flags | ix->flags) & OF_RUNTIME;
      u32 addr = 0;
      if (p->emit && !known) {
        addr = ps_gen_binary(p, TOK_PLUS, ptr, ix, ptr->type, loc);
      }
      memset(op, 0, sizeof(*op));
      op->val = addr;
      op->type = elem;
      op->kind = OK_LVAL;
      op->loc = start;
      op->flags = rt;
      if (known) {
        op->flags |= OF_ADDR_KNOWN;
        op->sym = sym;
        op->v.i = off;
      }
      continue;
    }
    case TOK_LPAREN:
      ps_call(p, op);
      continue;
    case TOK_DOT:
    case TOK_ARROW:
      ps_member(p, op, p->tok.kind == TOK_ARROW, loc);
      continue;
    case TOK_INC:
    case TOK_DEC: {
      bool inc = p->tok.kind == TOK_INC;
      ps_advance(p);
      if (op->kind == OK_ERROR) {
        continue;
      }
      ps_incdec(p, op, inc, loc, true);
      continue;
    }
    default:
      return;
    }
  }
}

// --------------------------------------
// Assignability

// Whether a record type has a const member, at any depth
static bool ps_has_const_member(Parser *p, TypeId t, u32 *name) {
  if (!type_is_record(&p->tt, t) || !type_is_complete(&p->tt, t)) {
    return false;
  }
  const TagInfo *info = type_tag(&p->tt, t);
  for (u32 k = 0; k < info->field_count; k++) {
    const Field *f = &type_fields(&p->tt)[info->field_start + k];
    if (TY_QUALS(f->type) & TQ_CONST) {
      *name = f->name;
      return true;
    }
    TypeId ft = f->type;
    while (type_kind(&p->tt, ft) == TY_ARRAY) {
      ft = type_base(&p->tt, ft);
      if (TY_QUALS(ft) & TQ_CONST) {
        *name = f->name;
        return true;
      }
    }
    if (ps_has_const_member(p, ft, name)) {
      return true;
    }
  }
  return false;
}

// Checks that op can be assigned to; what is the verb's subject in messages
static bool ps_check_modifiable(Parser *p, const Operand *op, u32 loc) {
  char b[200];
  if (op->kind == OK_ERROR) {
    return false;
  }
  if (op->flags & OF_ANY) {
    return true;
  }
  if (op->kind != OK_LVAL) {
    ps_error(p, loc, "expression is not assignable");
    return false;
  }
  TypeId t = op->type;
  u8 k = type_kind(&p->tt, t);
  if (k == TY_ARRAY) {
    ps_error(p, loc, "array type '%s' is not assignable", ps_type_str(p, t, b, sizeof(b)));
    return false;
  }
  if (k == TY_FUNC) {
    ps_error(p, loc, "non-object type '%s' is not assignable", ps_type_str(p, t, b, sizeof(b)));
    return false;
  }
  if (TY_QUALS(t) & TQ_CONST) {
    if (op->decl != 0) {
      const Decl *d = ps_decl(p, op->decl);
      ps_error(p, loc, "cannot assign to variable '%.*s' with const-qualified type '%s'",
               PS_NAME(p, d->name), ps_type_str(p, t, b, sizeof(b)));
    } else {
      ps_error(p, loc, "read-only variable is not assignable");
    }
    return false;
  }
  u32 member;
  if (ps_has_const_member(p, t, &member)) {
    ps_error(p, loc, "cannot assign to lvalue with const-qualified data member '%.*s'",
             PS_NAME(p, member));
    return false;
  }
  if (!type_is_complete(&p->tt, t)) {
    ps_error(p, loc, "incomplete type '%s' is not assignable", ps_type_str(p, t, b, sizeof(b)));
    return false;
  }
  return true;
}

static void ps_check_incdec(Parser *p, Operand *op, bool inc, u32 loc) {
  (void)loc;
  char b[200];
  if (op->kind == OK_ERROR) {
    return;
  }
  if (op->flags & OF_ANY) {
    ps_op_rval(op, T_INT);
    op->flags |= OF_ANY;
    return;
  }
  TypeId t = TY_UNQUAL(op->type);
  bool ok_type = type_is_arith(&p->tt, t) || type_is_pointer(&p->tt, t);
  if (!ok_type && op->kind == OK_LVAL && type_kind(&p->tt, t) != TY_ARRAY) {
    ps_error(p, op->loc, "cannot %s value of type '%s'", inc ? "increment" : "decrement",
             ps_type_str(p, op->type, b, sizeof(b)));
    ps_op_error(op, op->loc);
    return;
  }
  if (!ps_check_modifiable(p, op, op->loc)) {
    ps_op_error(op, op->loc);
    return;
  }
  if (type_is_pointer(&p->tt, t)) {
    TypeId e = type_base(&p->tt, t);
    if (!type_is_complete(&p->tt, e) && !type_is_void(e) &&
        type_kind(&p->tt, e) != TY_FUNC) {
      ps_error(p, op->loc, "arithmetic on a pointer to an incomplete type '%s'",
               ps_type_str(p, e, b, sizeof(b)));
    }
  }
  ps_op_rval(op, t);
  op->flags |= OF_RUNTIME;
}

// ++ and --, before the operand or after it
static void ps_incdec(Parser *p, Operand *op, bool inc, u32 loc, bool post) {
  Operand lv = *op;
  ps_check_incdec(p, op, inc, loc);
  if (!p->emit || op->kind != OK_RVAL || lv.kind != OK_LVAL) {
    return;
  }
  TypeId t = ps_strip(p, lv.type);
  u8 ty = ps_irty(p, t);
  if (type_kind(&p->tt, TY_UNQUAL(lv.type)) == TY_ATOMIC && !ps_is_float_ir(ty)) {
    // An atomic read-modify-write
    u32 addr = ps_addr(p, &lv);
    u64 step = type_is_pointer(&p->tt, t) ? ps_elem_size(p, t) : 1;
    u32 one = ps_k(p, ty, step);
    u32 old = ps_e(p, IR_ATOMIC, ty, (u8)(ps_lg(type_size(&p->tt, t)) | ((inc ? IA_ADD : IA_SUB) << 4)), addr, one);
    op->val = post ? old : ps_e(p, inc ? IR_ADD : IR_SUB, ty, 0, old, ps_k(p, ty, step));
    return;
  }
  Operand cur = lv;
  if (lv.flags & OF_ADDR_KNOWN) {
    // One address for the load and the store
    cur.flags &= (u16)~OF_ADDR_KNOWN;
    cur.val = ps_addr(p, &lv);
  }
  u32 old = cur.flags & OF_BITFIELD ? ps_load_bits(p, cur.val, &cur) : ps_load(p, cur.val, cur.type);
  u32 nv;
  if (ps_is_i128(p, t)) {
    // The old value is the object itself: a copy of it, for x++
    u32 copy = ps_temp(p, t);
    ps_copy(p, copy, old, 16);
    old = copy;
    nv = ps_i128_binary(p, inc ? TOK_PLUS : TOK_MINUS, old, ps_i128_const(p, 1), false);
  } else if (ps_is_float_ir(ty)) {
    u32 one = ty == IR_F64 ? ps_k_f64(p, 1.0) : ps_k(p, IR_F32, 0x3F800000u);
    nv = ps_e(p, inc ? IR_FADD : IR_FSUB, ty, 0, old, one);
  } else {
    u64 step = type_is_pointer(&p->tt, t) ? ps_elem_size(p, t) : 1;
    TypeId pt = type_is_pointer(&p->tt, t) ? t : type_promote(&p->tt, t);
    u8 pty = ps_irty(p, pt);
    u32 x = ps_cvt(p, old, t, pt);
    nv = ps_e(p, inc ? IR_ADD : IR_SUB, pty, 0, x, ps_k(p, pty, step));
    nv = ps_cvt(p, nv, pt, t);
  }
  u32 stored = ps_store(p, &cur, nv);
  op->val = post ? old : stored;
}

// --------------------------------------
// Unary expressions

static u64 ps_sizeof_type(Parser *p, TypeId t, u32 loc, const char *what, bool *ok) {
  char b[200];
  *ok = true;
  u8 k = type_kind(&p->tt, t);
  if (k == TY_FUNC || type_is_void(t)) {
    return 1; // a GNU extension
  }
  if (!type_is_complete(&p->tt, t)) {
    if (k == TY_ARRAY && (type_rec(&p->tt, t)->flags & TF_VLA)) {
      *ok = false; // known only at run time
      return 0;
    }
    ps_error(p, loc, "invalid application of '%s' to an incomplete type '%s'", what,
             ps_type_str(p, t, b, sizeof(b)));
    *ok = false;
    return 0;
  }
  if (k == TY_ARRAY && (type_rec(&p->tt, t)->flags & TF_VLA)) {
    *ok = false;
    return 0;
  }
  return type_size(&p->tt, t);
}

static bool ps_type_has_vla(Parser *p, TypeId t) {
  while (type_kind(&p->tt, t) == TY_ARRAY) {
    if (type_rec(&p->tt, t)->flags & TF_VLA) {
      return true;
    }
    t = type_base(&p->tt, t);
  }
  return false;
}

static void ps_compound_literal(Parser *p, Operand *op, TypeId t, u32 loc);

// Whether the token after the current one starts a type name
static bool ps_next_starts_type_name(Parser *p) {
  const PPToken *n = ps_peek(p, 1);
  PPToken save = p->tok;
  p->tok = *n;
  bool r = ps_starts_type_name(p);
  p->tok = save;
  return r;
}

static void ps_sizeof_inner(Parser *p, Operand *op, bool align);

// sizeof, _Alignof and __alignof__: their operand is not evaluated
static void ps_sizeof(Parser *p, Operand *op, bool align) {
  bool saved = p->emit;
  p->emit = false;
  ps_sizeof_inner(p, op, align);
  p->emit = saved;
  if (op->kind == OK_RVAL && saved) {
    if (op->flags & OF_ANY) {
      op->val = ps_k(p, IR_I64, op->v.u);
    } else {
      ps_unsupported(p, op->loc, "sizeof of a variable-length array");
    }
  }
}

static void ps_sizeof_inner(Parser *p, Operand *op, bool align) {
  u32 loc = p->tok.loc;
  const char *what = align ? (p->tok.aux == ID__ALIGNOF ? "_Alignof" : "__alignof") : "sizeof";
  ps_advance(p);
  TypeId t;
  bool vla = false;
  bool bitfield = false;
  if (ps_is(p, TOK_LPAREN) && ps_next_starts_type_name(p)) {
    u32 lp = p->tok.loc;
    ps_advance(p);
    t = ps_type_name(p);
    if (!ps_accept(p, TOK_RPAREN)) {
      ps_expected_after(p, "')'");
      ps_note(p, lp, "to match this '('");
      ps_op_error(op, loc);
      return;
    }
    if (ps_is(p, TOK_LBRACE)) {
      // sizeof (T){...}: a compound literal
      Operand cl;
      ps_compound_literal(p, &cl, t, lp);
      ps_postfix_ops(p, &cl);
      if (cl.kind == OK_ERROR) {
        ps_op_error(op, loc);
        return;
      }
      t = cl.type;
    }
    vla = ps_type_has_vla(p, t);
  } else {
    Operand e;
    ps_unary(p, &e);
    if (e.kind == OK_ERROR) {
      ps_op_error(op, loc);
      return;
    }
    if (e.flags & OF_ANY) {
      ps_op_int(op, p->target->size_type, 1, true, loc);
      op->kind = OK_RVAL;
      op->flags = OF_ANY;
      return;
    }
    t = e.type;
    bitfield = (e.flags & OF_BITFIELD) != 0;
    vla = ps_type_has_vla(p, t);
  }
  if (bitfield) {
    ps_error(p, loc, "invalid application of '%s' to bit-field", what);
    ps_op_error(op, loc);
    return;
  }
  if (vla) {
    ps_op_rval(op, p->target->size_type);
    op->flags = OF_RUNTIME;
    op->loc = loc;
    return;
  }
  bool ok;
  u64 v;
  if (align) {
    TypeId at = t;
    while (type_kind(&p->tt, at) == TY_ARRAY) {
      at = type_base(&p->tt, at);
    }
    if (!type_is_complete(&p->tt, at) && !type_is_void(at) &&
        type_kind(&p->tt, at) != TY_FUNC) {
      char b[200];
      ps_error(p, loc, "invalid application of '%s' to an incomplete type '%s'", what,
               ps_type_str(p, at, b, sizeof(b)));
      ps_op_error(op, loc);
      return;
    }
    v = type_is_void(at) || type_kind(&p->tt, at) == TY_FUNC ? 1 : type_align(&p->tt, at);
    ok = true;
  } else {
    v = ps_sizeof_type(p, t, loc, what, &ok);
  }
  if (!ok) {
    ps_op_error(op, loc);
    return;
  }
  ps_op_int(op, p->target->size_type, (i64)v, true, loc);
}

static void ps_unary(Parser *p, Operand *op) {
  u32 loc = p->tok.loc;
  char b[200];
  if (!ps_is(p, TOK_IDENT)) {
    p->maybe_cast = false;
  }
  switch (p->tok.kind) {
  case TOK_INC:
  case TOK_DEC: {
    bool inc = p->tok.kind == TOK_INC;
    ps_advance(p);
    ps_unary(p, op);
    ps_incdec(p, op, inc, loc, false);
    op->loc = loc;
    return;
  }
  case TOK_AMP: {
    ps_advance(p);
    ps_cast(p, op);
    if (op->kind == OK_ERROR) {
      op->loc = loc;
      return;
    }
    if (op->flags & OF_ANY) {
      ps_op_rval(op, type_pointer(&p->tt, T_VOID));
      op->flags |= OF_ANY;
      op->loc = loc;
      return;
    }
    if (op->kind != OK_LVAL) {
      ps_error(p, loc, "cannot take the address of an rvalue of type '%s'",
               ps_type_str(p, op->type, b, sizeof(b)));
      ps_op_error(op, loc);
      return;
    }
    if (op->flags & OF_BITFIELD) {
      ps_error(p, loc, "address of bit-field requested");
      ps_op_error(op, loc);
      return;
    }
    if (op->flags & OF_REGISTER) {
      ps_error(p, loc, "address of register variable requested");
      ps_op_error(op, loc);
      return;
    }
    TypeId pt = type_pointer(&p->tt, op->type);
    bool known = (op->flags & OF_ADDR_KNOWN) != 0;
    op->type = pt;
    op->kind = known ? OK_ADDR : OK_RVAL;
    op->flags = known ? 0 : OF_RUNTIME;
    op->loc = loc;
    op->decl = 0;
    return;
  }
  case TOK_STAR: {
    ps_advance(p);
    ps_cast(p, op);
    if (op->kind == OK_ERROR) {
      op->loc = loc;
      return;
    }
    if (op->flags & OF_ANY) {
      op->kind = OK_LVAL;
      op->loc = loc;
      return;
    }
    ps_rvalue(p, op);
    if (!type_is_pointer(&p->tt, op->type)) {
      ps_error(p, loc, "indirection requires pointer operand ('%s' invalid)",
               ps_type_str(p, op->type, b, sizeof(b)));
      ps_op_error(op, loc);
      return;
    }
    TypeId t = type_base(&p->tt, op->type);
    bool known = op->kind == OK_ADDR;
    u16 rt = op->flags & OF_RUNTIME;
    op->type = t;
    op->kind = OK_LVAL;
    op->flags = rt | (known ? OF_ADDR_KNOWN : 0);
    op->loc = loc;
    op->decl = 0;
    if (type_kind(&p->tt, t) == TY_FUNC) {
      op->flags |= known ? OF_ADDR_KNOWN : 0;
    }
    return;
  }
  case TOK_PLUS:
  case TOK_MINUS:
  case TOK_TILDE:
  case TOK_BANG: {
    u8 k = p->tok.kind;
    ps_advance(p);
    ps_cast(p, op);
    if (op->kind == OK_ERROR) {
      op->loc = loc;
      return;
    }
    if (op->flags & OF_ANY) {
      u32 v = 0;
      if (p->emit) {
        ps_rvalue(p, op);
        u8 ty = ps_irty(p, op->type);
        if (k == TOK_BANG) {
          v = ps_e(p, IR_XOR, IR_I32, 0, ps_truth_val(p, op), ps_k(p, IR_I32, 1));
        } else if (ty == IR_VOID) {
          v = 0;
        } else {
          TypeId pt = ps_is_float_ir(ty) ? op->type : type_promote(&p->tt, op->type);
          v = ps_cvt(p, ps_val(p, op), op->type, pt);
          ty = ps_irty(p, pt);
          if (k == TOK_MINUS) {
            v = ps_e(p, ps_is_float_ir(ty) ? IR_FNEG : IR_NEG, ty, 0, v, 0);
          } else if (k == TOK_TILDE) {
            v = ps_e(p, IR_NOT, ty, 0, v, 0);
          }
          ps_op_rval(op, pt);
          op->flags |= OF_ANY;
          op->loc = loc;
          op->val = v;
          return;
        }
      }
      ps_op_rval(op, T_INT);
      op->flags |= OF_ANY;
      op->loc = loc;
      op->val = v;
      return;
    }
    ps_rvalue(p, op);
    Operand src = *op;
    TypeId t = op->type;
    bool ok;
    if (k == TOK_BANG) {
      ok = type_is_scalar(&p->tt, t);
    } else if (k == TOK_TILDE) {
      ok = type_is_integer(&p->tt, t) || type_kind(&p->tt, t) == TY_COMPLEX ||
           (type_kind(&p->tt, t) == TY_VECTOR);
    } else {
      ok = type_is_arith(&p->tt, t) || type_kind(&p->tt, t) == TY_VECTOR;
    }
    if (!ok) {
      ps_error(p, loc, "invalid argument type '%s' to unary expression",
               ps_type_str(p, t, b, sizeof(b)));
      ps_op_error(op, loc);
      return;
    }
    if (k == TOK_BANG) {
      if (op->kind == OK_CONST) {
        bool z = ps_is_float_type(p, t) ? op->v.f == 0
                 : ps_is_i128(p, t)      ? ps_const128(op) == 0
                                         : op->v.i == 0;
        ps_op_int(op, T_INT, z, (op->flags & OF_ICE) != 0, loc);
      } else if (op->kind == OK_ADDR && op->sym != 0) {
        ps_op_int(op, T_INT, 0, false, loc);
      } else if (op->kind == OK_ADDR) {
        ps_op_int(op, T_INT, op->v.i == 0, false, loc);
      } else {
        ps_op_rval(op, T_INT);
        if (p->emit) {
          u32 tv = ps_truth_val(p, &src);
          op->val = ps_e(p, IR_XOR, IR_I32, 0, tv, ps_k(p, IR_I32, 1));
        }
      }
      op->loc = loc;
      return;
    }
    if (type_is_integer(&p->tt, t)) {
      TypeId pt = type_promote(&p->tt, t);
      if (op->kind == OK_CONST) {
        ps_const_convert(p, op, pt);
        if (op->kind != OK_CONST) {
          // Left to run time
        } else if (ps_is_i128(p, pt) && (k == TOK_MINUS || k == TOK_TILDE)) {
          u128 c = ps_const128(op);
          ps_set128(op, k == TOK_MINUS ? (u128)0 - c : ~c);
        } else if (k == TOK_MINUS) {
          op->v.i = ps_wrap(p, pt, (u64)0 - op->v.u);
        } else if (k == TOK_TILDE) {
          op->v.i = ps_wrap(p, pt, ~op->v.u);
        }
      } else {
        ps_op_rval(op, pt);
      }
    } else if (ps_is_float_type(p, t) && op->kind == OK_CONST) {
      if (k == TOK_MINUS) {
        op->v.f = -op->v.f;
      }
    } else if (op->kind != OK_RVAL) {
      ps_op_rval(op, t);
    }
    if (p->emit && op->kind == OK_RVAL) {
      u8 ty = ps_irty(p, op->type);
      u32 v = ps_cvt(p, ps_val(p, &src), src.type, op->type);
      if (ps_is_i128(p, op->type)) {
        v = ps_i128_unary(p, k, v);
      } else if (ty == IR_VOID) {
        ps_unsupported(p, loc, "complex and vector arithmetic");
      } else if (k == TOK_MINUS) {
        v = ps_e(p, ps_is_float_ir(ty) ? IR_FNEG : IR_NEG, ty, 0, v, 0);
      } else if (k == TOK_TILDE) {
        v = ps_e(p, IR_NOT, ty, 0, v, 0);
      }
      op->val = v;
    }
    op->loc = loc;
    return;
  }
  case TOK_CARET: {
    // ^ ... { }: a block literal
    ps_advance(p);
    TypeId ret = T_VOID;
    u32 pstart = 0, pcount = 0;
    if (!ps_is(p, TOK_LBRACE)) {
      DeclSpec ds;
      TypeId base = T_INT;
      if (ps_starts_specs(p) && ps_decl_specs(p, &ds, DS_TYPE)) {
        base = ds.type;
      }
      Declarator d;
      ps_declarator(p, &d, D_ABSTRACT, base);
      if (d.is_fn) {
        pstart = d.pstart;
        pcount = d.pcount;
        ret = type_base(&p->tt, d.type);
      }
    }
    if (!ps_is(p, TOK_LBRACE)) {
      ps_expected(p, "'{'");
      ps_op_error(op, loc);
      return;
    }
    bool saved_block = p->in_block;
    bool saved_in = p->in_fn;
    bool saved_emit = p->emit, saved_gen = p->gen_fn;
    if (p->emit) {
      ps_unsupported(p, loc, "blocks");
    }
    p->emit = p->gen_fn = false;
    u32 saved_loops = p->loops, saved_breaks = p->breaks;
    u64 saved_switches = p->switches.len;
    p->in_block = true;
    p->in_fn = true;
    p->loops = p->breaks = 0;
    ps_scope_push(p, 0);
    for (u32 k = 0; k < pcount; k++) {
      u32 di = ps_param_pairs(p)[pstart + 2 * k + 1];
      Decl *x = ps_decl(p, di);
      if (x->name != 0) {
        x->depth = p->depth;
        ps_bind(p, 0, x->name, di);
      }
    }
    u32 saved_depth = p->stmt_expr_depth;
    p->stmt_expr_depth = 0;
    ps_compound_stmt(p, false);
    p->stmt_expr_depth = saved_depth;
    ps_scope_pop(p);
    p->in_block = saved_block;
    p->in_fn = saved_in;
    p->emit = saved_emit;
    p->gen_fn = saved_gen;
    p->loops = saved_loops;
    p->breaks = saved_breaks;
    p->switches.len = saved_switches;
    memset(op, 0, sizeof(*op));
    op->type = type_pointer(&p->tt, type_func(&p->tt, ret, NULL, 0, false, false));
    op->kind = OK_RVAL;
    op->flags = OF_ANY;
    op->loc = loc;
    ps_postfix_ops(p, op);
    return;
  }
  case TOK_ANDAND: {
    // &&label: the GNU address of a label
    ps_advance(p);
    if (!ps_is(p, TOK_IDENT)) {
      ps_expected(p, "identifier");
      ps_op_error(op, loc);
      return;
    }
    if (p->fn_decl == 0) {
      // Clang leaves the name unconsumed, so what holds it gives up too
      ps_error(p, p->tok.loc, "use of address-of-label extension outside of a function body");
      ps_op_error(op, loc);
      return;
    }
    u32 name = p->tok.payload;
    Label *l = &p->labels[name];
    if (!l->defined && !l->used) {
      l->loc = p->tok.loc;
      BufAppend(&p->label_ids, &name, sizeof(name));
    }
    l->used = true;
    ps_advance(p);
    memset(op, 0, sizeof(*op));
    op->type = type_pointer(&p->tt, T_VOID);
    op->kind = OK_ADDR;
    op->sym = PS_SYM_ANON | ps_label_sym(p, name);
    op->loc = loc;
    return;
  }
  case PS_TOK_KW:
    switch (p->tok.aux) {
    case ID_SIZEOF:
      ps_sizeof(p, op, false);
      ps_postfix_ops(p, op);
      return;
    case ID__ALIGNOF:
    case ID___ALIGNOF__:
      ps_sizeof(p, op, true);
      return;
    case ID___EXTENSION__:
      ps_advance(p);
      ps_cast(p, op);
      return;
    case ID___REAL__:
    case ID___IMAG__: {
      ps_advance(p);
      ps_cast(p, op);
      if (op->kind == OK_ERROR || (op->flags & OF_ANY)) {
        return;
      }
      TypeId t = TY_UNQUAL(op->type);
      if (type_kind(&p->tt, t) == TY_COMPLEX) {
        bool lv = op->kind == OK_LVAL;
        op->type = type_base(&p->tt, t);
        op->kind = lv ? OK_LVAL : OK_RVAL;
        op->flags = OF_RUNTIME;
      } else if (!type_is_arith(&p->tt, t)) {
        ps_error(p, loc, "invalid type '%s' to %s operator",
                 ps_type_str(p, t, b, sizeof(b)), p->prev.aux == ID___REAL__ ? "__real" : "__imag");
        ps_op_error(op, loc);
      } else {
        ps_rvalue(p, op);
      }
      op->loc = loc;
      return;
    }
    default:
      break;
    }
    break;
  default:
    break;
  }
  ps_primary(p, op);
  ps_postfix_ops(p, op);
}

// --------------------------------------
// Casts

static void ps_compound_literal(Parser *p, Operand *op, TypeId t, u32 loc) {
  char b[200];
  bool is_static = !p->in_fn;
  if (type_kind(&p->tt, t) == TY_ARRAY && (type_rec(&p->tt, t)->flags & TF_VLA)) {
    ps_error(p, loc, "compound literal has variable-length array type");
    ps_skip_until(p, SKIP_RBRACE, false);
    ps_accept(p, TOK_RBRACE);
    ps_op_error(op, loc);
    return;
  }
  if (!type_is_complete(&p->tt, t) && type_kind(&p->tt, t) != TY_ARRAY) {
    ps_error(p, loc, "variable has incomplete type '%s'", ps_type_str(p, t, b, sizeof(b)));
    ps_advance(p);
    ps_skip_until(p, SKIP_RBRACE, true);
    ps_op_error(op, loc);
    return;
  }
  u32 sym = 0, slot = 0;
  PsInit saved = {0};
  if (is_static) {
    sym = p->obj != NULL ? obj_sym_anon(p->obj, "l_.compoundliteral") : 0;
    saved = ps_static_begin(p);
  } else {
    if (p->emit) {
      slot = ir_slot(&p->ir, type_is_complete(&p->tt, t) ? type_size(&p->tt, t) : 1,
                     type_align(&p->tt, t));
    }
    saved = ps_auto_begin(p, slot, t);
  }
  ps_init_braced(p, &t, is_static);
  if (is_static) {
    ps_static_end(p, saved, sym, t);
  } else {
    ps_auto_end(p, saved, t);
  }
  memset(op, 0, sizeof(*op));
  op->type = t;
  op->kind = OK_LVAL;
  op->loc = loc;
  if (is_static) {
    op->flags = OF_ADDR_KNOWN;
    op->sym = PS_SYM_ANON | sym;
  } else {
    op->flags = OF_RUNTIME;
    op->val = ps_slot_addr(p, slot);
  }
}

static void ps_cast(Parser *p, Operand *op) {
  if (!ps_is(p, TOK_LPAREN)) {
    ps_unary(p, op);
    return;
  }
  if (!ps_next_starts_type_name(p)) {
    ps_unary(p, op);
    return;
  }
  u32 loc = p->tok.loc;
  ps_advance(p);
  TypeId t = ps_type_name(p);
  if (!ps_accept(p, TOK_RPAREN)) {
    ps_expected_after(p, "')'");
    ps_note(p, loc, "to match this '('");
    ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI, false);
    ps_accept(p, TOK_RPAREN);
    ps_op_error(op, loc);
    return;
  }
  if (ps_is(p, TOK_LBRACE)) {
    ps_compound_literal(p, op, t, loc);
    ps_postfix_ops(p, op);
    return;
  }
  ps_cast(p, op);
  if (op->kind == OK_ERROR) {
    op->loc = loc;
    return;
  }
  char b[200];
  TypeId to = TY_UNQUAL(t);
  if (op->flags & OF_ANY) {
    ps_rvalue(p, op);
    Operand src = *op;
    ps_op_rval(op, to);
    op->flags |= OF_ANY;
    op->loc = loc;
    if (p->emit) {
      op->val = ps_cvt(p, ps_val(p, &src), src.type, to);
    }
    return;
  }
  if (type_is_void(to)) {
    ps_rvalue(p, op);
    ps_op_rval(op, T_VOID);
    op->loc = loc;
    return;
  }
  // A cast to a union from one of its members' types, a GNU extension
  if (type_kind(&p->tt, to) == TY_UNION) {
    ps_rvalue(p, op);
    const TagInfo *info = type_tag(&p->tt, to);
    bool found = false;
    for (u32 k = 0; k < info->field_count && !found; k++) {
      found = type_compatible(&p->tt, TY_UNQUAL(type_fields(&p->tt)[info->field_start + k].type),
                              TY_UNQUAL(op->type));
    }
    if (!found && !type_compatible(&p->tt, to, TY_UNQUAL(op->type))) {
      ps_error(p, op->loc, "cast to union type from type '%s' not present in union",
               ps_type_str(p, op->type, b, sizeof(b)));
      ps_op_error(op, loc);
      return;
    }
    if (p->emit && !type_compatible(&p->tt, to, TY_UNQUAL(op->type))) {
      u32 tmp = ps_temp(p, to);
      Operand lv = {.type = op->type, .kind = OK_LVAL, .val = tmp};
      ps_store(p, &lv, ps_val(p, op));
      op->val = tmp;
    }
    ps_op_rval(op, to);
    op->loc = loc;
    return;
  }
  ps_rvalue(p, op);
  Operand src = *op;
  TypeId from = TY_UNQUAL(op->type);
  bool to_scalar = type_is_scalar(&p->tt, to);
  bool vec = type_kind(&p->tt, to) == TY_VECTOR || type_kind(&p->tt, from) == TY_VECTOR;
  if (vec) {
    if (type_kind(&p->tt, to) == TY_VECTOR && type_kind(&p->tt, from) == TY_VECTOR &&
        type_size(&p->tt, to) != type_size(&p->tt, from)) {
      ps_error(p, loc, "invalid conversion between vector type '%s' and '%s' of different size",
               ps_type_str(p, from, b, sizeof(b)), "vector");
      ps_op_error(op, loc);
      return;
    }
    u32 val = 0;
    if (p->emit) {
      // The same bits as the other type, through memory
      u64 size = type_size(&p->tt, to);
      if (type_size(&p->tt, from) != size) {
        ps_unsupported(p, loc, "vector casts that change the size");
      } else {
        u32 tmp = ps_temp(p, ps_is_mem(p, to) ? to : from);
        if (ps_is_mem(p, from)) {
          ps_copy(p, tmp, ps_val(p, &src), size);
        } else {
          Operand lv = {.type = from, .kind = OK_LVAL, .val = tmp};
          ps_store(p, &lv, ps_val(p, &src));
        }
        val = ps_is_mem(p, to) ? tmp : ps_load(p, tmp, to);
      }
    }
    ps_op_rval(op, to);
    op->val = val;
    op->flags |= OF_RUNTIME;
    op->loc = loc;
    return;
  }
  if (!to_scalar) {
    if (type_compatible(&p->tt, to, from) && type_is_record(&p->tt, to)) {
      // A cast to the same struct: a GNU extension
      ps_op_rval(op, to);
      op->loc = loc;
      return;
    }
    ps_error(p, loc, "used type '%s' where arithmetic or pointer type is required",
             ps_type_str(p, t, b, sizeof(b)));
    ps_op_error(op, loc);
    return;
  }
  if (!type_is_scalar(&p->tt, from)) {
    ps_error(p, op->loc, "operand of type '%s' where arithmetic or pointer type is required",
             ps_type_str(p, from, b, sizeof(b)));
    ps_op_error(op, loc);
    return;
  }
  bool tp = type_is_pointer(&p->tt, to), fp = type_is_pointer(&p->tt, from);
  if (tp && ps_is_float_type(p, from)) {
    ps_error(p, op->loc, "operand of type '%s' cannot be cast to a pointer type",
             ps_type_str(p, from, b, sizeof(b)));
    ps_op_error(op, loc);
    return;
  }
  if (fp && ps_is_float_type(p, to)) {
    ps_error(p, op->loc, "pointer cannot be cast to type '%s'", ps_type_str(p, to, b, sizeof(b)));
    ps_op_error(op, loc);
    return;
  }
  if (tp && type_kind(&p->tt, from) == TY_COMPLEX) {
    ps_error(p, op->loc, "operand of type '%s' cannot be cast to a pointer type",
             ps_type_str(p, from, b, sizeof(b)));
    ps_op_error(op, loc);
    return;
  }
  if (fp && type_kind(&p->tt, to) == TY_COMPLEX) {
    ps_error(p, op->loc, "pointer cannot be cast to type '%s'", ps_type_str(p, to, b, sizeof(b)));
    ps_op_error(op, loc);
    return;
  }
  if (op->kind == OK_CONST) {
    bool npc = tp && TY_UNQUAL(type_base(&p->tt, to)) == T_VOID && ps_is_npc(p, op);
    bool was_float = ps_is_float_type(p, from);
    bool ice = (op->flags & OF_ICE) != 0;
    ps_const_convert(p, op, to);
    if (op->kind == OK_CONST && type_is_integer(&p->tt, to)) {
      // A floating constant cast straight to an integer stays an ICE
      op->flags = (u16)((ice || was_float ? OF_ICE : 0) | (op->flags & OF_WIDE));
    } else if (op->kind == OK_ADDR) {
      op->flags = npc ? OF_NPC : 0;
      op->v.i = op->v.i;
    } else if (op->kind == OK_CONST) {
      op->flags = 0;
    }
  } else if (op->kind == OK_ADDR) {
    if (type_is_integer(&p->tt, to)) {
      if (type_size(&p->tt, to) < p->target->pointer_size && op->sym != 0) {
        op->kind = OK_RVAL;
        op->flags = OF_RUNTIME; // not an address constant any more
      } else if (op->sym == 0) {
        // An absolute address back to an integer: a constant
        op->kind = OK_CONST;
        op->v.i = ps_wrap(p, to, op->v.u);
        op->flags = 0;
      }
    }
    if (tp && TY_UNQUAL(type_base(&p->tt, to)) == T_VOID && (op->flags & OF_NPC)) {
      op->flags = OF_NPC;
    }
    op->type = to;
  } else {
    ps_op_rval(op, to);
  }
  if (p->emit && op->kind == OK_RVAL) {
    op->val = ps_cvt(p, ps_val(p, &src), src.type, to);
  }
  op->loc = loc;
}

// --------------------------------------
// Binary expressions

static int ps_binary_prec(u8 k) {
  switch (k) {
  case TOK_STAR:
  case TOK_SLASH:
  case TOK_PERCENT:
    return 10;
  case TOK_PLUS:
  case TOK_MINUS:
    return 9;
  case TOK_SHL:
  case TOK_SHR:
    return 8;
  case TOK_LT:
  case TOK_GT:
  case TOK_LE:
  case TOK_GE:
    return 7;
  case TOK_EQ:
  case TOK_NE:
    return 6;
  case TOK_AMP:
    return 5;
  case TOK_CARET:
    return 4;
  case TOK_PIPE:
    return 3;
  case TOK_ANDAND:
    return 2;
  case TOK_OROR:
    return 1;
  default:
    return -1;
  }
}

static void ps_invalid_operands(Parser *p, u32 loc, const Operand *a, const Operand *b) {
  char b1[200], b2[200];
  ps_error(p, loc, "invalid operands to binary expression ('%s' and '%s')",
           ps_type_str(p, a->type, b1, sizeof(b1)), ps_type_str(p, b->type, b2, sizeof(b2)));
}

static bool ps_truth(Parser *p, const Operand *op, bool *known) {
  *known = true;
  if (op->kind == OK_CONST) {
    return ps_is_float_type(p, op->type) ? op->v.f != 0
           : ps_is_i128(p, op->type)     ? ps_const128(op) != 0
                                         : op->v.i != 0;
  }
  if (op->kind == OK_ADDR) {
    if (op->sym == 0) {
      return op->v.i != 0;
    }
    return true;
  }
  *known = false;
  return false;
}

// Folds a 128-bit operation on constants: false when the result is not a
// constant, as for a division by zero. b is a shift's count, of its own type.
static bool ps_fold_i128(u8 k, bool sg, u128 a, u128 b, u128 *out) {
  u128 min = (u128)1 << 127;
  switch (k) {
  case TOK_PLUS:
    *out = a + b;
    return true;
  case TOK_MINUS:
    *out = a - b;
    return true;
  case TOK_STAR:
    *out = a * b;
    return true;
  case TOK_SLASH:
  case TOK_PERCENT:
    if (b == 0 || (sg && a == min && b == ~(u128)0)) {
      return false;
    }
    if (sg) {
      *out = (u128)(k == TOK_SLASH ? (i128)a / (i128)b : (i128)a % (i128)b);
    } else {
      *out = k == TOK_SLASH ? a / b : a % b;
    }
    return true;
  case TOK_SHL:
  case TOK_SHR:
    if (b >= 128) {
      return false;
    }
    *out = k == TOK_SHL ? a << b : sg ? (u128)((i128)a >> b) : a >> b;
    return true;
  case TOK_AMP:
    *out = a & b;
    return true;
  case TOK_CARET:
    *out = a ^ b;
    return true;
  case TOK_PIPE:
    *out = a | b;
    return true;
  default:
    return false;
  }
}

// Folds a 128-bit operation on constants a and b into a
static bool ps_fold_ops128(Parser *p, u8 k, TypeId t, Operand *a, const Operand *b, bool ice,
                           u32 loc) {
  u128 y = ps_is_i128(p, b->type)           ? ps_const128(b)
           : type_is_signed(&p->tt, b->type) ? (u128)(i128)b->v.i
                                             : (u128)b->v.u;
  u128 r;
  if (!ps_fold_i128(k, type_is_signed(&p->tt, t), ps_const128(a), y, &r)) {
    return false;
  }
  ps_op_int(a, t, 0, ice, loc);
  ps_set128(a, r);
  return true;
}

// Folds an integer operation; returns false when the result is not a
// constant, as for a division by zero
static bool ps_fold_binary(Parser *p, u8 k, TypeId t, u64 a, u64 b, i64 *out) {
  bool sg = type_is_signed(&p->tt, t);
  u32 bits = type_int_bits(&p->tt, t);
  u64 r;
  switch (k) {
  case TOK_STAR:
    r = a * b;
    break;
  case TOK_SLASH:
  case TOK_PERCENT:
    if (b == 0) {
      return false;
    }
    if (sg) {
      i64 x = (i64)a, y = (i64)b;
      if (y == -1) {
        r = k == TOK_SLASH ? (u64)0 - a : 0;
      } else {
        r = (u64)(k == TOK_SLASH ? x / y : x % y);
      }
    } else {
      u64 mask = bits >= 64 ? UINT64_MAX : ((u64)1 << bits) - 1;
      a &= mask;
      b &= mask;
      r = k == TOK_SLASH ? a / b : a % b;
    }
    break;
  case TOK_PLUS:
    r = a + b;
    break;
  case TOK_MINUS:
    r = a - b;
    break;
  case TOK_SHL:
    if (b >= 64) {
      r = 0;
    } else {
      r = a << b;
    }
    break;
  case TOK_SHR:
    if (b >= 64) {
      r = sg && (i64)a < 0 ? UINT64_MAX : 0;
    } else if (sg) {
      r = (u64)((i64)a >> b);
    } else {
      u64 mask = bits >= 64 ? UINT64_MAX : ((u64)1 << bits) - 1;
      r = (a & mask) >> b;
    }
    break;
  case TOK_AMP:
    r = a & b;
    break;
  case TOK_CARET:
    r = a ^ b;
    break;
  case TOK_PIPE:
    r = a | b;
    break;
  default:
    return false;
  }
  *out = ps_wrap(p, t, r);
  return true;
}

static i64 ps_compare(Parser *p, u8 k, TypeId t, const Operand *a, const Operand *b) {
  if (ps_is_float_type(p, t)) {
    double x = a->v.f, y = b->v.f;
    switch (k) {
    case TOK_LT:
      return x < y;
    case TOK_GT:
      return x > y;
    case TOK_LE:
      return x <= y;
    case TOK_GE:
      return x >= y;
    case TOK_EQ:
      return x == y;
    default:
      return x != y;
    }
  }
  bool sg = type_is_signed(&p->tt, t);
  if (ps_is_i128(p, t)) {
    u128 x = ps_const128(a), y = ps_const128(b);
    bool lt = sg ? (i128)x < (i128)y : x < y, gt = sg ? (i128)x > (i128)y : x > y;
    switch (k) {
    case TOK_LT:
      return lt;
    case TOK_GT:
      return gt;
    case TOK_LE:
      return !gt;
    case TOK_GE:
      return !lt;
    case TOK_EQ:
      return x == y;
    default:
      return x != y;
    }
  }
  if (sg) {
    i64 x = a->v.i, y = b->v.i;
    switch (k) {
    case TOK_LT:
      return x < y;
    case TOK_GT:
      return x > y;
    case TOK_LE:
      return x <= y;
    case TOK_GE:
      return x >= y;
    case TOK_EQ:
      return x == y;
    default:
      return x != y;
    }
  }
  u64 x = a->v.u, y = b->v.u;
  switch (k) {
  case TOK_LT:
    return x < y;
  case TOK_GT:
    return x > y;
  case TOK_LE:
    return x <= y;
  case TOK_GE:
    return x >= y;
  case TOK_EQ:
    return x == y;
  default:
    return x != y;
  }
}

// Applies a binary operator to a and b, both rvalues; the result in a
static void ps_apply_binary_check(Parser *p, u8 k, Operand *a, Operand *b, u32 oploc) {
  char t1[200];
  u32 loc = a->loc;
  if (a->kind == OK_ERROR || b->kind == OK_ERROR) {
    ps_op_error(a, loc);
    return;
  }
  if ((a->flags | b->flags) & OF_ANY) {
    TypeId t = (a->flags & OF_ANY) ? b->type : a->type;
    if (k >= TOK_LT && k <= TOK_GE) {
      t = T_INT;
    }
    if (k == TOK_EQ || k == TOK_NE || k == TOK_ANDAND || k == TOK_OROR) {
      t = T_INT;
    }
    ps_op_rval(a, TY_UNQUAL(t));
    a->flags = OF_ANY;
    a->loc = loc;
    return;
  }
  TypeId ta = a->type, tb = b->type;
  u8 ka = type_kind(&p->tt, ta), kb = type_kind(&p->tt, tb);
  u16 rt = (a->flags | b->flags) & OF_RUNTIME;
  bool ice = (a->flags & OF_ICE) && (b->flags & OF_ICE);
  if (ka == TY_VECTOR || kb == TY_VECTOR) {
    ps_op_rval(a, ka == TY_VECTOR ? ta : tb);
    a->flags = OF_RUNTIME;
    a->loc = loc;
    return;
  }
  switch (k) {
  case TOK_ANDAND:
  case TOK_OROR: {
    if (!type_is_scalar(&p->tt, ta) || !type_is_scalar(&p->tt, tb)) {
      ps_invalid_operands(p, oploc, a, b);
      ps_op_error(a, loc);
      return;
    }
    bool ka_known, kb_known;
    bool va = ps_truth(p, a, &ka_known), vb = ps_truth(p, b, &kb_known);
    bool a_ice = (a->flags & OF_ICE) != 0;
    if (ka_known && ((k == TOK_ANDAND && !va) || (k == TOK_OROR && va))) {
      ps_op_int(a, T_INT, k == TOK_OROR, a_ice && (b->flags & OF_ICE), loc);
      return;
    }
    if (ka_known && kb_known) {
      ps_op_int(a, T_INT, vb, ice, loc);
      return;
    }
    ps_op_rval(a, T_INT);
    a->flags = rt;
    a->loc = loc;
    return;
  }
  case TOK_EQ:
  case TOK_NE:
  case TOK_LT:
  case TOK_GT:
  case TOK_LE:
  case TOK_GE: {
    bool pa = ka == TY_POINTER || ka == TY_NULLPTR, pb = kb == TY_POINTER || kb == TY_NULLPTR;
    if (type_is_arith(&p->tt, ta) && type_is_arith(&p->tt, tb)) {
      TypeId ct = type_common(&p->tt, ta, tb);
      if (a->kind == OK_CONST && b->kind == OK_CONST && type_kind(&p->tt, ct) != TY_COMPLEX) {
        ps_const_convert(p, a, ct);
        ps_const_convert(p, b, ct);
        if (a->kind == OK_CONST && b->kind == OK_CONST) {
          ps_op_int(a, T_INT, ps_compare(p, k, ct, a, b), ice, loc);
          return;
        }
      }
      ps_op_rval(a, T_INT);
      a->flags = rt;
      a->loc = loc;
      return;
    }
    if (pa || pb) {
      bool ia = type_is_integer(&p->tt, ta) || type_is_integer(&p->tt, tb);
      if ((pa && pb) || ia) {
        // Pointer and integer comparisons are warnings
        if (a->kind == OK_ADDR && b->kind == OK_ADDR && a->sym == b->sym) {
          Operand x = *a, y = *b;
          x.type = y.type = T_LONG;
          ps_op_int(a, T_INT, ps_compare(p, k, T_LONG, &x, &y), false, loc);
          return;
        }
        if ((k == TOK_EQ || k == TOK_NE) &&
            ((a->kind == OK_ADDR && a->sym != 0 && !(a->sym & PS_SYM_ANON) && ps_is_npc(p, b)) ||
             (b->kind == OK_ADDR && b->sym != 0 && !(b->sym & PS_SYM_ANON) && ps_is_npc(p, a)))) {
          ps_op_int(a, T_INT, k == TOK_NE, false, loc);
          return;
        }
        ps_op_rval(a, T_INT);
        a->flags = rt;
        a->loc = loc;
        return;
      }
    }
    ps_invalid_operands(p, oploc, a, b);
    ps_op_error(a, loc);
    return;
  }
  case TOK_PLUS:
  case TOK_MINUS: {
    bool pa = ka == TY_POINTER, pb = kb == TY_POINTER;
    if (pa || pb) {
      if (pa && pb) {
        if (k == TOK_PLUS) {
          ps_invalid_operands(p, oploc, a, b);
          ps_op_error(a, loc);
          return;
        }
        TypeId ea = TY_UNQUAL(type_base(&p->tt, ta)), eb = TY_UNQUAL(type_base(&p->tt, tb));
        if (!type_compatible(&p->tt, ea, eb)) {
          ps_error(p, oploc, "'%s' and '%s' are not pointers to compatible types",
                   ps_type_str(p, ta, t1, sizeof(t1)), "pointer");
          ps_op_error(a, loc);
          return;
        }
        if (!type_is_complete(&p->tt, ea) && !type_is_void(ea) &&
            type_kind(&p->tt, ea) != TY_FUNC) {
          ps_error(p, oploc, "arithmetic on pointers to the incomplete type '%s'",
                   ps_type_str(p, ea, t1, sizeof(t1)));
          ps_op_error(a, loc);
          return;
        }
        if (a->kind == OK_ADDR && b->kind == OK_ADDR && a->sym == b->sym) {
          u64 sz = type_is_void(ea) || type_kind(&p->tt, ea) == TY_FUNC ? 1 : type_size(&p->tt, ea);
          ps_op_int(a, p->target->ptrdiff_type, sz ? (a->v.i - b->v.i) / (i64)sz : 0, false, loc);
          return;
        }
        ps_op_rval(a, p->target->ptrdiff_type);
        a->flags = rt;
        a->loc = loc;
        return;
      }
      Operand *ptr = pa ? a : b, *n = pa ? b : a;
      if (!type_is_integer(&p->tt, n->type) || (pb && k == TOK_MINUS)) {
        ps_invalid_operands(p, oploc, a, b);
        ps_op_error(a, loc);
        return;
      }
      TypeId e = type_base(&p->tt, ptr->type);
      if (!type_is_complete(&p->tt, e) && !type_is_void(e) && type_kind(&p->tt, e) != TY_FUNC) {
        ps_error(p, oploc, "arithmetic on a pointer to an incomplete type '%s'",
                 ps_type_str(p, e, t1, sizeof(t1)));
        ps_op_error(a, loc);
        return;
      }
      TypeId pt = ptr->type;
      if (ptr->kind == OK_ADDR && n->kind == OK_CONST) {
        u64 sz = type_is_void(e) || type_kind(&p->tt, e) == TY_FUNC ? 1 : type_size(&p->tt, e);
        i64 off = ptr->v.i + (k == TOK_MINUS ? -n->v.i : n->v.i) * (i64)sz;
        u32 sym = ptr->sym;
        memset(a, 0, sizeof(*a));
        a->type = pt;
        a->kind = OK_ADDR;
        a->sym = sym;
        a->v.i = off;
        a->loc = loc;
        return;
      }
      ps_op_rval(a, pt);
      a->flags = rt | OF_RUNTIME;
      if (!(rt & OF_RUNTIME) && (ptr->kind == OK_ADDR)) {
        a->flags = rt; // an address plus something unknown now
        a->flags |= OF_RUNTIME;
      }
      a->loc = loc;
      return;
    }
    goto arith;
  }
  case TOK_STAR:
  case TOK_SLASH:
  arith: {
    if (!type_is_arith(&p->tt, ta) || !type_is_arith(&p->tt, tb)) {
      ps_invalid_operands(p, oploc, a, b);
      ps_op_error(a, loc);
      return;
    }
    TypeId ct = type_common(&p->tt, ta, tb);
    if (a->kind == OK_CONST && b->kind == OK_CONST && type_kind(&p->tt, ct) != TY_COMPLEX) {
      ps_const_convert(p, a, ct);
      ps_const_convert(p, b, ct);
      if (a->kind == OK_CONST && b->kind == OK_CONST) {
        if (ps_is_float_type(p, ct)) {
          double x = a->v.f, y = b->v.f, r;
          switch (k) {
          case TOK_STAR:
            r = x * y;
            break;
          case TOK_SLASH:
            r = x / y;
            break;
          case TOK_PLUS:
            r = x + y;
            break;
          default:
            r = x - y;
            break;
          }
          if (TY_UNQUAL(ct) == T_FLOAT) {
            r = (double)(float)r;
          }
          memset(a, 0, sizeof(*a));
          a->type = ct;
          a->kind = OK_CONST;
          a->v.f = r;
          a->loc = loc;
          return;
        }
        i64 r;
        if (ps_is_i128(p, ct) ? ps_fold_ops128(p, k, ct, a, b, ice, loc)
                              : ps_fold_binary(p, k, ct, a->v.u, b->v.u, &r)) {
          if (!ps_is_i128(p, ct)) {
            ps_op_int(a, ct, r, ice, loc);
          }
          return;
        }
      }
    }
    ps_op_rval(a, ct);
    a->flags = rt;
    a->loc = loc;
    return;
  }
  case TOK_PERCENT:
  case TOK_SHL:
  case TOK_SHR:
  case TOK_AMP:
  case TOK_CARET:
  case TOK_PIPE: {
    if (!type_is_integer(&p->tt, ta) || !type_is_integer(&p->tt, tb)) {
      ps_invalid_operands(p, oploc, a, b);
      ps_op_error(a, loc);
      return;
    }
    TypeId ct = (k == TOK_SHL || k == TOK_SHR) ? type_promote(&p->tt, ta)
                                               : type_common(&p->tt, ta, tb);
    if (a->kind == OK_CONST && b->kind == OK_CONST) {
      ps_const_convert(p, a, ct);
      if (k != TOK_SHL && k != TOK_SHR) {
        ps_const_convert(p, b, ct);
      }
      i64 r;
      if (a->kind == OK_CONST && b->kind == OK_CONST && ps_is_i128(p, ct)) {
        if (ps_fold_ops128(p, k, ct, a, b, ice, loc)) {
          return;
        }
      } else if (a->kind == OK_CONST && b->kind == OK_CONST &&
                 ps_fold_binary(p, k, ct, a->v.u, b->v.u, &r)) {
        ps_op_int(a, ct, r, ice, loc);
        return;
      }
    }
    ps_op_rval(a, ct);
    a->flags = rt;
    a->loc = loc;
    return;
  }
  default:
    ps_op_error(a, loc);
    return;
  }
}

static void ps_binary(Parser *p, Operand *op, int min_prec) {
  ps_cast(p, op);
  for (;;) {
    u8 k = p->tok.kind;
    int prec = ps_binary_prec(k);
    if (prec < min_prec || prec < 0) {
      return;
    }
    u32 oploc = p->tok.loc;
    ps_advance(p);
    if (k == TOK_ANDAND || k == TOK_OROR) {
      // The right operand runs only when the left does not decide
      if (op->kind != OK_ERROR) {
        ps_rvalue(p, op);
      }
      u32 slot = 0, rhs_block = ps_block(p), end = ps_block(p);
      if (p->emit) {
        slot = ir_slot(&p->ir, 4, 4);
        u32 t = ps_truth_val(p, op);
        ps_e(p, IR_STORE, IR_VOID, MW_32, ps_slot_addr(p, slot), t);
        if (k == TOK_ANDAND) {
          ir_cbr(&p->ir, t, rhs_block, end);
        } else {
          ir_cbr(&p->ir, t, end, rhs_block);
        }
        ps_place(p, rhs_block);
      }
      Operand rhs;
      ps_binary(p, &rhs, prec + 1);
      if (rhs.kind != OK_ERROR) {
        ps_rvalue(p, &rhs);
      }
      if (p->emit) {
        u32 t = rhs.kind != OK_ERROR ? ps_truth_val(p, &rhs) : ps_k(p, IR_I32, 0);
        ps_e(p, IR_STORE, IR_VOID, MW_32, ps_slot_addr(p, slot), t);
        ps_place(p, end);
      }
      ps_apply_binary(p, k, op, &rhs, oploc);
      if (p->emit && op->kind == OK_RVAL) {
        op->val = ps_e(p, IR_LOAD, IR_I32, MW_32, ps_slot_addr(p, slot), 0);
      }
      continue;
    }
    Operand rhs;
    ps_binary(p, &rhs, prec + 1);
    if (op->kind != OK_ERROR) {
      ps_rvalue(p, op);
    }
    if (rhs.kind != OK_ERROR) {
      ps_rvalue(p, &rhs);
    }
    ps_apply_binary(p, k, op, &rhs, oploc);
  }
}

// --------------------------------------
// Conditional, assignment and comma expressions

// Converts both arms of ?: to the result's type and joins them; the second
// arm's block is open, the first's value in slot_a
static void ps_cond_join(Parser *p, Operand *op, const Operand *a, const Operand *b,
                         u32 slot_a, u32 slot_r, u32 conv_a, u32 join) {
  if (!p->emit) {
    return;
  }
  TypeId rt = ps_strip(p, op->type);
  u8 ty = ps_irty(p, rt);
  bool has = ty != IR_VOID || ps_is_mem(p, rt);
  u8 fl = ps_is_float_ir(ty) ? ps_lg(ty == IR_F32 ? 4 : 8) : MW_64;
  if (has) {
    u32 v = ps_cvt(p, ps_val(p, b), b->type, rt);
    ps_e(p, IR_STORE, IR_VOID, fl, ps_slot_addr(p, slot_r), v);
  }
  ir_br(&p->ir, join);
  ps_place(p, conv_a);
  if (has) {
    Operand x = *a;
    if (x.kind == OK_RVAL) {
      u8 aty = ps_irty(p, x.type);
      u8 afl = ps_is_float_ir(aty) ? ps_lg(aty == IR_F32 ? 4 : 8) : MW_64;
      x.val = ps_e(p, IR_LOAD, ps_is_mem(p, x.type) ? IR_I64 : (aty == IR_I32 ? IR_I64 : aty),
                   afl, ps_slot_addr(p, slot_a), 0);
    }
    u32 v = ps_cvt(p, ps_val(p, &x), x.type, rt);
    ps_e(p, IR_STORE, IR_VOID, fl, ps_slot_addr(p, slot_r), v);
  }
  ir_br(&p->ir, join);
  ps_place(p, join);
  if (has) {
    op->val = ps_e(p, IR_LOAD, ps_is_mem(p, rt) || ty == IR_I32 ? IR_I64 : ty, fl,
                   ps_slot_addr(p, slot_r), 0);
  }
}

static void ps_cond_expr(Parser *p, Operand *op) {
  ps_binary(p, op, 1);
  if (!ps_is(p, TOK_QUESTION)) {
    return;
  }
  u32 qloc = p->tok.loc;
  ps_advance(p);
  u32 loc = op->loc;
  char b1[200], b2[200];
  if (op->kind != OK_ERROR) {
    ps_rvalue(p, op);
    if (!ps_is_scalar_op(p, op)) {
      ps_error(p, op->loc, "used type '%s' where arithmetic or pointer type is required",
               ps_type_str(p, op->type, b1, sizeof(b1)));
      op->kind = OK_ERROR;
    }
  }
  Operand c = *op;
  Operand a, b;
  // The first arm stores its value, unconverted, in slot_a and jumps to a
  // block placed after the second arm, which converts it once the result's
  // type is known
  u32 arm_a = ps_block(p), arm_b = ps_block(p), conv_a = ps_block(p), join = ps_block(p);
  u32 slot_a = 0, slot_r = 0;
  bool emit = p->emit;
  if (emit) {
    slot_a = ir_slot(&p->ir, 8, 8);
    slot_r = ir_slot(&p->ir, 8, 8);
    ps_branch(p, &c, arm_a, arm_b);
    ps_place(p, arm_a);
  }
  if (ps_is(p, TOK_COLON)) {
    a = c; // GNU's x ?: y
  } else {
    ps_expr(p, &a);
  }
  if (a.kind != OK_ERROR) {
    ps_rvalue(p, &a);
  }
  if (emit) {
    if (a.kind == OK_RVAL && (ps_irty(p, a.type) != IR_VOID || ps_is_mem(p, a.type))) {
      u8 ty = ps_irty(p, a.type);
      ps_e(p, IR_STORE, IR_VOID, ps_is_float_ir(ty) ? ps_lg(ty == IR_F32 ? 4 : 8) : MW_64,
           ps_slot_addr(p, slot_a), ps_val(p, &a));
    }
    ir_br(&p->ir, conv_a);
    ps_place(p, arm_b);
  }
  if (!ps_accept(p, TOK_COLON)) {
    ps_expected_after(p, "':'");
    ps_note(p, qloc, "to match this '?'");
    ps_op_error(op, loc);
    return;
  }
  ps_cond_expr(p, &b);
  if (c.kind == OK_ERROR || a.kind == OK_ERROR || b.kind == OK_ERROR) {
    ps_op_error(op, loc);
    return;
  }
  ps_rvalue(p, &b);
  Operand a0 = a, b0 = b;
  if ((a.flags | b.flags | c.flags) & OF_ANY) {
    *op = (a.flags & OF_ANY) ? b : a;
    op->flags |= OF_ANY;
    op->loc = loc;
    if (emit) {
      // Not a constant: which operand it is depends on the condition
      ps_op_rval(op, op->type);
      op->flags |= OF_ANY | OF_RUNTIME;
    }
    ps_cond_join(p, op, &a0, &b0, slot_a, slot_r, conv_a, join);
    return;
  }
  TypeId ta = a.type, tb = b.type, rt;
  u8 ka = type_kind(&p->tt, ta), kb = type_kind(&p->tt, tb);
  if (type_is_arith(&p->tt, ta) && type_is_arith(&p->tt, tb)) {
    rt = type_common(&p->tt, ta, tb);
  } else if (type_is_void(ta) || type_is_void(tb)) {
    rt = T_VOID;
  } else if ((ka == TY_STRUCT || ka == TY_UNION || ka == TY_VECTOR) &&
             type_compatible(&p->tt, ta, tb)) {
    rt = ta;
  } else if (ka == TY_POINTER && kb == TY_POINTER) {
    TypeId ea = type_base(&p->tt, ta), eb = type_base(&p->tt, tb);
    u32 q = TY_QUALS(ea) | TY_QUALS(eb);
    if (type_is_void(ea) || type_is_void(eb)) {
      rt = type_pointer(&p->tt, T_VOID | q);
    } else if (type_compatible(&p->tt, TY_UNQUAL(ea), TY_UNQUAL(eb))) {
      rt = type_pointer(&p->tt, type_composite(&p->tt, TY_UNQUAL(ea), TY_UNQUAL(eb)) | q);
    } else {
      rt = type_pointer(&p->tt, T_VOID); // a warning
    }
    // A null pointer constant on one side takes the other's type
    if (ps_is_npc(p, &a) && !ps_is_npc(p, &b)) {
      rt = tb;
    } else if (ps_is_npc(p, &b) && !ps_is_npc(p, &a)) {
      rt = ta;
    }
  } else if (ka == TY_POINTER && (type_is_integer(&p->tt, tb) || kb == TY_NULLPTR)) {
    rt = ta; // an integer that is not a null pointer constant warns
  } else if (kb == TY_POINTER && (type_is_integer(&p->tt, ta) || ka == TY_NULLPTR)) {
    rt = tb;
  } else if (ka == TY_NULLPTR && kb == TY_NULLPTR) {
    rt = T_NULLPTR;
  } else {
    ps_error(p, qloc, "incompatible operand types ('%s' and '%s')",
             ps_type_str(p, ta, b1, sizeof(b1)), ps_type_str(p, tb, b2, sizeof(b2)));
    ps_op_error(op, loc);
    return;
  }
  bool known;
  bool v = ps_truth(p, &c, &known);
  if (known) {
    Operand chosen = v ? a : b;
    Operand other = v ? b : a;
    if (chosen.kind == OK_CONST && type_is_arith(&p->tt, rt)) {
      ps_const_convert(p, &chosen, rt);
      chosen.flags = (u16)(((c.flags & OF_ICE) && (chosen.flags & OF_ICE) &&
                            (other.kind == OK_CONST && (other.flags & OF_ICE)))
                               ? OF_ICE
                               : 0);
      chosen.loc = loc;
      *op = chosen;
      ps_cond_join(p, op, &a0, &b0, slot_a, slot_r, conv_a, join);
      return;
    }
    if (chosen.kind == OK_ADDR) {
      chosen.type = rt;
      chosen.flags &= (u16)~OF_NPC;
      chosen.loc = loc;
      *op = chosen;
      ps_cond_join(p, op, &a0, &b0, slot_a, slot_r, conv_a, join);
      return;
    }
  }
  memset(op, 0, sizeof(*op));
  op->type = TY_UNQUAL(rt);
  op->kind = OK_RVAL;
  op->flags = (a.flags | b.flags | c.flags) & OF_RUNTIME;
  op->loc = loc;
  ps_cond_join(p, op, &a0, &b0, slot_a, slot_r, conv_a, join);
}

static bool ps_is_assign_op(u8 k) {
  switch (k) {
  case TOK_ASSIGN:
  case TOK_MUL_ASSIGN:
  case TOK_DIV_ASSIGN:
  case TOK_MOD_ASSIGN:
  case TOK_ADD_ASSIGN:
  case TOK_SUB_ASSIGN:
  case TOK_SHL_ASSIGN:
  case TOK_SHR_ASSIGN:
  case TOK_AND_ASSIGN:
  case TOK_XOR_ASSIGN:
  case TOK_OR_ASSIGN:
    return true;
  default:
    return false;
  }
}

static u8 ps_assign_binop(u8 k) {
  switch (k) {
  case TOK_MUL_ASSIGN:
    return TOK_STAR;
  case TOK_DIV_ASSIGN:
    return TOK_SLASH;
  case TOK_MOD_ASSIGN:
    return TOK_PERCENT;
  case TOK_ADD_ASSIGN:
    return TOK_PLUS;
  case TOK_SUB_ASSIGN:
    return TOK_MINUS;
  case TOK_SHL_ASSIGN:
    return TOK_SHL;
  case TOK_SHR_ASSIGN:
    return TOK_SHR;
  case TOK_AND_ASSIGN:
    return TOK_AMP;
  case TOK_XOR_ASSIGN:
    return TOK_CARET;
  default:
    return TOK_PIPE;
  }
}

static void ps_assign(Parser *p, Operand *op) {
  ps_cond_expr(p, op);
  u8 k = p->tok.kind;
  if (!ps_is_assign_op(k)) {
    return;
  }
  u32 oploc = p->tok.loc;
  ps_advance(p);
  Operand rhs;
  ps_assign(p, &rhs);
  u32 loc = op->loc;
  if (op->kind == OK_ERROR) {
    ps_op_error(op, loc);
    return;
  }
  bool ok = ps_check_modifiable(p, op, oploc);
  if (!ok || rhs.kind == OK_ERROR) {
    ps_op_error(op, loc);
    return;
  }
  TypeId lt = TY_UNQUAL(op->type);
  ps_rvalue(p, &rhs);
  if (op->flags & OF_ANY) {
    ps_op_rval(op, lt);
    op->flags = OF_RUNTIME | OF_ANY;
    op->loc = loc;
    return;
  }
  Operand lv = *op;
  if (p->emit && (lv.flags & OF_ADDR_KNOWN) && k != TOK_ASSIGN) {
    // One address for the load and the store
    lv.flags &= (u16)~OF_ADDR_KNOWN;
    lv.val = ps_addr(p, op);
  }
  u32 result = 0;
  if (k == TOK_ASSIGN) {
    rhs.loc = rhs.loc; // Clang reports conversion errors at the operator
    Operand r = rhs;
    r.loc = oploc;
    if (ps_convert(p, &r, lt, CV_ASSIGN) && p->emit) {
      result = ps_store(p, &lv, ps_val(p, &r));
    }
  } else {
    Operand l = lv;
    ps_rvalue(p, &l);
    ps_apply_binary(p, ps_assign_binop(k), &l, &rhs, oploc);
    if (l.kind != OK_ERROR && type_is_pointer(&p->tt, lt) == false &&
        type_is_pointer(&p->tt, l.type)) {
      // int += pointer
      l.loc = oploc;
      ps_convert(p, &l, lt, CV_ASSIGN);
    }
    if (l.kind != OK_ERROR && p->emit) {
      result = ps_store(p, &lv, ps_cvt(p, ps_val(p, &l), l.type, lt));
    }
  }
  ps_op_rval(op, lt);
  op->flags = OF_RUNTIME;
  op->loc = loc;
  op->val = result;
}

static void ps_expr(Parser *p, Operand *op) {
  ps_assign(p, op);
  while (ps_is(p, TOK_COMMA)) {
    ps_advance(p);
    Operand r;
    ps_assign(p, &r);
    u32 loc = op->loc;
    bool bad = op->kind == OK_ERROR;
    *op = r;
    if (!bad && op->kind != OK_ERROR) {
      ps_rvalue(p, op);
      // A comma expression is never a constant expression in C, but it
      // folds
      if (op->kind == OK_CONST) {
        op->flags &= (u16)~OF_ICE;
      }
    } else if (bad) {
      ps_op_error(op, loc);
    }
    op->loc = loc;
  }
}

// ({ ... }): a GNU statement expression
static void ps_stmt_expr(Parser *p, Operand *op) {
  u32 loc = p->tok.loc;
  ps_advance(p); // (
  if (!p->in_fn) {
    ps_error(p, loc, "statement expression not allowed at file scope");
    ps_skip_until(p, SKIP_RPAREN, true);
    ps_op_error(op, loc);
    return;
  }
  p->stmt_expr_depth++;
  p->stmt_expr_last.kind = OK_ERROR;
  ps_op_rval(&p->stmt_expr_last, T_VOID);
  ps_compound_stmt(p, true);
  p->stmt_expr_depth--;
  *op = p->stmt_expr_last;
  if (op->kind == OK_LVAL) {
    ps_rvalue(p, op);
  }
  op->flags |= OF_RUNTIME;
  op->loc = loc;
  if (!ps_accept(p, TOK_RPAREN)) {
    ps_expected_after(p, "')'");
    ps_note(p, loc, "to match this '('");
  }
}

// --------------------------------------
// Statements

static void ps_statement(Parser *p);

// Checks a controlling expression: if, while, do, for and ?:
static void ps_condition(Parser *p, Operand *op) {
  if (op->kind == OK_ERROR) {
    return;
  }
  ps_rvalue(p, op);
  if (!ps_is_scalar_op(p, op) && type_kind(&p->tt, op->type) != TY_VECTOR) {
    char b[200];
    ps_error(p, op->loc, "statement requires expression of scalar type ('%s' invalid)",
             ps_type_str(p, op->type, b, sizeof(b)));
  }
}

// ( expression ) after if, while, switch
static bool ps_paren_cond(Parser *p, Operand *op, const char *after) {
  if (!ps_is(p, TOK_LPAREN)) {
    char what[64];
    snprintf(what, sizeof(what), "'(' after '%s'", after);
    ps_expected_after(p, what);
    ps_skip_until(p, SKIP_SEMI | SKIP_RBRACE, false);
    ps_accept(p, TOK_SEMI);
    return false;
  }
  u32 lp = p->tok.loc;
  ps_advance(p);
  ps_expr(p, op);
  if (!ps_accept(p, TOK_RPAREN)) {
    if (op->kind != OK_ERROR) {
      ps_expected_after(p, "')'");
      ps_note(p, lp, "to match this '('");
    }
    ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI | SKIP_LBRACE, false);
    if (!ps_accept(p, TOK_RPAREN)) {
      if (ps_is(p, TOK_SEMI)) {
        ps_advance(p);
        return false;
      }
    }
  }
  return true;
}

// Whether the statement starting here is a declaration
static bool ps_starts_decl_stmt(Parser *p) {
  if (ps_is(p, TOK_IDENT)) {
    const PPToken *n = ps_peek(p, 1);
    if (n->kind == TOK_COLON) {
      return false; // a label
    }
    // In a block, a name that is not a type starts an expression, even
    // followed by another name
    return ps_is_typedef_name(p, p->tok.payload);
  }
  if (ps_is_kw(p, ID___EXTENSION__)) {
    const PPToken *n = ps_peek(p, 1);
    PPToken save = p->tok;
    p->tok = *n;
    bool r = ps_starts_decl_stmt(p);
    p->tok = save;
    return r;
  }
  if (ps_is_kw(p, ID__STATIC_ASSERT)) {
    return true;
  }
  return ps_starts_specs(p);
}

static void ps_expr_stmt(Parser *p) {
  Operand op;
  ps_expr(p, &op);
  if (op.kind == OK_ERROR) {
    // Clang skips the rest without another error
    if (!ps_is(p, TOK_SEMI)) {
      ps_skip_until(p, SKIP_SEMI | SKIP_RBRACE, false);
    }
    ps_accept(p, TOK_SEMI);
    if (p->stmt_expr_depth > 0) {
      ps_op_error(&p->stmt_expr_last, op.loc);
    }
    return;
  }
  if (p->stmt_expr_depth > 0) {
    p->stmt_expr_last = op;
  }
  if (!ps_accept(p, TOK_SEMI)) {
    ps_expected_after(p, "';' after expression");
    // Clang drops tokens up to the end of the statement only when the
    // next cannot start one
  }
}

static void ps_switch_stmt(Parser *p) {
  ps_advance(p);
  Operand op;
  if (!ps_paren_cond(p, &op, "switch")) {
    return;
  }
  TypeId t = T_INT;
  bool bad = op.kind == OK_ERROR;
  if (!bad) {
    ps_rvalue(p, &op);
    if (op.flags & OF_ANY) {
    } else if (!type_is_integer(&p->tt, op.type)) {
      char b[200];
      ps_error(p, op.loc, "statement requires expression of integer type ('%s' invalid)",
               ps_type_str(p, op.type, b, sizeof(b)));
      bad = true;
    } else {
      t = type_promote(&p->tt, op.type);
    }
  }
  SwitchCtx sc = {.start = (u32)(p->cases.len / 16), .has_default = false, .type = t};
  // The value goes to a slot; the dispatch on it comes after the body,
  // once the cases are known
  u32 slot = 0, dispatch = ps_block(p), end = ps_block(p);
  bool emit = p->emit && !bad;
  if (emit) {
    slot = ir_slot(&p->ir, 8, 8);
    u32 v = ps_cvt(p, ps_val(p, &op), op.type, t);
    ps_e(p, IR_STORE, IR_VOID, ps_mw(p, t), ps_slot_addr(p, slot), v);
    ir_br(&p->ir, dispatch);
  }
  BufAppend(&p->switches, &sc, sizeof(sc));
  u32 saved_brk = p->brk;
  p->brk = end;
  p->breaks++;
  ps_scope_push(p, 0);
  ps_statement(p);
  ps_scope_pop(p);
  p->breaks--;
  p->brk = saved_brk;
  SwitchCtx *top = ps_switch_top(p);
  if (emit) {
    ir_br(&p->ir, end);
    ps_place(p, dispatch);
    u32 v = ps_e(p, IR_LOAD, ps_irty(p, t), ps_mw(p, t), ps_slot_addr(p, slot), 0);
    u32 n = (u32)(p->cases.len / 16) - sc.start;
    const i64 *cases = (const i64 *)(void *)p->cases.data + 2 * sc.start;
    const u32 *blocks = (const u32 *)(void *)p->case_blocks.data + sc.start;
    u32 head[2] = {n, top->has_default ? top->dflt : end};
    u32 at = ir_extra_add(&p->ir, head, 2);
    for (u32 k = 0; k < n; k++) {
      u32 w[5] = {(u32)cases[2 * k], (u32)((u64)cases[2 * k] >> 32), (u32)cases[2 * k + 1],
                  (u32)((u64)cases[2 * k + 1] >> 32), blocks[k]};
      ir_extra_add(&p->ir, w, 5);
    }
    ps_e(p, IR_SWITCH, IR_VOID, 0, v, at);
    ps_place(p, end);
  }
  p->switches.len -= sizeof(SwitchCtx);
  p->cases.len = (u64)sc.start * 16;
  p->case_blocks.len = (u64)sc.start * 4;
}

static SwitchCtx *ps_switch_top(Parser *p) {
  if (p->switches.len == 0) {
    return NULL;
  }
  return (SwitchCtx *)(void *)(p->switches.data + p->switches.len - sizeof(SwitchCtx));
}

static bool ps_case_value(Parser *p, SwitchCtx *sc, i64 *v) {
  Operand op;
  u32 loc = p->tok.loc;
  ps_cond_expr(p, &op);
  if (op.kind == OK_ERROR) {
    return false;
  }
  ps_rvalue(p, &op);
  if (op.flags & OF_ANY) {
    *v = 0;
    return false;
  }
  if (!type_is_integer(&p->tt, op.type) || !ps_fold_int(p, &op, v)) {
    ps_error(p, loc, "expression is not an integer constant expression");
    return false;
  }
  if (sc != NULL) {
    Operand c = op;
    ps_const_convert(p, &c, sc->type);
    *v = c.v.i;
  }
  return true;
}

static void ps_case_stmt(Parser *p) {
  u32 loc = p->tok.loc;
  ps_advance(p);
  SwitchCtx *sc = ps_switch_top(p);
  i64 lo = 0, hi = 0;
  bool ok = ps_case_value(p, sc, &lo);
  hi = lo;
  if (ps_accept(p, TOK_ELLIPSIS)) {
    ok = ps_case_value(p, sc, &hi) && ok;
  }
  if (!ps_accept(p, TOK_COLON)) {
    ps_expected_after(p, "':' after 'case'");
  }
  if (sc == NULL) {
    ps_error(p, loc, "'case' statement not in switch statement");
  } else if (ok) {
    i64 *cases = (i64 *)(void *)p->cases.data;
    u32 n = (u32)(p->cases.len / 16);
    bool sg = type_is_signed(&p->tt, sc->type);
    for (u32 k = sc->start; k < n; k++) {
      i64 a = cases[2 * k], b = cases[2 * k + 1];
      bool overlap = sg ? !(hi < a || lo > b) : !((u64)hi < (u64)a || (u64)lo > (u64)b);
      if (overlap) {
        char num[32];
        i64 dup = sg ? (lo > a ? lo : a) : ((u64)lo > (u64)a ? lo : a);
        if (sg) {
          snprintf(num, sizeof(num), "%lld", (long long)dup);
        } else {
          snprintf(num, sizeof(num), "%llu", (unsigned long long)dup);
        }
        ps_error(p, loc, "duplicate case value '%s'", num);
        break;
      }
    }
    i64 pair[2] = {lo, hi};
    BufAppend(&p->cases, pair, sizeof(pair));
    u32 blk = ps_block(p);
    BufAppend(&p->case_blocks, &blk, sizeof(blk));
    ps_place(p, blk);
  }
  if (ps_is(p, TOK_RBRACE)) {
    return; // a label at the end of a block: a C23 extension
  }
  ps_statement(p);
}

static void ps_label_def(Parser *p, u32 name, u32 loc) {
  Label *l = &p->labels[name];
  if (l->defined) {
    ps_error(p, loc, "redefinition of label '%.*s'", PS_NAME(p, name));
    ps_note(p, l->loc, "previous definition is here");
    return;
  }
  if (!l->used) {
    BufAppend(&p->label_ids, &name, sizeof(name));
  }
  l->defined = true;
  l->loc = loc;
}

// A use of a label, by goto or asm goto
static void ps_use_label(Parser *p) {
  u32 name = p->tok.payload;
  Label *l = &p->labels[name];
  if (!l->defined && !l->used) {
    l->loc = p->tok.loc;
    BufAppend(&p->label_ids, &name, sizeof(name));
  }
  l->used = true;
  ps_advance(p);
}

// One of an asm statement's operand lists: [name] "constraint" (expr), ...
// Returns false after an error, which ends the statement as in Clang.
static bool ps_asm_operands(Parser *p) {
  if (ps_is(p, TOK_COLON) || ps_is(p, TOK_SCOPE) || ps_is(p, TOK_RPAREN)) {
    return true; // empty
  }
  for (;;) {
    if (ps_accept(p, TOK_LBRACKET)) {
      if (!ps_is(p, TOK_IDENT)) {
        ps_expected(p, "identifier");
        return false;
      }
      ps_advance(p);
      if (!ps_expect(p, TOK_RBRACKET)) {
        return false;
      }
    }
    if (!ps_is(p, TOK_STRING)) {
      ps_error(p, p->tok.loc, "expected string literal in 'asm'");
      return false;
    }
    while (ps_is(p, TOK_STRING)) {
      ps_advance(p);
    }
    u32 lp = p->tok.loc;
    if (!ps_accept(p, TOK_LPAREN)) {
      ps_error(p, p->tok.loc, "expected '(' after 'asm operand'");
      return false;
    }
    Operand e;
    ps_expr(p, &e);
    if (!ps_accept(p, TOK_RPAREN)) {
      if (e.kind != OK_ERROR) {
        ps_error(p, p->tok.loc, "expected ')'");
        ps_note(p, lp, "to match this '('");
      }
      return false;
    }
    if (e.kind == OK_ERROR) {
      return false;
    }
    if (!ps_accept(p, TOK_COMMA)) {
      return true;
    }
  }
}

static void ps_asm_stmt(Parser *p) {
  ps_advance(p);
  bool is_goto = false;
  while (ps_is_kw(p, ID_VOLATILE) || ps_is_kw(p, ID_INLINE) || ps_is_kw(p, ID_GOTO)) {
    is_goto |= ps_is_kw(p, ID_GOTO);
    ps_advance(p);
  }
  u32 lp = p->tok.loc;
  if (!ps_expect(p, TOK_LPAREN)) {
    ps_skip_until(p, SKIP_SEMI, true);
    return;
  }
  bool ok = true;
  if (!ps_is(p, TOK_STRING)) {
    ps_error(p, p->tok.loc, "expected string literal in 'asm'");
    ok = false;
  }
  while (ps_is(p, TOK_STRING)) {
    ps_advance(p);
  }
  // Outputs, inputs, clobbers, labels, each after a colon
  for (u32 section = 0; ok && section < 4; section++) {
    if (ps_is(p, TOK_SCOPE)) {
      section++; // '::' is two colons, the first with an empty list
      ps_advance(p);
    } else if (!ps_accept(p, TOK_COLON)) {
      break;
    }
    if (section < 2) {
      ok = ps_asm_operands(p);
    } else if (section == 2) {
      while (ps_is(p, TOK_STRING)) {
        while (ps_is(p, TOK_STRING)) {
          ps_advance(p);
        }
        if (!ps_accept(p, TOK_COMMA)) {
          break;
        }
      }
    } else if (is_goto) {
      while (ps_is(p, TOK_IDENT)) {
        ps_use_label(p);
        if (!ps_accept(p, TOK_COMMA)) {
          break;
        }
      }
    }
  }
  if (ok && !ps_accept(p, TOK_RPAREN)) {
    ps_error(p, p->tok.loc, "expected ')'");
    ps_note(p, lp, "to match this '('");
    ok = false;
  }
  if (!ok) {
    ps_skip_until(p, SKIP_RPAREN | SKIP_SEMI, false);
    ps_accept(p, TOK_RPAREN);
    ps_accept(p, TOK_SEMI);
    return;
  }
  if (!ps_accept(p, TOK_SEMI)) {
    ps_expected_after(p, "';' after asm statement");
  }
}

static void ps_return_stmt(Parser *p) {
  u32 loc = p->tok.loc;
  ps_advance(p);
  if (p->in_block) {
    if (!ps_is(p, TOK_SEMI)) {
      Operand e;
      ps_expr(p, &e);
    }
    if (!ps_accept(p, TOK_SEMI)) {
      ps_expected_after(p, "';' after return statement");
    }
    return;
  }
  TypeId ret = p->fn_ret;
  const Decl *fd = p->fn_decl ? ps_decl(p, p->fn_decl) : NULL;
  if (ps_is(p, TOK_SEMI)) {
    if (!type_is_void(ret) && fd != NULL) {
      ps_error(p, loc, "non-void function '%.*s' should return a value", PS_NAME(p, fd->name));
    }
    ps_advance(p);
    ps_gen_return(p, NULL);
    return;
  }
  Operand op;
  ps_expr(p, &op);
  if (op.kind != OK_ERROR) {
    ps_rvalue(p, &op);
    if (type_is_void(ret)) {
      if (!type_is_void(op.type) && !(op.flags & OF_ANY) && fd != NULL) {
        ps_error(p, loc, "void function '%.*s' should not return a value", PS_NAME(p, fd->name));
      }
    } else if (type_is_void(op.type) && !(op.flags & OF_ANY)) {
      if (fd != NULL) {
        ps_error(p, loc, "non-void function '%.*s' should return a value", PS_NAME(p, fd->name));
      }
    } else {
      if (ps_convert(p, &op, ret, CV_RETURN)) {
        ps_gen_return(p, &op);
      }
    }
    if (type_is_void(ret) || type_is_void(op.type)) {
      ps_gen_return(p, NULL);
    }
  } else if (!ps_is(p, TOK_SEMI)) {
    ps_skip_until(p, SKIP_SEMI | SKIP_RBRACE, false);
    ps_accept(p, TOK_SEMI);
    return;
  }
  if (!ps_accept(p, TOK_SEMI)) {
    ps_expected_after(p, "';' after return statement");
  }
}

static void ps_for_stmt(Parser *p) {
  ps_advance(p);
  if (!ps_is(p, TOK_LPAREN)) {
    ps_expected_after(p, "'(' after 'for'");
    ps_skip_until(p, SKIP_SEMI | SKIP_RBRACE, false);
    ps_accept(p, TOK_SEMI);
    return;
  }
  u32 lp = p->tok.loc;
  ps_advance(p);
  ps_scope_push(p, 0);
  if (ps_accept(p, TOK_SEMI)) {
  } else if (ps_starts_decl_stmt(p)) {
    ps_declaration(p, false);
  } else {
    Operand init;
    ps_expr(p, &init);
    if (!ps_accept(p, TOK_SEMI)) {
      if (init.kind != OK_ERROR) {
        ps_expected_after(p, "';' in 'for' statement specifier");
      }
      ps_skip_until(p, SKIP_SEMI | SKIP_RPAREN, false);
      ps_accept(p, TOK_SEMI);
    }
  }
  u32 cond = ps_block(p), inc_b = ps_block(p), body = ps_block(p), end = ps_block(p);
  ps_place(p, cond);
  if (!ps_is(p, TOK_SEMI)) {
    Operand c;
    ps_expr(p, &c);
    ps_condition(p, &c);
    ps_branch(p, &c, body, end);
  } else {
    ps_jump(p, body);
  }
  if (!ps_accept(p, TOK_SEMI)) {
    ps_expected_after(p, "';' in 'for' statement specifier");
    ps_skip_until(p, SKIP_SEMI | SKIP_RPAREN, false);
    ps_accept(p, TOK_SEMI);
  }
  ps_place(p, inc_b);
  if (!ps_is(p, TOK_RPAREN)) {
    Operand inc;
    ps_expr(p, &inc);
  }
  ps_jump(p, cond);
  ps_place(p, body);
  if (!ps_accept(p, TOK_RPAREN)) {
    ps_expected_after(p, "')'");
    ps_note(p, lp, "to match this '('");
    ps_skip_until(p, SKIP_RPAREN | SKIP_LBRACE | SKIP_SEMI, false);
    ps_accept(p, TOK_RPAREN);
  }
  u32 sb = p->brk, sc = p->cont;
  p->brk = end;
  p->cont = inc_b;
  p->loops++;
  p->breaks++;
  ps_scope_push(p, 0);
  ps_statement(p);
  ps_scope_pop(p);
  p->loops--;
  p->breaks--;
  p->brk = sb;
  p->cont = sc;
  ps_jump(p, inc_b);
  ps_place(p, end);
  ps_scope_pop(p);
}

// A statement that starts with a name nothing declares: Clang tries a typo
// correction first, with what it looks for depending on the next token, and
// reads the statement as if the name were what it found
static void ps_stmt_typo(Parser *p) {
  if (!ps_is(p, TOK_IDENT) || ps_lookup(p, p->tok.payload) != 0) {
    return;
  }
  u8 next = ps_peek(p, 1)->kind;
  if (next == TOK_COLON || next == TOK_LPAREN) {
    return; // a label, or a call that declares the function
  }
  u32 name = p->tok.payload;
  u8 tk;
  if (ps_tag_name_kind(p, name, &tk)) {
    return;
  }
  bool types = next == TOK_LBRACKET || next == TOK_IDENT || next == TOK_STAR ||
               next == TOK_AMP || next == TOK_LT;
  bool expr = next == TOK_IDENT || next == TOK_ARROW || next == TOK_DOT;
  bool rest = next == TOK_SEMI || next == TOK_IDENT || next == TOK_LBRACE;
  u32 flags = TY_VALUES | (types ? TY_TYPES | TY_KW_TYPES : 0) | (expr ? TY_KW_EXPR : 0) |
              (rest ? TY_KW_REST : 0) | (next == TOK_ASSIGN ? TY_VARS_ONLY : 0);
  u32 td, kw;
  if (!ps_typo(p, name, p->tok.loc, flags, &td, &kw)) {
    return;
  }
  const char *fix = (const char *)ps_typo_name(p, td, kw);
  if (td != 0 && ps_decl(p, td)->kind == DK_TYPEDEF) {
    ps_error(p, p->tok.loc, "unknown type name '%.*s'; did you mean '%s'?", PS_NAME(p, name), fix);
  } else {
    ps_error(p, p->tok.loc, "use of undeclared identifier '%.*s'; did you mean '%s'?",
             PS_NAME(p, name), fix);
  }
  if (td != 0) {
    p->tok.payload = ps_decl(p, td)->name;
  } else {
    ps_become_kw(p, kw);
  }
}

static void ps_statement(Parser *p) {
  if (p->stop) {
    return;
  }
  ps_stmt_typo(p);
  u32 loc = p->tok.loc;
  switch (p->tok.kind) {
  case TOK_LBRACE:
    ps_compound_stmt(p, true);
    return;
  case TOK_SEMI:
    ps_advance(p);
    return;
  case TOK_IDENT:
    if (ps_peek(p, 1)->kind == TOK_COLON) {
      u32 name = p->tok.payload;
      ps_advance(p);
      ps_advance(p);
      ps_label_def(p, name, loc);
      if (p->emit) {
        ps_place(p, ps_label_block(p, name));
      }
      Attrs a = {0};
      ps_attributes(p, &a);
      if (ps_is(p, TOK_RBRACE)) {
        return; // a C23 extension
      }
      if (ps_starts_decl_stmt(p)) {
        ps_declaration(p, false); // a C23 extension
        return;
      }
      ps_statement(p);
      return;
    }
    break;
  case PS_TOK_KW:
    switch (p->tok.aux) {
    case ID_IF: {
      ps_advance(p);
      Operand c;
      if (!ps_paren_cond(p, &c, "if")) {
        return;
      }
      ps_condition(p, &c);
      u32 tb = ps_block(p), eb = ps_block(p);
      ps_branch(p, &c, tb, eb);
      ps_place(p, tb);
      ps_scope_push(p, 0);
      ps_statement(p);
      ps_scope_pop(p);
      if (ps_accept_kw(p, ID_ELSE)) {
        u32 end = ps_block(p);
        ps_jump(p, end);
        ps_place(p, eb);
        ps_scope_push(p, 0);
        ps_statement(p);
        ps_scope_pop(p);
        ps_place(p, end);
      } else {
        ps_place(p, eb);
      }
      return;
    }
    case ID_WHILE: {
      ps_advance(p);
      u32 cond = ps_block(p), body = ps_block(p), end = ps_block(p);
      ps_place(p, cond);
      Operand c;
      if (!ps_paren_cond(p, &c, "while")) {
        return;
      }
      ps_condition(p, &c);
      ps_branch(p, &c, body, end);
      ps_place(p, body);
      u32 sb = p->brk, sc = p->cont;
      p->brk = end;
      p->cont = cond;
      p->loops++;
      p->breaks++;
      ps_scope_push(p, 0);
      ps_statement(p);
      ps_scope_pop(p);
      p->loops--;
      p->breaks--;
      p->brk = sb;
      p->cont = sc;
      ps_jump(p, cond);
      ps_place(p, end);
      return;
    }
    case ID_DO: {
      ps_advance(p);
      u32 body = ps_block(p), cond = ps_block(p), end = ps_block(p);
      ps_place(p, body);
      u32 sb = p->brk, sc = p->cont;
      p->brk = end;
      p->cont = cond;
      p->loops++;
      p->breaks++;
      ps_scope_push(p, 0);
      ps_statement(p);
      ps_scope_pop(p);
      p->loops--;
      p->breaks--;
      p->brk = sb;
      p->cont = sc;
      ps_place(p, cond);
      if (!ps_accept_kw(p, ID_WHILE)) {
        ps_expected(p, "'while' in do/while loop");
        ps_skip_until(p, SKIP_SEMI | SKIP_RBRACE, false);
        ps_accept(p, TOK_SEMI);
        return;
      }
      Operand c;
      if (!ps_paren_cond(p, &c, "while")) {
        return;
      }
      ps_condition(p, &c);
      ps_branch(p, &c, body, end);
      ps_place(p, end);
      if (!ps_accept(p, TOK_SEMI)) {
        ps_expected_after(p, "';' after do/while statement");
      }
      return;
    }
    case ID_FOR:
      ps_for_stmt(p);
      return;
    case ID_SWITCH:
      ps_switch_stmt(p);
      return;
    case ID_CASE:
      ps_case_stmt(p);
      return;
    case ID_DEFAULT: {
      ps_advance(p);
      if (!ps_accept(p, TOK_COLON)) {
        ps_expected_after(p, "':' after 'default'");
      }
      SwitchCtx *sc = ps_switch_top(p);
      if (sc == NULL) {
        ps_error(p, loc, "'default' statement not in switch statement");
      } else if (sc->has_default) {
        ps_error(p, loc, "multiple default labels in one switch");
      } else {
        sc->has_default = true;
        sc->dflt = ps_block(p);
        ps_place(p, sc->dflt);
      }
      if (ps_is(p, TOK_RBRACE)) {
        return;
      }
      ps_statement(p);
      return;
    }
    case ID_GOTO: {
      ps_advance(p);
      if (ps_accept(p, TOK_STAR)) {
        Operand e;
        ps_expr(p, &e);
        if (e.kind != OK_ERROR && p->emit) {
          ps_rvalue(p, &e);
          ps_e(p, IR_IJMP, IR_VOID, 0, ps_val(p, &e), 0);
        }
      } else if (ps_is(p, TOK_IDENT)) {
        u32 name = p->tok.payload;
        ps_use_label(p);
        if (p->emit) {
          ir_br(&p->ir, ps_label_block(p, name));
        }
      } else {
        ps_expected(p, "identifier");
        ps_skip_until(p, SKIP_SEMI | SKIP_RBRACE, false);
        ps_accept(p, TOK_SEMI);
        return;
      }
      if (!ps_accept(p, TOK_SEMI)) {
        ps_expected_after(p, "';' after goto statement");
      }
      return;
    }
    case ID_CONTINUE:
      ps_advance(p);
      if (p->loops == 0) {
        ps_error(p, loc, "'continue' statement not in loop statement");
      } else {
        ps_jump(p, p->cont);
      }
      if (!ps_accept(p, TOK_SEMI)) {
        ps_expected_after(p, "';' after continue statement");
      }
      return;
    case ID_BREAK:
      ps_advance(p);
      if (p->breaks == 0) {
        ps_error(p, loc, "'break' statement not in loop or switch statement");
      } else {
        ps_jump(p, p->brk);
      }
      if (!ps_accept(p, TOK_SEMI)) {
        ps_expected_after(p, "';' after break statement");
      }
      return;
    case ID_RETURN:
      ps_return_stmt(p);
      return;
    case ID_ASM:
      ps_asm_stmt(p);
      return;
    case ID___LABEL__:
      ps_advance(p);
      ps_skip_until(p, SKIP_SEMI, true);
      return;
    case ID_ELSE:
      ps_error(p, loc, "expected expression");
      ps_advance(p);
      return;
    default:
      break;
    }
    break;
  default:
    break;
  }
  if (ps_starts_decl_stmt(p)) {
    ps_declaration(p, false);
    return;
  }
  ps_expr_stmt(p);
}

static void ps_compound_stmt(Parser *p, bool new_scope) {
  u32 lb = p->tok.loc;
  ps_advance(p); // {
  if (new_scope) {
    ps_scope_push(p, 0);
  }
  while (!ps_is(p, TOK_RBRACE) && !ps_is(p, PP_TOK_EOF) && !p->stop) {
    ps_stmt_typo(p);
    if (ps_starts_decl_stmt(p)) {
      // Not a label: ps_starts_decl_stmt says no to an identifier and :
      ps_declaration(p, false);
      if (p->stmt_expr_depth > 0) {
        ps_op_rval(&p->stmt_expr_last, T_VOID);
      }
    } else {
      if (p->stmt_expr_depth > 0) {
        ps_op_rval(&p->stmt_expr_last, T_VOID);
        p->stmt_expr_last.flags = 0;
      }
      ps_statement(p);
    }
  }
  if (new_scope) {
    ps_scope_pop(p);
  }
  if (!ps_accept(p, TOK_RBRACE)) {
    if (!p->stop) {
      ps_expected(p, "'}'");
      ps_note(p, lb, "to match this '{'");
    }
  }
}

// --------------------------------------
// Translation units

static struct {
  PlatformMutex mutex;
  Parser *free[256];
  u32 count;
} ps_pool;

static void ps_global_init(void) { platform_mutex_init(&ps_pool.mutex); }

static Parser *ps_acquire(void) {
  platform_mutex_lock(&ps_pool.mutex);
  Parser *p = ps_pool.count > 0 ? ps_pool.free[--ps_pool.count] : NULL;
  platform_mutex_unlock(&ps_pool.mutex);
  if (p != NULL) {
    return p;
  }
  p = calloc(1, sizeof(Parser));
  if (p == NULL) {
    return NULL;
  }
  u64 names = (u64)IDENT_MAX * sizeof(u32);
  u64 labels = (u64)IDENT_MAX * sizeof(Label);
  p->ord = platform_reserve(names);
  p->tags = platform_reserve(names);
  p->labels = platform_reserve(labels);
  if (p->ord == NULL || p->tags == NULL || p->labels == NULL ||
      !platform_commit(p->ord, names) || !platform_commit(p->tags, names) ||
      !platform_commit(p->labels, labels)) {
    return NULL;
  }
  Buf *bufs[] = {&p->decls,  &p->tagbs,    &p->undo,    &p->scopes,
                 &p->label_ids, &p->params, &p->derivs, &p->drafts,
                 &p->cases,  &p->switches, &p->strings, &p->scratch,
                 &p->builtin_names, &p->implicits, &p->str_parts, &p->wide_consts};
  for (u32 i = 0; i < LEX_COUNT(bufs); i++) {
    BufInit(bufs[i], PS_BUF_RESERVE);
  }
  Buf *gen[] = {&p->sym_names, &p->call_args,   &p->call_words, &p->data,
                &p->data_relocs, &p->tentatives, &p->label_syms, &p->case_blocks,
                &p->asm_label};
  for (u32 i = 0; i < LEX_COUNT(gen); i++) {
    BufInit(gen[i], PS_GEN_RESERVE);
  }
  p->syms = platform_reserve(names);
  if (p->syms == NULL || !platform_commit(p->syms, names)) {
    return NULL;
  }
  ir_init(&p->ir);
  a64_init(&p->a64);
  obj_init(&p->own_obj);
  types_init(&p->tt, &TARGET_ARM64_DARWIN);
  p->batch = calloc(PS_BATCH, sizeof(PPToken));
  return p;
}

static void ps_release(Parser *p) {
  platform_mutex_lock(&ps_pool.mutex);
  if (ps_pool.count < LEX_COUNT(ps_pool.free)) {
    ps_pool.free[ps_pool.count++] = p;
  }
  platform_mutex_unlock(&ps_pool.mutex);
}

// Clears the name tables for the next unit
static void ps_unit_end(Parser *p) {
  while (p->scopes.len > 0) {
    ps_scope_pop(p);
  }
  const Undo *u = (const Undo *)(void *)p->undo.data;
  for (u32 k = (u32)(p->undo.len / sizeof(Undo)); k-- > 0;) {
    u32 *table = u[k].ns == 0 ? p->ord : p->tags;
    table[u[k].name] = 0;
  }
  const u32 *bn = (const u32 *)(void *)p->builtin_names.data;
  for (u32 k = 0; k < (u32)(p->builtin_names.len / 4); k++) {
    p->ord[bn[k]] = 0;
  }
  ps_resolve_labels(p);
}

// Tentative definitions whose types were never completed
static void ps_check_tentative(Parser *p) {
  u32 n = (u32)(p->decls.len / sizeof(Decl));
  char b[200];
  for (u32 k = 1; k < n; k++) {
    Decl *d = ps_decl(p, k);
    if ((d->flags & DF_TENTATIVE) && !(d->flags & DF_DEFINED) &&
        !type_is_complete(&p->tt, d->type) && p->ord[d->name] == k) {
      ps_error(p, d->loc, "tentative definition has type '%s' that is never completed",
               ps_type_str(p, d->type, b, sizeof(b)));
    }
  }
}

// The typedefs Clang declares before any source
static void ps_builtin_typedef(Parser *p, u32 id, TypeId t) {
  Decl d = {.name = id, .type = t, .kind = DK_TYPEDEF, .depth = 0};
  ps_bind(p, 0, id, ps_new_decl(p, d));
}

static void ps_builtin_typedefs(Parser *p) {
  ps_builtin_typedef(p, ID___BUILTIN_VA_LIST, type_pointer(&p->tt, T_CHAR));
  ps_builtin_typedef(p, ID___BUILTIN_MS_VA_LIST, type_pointer(&p->tt, T_CHAR));
  ps_builtin_typedef(p, ID___INT128_T, T_INT128);
  ps_builtin_typedef(p, ID___UINT128_T, T_UINT128);
}

// Parses and checks the unit pp is set up for. Diagnostics go to pp->diag.
static void ps_unit(Parser *p, PP *pp, bool timed) {
  p->pp = pp;
  p->timed = timed;
  p->pp_ns = 0;
  p->batch_pos = p->batch_len = 0;
  p->batch_eof = false;
  p->last_dropped = false;
  p->target = &TARGET_ARM64_DARWIN;
  p->idents = pp->idents;
  p->dialect = pp->opt->dialect;
  lex_keywords(p->dialect, &p->kw);
  p->lits = lit_config(p->dialect);
  types_reset(&p->tt);
  Buf *bufs[] = {&p->decls,  &p->tagbs,    &p->undo,    &p->scopes,
                 &p->label_ids, &p->params, &p->derivs, &p->drafts,
                 &p->cases,  &p->switches, &p->strings, &p->scratch,
                 &p->builtin_names, &p->implicits, &p->str_parts, &p->wide_consts};
  for (u32 i = 0; i < LEX_COUNT(bufs); i++) {
    BufReset(bufs[i]);
  }
  // The object, when there is one to make
  const u32 *sn = (const u32 *)(void *)p->sym_names.data;
  for (u32 k = 0; k < (u32)(p->sym_names.len / 4); k++) {
    p->syms[sn[k]] = 0;
  }
  Buf *gen[] = {&p->sym_names, &p->call_args,   &p->call_words, &p->data,
                &p->data_relocs, &p->tentatives, &p->label_syms, &p->case_blocks,
                &p->asm_label};
  for (u32 i = 0; i < LEX_COUNT(gen); i++) {
    BufReset(gen[i]);
  }
  if (p->obj != NULL) {
    obj_reset(p->obj);
  }
  p->emit = p->gen_fn = false;
  p->tlv_boot = 0;
  memset(p->rt_syms, 0, sizeof(p->rt_syms));
  p->tls_def = false;
  memset(&p->init, 0, sizeof(p->init));
  p->brk = p->cont = 0;
  Decl none = {0};
  ps_new_decl(p, none);
  TagBind tnone = {0};
  BufAppend(&p->tagbs, &tnone, sizeof(tnone));
  p->look_head = p->look_count = 0;
  p->stop = false;
  p->errors = 0;
  p->depth = 0;
  p->fn_ret = T_INT;
  p->fn_decl = 0;
  p->in_fn = false;
  p->in_block = false;
  p->loops = p->breaks = 0;
  p->pack = 0;
  p->pack_depth = 0;
  p->stmt_expr_depth = 0;
  p->maybe_cast = false;
  p->typos = 0;
  p->typo_failed = UINT32_MAX;
  memset(&p->prev, 0, sizeof(p->prev));
  p->prev.kind = PP_TOK_EOF;
  ps_builtin_typedefs(p);
  ps_fetch(p, &p->tok);
  while (!ps_is(p, PP_TOK_EOF) && !p->stop) {
    u32 loc = p->tok.loc;
    if (ps_accept(p, TOK_SEMI)) {
      continue; // an extra ;, which Clang warns about
    }
    if (ps_is(p, TOK_RBRACE)) {
      ps_error(p, loc, "extraneous closing brace ('}')");
      ps_advance(p);
      continue;
    }
    if (ps_is_kw(p, ID_ASM)) {
      ps_advance(p);
      if (ps_expect(p, TOK_LPAREN)) {
        ps_skip_until(p, SKIP_RPAREN, true);
      }
      if (!ps_accept(p, TOK_SEMI)) {
        ps_expected_after(p, "';' after top-level asm block");
      }
      continue;
    }
    ps_declaration(p, true);
  }
  if (!p->stop) {
    ps_check_tentative(p);
    ps_gen_unit_end(p);
  }
  ps_unit_end(p);
}
