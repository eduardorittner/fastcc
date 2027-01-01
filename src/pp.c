/*
 * pp.c is the preprocessor, translation phase 4: it runs directives, expands
 * macros and follows includes, and hands out one token at a time, each a
 * 16-byte PPToken, to the parser or to the -E printer.
 *
 * Input
 *
 * Every file comes already lexed, as the lexer's parallel arrays, from the
 * driver's file cache, shared read-only with every other job. The
 * preprocessor never changes them. Text it makes itself, the result of ## and
 * the string of a _Pragma, is lexed from memory.
 *
 * Tokens
 *
 * A PPToken holds its location, a payload, the macro expansion it came from,
 * its kind and flags. An identifier's payload is its id; a punctuator's is 1
 * for a digraph spelling; a literal's is the offset of its spelling in the
 * translation unit's spelling buffer, an internal string. Spellings are
 * copied there as tokens leave their file, so a token never needs to know
 * which file, macro body or paste it came from.
 *
 * Locations
 *
 * A location is 32 bits. Each entry into a file is an include instance with a
 * base, and a token's location is the base plus its offset in the file; bases
 * only grow, so a location's instance is found by binary search. A file that
 * its include guard skips takes no range. Tokens a macro expansion makes
 * carry the location of the macro's name where it was invoked, and the
 * expansion's record, which names the macro and the expansion it happened
 * in.
 *
 * Macros
 *
 * A macro's body is compiled when it is defined: parameters become PARAM
 * tokens, # and its operand one STRINGIFY token, and ## a flag on its left
 * operand, so expansion is mostly a copy. The macro table is indexed by
 * identifier id, in pages made on first use.
 *
 * Recursion is stopped as in Clang: a macro is disabled while its expansion's
 * tokens are being read, and a name of a disabled macro read meanwhile is
 * marked never to expand, which it keeps wherever it goes.
 *
 * Sources
 *
 * Tokens come from a stack of sources: files, and token lists that hold an
 * expansion, an argument being expanded or a directive's line. A token list
 * that is used up is popped at the next read, which enables its macro again.
 * A token list may end in an END token, which stops whatever reads it, as
 * the end of an argument or a line must.
 *
 * Buffers that grow while tokens are read are used as stacks: whatever
 * appends to one truncates it back before its caller appends again, so
 * nested expansions share them.
 *
 * Conditionals
 *
 * A group that is skipped is skipped through the file's directive index, the
 * token positions where a line starts with #, which is built on the first
 * skip in a file. Lexer diagnostics in skipped groups are dropped.
 *
 * Headers
 *
 * Each search directory is read once into a set of its entries, shared by
 * every request while the directory's fingerprint holds, so finding a header
 * costs hash lookups and one stat of the file found, with no failed opens.
 * A file whose whole text is one #ifndef group is recorded as guarded by its
 * macro, and later includes of it while the macro is defined skip it without
 * entering it.
 */

// --------------------------------------
// Tokens

// Kinds past the lexer's
enum {
  PP_TOK_EOF = TOK_EOF,        // the end of a file's tokens
  PP_TOK_PARAM = TOK_KIND_COUNT, // a macro body's parameter; aux: its index
  PP_TOK_STRINGIFY,            // # and a parameter; aux: its index
  PP_TOK_VA_OPT,               // __VA_OPT__ (; aux: index of its PP_TOK_VA_END
  PP_TOK_VA_OPT_STRINGIFY,     // # __VA_OPT__ (; aux as above
  PP_TOK_VA_END,               // the ) that closes a __VA_OPT__
  PP_TOK_PLACEMARKER,          // an empty argument next to ##
  PP_TOK_END,                  // stops the reader of a token list
  PP_TOK_EOL,                  // ends a pragma line in the output
  PP_TOK_ENTER,                // the output enters a file; payload: instance
  PP_TOK_LEAVE,                // the output returns to a file; payload: instance
  PP_TOK_KIND_COUNT,
};

_Static_assert(PP_TOK_KIND_COUNT <= 256, "kinds fit in a byte");

enum {
  PP_SPACE = 1 << 0,      // whitespace comes before it
  PP_BOL = 1 << 1,        // first on its line in a file
  PP_NO_EXPAND = 1 << 2,  // the name of a macro that was disabled
  PP_PASTE_LEFT = 1 << 3, // macro body: ## follows it
  PP_PRAGMA = 1 << 4,     // a # that starts a pragma line in the output
  PP_PASTE_SPACE = 1 << 5, // macro body: whitespace comes before its ##
  PP_HASH_SPACE = 1 << 6,  // macro body: whitespace between # and the name
};

typedef struct {
  u32 loc;
  u32 payload;
  u32 expansion; // 0: written in a file
  u8 kind;
  u8 flags;
  u16 aux;
} PPToken;

_Static_assert(sizeof(PPToken) == 16, "PPToken is 16 bytes");

// --------------------------------------
// State

#define PP_PAGE_BITS 10
#define PP_PAGES (IDENT_MAX >> PP_PAGE_BITS)
#define PP_INCLUDE_DEPTH 200
#define PP_BUF_RESERVE ((u64)1 << 32)
#define PP_ARENA_RESERVE ((u64)1 << 34)
#define PP_GAP_LINES 8 // -E prints newlines for gaps up to this, else a marker
#define PP_PATH_MAX 4096

typedef enum {
  PP_MACRO_OBJECT,
  PP_MACRO_FUNCTION,
  PP_MACRO_BUILTIN,      // object-like, with a value made when used
  PP_MACRO_BUILTIN_CALL, // function-like, likewise
} PPMacroKind;

enum {
  PP_MACRO_VARIADIC = 1 << 0,
  PP_MACRO_DISABLED = 1 << 1,
};

typedef struct {
  u32 name;
  u32 def_loc;
  u32 body; // index of its first token in bodies
  u32 body_count;
  u32 params; // index of its first parameter id in param_ids
  u16 param_count;
  u8 kind;
  u8 flags;
} PPMacro;

typedef struct {
  u32 macro;
  u32 loc;     // the macro's name where it was invoked
  u32 end_loc; // the ) that ended the invocation, which __LINE__ reports
  u32 parent;  // the expansion the name came from, or 0
  u32 top_loc; // the outermost invocation's name, whose line -E prints on
} PPExpansion;

// A file as the translation unit knows it
typedef struct {
  const LexedFile *lexed;
  CacheGen *pin;
  const char *path; // as spelled for __FILE__ and line markers
  const char *abs;  // what the file cache knows it by
  PlatformFileInfo info;
  u32 *directives; // token positions of lines that start with #
  u32 directive_count;
  bool directives_ready;
  bool once; // #pragma once or #import
  u32 guard; // the macro of its include guard, or 0
} PPFile;

typedef struct {
  u32 base;
  u32 file;
  u32 parent_loc; // the #include's location, or LEX_NONE
  i32 dir;        // the search directory it was found in, or -1
  bool system;
  u32 mark; // its latest #line, an index in PP.line_marks, or 0
} PPInst;

// What a #line changed, from a location on. An instance's marks are kept,
// not overwritten, so that a token printed or reported after a later #line
// still gets the numbering its own place had.
typedef struct {
  u32 loc;        // the first location it applies to
  u32 prev;       // the instance's mark before it, or 0
  i64 line_delta; // what it adds to line numbers
  u32 presumed;   // the file name it gave, a spelling offset, or 0
  bool system;    // whether the instance is a system header from here on
} PPLineMark;

typedef enum {
  PP_SRC_FILE,
  PP_SRC_TOKENS,
} PPSrcKind;

typedef struct {
  u8 kind;
  u32 macro; // a token list's macro, enabled again when it is popped, or 0
  u32 pos, end;
  // Files
  u32 file, inst;
  u32 cond_base; // conditionals open when it was entered
  u32 next_diag; // its lexer diagnostics before this one are handled
  u32 guard;      // the candidate include guard's macro, or 0
  u32 guard_cond; // the conditional that may be its guard
  bool guard_open; // that conditional has no #else yet and is still open
  bool guard_closed; // it ended, and nothing has followed
  // Token lists
  u32 start; // index of its first token in toks
} PPSrc;

typedef enum {
  PP_COND_TAKING,   // in the group being kept
  PP_COND_SKIPPING, // skipping, no group kept yet
  PP_COND_DONE,     // skipping, a group was kept
} PPCondState;

typedef struct {
  u32 loc;
  u8 state;
  bool seen_else;
} PPCond;

typedef struct {
  u32 start, count;         // the argument's tokens in args
  u32 exp_start, exp_count; // its expansion in exp, once made
  bool expanded;
  bool omitted; // the variadic argument, with no comma before it

} PPArg;

typedef enum {
  PP_DIR_QUOTE,   // -iquote: only for "..."
  PP_DIR_ANGLED,  // -I, -isystem, the system directories, -idirafter
  PP_DIR_BUILTIN, // the compiler's own headers, held in the binary
} PPDirKind;

typedef struct {
  const char *path;
  u8 kind;
  bool system;
  bool framework;
} PPDir;

// What a request asks of every translation unit it preprocesses
typedef struct {
  Dialect dialect;
  u32 features;
  const PPDir *dirs;
  u32 dir_count;
  const char *predefines; // #define and #undef lines for -D, -U and -include
  u8 optimize;            // 0, or 1 for -O1 and up, or 2 for -Os and -Oz
  bool events;            // hand out ENTER and LEAVE tokens, for -E
  i64 date;               // seconds since 1970 for __DATE__ and __TIME__, local
  bool date_fixed;        // SOURCE_DATE_EPOCH: __TIMESTAMP__ is date too
} PPOptions;

// A file as the driver loads it
typedef struct {
  const LexedFile *lexed;
  CacheGen *pin; // NULL if the file is in the arena given
  PlatformFileInfo info;
} PPLoaded;

// Loads the file at abs into *out, lexed. Returns NULL, or what went wrong.
// A file not in the cache goes in arena.
typedef const char *(*PPLoadFn)(void *ctx, const char *abs, Arena *arena,
                                PPLoaded *out);

typedef struct PPDirSession PPDirSession;
typedef struct PPMap PPMap;

typedef struct {
  const char *name;
  const char *text;
} PPHeader;

typedef struct {
  const PPOptions *opt;
  PPLoadFn load;
  void *load_ctx;
  Lexer *lx; // the job's thread's, for text made by ## and _Pragma
  const IdentTable *idents;
  PPDirSession *dirs; // the request's view of the directory cache
  const char *cwd;

  Arena *arena;   // lives as long as the translation unit
  Arena *scratch; // popped after each use
  Buf spell;      // literal spellings: internal strings, 4-byte aligned
  Buf diag;       // diagnostics, as text for the standard error
  u32 errors;
  bool fatal;     // stop at the end of the current token
  bool fatal_seen; // a fatal error was reported: report nothing more

  u32 *pages[PP_PAGES]; // macro of each identifier id, an index in macros
  Buf touched;          // u32 indices of the pages made
  Buf macros;           // PPMacro, index 0 unused
  Buf bodies;           // PPToken
  Buf param_ids;        // u32
  Buf pushed;           // u32 pairs for #pragma push_macro: name, macro

  Buf files;     // PPFile
  PPMap *file_map; // abs path to 1 + index in files, or 0 if absent
  PPMap *dir_map;  // directory path to its PPListing *, without a lock
  Buf insts;     // PPInst
  u32 next_base;
  Buf expansions; // PPExpansion, index 0 unused
  Buf line_marks; // PPLineMark, index 0 unused

  Buf srcs;   // PPSrc
  Buf toks;   // the token lists' tokens
  Buf conds;  // PPCond
  Buf args;   // PPToken: arguments being collected
  Buf argv;   // PPArg
  Buf result; // PPToken: an expansion being built
  Buf exp;    // PPToken: expanded arguments
  Buf line;   // PPToken: a directive's line
  Buf text;   // bytes: text being made

  u32 nest;          // reads inside a collection, expansion or line
  bool in_if;        // expanding the line of an #if
  Buf events;        // PPToken: ENTER and LEAVE tokens not yet handed out
  u32 counter;       // __COUNTER__
  u32 depth;         // files entered
  u32 diag_pushes;   // #pragma clang diagnostic push not yet popped
  u32 line_end;      // where the directive being run ends, for diagnostics
  bool quiet;        // entering the pseudo-files, which make no events
  bool forced;       // -include entered a file, so the main file is left
  const char *main_path;
} PP;

// --------------------------------------
// Tables, made from what Clang answers on this target

static const char *const PP_HAS_ATTRIBUTE[] = {
    "acquire_capability=1", "aligned=1", "alloc_align=1", "alloc_size=1",
    "always_destroy=1", "always_inline=1", "analyzer_suppress=1",
    "availability=1", "capability=1", "cold=1", "const=1", "deprecated=1",
    "diagnose_if=1", "disable_tail_calls=1", "enable_if=1",
    "enum_extensibility=1", "exclude_from_explicit_instantiation=1",
    "ext_vector_type=1", "fallthrough=1", "flag_enum=1", "format=1", "hot=1",
    "init_priority=1", "malloc=1", "mig_server_routine=1",
    "no_address_safety_analysis=1", "no_destroy=1", "no_sanitize=1",
    "no_sanitize_address=1", "no_thread_safety_analysis=1", "nodebug=1",
    "noescape=1", "noinline=1", "nonblocking=1", "nonnull=1", "noreturn=1",
    "not_tail_called=1", "ns_consumed=1", "ns_error_domain=1",
    "ns_returns_not_retained=1", "ns_returns_retained=1",
    "objc_arc_weak_reference_unavailable=1", "objc_boxable=1", "objc_bridge=1",
    "objc_designated_initializer=1", "objc_direct=1", "objc_direct_members=1",
    "objc_externally_retained=1", "objc_independent_class=1",
    "objc_precise_lifetime=1",
    "objc_protocol_requires_explicit_implementation=1",
    "objc_requires_property_definitions=1", "objc_requires_super=1",
    "objc_returns_inner_pointer=1", "objc_root_class=1",
    "objc_runtime_visible=1", "objc_subclassing_restricted=1", "os_consumed=1",
    "os_consumes_this=1", "os_returns_not_retained=1", "os_returns_retained=1",
    "os_returns_retained_on_non_zero=1", "os_returns_retained_on_zero=1",
    "overloadable=1", "packed=1", "preferred_name=1",
    "require_constant_initialization=1", "requires_capability=1",
    "returns_nonnull=1", "sentinel=1", "standalone_debug=1", "swift_async=1",
    "swift_async_error=1", "swift_async_name=1", "swift_attr=1",
    "swift_bridged_typedef=1", "swift_error=1", "swift_name=1",
    "swift_private=1", "swift_wrapper=1", "type_visibility=1", "unavailable=1",
    "uninitialized=1", "unsafe_buffer_usage=1", "using_if_exists=1",
    "warn_unused_result=1", "xnu_data_size=1", "xnu_returns_data_pointer=1",
    "xnu_usage_semantics=1",
};

static const char *const PP_HAS_BUILTIN[] = {
    "__atomic_add_fetch=1", "__atomic_fetch_add=1", "__atomic_load_n=1",
    "__atomic_store_n=1", "__builtin___memccpy_chk=1",
    "__builtin___memcpy_chk=1", "__builtin___memmove_chk=1",
    "__builtin___memset_chk=1", "__builtin___snprintf_chk=1",
    "__builtin___sprintf_chk=1", "__builtin___strcat_chk=1",
    "__builtin___strcpy_chk=1", "__builtin___strlcat_chk=1",
    "__builtin___strlcpy_chk=1", "__builtin___strncat_chk=1",
    "__builtin___strncpy_chk=1", "__builtin___vsnprintf_chk=1",
    "__builtin___vsprintf_chk=1", "__builtin_add_overflow=1",
    "__builtin_alloca=1", "__builtin_arm_trap=1", "__builtin_assume=1",
    "__builtin_assume_aligned=1", "__builtin_bcmp=1", "__builtin_bswap16=1",
    "__builtin_bswap32=1", "__builtin_bswap64=1", "__builtin_bzero=1",
    "__builtin_char_memchr=1", "__builtin_choose_expr=1", "__builtin_clz=1",
    "__builtin_clzg=1", "__builtin_clzll=1", "__builtin_complex=1",
    "__builtin_constant_p=1", "__builtin_ctz=1", "__builtin_ctzg=1",
    "__builtin_ctzll=1", "__builtin_dynamic_object_size=1",
    "__builtin_expect=1", "__builtin_ffs=1", "__builtin_frame_address=1",
    "__builtin_huge_val=1", "__builtin_inf=1", "__builtin_invoke=1",
    "__builtin_isfinite=1", "__builtin_isinf=1", "__builtin_isnan=1",
    "__builtin_load_member_function_pointer=1", "__builtin_memcmp=1",
    "__builtin_memcpy=1", "__builtin_memmove=1", "__builtin_memset=1",
    "__builtin_mul_overflow=1", "__builtin_nan=1", "__builtin_offsetof=1",
    "__builtin_operator_delete=201802L", "__builtin_operator_new=201802L",
    "__builtin_os_log_format=1", "__builtin_popcount=1",
    "__builtin_popcountll=1", "__builtin_ptrauth_type_discriminator=1",
    "__builtin_return_address=1", "__builtin_strcasecmp=1",
    "__builtin_strchr=1", "__builtin_strcmp=1", "__builtin_strlen=1",
    "__builtin_strncasecmp=1", "__builtin_strncmp=1",
    "__builtin_sub_overflow=1", "__builtin_trap=1",
    "__builtin_types_compatible_p=1", "__builtin_unreachable=1",
    "__builtin_va_arg=1", "__builtin_va_copy=1", "__builtin_va_end=1",
    "__builtin_va_start=1", "__builtin_verbose_trap=1", "__builtin_wcslen=1",
    "__builtin_wmemchr=1", "__builtin_wmemcmp=1", "__is_destructible=1",
    "__is_nothrow_destructible=1", "__is_target_arch=1",
    "__is_target_environment=1", "__is_target_os=1",
    "__is_target_variant_environment=1", "__is_target_variant_os=1",
    "__is_target_vendor=1", "__sync_fetch_and_add=1", "__sync_synchronize=1",
};

static const char *const PP_HAS_C_ATTRIBUTE[] = {
    "_Noreturn=202202L", "deprecated=201904L", "fallthrough=201910L",
    "maybe_unused=202106L", "nodiscard=202003L", "noreturn=202202L",
};

// __has_extension: these, and every feature
static const char *const PP_HAS_EXTENSION[] = {
    "c_alignas=1",
    "c_alignof=1",
    "c_atomic=1",
    "c_generic_selections=1",
    "c_static_assert=1",
    "c_thread_local=1",
    "cxx_fixed_enum=1",
    "define_target_os_macros=1",
    "gnu_asm=1",
};

// __has_feature in every dialect
static const char *const PP_HAS_FEATURE[] = {
    "arc_cf_code_audited=1",
    "assume_nonnull=1",
    "attribute_availability=1",
    "attribute_availability_app_extension=1",
    "attribute_availability_swift=1",
    "attribute_availability_tvos=1",
    "attribute_availability_watchos=1",
    "attribute_availability_with_message=1",
    "attribute_availability_with_replacement=1",
    "attribute_availability_with_version_underscores=1",
    "attribute_cf_consumed=1",
    "attribute_cf_returns_not_retained=1",
    "attribute_cf_returns_on_parameters=1",
    "attribute_cf_returns_retained=1",
    "attribute_deprecated_with_message=1",
    "attribute_ext_vector_type=1",
    "attribute_ns_consumed=1",
    "attribute_ns_consumes_self=1",
    "attribute_ns_returns_not_retained=1",
    "attribute_ns_returns_retained=1",
    "attribute_overloadable=1",
    "attribute_unavailable_with_message=1",
    "blocks=1",
    "enumerator_attributes=1",
    "nullability=1",
    "nullability_on_arrays=1",
    "objc_bool=1",
    "objc_bridge_id=1",
    "objc_bridge_id_on_typedefs=1",
    "objc_property_explicit_atomic=1",
    "objc_weak_class=1",
};

// __has_feature from C11 on
static const char *const PP_HAS_FEATURE_C11[] = {
    "c_alignas=1", "c_alignof=1", "c_atomic=1", "c_generic_selections=1",
    "c_static_assert=1", "c_thread_local=1",
};

static const char *const PP_HAS_WARNING[] = {
    "-Wc++23-extensions=1", "-Winvalid-specialization=1",
};


static const u32 PP_HAS_COUNTS[6] = {
    LEX_COUNT(PP_HAS_ATTRIBUTE), LEX_COUNT(PP_HAS_BUILTIN),
    LEX_COUNT(PP_HAS_C_ATTRIBUTE), LEX_COUNT(PP_HAS_EXTENSION),
    LEX_COUNT(PP_HAS_FEATURE), LEX_COUNT(PP_HAS_WARNING)};

static const char *const PP_PREDEFINED[] = {
    "#define __aarch64__ 1\n",
    "#define __AARCH64_CMODEL_SMALL__ 1\n",
    "#define __AARCH64_SIMD__ 1\n",
    "#define __AARCH64EL__ 1\n",
    "#define __APPLE__ 1\n",
    "#define __apple_build_version__ 21000334\n",
    "#define __APPLE_CC__ 6000\n",
    "#define __ARM_64BIT_STATE 1\n",
    "#define __ARM_ACLE 202420\n",
    "#define __ARM_ACLE_VERSION(year,quarter,patch) (100 * (year) + 10 * (quarter) + (patch))\n",
    "#define __ARM_ALIGN_MAX_STACK_PWR 4\n",
    "#define __ARM_ARCH 8\n",
    "#define __ARM_ARCH_8_2__ 1\n",
    "#define __ARM_ARCH_8_3__ 1\n",
    "#define __ARM_ARCH_8_4__ 1\n",
    "#define __ARM_ARCH_8_5__ 1\n",
    "#define __ARM_ARCH_ISA_A64 1\n",
    "#define __ARM_ARCH_PROFILE 'A'\n",
    "#define __ARM_FEATURE_AES 1\n",
    "#define __ARM_FEATURE_ATOMICS 1\n",
    "#define __ARM_FEATURE_BTI 1\n",
    "#define __ARM_FEATURE_CLZ 1\n",
    "#define __ARM_FEATURE_COMPLEX 1\n",
    "#define __ARM_FEATURE_CRC32 1\n",
    "#define __ARM_FEATURE_CRYPTO 1\n",
    "#define __ARM_FEATURE_DIRECTED_ROUNDING 1\n",
    "#define __ARM_FEATURE_DIV 1\n",
    "#define __ARM_FEATURE_DOTPROD 1\n",
    "#define __ARM_FEATURE_FMA 1\n",
    "#define __ARM_FEATURE_FP16_FML 1\n",
    "#define __ARM_FEATURE_FP16_SCALAR_ARITHMETIC 1\n",
    "#define __ARM_FEATURE_FP16_VECTOR_ARITHMETIC 1\n",
    "#define __ARM_FEATURE_FRINT 1\n",
    "#define __ARM_FEATURE_IDIV 1\n",
    "#define __ARM_FEATURE_JCVT 1\n",
    "#define __ARM_FEATURE_LDREX 0xF\n",
    "#define __ARM_FEATURE_NUMERIC_MAXMIN 1\n",
    "#define __ARM_FEATURE_PAUTH 1\n",
    "#define __ARM_FEATURE_QRDMX 1\n",
    "#define __ARM_FEATURE_RCPC 1\n",
    "#define __ARM_FEATURE_SHA2 1\n",
    "#define __ARM_FEATURE_SHA3 1\n",
    "#define __ARM_FEATURE_SHA512 1\n",
    "#define __ARM_FEATURE_UNALIGNED 1\n",
    "#define __ARM_FP 0xE\n",
    "#define __ARM_FP16_ARGS 1\n",
    "#define __ARM_FP16_FORMAT_IEEE 1\n",
    "#define __ARM_NEON 1\n",
    "#define __ARM_NEON__ 1\n",
    "#define __ARM_NEON_FP 0xE\n",
    "#define __ARM_NEON_SVE_BRIDGE 1\n",
    "#define __ARM_PCS_AAPCS64 1\n",
    "#define __ARM_SIZEOF_MINIMAL_ENUM 4\n",
    "#define __ARM_SIZEOF_WCHAR_T 4\n",
    "#define __ARM_STATE_ZA 1\n",
    "#define __ARM_STATE_ZT0 1\n",
    "#define __arm64 1\n",
    "#define __arm64__ 1\n",
    "#define __ARM64_ARCH_8__ 1\n",
    "#define __ATOMIC_ACQ_REL 4\n",
    "#define __ATOMIC_ACQUIRE 2\n",
    "#define __ATOMIC_CONSUME 1\n",
    "#define __ATOMIC_RELAXED 0\n",
    "#define __ATOMIC_RELEASE 3\n",
    "#define __ATOMIC_SEQ_CST 5\n",
    "#define __BIGGEST_ALIGNMENT__ 8\n",
    "#define __BITINT_MAXWIDTH__ 128\n",
    "#define __block __attribute__((__blocks__(byref)))\n",
    "#define __BLOCKS__ 1\n",
    "#define __BOOL_WIDTH__ 1\n",
    "#define __BYTE_ORDER__ __ORDER_LITTLE_ENDIAN__\n",
    "#define __CHAR_BIT__ 8\n",
    "#define __CHAR16_TYPE__ unsigned short\n",
    "#define __CHAR32_TYPE__ unsigned int\n",
    "#define __clang__ 1\n",
    "#define __CLANG_ATOMIC_BOOL_LOCK_FREE 2\n",
    "#define __CLANG_ATOMIC_CHAR_LOCK_FREE 2\n",
    "#define __CLANG_ATOMIC_CHAR16_T_LOCK_FREE 2\n",
    "#define __CLANG_ATOMIC_CHAR32_T_LOCK_FREE 2\n",
    "#define __CLANG_ATOMIC_INT_LOCK_FREE 2\n",
    "#define __CLANG_ATOMIC_LLONG_LOCK_FREE 2\n",
    "#define __CLANG_ATOMIC_LONG_LOCK_FREE 2\n",
    "#define __CLANG_ATOMIC_POINTER_LOCK_FREE 2\n",
    "#define __CLANG_ATOMIC_SHORT_LOCK_FREE 2\n",
    "#define __CLANG_ATOMIC_WCHAR_T_LOCK_FREE 2\n",
    "#define __clang_literal_encoding__ \"UTF-8\"\n",
    "#define __clang_major__ 21\n",
    "#define __clang_minor__ 0\n",
    "#define __clang_patchlevel__ 0\n",
    "#define __clang_version__ \"21.0.0 (clang-2100.3.34.2)\"\n",
    "#define __clang_wide_literal_encoding__ \"UTF-32\"\n",
    "#define __CONSTANT_CFSTRINGS__ 1\n",
    "#define __DBL_DECIMAL_DIG__ 17\n",
    "#define __DBL_DENORM_MIN__ 4.9406564584124654e-324\n",
    "#define __DBL_DIG__ 15\n",
    "#define __DBL_EPSILON__ 2.2204460492503131e-16\n",
    "#define __DBL_HAS_DENORM__ 1\n",
    "#define __DBL_HAS_INFINITY__ 1\n",
    "#define __DBL_HAS_QUIET_NAN__ 1\n",
    "#define __DBL_MANT_DIG__ 53\n",
    "#define __DBL_MAX__ 1.7976931348623157e+308\n",
    "#define __DBL_MAX_10_EXP__ 308\n",
    "#define __DBL_MAX_EXP__ 1024\n",
    "#define __DBL_MIN__ 2.2250738585072014e-308\n",
    "#define __DBL_MIN_10_EXP__ (-307)\n",
    "#define __DBL_MIN_EXP__ (-1021)\n",
    "#define __DBL_NORM_MAX__ 1.7976931348623157e+308\n",
    "#define __DECIMAL_DIG__ __LDBL_DECIMAL_DIG__\n",
    "#define __DYNAMIC__ 1\n",
    "#define __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ 260000\n",
    "#define __ENVIRONMENT_OS_VERSION_MIN_REQUIRED__ 260000\n",
    "#define __FINITE_MATH_ONLY__ 0\n",
    "#define __FLT_DECIMAL_DIG__ 9\n",
    "#define __FLT_DENORM_MIN__ 1.40129846e-45F\n",
    "#define __FLT_DIG__ 6\n",
    "#define __FLT_EPSILON__ 1.19209290e-7F\n",
    "#define __FLT_HAS_DENORM__ 1\n",
    "#define __FLT_HAS_INFINITY__ 1\n",
    "#define __FLT_HAS_QUIET_NAN__ 1\n",
    "#define __FLT_MANT_DIG__ 24\n",
    "#define __FLT_MAX__ 3.40282347e+38F\n",
    "#define __FLT_MAX_10_EXP__ 38\n",
    "#define __FLT_MAX_EXP__ 128\n",
    "#define __FLT_MIN__ 1.17549435e-38F\n",
    "#define __FLT_MIN_10_EXP__ (-37)\n",
    "#define __FLT_MIN_EXP__ (-125)\n",
    "#define __FLT_NORM_MAX__ 3.40282347e+38F\n",
    "#define __FLT_RADIX__ 2\n",
    "#define __FLT16_DECIMAL_DIG__ 5\n",
    "#define __FLT16_DENORM_MIN__ 5.9604644775390625e-8F16\n",
    "#define __FLT16_DIG__ 3\n",
    "#define __FLT16_EPSILON__ 9.765625e-4F16\n",
    "#define __FLT16_HAS_DENORM__ 1\n",
    "#define __FLT16_HAS_INFINITY__ 1\n",
    "#define __FLT16_HAS_QUIET_NAN__ 1\n",
    "#define __FLT16_MANT_DIG__ 11\n",
    "#define __FLT16_MAX__ 6.5504e+4F16\n",
    "#define __FLT16_MAX_10_EXP__ 4\n",
    "#define __FLT16_MAX_EXP__ 16\n",
    "#define __FLT16_MIN__ 6.103515625e-5F16\n",
    "#define __FLT16_MIN_10_EXP__ (-4)\n",
    "#define __FLT16_MIN_EXP__ (-13)\n",
    "#define __FLT16_NORM_MAX__ 6.5504e+4F16\n",
    "#define __FP_FAST_FMA 1\n",
    "#define __FP_FAST_FMAF 1\n",
    "#define __FPCLASS_NEGINF 0x0004\n",
    "#define __FPCLASS_NEGNORMAL 0x0008\n",
    "#define __FPCLASS_NEGSUBNORMAL 0x0010\n",
    "#define __FPCLASS_NEGZERO 0x0020\n",
    "#define __FPCLASS_POSINF 0x0200\n",
    "#define __FPCLASS_POSNORMAL 0x0100\n",
    "#define __FPCLASS_POSSUBNORMAL 0x0080\n",
    "#define __FPCLASS_POSZERO 0x0040\n",
    "#define __FPCLASS_QNAN 0x0002\n",
    "#define __FPCLASS_SNAN 0x0001\n",
    "#define __FUNCTION_MULTI_VERSIONING_SUPPORT_LEVEL 202430\n",
    "#define __GCC_ASM_FLAG_OUTPUTS__ 1\n",
    "#define __GCC_ATOMIC_BOOL_LOCK_FREE 2\n",
    "#define __GCC_ATOMIC_CHAR_LOCK_FREE 2\n",
    "#define __GCC_ATOMIC_CHAR16_T_LOCK_FREE 2\n",
    "#define __GCC_ATOMIC_CHAR32_T_LOCK_FREE 2\n",
    "#define __GCC_ATOMIC_INT_LOCK_FREE 2\n",
    "#define __GCC_ATOMIC_LLONG_LOCK_FREE 2\n",
    "#define __GCC_ATOMIC_LONG_LOCK_FREE 2\n",
    "#define __GCC_ATOMIC_POINTER_LOCK_FREE 2\n",
    "#define __GCC_ATOMIC_SHORT_LOCK_FREE 2\n",
    "#define __GCC_ATOMIC_TEST_AND_SET_TRUEVAL 1\n",
    "#define __GCC_ATOMIC_WCHAR_T_LOCK_FREE 2\n",
    "#define __GCC_CONSTRUCTIVE_SIZE 64\n",
    "#define __GCC_DESTRUCTIVE_SIZE 256\n",
    "#define __GCC_HAVE_DWARF2_CFI_ASM 1\n",
    "#define __GCC_HAVE_SYNC_COMPARE_AND_SWAP_1 1\n",
    "#define __GCC_HAVE_SYNC_COMPARE_AND_SWAP_16 1\n",
    "#define __GCC_HAVE_SYNC_COMPARE_AND_SWAP_2 1\n",
    "#define __GCC_HAVE_SYNC_COMPARE_AND_SWAP_4 1\n",
    "#define __GCC_HAVE_SYNC_COMPARE_AND_SWAP_8 1\n",
    "#define __GNUC__ 4\n",
    "#define __GNUC_MINOR__ 2\n",
    "#define __GNUC_PATCHLEVEL__ 1\n",
    "#define __GXX_ABI_VERSION 1002\n",
    "#define __HAVE_FUNCTION_MULTI_VERSIONING 1\n",
    "#define __INT_FAST16_FMTd__ \"hd\"\n",
    "#define __INT_FAST16_FMTi__ \"hi\"\n",
    "#define __INT_FAST16_MAX__ 32767\n",
    "#define __INT_FAST16_TYPE__ short\n",
    "#define __INT_FAST16_WIDTH__ 16\n",
    "#define __INT_FAST32_FMTd__ \"d\"\n",
    "#define __INT_FAST32_FMTi__ \"i\"\n",
    "#define __INT_FAST32_MAX__ 2147483647\n",
    "#define __INT_FAST32_TYPE__ int\n",
    "#define __INT_FAST32_WIDTH__ 32\n",
    "#define __INT_FAST64_FMTd__ \"lld\"\n",
    "#define __INT_FAST64_FMTi__ \"lli\"\n",
    "#define __INT_FAST64_MAX__ 9223372036854775807LL\n",
    "#define __INT_FAST64_TYPE__ long long int\n",
    "#define __INT_FAST64_WIDTH__ 64\n",
    "#define __INT_FAST8_FMTd__ \"hhd\"\n",
    "#define __INT_FAST8_FMTi__ \"hhi\"\n",
    "#define __INT_FAST8_MAX__ 127\n",
    "#define __INT_FAST8_TYPE__ signed char\n",
    "#define __INT_FAST8_WIDTH__ 8\n",
    "#define __INT_LEAST16_FMTd__ \"hd\"\n",
    "#define __INT_LEAST16_FMTi__ \"hi\"\n",
    "#define __INT_LEAST16_MAX__ 32767\n",
    "#define __INT_LEAST16_TYPE__ short\n",
    "#define __INT_LEAST16_WIDTH__ 16\n",
    "#define __INT_LEAST32_FMTd__ \"d\"\n",
    "#define __INT_LEAST32_FMTi__ \"i\"\n",
    "#define __INT_LEAST32_MAX__ 2147483647\n",
    "#define __INT_LEAST32_TYPE__ int\n",
    "#define __INT_LEAST32_WIDTH__ 32\n",
    "#define __INT_LEAST64_FMTd__ \"lld\"\n",
    "#define __INT_LEAST64_FMTi__ \"lli\"\n",
    "#define __INT_LEAST64_MAX__ 9223372036854775807LL\n",
    "#define __INT_LEAST64_TYPE__ long long int\n",
    "#define __INT_LEAST64_WIDTH__ 64\n",
    "#define __INT_LEAST8_FMTd__ \"hhd\"\n",
    "#define __INT_LEAST8_FMTi__ \"hhi\"\n",
    "#define __INT_LEAST8_MAX__ 127\n",
    "#define __INT_LEAST8_TYPE__ signed char\n",
    "#define __INT_LEAST8_WIDTH__ 8\n",
    "#define __INT_MAX__ 2147483647\n",
    "#define __INT_WIDTH__ 32\n",
    "#define __INT16_C_SUFFIX__ \n",
    "#define __INT16_C(c) c\n",
    "#define __INT16_FMTd__ \"hd\"\n",
    "#define __INT16_FMTi__ \"hi\"\n",
    "#define __INT16_MAX__ 32767\n",
    "#define __INT16_TYPE__ short\n",
    "#define __INT32_C_SUFFIX__ \n",
    "#define __INT32_C(c) c\n",
    "#define __INT32_FMTd__ \"d\"\n",
    "#define __INT32_FMTi__ \"i\"\n",
    "#define __INT32_MAX__ 2147483647\n",
    "#define __INT32_TYPE__ int\n",
    "#define __INT64_C_SUFFIX__ LL\n",
    "#define __INT64_C(c) c##LL\n",
    "#define __INT64_FMTd__ \"lld\"\n",
    "#define __INT64_FMTi__ \"lli\"\n",
    "#define __INT64_MAX__ 9223372036854775807LL\n",
    "#define __INT64_TYPE__ long long int\n",
    "#define __INT8_C_SUFFIX__ \n",
    "#define __INT8_C(c) c\n",
    "#define __INT8_FMTd__ \"hhd\"\n",
    "#define __INT8_FMTi__ \"hhi\"\n",
    "#define __INT8_MAX__ 127\n",
    "#define __INT8_TYPE__ signed char\n",
    "#define __INTMAX_C_SUFFIX__ L\n",
    "#define __INTMAX_C(c) c##L\n",
    "#define __INTMAX_FMTd__ \"ld\"\n",
    "#define __INTMAX_FMTi__ \"li\"\n",
    "#define __INTMAX_MAX__ 9223372036854775807L\n",
    "#define __INTMAX_TYPE__ long int\n",
    "#define __INTMAX_WIDTH__ 64\n",
    "#define __INTPTR_FMTd__ \"ld\"\n",
    "#define __INTPTR_FMTi__ \"li\"\n",
    "#define __INTPTR_MAX__ 9223372036854775807L\n",
    "#define __INTPTR_TYPE__ long int\n",
    "#define __INTPTR_WIDTH__ 64\n",
    "#define __LDBL_DECIMAL_DIG__ 17\n",
    "#define __LDBL_DENORM_MIN__ 4.9406564584124654e-324L\n",
    "#define __LDBL_DIG__ 15\n",
    "#define __LDBL_EPSILON__ 2.2204460492503131e-16L\n",
    "#define __LDBL_HAS_DENORM__ 1\n",
    "#define __LDBL_HAS_INFINITY__ 1\n",
    "#define __LDBL_HAS_QUIET_NAN__ 1\n",
    "#define __LDBL_MANT_DIG__ 53\n",
    "#define __LDBL_MAX__ 1.7976931348623157e+308L\n",
    "#define __LDBL_MAX_10_EXP__ 308\n",
    "#define __LDBL_MAX_EXP__ 1024\n",
    "#define __LDBL_MIN__ 2.2250738585072014e-308L\n",
    "#define __LDBL_MIN_10_EXP__ (-307)\n",
    "#define __LDBL_MIN_EXP__ (-1021)\n",
    "#define __LDBL_NORM_MAX__ 1.7976931348623157e+308L\n",
    "#define __LITTLE_ENDIAN__ 1\n",
    "#define __LLONG_WIDTH__ 64\n",
    "#define __llvm__ 1\n",
    "#define __LONG_LONG_MAX__ 9223372036854775807LL\n",
    "#define __LONG_MAX__ 9223372036854775807L\n",
    "#define __LONG_WIDTH__ 64\n",
    "#define __LP64__ 1\n",
    "#define __MACH__ 1\n",
    "#define __MEMORY_SCOPE_DEVICE 1\n",
    "#define __MEMORY_SCOPE_SINGLE 4\n",
    "#define __MEMORY_SCOPE_SYSTEM 0\n",
    "#define __MEMORY_SCOPE_WRKGRP 2\n",
    "#define __MEMORY_SCOPE_WVFRNT 3\n",
    "#define __NO_MATH_ERRNO__ 1\n",
    "#define __nonnull _Nonnull\n",
    "#define __null_unspecified _Null_unspecified\n",
    "#define __nullable _Nullable\n",
    "#define __OBJC_BOOL_IS_BOOL 1\n",
    "#define __OPENCL_MEMORY_SCOPE_ALL_SVM_DEVICES 3\n",
    "#define __OPENCL_MEMORY_SCOPE_DEVICE 2\n",
    "#define __OPENCL_MEMORY_SCOPE_SUB_GROUP 4\n",
    "#define __OPENCL_MEMORY_SCOPE_WORK_GROUP 1\n",
    "#define __OPENCL_MEMORY_SCOPE_WORK_ITEM 0\n",
    "#define __ORDER_BIG_ENDIAN__ 4321\n",
    "#define __ORDER_LITTLE_ENDIAN__ 1234\n",
    "#define __ORDER_PDP_ENDIAN__ 3412\n",
    "#define __pic__ 2\n",
    "#define __PIC__ 2\n",
    "#define __POINTER_WIDTH__ 64\n",
    "#define __PRAGMA_REDEFINE_EXTNAME 1\n",
    "#define __PTRDIFF_FMTd__ \"ld\"\n",
    "#define __PTRDIFF_FMTi__ \"li\"\n",
    "#define __PTRDIFF_MAX__ 9223372036854775807L\n",
    "#define __PTRDIFF_TYPE__ long int\n",
    "#define __PTRDIFF_WIDTH__ 64\n",
    "#define __REGISTER_PREFIX__ \n",
    "#define __SCHAR_MAX__ 127\n",
    "#define __SHRT_MAX__ 32767\n",
    "#define __SHRT_WIDTH__ 16\n",
    "#define __SIG_ATOMIC_MAX__ 2147483647\n",
    "#define __SIG_ATOMIC_WIDTH__ 32\n",
    "#define __SIZE_FMTo__ \"lo\"\n",
    "#define __SIZE_FMTu__ \"lu\"\n",
    "#define __SIZE_FMTx__ \"lx\"\n",
    "#define __SIZE_FMTX__ \"lX\"\n",
    "#define __SIZE_MAX__ 18446744073709551615UL\n",
    "#define __SIZE_TYPE__ long unsigned int\n",
    "#define __SIZE_WIDTH__ 64\n",
    "#define __SIZEOF_DOUBLE__ 8\n",
    "#define __SIZEOF_FLOAT__ 4\n",
    "#define __SIZEOF_INT__ 4\n",
    "#define __SIZEOF_INT128__ 16\n",
    "#define __SIZEOF_LONG__ 8\n",
    "#define __SIZEOF_LONG_DOUBLE__ 8\n",
    "#define __SIZEOF_LONG_LONG__ 8\n",
    "#define __SIZEOF_POINTER__ 8\n",
    "#define __SIZEOF_PTRDIFF_T__ 8\n",
    "#define __SIZEOF_SHORT__ 2\n",
    "#define __SIZEOF_SIZE_T__ 8\n",
    "#define __SIZEOF_WCHAR_T__ 4\n",
    "#define __SIZEOF_WINT_T__ 4\n",
    "#define __SSP__ 1\n",
    "#define __STDC__ 1\n",
    "#define __STDC_EMBED_EMPTY__ 2\n",
    "#define __STDC_EMBED_FOUND__ 1\n",
    "#define __STDC_EMBED_NOT_FOUND__ 0\n",
    "#define __STDC_HOSTED__ 1\n",
    "#define __STDC_NO_THREADS__ 1\n",
    "#define __STDC_UTF_16__ 1\n",
    "#define __STDC_UTF_32__ 1\n",
    "#define __strong \n",
    "#define __UINT_FAST16_FMTo__ \"ho\"\n",
    "#define __UINT_FAST16_FMTu__ \"hu\"\n",
    "#define __UINT_FAST16_FMTx__ \"hx\"\n",
    "#define __UINT_FAST16_FMTX__ \"hX\"\n",
    "#define __UINT_FAST16_MAX__ 65535\n",
    "#define __UINT_FAST16_TYPE__ unsigned short\n",
    "#define __UINT_FAST32_FMTo__ \"o\"\n",
    "#define __UINT_FAST32_FMTu__ \"u\"\n",
    "#define __UINT_FAST32_FMTx__ \"x\"\n",
    "#define __UINT_FAST32_FMTX__ \"X\"\n",
    "#define __UINT_FAST32_MAX__ 4294967295U\n",
    "#define __UINT_FAST32_TYPE__ unsigned int\n",
    "#define __UINT_FAST64_FMTo__ \"llo\"\n",
    "#define __UINT_FAST64_FMTu__ \"llu\"\n",
    "#define __UINT_FAST64_FMTx__ \"llx\"\n",
    "#define __UINT_FAST64_FMTX__ \"llX\"\n",
    "#define __UINT_FAST64_MAX__ 18446744073709551615ULL\n",
    "#define __UINT_FAST64_TYPE__ long long unsigned int\n",
    "#define __UINT_FAST8_FMTo__ \"hho\"\n",
    "#define __UINT_FAST8_FMTu__ \"hhu\"\n",
    "#define __UINT_FAST8_FMTx__ \"hhx\"\n",
    "#define __UINT_FAST8_FMTX__ \"hhX\"\n",
    "#define __UINT_FAST8_MAX__ 255\n",
    "#define __UINT_FAST8_TYPE__ unsigned char\n",
    "#define __UINT_LEAST16_FMTo__ \"ho\"\n",
    "#define __UINT_LEAST16_FMTu__ \"hu\"\n",
    "#define __UINT_LEAST16_FMTx__ \"hx\"\n",
    "#define __UINT_LEAST16_FMTX__ \"hX\"\n",
    "#define __UINT_LEAST16_MAX__ 65535\n",
    "#define __UINT_LEAST16_TYPE__ unsigned short\n",
    "#define __UINT_LEAST32_FMTo__ \"o\"\n",
    "#define __UINT_LEAST32_FMTu__ \"u\"\n",
    "#define __UINT_LEAST32_FMTx__ \"x\"\n",
    "#define __UINT_LEAST32_FMTX__ \"X\"\n",
    "#define __UINT_LEAST32_MAX__ 4294967295U\n",
    "#define __UINT_LEAST32_TYPE__ unsigned int\n",
    "#define __UINT_LEAST64_FMTo__ \"llo\"\n",
    "#define __UINT_LEAST64_FMTu__ \"llu\"\n",
    "#define __UINT_LEAST64_FMTx__ \"llx\"\n",
    "#define __UINT_LEAST64_FMTX__ \"llX\"\n",
    "#define __UINT_LEAST64_MAX__ 18446744073709551615ULL\n",
    "#define __UINT_LEAST64_TYPE__ long long unsigned int\n",
    "#define __UINT_LEAST8_FMTo__ \"hho\"\n",
    "#define __UINT_LEAST8_FMTu__ \"hhu\"\n",
    "#define __UINT_LEAST8_FMTx__ \"hhx\"\n",
    "#define __UINT_LEAST8_FMTX__ \"hhX\"\n",
    "#define __UINT_LEAST8_MAX__ 255\n",
    "#define __UINT_LEAST8_TYPE__ unsigned char\n",
    "#define __UINT16_C_SUFFIX__ \n",
    "#define __UINT16_C(c) c\n",
    "#define __UINT16_FMTo__ \"ho\"\n",
    "#define __UINT16_FMTu__ \"hu\"\n",
    "#define __UINT16_FMTx__ \"hx\"\n",
    "#define __UINT16_FMTX__ \"hX\"\n",
    "#define __UINT16_MAX__ 65535\n",
    "#define __UINT16_TYPE__ unsigned short\n",
    "#define __UINT32_C_SUFFIX__ U\n",
    "#define __UINT32_C(c) c##U\n",
    "#define __UINT32_FMTo__ \"o\"\n",
    "#define __UINT32_FMTu__ \"u\"\n",
    "#define __UINT32_FMTx__ \"x\"\n",
    "#define __UINT32_FMTX__ \"X\"\n",
    "#define __UINT32_MAX__ 4294967295U\n",
    "#define __UINT32_TYPE__ unsigned int\n",
    "#define __UINT64_C_SUFFIX__ ULL\n",
    "#define __UINT64_C(c) c##ULL\n",
    "#define __UINT64_FMTo__ \"llo\"\n",
    "#define __UINT64_FMTu__ \"llu\"\n",
    "#define __UINT64_FMTx__ \"llx\"\n",
    "#define __UINT64_FMTX__ \"llX\"\n",
    "#define __UINT64_MAX__ 18446744073709551615ULL\n",
    "#define __UINT64_TYPE__ long long unsigned int\n",
    "#define __UINT8_C_SUFFIX__ \n",
    "#define __UINT8_C(c) c\n",
    "#define __UINT8_FMTo__ \"hho\"\n",
    "#define __UINT8_FMTu__ \"hhu\"\n",
    "#define __UINT8_FMTx__ \"hhx\"\n",
    "#define __UINT8_FMTX__ \"hhX\"\n",
    "#define __UINT8_MAX__ 255\n",
    "#define __UINT8_TYPE__ unsigned char\n",
    "#define __UINTMAX_C_SUFFIX__ UL\n",
    "#define __UINTMAX_C(c) c##UL\n",
    "#define __UINTMAX_FMTo__ \"lo\"\n",
    "#define __UINTMAX_FMTu__ \"lu\"\n",
    "#define __UINTMAX_FMTx__ \"lx\"\n",
    "#define __UINTMAX_FMTX__ \"lX\"\n",
    "#define __UINTMAX_MAX__ 18446744073709551615UL\n",
    "#define __UINTMAX_TYPE__ long unsigned int\n",
    "#define __UINTMAX_WIDTH__ 64\n",
    "#define __UINTPTR_FMTo__ \"lo\"\n",
    "#define __UINTPTR_FMTu__ \"lu\"\n",
    "#define __UINTPTR_FMTx__ \"lx\"\n",
    "#define __UINTPTR_FMTX__ \"lX\"\n",
    "#define __UINTPTR_MAX__ 18446744073709551615UL\n",
    "#define __UINTPTR_TYPE__ long unsigned int\n",
    "#define __UINTPTR_WIDTH__ 64\n",
    "#define __unsafe_unretained \n",
    "#define __USER_LABEL_PREFIX__ _\n",
    "#define __VERSION__ \"Apple LLVM 21.0.0 (clang-2100.3.34.2)\"\n",
    "#define __WCHAR_MAX__ 2147483647\n",
    "#define __WCHAR_TYPE__ int\n",
    "#define __WCHAR_WIDTH__ 32\n",
    "#define __weak __attribute__((objc_gc(weak)))\n",
    "#define __WINT_MAX__ 2147483647\n",
    "#define __WINT_TYPE__ int\n",
    "#define __WINT_WIDTH__ 32\n",
    "#define _HAS_BUILTIN_AVAILABLE_FEATS 1\n",
    "#define _LP64 1\n",
    "#define TARGET_IPHONE_SIMULATOR 0\n",
    "#define TARGET_OS_ARROW 1\n",
    "#define TARGET_OS_BRIDGE 0\n",
    "#define TARGET_OS_DRIVERKIT 0\n",
    "#define TARGET_OS_EMBEDDED 0\n",
    "#define TARGET_OS_FIRMWARE 0\n",
    "#define TARGET_OS_IOS 0\n",
    "#define TARGET_OS_IOSMAC 0\n",
    "#define TARGET_OS_IPHONE 0\n",
    "#define TARGET_OS_KERNELKIT 0\n",
    "#define TARGET_OS_LINUX 0\n",
    "#define TARGET_OS_MAC 1\n",
    "#define TARGET_OS_MACCATALYST 0\n",
    "#define TARGET_OS_NANO 0\n",
    "#define TARGET_OS_OSX 1\n",
    "#define TARGET_OS_SIMULATOR 0\n",
    "#define TARGET_OS_TV 0\n",
    "#define TARGET_OS_UEFI 0\n",
    "#define TARGET_OS_UIKITFORMAC 0\n",
    "#define TARGET_OS_UNIX 0\n",
    "#define TARGET_OS_VISION 0\n",
    "#define TARGET_OS_WATCH 0\n",
    "#define TARGET_OS_WIN32 0\n",
    "#define TARGET_OS_WINDOWS 0\n",
    "#define TARGET_OS_XR 0\n",
};

// What C23 adds
static const char *const PP_PREDEFINED_C23[] = {
    "#define __CHAR8_TYPE__ unsigned char\n",
    "#define __CLANG_ATOMIC_CHAR8_T_LOCK_FREE 2\n",
    "#define __GCC_ATOMIC_CHAR8_T_LOCK_FREE 2\n",
    "#define __SIZE_FMTB__ \"lB\"\n",
    "#define __SIZE_FMTb__ \"lb\"\n",
    "#define __UINT16_FMTB__ \"hB\"\n",
    "#define __UINT16_FMTb__ \"hb\"\n",
    "#define __UINT32_FMTB__ \"B\"\n",
    "#define __UINT32_FMTb__ \"b\"\n",
    "#define __UINT64_FMTB__ \"llB\"\n",
    "#define __UINT64_FMTb__ \"llb\"\n",
    "#define __UINT8_FMTB__ \"hhB\"\n",
    "#define __UINT8_FMTb__ \"hhb\"\n",
    "#define __UINTMAX_FMTB__ \"lB\"\n",
    "#define __UINTMAX_FMTb__ \"lb\"\n",
    "#define __UINTPTR_FMTB__ \"lB\"\n",
    "#define __UINTPTR_FMTb__ \"lb\"\n",
    "#define __UINT_FAST16_FMTB__ \"hB\"\n",
    "#define __UINT_FAST16_FMTb__ \"hb\"\n",
    "#define __UINT_FAST32_FMTB__ \"B\"\n",
    "#define __UINT_FAST32_FMTb__ \"b\"\n",
    "#define __UINT_FAST64_FMTB__ \"llB\"\n",
    "#define __UINT_FAST64_FMTb__ \"llb\"\n",
    "#define __UINT_FAST8_FMTB__ \"hhB\"\n",
    "#define __UINT_FAST8_FMTb__ \"hhb\"\n",
    "#define __UINT_LEAST16_FMTB__ \"hB\"\n",
    "#define __UINT_LEAST16_FMTb__ \"hb\"\n",
    "#define __UINT_LEAST32_FMTB__ \"B\"\n",
    "#define __UINT_LEAST32_FMTb__ \"b\"\n",
    "#define __UINT_LEAST64_FMTB__ \"llB\"\n",
    "#define __UINT_LEAST64_FMTb__ \"llb\"\n",
    "#define __UINT_LEAST8_FMTB__ \"hhB\"\n",
    "#define __UINT_LEAST8_FMTb__ \"hhb\"\n",
};

// --------------------------------------
// The compiler's own headers
//
// The C library leaves these to the compiler, because they rest on its
// builtins. They are found in the directory <fastcc>, searched before the
// system ones.

static const PPHeader PP_HEADERS[] = {
    {"stdarg.h",
     "#ifndef __need___va_list\n"
     "#ifndef __STDARG_H\n"
     "#define __STDARG_H\n"
     "#ifndef _VA_LIST\n"
     "typedef __builtin_va_list va_list;\n"
     "#define _VA_LIST\n"
     "#endif\n"
     "#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L\n"
     "#define va_start(ap, ...) __builtin_c23_va_start(ap, __VA_ARGS__)\n"
     "#else\n"
     "#define va_start(ap, param) __builtin_va_start(ap, param)\n"
     "#endif\n"
     "#define va_end(ap) __builtin_va_end(ap)\n"
     "#define va_arg(ap, type) __builtin_va_arg(ap, type)\n"
     "#define __va_copy(d, s) __builtin_va_copy(d, s)\n"
     "#if !defined(__STRICT_ANSI__) || __STDC_VERSION__ >= 199901L\n"
     "#define va_copy(dest, src) __builtin_va_copy(dest, src)\n"
     "#endif\n"
     "#endif\n"
     "#endif\n"
     "#ifndef __GNUC_VA_LIST\n"
     "#define __GNUC_VA_LIST 1\n"
     "typedef __builtin_va_list __gnuc_va_list;\n"
     "#endif\n"
     "#undef __need___va_list\n"},
    {"stdbool.h",
     "#ifndef __STDBOOL_H\n"
     "#define __STDBOOL_H\n"
     "#define __bool_true_false_are_defined 1\n"
     "#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 202311L\n"
     "#define bool _Bool\n"
     "#define true 1\n"
     "#define false 0\n"
     "#endif\n"
     "#endif\n"},
    {"stdalign.h",
     "#ifndef __STDALIGN_H\n"
     "#define __STDALIGN_H\n"
     "#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 202311L\n"
     "#define alignas _Alignas\n"
     "#define alignof _Alignof\n"
     "#define __alignas_is_defined 1\n"
     "#define __alignof_is_defined 1\n"
     "#endif\n"
     "#endif\n"},
    {"stdnoreturn.h",
     "#ifndef __STDNORETURN_H\n"
     "#define __STDNORETURN_H\n"
     "#define noreturn _Noreturn\n"
     "#endif\n"},
    {"stdckdint.h",
     "#ifndef __STDCKDINT_H\n"
     "#define __STDCKDINT_H\n"
     "#define __STDC_VERSION_STDCKDINT_H__ 202311L\n"
     "#define ckd_add(R, A, B) __builtin_add_overflow((A), (B), (R))\n"
     "#define ckd_sub(R, A, B) __builtin_sub_overflow((A), (B), (R))\n"
     "#define ckd_mul(R, A, B) __builtin_mul_overflow((A), (B), (R))\n"
     "#endif\n"},
    {"stdatomic.h",
     "#ifndef __STDATOMIC_H\n"
     "#define __STDATOMIC_H\n"
     "#if __STDC_HOSTED__ && __has_include_next(<stdatomic.h>)\n"
     "#include_next <stdatomic.h>\n"
     "#else\n"
     "#include <stddef.h>\n"
     "#include <stdint.h>\n"
     "#define ATOMIC_BOOL_LOCK_FREE __CLANG_ATOMIC_BOOL_LOCK_FREE\n"
     "#define ATOMIC_CHAR_LOCK_FREE __CLANG_ATOMIC_CHAR_LOCK_FREE\n"
     "#define ATOMIC_CHAR16_T_LOCK_FREE __CLANG_ATOMIC_CHAR16_T_LOCK_FREE\n"
     "#define ATOMIC_CHAR32_T_LOCK_FREE __CLANG_ATOMIC_CHAR32_T_LOCK_FREE\n"
     "#define ATOMIC_WCHAR_T_LOCK_FREE __CLANG_ATOMIC_WCHAR_T_LOCK_FREE\n"
     "#define ATOMIC_SHORT_LOCK_FREE __CLANG_ATOMIC_SHORT_LOCK_FREE\n"
     "#define ATOMIC_INT_LOCK_FREE __CLANG_ATOMIC_INT_LOCK_FREE\n"
     "#define ATOMIC_LONG_LOCK_FREE __CLANG_ATOMIC_LONG_LOCK_FREE\n"
     "#define ATOMIC_LLONG_LOCK_FREE __CLANG_ATOMIC_LLONG_LOCK_FREE\n"
     "#define ATOMIC_POINTER_LOCK_FREE __CLANG_ATOMIC_POINTER_LOCK_FREE\n"
     "#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 202311L\n"
     "#define ATOMIC_VAR_INIT(value) (value)\n"
     "#endif\n"
     "#define atomic_init __c11_atomic_init\n"
     "typedef enum memory_order {\n"
     "  memory_order_relaxed = __ATOMIC_RELAXED,\n"
     "  memory_order_consume = __ATOMIC_CONSUME,\n"
     "  memory_order_acquire = __ATOMIC_ACQUIRE,\n"
     "  memory_order_release = __ATOMIC_RELEASE,\n"
     "  memory_order_acq_rel = __ATOMIC_ACQ_REL,\n"
     "  memory_order_seq_cst = __ATOMIC_SEQ_CST\n"
     "} memory_order;\n"
     "#define kill_dependency(y) (y)\n"
     "void atomic_thread_fence(memory_order);\n"
     "void atomic_signal_fence(memory_order);\n"
     "#define atomic_thread_fence(order) __c11_atomic_thread_fence(order)\n"
     "#define atomic_signal_fence(order) __c11_atomic_signal_fence(order)\n"
     "#define atomic_is_lock_free(obj) __c11_atomic_is_lock_free(sizeof(*(obj)))\n"
     "#include <__stdatomic_types.h>\n"
     "#include <__stdatomic_ops.h>\n"
     "#endif\n"
     "#endif\n"},
    // stdatomic.h in pieces, each a string literal C99 compilers must take
    {"__stdatomic_types.h",
     "#ifndef __STDATOMIC_TYPES_H\n"
     "#define __STDATOMIC_TYPES_H\n"
     "typedef _Atomic(_Bool) atomic_bool;\n"
     "typedef _Atomic(char) atomic_char;\n"
     "typedef _Atomic(signed char) atomic_schar;\n"
     "typedef _Atomic(unsigned char) atomic_uchar;\n"
     "typedef _Atomic(short) atomic_short;\n"
     "typedef _Atomic(unsigned short) atomic_ushort;\n"
     "typedef _Atomic(int) atomic_int;\n"
     "typedef _Atomic(unsigned int) atomic_uint;\n"
     "typedef _Atomic(long) atomic_long;\n"
     "typedef _Atomic(unsigned long) atomic_ulong;\n"
     "typedef _Atomic(long long) atomic_llong;\n"
     "typedef _Atomic(unsigned long long) atomic_ullong;\n"
     "typedef _Atomic(uint_least16_t) atomic_char16_t;\n"
     "typedef _Atomic(uint_least32_t) atomic_char32_t;\n"
     "typedef _Atomic(wchar_t) atomic_wchar_t;\n"
     "typedef _Atomic(int_least8_t) atomic_int_least8_t;\n"
     "typedef _Atomic(uint_least8_t) atomic_uint_least8_t;\n"
     "typedef _Atomic(int_least16_t) atomic_int_least16_t;\n"
     "typedef _Atomic(uint_least16_t) atomic_uint_least16_t;\n"
     "typedef _Atomic(int_least32_t) atomic_int_least32_t;\n"
     "typedef _Atomic(uint_least32_t) atomic_uint_least32_t;\n"
     "typedef _Atomic(int_least64_t) atomic_int_least64_t;\n"
     "typedef _Atomic(uint_least64_t) atomic_uint_least64_t;\n"
     "typedef _Atomic(int_fast8_t) atomic_int_fast8_t;\n"
     "typedef _Atomic(uint_fast8_t) atomic_uint_fast8_t;\n"
     "typedef _Atomic(int_fast16_t) atomic_int_fast16_t;\n"
     "typedef _Atomic(uint_fast16_t) atomic_uint_fast16_t;\n"
     "typedef _Atomic(int_fast32_t) atomic_int_fast32_t;\n"
     "typedef _Atomic(uint_fast32_t) atomic_uint_fast32_t;\n"
     "typedef _Atomic(int_fast64_t) atomic_int_fast64_t;\n"
     "typedef _Atomic(uint_fast64_t) atomic_uint_fast64_t;\n"
     "typedef _Atomic(intptr_t) atomic_intptr_t;\n"
     "typedef _Atomic(uintptr_t) atomic_uintptr_t;\n"
     "typedef _Atomic(size_t) atomic_size_t;\n"
     "typedef _Atomic(ptrdiff_t) atomic_ptrdiff_t;\n"
     "typedef _Atomic(intmax_t) atomic_intmax_t;\n"
     "typedef _Atomic(uintmax_t) atomic_uintmax_t;\n"
     "#endif\n"},
    {"__stdatomic_ops.h",
     "#ifndef __STDATOMIC_OPS_H\n"
     "#define __STDATOMIC_OPS_H\n"
     "#define atomic_store(object, desired) __c11_atomic_store(object, desired, __ATOMIC_SEQ_CST)\n"
     "#define atomic_store_explicit __c11_atomic_store\n"
     "#define atomic_load(object) __c11_atomic_load(object, __ATOMIC_SEQ_CST)\n"
     "#define atomic_load_explicit __c11_atomic_load\n"
     "#define atomic_exchange(object, desired) __c11_atomic_exchange(object, desired, __ATOMIC_SEQ_CST)\n"
     "#define atomic_exchange_explicit __c11_atomic_exchange\n"
     "#define atomic_compare_exchange_strong(object, expected, desired) __c11_atomic_compare_exchange_strong(object, expected, desired, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)\n"
     "#define atomic_compare_exchange_strong_explicit __c11_atomic_compare_exchange_strong\n"
     "#define atomic_compare_exchange_weak(object, expected, desired) __c11_atomic_compare_exchange_weak(object, expected, desired, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)\n"
     "#define atomic_compare_exchange_weak_explicit __c11_atomic_compare_exchange_weak\n"
     "#define atomic_fetch_add(object, operand) __c11_atomic_fetch_add(object, operand, __ATOMIC_SEQ_CST)\n"
     "#define atomic_fetch_add_explicit __c11_atomic_fetch_add\n"
     "#define atomic_fetch_sub(object, operand) __c11_atomic_fetch_sub(object, operand, __ATOMIC_SEQ_CST)\n"
     "#define atomic_fetch_sub_explicit __c11_atomic_fetch_sub\n"
     "#define atomic_fetch_or(object, operand) __c11_atomic_fetch_or(object, operand, __ATOMIC_SEQ_CST)\n"
     "#define atomic_fetch_or_explicit __c11_atomic_fetch_or\n"
     "#define atomic_fetch_xor(object, operand) __c11_atomic_fetch_xor(object, operand, __ATOMIC_SEQ_CST)\n"
     "#define atomic_fetch_xor_explicit __c11_atomic_fetch_xor\n"
     "#define atomic_fetch_and(object, operand) __c11_atomic_fetch_and(object, operand, __ATOMIC_SEQ_CST)\n"
     "#define atomic_fetch_and_explicit __c11_atomic_fetch_and\n"
     "typedef struct atomic_flag { atomic_bool _Value; } atomic_flag;\n"
     "#define ATOMIC_FLAG_INIT {0}\n"
     "_Bool atomic_flag_test_and_set(volatile atomic_flag *);\n"
     "_Bool atomic_flag_test_and_set_explicit(volatile atomic_flag *, memory_order);\n"
     "void atomic_flag_clear(volatile atomic_flag *);\n"
     "void atomic_flag_clear_explicit(volatile atomic_flag *, memory_order);\n"
     "#define atomic_flag_test_and_set(object) __c11_atomic_exchange(&(object)->_Value, 1, __ATOMIC_SEQ_CST)\n"
     "#define atomic_flag_test_and_set_explicit(object, order) __c11_atomic_exchange(&(object)->_Value, 1, order)\n"
     "#define atomic_flag_clear(object) __c11_atomic_store(&(object)->_Value, 0, __ATOMIC_SEQ_CST)\n"
     "#define atomic_flag_clear_explicit(object, order) __c11_atomic_store(&(object)->_Value, 0, order)\n"
     "#endif\n"},
    {"varargs.h", "#error \"Please use <stdarg.h> instead of <varargs.h>\"\n"},
};

static const u32 PP_HEADER_COUNT = LEX_COUNT(PP_HEADERS);

// <arm_neon.h> and <arm_acle.h>, from src/neon.c: their pieces joined by
// pp_global_init
static struct {
  const char *name;
  const char *const *pieces;
  u32 count;
  char *text;
} pp_arm_headers[] = {
    {"arm_neon.h", PP_NEON, LEX_COUNT(PP_NEON), NULL},
    {"arm_acle.h", PP_ACLE, LEX_COUNT(PP_ACLE), NULL},
};

static void pp_arm_headers_init(void) {
  for (u32 h = 0; h < LEX_COUNT(pp_arm_headers); h++) {
    u64 n = 0;
    for (u32 i = 0; i < pp_arm_headers[h].count; i++) {
      n += strlen(pp_arm_headers[h].pieces[i]);
    }
    char *text = ArenaPush(ArenaNew(n + 4096), n + 1, 1);
    u64 at = 0;
    for (u32 i = 0; i < pp_arm_headers[h].count; i++) {
      u64 m = strlen(pp_arm_headers[h].pieces[i]);
      memcpy(text + at, pp_arm_headers[h].pieces[i], m);
      at += m;
    }
    text[at] = 0;
    pp_arm_headers[h].text = text;
  }
}

// --------------------------------------
// Maps from strings
//
// Open addressing over a string's 64-bit hash, in an arena, doubling at half
// full. Keys are copied in, null-terminated.

struct PPMap {
  Arena *arena;
  u64 cap, count;
  u64 *hashes; // 0: empty
  const char **keys;
  u32 *lens;
  u64 *vals;
};

static u64 pp_hash(const void *s, u64 len) {
  u64 h = ident_hash64(s, (u32)len);
  return h != 0 ? h : 1;
}

static void pp_map_alloc(PPMap *m, u64 cap) {
  m->cap = cap;
  m->hashes = ArenaPush(m->arena, cap * 8, 8);
  memset(m->hashes, 0, cap * 8);
  m->keys = ArenaPush(m->arena, cap * sizeof(char *), 8);
  m->lens = ArenaPush(m->arena, cap * 4, 4);
  m->vals = ArenaPush(m->arena, cap * 8, 8);
}

static PPMap *pp_map_new(Arena *arena) {
  PPMap *m = ArenaPush(arena, sizeof(PPMap), 8);
  memset(m, 0, sizeof(*m));
  m->arena = arena;
  pp_map_alloc(m, 64);
  return m;
}

static u64 pp_map_slot(const PPMap *m, const char *key, u32 len, u64 h) {
  u64 i = h & (m->cap - 1);
  while (m->hashes[i] != 0 &&
         !(m->hashes[i] == h && m->lens[i] == len &&
           memcmp(m->keys[i], key, len) == 0)) {
    i = (i + 1) & (m->cap - 1);
  }
  return i;
}

// The value for key, or NULL
static u64 *pp_map_find(PPMap *m, const char *key, u32 len) {
  u64 i = pp_map_slot(m, key, len, pp_hash(key, len));
  return m->hashes[i] != 0 ? &m->vals[i] : NULL;
}

// The value for key, added as 0 if new, which sets *added
static u64 *pp_map_add(PPMap *m, const char *key, u32 len, bool *added) {
  u64 h = pp_hash(key, len);
  u64 i = pp_map_slot(m, key, len, h);
  *added = m->hashes[i] == 0;
  if (!*added) {
    return &m->vals[i];
  }
  if ((m->count + 1) * 2 > m->cap) {
    PPMap old = *m;
    pp_map_alloc(m, m->cap * 2);
    for (u64 j = 0; j < old.cap; j++) {
      if (old.hashes[j] != 0) {
        u64 k = pp_map_slot(m, old.keys[j], old.lens[j], old.hashes[j]);
        m->hashes[k] = old.hashes[j];
        m->keys[k] = old.keys[j];
        m->lens[k] = old.lens[j];
        m->vals[k] = old.vals[j];
      }
    }
    i = pp_map_slot(m, key, len, h);
  }
  char *copy = ArenaPush(m->arena, (u64)len + 1, 1);
  memcpy(copy, key, len);
  copy[len] = 0;
  m->hashes[i] = h;
  m->keys[i] = copy;
  m->lens[i] = len;
  m->vals[i] = 0;
  m->count++;
  return &m->vals[i];
}

// --------------------------------------
// Buffers as arrays

#define PP_AT(buf, type, i) (((type *)(void *)(buf).data)[i])
#define PP_COUNT(buf, type) ((u32)((buf).len / sizeof(type)))

static void *pp_push(Buf *b, u64 size) {
  void *p = BufExtend(b, size);
  memset(p, 0, size);
  return p;
}

static void pp_truncate(Buf *b, u32 count, u64 size) { b->len = count * size; }

static PPSrc *pp_top(PP *pp) {
  u32 n = PP_COUNT(pp->srcs, PPSrc);
  return n > 0 ? &PP_AT(pp->srcs, PPSrc, n - 1) : NULL;
}

static PPInst *pp_inst(PP *pp, u32 i) { return &PP_AT(pp->insts, PPInst, i); }

static PPFile *pp_file(PP *pp, u32 i) { return &PP_AT(pp->files, PPFile, i); }

static PPMacro *pp_macro(PP *pp, u32 m) { return &PP_AT(pp->macros, PPMacro, m); }

// --------------------------------------
// Spellings

// Copies a spelling into the spelling buffer and returns its offset there.
// At least one zero byte follows it, so it also reads as a C string.
static u32 pp_spell_add(PP *pp, const void *s, u32 len) {
  u64 pad = 4 - (len & 3);
  u8 *p = BufExtend(&pp->spell, 4 + (u64)len + pad);
  memcpy(p, &len, 4);
  memcpy(p + 4, s, len);
  memset(p + 4 + len, 0, pad);
  return (u32)(p + 4 - pp->spell.data);
}

static const u8 *pp_spell_at(const PP *pp, u32 offset) {
  return pp->spell.data + offset;
}

static bool pp_has_spell(u8 kind) {
  return kind == TOK_NUMBER || kind == TOK_CHAR || kind == TOK_STRING ||
         kind == TOK_HEADER_NAME || kind == TOK_OTHER;
}

// The bytes of a token's spelling, *len of them
// The punctuators' spelling lengths, and for each byte the bytes that would
// join it into a longer punctuator or a comment if printed right after it.
// pp_global_init fills both, before any thread uses them.
static u8 pp_punct_len[TOK_KIND_COUNT];
static u64 pp_joins[128][2];

static const char *const PP_JOINING_PAIRS[] = {
    "++", "--", "->", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
    "*=", "/=", "%=", "+=", "-=", "&=", "^=", "|=", "##", "..", "//",
    "/*", "<:", ":>", "<%", "%>", "%:", "::"};

static void pp_tables_init(void) {
  for (u32 k = TOK_LBRACKET; k < TOK_KIND_COUNT; k++) {
    pp_punct_len[k] = (u8)strlen(TOK_SPELLINGS[k]);
  }
  for (u32 i = 0; i < LEX_COUNT(PP_JOINING_PAIRS); i++) {
    u8 x = (u8)PP_JOINING_PAIRS[i][0], y = (u8)PP_JOINING_PAIRS[i][1];
    pp_joins[x][y >> 6] |= (u64)1 << (y & 63);
  }
}

// An empty internal string: a zero length, then the terminator. A plain
// "" has no length before it for StrLen to read.
static const u8 pp_empty_str[5] = {0};
#define PP_EMPTY_STR (pp_empty_str + 4)

static const u8 *pp_spelling(const PP *pp, const PPToken *t, u32 *len) {
  if (t->kind == TOK_IDENT) {
    const u8 *name = ident_name(pp->idents, t->payload);
    *len = StrLen(name);
    return name;
  }
  if (t->kind >= TOK_LBRACKET && t->kind < TOK_KIND_COUNT) {
    if (t->payload == 1) {
      const char *sp = lex_digraph_spelling(t->kind);
      *len = (u32)strlen(sp);
      return (const u8 *)sp;
    }
    *len = pp_punct_len[t->kind];
    return (const u8 *)TOK_SPELLINGS[t->kind];
  }
  if (pp_has_spell(t->kind)) {
    const u8 *sp = pp_spell_at(pp, t->payload);
    *len = StrLen(sp);
    return sp;
  }
  *len = 0;
  return (const u8 *)"";
}

static bool pp_is_ident(const PPToken *t, u32 id) {
  return t->kind == TOK_IDENT && t->payload == id;
}

// --------------------------------------
// Diagnostics
//
// Written as Clang writes them, with the includes that led to the file.

static u32 pp_inst_of(PP *pp, u32 loc) {
  u32 lo = 0, hi = PP_COUNT(pp->insts, PPInst);
  while (hi - lo > 1) {
    u32 mid = (lo + hi) / 2;
    if (pp_inst(pp, mid)->base <= loc) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  return lo;
}

static void pp_loc_line(PP *pp, u32 loc, const char **path, u32 *line,
                        u32 *col) {
  PPInst *in = pp_inst(pp, pp_inst_of(pp, loc));
  PPFile *f = pp_file(pp, in->file);
  *path = f->path;
  lex_line_col(f->lexed, loc - in->base, line, col);
}

static void pp_diag_text(PP *pp, const char *s) {
  BufAppend(&pp->diag, s, strlen(s));
}

static void pp_diag_includes(PP *pp, u32 inst) {
  u32 parent = pp_inst(pp, inst)->parent_loc;
  if (parent == LEX_NONE) {
    return;
  }
  pp_diag_includes(pp, pp_inst_of(pp, parent));
  const char *path;
  u32 line, col;
  pp_loc_line(pp, parent, &path, &line, &col);
  char text[PP_PATH_MAX + 64];
  snprintf(text, sizeof(text), "In file included from %s:%u:\n", path, line);
  pp_diag_text(pp, text);
}

// Reports what is wrong at loc, or for the whole unit if loc is LEX_NONE.
// severity is "fatal error", "error", "warning" or "note". After a fatal
// error nothing more is reported, as in Clang.
static void pp_diag(PP *pp, u32 loc, const char *severity, const char *fmt,
                    ...) {
  if (pp->fatal_seen) {
    return;
  }
  char msg[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  char text[PP_PATH_MAX + 1200];
  if (loc == LEX_NONE || PP_COUNT(pp->insts, PPInst) == 0) {
    snprintf(text, sizeof(text), "fastcc: %s: %s\n", severity, msg);
  } else {
    pp_diag_includes(pp, pp_inst_of(pp, loc));
    const char *path;
    u32 line, col;
    pp_loc_line(pp, loc, &path, &line, &col);
    snprintf(text, sizeof(text), "%s:%u:%u: %s: %s\n", path, line, col,
             severity, msg);
  }
  pp_diag_text(pp, text);
  if (severity[0] == 'e' || severity[0] == 'f') {
    pp->errors++;
  }
  if (severity[0] == 'f') {
    pp->fatal_seen = true;
  }
}

// Reports a file's lexer diagnostics up to offset, or drops them when the
// group they are in is skipped
static void pp_lex_diags(PP *pp, PPSrc *s, u32 offset, bool report) {
  PPFile *f = pp_file(pp, s->file);
  const LexedFile *lf = f->lexed;
  u32 base = pp_inst(pp, s->inst)->base;
  for (; s->next_diag < lf->diag_count &&
         lf->diags[s->next_diag].offset <= offset;
       s->next_diag++) {
    const LexDiag *d = &lf->diags[s->next_diag];
    if (!report) {
      continue;
    }
    u32 loc = base + d->offset;
    switch (d->code) {
    case LEX_DIAG_UNTERMINATED_COMMENT:
      pp_diag(pp, loc, "error", "unterminated /* comment");
      break;
    case LEX_DIAG_UNTERMINATED_CHAR:
      pp_diag(pp, loc, "warning", "missing terminating ' character");
      break;
    case LEX_DIAG_UNTERMINATED_STRING:
      pp_diag(pp, loc, "warning", "missing terminating '\"' character");
      break;
    default:
      break; // the parser reports the rest
    }
  }
}

// --------------------------------------
// Macro table

static u32 pp_macro_of(const PP *pp, u32 id) {
  const u32 *page = pp->pages[id >> PP_PAGE_BITS];
  return page != NULL ? page[id & ((1u << PP_PAGE_BITS) - 1)] : 0;
}

static void pp_macro_set(PP *pp, u32 id, u32 m) {
  u32 p = id >> PP_PAGE_BITS;
  if (pp->pages[p] == NULL) {
    if (m == 0) {
      return;
    }
    u64 size = sizeof(u32) << PP_PAGE_BITS;
    pp->pages[p] = ArenaPush(pp->arena, size, 64);
    memset(pp->pages[p], 0, size);
    BufAppend(&pp->touched, &p, 4);
  }
  pp->pages[p][id & ((1u << PP_PAGE_BITS) - 1)] = m;
}

static u32 pp_macro_new(PP *pp, u32 name, u8 kind, u32 loc) {
  u32 m = PP_COUNT(pp->macros, PPMacro);
  PPMacro *mac = pp_push(&pp->macros, sizeof(PPMacro));
  mac->name = name;
  mac->kind = kind;
  mac->def_loc = loc;
  mac->body = PP_COUNT(pp->bodies, PPToken);
  mac->params = PP_COUNT(pp->param_ids, u32);
  return m;
}

// --------------------------------------
// Sources

// Turns token i of a file into a PPToken, copying a literal's spelling
static void pp_file_token(PP *pp, const PPSrc *s, u32 i, PPToken *t) {
  const LexedFile *f = pp_file(pp, s->file)->lexed;
  u8 k = f->kinds[i];
  t->kind = k & TOK_KIND_MASK;
  t->flags = (k & TOK_SPACE ? PP_SPACE : 0) | (k & TOK_BOL ? PP_BOL : 0);
  t->loc = pp_inst(pp, s->inst)->base + f->offsets[i];
  t->expansion = 0;
  t->aux = 0;
  t->payload = f->payloads[i];
  if (pp_has_spell(t->kind)) {
    const u8 *sp = f->literals + f->payloads[i];
    t->payload = pp_spell_add(pp, sp, StrLen(sp));
  }
}

static u8 pp_file_kind(PP *pp, const PPSrc *s, u32 i) {
  return pp_file(pp, s->file)->lexed->kinds[i];
}

// Pushes a list of n tokens, which must not be in toks, to read next.
// macro, unless 0, is disabled until the list is popped.
static void pp_push_tokens(PP *pp, const PPToken *t, u32 n, u32 macro) {
  PPSrc *s = pp_push(&pp->srcs, sizeof(PPSrc));
  s->kind = PP_SRC_TOKENS;
  s->macro = macro;
  s->start = PP_COUNT(pp->toks, PPToken);
  s->pos = 0;
  s->end = n;
  BufAppend(&pp->toks, t, (u64)n * sizeof(PPToken));
  if (macro != 0) {
    pp_macro(pp, macro)->flags |= PP_MACRO_DISABLED;
  }
}

static void pp_pop(PP *pp) {
  PPSrc *s = pp_top(pp);
  if (s->kind == PP_SRC_TOKENS) {
    pp_truncate(&pp->toks, s->start, sizeof(PPToken));
    if (s->macro != 0) {
      pp_macro(pp, s->macro)->flags &= ~PP_MACRO_DISABLED;
    }
  } else {
    pp->depth--;
  }
  pp->srcs.len -= sizeof(PPSrc);
}

static void pp_directive(PP *pp, PPSrc *s);

// The next token as it stands, with no macro expanded. Directives at the
// start of a file's lines are run on the way. At the end of a file it gives
// an EOF token and stays there; a token list's END token is given once.
static void pp_next_raw(PP *pp, PPToken *t) {
  for (;;) {
    PPSrc *s = pp_top(pp);
    if (pp->fatal || s == NULL) {
      memset(t, 0, sizeof(*t));
      t->kind = PP_TOK_EOF;
      t->loc = LEX_NONE;
      return;
    }
    if (s->kind == PP_SRC_TOKENS) {
      if (s->pos == s->end) {
        pp_pop(pp);
        continue;
      }
      *t = PP_AT(pp->toks, PPToken, s->start + s->pos++);
      return;
    }
    if (pp->nest == 0 && pp->events.len > 0) {
      *t = PP_AT(pp->events, PPToken, 0);
      u32 n = PP_COUNT(pp->events, PPToken);
      memmove(pp->events.data, pp->events.data + sizeof(PPToken),
              (u64)(n - 1) * sizeof(PPToken));
      pp->events.len -= sizeof(PPToken);
      return;
    }
    const LexedFile *f = pp_file(pp, s->file)->lexed;
    if (s->pos == s->end) {
      pp_lex_diags(pp, s, UINT32_MAX, true);
      memset(t, 0, sizeof(*t));
      t->kind = PP_TOK_EOF;
      t->loc = pp_inst(pp, s->inst)->base + (u32)f->size;
      return;
    }
    u8 k = f->kinds[s->pos];
    if ((k & (TOK_KIND_MASK | TOK_BOL)) == (TOK_HASH | TOK_BOL)) {
      pp_directive(pp, s);
      continue;
    }
    pp_lex_diags(pp, s, f->offsets[s->pos], true);
    pp_file_token(pp, s, s->pos, t);
    s->pos++;
    if (s->guard_closed) {
      s->guard = 0; // a token after the guard's #endif
    }
    return;
  }
}

// Puts back the token pp_next_raw just gave, which must be an EOF or END
static void pp_unread(PP *pp, const PPToken *t) {
  PPSrc *s = pp_top(pp);
  if (t->kind == PP_TOK_END && s->kind == PP_SRC_TOKENS) {
    s->pos--;
  }
}

// Whether the next token is (, looking through used-up token lists but not
// past the end of a file, without reading anything
static bool pp_peek_lparen(PP *pp) {
  for (u32 i = PP_COUNT(pp->srcs, PPSrc); i-- > 0;) {
    PPSrc *s = &PP_AT(pp->srcs, PPSrc, i);
    if (s->kind == PP_SRC_TOKENS) {
      if (s->pos < s->end) {
        return PP_AT(pp->toks, PPToken, s->start + s->pos).kind == TOK_LPAREN;
      }
      continue;
    }
    if (s->pos < s->end) {
      u8 k = pp_file_kind(pp, s, s->pos);
      return (k & TOK_KIND_MASK) == TOK_LPAREN;
    }
    return false;
  }
  return false;
}

// Reads the rest of a directive's line into pp->line, from position from.
// Returns the number of tokens, and leaves the file at the next line.
static u32 pp_read_line(PP *pp, PPSrc *s, u32 from) {
  BufReset(&pp->line);
  u32 i = from;
  for (; i < s->end && !(pp_file_kind(pp, s, i) & TOK_BOL); i++) {
    PPToken *t = BufExtend(&pp->line, sizeof(PPToken));
    pp_file_token(pp, s, i, t);
  }
  s->pos = i;
  return PP_COUNT(pp->line, PPToken);
}

// --------------------------------------
// Skipping groups

static void pp_directives_ready(PP *pp, PPFile *f) {
  if (f->directives_ready) {
    return;
  }
  const LexedFile *lf = f->lexed;
  u32 n = 0;
  for (u32 i = 0; i < lf->token_count; i++) {
    n += (lf->kinds[i] & (TOK_KIND_MASK | TOK_BOL)) == (TOK_HASH | TOK_BOL);
  }
  f->directives = ArenaPush(pp->arena, (u64)n * 4 + 4, 4);
  n = 0;
  for (u32 i = 0; i < lf->token_count; i++) {
    if ((lf->kinds[i] & (TOK_KIND_MASK | TOK_BOL)) == (TOK_HASH | TOK_BOL)) {
      f->directives[n++] = i;
    }
  }
  f->directive_count = n;
  f->directives_ready = true;
}

// The identifier naming the directive whose # is at token d, or 0
static u32 pp_directive_name(PP *pp, const PPSrc *s, u32 d) {
  if (d + 1 >= s->end) {
    return 0;
  }
  const LexedFile *f = pp_file(pp, s->file)->lexed;
  u8 k = f->kinds[d + 1];
  if ((k & TOK_BOL) || (k & TOK_KIND_MASK) != TOK_IDENT) {
    return 0;
  }
  return f->payloads[d + 1];
}

// Skips the rest of a group, from the start of the line after its opening
// directive, to the #elif, #else or #endif that ends it, and leaves the file
// at that directive's #. At the end of the file it leaves the file there.
static void pp_skip_group(PP *pp, PPSrc *s) {
  PPFile *f = pp_file(pp, s->file);
  pp_directives_ready(pp, f);
  u32 lo = 0, hi = f->directive_count;
  while (lo < hi) {
    u32 mid = (lo + hi) / 2;
    if (f->directives[mid] < s->pos) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  u32 depth = 0;
  u32 stop = s->end;
  for (u32 k = lo; k < f->directive_count; k++) {
    u32 d = f->directives[k];
    u32 name = pp_directive_name(pp, s, d);
    if (name == ID_IF || name == ID_IFDEF || name == ID_IFNDEF) {
      depth++;
    } else if (name == ID_ENDIF) {
      if (depth == 0) {
        stop = d;
        break;
      }
      depth--;
    } else if (depth == 0 && (name == ID_ELIF || name == ID_ELIFDEF ||
                              name == ID_ELIFNDEF || name == ID_ELSE)) {
      stop = d;
      break;
    }
  }
  const LexedFile *lf = f->lexed;
  u32 offset = stop < s->end ? lf->offsets[stop] : (u32)lf->size;
  if (offset > 0) {
    pp_lex_diags(pp, s, offset - 1, false);
  }
  s->pos = stop;
}

// --------------------------------------
// Directory cache
//
// Every search directory read once, as a set of its entries, shared by all
// requests and checked by the directory's fingerprint once per request. A
// directory changed within the last 2 seconds is read again on each request,
// as racy files are.

typedef struct {
  bool exists;
  bool racy;
  PlatformFileInfo info;
  PPMap *names; // entry name to 1, or 2 for a directory
} PPListing;

static struct {
  PlatformMutex mutex;
  Arena *arena;
  PPMap *map; // path to PPListing *
} pp_dir_cache;

struct PPDirSession {
  PlatformMutex mutex;
  Arena *arena;
  PPMap *map; // path to the PPListing * this request checked
};

// Translation unit states, kept for reuse: each holds reserved buffers
static struct {
  PlatformMutex mutex;
  PP *free[256];
  u32 count;
} pp_pool;

static void pp_global_init(void) {
  pp_tables_init();
  pp_arm_headers_init();
  platform_mutex_init(&pp_pool.mutex);
  platform_mutex_init(&pp_dir_cache.mutex);
  pp_dir_cache.arena = ArenaNew(PP_ARENA_RESERVE);
  pp_dir_cache.map = pp_map_new(pp_dir_cache.arena);
}

static void pp_dir_session_begin(PPDirSession *d) {
  platform_mutex_init(&d->mutex);
  d->arena = ArenaNew(PP_BUF_RESERVE);
  d->map = pp_map_new(d->arena);
}

static void pp_dir_session_end(PPDirSession *d) { ArenaRelease(d->arena); }

// Reads a directory. Called with the cache's mutex held.
static PPListing *pp_listing_read(const char *path) {
  PPListing *l = ArenaPush(pp_dir_cache.arena, sizeof(PPListing), 8);
  memset(l, 0, sizeof(*l));
  l->names = pp_map_new(pp_dir_cache.arena);
  i64 now = platform_wall_ns();
  l->exists = platform_dir_info(path, &l->info);
  if (!l->exists) {
    return l;
  }
  i64 latest = l->info.modified_ns > l->info.changed_ns ? l->info.modified_ns
                                                        : l->info.changed_ns;
  l->racy = latest > now - CACHE_RACY_NS;
  PlatformDir dir;
  if (!platform_dir_open(path, &dir)) {
    l->exists = false;
    return l;
  }
  PlatformDirEntry e;
  while (platform_dir_next(dir, &e)) {
    bool added;
    *pp_map_add(l->names, e.name, (u32)strlen(e.name), &added) =
        e.is_dir ? 2 : 1;
  }
  platform_dir_close(dir);
  return l;
}

// The entries of the directory at path, as this request sees it
static PPListing *pp_listing(PPDirSession *ds, const char *path) {
  u32 len = (u32)strlen(path);
  // Values are read under the lock: another job may grow the map
  platform_mutex_lock(&ds->mutex);
  u64 *v = pp_map_find(ds->map, path, len);
  PPListing *seen = v != NULL ? (PPListing *)(uintptr_t)*v : NULL;
  platform_mutex_unlock(&ds->mutex);
  if (seen != NULL) {
    return seen;
  }
  PlatformFileInfo now;
  bool exists = platform_dir_info(path, &now);
  platform_mutex_lock(&pp_dir_cache.mutex);
  bool added;
  u64 *g = pp_map_add(pp_dir_cache.map, path, len, &added);
  PPListing *l = (PPListing *)(uintptr_t)*g;
  if (added || l->racy || l->exists != exists ||
      (exists && !platform_file_info_equal(&l->info, &now))) {
    l = pp_listing_read(path);
    *g = (u64)(uintptr_t)l;
  }
  platform_mutex_unlock(&pp_dir_cache.mutex);
  platform_mutex_lock(&ds->mutex);
  *pp_map_add(ds->map, path, len, &added) = (u64)(uintptr_t)l;
  platform_mutex_unlock(&ds->mutex);
  return l;
}

// pp_listing, through a map of the unit's own: a unit asks for the same few
// directories thousands of times, and the request's map takes a lock shared
// by every thread
static PPListing *pp_unit_listing(PP *pp, const char *path) {
  u32 len = (u32)strlen(path);
  bool added;
  u64 *v = pp_map_add(pp->dir_map, path, len, &added);
  if (added) {
    *v = (u64)(uintptr_t)pp_listing(pp->dirs, path);
  }
  return (PPListing *)(uintptr_t)*v;
}

// 0 if the directory has no entry name[0..len), else 1, or 2 for a directory
static u64 pp_listing_has(const PPListing *l, const char *name, u32 len) {
  if (!l->exists) {
    return 0;
  }
  u64 *v = pp_map_find(l->names, name, len);
  return v != NULL ? *v : 0;
}

// --------------------------------------
// Files and header search

#define PP_BUILTIN_DIR "<fastcc>"

static char *pp_strdup(Arena *a, const char *s, u64 len) {
  char *p = ArenaPush(a, len + 1, 1);
  memcpy(p, s, len);
  p[len] = 0;
  return p;
}

// Joins a directory and a name with one separator. dir may be empty.
static char *pp_join(Arena *a, const char *dir, u64 dir_len, const char *name,
                     u64 name_len) {
  bool sep = dir_len > 0 && dir[dir_len - 1] != '/';
  char *p = ArenaPush(a, dir_len + sep + name_len + 1, 1);
  memcpy(p, dir, dir_len);
  if (sep) {
    p[dir_len] = '/';
  }
  memcpy(p + dir_len + sep, name, name_len);
  p[dir_len + sep + name_len] = 0;
  return p;
}

// The translation unit's entry for the file spelled path, loaded if new; or
// UINT32_MAX if no regular file is there. text, unless NULL, is the
// contents of one of the compiler's own headers.
static u32 pp_file_get(PP *pp, const char *path, const char *text) {
  char abs[PP_PATH_MAX];
  if (text != NULL) {
    snprintf(abs, sizeof(abs), "%s", path);
  } else if (!platform_path_resolve(abs, sizeof(abs), pp->cwd, path)) {
    return UINT32_MAX;
  }
  u32 len = (u32)strlen(abs);
  bool added;
  u64 *v = pp_map_add(pp->file_map, abs, len, &added);
  if (!added) {
    return (u32)*v == 0 ? UINT32_MAX : (u32)*v - 1;
  }
  PPLoaded loaded;
  memset(&loaded, 0, sizeof(loaded));
  if (text != NULL) {
    LexedFile *lf = ArenaPush(pp->arena, sizeof(LexedFile), 8);
    lex_text(pp->lx, (const u8 *)text, strlen(text), true, pp->arena, lf);
    loaded.lexed = lf;
  } else if (pp->load(pp->load_ctx, abs, pp->arena, &loaded) != NULL) {
    *v = 0; // remembered as absent for the rest of the unit
    return UINT32_MAX;
  }
  u32 i = PP_COUNT(pp->files, PPFile);
  PPFile *f = pp_push(&pp->files, sizeof(PPFile));
  f->lexed = loaded.lexed;
  f->pin = loaded.pin;
  f->info = loaded.info;
  f->path = pp_strdup(pp->arena, path, strlen(path));
  f->abs = pp_strdup(pp->arena, abs, len);
  *v = (u64)i + 1;
  return i;
}

// Looks for dir/name, checking each directory on the way in the directory
// cache before touching the file
static u32 pp_try_path(PP *pp, const char *dir, const char *name, u32 len) {
  u64 dir_len = strlen(dir);
  char *cur = pp_strdup(pp->scratch, dir, dir_len);
  u32 start = 0;
  for (u32 i = 0; i <= len; i++) {
    if (i < len && name[i] != '/') {
      continue;
    }
    u32 clen = i - start;
    const char *c = name + start;
    bool plain = clen > 0 && !(clen == 1 && c[0] == '.') &&
                 !(clen == 2 && c[0] == '.' && c[1] == '.');
    if (plain) {
      char abs[PP_PATH_MAX];
      const char *look = cur[0] != 0 ? cur : ".";
      if (!platform_path_resolve(abs, sizeof(abs), pp->cwd, look) ||
          pp_listing_has(pp_unit_listing(pp, abs), c, clen) == 0) {
        return UINT32_MAX;
      }
    }
    if (clen > 0) {
      cur = pp_join(pp->scratch, cur, strlen(cur), c, clen);
    }
    start = i + 1;
  }
  char *path = pp_join(pp->scratch, dir, dir_len, name, len);
  return pp_file_get(pp, path, NULL);
}

// Whether loc is in fastcc's own <arm_neon.h> or <arm_acle.h>, whose
// functions are intrinsics
static bool pp_loc_in_arm_header(PP *pp, u32 loc) {
  if (loc == LEX_NONE || PP_COUNT(pp->insts, PPInst) == 0) {
    return false;
  }
  const char *path = pp_file(pp, pp_inst(pp, pp_inst_of(pp, loc))->file)->path;
  u64 n = strlen(path);
  for (u32 h = 0; h < LEX_COUNT(pp_arm_headers); h++) {
    u64 dn = sizeof(PP_BUILTIN_DIR) - 1, hn = strlen(pp_arm_headers[h].name);
    if (n == dn + 1 + hn && memcmp(path, PP_BUILTIN_DIR, dn) == 0 && path[dn] == '/' &&
        memcmp(path + dn + 1, pp_arm_headers[h].name, hn) == 0) {
      return true;
    }
  }
  return false;
}

static u32 pp_try_dir(PP *pp, const PPDir *d, const char *name, u32 len) {
  if (d->kind == PP_DIR_BUILTIN) {
    for (u32 i = 0; i < PP_HEADER_COUNT; i++) {
      if (strlen(PP_HEADERS[i].name) == len &&
          memcmp(PP_HEADERS[i].name, name, len) == 0) {
        char *path = pp_join(pp->scratch, PP_BUILTIN_DIR,
                             strlen(PP_BUILTIN_DIR), name, len);
        return pp_file_get(pp, path, PP_HEADERS[i].text);
      }
    }
    for (u32 h = 0; h < LEX_COUNT(pp_arm_headers); h++) {
      if (strlen(pp_arm_headers[h].name) == len && memcmp(pp_arm_headers[h].name, name, len) == 0) {
        char *path = pp_join(pp->scratch, PP_BUILTIN_DIR, strlen(PP_BUILTIN_DIR), name, len);
        return pp_file_get(pp, path, pp_arm_headers[h].text);
      }
    }
    return UINT32_MAX;
  }
  if (!d->framework) {
    return pp_try_path(pp, d->path, name, len);
  }
  // <A/B.h> is A.framework/Headers/B.h, or its PrivateHeaders
  u32 slash = 0;
  while (slash < len && name[slash] != '/') {
    slash++;
  }
  if (slash == 0 || slash == len) {
    return UINT32_MAX;
  }
  const char *kinds[] = {".framework/Headers", ".framework/PrivateHeaders"};
  for (u32 k = 0; k < 2; k++) {
    char *fw = pp_join(pp->scratch, d->path, strlen(d->path), name, slash);
    char *sub = ArenaPush(pp->scratch, strlen(fw) + strlen(kinds[k]) + 1, 1);
    memcpy(sub, fw, strlen(fw));
    memcpy(sub + strlen(fw), kinds[k], strlen(kinds[k]) + 1);
    u32 f = pp_try_path(pp, sub, name + slash + 1, len - slash - 1);
    if (f != UINT32_MAX) {
      return f;
    }
  }
  return UINT32_MAX;
}

// Finds a header. Quoted names are looked for next to the including file
// first, unless from, the search directory to start at for #include_next,
// is set. Fills *file and *dir, the directory it was found in or -1.
static bool pp_find_header(PP *pp, const char *name, u32 len, bool angled,
                           i32 from, u32 includer, u32 *file, i32 *dir,
                           bool *system) {
  ArenaTemp temp = ArenaTempBegin(pp->scratch);
  bool found = false;
  char *zname = pp_strdup(pp->scratch, name, len);
  if (platform_path_is_absolute(zname)) {
    *file = pp_file_get(pp, zname, NULL);
    *dir = -1;
    *system = false;
    found = *file != UINT32_MAX;
    ArenaTempEnd(temp);
    return found;
  }
  if (!angled && from < 0) {
    // Next to the including file; for -include, whose includer is the
    // command line, in the working directory
    PPInst *in = pp_inst(pp, includer);
    const char *ipath = pp_file(pp, in->file)->path;
    bool builtin = strncmp(ipath, PP_BUILTIN_DIR, strlen(PP_BUILTIN_DIR)) == 0;
    if (!builtin) {
      u64 dl = ipath[0] == '<' ? 0 : platform_path_dir_len(ipath);
      const char *d = dl > 0 ? ipath : ".";
      *file = pp_try_path(pp, pp_strdup(pp->scratch, d, dl > 0 ? dl : 1),
                          name, len);
      if (*file != UINT32_MAX) {
        *dir = -1;
        *system = in->system;
        ArenaTempEnd(temp);
        return true;
      }
    }
  }
  for (u32 i = from < 0 ? 0 : (u32)from; i < pp->opt->dir_count; i++) {
    const PPDir *d = &pp->opt->dirs[i];
    if (angled && d->kind == PP_DIR_QUOTE) {
      continue;
    }
    *file = pp_try_dir(pp, d, name, len);
    if (*file != UINT32_MAX) {
      *dir = (i32)i;
      *system = d->system;
      found = true;
      break;
    }
  }
  if (!found && includer != UINT32_MAX && from < 0) {
    // In a framework, <A/B.h> may be one of its subframeworks':
    // X.framework/Frameworks/A.framework/Headers/B.h, for the outermost
    // framework X the includer is in
    PPInst *in = pp_inst(pp, includer);
    const char *ipath = pp_file(pp, in->file)->path;
    static const char fw[] = ".framework/";
    u64 n = strlen(ipath);
    for (u64 i = 0; i + sizeof(fw) - 1 <= n; i++) {
      if (memcmp(ipath + i, fw, sizeof(fw) - 1) == 0) {
        char *top = pp_join(pp->scratch, ipath, i + sizeof(fw) - 2, "Frameworks", 10);
        PPDir sub = {.kind = PP_DIR_ANGLED, .framework = true, .path = top};
        *file = pp_try_dir(pp, &sub, name, len);
        if (*file != UINT32_MAX) {
          *dir = -1;
          *system = in->system;
          found = true;
        }
        break;
      }
    }
  }
  ArenaTempEnd(temp);
  return found;
}

static void pp_event(PP *pp, u8 kind, u32 inst, u32 loc) {
  if (!pp->opt->events || pp->quiet) {
    return;
  }
  PPToken *t = pp_push(&pp->events, sizeof(PPToken));
  t->kind = kind;
  t->payload = inst;
  t->loc = loc;
}

// Enters a file as a new include instance
static bool pp_enter(PP *pp, u32 file, u32 parent_loc, i32 dir, bool system) {
  if (pp->depth >= PP_INCLUDE_DEPTH) {
    pp_diag(pp, parent_loc, "error", "#include nested too deeply");
    pp->fatal = true;
    return false;
  }
  const LexedFile *lf = pp_file(pp, file)->lexed;
  if ((u64)pp->next_base + lf->size + 1 > UINT32_MAX) {
    pp_diag(pp, parent_loc, "error",
            "translation unit too large: over 4 GiB of included text");
    pp->fatal = true;
    return false;
  }
  u32 inst = PP_COUNT(pp->insts, PPInst);
  PPInst *in = pp_push(&pp->insts, sizeof(PPInst));
  in->base = pp->next_base;
  in->file = file;
  in->parent_loc = parent_loc;
  in->dir = dir;
  in->system = system;
  pp->next_base += (u32)lf->size + 1;
  PPSrc *s = pp_push(&pp->srcs, sizeof(PPSrc));
  s->kind = PP_SRC_FILE;
  s->file = file;
  s->inst = inst;
  s->pos = 0;
  s->end = lf->token_count;
  s->cond_base = PP_COUNT(pp->conds, PPCond);
  pp->depth++;
  pp_event(pp, PP_TOK_ENTER, inst, in->base);
  return true;
}

static bool pp_is_once(PP *pp, const PPFile *f) {
  for (u32 i = 0; i < PP_COUNT(pp->files, PPFile); i++) {
    const PPFile *g = pp_file(pp, i);
    if (g->once && (g == f || (g->info.inode == f->info.inode &&
                               g->info.device == f->info.device &&
                               f->info.inode != 0))) {
      return true;
    }
  }
  return false;
}

// Whether an instance is of <built-in> or <command line>
static bool pp_is_pseudo(PP *pp, u32 inst);

static void pp_include(PP *pp, PPSrc *s, const char *name, u32 len,
                       bool angled, bool next, bool import, u32 loc) {
  i32 from = -1;
  if (next) {
    i32 dir = pp_inst(pp, s->inst)->dir;
    if (dir >= 0) {
      from = dir + 1;
    } else if (pp->depth == 1) {
      pp_diag(pp, loc, "warning", "#include_next in primary source file");
    }
  }
  u32 file;
  i32 dir;
  bool system;
  if (!pp_find_header(pp, name, len, angled, from, s->inst, &file, &dir,
                      &system)) {
    // Clang reports it and goes on, so -E output matches its output. An
    // <angled> name found as a "quoted" one is included anyway.
    if (!angled || !pp_find_header(pp, name, len, false, from, s->inst, &file,
                                   &dir, &system)) {
      pp_diag(pp, loc, "fatal error", "'%.*s' file not found", (int)len, name);
      return;
    }
    pp_diag(pp, loc, "error",
            "'%.*s' file not found with <angled> include; use \"quotes\" "
            "instead",
            (int)len, name);
  }
  PPFile *f = pp_file(pp, file);
  if (pp_is_once(pp, f)) {
    return;
  }
  if (import) {
    f->once = true;
  }
  if (f->guard != 0 && pp_macro_of(pp, f->guard) != 0) {
    return;
  }
  if (pp_enter(pp, file, loc, dir, system) && pp_is_pseudo(pp, s->inst)) {
    pp->forced = true;
  }
}

// --------------------------------------
// Expanding a line

static void pp_expand_next(PP *pp, PPToken *t);

// Expands n tokens at t with every macro, as if they were the rest of the
// input, and appends the result to pp->exp. Returns the result's first index
// there.
static u32 pp_expand_list(PP *pp, const PPToken *t, u32 n, bool in_if) {
  u32 mark = PP_COUNT(pp->exp, PPToken);
  PPToken end = {.kind = PP_TOK_END, .loc = n > 0 ? t[n - 1].loc : 0};
  pp_push_tokens(pp, t, n, 0);
  BufAppend(&pp->toks, &end, sizeof(end));
  pp_top(pp)->end++;
  u32 depth = PP_COUNT(pp->srcs, PPSrc);
  bool was_if = pp->in_if;
  pp->in_if = in_if;
  pp->nest++;
  for (;;) {
    PPToken r;
    pp_expand_next(pp, &r);
    if (r.kind == PP_TOK_END || r.kind == PP_TOK_EOF) {
      break;
    }
    BufAppend(&pp->exp, &r, sizeof(r));
  }
  pp->nest--;
  pp->in_if = was_if;
  // Pop the list, now used up, and any used-up lists above it
  while (PP_COUNT(pp->srcs, PPSrc) >= depth && !pp->fatal) {
    pp_pop(pp);
  }
  return mark;
}

// --------------------------------------
// #if expressions

typedef struct {
  u64 v;
  bool u; // unsigned
} PPVal;

typedef struct {
  PP *pp;
  const PPToken *t;
  u32 n, i;
  bool error;
  u32 loc;
} PPEval;

static PPVal pp_eval_cond(PPEval *e, bool eval);

static void pp_eval_error(PPEval *e, const char *msg) {
  if (!e->error) {
    u32 loc = e->i < e->n ? e->t[e->i].loc : e->loc;
    pp_diag(e->pp, loc, "error", "%s", msg);
  }
  e->error = true;
}

static bool pp_eval_is(PPEval *e, u8 kind) {
  return e->i < e->n && e->t[e->i].kind == kind;
}

static PPVal pp_eval_primary(PPEval *e, bool eval) {
  PPVal r = {0, false};
  if (e->i >= e->n) {
    pp_eval_error(e, "expected value in expression");
    return r;
  }
  const PPToken *t = &e->t[e->i++];
  switch (t->kind) {
  case TOK_NUMBER: {
    u32 len;
    const u8 *sp = pp_spelling(e->pp, t, &len);
    LitNumber num;
    lit_number(sp, len, &e->pp->text, &num);
    if (num.status.error != LIT_OK) {
      e->i--;
      pp_eval_error(e, "invalid integer constant in preprocessor expression");
    } else if (num.kind != LIT_INT) {
      e->i--;
      pp_eval_error(e, "floating point literal in preprocessor expression");
    } else {
      r.v = num.value;
      r.u = (num.suffix & 1) != 0 || num.value > (u64)INT64_MAX;
    }
    return r;
  }
  case TOK_CHAR: {
    u32 len;
    const u8 *sp = pp_spelling(e->pp, t, &len);
    LitConfig lc = lit_config(e->pp->opt->dialect);
    LitChar ch;
    lit_char(sp, len, &lc, &e->pp->text, &ch);
    r.v = (u64)ch.value;
    r.u = ch.encoding == LIT_ENC_UTF16 || ch.encoding == LIT_ENC_UTF32 ||
          (ch.encoding == LIT_ENC_UTF8 && e->pp->opt->dialect.version >= STD_C23);
    return r;
  }
  case TOK_IDENT:
    // Names left after expansion are 0, except C23's true
    r.v = t->payload == ID_TRUE && e->pp->opt->dialect.version >= STD_C23;
    return r;
  case TOK_LPAREN:
    r = pp_eval_cond(e, eval);
    while (pp_eval_is(e, TOK_COMMA)) {
      e->i++;
      r = pp_eval_cond(e, eval);
    }
    if (!pp_eval_is(e, TOK_RPAREN)) {
      bool first = !e->error;
      pp_eval_error(e, "expected ')' in preprocessor expression");
      if (first) {
        pp_diag(e->pp, t->loc, "note", "to match this '('");
      }
    } else {
      e->i++;
    }
    return r;
  case TOK_PLUS:
    return pp_eval_primary(e, eval);
  case TOK_MINUS:
    r = pp_eval_primary(e, eval);
    r.v = 0 - r.v;
    return r;
  case TOK_TILDE:
    r = pp_eval_primary(e, eval);
    r.v = ~r.v;
    return r;
  case TOK_BANG:
    r = pp_eval_primary(e, eval);
    r.v = r.v == 0;
    r.u = false;
    return r;
  default:
    e->i--;
    pp_eval_error(e, "invalid token at start of a preprocessor expression");
    return r;
  }
}

static int pp_eval_prec(u8 kind) {
  switch (kind) {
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

static PPVal pp_eval_binary(PPEval *e, int min_prec, bool eval) {
  PPVal l = pp_eval_primary(e, eval);
  for (;;) {
    if (e->i >= e->n || e->error) {
      return l;
    }
    u8 op = e->t[e->i].kind;
    int prec = pp_eval_prec(op);
    if (prec < min_prec || prec < 0) {
      return l;
    }
    u32 op_loc = e->t[e->i].loc;
    e->i++;
    bool eval_r = eval;
    if (op == TOK_ANDAND) {
      eval_r = eval && l.v != 0;
    } else if (op == TOK_OROR) {
      eval_r = eval && l.v == 0;
    }
    PPVal r = pp_eval_binary(e, prec + 1, eval_r);
    bool u = l.u || r.u;
    PPVal out = {0, u};
    switch (op) {
    case TOK_STAR:
      out.v = l.v * r.v;
      break;
    case TOK_SLASH:
    case TOK_PERCENT:
      if (r.v == 0) {
        if (eval && !e->error) {
          pp_diag(e->pp, op_loc, "error",
                  op == TOK_SLASH
                      ? "division by zero in preprocessor expression"
                      : "remainder by zero in preprocessor expression");
          e->error = true;
        }
        out.v = 0;
      } else if (u) {
        out.v = op == TOK_SLASH ? l.v / r.v : l.v % r.v;
      } else if ((i64)l.v == INT64_MIN && (i64)r.v == -1) {
        out.v = op == TOK_SLASH ? l.v : 0;
      } else {
        out.v = op == TOK_SLASH ? (u64)((i64)l.v / (i64)r.v)
                                : (u64)((i64)l.v % (i64)r.v);
      }
      break;
    case TOK_PLUS:
      out.v = l.v + r.v;
      break;
    case TOK_MINUS:
      out.v = l.v - r.v;
      break;
    case TOK_SHL:
      out.v = r.v >= 64 ? 0 : l.v << r.v;
      out.u = l.u;
      break;
    case TOK_SHR:
      if (r.v >= 64) {
        out.v = l.u || (i64)l.v >= 0 ? 0 : (u64)-1;
      } else {
        out.v = l.u ? l.v >> r.v : (u64)((i64)l.v >> r.v);
      }
      out.u = l.u;
      break;
    case TOK_LT:
      out.v = u ? l.v < r.v : (i64)l.v < (i64)r.v;
      out.u = false;
      break;
    case TOK_GT:
      out.v = u ? l.v > r.v : (i64)l.v > (i64)r.v;
      out.u = false;
      break;
    case TOK_LE:
      out.v = u ? l.v <= r.v : (i64)l.v <= (i64)r.v;
      out.u = false;
      break;
    case TOK_GE:
      out.v = u ? l.v >= r.v : (i64)l.v >= (i64)r.v;
      out.u = false;
      break;
    case TOK_EQ:
      out.v = l.v == r.v;
      out.u = false;
      break;
    case TOK_NE:
      out.v = l.v != r.v;
      out.u = false;
      break;
    case TOK_AMP:
      out.v = l.v & r.v;
      break;
    case TOK_CARET:
      out.v = l.v ^ r.v;
      break;
    case TOK_PIPE:
      out.v = l.v | r.v;
      break;
    case TOK_ANDAND:
      out.v = l.v != 0 && r.v != 0;
      out.u = false;
      break;
    case TOK_OROR:
      out.v = l.v != 0 || r.v != 0;
      out.u = false;
      break;
    default:
      break;
    }
    l = out;
  }
}

static PPVal pp_eval_cond(PPEval *e, bool eval) {
  PPVal c = pp_eval_binary(e, 1, eval);
  if (!pp_eval_is(e, TOK_QUESTION) || e->error) {
    return c;
  }
  e->i++;
  PPVal a = pp_eval_cond(e, eval && c.v != 0);
  if (!pp_eval_is(e, TOK_COLON)) {
    pp_eval_error(e, "expected ':' in preprocessor expression");
    return c;
  }
  e->i++;
  PPVal b = pp_eval_cond(e, eval && c.v == 0);
  PPVal r = c.v != 0 ? a : b;
  r.u = a.u || b.u;
  return r;
}

// Evaluates the #if line in pp->line, n tokens
static bool pp_eval_if(PP *pp, u32 n, u32 loc) {
  if (n == 0) {
    pp_diag(pp, pp->line_end, "error", "expected value in expression");
    return false;
  }
  // The line is copied: expanding it may read other directive lines
  PPToken *copy = ArenaPush(pp->scratch, (u64)n * sizeof(PPToken), 8);
  memcpy(copy, pp->line.data, (u64)n * sizeof(PPToken));
  u32 mark = pp_expand_list(pp, copy, n, true);
  (void)loc;
  PPEval e = {.pp = pp,
              .t = &PP_AT(pp->exp, PPToken, mark),
              .n = PP_COUNT(pp->exp, PPToken) - mark,
              .loc = pp->line_end};
  PPVal v = pp_eval_cond(&e, true);
  bool keep = false;
  if (!e.error && e.i < e.n) {
    // As Clang does, a stray ) or , ends the expression with its value
    u8 k = e.t[e.i].kind;
    keep = k == TOK_RPAREN || k == TOK_COMMA;
    pp_eval_error(&e, keep ? "expected end of line in preprocessor expression"
                           : "token is not a valid binary operator in a "
                             "preprocessor subexpression");
  }
  pp_truncate(&pp->exp, mark, sizeof(PPToken));
  return (!e.error || keep) && v.v != 0;
}

// --------------------------------------
// Directives

static PPToken *pp_line_at(PP *pp, u32 i) {
  return &PP_AT(pp->line, PPToken, i);
}

static bool pp_body_equal(PP *pp, const PPMacro *a, const PPMacro *b) {
  if (a->kind != b->kind || a->param_count != b->param_count ||
      (a->flags & PP_MACRO_VARIADIC) != (b->flags & PP_MACRO_VARIADIC) ||
      a->body_count != b->body_count) {
    return false;
  }
  for (u32 i = 0; i < a->param_count; i++) {
    if (PP_AT(pp->param_ids, u32, a->params + i) !=
        PP_AT(pp->param_ids, u32, b->params + i)) {
      return false;
    }
  }
  for (u32 i = 0; i < a->body_count; i++) {
    const PPToken *x = &PP_AT(pp->bodies, PPToken, a->body + i);
    const PPToken *y = &PP_AT(pp->bodies, PPToken, b->body + i);
    u8 mask = PP_SPACE | PP_PASTE_LEFT | PP_PASTE_SPACE | PP_HASH_SPACE;
    if (x->kind != y->kind || x->aux != y->aux ||
        (x->flags & mask) != (y->flags & mask)) {
      return false;
    }
    u32 xl, yl;
    const u8 *xs = pp_spelling(pp, x, &xl);
    const u8 *ys = pp_spelling(pp, y, &yl);
    if (xl != yl || memcmp(xs, ys, xl) != 0) {
      return false;
    }
  }
  return true;
}

// The index of a parameter named id, or -1
static i32 pp_param_index(PP *pp, const PPMacro *m, u32 id) {
  for (u32 i = 0; i < m->param_count; i++) {
    if (PP_AT(pp->param_ids, u32, m->params + i) == id) {
      return (i32)i;
    }
  }
  return -1;
}

static void pp_define(PP *pp, u32 n, u32 loc) {
  if (n == 0) {
    pp_diag(pp, pp->line_end, "error", "macro name missing");
    return;
  }
  PPToken *name = pp_line_at(pp, 0);
  if (name->kind != TOK_IDENT) {
    pp_diag(pp, name->loc, "error", "macro name must be an identifier");
    return;
  }
  if (name->payload == ID_DEFINED) {
    pp_diag(pp, name->loc, "error", "'defined' cannot be used as a macro name");
    return;
  }
  u32 body_mark = PP_COUNT(pp->bodies, PPToken);
  u32 param_mark = PP_COUNT(pp->param_ids, u32);
  u32 macros_mark = PP_COUNT(pp->macros, PPMacro);
  u32 m = pp_macro_new(pp, name->payload, PP_MACRO_OBJECT, name->loc);
  u32 i = 1;
  bool ok = true;
  const char *why = NULL;
  u32 why_loc = pp->line_end;
  (void)loc;
  char why_text[256];
  if (n > 1 && pp_line_at(pp, 1)->kind == TOK_LPAREN &&
      !(pp_line_at(pp, 1)->flags & PP_SPACE)) {
    pp_macro(pp, m)->kind = PP_MACRO_FUNCTION;
    i = 2;
    bool need_param = false;
    for (;;) {
      if (i >= n) {
        ok = false;
        why = "missing ')' in macro parameter list";
        why_loc = pp->line_end;
        break;
      }
      PPToken *t = pp_line_at(pp, i++);
      if (t->kind == TOK_RPAREN && !need_param) {
        break;
      }
      if (t->kind == TOK_ELLIPSIS) {
        u32 va = ID___VA_ARGS__;
        BufAppend(&pp->param_ids, &va, 4);
        pp_macro(pp, m)->flags |= PP_MACRO_VARIADIC;
        if (i >= n || pp_line_at(pp, i)->kind != TOK_RPAREN) {
          ok = false;
          why = "missing ')' in macro parameter list";
          why_loc = t->loc;
          break;
        }
        i++;
        break;
      }
      if (t->kind != TOK_IDENT ||
          (need_param == false && PP_COUNT(pp->param_ids, u32) > param_mark)) {
        ok = false;
        why = "invalid token in macro parameter list";
        why_loc = t->loc;
        break;
      }
      PPMacro *mac = pp_macro(pp, m);
      mac->param_count = (u16)(PP_COUNT(pp->param_ids, u32) - param_mark);
      if (pp_param_index(pp, mac, t->payload) >= 0) {
        const u8 *pn = ident_name(pp->idents, t->payload);
        snprintf(why_text, sizeof(why_text),
                 "duplicate macro parameter name '%.*s'", (int)StrLen(pn), pn);
        ok = false;
        why = why_text;
        why_loc = t->loc;
        break;
      }
      BufAppend(&pp->param_ids, &t->payload, 4);
      need_param = false;
      if (i < n && pp_line_at(pp, i)->kind == TOK_ELLIPSIS) {
        // GNU: a named variadic parameter
        pp_macro(pp, m)->flags |= PP_MACRO_VARIADIC;
        i++;
        if (i >= n || pp_line_at(pp, i)->kind != TOK_RPAREN) {
          ok = false;
          why = "missing ')' in macro parameter list";
          break;
        }
        i++;
        break;
      }
      if (i < n && pp_line_at(pp, i)->kind == TOK_COMMA) {
        i++;
        need_param = true;
        continue;
      }
      if (i < n && pp_line_at(pp, i)->kind == TOK_RPAREN) {
        i++;
        break;
      }
      ok = false;
      why = "expected comma in macro parameter list";
      why_loc = i < n ? pp_line_at(pp, i)->loc : pp->line_end;
      break;
    }
  } else if (n > 1 && !(pp_line_at(pp, 1)->flags & PP_SPACE)) {
    pp_diag(pp, pp_line_at(pp, 1)->loc, "warning",
            "ISO C99 requires whitespace after the macro name");
  }
  PPMacro *mac = pp_macro(pp, m);
  mac->param_count = (u16)(PP_COUNT(pp->param_ids, u32) - param_mark);
  bool function = mac->kind == PP_MACRO_FUNCTION;
  bool variadic = (mac->flags & PP_MACRO_VARIADIC) != 0;
  u32 va_open = UINT32_MAX; // the open __VA_OPT__'s body index
  u32 va_paren = LEX_NONE;  // its ('s location
  u32 va_depth = 0;
  for (; ok && i < n; i++) {
    PPToken t = *pp_line_at(pp, i);
    t.flags &= PP_SPACE;
    t.aux = 0;
    u32 here = PP_COUNT(pp->bodies, PPToken);
    if (here == body_mark) {
      t.flags &= ~PP_SPACE;
    }
    i32 p = t.kind == TOK_IDENT && function
                ? pp_param_index(pp, pp_macro(pp, m), t.payload)
                : -1;
    if (function && t.kind == TOK_HASH) {
      PPToken *next = i + 1 < n ? pp_line_at(pp, i + 1) : NULL;
      i32 q = next != NULL && next->kind == TOK_IDENT
                  ? pp_param_index(pp, pp_macro(pp, m), next->payload)
                  : -1;
      if (q >= 0) {
        t.kind = PP_TOK_STRINGIFY;
        t.aux = (u16)q;
        t.flags |= next->flags & PP_SPACE ? PP_HASH_SPACE : 0;
        i++;
      } else if (variadic && next != NULL &&
                 pp_is_ident(next, ID___VA_OPT__) && i + 2 < n &&
                 pp_line_at(pp, i + 2)->kind == TOK_LPAREN &&
                 va_open == UINT32_MAX) {
        t.kind = PP_TOK_VA_OPT_STRINGIFY;
        va_paren = pp_line_at(pp, i + 2)->loc;
        va_open = here;
        va_depth = 0;
        i += 2;
      } else {
        ok = false;
        why = "'#' is not followed by a macro parameter";
        why_loc = next != NULL ? next->loc : pp->line_end;
        break;
      }
    } else if (t.kind == TOK_HASHHASH) {
      bool in_va = va_open != UINT32_MAX;
      if (here == body_mark || i + 1 >= n || (in_va && here == va_open + 1) ||
          (in_va && va_depth == 0 &&
           pp_line_at(pp, i + 1)->kind == TOK_RPAREN)) {
        bool start = here == body_mark || (in_va && here == va_open + 1);
        ok = false;
        why = in_va ? (start ? "'##' cannot appear at start of __VA_OPT__ "
                               "argument"
                             : "'##' cannot appear at end of __VA_OPT__ "
                               "argument")
                    : (start ? "'##' cannot appear at start of macro expansion"
                             : "'##' cannot appear at end of macro expansion");
        why_loc = in_va && !start && i + 1 < n ? pp_line_at(pp, i + 1)->loc
                                               : t.loc;
        break;
      }
      PP_AT(pp->bodies, PPToken, here - 1).flags |=
          PP_PASTE_LEFT | (t.flags & PP_SPACE ? PP_PASTE_SPACE : 0);
      continue;
    } else if (p >= 0) {
      t.kind = PP_TOK_PARAM;
      t.aux = (u16)p;
    } else if (pp_is_ident(&t, ID___VA_OPT__) && variadic) {
      if (va_open != UINT32_MAX || i + 1 >= n ||
          pp_line_at(pp, i + 1)->kind != TOK_LPAREN) {
        ok = false;
        why = va_open != UINT32_MAX
                  ? "__VA_OPT__ cannot be nested within its own replacement "
                    "tokens"
                  : "missing '(' following __VA_OPT__";
        why_loc = t.loc;
        break;
      }
      t.kind = PP_TOK_VA_OPT;
      va_paren = pp_line_at(pp, i + 1)->loc;
      va_open = here;
      va_depth = 0;
      i++;
    } else if (va_open != UINT32_MAX && t.kind == TOK_LPAREN) {
      va_depth++;
    } else if (va_open != UINT32_MAX && t.kind == TOK_RPAREN) {
      if (va_depth == 0) {
        t.kind = PP_TOK_VA_END;
        PP_AT(pp->bodies, PPToken, va_open).aux = (u16)(here - body_mark);
        va_open = UINT32_MAX;
      } else {
        va_depth--;
      }
    }
    BufAppend(&pp->bodies, &t, sizeof(t));
  }
  if (ok && va_open != UINT32_MAX) {
    // As Clang words it, with where the ( was
    pp_diag(pp, pp->line_end, "error", "missing ')' after identifier");
    pp_diag(pp, va_paren, "note", "to match this '('");
    ok = false;
  }
  if (!ok) {
    if (why != NULL) {
      pp_diag(pp, why_loc, "error", "%s", why);
    }
    pp_truncate(&pp->bodies, body_mark, sizeof(PPToken));
    pp_truncate(&pp->param_ids, param_mark, sizeof(u32));
    pp_truncate(&pp->macros, macros_mark, sizeof(PPMacro));
    return;
  }
  mac = pp_macro(pp, m);
  mac->body_count = PP_COUNT(pp->bodies, PPToken) - body_mark;
  u32 old = pp_macro_of(pp, name->payload);
  if (old != 0) {
    PPMacro *o = pp_macro(pp, old);
    if (o->kind == PP_MACRO_BUILTIN || o->kind == PP_MACRO_BUILTIN_CALL) {
      pp_diag(pp, name->loc, "warning", "redefining builtin macro");
    } else if (!pp_body_equal(pp, o, mac)) {
      const u8 *nm = ident_name(pp->idents, name->payload);
      pp_diag(pp, name->loc, "warning", "'%.*s' macro redefined",
              (int)StrLen(nm), nm);
      if (o->def_loc != LEX_NONE) {
        pp_diag(pp, o->def_loc, "note", "previous definition is here");
      }
    }
  }
  pp_macro_set(pp, name->payload, m);
}

static void pp_undef(PP *pp, u32 n, u32 loc) {
  (void)loc;
  if (n == 0 || pp_line_at(pp, 0)->kind != TOK_IDENT) {
    pp_diag(pp, n == 0 ? pp->line_end : pp_line_at(pp, 0)->loc, "error",
            n == 0 ? "macro name missing" : "macro name must be an identifier");
    return;
  }
  u32 id = pp_line_at(pp, 0)->payload;
  u32 old = pp_macro_of(pp, id);
  if (old != 0 && pp_macro(pp, old)->kind >= PP_MACRO_BUILTIN) {
    pp_diag(pp, pp_line_at(pp, 0)->loc, "warning", "undefining builtin macro");
  }
  pp_macro_set(pp, id, 0);
}

// Whether a line holds an include guard's test: ! defined X, or with
// parentheses. Fills *id with X.
static bool pp_guard_test(PP *pp, u32 n, u32 *id) {
  PPToken *t = (PPToken *)(void *)pp->line.data;
  if (n == 3 && t[0].kind == TOK_BANG && pp_is_ident(&t[1], ID_DEFINED) &&
      t[2].kind == TOK_IDENT) {
    *id = t[2].payload;
    return true;
  }
  if (n == 5 && t[0].kind == TOK_BANG && pp_is_ident(&t[1], ID_DEFINED) &&
      t[2].kind == TOK_LPAREN && t[3].kind == TOK_IDENT &&
      t[4].kind == TOK_RPAREN) {
    *id = t[3].payload;
    return true;
  }
  return false;
}

static PPCond *pp_cond_top(PP *pp, PPSrc *s, u32 loc, const char *what) {
  u32 n = PP_COUNT(pp->conds, PPCond);
  if (n <= s->cond_base) {
    pp_diag(pp, loc, "error", "%s without #if", what);
    return NULL;
  }
  return &PP_AT(pp->conds, PPCond, n - 1);
}

static void pp_cond_push(PP *pp, PPSrc *s, bool value, u32 loc) {
  PPCond *c = pp_push(&pp->conds, sizeof(PPCond));
  c->loc = loc;
  c->state = value ? PP_COND_TAKING : PP_COND_SKIPPING;
  if (!value) {
    pp_skip_group(pp, s);
  }
}

// The value of #ifdef X or #ifndef X, from line[0]
static bool pp_ifdef_value(PP *pp, u32 n, u32 loc, bool *ok) {
  *ok = n > 0 && pp_line_at(pp, 0)->kind == TOK_IDENT;
  (void)loc;
  if (!*ok) {
    pp_diag(pp, n == 0 ? pp->line_end : pp_line_at(pp, 0)->loc, "error", n == 0 ? "macro name missing"
                                     : "macro name must be an identifier");
    return false;
  }
  return pp_macro_of(pp, pp_line_at(pp, 0)->payload) != 0;
}

// #elif and its kin, and #else, once a group may have been kept
static void pp_cond_next(PP *pp, PPSrc *s, u32 name, u32 n, u32 loc) {
  const char *what = name == ID_ELSE      ? "#else"
                     : name == ID_ELIF    ? "#elif"
                     : name == ID_ELIFDEF ? "#elifdef"
                                          : "#elifndef";
  PPCond *c = pp_cond_top(pp, s, loc, what);
  if (c == NULL) {
    return;
  }
  u32 index = PP_COUNT(pp->conds, PPCond) - 1;
  if (s->guard != 0 && index == s->guard_cond) {
    s->guard = 0;
  }
  if (c->seen_else) {
    pp_diag(pp, loc, "error", "%s after #else", what);
  }
  if (name == ID_ELSE) {
    c->seen_else = true;
  }
  if (c->state != PP_COND_SKIPPING) {
    c->state = PP_COND_DONE;
    pp_skip_group(pp, s);
    return;
  }
  bool value = true;
  if (name == ID_ELIF) {
    value = pp_eval_if(pp, n, loc);
  } else if (name != ID_ELSE) {
    bool ok;
    value = pp_ifdef_value(pp, n, loc, &ok);
    value = ok && (name == ID_ELIFDEF ? value : !value);
  }
  c = &PP_AT(pp->conds, PPCond, index);
  if (value) {
    c->state = PP_COND_TAKING;
  } else {
    pp_skip_group(pp, s);
  }
}

// Joins the spellings of n tokens with single spaces where they had
// whitespace, into pp->text
static void pp_join_spellings(PP *pp, const PPToken *t, u32 n) {
  BufReset(&pp->text);
  for (u32 i = 0; i < n; i++) {
    if (i > 0 && (t[i].flags & (PP_SPACE | PP_BOL))) {
      BufAppend(&pp->text, " ", 1);
    }
    u32 len;
    const u8 *sp = pp_spelling(pp, &t[i], &len);
    BufAppend(&pp->text, sp, len);
  }
}

// The header name of an #include line, or __has_include's operand, from n
// tokens: "name", <name>, or tokens whose expansion is one of those. Writes
// it, without its delimiters, to pp->text.
static bool pp_header_name(PP *pp, const PPToken *t, u32 n, bool *angled,
                           u32 loc) {
  if (n >= 1 && (t[0].kind == TOK_HEADER_NAME || t[0].kind == TOK_STRING)) {
    u32 len;
    const u8 *sp = pp_spelling(pp, &t[0], &len);
    if (sp[0] == '<' || sp[0] == '"') {
      *angled = sp[0] == '<';
      BufReset(&pp->text);
      BufAppend(&pp->text, sp + 1, len >= 2 ? len - 2 : 0);
      return true;
    }
  }
  PPToken *copy = ArenaPush(pp->scratch, (u64)n * sizeof(PPToken), 8);
  memcpy(copy, t, (u64)n * sizeof(PPToken));
  u32 mark = pp_expand_list(pp, copy, n, false);
  const PPToken *e = &PP_AT(pp->exp, PPToken, mark);
  u32 m = PP_COUNT(pp->exp, PPToken) - mark;
  bool ok = false;
  if (m >= 1 && e[0].kind == TOK_STRING) {
    u32 len;
    const u8 *sp = pp_spelling(pp, &e[0], &len);
    if (sp[0] == '"') {
      *angled = false;
      BufReset(&pp->text);
      BufAppend(&pp->text, sp + 1, len - 2);
      ok = true;
    }
  } else if (m >= 2 && e[0].kind == TOK_LT) {
    u32 k = 1;
    while (k < m && e[k].kind != TOK_GT) {
      k++;
    }
    if (k < m) {
      PPToken *inner = ArenaPush(pp->scratch, (u64)(k - 1) * sizeof(PPToken) + 1, 8);
      memcpy(inner, e + 1, (u64)(k - 1) * sizeof(PPToken));
      if (k > 1) {
        inner[0].flags &= ~(PP_SPACE | PP_BOL);
      }
      pp_join_spellings(pp, inner, k - 1);
      *angled = true;
      ok = true;
    }
  }
  pp_truncate(&pp->exp, mark, sizeof(PPToken));
  if (!ok) {
    pp_diag(pp, loc, "error", "expected \"FILENAME\" or <FILENAME>");
  }
  return ok;
}

// Emits a line of tokens to the output as a pragma: #, then the tokens, then
// an end-of-line token
static void pp_emit_pragma(PP *pp, const PPToken *t, u32 n, u32 loc) {
  u32 mark = PP_COUNT(pp->result, PPToken);
  PPToken hash = {.kind = TOK_HASH, .loc = loc, .flags = PP_BOL | PP_PRAGMA};
  BufAppend(&pp->result, &hash, sizeof(hash));
  // Clang passes pragmas through unexpanded, but for #pragma omp
  const u8 *ns = n >= 2 && t[1].kind == TOK_IDENT
                     ? ident_name(pp->idents, t[1].payload)
                     : PP_EMPTY_STR;
  bool expand = StrLen(ns) == 3 && memcmp(ns, "omp", 3) == 0;
  for (u32 i = 0; i < n; i++) {
    PPToken *x = pp_push(&pp->result, sizeof(PPToken));
    *x = t[i];
    if (!expand || i < 2) {
      x->flags |= PP_NO_EXPAND;
    }
  }
  PPToken eol = {.kind = PP_TOK_EOL, .loc = loc};
  BufAppend(&pp->result, &eol, sizeof(eol));
  pp_push_tokens(pp, &PP_AT(pp->result, PPToken, mark),
                 PP_COUNT(pp->result, PPToken) - mark, 0);
  pp_truncate(&pp->result, mark, sizeof(PPToken));
}

// The string literal's contents, as _Pragma and push_macro take them: the
// quotes and any prefix dropped, and \" and \\ unescaped. Into pp->text.
static bool pp_destringize(PP *pp, const PPToken *t) {
  if (t->kind != TOK_STRING) {
    return false;
  }
  u32 len;
  const u8 *sp = pp_spelling(pp, t, &len);
  u32 i = 0;
  while (i < len && sp[i] != '"') {
    i++;
  }
  BufReset(&pp->text);
  for (i++; i + 1 < len; i++) {
    if (sp[i] == '\\' && i + 2 < len && (sp[i + 1] == '"' || sp[i + 1] == '\\')) {
      i++;
    }
    BufAppend(&pp->text, &sp[i], 1);
  }
  return true;
}

// Runs a pragma whose tokens, after the pragma keyword, are t[0..n).
// Returns whether it goes to the output.
static PPToken pp_make(PP *pp, u8 kind, const void *spelling, u32 len,
                       u32 loc, u32 expansion);

static bool pp_is_hex(u8 c) {
  return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'f');
}

static bool pp_pragma(PP *pp, PPSrc *s, const PPToken *t, u32 n, u32 loc) {
  if (n == 0 || t[0].kind != TOK_IDENT) {
    return true;
  }
  u32 id = t[0].payload;
  if (id == ID_ONCE) {
    if (pp->depth == 1 && s != NULL &&
        PP_COUNT(pp->insts, PPInst) > 0 && pp_inst(pp, s->inst)->parent_loc == LEX_NONE) {
      pp_diag(pp, t[0].loc, "warning", "#pragma once in main file");
    } else if (s != NULL) {
      pp_file(pp, s->file)->once = true;
    }
    return false;
  }
  if ((id == ID_PUSH_MACRO || id == ID_POP_MACRO) && n == 4 &&
      t[1].kind == TOK_LPAREN && t[3].kind == TOK_RPAREN &&
      pp_destringize(pp, &t[2])) {
    u32 name = ident_intern(pp->lx->idents, pp->text.data, (u32)pp->text.len,
                            ident_hash(pp->text.data, (u32)pp->text.len));
    if (id == ID_PUSH_MACRO) {
      u32 pair[2] = {name, pp_macro_of(pp, name)};
      BufAppend(&pp->pushed, pair, 8);
    } else {
      for (u32 k = PP_COUNT(pp->pushed, u64); k-- > 0;) {
        u32 *pair = (u32 *)(void *)(pp->pushed.data + (u64)k * 8);
        if (pair[0] == name) {
          pp_macro_set(pp, name, pair[1]);
          memmove(pair, pair + 2, pp->pushed.len - (u64)(k + 1) * 8);
          pp->pushed.len -= 8;
          break;
        }
      }
    }
    return false;
  }
  const u8 *word = n >= 2 && t[1].kind == TOK_IDENT
                       ? ident_name(pp->idents, t[1].payload)
                       : PP_EMPTY_STR;
  u32 word_len = StrLen(word);
#define PP_WORD(lit)                                                           \
  (word_len == sizeof(lit) - 1 && memcmp(word, lit, word_len) == 0)
  bool clang = n >= 2 && StrLen(ident_name(pp->idents, id)) == 5 &&
               memcmp(ident_name(pp->idents, id), "clang", 5) == 0;
  if ((id == ID_GCC || clang) && PP_WORD("diagnostic")) {
    // Clang prints only those it takes
    const u8 *kind = n >= 3 && t[2].kind == TOK_IDENT
                         ? ident_name(pp->idents, t[2].payload)
                         : PP_EMPTY_STR;
    u32 kl = StrLen(kind);
#define PP_KIND(lit) (kl == sizeof(lit) - 1 && memcmp(kind, lit, kl) == 0)
    if (PP_KIND("push")) {
      pp->diag_pushes++;
      return true;
    }
    if (PP_KIND("pop")) {
      if (pp->diag_pushes == 0) {
        return false;
      }
      pp->diag_pushes--;
      return true;
    }
    return PP_KIND("ignored") || PP_KIND("warning") || PP_KIND("error") ||
           PP_KIND("fatal");
#undef PP_KIND
  }
  if (clang && (PP_WORD("deprecated") || PP_WORD("restrict_expansion") ||
                PP_WORD("final") || PP_WORD("arc_cf_code_audited") ||
                PP_WORD("module"))) {
    return false;
  }
  if (id == ID_GCC && (PP_WORD("poison") || PP_WORD("dependency"))) {
    return false;
  }
#undef PP_WORD
  if ((id == ID_GCC || clang) && n >= 2 && t[1].kind == TOK_IDENT) {
    if (t[1].payload == ID_SYSTEM_HEADER) {
      if (s != NULL && pp_inst(pp, s->inst)->parent_loc != LEX_NONE) {
        pp_inst(pp, s->inst)->system = true;
        pp_event(pp, PP_TOK_LEAVE, s->inst, LEX_NONE);
      }
      return false;
    }
    if ((t[1].payload == ID_WARNING || t[1].payload == ID_ERROR) && n >= 3 &&
        pp_destringize(pp, &t[2])) {
      pp_diag(pp, t[1].loc, t[1].payload == ID_WARNING ? "warning" : "error",
              "%.*s", (int)pp->text.len, pp->text.data);
    }
    return true;
  }
  if (n >= 1 && t[0].kind == TOK_IDENT) {
    const u8 *nm = ident_name(pp->idents, id);
    if (StrLen(nm) == 4 && memcmp(nm, "mark", 4) == 0) {
      return false;
    }
    if (StrLen(nm) == 7 && memcmp(nm, "message", 7) == 0 && n >= 2) {
      // Clang prints it as message("text"): its strings' values joined,
      // with \, " and bytes that do not print in octal
      Buf *joined = &pp->text;
      BufReset(joined);
      u32 strings = 0;
      for (u32 i = 1; i < n; i++) {
        if (t[i].kind != TOK_STRING) {
          continue;
        }
        u32 len;
        const u8 *sp = pp_spelling(pp, &t[i], &len);
        u32 q = 0;
        while (q < len && sp[q] != '"') {
          q++;
        }
        for (q++; q + 1 < len; q++) {
          u32 c = sp[q];
          if (c == '\\' && q + 2 < len) {
            c = sp[++q];
            static const char from[] = "ntrabfv";
            static const char to[] = "\n\t\r\a\b\f\v";
            const char *hit = c != 0 ? strchr(from, (int)c) : NULL;
            if (hit != NULL) {
              c = (u8)to[hit - from];
            } else if (c == 'x') {
              c = 0;
              while (q + 2 < len && pp_is_hex(sp[q + 1])) {
                u8 h = sp[++q];
                c = c * 16 + (u32)(h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
              }
            } else if (c >= '0' && c <= '7') {
              c -= '0';
              for (u32 k = 0; k < 2 && q + 2 < len && sp[q + 1] >= '0' &&
                              sp[q + 1] <= '7';
                   k++) {
                c = c * 8 + (u32)(sp[++q] - '0');
              }
            }
          }
          u8 b = (u8)c;
          if (b >= 0x20 && b < 0x7f && b != '\\' && b != '"') {
            BufAppend(joined, &b, 1);
          } else {
            char oct[5];
            snprintf(oct, sizeof(oct), "\\%03o", b);
            BufAppend(joined, oct, 4);
          }
        }
        strings++;
      }
      if (strings > 0) {
        pp_diag(pp, t[0].loc, "warning", "%.*s", (int)joined->len,
                joined->data);
        u32 text_len = (u32)joined->len;
        char *text = ArenaPush(pp->scratch, (u64)text_len + 2, 1);
        text[0] = '"';
        memcpy(text + 1, joined->data, text_len);
        text[text_len + 1] = '"';
        PPToken out[5];
        memset(out, 0, sizeof(out));
        out[0].kind = TOK_IDENT;
        out[0].payload = ID_PRAGMA;
        out[0].loc = loc;
        out[1] = t[0];
        out[2] = (PPToken){.kind = TOK_LPAREN, .loc = t[0].loc};
        out[3] = pp_make(pp, TOK_STRING, text, text_len + 2, t[0].loc, 0);
        out[4] = (PPToken){.kind = TOK_RPAREN, .loc = t[0].loc};
        pp_emit_pragma(pp, out, 5, loc);
      }
      return false;
    }
  }
  return true;
}

// The #line in force at loc in instance in, or NULL for none
static const PPLineMark *pp_mark_at(const PP *pp, const PPInst *in, u32 loc) {
  for (u32 m = in->mark; m != 0;) {
    const PPLineMark *mk = &PP_AT(pp->line_marks, PPLineMark, m);
    if (mk->loc <= loc) {
      return mk;
    }
    m = mk->prev;
  }
  return NULL;
}

static void pp_line_directive(PP *pp, PPSrc *s, u32 n, u32 loc, bool gnu) {
  PPToken *copy = ArenaPush(pp->scratch, (u64)n * sizeof(PPToken) + 1, 8);
  memcpy(copy, pp->line.data, (u64)n * sizeof(PPToken));
  u32 mark = gnu ? PP_COUNT(pp->exp, PPToken) : pp_expand_list(pp, copy, n, false);
  if (gnu) {
    BufAppend(&pp->exp, copy, (u64)n * sizeof(PPToken));
  }
  const PPToken *e = &PP_AT(pp->exp, PPToken, mark);
  u32 m = PP_COUNT(pp->exp, PPToken) - mark;
  u64 value = 0;
  bool ok = m >= 1 && e[0].kind == TOK_NUMBER;
  if (ok) {
    u32 len;
    const u8 *sp = pp_spelling(pp, &e[0], &len);
    for (u32 i = 0; i < len; i++) {
      if (sp[i] < '0' || sp[i] > '9') {
        ok = false;
        break;
      }
      value = value * 10 + (u64)(sp[i] - '0');
    }
  }
  if (!ok) {
    pp_diag(pp, m > 0 ? e[0].loc : pp->line_end, "error",
            "#line directive requires a positive integer argument");
  } else {
    // The line after the directive is numbered value
    const LexedFile *lf = pp_file(pp, s->file)->lexed;
    u32 last = n > 0 ? copy[n - 1].loc : loc;
    u32 line, col;
    lex_line_col(lf, last - pp_inst(pp, s->inst)->base, &line, &col);
    // It applies after its own last token; the name, if none is given,
    // stays what the last #line gave
    PPInst *in = pp_inst(pp, s->inst);
    const PPLineMark *before = pp_mark_at(pp, in, last);
    u32 presumed = before != NULL ? before->presumed : 0;
    if (m >= 2 && pp_destringize(pp, &e[1])) {
      presumed = pp_spell_add(pp, pp->text.data, (u32)pp->text.len);
    }
    if (gnu) {
      for (u32 i = 2; i < m; i++) {
        u32 len;
        const u8 *sp = pp_spelling(pp, &e[i], &len);
        if (len == 1 && sp[0] == '3') {
          in->system = true;
        }
      }
    }
    u32 mi = PP_COUNT(pp->line_marks, PPLineMark);
    PPLineMark *mk = pp_push(&pp->line_marks, sizeof(PPLineMark));
    *mk = (PPLineMark){.loc = last + 1,
                       .prev = in->mark,
                       .line_delta = (i64)value - (i64)(line + 1),
                       .presumed = presumed,
                       .system = in->system};
    in->mark = mi;
    pp_event(pp, PP_TOK_LEAVE, s->inst, LEX_NONE);
  }
  pp_truncate(&pp->exp, mark, sizeof(PPToken));
}

static void pp_embed(PP *pp, PPSrc *s, u32 n, u32 loc);

// Runs the directive whose # is the file's current token
static void pp_directive(PP *pp, PPSrc *s) {
  u32 hash_pos = s->pos;
  const LexedFile *lf = pp_file(pp, s->file)->lexed;
  u32 loc = pp_inst(pp, s->inst)->base + lf->offsets[hash_pos];
  pp_lex_diags(pp, s, lf->offsets[hash_pos], true);
  if (s->guard_closed) {
    s->guard = 0; // a directive after the guard's #endif
  }
  ArenaTemp temp = ArenaTempBegin(pp->scratch);
  u32 name_pos = hash_pos + 1;
  if (name_pos >= s->end || (lf->kinds[name_pos] & TOK_BOL)) {
    s->pos = name_pos; // the null directive
    ArenaTempEnd(temp);
    return;
  }
  u8 kind = lf->kinds[name_pos] & TOK_KIND_MASK;
  if (kind == TOK_NUMBER) {
    u32 n = pp_read_line(pp, s, name_pos);
    pp_line_directive(pp, s, n, loc, true);
    ArenaTempEnd(temp);
    return;
  }
  u32 id = kind == TOK_IDENT ? lf->payloads[name_pos] : 0;
  u32 n = pp_read_line(pp, s, name_pos + 1);
  // Diagnostics point at the directive's name, as Clang's do, and those
  // about something missing at the end of its line
  loc = pp_inst(pp, s->inst)->base + lf->offsets[name_pos];
  {
    const PPToken *last = n > 0 ? pp_line_at(pp, n - 1) : NULL;
    u32 len = 0;
    if (last != NULL) {
      pp_spelling(pp, last, &len);
      pp->line_end = last->loc + len;
    } else {
      pp->line_end = loc + (id != 0 ? StrLen(ident_name(pp->idents, id)) : 1);
    }
  }
  // Clang runs no #include met while it collects a macro's arguments
  if (pp->nest > 0 && (id == ID_INCLUDE || id == ID_INCLUDE_NEXT ||
                       id == ID_IMPORT || id == ID_EMBED)) {
    pp_diag(pp, loc, "error", "embedding a #%s directive within macro "
            "arguments is not supported",
            (const char *)ident_name(pp->idents, id));
    ArenaTempEnd(temp);
    return;
  }
  // Directives that take a fixed number of tokens warn about more
  u32 most = id == ID_IFDEF || id == ID_IFNDEF || id == ID_UNDEF ||
                     id == ID_ELIFDEF || id == ID_ELIFNDEF
                 ? 1
             : id == ID_ENDIF || id == ID_ELSE ? 0
                                               : UINT32_MAX;
  if (n > most) {
    pp_diag(pp, pp_line_at(pp, most)->loc, "warning",
            "extra tokens at end of #%s directive",
            (const char *)ident_name(pp->idents, id));
    n = most;
  }
  switch (id) {
  case ID_DEFINE:
    pp_define(pp, n, loc);
    break;
  case ID_UNDEF:
    pp_undef(pp, n, loc);
    break;
  case ID_IFDEF:
  case ID_IFNDEF: {
    bool ok;
    bool value = pp_ifdef_value(pp, n, loc, &ok);
    if (id == ID_IFNDEF) {
      value = !value;
      if (ok && hash_pos == 0 &&
          PP_COUNT(pp->conds, PPCond) == s->cond_base) {
        s->guard = pp_line_at(pp, 0)->payload;
        s->guard_cond = s->cond_base;
        s->guard_open = true;
      }
    }
    pp_cond_push(pp, s, ok && value, loc);
    break;
  }
  case ID_IF: {
    u32 guard;
    if (hash_pos == 0 && PP_COUNT(pp->conds, PPCond) == s->cond_base &&
        pp_guard_test(pp, n, &guard)) {
      s->guard = guard;
      s->guard_cond = s->cond_base;
      s->guard_open = true;
    }
    pp_cond_push(pp, s, pp_eval_if(pp, n, loc), loc);
    break;
  }
  case ID_ELIF:
  case ID_ELIFDEF:
  case ID_ELIFNDEF:
  case ID_ELSE:
    pp_cond_next(pp, s, id, n, loc);
    break;
  case ID_ENDIF: {
    if (pp_cond_top(pp, s, loc, "#endif") != NULL) {
      u32 index = PP_COUNT(pp->conds, PPCond) - 1;
      if (s->guard != 0 && index == s->guard_cond) {
        s->guard_open = false;
        s->guard_closed = true;
      }
      pp->conds.len -= sizeof(PPCond);
    }
    break;
  }
  case ID_INCLUDE:
  case ID_INCLUDE_NEXT:
  case ID_IMPORT: {
    if (n == 0) {
      pp_diag(pp, pp->line_end, "error",
              "expected \"FILENAME\" or <FILENAME>");
      break;
    }
    PPToken *copy = ArenaPush(pp->scratch, (u64)n * sizeof(PPToken), 8);
    memcpy(copy, pp->line.data, (u64)n * sizeof(PPToken));
    bool angled;
    if (pp_header_name(pp, copy, n, &angled, copy[0].loc)) {
      char *name = pp_strdup(pp->scratch, (const char *)pp->text.data,
                             pp->text.len);
      // s may have moved if expanding the name pushed sources
      PPSrc *cur = pp_top(pp);
      pp_include(pp, cur, name, (u32)strlen(name), angled,
                 id == ID_INCLUDE_NEXT, id == ID_IMPORT, copy[0].loc);
    }
    break;
  }
  case ID_LINE:
    pp_line_directive(pp, s, n, loc, false);
    break;
  case ID_ERROR:
  case ID_WARNING:
    pp_join_spellings(pp, (PPToken *)(void *)pp->line.data, n);
    pp_diag(pp, loc, id == ID_ERROR ? "error" : "warning", "%.*s",
            (int)pp->text.len, pp->text.data);
    break;
  case ID_PRAGMA: {
    PPToken *copy = ArenaPush(pp->scratch, (u64)(n + 1) * sizeof(PPToken), 8);
    memset(copy, 0, sizeof(PPToken));
    copy[0].kind = TOK_IDENT;
    copy[0].payload = ID_PRAGMA;
    copy[0].loc = pp_inst(pp, s->inst)->base + lf->offsets[name_pos];
    memcpy(copy + 1, pp->line.data, (u64)n * sizeof(PPToken));
    if (pp_pragma(pp, s, copy + 1, n, loc)) {
      pp_emit_pragma(pp, copy, n + 1, loc);
    }
    break;
  }
  case ID_IDENT:
  case ID_SCCS: {
    PPToken *copy = ArenaPush(pp->scratch, (u64)(n + 1) * sizeof(PPToken), 8);
    memset(copy, 0, sizeof(PPToken));
    copy[0].kind = TOK_IDENT;
    copy[0].payload = id;
    copy[0].loc = pp_inst(pp, s->inst)->base + lf->offsets[name_pos];
    memcpy(copy + 1, pp->line.data, (u64)n * sizeof(PPToken));
    pp_emit_pragma(pp, copy, n + 1, loc);
    break;
  }
  case ID_EMBED:
    pp_embed(pp, s, n, loc);
    break;
  default:
    pp_diag(pp, loc, "error", "invalid preprocessing directive");
    break;
  }
  ArenaTempEnd(temp);
}

// --------------------------------------
// Making tokens

static PPToken pp_make(PP *pp, u8 kind, const void *spelling, u32 len,
                       u32 loc, u32 expansion) {
  PPToken t = {.kind = kind, .loc = loc, .expansion = expansion};
  t.payload = pp_spell_add(pp, spelling, len);
  return t;
}

static PPToken pp_make_number(PP *pp, u64 v, u32 loc, u32 expansion) {
  char text[24];
  int n = snprintf(text, sizeof(text), "%llu", (unsigned long long)v);
  return pp_make(pp, TOK_NUMBER, text, (u32)n, loc, expansion);
}

// A string literal holding s, with " and \ escaped
static PPToken pp_make_string(PP *pp, const char *s, u64 len, u32 loc,
                              u32 expansion) {
  BufReset(&pp->text);
  BufAppend(&pp->text, "\"", 1);
  for (u64 i = 0; i < len; i++) {
    if (s[i] == '"' || s[i] == '\\') {
      BufAppend(&pp->text, "\\", 1);
    }
    BufAppend(&pp->text, &s[i], 1);
  }
  BufAppend(&pp->text, "\"", 1);
  return pp_make(pp, TOK_STRING, pp->text.data, (u32)pp->text.len, loc,
                 expansion);
}

// The # operator: n tokens as a string literal
static PPToken pp_stringify(PP *pp, const PPToken *t, u32 n, u32 loc,
                            u32 expansion) {
  BufReset(&pp->text);
  BufAppend(&pp->text, "\"", 1);
  bool first = true;
  for (u32 i = 0; i < n; i++) {
    if (t[i].kind == PP_TOK_PLACEMARKER) {
      continue;
    }
    if (!first && (t[i].flags & (PP_SPACE | PP_BOL))) {
      BufAppend(&pp->text, " ", 1);
    }
    first = false;
    u32 len;
    const u8 *sp = pp_spelling(pp, &t[i], &len);
    bool quoted = t[i].kind == TOK_STRING || t[i].kind == TOK_CHAR ||
                  (t[i].kind == TOK_OTHER && len > 0 &&
                   (sp[len > 1 ? 0 : 0] == '"' || sp[0] == '\''));
    for (u32 k = 0; k < len; k++) {
      if (quoted && (sp[k] == '"' || sp[k] == '\\')) {
        BufAppend(&pp->text, "\\", 1);
      }
      BufAppend(&pp->text, &sp[k], 1);
    }
  }
  BufAppend(&pp->text, "\"", 1);
  PPToken r = pp_make(pp, TOK_STRING, pp->text.data, (u32)pp->text.len, loc,
                      expansion);
  return r;
}

// The ## operator. Returns false, leaving *out as l, if the spellings joined
// do not form one token.
static bool pp_paste(PP *pp, const PPToken *l, const PPToken *r, PPToken *out) {
  if (l->kind == PP_TOK_PLACEMARKER) {
    *out = *r;
    out->flags = (out->flags & ~PP_SPACE) | (l->flags & PP_SPACE);
    return true;
  }
  if (r->kind == PP_TOK_PLACEMARKER) {
    *out = *l;
    return true;
  }
  u32 ll, rl;
  const u8 *ls = pp_spelling(pp, l, &ll);
  const u8 *rs = pp_spelling(pp, r, &rl);
  ArenaTemp temp = ArenaTempBegin(pp->scratch);
  u8 *text = ArenaPush(pp->scratch, (u64)ll + rl, 1);
  memcpy(text, ls, ll);
  memcpy(text + ll, rs, rl);
  LexedFile lf;
  lex_text(pp->lx, text, (u64)ll + rl, false, pp->scratch, &lf);
  bool ok = lf.token_count == 1 && lf.diag_count == 0 && lf.offsets[0] == 0;
  *out = *l;
  out->flags &= PP_SPACE;
  if (ok) {
    out->kind = lf.kinds[0] & TOK_KIND_MASK;
    out->payload = lf.payloads[0];
    if (pp_has_spell(out->kind)) {
      const u8 *sp = lf.literals + lf.payloads[0];
      out->payload = pp_spell_add(pp, sp, StrLen(sp));
    }
  } else {
    pp_diag(pp, l->loc, "error",
            "pasting formed '%.*s', an invalid preprocessing token",
            (int)(ll + rl), (const char *)text);
    *out = *l;
  }
  ArenaTempEnd(temp);
  return ok;
}

// --------------------------------------
// Macro expansion

typedef enum {
  PP_ARGS_OK,
  PP_ARGS_COUNT,        // the wrong number of arguments
  PP_ARGS_UNTERMINATED, // no ) before the end
} PPArgsResult;

// Collects the arguments of an invocation of macro m, whose ( is next, into
// argv and args. Fills *end_loc with the closing )'s location.
static PPArgsResult pp_collect_args(PP *pp, u32 mi, u32 name_loc,
                                    u32 *end_loc) {
  PPToken t;
  pp_next_raw(pp, &t); // the (
  pp->nest++;
  u32 argv_mark = PP_COUNT(pp->argv, PPArg);
  PPMacro *m = pp_macro(pp, mi);
  u32 params = m->param_count;
  bool variadic = (m->flags & PP_MACRO_VARIADIC) != 0;
  PPArg *a = pp_push(&pp->argv, sizeof(PPArg));
  a->start = PP_COUNT(pp->args, PPToken);
  u32 depth = 0;
  bool ok = true;
  for (;;) {
    pp_next_raw(pp, &t);
    if (t.kind == PP_TOK_EOF || t.kind == PP_TOK_END) {
      pp_unread(pp, &t);
      pp_diag(pp, name_loc, "error",
              "unterminated function-like macro invocation");
      pp_diag(pp, pp_macro(pp, mi)->def_loc, "note", "macro '%s' defined here",
              (const char *)ident_name(pp->idents, pp_macro(pp, mi)->name));
      ok = false;
      break;
    }
    if (t.kind == TOK_LPAREN) {
      depth++;
    } else if (t.kind == TOK_RPAREN) {
      if (depth == 0) {
        *end_loc = t.loc;
        break;
      }
      depth--;
    } else if (t.kind == TOK_COMMA && depth == 0 &&
               !(variadic && PP_COUNT(pp->argv, PPArg) - argv_mark == params)) {
      a = pp_push(&pp->argv, sizeof(PPArg));
      a->start = PP_COUNT(pp->args, PPToken);
      continue;
    }
    if (t.flags & PP_BOL) {
      t.flags = (u8)((t.flags & ~PP_BOL) | PP_SPACE);
    }
    if (t.kind == TOK_IDENT && !(t.flags & PP_NO_EXPAND)) {
      u32 mm = pp_macro_of(pp, t.payload);
      if (mm != 0 && (pp_macro(pp, mm)->flags & PP_MACRO_DISABLED)) {
        t.flags |= PP_NO_EXPAND;
      }
    }
    BufAppend(&pp->args, &t, sizeof(t));
    a = &PP_AT(pp->argv, PPArg, PP_COUNT(pp->argv, PPArg) - 1);
    a->count++;
  }
  pp->nest--;
  if (!ok) {
    return PP_ARGS_UNTERMINATED;
  }
  u32 argc = PP_COUNT(pp->argv, PPArg) - argv_mark;
  const u8 *nm = ident_name(pp->idents, m->name);
  if (params == 0) {
    if (argc > 1 || PP_AT(pp->argv, PPArg, argv_mark).count > 0) {
      pp_diag(pp, name_loc, "error",
              "too many arguments provided to function-like macro invocation");
      return PP_ARGS_COUNT;
    }
  } else if (variadic) {
    if (argc + 1 < params) {
      pp_diag(pp, name_loc, "error",
              "too few arguments provided to function-like macro invocation");
      return PP_ARGS_COUNT;
    }
    if (argc + 1 == params) {
      PPArg *e = pp_push(&pp->argv, sizeof(PPArg));
      e->start = PP_COUNT(pp->args, PPToken);
      e->omitted = true;
    }
  } else if (argc != params) {
    pp_diag(pp, name_loc, "error",
            argc < params ? "too few arguments provided to function-like "
                            "macro invocation"
                          : "too many arguments provided to function-like "
                            "macro invocation");
    (void)nm;
    return PP_ARGS_COUNT;
  }
  return PP_ARGS_OK;
}

// The argument's tokens fully expanded, made on first use
static void pp_arg_expand(PP *pp, u32 ai) {
  PPArg *a = &PP_AT(pp->argv, PPArg, ai);
  if (a->expanded) {
    return;
  }
  u32 start = a->start, count = a->count;
  u32 mark = pp_expand_list(pp, &PP_AT(pp->args, PPToken, start), count,
                            pp->in_if);
  a = &PP_AT(pp->argv, PPArg, ai);
  a->exp_start = mark;
  a->exp_count = PP_COUNT(pp->exp, PPToken) - mark;
  a->expanded = true;
}

// Appends tokens to the expansion being built, pasting the first onto the
// last one there if paste is set
static void pp_add(PP *pp, const PPToken *t, u32 n, bool paste) {
  u32 i = 0;
  if (paste && n > 0) {
    u32 last = PP_COUNT(pp->result, PPToken) - 1;
    PPToken l = PP_AT(pp->result, PPToken, last), joined;
    if (pp_paste(pp, &l, &t[0], &joined)) {
      PP_AT(pp->result, PPToken, last) = joined;
      i = 1;
    }
  }
  BufAppend(&pp->result, t + i, (u64)(n - i) * sizeof(PPToken));
}

// Builds macro mi's expansion into result from its body and arguments
static void pp_substitute(PP *pp, u32 mi, const PPToken *name, u32 argv_mark,
                          u32 expansion) {
  PPMacro *m = pp_macro(pp, mi);
  u32 body = m->body, count = m->body_count;
  bool variadic = (m->flags & PP_MACRO_VARIADIC) != 0;
  u32 va = variadic ? m->param_count - 1u : UINT32_MAX;
  u32 res_mark = PP_COUNT(pp->result, PPToken);
  bool paste = false;
  u32 va_str_mark = UINT32_MAX; // where # __VA_OPT__'s tokens start
  u32 va_str_index = 0;
  for (u32 i = 0; i < count; i++) {
    PPToken b = PP_AT(pp->bodies, PPToken, body + i);
    PPToken piece;
    switch (b.kind) {
    case PP_TOK_PARAM: {
      u32 ai = argv_mark + b.aux;
      bool raw = paste || (b.flags & PP_PASTE_LEFT);
      PPArg *a = &PP_AT(pp->argv, PPArg, ai);
      u32 rlast = PP_COUNT(pp->result, PPToken);
      // GNU: , ## __VA_ARGS__ drops the comma when the variable arguments
      // are left out. In a macro with no other parameter that is any empty
      // call, but strict C99 and later keep the comma there, as Clang does.
      if (paste && b.aux == va && rlast > res_mark &&
          PP_AT(pp->result, PPToken, rlast - 1).kind == TOK_COMMA) {
        const Dialect *dia = &pp->opt->dialect;
        bool only = m->param_count == 1;
        if (a->count == 0 &&
            ((a->omitted && !only) ||
             (only && (dia->gnu || dia->version < STD_C99)))) {
          pp->result.len -= sizeof(PPToken);
          paste = false;
          continue;
        }
        paste = false;
        raw = true;
      }
      if (!raw) {
        pp_arg_expand(pp, ai);
        a = &PP_AT(pp->argv, PPArg, ai);
      }
      u32 n = raw ? a->count : a->exp_count;
      if (n == 0) {
        if (raw) {
          PPToken pm = {.kind = PP_TOK_PLACEMARKER, .loc = name->loc,
                        .flags = b.flags & PP_SPACE};
          pp_add(pp, &pm, 1, paste);
        }
        break;
      }
      u32 at = PP_COUNT(pp->result, PPToken);
      const PPToken *src = raw ? &PP_AT(pp->args, PPToken, a->start)
                               : &PP_AT(pp->exp, PPToken, a->exp_start);
      // Copy first: pasting may lex, which does not touch these buffers
      PPToken *tmp = ArenaPush(pp->scratch, (u64)n * sizeof(PPToken), 8);
      memcpy(tmp, src, (u64)n * sizeof(PPToken));
      tmp[0].flags = (u8)((tmp[0].flags & ~PP_SPACE) | (b.flags & PP_SPACE));
      for (u32 k = 0; k < n; k++) {
        tmp[k].flags &= ~PP_BOL;
        if (tmp[k].expansion == 0) {
          tmp[k].expansion = expansion;
        }
      }
      pp_add(pp, tmp, n, paste);
      (void)at;
      break;
    }
    case PP_TOK_STRINGIFY: {
      PPArg *a = &PP_AT(pp->argv, PPArg, argv_mark + b.aux);
      piece = pp_stringify(pp, &PP_AT(pp->args, PPToken, a->start), a->count,
                           name->loc, expansion);
      piece.flags = b.flags & PP_SPACE;
      pp_add(pp, &piece, 1, paste);
      break;
    }
    case PP_TOK_VA_OPT:
    case PP_TOK_VA_OPT_STRINGIFY: {
      pp_arg_expand(pp, argv_mark + va);
      bool present = PP_AT(pp->argv, PPArg, argv_mark + va).exp_count > 0;
      if (b.kind == PP_TOK_VA_OPT_STRINGIFY) {
        va_str_mark = PP_COUNT(pp->result, PPToken);
        va_str_index = i;
      }
      if (!present) {
        i = b.aux; // to the closing ), handled below
        i--;
        PPToken pm = {.kind = PP_TOK_PLACEMARKER, .loc = name->loc,
                      .flags = b.flags & PP_SPACE};
        if (b.kind == PP_TOK_VA_OPT) {
          pp_add(pp, &pm, 1, paste);
          paste = false;
        }
      }
      continue; // keeps paste for the first token inside
    }
    case PP_TOK_VA_END:
      if (va_str_mark != UINT32_MAX) {
        u32 n = PP_COUNT(pp->result, PPToken) - va_str_mark;
        PPToken *tmp = ArenaPush(pp->scratch, (u64)n * sizeof(PPToken) + 1, 8);
        memcpy(tmp, &PP_AT(pp->result, PPToken, va_str_mark),
               (u64)n * sizeof(PPToken));
        pp->result.len = (u64)va_str_mark * sizeof(PPToken);
        piece = pp_stringify(pp, tmp, n, name->loc, expansion);
        piece.flags =
            PP_AT(pp->bodies, PPToken, body + va_str_index).flags & PP_SPACE;
        pp_add(pp, &piece, 1, paste);
        va_str_mark = UINT32_MAX;
      }
      break;
    default:
      piece = b;
      piece.loc = name->loc;
      piece.expansion = expansion;
      piece.flags &= PP_SPACE;
      pp_add(pp, &piece, 1, paste);
      break;
    }
    paste = (b.flags & PP_PASTE_LEFT) != 0;
  }
  // Placemarkers have done their work
  u32 w = res_mark;
  u32 end = PP_COUNT(pp->result, PPToken);
  for (u32 r = res_mark; r < end; r++) {
    PPToken t = PP_AT(pp->result, PPToken, r);
    if (t.kind == PP_TOK_PLACEMARKER) {
      if (t.flags & PP_SPACE && r + 1 < end) {
        PP_AT(pp->result, PPToken, r + 1).flags |= PP_SPACE;
      }
      continue;
    }
    PP_AT(pp->result, PPToken, w++) = t;
  }
  pp->result.len = (u64)w * sizeof(PPToken);
}

static bool pp_builtin(PP *pp, u32 mi, PPToken *name);

// Expands macro mi, whose name is *name and whose ( is next if it takes
// arguments. Returns true if it pushed its expansion, or false to hand out
// *name, which a builtin may have replaced with its value.
static bool pp_expand_macro(PP *pp, u32 mi, PPToken *name) {
  PPMacro *m = pp_macro(pp, mi);
  if (m->kind == PP_MACRO_BUILTIN || m->kind == PP_MACRO_BUILTIN_CALL) {
    return pp_builtin(pp, mi, name);
  }
  ArenaTemp temp = ArenaTempBegin(pp->scratch);
  u32 argv_mark = PP_COUNT(pp->argv, PPArg);
  u32 args_mark = PP_COUNT(pp->args, PPToken);
  u32 exp_mark = PP_COUNT(pp->exp, PPToken);
  u32 res_mark = PP_COUNT(pp->result, PPToken);
  u32 end_loc = name->loc;
  PPArgsResult args = PP_ARGS_OK;
  if (m->kind == PP_MACRO_FUNCTION) {
    args = pp_collect_args(pp, mi, name->loc, &end_loc);
  }
  bool ok = args == PP_ARGS_OK;
  if (ok) {
    u32 expansion = PP_COUNT(pp->expansions, PPExpansion);
    PPExpansion *e = pp_push(&pp->expansions, sizeof(PPExpansion));
    e->macro = mi;
    e->loc = name->loc;
    e->parent = name->expansion;
    e->top_loc = name->expansion != 0
                     ? PP_AT(pp->expansions, PPExpansion, name->expansion).top_loc
                     : name->loc;
    e->end_loc = name->expansion != 0
                     ? PP_AT(pp->expansions, PPExpansion, name->expansion).end_loc
                     : end_loc;
    pp_substitute(pp, mi, name, argv_mark, expansion);
    u32 n = PP_COUNT(pp->result, PPToken) - res_mark;
    if (n > 0) {
      PPToken *first = &PP_AT(pp->result, PPToken, res_mark);
      first->flags = (u8)((first->flags & ~PP_SPACE) | (name->flags & PP_SPACE));
    }
    pp_push_tokens(pp, &PP_AT(pp->result, PPToken, res_mark), n, mi);
  }
  pp_truncate(&pp->result, res_mark, sizeof(PPToken));
  pp_truncate(&pp->exp, exp_mark, sizeof(PPToken));
  pp_truncate(&pp->args, args_mark, sizeof(PPToken));
  pp_truncate(&pp->argv, argv_mark, sizeof(PPArg));
  ArenaTempEnd(temp);
  // Clang drops the name of an invocation with no ), and keeps the name of
  // one with the wrong number of arguments
  return args != PP_ARGS_COUNT;
}

// defined X or defined(X), in an #if line: replaces *t with 1 or 0
static void pp_defined(PP *pp, PPToken *t) {
  PPToken n;
  pp_next_raw(pp, &n);
  bool paren = n.kind == TOK_LPAREN;
  if (paren) {
    pp_next_raw(pp, &n);
  }
  bool value = false;
  if (n.kind != TOK_IDENT) {
    pp_unread(pp, &n);
    pp_diag(pp, t->loc, "error", "macro name must be an identifier");
  } else {
    value = pp_macro_of(pp, n.payload) != 0;
    if (paren) {
      PPToken close;
      pp_next_raw(pp, &close);
      if (close.kind != TOK_RPAREN) {
        pp_unread(pp, &close);
        pp_diag(pp, n.loc, "error", "missing ')' after 'defined'");
      }
    }
  }
  *t = pp_make_number(pp, value, t->loc, t->expansion);
}

static void pp_expand_next(PP *pp, PPToken *t) {
  for (;;) {
    pp_next_raw(pp, t);
    if (t->kind != TOK_IDENT || (t->flags & PP_NO_EXPAND)) {
      return;
    }
    u32 mi = pp_macro_of(pp, t->payload);
    u8 space = t->flags & (PP_SPACE | PP_BOL);
    if (mi == 0) {
      if (pp->in_if && t->payload == ID_DEFINED) {
        pp_defined(pp, t);
        t->flags |= space;
      }
      return;
    }
    PPMacro *m = pp_macro(pp, mi);
    if (m->flags & PP_MACRO_DISABLED) {
      t->flags |= PP_NO_EXPAND;
      return;
    }
    if ((m->kind == PP_MACRO_FUNCTION || m->kind == PP_MACRO_BUILTIN_CALL) &&
        !pp_peek_lparen(pp)) {
      if (m->kind == PP_MACRO_BUILTIN_CALL && t->payload == ID__PRAGMA) {
        pp_expand_macro(pp, mi, t); // reports it, and drops the name
        continue;
      }
      if (m->kind == PP_MACRO_BUILTIN_CALL) {
        const u8 *nm = ident_name(pp->idents, t->payload);
        pp_diag(pp, t->loc, "error", "missing '(' after '%.*s'",
                (int)StrLen(nm), nm);
        *t = pp_make_number(pp, 0, t->loc, t->expansion);
      }
      return;
    }
    if (!pp_expand_macro(pp, mi, t)) {
      t->flags |= space; // a builtin's value takes its name's place
      return;
    }
  }
}

// --------------------------------------
// Builtin macros


// Looks name up in a table of "name=value" entries. Returns the value's
// text, or NULL.
static const char *pp_has_lookup(const char *const *table, u32 count,
                                 const u8 *name, u32 len) {
  for (u32 i = 0; i < count; i++) {
    const char *e = table[i];
    if (strncmp(e, (const char *)name, len) == 0 && e[len] == '=') {
      return e + len + 1;
    }
  }
  return NULL;
}

// Reads a builtin's parenthesized operand, unexpanded, into pp->line
static bool pp_builtin_operand(PP *pp, u32 loc) {
  PPToken t;
  pp_next_raw(pp, &t); // the (
  BufReset(&pp->line);
  u32 depth = 0;
  for (;;) {
    pp_next_raw(pp, &t);
    if (t.kind == PP_TOK_EOF || t.kind == PP_TOK_END) {
      pp_unread(pp, &t);
      pp_diag(pp, loc, "error", "missing ')' after builtin operand");
      return false;
    }
    if (t.kind == TOK_LPAREN) {
      depth++;
    } else if (t.kind == TOK_RPAREN) {
      if (depth == 0) {
        return true;
      }
      depth--;
    }
    BufAppend(&pp->line, &t, sizeof(t));
  }
}

static const char *pp_month(u32 m) {
  static const char *const names[] = {"Jan", "Feb", "Mar", "Apr",
                                      "May", "Jun", "Jul", "Aug",
                                      "Sep", "Oct", "Nov", "Dec"};
  return names[m % 12];
}

// Civil date from days since 1970-01-01
static void pp_civil(i64 days, i64 *y, u32 *m, u32 *d) {
  days += 719468;
  i64 era = (days >= 0 ? days : days - 146096) / 146097;
  u32 doe = (u32)(days - era * 146097);
  u32 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  u32 mp = (5 * doy + 2) / 153;
  *d = doy - (153 * mp + 2) / 5 + 1;
  *m = mp < 10 ? mp + 3 : mp - 9;
  *y = (i64)yoe + era * 400 + (*m <= 2);
}

// The file a location is in, and its line, as #line presents them
static void pp_presumed(PP *pp, u32 loc, const char **path, u32 *line) {
  PPInst *in = pp_inst(pp, pp_inst_of(pp, loc));
  PPFile *f = pp_file(pp, in->file);
  u32 col;
  lex_line_col(f->lexed, loc - in->base, line, &col);
  const PPLineMark *mk = pp_mark_at(pp, in, loc);
  *line = (u32)((i64)*line + (mk != NULL ? mk->line_delta : 0));
  *path = mk != NULL && mk->presumed != 0
              ? (const char *)pp_spell_at(pp, mk->presumed)
              : f->path;
}

static u32 pp_current_inst(PP *pp) {
  for (u32 i = PP_COUNT(pp->srcs, PPSrc); i-- > 0;) {
    PPSrc *s = &PP_AT(pp->srcs, PPSrc, i);
    if (s->kind == PP_SRC_FILE) {
      return s->inst;
    }
  }
  return 0;
}

static bool pp_target_answer(u32 which, const u8 *s, u32 len) {
#define PP_IS(lit) (len == sizeof(lit) - 1 && memcmp(s, lit, len) == 0)
  switch (which) {
  case ID___IS_TARGET_ARCH:
    return PP_IS("arm64") || PP_IS("aarch64");
  case ID___IS_TARGET_VENDOR:
    return PP_IS("apple");
  case ID___IS_TARGET_OS:
    return PP_IS("macos") || PP_IS("macosx") || PP_IS("darwin");
  case ID___IS_TARGET_ENVIRONMENT:
    return PP_IS("unknown");
  default:
    return false;
  }
#undef PP_IS
}

static bool pp_embed_find(PP *pp, const char *name, u32 len, bool angled,
                          char *out, u64 cap);

static bool pp_builtin(PP *pp, u32 mi, PPToken *name) {
  PPMacro *m = pp_macro(pp, mi);
  u32 id = m->name;
  u32 loc = name->loc;
  u32 exp = name->expansion;
  u32 at = exp != 0 ? PP_AT(pp->expansions, PPExpansion, exp).end_loc : loc;
  const char *path;
  u32 line;
  switch (id) {
  case ID___FILE__:
  case ID___FILE_NAME__: {
    // The file being read, as the latest #line in it names it
    const PPInst *in = pp_inst(pp, pp_current_inst(pp));
    const PPLineMark *mk =
        in->mark != 0 ? &PP_AT(pp->line_marks, PPLineMark, in->mark) : NULL;
    path = mk != NULL && mk->presumed != 0
               ? (const char *)pp_spell_at(pp, mk->presumed)
               : pp_file(pp, in->file)->path;
    const char *p = path;
    if (id == ID___FILE_NAME__) {
      u64 dl = platform_path_dir_len(path);
      p = dl > 0 ? path + dl + (path[dl] == '/' || path[dl] == '\\') : path;
    }
    *name = pp_make_string(pp, p, strlen(p), loc, exp);
    return false;
  }
  case ID___BASE_FILE__:
    *name = pp_make_string(pp, pp->main_path, strlen(pp->main_path), loc, exp);
    return false;
  case ID___LINE__:
    pp_presumed(pp, at, &path, &line);
    *name = pp_make_number(pp, line, loc, exp);
    return false;
  case ID___COUNTER__:
    *name = pp_make_number(pp, pp->counter++, loc, exp);
    return false;
  case ID___INCLUDE_LEVEL__:
    *name = pp_make_number(pp, pp->depth > 0 ? pp->depth - 1 : 0, loc, exp);
    return false;
  case ID___DATE__:
  case ID___TIME__:
  case ID___TIMESTAMP__: {
    i64 secs = pp->opt->date;
    if (id == ID___TIMESTAMP__ && !pp->opt->date_fixed) {
      PPFile *f = pp_file(pp, pp_inst(pp, pp_current_inst(pp))->file);
      secs = f->info.modified_ns / 1000000000;
      secs += platform_utc_offset_s(secs);
    }
    i64 days = secs >= 0 ? secs / 86400 : (secs - 86399) / 86400;
    u32 sod = (u32)(secs - days * 86400);
    i64 y;
    u32 mo, d;
    pp_civil(days, &y, &mo, &d);
    char text[64];
    static const char *const wd[] = {"Thu", "Fri", "Sat", "Sun",
                                     "Mon", "Tue", "Wed"};
    if (id == ID___DATE__) {
      snprintf(text, sizeof(text), "%s %2u %lld", pp_month(mo - 1), d,
               (long long)y);
    } else if (id == ID___TIME__) {
      snprintf(text, sizeof(text), "%02u:%02u:%02u", sod / 3600,
               sod / 60 % 60, sod % 60);
    } else {
      snprintf(text, sizeof(text), "%s %s %2u %02u:%02u:%02u %lld",
               wd[((days % 7) + 7) % 7], pp_month(mo - 1), d, sod / 3600,
               sod / 60 % 60, sod % 60, (long long)y);
    }
    *name = pp_make_string(pp, text, strlen(text), loc, exp);
    return false;
  }
  case ID__PRAGMA: {
    if (!pp_peek_lparen(pp) || !pp_builtin_operand(pp, loc) ||
        PP_COUNT(pp->line, PPToken) != 1 ||
        !pp_destringize(pp, &PP_AT(pp->line, PPToken, 0))) {
      pp_diag(pp, loc, "error", "_Pragma takes a parenthesized string literal");
      return true;
    }
    ArenaTemp temp = ArenaTempBegin(pp->scratch);
    u64 len = pp->text.len;
    u8 *text = ArenaPush(pp->scratch, len + 1, 1);
    memcpy(text, pp->text.data, len);
    LexedFile lf;
    lex_text(pp->lx, text, len, false, pp->scratch, &lf);
    u32 n = lf.token_count;
    PPToken *t = ArenaPush(pp->scratch, ((u64)n + 1) * sizeof(PPToken), 8);
    memset(t, 0, sizeof(PPToken));
    t[0].kind = TOK_IDENT;
    t[0].payload = ID_PRAGMA;
    t[0].loc = loc;
    for (u32 i = 0; i < n; i++) {
      PPToken *x = &t[i + 1];
      memset(x, 0, sizeof(*x));
      x->kind = lf.kinds[i] & TOK_KIND_MASK;
      x->flags = (lf.kinds[i] & TOK_SPACE) ? PP_SPACE : 0;
      x->payload = lf.payloads[i];
      if (i == 0) {
        x->flags |= PP_SPACE;
      }
      if (pp_has_spell(x->kind)) {
        const u8 *sp = lf.literals + lf.payloads[i];
        x->payload = pp_spell_add(pp, sp, StrLen(sp));
      }
      x->loc = loc;
      x->expansion = exp;
    }
    PPSrc *s = pp_top(pp);
    while (s != NULL && s->kind != PP_SRC_FILE) {
      s = s == (PPSrc *)(void *)pp->srcs.data ? NULL : s - 1;
    }
    if (pp_pragma(pp, s, t + 1, n, loc)) {
      pp_emit_pragma(pp, t, n + 1, loc);
    }
    ArenaTempEnd(temp);
    return true;
  }
  default:
    break;
  }
  // The function-like builtins
  u32 value = 0;
  const char *text_value = NULL;
  if (!pp_builtin_operand(pp, loc)) {
    *name = pp_make_number(pp, 0, loc, exp);
    return false;
  }
  u32 n = PP_COUNT(pp->line, PPToken);
  PPToken *op = (PPToken *)(void *)pp->line.data;
  if (id == ID___HAS_INCLUDE || id == ID___HAS_INCLUDE_NEXT ||
      id == ID___HAS_EMBED) {
    if (!pp->in_if) {
      const u8 *nm = ident_name(pp->idents, id);
      pp_diag(pp, loc, "error", "'%.*s' must be used within a preprocessing "
              "directive", (int)StrLen(nm), nm);
    }
    ArenaTemp temp = ArenaTempBegin(pp->scratch);
    PPToken *copy = ArenaPush(pp->scratch, (u64)n * sizeof(PPToken) + 1, 8);
    memcpy(copy, op, (u64)n * sizeof(PPToken));
    u32 embed_n = n;
    if (id == ID___HAS_EMBED) {
      // The parameters after the name do not change the answer here
      embed_n = n > 0 && (copy[0].kind == TOK_HEADER_NAME ||
                          copy[0].kind == TOK_STRING) ? 1 : n;
    }
    bool angled;
    if (pp_header_name(pp, copy, embed_n, &angled, loc)) {
      char *hname = pp_strdup(pp->scratch, (const char *)pp->text.data,
                              pp->text.len);
      if (id == ID___HAS_EMBED) {
        char found[PP_PATH_MAX];
        PlatformFileInfo info;
        if (pp_embed_find(pp, hname, (u32)strlen(hname), angled, found,
                          sizeof(found)) &&
            platform_path_info(found, &info)) {
          value = info.size > 0 ? 1 : 2;
        }
      } else {
        u32 cur = pp_current_inst(pp);
        i32 from = -1;
        if (id == ID___HAS_INCLUDE_NEXT && pp_inst(pp, cur)->dir >= 0) {
          from = pp_inst(pp, cur)->dir + 1;
        }
        u32 file;
        i32 dir;
        bool system;
        value = pp_find_header(pp, hname, (u32)strlen(hname), angled, from,
                               cur, &file, &dir, &system);
      }
    }
    ArenaTempEnd(temp);
    *name = pp_make_number(pp, value, loc, exp);
    return false;
  }
  if (id == ID___HAS_WARNING) {
    if (n == 1 && pp_destringize(pp, &op[0])) {
      text_value = pp_has_lookup(PP_HAS_WARNING, PP_HAS_COUNTS[5],
                                 pp->text.data, (u32)pp->text.len);
    } else {
      pp_diag(pp, loc, "error", "expected string literal in '__has_warning'");
    }
  } else {
    // An identifier, maybe scoped as gnu::name or clang::name
    u32 k = 0;
    if (n >= 3 && op[0].kind == TOK_IDENT &&
        ((op[1].kind == TOK_COLON && n >= 4 && op[2].kind == TOK_COLON) ||
         op[1].kind == TOK_SCOPE)) {
      k = op[1].kind == TOK_SCOPE ? 2 : 3;
    }
    if (n != k + 1 || op[k].kind != TOK_IDENT) {
      pp_diag(pp, loc, "error",
              "builtin feature check macro requires a parenthesized "
              "identifier");
    } else {
      const u8 *s = ident_name(pp->idents, op[k].payload);
      u32 len = StrLen(s);
      if (id == ID___IS_IDENTIFIER) {
        value = op[k].payload >= ID_KEYWORD_END;
      } else if (id == ID___BUILDING_MODULE ||
                 id == ID___HAS_DECLSPEC_ATTRIBUTE ||
                 id == ID___HAS_CPP_ATTRIBUTE ||
                 id == ID___IS_TARGET_VARIANT_OS ||
                 id == ID___IS_TARGET_VARIANT_ENVIRONMENT) {
        value = 0;
      } else if (id >= ID___IS_TARGET_ARCH && id <= ID___IS_TARGET_ENVIRONMENT) {
        value = pp_target_answer(id, s, len);
      } else {
        if (id != ID___HAS_BUILTIN && len > 4 && s[0] == '_' && s[1] == '_' &&
            s[len - 1] == '_' && s[len - 2] == '_') {
          s += 2;
          len -= 4;
        }
        const char *const *table = id == ID___HAS_ATTRIBUTE ? PP_HAS_ATTRIBUTE
                                   : id == ID___HAS_BUILTIN ? PP_HAS_BUILTIN
                                   : id == ID___HAS_C_ATTRIBUTE
                                       ? PP_HAS_C_ATTRIBUTE
                                   : id == ID___HAS_EXTENSION ? PP_HAS_EXTENSION
                                                              : PP_HAS_FEATURE;
        u32 count = id == ID___HAS_ATTRIBUTE   ? PP_HAS_COUNTS[0]
                    : id == ID___HAS_BUILTIN   ? PP_HAS_COUNTS[1]
                    : id == ID___HAS_C_ATTRIBUTE ? PP_HAS_COUNTS[2]
                    : id == ID___HAS_EXTENSION ? PP_HAS_COUNTS[3]
                                               : PP_HAS_COUNTS[4];
        if (id == ID___HAS_FEATURE || id == ID___HAS_EXTENSION) {
          text_value =
              pp_has_lookup(PP_HAS_FEATURE, LEX_COUNT(PP_HAS_FEATURE), s, len);
          if (text_value == NULL && pp->opt->dialect.version >= STD_C11) {
            text_value = pp_has_lookup(PP_HAS_FEATURE_C11,
                                       LEX_COUNT(PP_HAS_FEATURE_C11), s, len);
          }
          if (text_value == NULL && id == ID___HAS_EXTENSION) {
            text_value = pp_has_lookup(PP_HAS_EXTENSION,
                                       LEX_COUNT(PP_HAS_EXTENSION), s, len);
          }
        } else if (id == ID___HAS_C_ATTRIBUTE && k > 0) {
          // Vendor attributes: those GCC and Clang take as attributes
          text_value = pp_has_lookup(PP_HAS_ATTRIBUTE, PP_HAS_COUNTS[0], s, len);
        } else {
          text_value = pp_has_lookup(table, count, s, len);
        }
      }
    }
  }
  if (text_value != NULL) {
    *name = pp_make(pp, TOK_NUMBER, text_value, (u32)strlen(text_value), loc,
                    exp);
  } else {
    *name = pp_make_number(pp, value, loc, exp);
  }
  return false;
}

static void pp_add_builtins(PP *pp) {
  static const u32 object[] = {
      ID___FILE__,          ID___LINE__,      ID___COUNTER__,
      ID___INCLUDE_LEVEL__, ID___BASE_FILE__, ID___FILE_NAME__,
      ID___DATE__,          ID___TIME__,      ID___TIMESTAMP__};
  static const u32 call[] = {
      ID__PRAGMA,
      ID___HAS_INCLUDE,
      ID___HAS_INCLUDE_NEXT,
      ID___HAS_EMBED,
      ID___HAS_ATTRIBUTE,
      ID___HAS_C_ATTRIBUTE,
      ID___HAS_CPP_ATTRIBUTE,
      ID___HAS_DECLSPEC_ATTRIBUTE,
      ID___HAS_BUILTIN,
      ID___HAS_FEATURE,
      ID___HAS_EXTENSION,
      ID___HAS_WARNING,
      ID___IS_IDENTIFIER,
      ID___BUILDING_MODULE,
      ID___IS_TARGET_ARCH,
      ID___IS_TARGET_VENDOR,
      ID___IS_TARGET_OS,
      ID___IS_TARGET_ENVIRONMENT,
      ID___IS_TARGET_VARIANT_OS,
      ID___IS_TARGET_VARIANT_ENVIRONMENT};
  for (u32 i = 0; i < LEX_COUNT(object); i++) {
    pp_macro_set(pp, object[i],
                 pp_macro_new(pp, object[i], PP_MACRO_BUILTIN, LEX_NONE));
  }
  for (u32 i = 0; i < LEX_COUNT(call); i++) {
    pp_macro_set(pp, call[i],
                 pp_macro_new(pp, call[i], PP_MACRO_BUILTIN_CALL, LEX_NONE));
  }
}

// --------------------------------------
// #embed

// Finds a resource for #embed: next to the current file for "name", then in
// the search directories. Writes its path to out.
static bool pp_embed_find(PP *pp, const char *name, u32 len, bool angled,
                          char *out, u64 cap) {
  PlatformFileInfo info;
  char rel[PP_PATH_MAX];
  if (platform_path_is_absolute(name)) {
    snprintf(out, (size_t)cap, "%s", name);
    return platform_path_info(out, &info);
  }
  if (!angled) {
    const char *ipath = pp_file(pp, pp_inst(pp, pp_current_inst(pp))->file)->path;
    u64 dl = platform_path_dir_len(ipath);
    snprintf(rel, sizeof(rel), "%.*s%s%.*s", (int)dl, ipath, dl > 0 ? "/" : "",
             (int)len, name);
    if (platform_path_resolve(out, cap, pp->cwd, rel) &&
        platform_path_info(out, &info)) {
      return true;
    }
  }
  for (u32 i = 0; i < pp->opt->dir_count; i++) {
    const PPDir *d = &pp->opt->dirs[i];
    if (d->kind == PP_DIR_BUILTIN || d->framework ||
        (angled && d->kind == PP_DIR_QUOTE)) {
      continue;
    }
    snprintf(rel, sizeof(rel), "%s/%.*s", d->path, (int)len, name);
    if (platform_path_resolve(out, cap, pp->cwd, rel) &&
        platform_path_info(out, &info)) {
      return true;
    }
  }
  return false;
}

// Finds the tokens of an #embed parameter's parenthesized operand in the
// line, from index *i. Returns the operand's first index and fills *n.
static u32 pp_embed_operand(PP *pp, u32 total, u32 *i, u32 *n) {
  PPToken *t = (PPToken *)(void *)pp->line.data;
  if (*i >= total || t[*i].kind != TOK_LPAREN) {
    *n = 0;
    return *i;
  }
  u32 start = ++*i;
  u32 depth = 0;
  for (; *i < total; ++*i) {
    if (t[*i].kind == TOK_LPAREN) {
      depth++;
    } else if (t[*i].kind == TOK_RPAREN) {
      if (depth == 0) {
        break;
      }
      depth--;
    }
  }
  *n = *i - start;
  if (*i < total) {
    ++*i;
  }
  return start;
}

static void pp_embed(PP *pp, PPSrc *s, u32 n, u32 loc) {
  (void)s;
  if (n == 0) {
    pp_diag(pp, loc, "error", "expected \"FILENAME\" or <FILENAME>");
    return;
  }
  PPToken *line = ArenaPush(pp->scratch, (u64)n * sizeof(PPToken), 8);
  memcpy(line, pp->line.data, (u64)n * sizeof(PPToken));
  bool angled;
  if (!pp_header_name(pp, line, 1, &angled, loc)) {
    return;
  }
  char *name = pp_strdup(pp->scratch, (const char *)pp->text.data, pp->text.len);
  // The parameters
  BufReset(&pp->line);
  BufAppend(&pp->line, line + 1, (u64)(n - 1) * sizeof(PPToken));
  u64 limit = UINT64_MAX;
  u32 pre = 0, pre_n = 0, suf = 0, suf_n = 0, emp = 0, emp_n = 0;
  for (u32 i = 0; i < n - 1;) {
    PPToken *p = &PP_AT(pp->line, PPToken, i++);
    u32 pid = p->kind == TOK_IDENT ? p->payload : 0;
    u32 k;
    u32 at = pp_embed_operand(pp, n - 1, &i, &k);
    if (pid == ID_LIMIT || pid == ID___LIMIT__) {
      PPToken *ops = ArenaPush(pp->scratch, (u64)k * sizeof(PPToken) + 1, 8);
      memcpy(ops, &PP_AT(pp->line, PPToken, at), (u64)k * sizeof(PPToken));
      BufReset(&pp->line);
      memcpy(BufExtend(&pp->line, (u64)k * sizeof(PPToken)), ops,
             (u64)k * sizeof(PPToken));
      bool v = pp_eval_if(pp, k, loc);
      (void)v;
      // pp_eval_if gives truth; take the value again for the limit
      PPToken *copy = ArenaPush(pp->scratch, (u64)k * sizeof(PPToken) + 1, 8);
      memcpy(copy, ops, (u64)k * sizeof(PPToken));
      u32 mark = pp_expand_list(pp, copy, k, true);
      PPEval e = {.pp = pp, .t = &PP_AT(pp->exp, PPToken, mark),
                  .n = PP_COUNT(pp->exp, PPToken) - mark, .loc = loc};
      limit = pp_eval_cond(&e, true).v;
      pp_truncate(&pp->exp, mark, sizeof(PPToken));
      BufReset(&pp->line);
      BufAppend(&pp->line, line + 1, (u64)(n - 1) * sizeof(PPToken));
    } else if (pid == ID_PREFIX || pid == ID___PREFIX__) {
      pre = at;
      pre_n = k;
    } else if (pid == ID_SUFFIX || pid == ID___SUFFIX__) {
      suf = at;
      suf_n = k;
    } else if (pid == ID_IF_EMPTY || pid == ID___IF_EMPTY__) {
      emp = at;
      emp_n = k;
    } else {
      pp_diag(pp, p->loc, "error", "unknown embed preprocessor parameter");
    }
  }
  char path[PP_PATH_MAX];
  PlatformFile file;
  if (!pp_embed_find(pp, name, (u32)strlen(name), angled, path, sizeof(path)) ||
      !platform_file_open(path, &file)) {
    pp_diag(pp, loc, "fatal error", "'%s' file not found", name);
    return;
  }
  u32 mark = PP_COUNT(pp->result, PPToken);
  u64 total = 0;
  u8 chunk[65536];
  bool first = true;
  for (;;) {
    u64 want = sizeof(chunk);
    if (limit - total < want) {
      want = limit - total;
    }
    if (want == 0) {
      break;
    }
    i64 got = platform_file_read(file, chunk, want);
    if (got <= 0) {
      break;
    }
    if (first && pre_n > 0) {
      BufAppend(&pp->result, &PP_AT(pp->line, PPToken, pre),
                (u64)pre_n * sizeof(PPToken));
    }
    for (i64 k = 0; k < got; k++) {
      if (!first) {
        PPToken comma = {.kind = TOK_COMMA, .loc = loc};
        BufAppend(&pp->result, &comma, sizeof(comma));
      }
      PPToken num = pp_make_number(pp, chunk[k], loc, 0);
      num.flags = first ? 0 : PP_SPACE;
      BufAppend(&pp->result, &num, sizeof(num));
      first = false;
    }
    total += (u64)got;
  }
  platform_file_close(file);
  if (total > 0 && suf_n > 0) {
    BufAppend(&pp->result, &PP_AT(pp->line, PPToken, suf),
              (u64)suf_n * sizeof(PPToken));
  }
  if (total == 0 && emp_n > 0) {
    BufAppend(&pp->result, &PP_AT(pp->line, PPToken, emp),
              (u64)emp_n * sizeof(PPToken));
  }
  u32 count = PP_COUNT(pp->result, PPToken) - mark;
  if (count > 0) {
    PP_AT(pp->result, PPToken, mark).flags |= PP_BOL;
    pp_push_tokens(pp, &PP_AT(pp->result, PPToken, mark), count, 0);
  }
  pp_truncate(&pp->result, mark, sizeof(PPToken));
}

// --------------------------------------
// Translation units


static PP *pp_acquire(void) {
  platform_mutex_lock(&pp_pool.mutex);
  PP *pp = pp_pool.count > 0 ? pp_pool.free[--pp_pool.count] : NULL;
  platform_mutex_unlock(&pp_pool.mutex);
  if (pp != NULL) {
    return pp;
  }
  Arena *a = ArenaNew(sizeof(PP) + ((u64)1 << 20));
  pp = ArenaPush(a, sizeof(PP), 64);
  memset(pp, 0, sizeof(*pp));
  pp->arena = ArenaNew(PP_ARENA_RESERVE);
  pp->scratch = ArenaNew(PP_ARENA_RESERVE);
  Buf *bufs[] = {&pp->spell, &pp->diag,  &pp->touched, &pp->macros,
                 &pp->bodies, &pp->param_ids, &pp->pushed, &pp->files,
                 &pp->insts, &pp->expansions, &pp->srcs, &pp->toks,
                 &pp->conds, &pp->args,  &pp->argv,    &pp->result,
                 &pp->exp,   &pp->line,  &pp->text,    &pp->events,
                 &pp->line_marks};
  for (u32 i = 0; i < LEX_COUNT(bufs); i++) {
    BufInit(bufs[i], PP_BUF_RESERVE);
  }
  return pp;
}

static void pp_release(PP *pp) {
  platform_mutex_lock(&pp_pool.mutex);
  if (pp_pool.count < LEX_COUNT(pp_pool.free)) {
    pp_pool.free[pp_pool.count++] = pp;
    pp = NULL;
  }
  platform_mutex_unlock(&pp_pool.mutex);
  (void)pp; // a pool this full keeps the rest: they are few
}


// Adds the predefined macros' text, which depends on the dialect and the
// optimization level, to pp->text
static void pp_predefined_text(PP *pp, Buf *out) {
  const PPOptions *o = pp->opt;
  for (u32 i = 0; i < LEX_COUNT(PP_PREDEFINED); i++) {
    BufAppend(out, PP_PREDEFINED[i], strlen(PP_PREDEFINED[i]));
  }
  const char *version = NULL;
  switch (o->dialect.version) {
  case STD_C89:
    break;
  case STD_C99:
    version = "199901L";
    break;
  case STD_C11:
    version = "201112L";
    break;
  case STD_C17:
    version = "201710L";
    break;
  default:
    version = "202311L";
    for (u32 i = 0; i < LEX_COUNT(PP_PREDEFINED_C23); i++) {
      BufAppend(out, PP_PREDEFINED_C23[i], strlen(PP_PREDEFINED_C23[i]));
    }
    break;
  }
  char line[64];
  if (version != NULL) {
    snprintf(line, sizeof(line), "#define __STDC_VERSION__ %s\n", version);
    BufAppend(out, line, strlen(line));
  }
  const char *inline_kind = o->dialect.version == STD_C89
                                ? "#define __GNUC_GNU_INLINE__ 1\n"
                                : "#define __GNUC_STDC_INLINE__ 1\n";
  BufAppend(out, inline_kind, strlen(inline_kind));
  if (!o->dialect.gnu) {
    const char *s = "#define __STRICT_ANSI__ 1\n";
    BufAppend(out, s, strlen(s));
  }
  const char *opt = o->optimize == 0   ? "#define __NO_INLINE__ 1\n"
                    : o->optimize == 1 ? "#define __OPTIMIZE__ 1\n"
                                       : "#define __OPTIMIZE__ 1\n"
                                         "#define __OPTIMIZE_SIZE__ 1\n";
  BufAppend(out, opt, strlen(opt));
}

// A pseudo-file of text, such as <built-in>, as a file of the unit
static u32 pp_text_file(PP *pp, const char *path, const u8 *text, u64 len) {
  u32 i = PP_COUNT(pp->files, PPFile);
  PPFile *f = pp_push(&pp->files, sizeof(PPFile));
  LexedFile *lf = ArenaPush(pp->arena, sizeof(LexedFile), 8);
  lex_text(pp->lx, text, len, true, pp->arena, lf);
  f = pp_file(pp, i);
  f->lexed = lf;
  f->path = pp_strdup(pp->arena, path, strlen(path));
  f->abs = f->path;
  return i;
}

// Starts a translation unit at the file main, a path as given. Returns false
// if it cannot be read.
static bool pp_begin(PP *pp, const PPOptions *opt, const char *main,
                     const char *cwd) {
  pp->opt = opt;
  pp->cwd = cwd;
  pp->errors = 0;
  pp->fatal = false;
  pp->fatal_seen = false;
  pp->nest = 0;
  pp->in_if = false;
  pp->counter = 0;
  pp->diag_pushes = 0;
  pp->forced = false;
  pp->depth = 0;
  pp->next_base = 0;
  Buf *bufs[] = {&pp->spell, &pp->diag,  &pp->touched, &pp->macros,
                 &pp->bodies, &pp->param_ids, &pp->pushed, &pp->files,
                 &pp->insts, &pp->expansions, &pp->srcs, &pp->toks,
                 &pp->conds, &pp->args,  &pp->argv,    &pp->result,
                 &pp->exp,   &pp->line,  &pp->text,    &pp->events,
                 &pp->line_marks};
  for (u32 i = 0; i < LEX_COUNT(bufs); i++) {
    BufReset(bufs[i]);
  }
  pp_push(&pp->spell, 4); // offset 0 is no spelling
  pp_push(&pp->macros, sizeof(PPMacro));
  pp_push(&pp->expansions, sizeof(PPExpansion));
  pp_push(&pp->line_marks, sizeof(PPLineMark));
  pp->file_map = pp_map_new(pp->arena);
  pp->dir_map = pp_map_new(pp->arena);
  pp_add_builtins(pp);
  pp->main_path = pp_strdup(pp->arena, main, strlen(main));

  u32 f = pp_file_get(pp, main, NULL);
  if (f == UINT32_MAX) {
    pp_diag(pp, LEX_NONE, "error", "no such file or directory: '%s'", main);
    return false;
  }
  pp_enter(pp, f, LEX_NONE, -1, false);
  pp->quiet = true; // no events for the pseudo-files
  if (opt->predefines != NULL && opt->predefines[0] != 0) {
    u32 cl = pp_text_file(pp, "<command line>", (const u8 *)opt->predefines,
                          strlen(opt->predefines));
    pp_enter(pp, cl, LEX_NONE, -1, false);
  }
  BufReset(&pp->text);
  pp_predefined_text(pp, &pp->text);
  u64 len = pp->text.len;
  u8 *text = ArenaPush(pp->scratch, len + 1, 1);
  memcpy(text, pp->text.data, len);
  u32 bi = pp_text_file(pp, "<built-in>", text, len);
  ArenaPopTo(pp->scratch, 0);
  pp_enter(pp, bi, LEX_NONE, -1, true);
  pp->quiet = false;
  return true;
}

static bool pp_is_pseudo(PP *pp, u32 inst) {
  const char *path = pp_file(pp, pp_inst(pp, inst)->file)->path;
  return path[0] == '<' && strncmp(path, PP_BUILTIN_DIR, strlen(PP_BUILTIN_DIR)) != 0;
}

// The next token of the unit, every macro expanded. EOF at the end.
static void pp_next(PP *pp, PPToken *t) {
  for (;;) {
    pp_expand_next(pp, t);
    if (t->kind != PP_TOK_EOF) {
      return;
    }
    PPSrc *s = pp_top(pp);
    if (s == NULL || pp->fatal) {
      t->kind = PP_TOK_EOF;
      return;
    }
    // Leaving a file
    u32 conds = PP_COUNT(pp->conds, PPCond);
    for (u32 i = s->cond_base; i < conds; i++) {
      pp_diag(pp, PP_AT(pp->conds, PPCond, i).loc, "error",
              "unterminated conditional directive");
    }
    pp_truncate(&pp->conds, s->cond_base, sizeof(PPCond));
    if (s->guard != 0 && s->guard_closed) {
      pp_file(pp, s->file)->guard = s->guard;
    }
    u32 inst = s->inst;
    bool pseudo = pp_is_pseudo(pp, inst);
    pp_pop(pp);
    if (pp_top(pp) == NULL) {
      t->kind = PP_TOK_EOF;
      return;
    }
    u32 parent = pp_current_inst(pp);
    if (!pp_is_pseudo(pp, parent)) {
      if (!pseudo) {
        pp_event(pp, PP_TOK_LEAVE, parent, pp_inst(pp, inst)->parent_loc);
      } else if (pp->forced) {
        // Back in the main file from what -include brought in, at its start
        pp_event(pp, PP_TOK_LEAVE, parent, pp_inst(pp, parent)->base);
        PP_AT(pp->events, PPToken, PP_COUNT(pp->events, PPToken) - 1).aux = 1;
        pp->forced = false;
      }
    }
  }
}

// Ends the unit, giving back the files it pinned in the cache
static void pp_end(PP *pp) {
  for (u32 i = 0; i < PP_COUNT(pp->files, PPFile); i++) {
    cache_unpin(pp_file(pp, i)->pin);
  }
  for (u32 i = 0; i < PP_COUNT(pp->touched, u32); i++) {
    pp->pages[PP_AT(pp->touched, u32, i)] = NULL;
  }
  BufReset(&pp->touched);
  BufReset(&pp->files);
  ArenaPopTo(pp->arena, 0);
  ArenaPopTo(pp->scratch, 0);
}

// --------------------------------------
// -E output
//
// Tokens go on the line they came from, so the output keeps the input's
// lines, with line markers where it moves to another file or skips more than
// a few lines, as Clang writes them. A space goes between tokens that had
// whitespace between them, and between tokens that would otherwise read as
// one.

typedef struct {
  PP *pp;
  Buf *out;
  bool markers;
  u32 inst;
  u32 line;
  bool line_start;
  bool resync; // print a marker before the next token
  u8 resync_flag;
  bool have_prev;
  u8 prev_kind; // the last token's kind
  u8 prev_last; // and its spelling's last byte, or 0 for an empty one
  // The instance and line the last token was in, so that the next, almost
  // always in the same line or one just after, needs no search
  u32 at_inst;
  u32 inst_lo, inst_hi; // the instance's locations
  const LexedFile *at_file;
  u32 at_index; // the line's index in its file's line_starts
  u32 line_lo, line_hi; // the line's locations
  i64 line_delta;        // what the #line in force there adds
} PPPrinter;

// The instance and presumed line of location at, for the printer
static void pp_print_where(PPPrinter *p, u32 at, u32 *inst, u32 *line) {
  PP *pp = p->pp;
  if (at < p->line_lo || at >= p->line_hi) {
    if (at < p->inst_lo || at >= p->inst_hi) {
      p->at_inst = pp_inst_of(pp, at);
      PPInst *in = pp_inst(pp, p->at_inst);
      p->at_file = pp_file(pp, in->file)->lexed;
      p->inst_lo = in->base;
      p->inst_hi = in->base + (u32)p->at_file->size + 1;
      p->at_index = 0;
    }
    const LexedFile *f = p->at_file;
    u32 offset = at - p->inst_lo;
    u32 i = p->at_index;
    if (f->line_starts[i] <= offset) {
      // Forward a few lines, the usual case, else search
      u32 steps = 0;
      while (i + 1 < f->line_count && f->line_starts[i + 1] <= offset &&
             steps < 8) {
        i++;
        steps++;
      }
      if (i + 1 < f->line_count && f->line_starts[i + 1] <= offset) {
        u32 lo = i, hi = f->line_count;
        while (hi - lo > 1) {
          u32 mid = (lo + hi) / 2;
          if (f->line_starts[mid] <= offset) {
            lo = mid;
          } else {
            hi = mid;
          }
        }
        i = lo;
      }
    } else {
      u32 lo = 0, hi = i;
      while (hi - lo > 1) {
        u32 mid = (lo + hi) / 2;
        if (f->line_starts[mid] <= offset) {
          lo = mid;
        } else {
          hi = mid;
        }
      }
      i = lo;
    }
    p->at_index = i;
    p->line_lo = p->inst_lo + f->line_starts[i];
    p->line_hi = i + 1 < f->line_count ? p->inst_lo + f->line_starts[i + 1]
                                       : p->inst_hi;
    // A #line takes effect from the line after it, so one line has one
    // numbering, though the preprocessor may have read further #lines since
    const PPLineMark *mk = pp_mark_at(pp, pp_inst(pp, p->at_inst), at);
    p->line_delta = mk != NULL ? mk->line_delta : 0;
  }
  *inst = p->at_inst;
  *line = (u32)((i64)p->at_index + 1 + p->line_delta);
}

// A line marker for instance inst, as #line presents it at loc
static void pp_print_marker(PPPrinter *p, u32 inst, u32 loc, u32 line,
                            u8 flag) {
  if (!p->line_start) {
    BufAppend(p->out, "\n", 1);
  }
  if (p->markers) {
    PPInst *in = pp_inst(p->pp, inst);
    const PPLineMark *mk = pp_mark_at(p->pp, in, loc);
    const char *path = mk != NULL && mk->presumed != 0
                           ? (const char *)pp_spell_at(p->pp, mk->presumed)
                           : pp_file(p->pp, in->file)->path;
    bool system = mk != NULL ? mk->system : in->system;
    char text[PP_PATH_MAX + 64];
    int n = snprintf(text, sizeof(text), "# %u \"%s\"%s%s\n", line, path,
                     flag == 1 ? " 1" : flag == 2 ? " 2" : "",
                     system ? " 3" : "");
    BufAppend(p->out, text, (u64)n);
  }
  p->inst = inst;
  p->line = line;
  p->line_start = true;
  p->have_prev = false;
}

// Whether a token of kind ak whose spelling ends in x, and one of kind bk
// whose spelling starts with y, printed with nothing between them would lex
// differently
static bool pp_avoid_concat(u8 ak, u8 x, u8 bk, u8 y) {
  if (x == 0) {
    return false;
  }
  bool aw = ak == TOK_IDENT || ak == TOK_NUMBER;
  bool bw = bk == TOK_IDENT || bk == TOK_NUMBER;
  if (aw && (bw || y == '\'' || y == '"')) {
    return true;
  }
  if (ak == TOK_NUMBER && (y == '.' || y == '+' || y == '-')) {
    return true;
  }
  if (x == '.' && bk == TOK_NUMBER) {
    return true;
  }
  if (ak < TOK_LBRACKET && ak != TOK_OTHER) {
    return false;
  }
  return x < 128 && y < 128 && ((pp_joins[x][y >> 6] >> (y & 63)) & 1) != 0;
}

// Copies n bytes with fixed-size moves the compiler inlines, since a call
// to memcpy for each token's few bytes was a tenth of -E's time
static inline void pp_copy_short(u8 *d, const u8 *s, u32 n) {
  if (n > 16) {
    memcpy(d, s, n);
  } else if (n >= 8) {
    memcpy(d, s, 8);
    memcpy(d + n - 8, s + n - 8, 8);
  } else if (n >= 4) {
    memcpy(d, s, 4);
    memcpy(d + n - 4, s + n - 4, 4);
  } else if (n >= 2) {
    memcpy(d, s, 2);
    memcpy(d + n - 2, s + n - 2, 2);
  } else if (n == 1) {
    d[0] = s[0];
  }
}

static void pp_print(PPPrinter *p, const PPToken *t) {
  PP *pp = p->pp;
  switch (t->kind) {
  case PP_TOK_ENTER: {
    bool main = pp_inst(pp, t->payload)->parent_loc == LEX_NONE;
    pp_print_marker(p, t->payload, pp_inst(pp, t->payload)->base, 1,
                    main ? 0 : 1);
    return;
  }
  case PP_TOK_LEAVE:
    if (t->loc == LEX_NONE) {
      p->resync = true;
      p->resync_flag = 0;
    } else {
      // At the line after the #include, or for aux 1 at loc's line
      const char *path;
      u32 line;
      pp_presumed(pp, t->loc, &path, &line);
      pp_print_marker(p, t->payload, t->loc, line + (t->aux == 1 ? 0 : 1),
                      2);
    }
    return;
  case PP_TOK_EOL:
    BufAppend(p->out, "\n", 1);
    p->line++;
    p->line_start = true;
    p->have_prev = false;
    return;
  default:
    break;
  }
  // A macro's tokens go on the line of the outermost macro name
  u32 at = t->expansion != 0
               ? PP_AT(pp->expansions, PPExpansion, t->expansion).top_loc
               : t->loc;
  if (at != LEX_NONE) {
    u32 inst, line;
    pp_print_where(p, at, &inst, &line);
    if (inst != p->inst || p->resync) {
      pp_print_marker(p, inst, at, line, p->resync ? p->resync_flag : 0);
      p->resync = false;
    } else if (line > p->line) {
      if (line - p->line <= PP_GAP_LINES) {
        for (u32 i = p->line; i < line; i++) {
          BufAppend(p->out, "\n", 1);
        }
        p->line = line;
        p->line_start = true;
        p->have_prev = false;
      } else {
        pp_print_marker(p, inst, at, line, 0);
      }
    }
  }
  if ((t->flags & PP_PRAGMA) && !p->line_start) {
    BufAppend(p->out, "\n", 1);
    p->line++;
    p->line_start = true;
    p->have_prev = false;
  }
  u32 len;
  const u8 *sp = pp_spelling(pp, t, &len);
  u32 space = !p->line_start && p->have_prev &&
              ((t->flags & (PP_SPACE | PP_BOL)) ||
               (len > 0 &&
                pp_avoid_concat(p->prev_kind, p->prev_last, t->kind, sp[0])));
  u8 *dst = BufExtend(p->out, space + len);
  if (space) {
    dst[0] = ' ';
  }
  pp_copy_short(dst + space, sp, len);
  p->line_start = false;
  p->prev_kind = t->kind;
  p->prev_last = len > 0 ? sp[len - 1] : 0;
  p->have_prev = true;
}

// -dM: every macro defined at the end, as #define lines
static void pp_print_macros(PP *pp, Buf *out) {
  for (u32 m = 1; m < PP_COUNT(pp->macros, PPMacro); m++) {
    PPMacro *mac = pp_macro(pp, m);
    if (mac->kind >= PP_MACRO_BUILTIN || pp_macro_of(pp, mac->name) != m) {
      continue;
    }
    BufAppend(out, "#define ", 8);
    const u8 *nm = ident_name(pp->idents, mac->name);
    BufAppend(out, nm, StrLen(nm));
    if (mac->kind == PP_MACRO_FUNCTION) {
      BufAppend(out, "(", 1);
      for (u32 i = 0; i < mac->param_count; i++) {
        u32 id = PP_AT(pp->param_ids, u32, mac->params + i);
        if (i > 0) {
          BufAppend(out, ",", 1);
        }
        bool last = i + 1 == mac->param_count;
        if (last && (mac->flags & PP_MACRO_VARIADIC) && id == ID___VA_ARGS__) {
          BufAppend(out, "...", 3);
        } else {
          const u8 *pn = ident_name(pp->idents, id);
          BufAppend(out, pn, StrLen(pn));
          if (last && (mac->flags & PP_MACRO_VARIADIC)) {
            BufAppend(out, "...", 3);
          }
        }
      }
      BufAppend(out, ")", 1);
    }
    // A space, even before an empty body, then the body with its
    // whitespace as written, as Clang prints it
    BufAppend(out, " ", 1);
    for (u32 i = 0; i < mac->body_count; i++) {
      PPToken *b = &PP_AT(pp->bodies, PPToken, mac->body + i);
      if (i > 0 && (b->flags & PP_SPACE)) {
        BufAppend(out, " ", 1);
      }
      if (b->kind == PP_TOK_PARAM || b->kind == PP_TOK_STRINGIFY) {
        if (b->kind == PP_TOK_STRINGIFY) {
          BufAppend(out, b->flags & PP_HASH_SPACE ? "# " : "#", 
                    b->flags & PP_HASH_SPACE ? 2 : 1);
        }
        const u8 *pn =
            ident_name(pp->idents, PP_AT(pp->param_ids, u32, mac->params + b->aux));
        BufAppend(out, pn, StrLen(pn));
      } else if (b->kind == PP_TOK_VA_OPT || b->kind == PP_TOK_VA_OPT_STRINGIFY) {
        if (b->kind == PP_TOK_VA_OPT_STRINGIFY) {
          BufAppend(out, "#", 1);
        }
        BufAppend(out, "__VA_OPT__(", 11);
      } else if (b->kind == PP_TOK_VA_END) {
        BufAppend(out, ")", 1);
      } else {
        u32 len;
        const u8 *sp = pp_spelling(pp, b, &len);
        BufAppend(out, sp, len);
      }
      if (b->flags & PP_PASTE_LEFT) {
        if (b->flags & PP_PASTE_SPACE) {
          BufAppend(out, " ", 1);
        }
        BufAppend(out, "##", 2);
      }
    }
    BufAppend(out, "\n", 1);
  }
}
