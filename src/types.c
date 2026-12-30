/*
 * types.c holds C types and the target's data model, for one translation unit.
 *
 * Type ids
 *
 * A type is a 32-bit id: the index of its record in the type table, shifted
 * left by 3, with const, volatile and restrict in the low 3 bits, so a
 * qualified type costs nothing to make and an unqualified one is a mask
 * away. The basic types take the first indices, in TypeKind order, so int is
 * a constant and needs no lookup.
 *
 * Pointer, array, function, vector, atomic and complex types are interned:
 * two that are built the same way share an id, so most compatibility tests
 * are one comparison. Structs, unions and enums are nominal: each definition
 * is a new type, made when its tag is first seen and completed in place.
 *
 * Records
 *
 * A type record is 16 bytes: kind, flags, log2 of the alignment, a spare
 * byte, the size, a base type and an extra word. What base and extra hold
 * depends on the kind:
 *
 *   pointer, atomic, complex   base: the pointee or the underlying type
 *   array                      base: the element; extra: the length
 *   vector                     base: the element; extra: the element count
 *   function                   base: the return type; extra: its parameter
 *                              list, a count then the types, in params
 *   struct, union, enum        base: an enum's underlying type; extra: an
 *                              index in tags, which holds the name, where it
 *                              was declared and a record's fields
 *
 * Sizes of 4 GiB or more do not fit the size field: the type is marked big
 * and its size and length are in a side table.
 *
 * Fields
 *
 * A struct's or union's members are a range of the flat field array, 16
 * bytes each: name, type, byte offset, bit offset and width for bit-fields,
 * and flags. An anonymous struct or union member is a field with no name,
 * whose own fields are searched by name lookups.
 *
 * Layout
 *
 * Records are laid out as Clang lays them out for the target, which for
 * arm64 macOS is the System V rule with AAPCS64's sizes: each bit-field goes
 * at the next bit where it fits in an aligned unit of its declared type, and
 * packed, aligned and #pragma pack adjust the alignments.
 */

// --------------------------------------
// Ids and kinds

typedef u32 TypeId;

#define TQ_CONST 1u
#define TQ_VOLATILE 2u
#define TQ_RESTRICT 4u
#define TQ_MASK 7u
#define TY_SHIFT 3

#define TY_INDEX(t) ((t) >> TY_SHIFT)
#define TY_UNQUAL(t) ((t) & ~TQ_MASK)
#define TY_QUALS(t) ((t) & TQ_MASK)
#define TY_ID(index) ((TypeId)(index) << TY_SHIFT)

typedef enum {
  TY_VOID,
  TY_BOOL,
  TY_CHAR,
  TY_SCHAR,
  TY_UCHAR,
  TY_SHORT,
  TY_USHORT,
  TY_INT,
  TY_UINT,
  TY_LONG,
  TY_ULONG,
  TY_LLONG,
  TY_ULLONG,
  TY_INT128,
  TY_UINT128,
  TY_FLOAT16,
  TY_BF16,
  TY_FLOAT,
  TY_DOUBLE,
  TY_LDOUBLE,
  TY_NULLPTR, // C23's nullptr_t
  TY_BASIC_COUNT,
  TY_COMPLEX = TY_BASIC_COUNT,
  TY_POINTER,
  TY_ARRAY,
  TY_FUNC,
  TY_STRUCT,
  TY_UNION,
  TY_ENUM,
  TY_ATOMIC,
  TY_VECTOR,
  TY_KIND_COUNT,
} TypeKind;

// The basic types' ids
#define T_VOID TY_ID(TY_VOID)
#define T_BOOL TY_ID(TY_BOOL)
#define T_CHAR TY_ID(TY_CHAR)
#define T_SCHAR TY_ID(TY_SCHAR)
#define T_UCHAR TY_ID(TY_UCHAR)
#define T_SHORT TY_ID(TY_SHORT)
#define T_USHORT TY_ID(TY_USHORT)
#define T_INT TY_ID(TY_INT)
#define T_UINT TY_ID(TY_UINT)
#define T_LONG TY_ID(TY_LONG)
#define T_ULONG TY_ID(TY_ULONG)
#define T_LLONG TY_ID(TY_LLONG)
#define T_ULLONG TY_ID(TY_ULLONG)
#define T_INT128 TY_ID(TY_INT128)
#define T_UINT128 TY_ID(TY_UINT128)
#define T_FLOAT16 TY_ID(TY_FLOAT16)
#define T_BF16 TY_ID(TY_BF16)
#define T_FLOAT TY_ID(TY_FLOAT)
#define T_DOUBLE TY_ID(TY_DOUBLE)
#define T_LDOUBLE TY_ID(TY_LDOUBLE)
#define T_NULLPTR TY_ID(TY_NULLPTR)

enum {
  TF_COMPLETE = 1 << 0, // a record or enum defined, an array with a length
  TF_VARIADIC = 1 << 1, // a function with ...
  TF_PROTO = 1 << 2,    // a function with a prototype
  TF_VLA = 1 << 3,      // an array whose length is not a constant
  TF_BIG = 1 << 4,      // size and length are in the side table
  TF_FLEX = 1 << 5,     // a record ending in a flexible array member
  TF_CONST_MEMBER = 1 << 6, // a record with a const member, at any depth
  TF_STAR = 1 << 7,     // an array [*]
};

typedef struct {
  u8 kind;
  u8 flags;
  u8 align_log2;
  u8 spare;
  u32 size;
  u32 base;
  u32 extra;
} Type;

_Static_assert(sizeof(Type) == 16, "a type record is 16 bytes");

enum {
  FF_BITFIELD = 1 << 0,
  FF_ANON = 1 << 1, // an anonymous struct or union member
  FF_INVALID = 1 << 2, // its type had an error: uses of it say nothing more
};

typedef struct {
  u32 name; // identifier id, or 0, which no member can have: it is a keyword
  TypeId type;
  u32 offset; // bytes
  u8 bit_offset;
  u8 bit_width;
  u16 flags;
} Field;

_Static_assert(sizeof(Field) == 16, "a field record is 16 bytes");

// What a struct, union or enum type knows beyond its type record
typedef struct {
  u32 name; // the tag, or 0
  u32 loc;  // where it was first declared
  u32 def_loc; // where it was defined, or 0
  u32 field_start;
  u32 field_count;
} TagInfo;

// --------------------------------------
// Target

typedef struct {
  u8 size[TY_BASIC_COUNT];
  u8 align[TY_BASIC_COUNT];
  u8 pointer_size;
  u8 pointer_align;
  u8 max_align;        // __attribute__((aligned)) with no argument
  bool char_signed;
  TypeId size_type;    // size_t
  TypeId ptrdiff_type; // ptrdiff_t
  TypeId wchar_type;   // wchar_t
  TypeId char16_type;
  TypeId char32_type;
  TypeId intmax_type;
} Target;

// arm64 macOS, as Clang describes it: long double is double, and plain char
// is signed
static const Target TARGET_ARM64_DARWIN = {
    .size = {[TY_VOID] = 1,    [TY_BOOL] = 1,    [TY_CHAR] = 1,
             [TY_SCHAR] = 1,   [TY_UCHAR] = 1,   [TY_SHORT] = 2,
             [TY_USHORT] = 2,  [TY_INT] = 4,     [TY_UINT] = 4,
             [TY_LONG] = 8,    [TY_ULONG] = 8,   [TY_LLONG] = 8,
             [TY_ULLONG] = 8,  [TY_INT128] = 16, [TY_UINT128] = 16,
             [TY_FLOAT16] = 2, [TY_BF16] = 2,    [TY_FLOAT] = 4,
             [TY_DOUBLE] = 8,  [TY_LDOUBLE] = 8, [TY_NULLPTR] = 8},
    .align = {[TY_VOID] = 1,    [TY_BOOL] = 1,    [TY_CHAR] = 1,
              [TY_SCHAR] = 1,   [TY_UCHAR] = 1,   [TY_SHORT] = 2,
              [TY_USHORT] = 2,  [TY_INT] = 4,     [TY_UINT] = 4,
              [TY_LONG] = 8,    [TY_ULONG] = 8,   [TY_LLONG] = 8,
              [TY_ULLONG] = 8,  [TY_INT128] = 16, [TY_UINT128] = 16,
              [TY_FLOAT16] = 2, [TY_BF16] = 2,    [TY_FLOAT] = 4,
              [TY_DOUBLE] = 8,  [TY_LDOUBLE] = 8, [TY_NULLPTR] = 8},
    .pointer_size = 8,
    .pointer_align = 8,
    .max_align = 16,
    .char_signed = true,
    .size_type = T_ULONG,
    .ptrdiff_type = T_LONG,
    .wchar_type = T_INT,
    .char16_type = T_USHORT,
    .char32_type = T_UINT,
    .intmax_type = T_LONG,
};

// --------------------------------------
// The table

#define TYPES_RESERVE ((u64)1 << 32)

typedef struct {
  const Target *target;
  Buf types;  // Type
  Buf params; // u32: a count, then that many parameter types
  Buf fields; // Field
  Buf tags;   // TagInfo
  Buf bigs;   // u64 pairs: size, then length, of big types
  u32 *slots; // interning: type index + 1, or 0
  u32 slot_cap;
  u32 interned;
  Arena *slot_arena;
} TypeTable;

static inline Type *type_rec(const TypeTable *tt, TypeId t) {
  return &((Type *)(void *)tt->types.data)[TY_INDEX(t)];
}

static inline u8 type_kind(const TypeTable *tt, TypeId t) {
  return type_rec(tt, t)->kind;
}

static inline TagInfo *type_tag(const TypeTable *tt, TypeId t) {
  return &((TagInfo *)(void *)tt->tags.data)[type_rec(tt, t)->extra];
}

static inline Field *type_fields(const TypeTable *tt) {
  return (Field *)(void *)tt->fields.data;
}

static inline const u32 *type_params(const TypeTable *tt, TypeId fn) {
  return (const u32 *)(void *)tt->params.data + type_rec(tt, fn)->extra;
}

static u32 types_hash(u32 kind, u32 base, u32 extra, u32 flags) {
  u64 h = ((u64)kind << 56) ^ ((u64)flags << 48) ^ ((u64)base << 20) ^ extra;
  h *= 0x9E3779B97F4A7C15ull;
  return (u32)(h >> 32);
}

static void types_slots_init(TypeTable *tt, u32 cap) {
  tt->slot_cap = cap;
  tt->slots = ArenaPush(tt->slot_arena, (u64)cap * 4, 64);
  memset(tt->slots, 0, (u64)cap * 4);
}

static u32 types_type_hash(const TypeTable *tt, const Type *r) {
  u32 h = types_hash(r->kind, r->base, r->extra, r->flags);
  if (r->kind == TY_FUNC) {
    const u32 *p = (const u32 *)(void *)tt->params.data + r->extra;
    h = types_hash(r->kind, r->base, p[0], r->flags);
    for (u32 i = 1; i <= p[0]; i++) {
      h = (h ^ p[i]) * 0x01000193u;
    }
  }
  return h;
}

static void types_grow(TypeTable *tt) {
  u32 old_cap = tt->slot_cap;
  u32 *old = tt->slots;
  types_slots_init(tt, old_cap * 2);
  for (u32 i = 0; i < old_cap; i++) {
    if (old[i] != 0) {
      const Type *r = &((Type *)(void *)tt->types.data)[old[i] - 1];
      u32 j = types_type_hash(tt, r) & (tt->slot_cap - 1);
      while (tt->slots[j] != 0) {
        j = (j + 1) & (tt->slot_cap - 1);
      }
      tt->slots[j] = old[i];
    }
  }
}

static TypeId types_push(TypeTable *tt, Type r) {
  u32 index = (u32)(tt->types.len / sizeof(Type));
  BufAppend(&tt->types, &r, sizeof(r));
  return TY_ID(index);
}

static bool types_same_params(const TypeTable *tt, const Type *a, const u32 *p) {
  const u32 *q = (const u32 *)(void *)tt->params.data + a->extra;
  if (q[0] != p[0]) {
    return false;
  }
  return memcmp(q + 1, p + 1, (u64)p[0] * 4) == 0;
}

// The interned type made of r, made if new. A function's r.extra is the
// index of a parameter list just appended to params, which is dropped again
// if the type exists.
static TypeId types_intern(TypeTable *tt, Type r) {
  if (tt->interned * 2 >= tt->slot_cap) {
    types_grow(tt);
  }
  const u32 *params = NULL;
  if (r.kind == TY_FUNC) {
    params = (const u32 *)(void *)tt->params.data + r.extra;
  }
  u32 h = types_type_hash(tt, &r);
  u32 mask = tt->slot_cap - 1;
  for (u32 j = h & mask;; j = (j + 1) & mask) {
    u32 s = tt->slots[j];
    if (s == 0) {
      TypeId t = types_push(tt, r);
      tt->slots[j] = TY_INDEX(t) + 1;
      tt->interned++;
      return t;
    }
    const Type *e = &((Type *)(void *)tt->types.data)[s - 1];
    if (e->kind != r.kind || e->base != r.base || e->flags != r.flags) {
      continue;
    }
    if (r.kind == TY_FUNC) {
      if (types_same_params(tt, e, params)) {
        tt->params.len = (u64)r.extra * 4; // drop the copy
        return TY_ID(s - 1);
      }
    } else if (e->extra == r.extra) {
      return TY_ID(s - 1);
    }
  }
}

static void types_init(TypeTable *tt, const Target *target) {
  tt->target = target;
  BufInit(&tt->types, TYPES_RESERVE);
  BufInit(&tt->params, TYPES_RESERVE);
  BufInit(&tt->fields, TYPES_RESERVE);
  BufInit(&tt->tags, TYPES_RESERVE);
  BufInit(&tt->bigs, TYPES_RESERVE);
  tt->slot_arena = ArenaNew(TYPES_RESERVE);
}

// Empties the table for a new translation unit, keeping its memory
static void types_reset(TypeTable *tt) {
  BufReset(&tt->types);
  BufReset(&tt->params);
  BufReset(&tt->fields);
  BufReset(&tt->tags);
  BufReset(&tt->bigs);
  ArenaPopTo(tt->slot_arena, 0);
  tt->interned = 0;
  types_slots_init(tt, 1024);
  for (u32 k = 0; k < TY_BASIC_COUNT; k++) {
    u8 size = tt->target->size[k];
    u8 align = tt->target->align[k];
    types_push(tt, (Type){.kind = (u8)k,
                          .flags = k == TY_VOID ? 0 : TF_COMPLETE,
                          .align_log2 = (u8)bits_ctz64(align),
                          .size = size});
  }
  // Index 0 of tags and params is never used, so 0 can mean none
  TagInfo none = {0};
  BufAppend(&tt->tags, &none, sizeof(none));
  u32 zero = 0;
  BufAppend(&tt->params, &zero, 4);
  u64 pair[2] = {0, 0};
  BufAppend(&tt->bigs, pair, sizeof(pair));
}

// --------------------------------------
// Making types

static TypeId type_pointer(TypeTable *tt, TypeId to) {
  return types_intern(tt, (Type){.kind = TY_POINTER,
                                 .flags = TF_COMPLETE,
                                 .align_log2 = (u8)bits_ctz64(
                                     tt->target->pointer_align),
                                 .size = tt->target->pointer_size,
                                 .base = to});
}

static u64 type_size(const TypeTable *tt, TypeId t);
static u32 type_align(const TypeTable *tt, TypeId t);

// T[length], or T[] when length is UINT64_MAX, or a variable length array
static TypeId type_array(TypeTable *tt, TypeId elem, u64 length, u8 flags) {
  Type r = {.kind = TY_ARRAY,
            .flags = flags,
            .align_log2 = (u8)bits_ctz64(type_align(tt, elem)),
            .base = elem};
  if (length != UINT64_MAX && !(flags & TF_VLA)) {
    r.flags |= TF_COMPLETE;
    u64 size = length * type_size(tt, elem);
    if (length > UINT32_MAX || size > UINT32_MAX) {
      // Looking for an equal big array finds the same side-table entry
      u32 n = (u32)(tt->bigs.len / 16);
      const u64 *b = (const u64 *)(void *)tt->bigs.data;
      u32 found = 0;
      for (u32 k = 1; k < n; k++) {
        if (b[2 * k] == size && b[2 * k + 1] == length) {
          found = k;
          break;
        }
      }
      if (found == 0) {
        u64 pair[2] = {size, length};
        found = n;
        BufAppend(&tt->bigs, pair, sizeof(pair));
      }
      r.flags |= TF_BIG;
      r.size = found;
      r.extra = found;
    } else {
      r.size = (u32)size;
      r.extra = (u32)length;
    }
  }
  return types_intern(tt, r);
}

static TypeId type_complex(TypeTable *tt, TypeId real) {
  u32 size = (u32)type_size(tt, real) * 2;
  return types_intern(tt, (Type){.kind = TY_COMPLEX,
                                 .flags = TF_COMPLETE,
                                 .align_log2 = (u8)bits_ctz64(type_align(tt, real)),
                                 .size = size,
                                 .base = real});
}

static TypeId type_vector(TypeTable *tt, TypeId elem, u32 count) {
  u32 size = (u32)type_size(tt, elem) * count;
  u32 align = size == 0 ? 1 : (u32)1 << bits_msb64(size);
  if (align > 16) {
    align = 16;
  }
  return types_intern(tt, (Type){.kind = TY_VECTOR,
                                 .flags = TF_COMPLETE,
                                 .align_log2 = (u8)bits_ctz64(align),
                                 .size = size,
                                 .base = elem,
                                 .extra = count});
}

// _Atomic(T): Clang gives an atomic type of 1, 2, 4, 8 or 16 bytes an
// alignment equal to its size
static TypeId type_atomic(TypeTable *tt, TypeId t) {
  u64 size = type_size(tt, t);
  u32 align = type_align(tt, t);
  if (size <= 16 && (size & (size - 1)) == 0 && size > align) {
    align = (u32)size;
  }
  Type *b = type_rec(tt, t);
  return types_intern(tt, (Type){.kind = TY_ATOMIC,
                                 .flags = b->flags & TF_COMPLETE,
                                 .align_log2 = (u8)bits_ctz64(align),
                                 .size = (u32)size,
                                 .base = TY_UNQUAL(t)});
}

// A function type returning ret, with n parameters of types params
static TypeId type_func(TypeTable *tt, TypeId ret, const TypeId *params,
                        u32 n, bool proto, bool variadic) {
  u32 at = (u32)(tt->params.len / 4);
  BufAppend(&tt->params, &n, 4);
  BufAppend(&tt->params, params, (u64)n * 4);
  return types_intern(tt, (Type){.kind = TY_FUNC,
                                 .flags = (u8)((proto ? TF_PROTO : 0) |
                                               (variadic ? TF_VARIADIC : 0) |
                                               TF_COMPLETE),
                                 .align_log2 = 0,
                                 .size = 1,
                                 .base = ret,
                                 .extra = at});
}

// A new struct, union or enum, incomplete
static TypeId type_tagged(TypeTable *tt, u8 kind, u32 name, u32 loc) {
  u32 tag = (u32)(tt->tags.len / sizeof(TagInfo));
  TagInfo info = {.name = name, .loc = loc};
  BufAppend(&tt->tags, &info, sizeof(info));
  return types_push(tt, (Type){.kind = kind,
                               .align_log2 = 0,
                               .size = 0,
                               .base = kind == TY_ENUM ? T_UINT : 0,
                               .extra = tag});
}

// --------------------------------------
// Questions about types

static inline TypeId type_base(const TypeTable *tt, TypeId t) {
  return type_rec(tt, t)->base;
}

static u64 type_size(const TypeTable *tt, TypeId t) {
  const Type *r = type_rec(tt, t);
  if (r->flags & TF_BIG) {
    return ((const u64 *)(void *)tt->bigs.data)[2 * r->size];
  }
  return r->size;
}

static u64 type_array_length(const TypeTable *tt, TypeId t) {
  const Type *r = type_rec(tt, t);
  if (r->flags & TF_BIG) {
    return ((const u64 *)(void *)tt->bigs.data)[2 * r->extra + 1];
  }
  return r->extra;
}

static u32 type_align(const TypeTable *tt, TypeId t) {
  return (u32)1 << type_rec(tt, t)->align_log2;
}

static inline bool type_is_complete(const TypeTable *tt, TypeId t) {
  return (type_rec(tt, t)->flags & TF_COMPLETE) != 0;
}

// t with quals added; qualifying an array qualifies its elements
static TypeId type_qualify(TypeTable *tt, TypeId t, u32 quals) {
  if (quals == 0) {
    return t;
  }
  const Type *r = type_rec(tt, t);
  if (r->kind != TY_ARRAY) {
    return t | quals;
  }
  u8 flags = r->flags & (TF_VLA | TF_STAR);
  u64 length = (r->flags & TF_COMPLETE) ? type_array_length(tt, t) : UINT64_MAX;
  TypeId elem = type_qualify(tt, r->base, quals);
  return type_array(tt, elem, length, flags) | TY_QUALS(t);
}

static inline bool type_is_integer_kind(u8 k) {
  return k >= TY_BOOL && k <= TY_UINT128;
}

static inline bool type_is_float_kind(u8 k) {
  return k >= TY_FLOAT16 && k <= TY_LDOUBLE;
}

static bool type_is_integer(const TypeTable *tt, TypeId t) {
  u8 k = type_kind(tt, t);
  return type_is_integer_kind(k) || k == TY_ENUM;
}

static bool type_is_real_float(const TypeTable *tt, TypeId t) {
  return type_is_float_kind(type_kind(tt, t));
}

static bool type_is_arith(const TypeTable *tt, TypeId t) {
  u8 k = type_kind(tt, t);
  return type_is_integer_kind(k) || type_is_float_kind(k) || k == TY_ENUM ||
         k == TY_COMPLEX;
}

static bool type_is_scalar(const TypeTable *tt, TypeId t) {
  u8 k = type_kind(tt, t);
  return type_is_arith(tt, t) || k == TY_POINTER || k == TY_NULLPTR;
}

static inline bool type_is_pointer(const TypeTable *tt, TypeId t) {
  return type_kind(tt, t) == TY_POINTER;
}

static inline bool type_is_record(const TypeTable *tt, TypeId t) {
  u8 k = type_kind(tt, t);
  return k == TY_STRUCT || k == TY_UNION;
}

static inline bool type_is_void(TypeId t) { return TY_UNQUAL(t) == T_VOID; }

// The integer kind an integer or enum type works as
static u8 type_int_kind(const TypeTable *tt, TypeId t) {
  const Type *r = type_rec(tt, t);
  if (r->kind == TY_ENUM) {
    return type_kind(tt, r->base);
  }
  return r->kind;
}

static bool type_is_signed(const TypeTable *tt, TypeId t) {
  switch (type_int_kind(tt, t)) {
  case TY_CHAR:
    return tt->target->char_signed;
  case TY_SCHAR:
  case TY_SHORT:
  case TY_INT:
  case TY_LONG:
  case TY_LLONG:
  case TY_INT128:
    return true;
  default:
    return false;
  }
}

// An integer type's width in bits
static u32 type_int_bits(const TypeTable *tt, TypeId t) {
  u8 k = type_int_kind(tt, t);
  if (k == TY_BOOL) {
    return 1;
  }
  return (u32)tt->target->size[k] * 8;
}

// The integer conversion rank, as a number that only orders
static u32 type_rank(u8 kind) {
  switch (kind) {
  case TY_BOOL:
    return 1;
  case TY_CHAR:
  case TY_SCHAR:
  case TY_UCHAR:
    return 2;
  case TY_SHORT:
  case TY_USHORT:
    return 3;
  case TY_INT:
  case TY_UINT:
    return 4;
  case TY_LONG:
  case TY_ULONG:
    return 5;
  case TY_LLONG:
  case TY_ULLONG:
    return 6;
  default:
    return 7;
  }
}

static TypeId type_unsigned_of(u8 kind) {
  switch (kind) {
  case TY_CHAR:
  case TY_SCHAR:
    return T_UCHAR;
  case TY_SHORT:
    return T_USHORT;
  case TY_INT:
    return T_UINT;
  case TY_LONG:
    return T_ULONG;
  case TY_LLONG:
    return T_ULLONG;
  case TY_INT128:
    return T_UINT128;
  default:
    return TY_ID(kind);
  }
}

// The integer promotions
static TypeId type_promote(const TypeTable *tt, TypeId t) {
  t = TY_UNQUAL(t);
  u8 k = type_kind(tt, t);
  if (k == TY_ENUM) {
    TypeId u = type_base(tt, t);
    return type_rank(type_kind(tt, u)) < type_rank(TY_INT) ? T_INT : u;
  }
  if (type_is_integer_kind(k) && type_rank(k) < type_rank(TY_INT)) {
    return T_INT;
  }
  return t;
}

// The usual arithmetic conversions, for arithmetic types a and b
static TypeId type_common(TypeTable *tt, TypeId a, TypeId b) {
  a = TY_UNQUAL(a);
  b = TY_UNQUAL(b);
  u8 ka = type_kind(tt, a), kb = type_kind(tt, b);
  if (ka == TY_COMPLEX || kb == TY_COMPLEX) {
    TypeId ra = ka == TY_COMPLEX ? type_base(tt, a) : a;
    TypeId rb = kb == TY_COMPLEX ? type_base(tt, b) : b;
    TypeId r = type_common(tt, ra, rb);
    if (!type_is_real_float(tt, r)) {
      return type_complex(tt, r); // GNU complex integers
    }
    return type_complex(tt, r);
  }
  if (type_is_float_kind(ka) || type_is_float_kind(kb)) {
    if (!type_is_float_kind(ka)) {
      return b == T_FLOAT16 ? T_FLOAT16 : b;
    }
    if (!type_is_float_kind(kb)) {
      return a;
    }
    return ka >= kb ? a : b;
  }
  a = type_promote(tt, a);
  b = type_promote(tt, b);
  if (a == b) {
    return a;
  }
  ka = type_int_kind(tt, a);
  kb = type_int_kind(tt, b);
  bool sa = type_is_signed(tt, a), sb = type_is_signed(tt, b);
  u32 ra = type_rank(ka), rb = type_rank(kb);
  if (sa == sb) {
    return ra >= rb ? TY_ID(ka) : TY_ID(kb);
  }
  u8 uk = sa ? kb : ka, sk = sa ? ka : kb;
  u32 ur = sa ? rb : ra, sr = sa ? ra : rb;
  if (ur >= sr) {
    return TY_ID(uk);
  }
  if (tt->target->size[sk] > tt->target->size[uk]) {
    return TY_ID(sk);
  }
  return type_unsigned_of(sk);
}

// --------------------------------------
// Compatibility

static bool type_compatible(TypeTable *tt, TypeId a, TypeId b);

static bool type_param_promotable(TypeTable *tt, TypeId t) {
  t = TY_UNQUAL(t);
  if (type_promote(tt, t) != t) {
    return false;
  }
  return t != T_FLOAT;
}

static bool type_func_compatible(TypeTable *tt, TypeId a, TypeId b) {
  const Type *ra = type_rec(tt, a), *rb = type_rec(tt, b);
  if (!type_compatible(tt, ra->base, rb->base)) {
    return false;
  }
  bool pa = (ra->flags & TF_PROTO) != 0, pb = (rb->flags & TF_PROTO) != 0;
  if (!pa && !pb) {
    return true;
  }
  if (pa && pb) {
    if ((ra->flags & TF_VARIADIC) != (rb->flags & TF_VARIADIC)) {
      return false;
    }
    const u32 *qa = type_params(tt, a), *qb = type_params(tt, b);
    if (qa[0] != qb[0]) {
      return false;
    }
    for (u32 i = 1; i <= qa[0]; i++) {
      if (!type_compatible(tt, TY_UNQUAL(qa[i]), TY_UNQUAL(qb[i]))) {
        return false;
      }
    }
    return true;
  }
  // One has a prototype: it must have no ... and parameters that promotion
  // leaves alone
  TypeId p = pa ? a : b;
  const Type *rp = type_rec(tt, p);
  if (rp->flags & TF_VARIADIC) {
    return false;
  }
  const u32 *q = type_params(tt, p);
  for (u32 i = 1; i <= q[0]; i++) {
    if (!type_param_promotable(tt, q[i])) {
      return false;
    }
  }
  return true;
}

static bool type_compatible(TypeTable *tt, TypeId a, TypeId b) {
  if (a == b) {
    return true;
  }
  if (TY_QUALS(a) != TY_QUALS(b)) {
    return false;
  }
  const Type *ra = type_rec(tt, a), *rb = type_rec(tt, b);
  // An enum is compatible with its underlying type
  if (ra->kind == TY_ENUM && rb->kind != TY_ENUM) {
    return (ra->flags & TF_COMPLETE) && TY_UNQUAL(ra->base) == TY_UNQUAL(b);
  }
  if (rb->kind == TY_ENUM && ra->kind != TY_ENUM) {
    return (rb->flags & TF_COMPLETE) && TY_UNQUAL(rb->base) == TY_UNQUAL(a);
  }
  if (ra->kind != rb->kind) {
    return false;
  }
  switch (ra->kind) {
  case TY_POINTER:
  case TY_ATOMIC:
  case TY_COMPLEX:
    return type_compatible(tt, ra->base, rb->base);
  case TY_ARRAY:
    if (!type_compatible(tt, ra->base, rb->base)) {
      return false;
    }
    if ((ra->flags & TF_COMPLETE) && (rb->flags & TF_COMPLETE)) {
      return type_array_length(tt, a) == type_array_length(tt, b);
    }
    return true;
  case TY_FUNC:
    return type_func_compatible(tt, a, b);
  case TY_VECTOR:
    return ra->extra == rb->extra && type_compatible(tt, ra->base, rb->base);
  default:
    return false; // basic types are equal only by id; records are nominal
  }
}

// The composite of two compatible types: what is known from both
static TypeId type_composite(TypeTable *tt, TypeId a, TypeId b) {
  if (a == b) {
    return a;
  }
  TypeId quals = TY_QUALS(a);
  const Type *ra = type_rec(tt, a), *rb = type_rec(tt, b);
  if (ra->kind != rb->kind) {
    return ra->kind == TY_ENUM ? b : a;
  }
  switch (ra->kind) {
  case TY_POINTER:
    return type_pointer(tt, type_composite(tt, ra->base, rb->base)) | quals;
  case TY_ARRAY: {
    TypeId elem = type_composite(tt, ra->base, rb->base);
    if (rb->flags & TF_COMPLETE) {
      return type_array(tt, elem, type_array_length(tt, b), 0) | quals;
    }
    if (ra->flags & TF_COMPLETE) {
      return type_array(tt, elem, type_array_length(tt, a), 0) | quals;
    }
    if (ra->flags & TF_VLA) {
      return a;
    }
    return b;
  }
  case TY_FUNC: {
    bool pa = (ra->flags & TF_PROTO) != 0, pb = (rb->flags & TF_PROTO) != 0;
    TypeId ret = type_composite(tt, ra->base, rb->base);
    if (!pa && !pb) {
      return type_func(tt, ret, NULL, 0, false, false);
    }
    if (pa != pb) {
      TypeId p = pa ? a : b;
      const u32 *q = type_params(tt, p);
      u32 n = q[0];
      TypeId buf[64];
      TypeId *ps = n <= 64 ? buf : malloc((u64)n * 4);
      memcpy(ps, q + 1, (u64)n * 4);
      bool variadic = (type_rec(tt, p)->flags & TF_VARIADIC) != 0;
      TypeId r = type_func(tt, ret, ps, n, true, variadic);
      if (ps != buf) {
        free(ps);
      }
      return r;
    }
    u32 n = type_params(tt, a)[0];
    TypeId buf[64];
    TypeId *ps = n <= 64 ? buf : malloc((u64)n * 4);
    for (u32 i = 0; i < n; i++) {
      // Each call may append to params, so read through the index again
      TypeId pa_i = type_params(tt, a)[i + 1];
      TypeId pb_i = type_params(tt, b)[i + 1];
      ps[i] = type_composite(tt, TY_UNQUAL(pa_i), TY_UNQUAL(pb_i));
    }
    bool variadic = (ra->flags & TF_VARIADIC) != 0;
    TypeId r = type_func(tt, ret, ps, n, true, variadic);
    if (ps != buf) {
      free(ps);
    }
    return r;
  }
  default:
    return a;
  }
}

// --------------------------------------
// Record layout

// A member as the parser hands it to the layout
typedef struct {
  u32 name;
  TypeId type;
  i32 bit_width; // -1 if not a bit-field
  u32 align;     // from aligned attributes or _Alignas, or 0
  bool packed;   // __attribute__((packed)) on the member
  bool anon;
  bool invalid;
} FieldDraft;

typedef struct {
  bool packed;    // __attribute__((packed)) on the record
  u32 align;      // its aligned attribute, or 0
  u32 max_align;  // #pragma pack's value in bytes, or 0
} RecordAttrs;

// Lays out a struct or union with the members given, and completes it
static void type_layout(TypeTable *tt, TypeId rec, const FieldDraft *d,
                        u32 n, RecordAttrs attrs) {
  bool is_union = type_kind(tt, rec) == TY_UNION;
  u32 start = (u32)(tt->fields.len / sizeof(Field));
  u64 data_bits = 0;  // the end of the last member, in bits
  u64 size_bits = 0;
  u32 rec_align = 1;  // bytes
  u64 unfilled = 0;   // bits after the last bit-field up to data_bits
  u32 max_field_align = attrs.max_align;
  u8 flags = 0;
  for (u32 i = 0; i < n; i++) {
    TypeId ft = d[i].type;
    TypeId base_ft = ft;
    while (type_kind(tt, base_ft) == TY_ARRAY) {
      base_ft = type_base(tt, base_ft);
    }
    if (TY_QUALS(base_ft) & TQ_CONST) {
      flags |= TF_CONST_MEMBER;
    }
    if (type_is_record(tt, base_ft) &&
        (type_rec(tt, base_ft)->flags & TF_CONST_MEMBER)) {
      flags |= TF_CONST_MEMBER;
    }
    u64 type_bits = type_size(tt, ft) * 8;
    u32 type_align_bits = type_align(tt, ft) * 8;
    bool packed = attrs.packed || d[i].packed;
    Field f = {.name = d[i].name, .type = ft};
    if (d[i].invalid) {
      f.flags |= FF_INVALID;
    }
    if (d[i].anon) {
      f.flags |= FF_ANON;
    }
    if (d[i].bit_width >= 0) {
      u64 width = (u64)d[i].bit_width;
      u32 field_align = type_align_bits;
      if (packed) {
        field_align = 8;
      }
      if (d[i].align != 0 && d[i].align * 8 > field_align) {
        field_align = d[i].align * 8;
      }
      if (max_field_align != 0 && width != 0 &&
          field_align > max_field_align * 8) {
        field_align = max_field_align * 8;
      }
      u64 offset = is_union ? 0 : data_bits - unfilled;
      bool allow_padding = max_field_align == 0;
      if (width == 0 ||
          (allow_padding && !packed &&
           (offset & (field_align - 1)) + width > type_bits)) {
        offset = (offset + field_align - 1) & ~(u64)(field_align - 1);
      } else if (d[i].align != 0 &&
                 (max_field_align == 0 || d[i].align <= max_field_align)) {
        u64 a = (u64)d[i].align * 8;
        offset = (offset + a - 1) & ~(a - 1);
      }
      f.flags |= FF_BITFIELD;
      f.offset = (u32)(offset / 8);
      f.bit_offset = (u8)(offset % 8);
      f.bit_width = (u8)width;
      if (is_union) {
        u64 rounded = (width + 7) & ~(u64)7;
        if (rounded > data_bits) {
          data_bits = rounded;
        }
        unfilled = 0;
      } else {
        u64 end = offset + width;
        data_bits = (end + 7) & ~(u64)7;
        unfilled = data_bits - end;
      }
      // Unnamed bit-fields do not affect the record's alignment
      if (d[i].name != 0) {
        u32 a = field_align / 8;
        if (packed && d[i].align == 0) {
          a = 1;
        }
        if (a > rec_align) {
          rec_align = a;
        }
      }
    } else {
      unfilled = 0;
      u32 field_align = type_align_bits / 8;
      if (packed) {
        field_align = 1;
      }
      if (d[i].align > field_align) {
        field_align = d[i].align;
      }
      if (max_field_align != 0 && field_align > max_field_align) {
        field_align = max_field_align;
      }
      u64 offset = 0;
      if (!is_union) {
        u64 a = (u64)field_align * 8;
        offset = (data_bits + a - 1) & ~(a - 1);
      }
      f.offset = (u32)(offset / 8);
      if (type_kind(tt, ft) == TY_ARRAY && !type_is_complete(tt, ft)) {
        flags |= TF_FLEX;
        type_bits = 0;
      }
      if (type_is_record(tt, ft) && (type_rec(tt, ft)->flags & TF_FLEX)) {
        flags |= TF_FLEX;
      }
      if (is_union) {
        if (type_bits > data_bits) {
          data_bits = type_bits;
        }
      } else {
        data_bits = offset + type_bits;
      }
      if (field_align > rec_align) {
        rec_align = field_align;
      }
    }
    if (data_bits > size_bits) {
      size_bits = data_bits;
    }
    BufAppend(&tt->fields, &f, sizeof(f));
  }
  if (attrs.align > rec_align) {
    rec_align = attrs.align;
  }
  u64 size = (size_bits + 7) / 8;
  size = (size + rec_align - 1) & ~(u64)(rec_align - 1);
  Type *r = type_rec(tt, rec);
  r->flags |= TF_COMPLETE | flags;
  r->align_log2 = (u8)bits_ctz64(rec_align);
  if (size > UINT32_MAX) {
    u64 pair[2] = {size, 0};
    r->flags |= TF_BIG;
    r->size = (u32)(tt->bigs.len / 16);
    BufAppend(&tt->bigs, pair, sizeof(pair));
  } else {
    r->size = (u32)size;
  }
  TagInfo *info = type_tag(tt, rec);
  info->field_start = start;
  info->field_count = n;
}

// Finds a member named name in record rec, looking into anonymous members.
// Returns its field index, or UINT32_MAX, with *offset the byte offset of
// the member from the start of rec.
static u32 type_find_field(const TypeTable *tt, TypeId rec, u32 name,
                           u32 *offset) {
  const TagInfo *info = type_tag(tt, rec);
  const Field *f = type_fields(tt);
  for (u32 k = 0; k < info->field_count; k++) {
    const Field *x = &f[info->field_start + k];
    if (x->name == name && name != 0) {
      *offset = x->offset;
      return info->field_start + k;
    }
    if ((x->flags & FF_ANON) && type_is_record(tt, x->type)) {
      u32 inner;
      u32 r = type_find_field(tt, x->type, name, &inner);
      if (r != UINT32_MAX) {
        *offset = x->offset + inner;
        return r;
      }
    }
  }
  return UINT32_MAX;
}

// --------------------------------------
// Printing, for diagnostics

static void type_print_rec(const TypeTable *tt, const IdentTable *ids,
                           TypeId t, Buf *out, const char *inner);

static void type_print_quals(TypeId t, Buf *out) {
  if (t & TQ_CONST) {
    BufAppend(out, "const ", 6);
  }
  if (t & TQ_VOLATILE) {
    BufAppend(out, "volatile ", 9);
  }
  if (t & TQ_RESTRICT) {
    BufAppend(out, "restrict ", 9);
  }
}

static const char *const TYPE_BASIC_NAMES[TY_BASIC_COUNT] = {
    "void",          "_Bool",          "char",
    "signed char",   "unsigned char",  "short",
    "unsigned short", "int",           "unsigned int",
    "long",          "unsigned long",  "long long",
    "unsigned long long", "__int128",  "unsigned __int128",
    "_Float16",      "__bf16",         "float",
    "double",        "long double",    "nullptr_t"};

static void type_print_rec(const TypeTable *tt, const IdentTable *ids,
                           TypeId t, Buf *out, const char *inner) {
  const Type *r = type_rec(tt, t);
  char buf[512];
  switch (r->kind) {
  case TY_POINTER: {
    TypeId to = r->base;
    u8 k = type_kind(tt, to);
    bool paren = k == TY_ARRAY || k == TY_FUNC;
    snprintf(buf, sizeof(buf), "%s*%s%s%s%s", paren ? "(" : "",
             (t & TQ_CONST) ? " const" : "", (t & TQ_VOLATILE) ? " volatile" : "",
             inner[0] ? " " : "", inner);
    char buf2[600];
    snprintf(buf2, sizeof(buf2), "%s%s", buf, paren ? ")" : "");
    type_print_rec(tt, ids, to, out, buf2);
    return;
  }
  case TY_ARRAY: {
    if (r->flags & TF_COMPLETE) {
      snprintf(buf, sizeof(buf), "%s[%llu]", inner,
               (unsigned long long)type_array_length(tt, t));
    } else {
      snprintf(buf, sizeof(buf), "%s[]", inner);
    }
    type_print_rec(tt, ids, r->base, out, buf);
    return;
  }
  case TY_FUNC: {
    Buf *b = out;
    u64 mark = b->len;
    (void)mark;
    char params[400];
    u32 pl = 0;
    const u32 *q = type_params(tt, t);
    params[0] = 0;
    for (u32 i = 1; i <= q[0] && pl < 300; i++) {
      Buf tmp;
      BufInit(&tmp, (u64)1 << 20);
      type_print_rec(tt, ids, q[i], &tmp, "");
      pl += (u32)snprintf(params + pl, sizeof(params) - pl, "%s%.*s",
                          i > 1 ? ", " : "", (int)tmp.len, tmp.data);
      BufRelease(&tmp);
    }
    if (r->flags & TF_VARIADIC) {
      snprintf(params + pl, sizeof(params) - pl, "%s...", q[0] ? ", " : "");
    } else if (q[0] == 0 && (r->flags & TF_PROTO)) {
      snprintf(params, sizeof(params), "void");
    }
    snprintf(buf, sizeof(buf), "%s(%s)", inner, params);
    type_print_rec(tt, ids, r->base, out, buf);
    return;
  }
  default:
    break;
  }
  type_print_quals(t, out);
  if (r->kind < TY_BASIC_COUNT) {
    BufAppend(out, TYPE_BASIC_NAMES[r->kind], strlen(TYPE_BASIC_NAMES[r->kind]));
  } else if (r->kind == TY_STRUCT || r->kind == TY_UNION || r->kind == TY_ENUM) {
    const char *kw = r->kind == TY_STRUCT  ? "struct "
                     : r->kind == TY_UNION ? "union "
                                           : "enum ";
    BufAppend(out, kw, strlen(kw));
    u32 name = type_tag(tt, t)->name;
    if (name != 0) {
      const u8 *s = ident_name(ids, name);
      BufAppend(out, s, StrLen(s));
    } else {
      BufAppend(out, "(anonymous)", 11);
    }
  } else if (r->kind == TY_COMPLEX) {
    BufAppend(out, "_Complex ", 9);
    type_print_rec(tt, ids, r->base, out, "");
  } else if (r->kind == TY_ATOMIC) {
    BufAppend(out, "_Atomic(", 8);
    type_print_rec(tt, ids, r->base, out, "");
    BufAppend(out, ")", 1);
  } else if (r->kind == TY_VECTOR) {
    type_print_rec(tt, ids, r->base, out, "");
    snprintf(buf, sizeof(buf), " __attribute__((ext_vector_type(%u)))", r->extra);
    BufAppend(out, buf, strlen(buf));
  }
  if (inner[0]) {
    BufAppend(out, " ", 1);
    BufAppend(out, inner, strlen(inner));
  }
}

// Writes t as C spells it into dst, null-terminated
static void type_print(const TypeTable *tt, const IdentTable *ids, TypeId t,
                       char *dst, u32 cap) {
  Buf b;
  BufInit(&b, (u64)1 << 20);
  type_print_rec(tt, ids, t, &b, "");
  u32 n = b.len < cap - 1 ? (u32)b.len : cap - 1;
  memcpy(dst, b.data, n);
  dst[n] = 0;
  BufRelease(&b);
}
