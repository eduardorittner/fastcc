/*
 * lex.c turns source text into preprocessing tokens, translation phases 1 to
 * 3, and turns literal tokens into values, phases 5 to 7. It reads a file
 * once, front to back, through a file stream's window, and writes the tokens
 * of the whole file as parallel arrays. Text the preprocessor makes, such as
 * the result of ## or the string of a _Pragma, is lexed the same way from
 * memory.
 *
 * Tokens
 *
 * A token is three entries at one index: a kind byte with two flag bits
 * folded in, the file offset of its first byte, and a payload. The payload of
 * an identifier is its id in the identifier table; that of a number, string,
 * character constant, header name or other token is the offset of its
 * spelling in the file's literal bytes, where a u32 length precedes each
 * spelling. Punctuators need no payload, except that 1 marks a digraph
 * spelling, which stringizing must reproduce.
 *
 * Spellings are copied out as the file is lexed, since the window moves on.
 * A spelling is what phases 1 and 2 leave: trigraphs replaced and line
 * splices removed. An identifier's spelling is its name in the table, except
 * for one written with universal character names: its name holds them as
 * UTF-8, so that \u00e9 and é name one identifier, and the file keeps its
 * spelling as written on the side, for # to reproduce. lex_spelling gives the
 * spelling of any token.
 *
 * Speed
 *
 * The main loop has two paths. The block path, after simdjson's two stages,
 * classifies the 64 bytes at the current position at once into bitmasks:
 * identifier bytes, whitespace, line feeds, and bytes it leaves to the other
 * path. A whitespace run, with the line starts inside it, and the length of
 * an identifier then come from counting zero bits, with no test per byte, and
 * single-byte punctuators come from a table. Everything else takes the
 * byte-wise path, which dispatches on the byte's class: numbers, literals,
 * comments, longer punctuators and identifiers with bytes past ASCII. Its
 * comment, literal and identifier scans still go 16 bytes at a time, and they
 * advance by a constant while a block holds nothing, so one block's load
 * never waits on the last one's result.
 *
 * The zero padding after the window lets every scan read past the data
 * without a bounds check: a zero byte stops the scans, and only then is the
 * position compared with the end. Near the end of a window that has more file
 * after it, the block path stands aside and the byte-wise path refills the
 * window before any token that might continue past it.
 *
 * Line splices and trigraphs take a slow path. When a token meets a backslash
 * or, in a window that contains "??", a question mark that may start a
 * trigraph, the rest of its logical line is copied with phases 1 and 2
 * applied, and the token is lexed again from the copy. Whether a window
 * contains "??" is checked once per window, so files without trigraphs, which
 * is nearly all of them, never test for one.
 *
 * Dialects
 *
 * A few constructs lex differently between C versions: `//` comments, digraphs,
 * trigraphs, universal character names, p+ in pp-numbers, u and U and u8
 * prefixes, digit separators and `::`; and which characters past ASCII an
 * identifier may hold differs, which changes the diagnostics. The lexer
 * follows the dialect's features and records in the file's uses mask which of
 * these constructs the file contains, whether or not the dialect has them.
 * Two dialects whose features agree on every bit in a file's uses mask give
 * that file identical results, so one lexed file can serve both.
 *
 * Everything else that depends on the dialect is left to later steps, which
 * see what the lexer saw: whether an identifier is a keyword (see Keywords),
 * and whether a literal uses something the dialect lacks, such as 0b101 before
 * C23, which the literal functions report as uses bits.
 *
 * Header names
 *
 * `<stdio.h>` is one token only after `#include`, `#include_next`, `#import`,
 * `#embed` or `__has_include(`, and the lexer tracks just enough state to know
 * that. Everything else about directives is the preprocessor's.
 *
 * Errors
 *
 * The lexer reports nothing itself: it records each problem it finds, with
 * the offset it applies to, in the file's diagnostics, and later steps decide
 * what to report. Text inside a skipped `#if` group need not form valid
 * tokens, and only the preprocessor knows which groups are skipped. A quote
 * with no closing quote on its line becomes an other token running to the line
 * end, as in GCC and Clang, and is recorded as unterminated.
 */

// --------------------------------------
// Dialects

typedef enum {
  STD_C89,
  STD_C94,
  STD_C99,
  STD_C11,
  STD_C17,
  STD_C23,
} StdVersion;

typedef struct {
  StdVersion version;
  bool gnu;
} Dialect;

// Constructs whose tokens depend on the dialect, as bits of a features mask
// (what a dialect has) and of a file's uses mask (what a file contains)
enum {
  LEX_LINE_COMMENTS = 1 << 0,    // `//` comments
  LEX_DIGRAPHS = 1 << 1,         // <: :> <% %> %: %:%:
  LEX_TRIGRAPHS = 1 << 2,        // ??= ??( ??/ and the rest
  LEX_UCNS = 1 << 3,             // \u and \U in identifiers
  LEX_HEX_FLOAT_SIGNS = 1 << 4,  // p+ and p- inside any pp-number, not just 0x
  LEX_UTF_PREFIXES = 1 << 5,     // u"" U"" u8"" u'' U''
  LEX_U8_CHARS = 1 << 6,         // u8''
  LEX_DIGIT_SEPARATORS = 1 << 7, // 1'000'000
  LEX_SCOPE = 1 << 8,            // ::
  LEX_XID = 1 << 9, // identifiers past ASCII: Unicode XID, not C11's list
};

// The features each dialect has, following Clang
u32 lex_features(Dialect d) {
  u32 f = 0;
  bool c99 = d.version >= STD_C99 || d.gnu;
  if (c99) {
    f |= LEX_LINE_COMMENTS | LEX_UCNS;
  }
  if (d.version >= STD_C99) {
    f |= LEX_HEX_FLOAT_SIGNS;
  }
  if (d.version >= STD_C94 || d.gnu) {
    f |= LEX_DIGRAPHS;
  }
  if (!d.gnu && d.version < STD_C23) {
    f |= LEX_TRIGRAPHS;
  }
  if (d.version >= STD_C11) {
    f |= LEX_UTF_PREFIXES;
  }
  if (d.version >= STD_C23) {
    f |= LEX_U8_CHARS | LEX_DIGIT_SEPARATORS;
  }
  // :: is C23's, and GNU modes lex it everywhere for [[gnu::attr]]. Clang
  // lexes it in strict modes too; fastcc keeps two colons there.
  if (d.version >= STD_C23 || d.gnu) {
    f |= LEX_SCOPE;
  }
  // C23 takes identifier characters from Unicode's XID_Start and
  // XID_Continue; C99 to C17 from C11's Annex D, which fastcc also uses for
  // C99, whose own list was longer, and for C89, which had none
  if (d.version >= STD_C23) {
    f |= LEX_XID;
  }
  return f;
}

// Parses the value of -std=. Returns false if it names no C dialect.
bool lex_parse_std(const char *value, Dialect *out) {
  static const struct {
    const char *name;
    StdVersion version;
    bool gnu;
  } names[] = {
      {"c89", STD_C89, false},          {"c90", STD_C89, false},
      {"iso9899:1990", STD_C89, false}, {"iso9899:199409", STD_C94, false},
      {"c99", STD_C99, false},          {"c9x", STD_C99, false},
      {"iso9899:1999", STD_C99, false}, {"c11", STD_C11, false},
      {"c1x", STD_C11, false},          {"iso9899:2011", STD_C11, false},
      {"c17", STD_C17, false},          {"c18", STD_C17, false},
      {"iso9899:2017", STD_C17, false}, {"iso9899:2018", STD_C17, false},
      {"c23", STD_C23, false},          {"c2x", STD_C23, false},
      {"iso9899:2024", STD_C23, false}, {"gnu89", STD_C89, true},
      {"gnu90", STD_C89, true},         {"gnu99", STD_C99, true},
      {"gnu9x", STD_C99, true},         {"gnu11", STD_C11, true},
      {"gnu1x", STD_C11, true},         {"gnu17", STD_C17, true},
      {"gnu18", STD_C17, true},         {"gnu23", STD_C23, true},
      {"gnu2x", STD_C23, true},
  };
  for (u32 i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    // TODO: don't use strcmp here
    if (strcmp(value, names[i].name) == 0) {
      *out = (Dialect){.version = names[i].version, .gnu = names[i].gnu};
      return true;
    }
  }
  return false;
}

// --------------------------------------
// Token kinds

#define LEX_PUNCTUATORS(X)                                                     \
  X(TOK_LBRACKET, "[")                                                         \
  X(TOK_RBRACKET, "]")                                                         \
  X(TOK_LPAREN, "(")                                                           \
  X(TOK_RPAREN, ")")                                                           \
  X(TOK_LBRACE, "{")                                                           \
  X(TOK_RBRACE, "}")                                                           \
  X(TOK_DOT, ".")                                                              \
  X(TOK_ARROW, "->")                                                           \
  X(TOK_INC, "++")                                                             \
  X(TOK_DEC, "--")                                                             \
  X(TOK_AMP, "&")                                                              \
  X(TOK_STAR, "*")                                                             \
  X(TOK_PLUS, "+")                                                             \
  X(TOK_MINUS, "-")                                                            \
  X(TOK_TILDE, "~")                                                            \
  X(TOK_BANG, "!")                                                             \
  X(TOK_SLASH, "/")                                                            \
  X(TOK_PERCENT, "%")                                                          \
  X(TOK_SHL, "<<")                                                             \
  X(TOK_SHR, ">>")                                                             \
  X(TOK_LT, "<")                                                               \
  X(TOK_GT, ">")                                                               \
  X(TOK_LE, "<=")                                                              \
  X(TOK_GE, ">=")                                                              \
  X(TOK_EQ, "==")                                                              \
  X(TOK_NE, "!=")                                                              \
  X(TOK_CARET, "^")                                                            \
  X(TOK_PIPE, "|")                                                             \
  X(TOK_ANDAND, "&&")                                                          \
  X(TOK_OROR, "||")                                                            \
  X(TOK_QUESTION, "?")                                                         \
  X(TOK_COLON, ":")                                                            \
  X(TOK_SCOPE, "::")                                                           \
  X(TOK_SEMI, ";")                                                             \
  X(TOK_ELLIPSIS, "...")                                                       \
  X(TOK_ASSIGN, "=")                                                           \
  X(TOK_MUL_ASSIGN, "*=")                                                      \
  X(TOK_DIV_ASSIGN, "/=")                                                      \
  X(TOK_MOD_ASSIGN, "%=")                                                      \
  X(TOK_ADD_ASSIGN, "+=")                                                      \
  X(TOK_SUB_ASSIGN, "-=")                                                      \
  X(TOK_SHL_ASSIGN, "<<=")                                                     \
  X(TOK_SHR_ASSIGN, ">>=")                                                     \
  X(TOK_AND_ASSIGN, "&=")                                                      \
  X(TOK_XOR_ASSIGN, "^=")                                                      \
  X(TOK_OR_ASSIGN, "|=")                                                       \
  X(TOK_COMMA, ",")                                                            \
  X(TOK_HASH, "#")                                                             \
  X(TOK_HASHHASH, "##")

#define LEX_ENUM(name, spelling) name,
#define LEX_SPELLING(name, spelling) spelling,

typedef enum {
  TOK_EOF,
  TOK_IDENT,
  TOK_NUMBER,
  TOK_CHAR,
  TOK_STRING,
  TOK_HEADER_NAME,
  TOK_OTHER,
  LEX_PUNCTUATORS(LEX_ENUM) TOK_KIND_COUNT,
} TokKind;

_Static_assert(TOK_KIND_COUNT <= 64, "token kinds must fit in 6 bits");

#define TOK_KIND_MASK 0x3F
#define TOK_SPACE 0x40 // whitespace or a comment comes before it on its line
#define TOK_BOL 0x80   // first token of a logical line

static const char *const TOK_SPELLINGS[TOK_KIND_COUNT] = {
    "", "", "", "", "", "", "", LEX_PUNCTUATORS(LEX_SPELLING)};

static const char *lex_digraph_spelling(u8 kind) {
  switch (kind) {
  case TOK_LBRACKET:
    return "<:";
  case TOK_RBRACKET:
    return ":>";
  case TOK_LBRACE:
    return "<%";
  case TOK_RBRACE:
    return "%>";
  case TOK_HASH:
    return "%:";
  case TOK_HASHHASH:
    return "%:%:";
  default:
    return TOK_SPELLINGS[kind];
  }
}

static const char *lex_kind_name(u8 kind) {
  static const char *const names[] = {"eof",    "identifier",  "number", "char",
                                      "string", "header-name", "other"};
  return kind < TOK_LBRACKET ? names[kind] : "punct";
}

// --------------------------------------
// Identifiers
//
// The table interns every identifier spelling to a dense id. Keywords and the
// names the lexer itself looks for are interned first, in the order below, so
// a keyword test is one comparison against ID_KEYWORD_END.
//
// The table is open addressing with linear probing. A slot holds the
// spelling's 32-bit hash, its id and length, and its first 8 bytes, so most
// lookups, of names of 8 bytes or fewer, end at the slot, without loading the
// spelling: each load that depends on another costs a trip to the cache. The
// table doubles at half full, which keeps its memory in proportion to the
// identifiers it holds; the old slot array stays behind in the arena until
// the next reset.
//
// The table is single-threaded and lives for one request. VISION.md's shared,
// lock-free table that lives as long as the server comes with the server
// caches.

#define LEX_PREDEFINED(X)                                                      \
  X(ID_AUTO, "auto")                                                           \
  X(ID_BREAK, "break")                                                         \
  X(ID_CASE, "case")                                                           \
  X(ID_CHAR, "char")                                                           \
  X(ID_CONST, "const")                                                         \
  X(ID_CONTINUE, "continue")                                                   \
  X(ID_DEFAULT, "default")                                                     \
  X(ID_DO, "do")                                                               \
  X(ID_DOUBLE, "double")                                                       \
  X(ID_ELSE, "else")                                                           \
  X(ID_ENUM, "enum")                                                           \
  X(ID_EXTERN, "extern")                                                       \
  X(ID_FLOAT, "float")                                                         \
  X(ID_FOR, "for")                                                             \
  X(ID_GOTO, "goto")                                                           \
  X(ID_IF, "if")                                                               \
  X(ID_INLINE, "inline")                                                       \
  X(ID_INT, "int")                                                             \
  X(ID_LONG, "long")                                                           \
  X(ID_REGISTER, "register")                                                   \
  X(ID_RESTRICT, "restrict")                                                   \
  X(ID_RETURN, "return")                                                       \
  X(ID_SHORT, "short")                                                         \
  X(ID_SIGNED, "signed")                                                       \
  X(ID_SIZEOF, "sizeof")                                                       \
  X(ID_STATIC, "static")                                                       \
  X(ID_STRUCT, "struct")                                                       \
  X(ID_SWITCH, "switch")                                                       \
  X(ID_TYPEDEF, "typedef")                                                     \
  X(ID_UNION, "union")                                                         \
  X(ID_UNSIGNED, "unsigned")                                                   \
  X(ID_VOID, "void")                                                           \
  X(ID_VOLATILE, "volatile")                                                   \
  X(ID_WHILE, "while")                                                         \
  X(ID__ALIGNAS, "_Alignas")                                                   \
  X(ID__ALIGNOF, "_Alignof")                                                   \
  X(ID__ATOMIC, "_Atomic")                                                     \
  X(ID__BITINT, "_BitInt")                                                     \
  X(ID__BOOL, "_Bool")                                                         \
  X(ID__COMPLEX, "_Complex")                                                   \
  X(ID__DECIMAL128, "_Decimal128")                                             \
  X(ID__DECIMAL32, "_Decimal32")                                               \
  X(ID__DECIMAL64, "_Decimal64")                                               \
  X(ID__GENERIC, "_Generic")                                                   \
  X(ID__IMAGINARY, "_Imaginary")                                               \
  X(ID__NORETURN, "_Noreturn")                                                 \
  X(ID__STATIC_ASSERT, "_Static_assert")                                       \
  X(ID__THREAD_LOCAL, "_Thread_local")                                         \
  X(ID_ALIGNAS, "alignas")                                                     \
  X(ID_ALIGNOF, "alignof")                                                     \
  X(ID_BOOL, "bool")                                                           \
  X(ID_CONSTEXPR, "constexpr")                                                 \
  X(ID_FALSE, "false")                                                         \
  X(ID_NULLPTR, "nullptr")                                                     \
  X(ID_STATIC_ASSERT, "static_assert")                                         \
  X(ID_THREAD_LOCAL, "thread_local")                                           \
  X(ID_TRUE, "true")                                                           \
  X(ID_TYPEOF, "typeof")                                                       \
  X(ID_TYPEOF_UNQUAL, "typeof_unqual")                                         \
  X(ID_ASM, "asm")                                                             \
  X(ID___ASM, "__asm")                                                         \
  X(ID___ASM__, "__asm__")                                                     \
  X(ID___ATTRIBUTE, "__attribute")                                             \
  X(ID___ATTRIBUTE__, "__attribute__")                                         \
  X(ID___AUTO_TYPE, "__auto_type")                                             \
  X(ID___ALIGNOF, "__alignof")                                                 \
  X(ID___ALIGNOF__, "__alignof__")                                             \
  X(ID___BUILTIN_CHOOSE_EXPR, "__builtin_choose_expr")                         \
  X(ID___BUILTIN_OFFSETOF, "__builtin_offsetof")                               \
  X(ID___BUILTIN_TYPES_COMPATIBLE_P, "__builtin_types_compatible_p")           \
  X(ID___BUILTIN_VA_ARG, "__builtin_va_arg")                                   \
  X(ID___CONST, "__const")                                                     \
  X(ID___CONST__, "__const__")                                                 \
  X(ID___EXTENSION__, "__extension__")                                         \
  X(ID___IMAG__, "__imag__")                                                   \
  X(ID___INLINE, "__inline")                                                   \
  X(ID___INLINE__, "__inline__")                                               \
  X(ID___INT128, "__int128")                                                   \
  X(ID___LABEL__, "__label__")                                                 \
  X(ID___REAL__, "__real__")                                                   \
  X(ID___RESTRICT, "__restrict")                                               \
  X(ID___RESTRICT__, "__restrict__")                                           \
  X(ID___SIGNED, "__signed")                                                   \
  X(ID___SIGNED__, "__signed__")                                               \
  X(ID___THREAD, "__thread")                                                   \
  X(ID___TYPEOF, "__typeof")                                                   \
  X(ID___TYPEOF__, "__typeof__")                                               \
  X(ID___VOLATILE, "__volatile")                                               \
  X(ID___VOLATILE__, "__volatile__")                                           \
  X(ID__FLOAT16, "_Float16")                                                   \
  X(ID___FP16, "__fp16")                                                       \
  X(ID___BF16, "__bf16")                                                       \
  X(ID__NONNULL, "_Nonnull")                                                   \
  X(ID__NULLABLE, "_Nullable")                                                 \
  X(ID__NULLABLE_RESULT, "_Nullable_result")                                   \
  X(ID__NULL_UNSPECIFIED, "_Null_unspecified")                                 \
  X(ID___PRIVATE_EXTERN__, "__private_extern__")                               \
  X(ID___FUNC__, "__func__")                                                   \
  X(ID___FUNCTION__, "__FUNCTION__")                                           \
  X(ID___PRETTY_FUNCTION__, "__PRETTY_FUNCTION__")                             \
  X(ID___BUILTIN_CONVERTVECTOR, "__builtin_convertvector")                     \
  X(ID___BUILTIN_BIT_CAST, "__builtin_bit_cast")                               \
  X(ID___BUILTIN_AVAILABLE, "__builtin_available")                             \
  X(ID___TYPEOF_UNQUAL, "__typeof_unqual")                                     \
  X(ID___TYPEOF_UNQUAL__, "__typeof_unqual__")                                 \
  X(ID___COMPLEX, "__complex")                                                 \
  X(ID___COMPLEX__, "__complex__")                                             \
  X(ID___REAL, "__real")                                                       \
  X(ID___IMAG, "__imag")                                                       \
  X(ID_INCLUDE, "include")                                                     \
  X(ID_INCLUDE_NEXT, "include_next")                                           \
  X(ID_IMPORT, "import")                                                       \
  X(ID_EMBED, "embed")                                                         \
  X(ID___HAS_INCLUDE, "__has_include")                                         \
  X(ID___HAS_INCLUDE_NEXT, "__has_include_next")                               \
  X(ID___HAS_EMBED, "__has_embed")                                             \
  X(ID_DEFINE, "define")                                                       \
  X(ID_UNDEF, "undef")                                                         \
  X(ID_IFDEF, "ifdef")                                                         \
  X(ID_IFNDEF, "ifndef")                                                       \
  X(ID_ELIF, "elif")                                                           \
  X(ID_ELIFDEF, "elifdef")                                                     \
  X(ID_ELIFNDEF, "elifndef")                                                   \
  X(ID_ENDIF, "endif")                                                         \
  X(ID_LINE, "line")                                                           \
  X(ID_ERROR, "error")                                                         \
  X(ID_WARNING, "warning")                                                     \
  X(ID_PRAGMA, "pragma")                                                       \
  X(ID_IDENT, "ident")                                                         \
  X(ID_SCCS, "sccs")                                                           \
  X(ID_DEFINED, "defined")                                                     \
  X(ID___VA_ARGS__, "__VA_ARGS__")                                             \
  X(ID___VA_OPT__, "__VA_OPT__")                                               \
  X(ID__PRAGMA, "_Pragma")                                                     \
  X(ID___FILE__, "__FILE__")                                                   \
  X(ID___LINE__, "__LINE__")                                                   \
  X(ID___COUNTER__, "__COUNTER__")                                             \
  X(ID___INCLUDE_LEVEL__, "__INCLUDE_LEVEL__")                                 \
  X(ID___BASE_FILE__, "__BASE_FILE__")                                         \
  X(ID___FILE_NAME__, "__FILE_NAME__")                                         \
  X(ID___DATE__, "__DATE__")                                                   \
  X(ID___TIME__, "__TIME__")                                                   \
  X(ID___TIMESTAMP__, "__TIMESTAMP__")                                         \
  X(ID___HAS_ATTRIBUTE, "__has_attribute")                                     \
  X(ID___HAS_C_ATTRIBUTE, "__has_c_attribute")                                 \
  X(ID___HAS_CPP_ATTRIBUTE, "__has_cpp_attribute")                             \
  X(ID___HAS_DECLSPEC_ATTRIBUTE, "__has_declspec_attribute")                   \
  X(ID___HAS_BUILTIN, "__has_builtin")                                         \
  X(ID___HAS_FEATURE, "__has_feature")                                         \
  X(ID___HAS_EXTENSION, "__has_extension")                                     \
  X(ID___HAS_WARNING, "__has_warning")                                         \
  X(ID___IS_IDENTIFIER, "__is_identifier")                                     \
  X(ID___BUILDING_MODULE, "__building_module")                                 \
  X(ID___IS_TARGET_ARCH, "__is_target_arch")                                   \
  X(ID___IS_TARGET_VENDOR, "__is_target_vendor")                               \
  X(ID___IS_TARGET_OS, "__is_target_os")                                       \
  X(ID___IS_TARGET_ENVIRONMENT, "__is_target_environment")                     \
  X(ID___IS_TARGET_VARIANT_OS, "__is_target_variant_os")                       \
  X(ID___IS_TARGET_VARIANT_ENVIRONMENT, "__is_target_variant_environment")     \
  X(ID_ONCE, "once")                                                           \
  X(ID_PUSH_MACRO, "push_macro")                                               \
  X(ID_POP_MACRO, "pop_macro")                                                 \
  X(ID_GCC, "GCC")                                                             \
  X(ID_SYSTEM_HEADER, "system_header")                                         \
  X(ID_POISON, "poison")                                                       \
  X(ID_LIMIT, "limit")                                                         \
  X(ID_PREFIX, "prefix")                                                       \
  X(ID_SUFFIX, "suffix")                                                       \
  X(ID_IF_EMPTY, "if_empty")                                                   \
  X(ID___LIMIT__, "__limit__")                                                 \
  X(ID___PREFIX__, "__prefix__")                                               \
  X(ID___SUFFIX__, "__suffix__")                                               \
  X(ID___IF_EMPTY__, "__if_empty__")                                           \
  X(ID___BUILTIN_VA_LIST, "__builtin_va_list")                                 \
  X(ID___BUILTIN_MS_VA_LIST, "__builtin_ms_va_list")                           \
  X(ID___INT128_T, "__int128_t")                                               \
  X(ID___UINT128_T, "__uint128_t")

typedef enum {
  LEX_PREDEFINED(LEX_ENUM) ID_PREDEFINED_COUNT,
  ID_KEYWORD_END = ID_INCLUDE, // ids below this are keywords in some dialect
} IdentId;

static const char *const IDENT_PREDEFINED_NAMES[] = {
    LEX_PREDEFINED(LEX_SPELLING)};

// --------------------------------------
// Keywords
//
// Which identifiers are keywords depends on the dialect, but lexing and
// preprocessing treat every identifier alike: until preprocessing is done, a
// keyword is a name like any other, which #define may define and #ifdef may
// test. The step that hands tokens to the parser looks each identifier below
// ID_KEYWORD_END up in its dialect's table, which is one load, and gets the
// canonical keyword: one id per meaning, so that __inline__ and inline are
// both ID_INLINE, and _Bool and C23's bool are both ID__BOOL.
//
// Following GCC and Clang, C89's keywords, the reserved _Keyword spellings and
// the __gnu__ spellings are keywords in every dialect, those of later versions
// marked as extensions by the parser where the dialect lacks them. inline,
// restrict, C23's new spellings, and the GNU asm and typeof depend on the
// dialect.

#define KW_NONE 0xFF

_Static_assert(ID_KEYWORD_END < KW_NONE, "keyword ids fit in a byte");

typedef struct {
  u8 of[ID_KEYWORD_END]; // the canonical keyword of each id, or KW_NONE
} KeywordTable;

static void lex_keyword_alias(KeywordTable *t, u32 id, u32 canonical) {
  if (t->of[id] != KW_NONE) {
    t->of[id] = (u8)canonical;
  }
}

void lex_keywords(Dialect d, KeywordTable *t) {
  bool c99 = d.version >= STD_C99;
  bool c23 = d.version >= STD_C23;
  for (u32 id = 0; id < ID_KEYWORD_END; id++) {
    t->of[id] = (u8)id;
  }
  if (!c99 && !d.gnu) {
    t->of[ID_INLINE] = KW_NONE; // gnu89 has it, with its own semantics
  }
  if (!c99) {
    t->of[ID_RESTRICT] = KW_NONE;
  }
  if (!c23) {
    static const u8 c23_only[] = {
        ID_ALIGNAS,       ID_ALIGNOF,      ID_BOOL, ID_CONSTEXPR,
        ID_FALSE,         ID_NULLPTR,      ID_STATIC_ASSERT,
        ID_THREAD_LOCAL,  ID_TRUE,         ID_TYPEOF_UNQUAL};
    for (u32 i = 0; i < sizeof(c23_only); i++) {
      t->of[c23_only[i]] = KW_NONE;
    }
    if (!d.gnu) {
      t->of[ID_TYPEOF] = KW_NONE;
    }
  }
  if (!d.gnu) {
    t->of[ID_ASM] = KW_NONE;
  }
  lex_keyword_alias(t, ID_ALIGNAS, ID__ALIGNAS);
  lex_keyword_alias(t, ID_ALIGNOF, ID__ALIGNOF);
  lex_keyword_alias(t, ID_BOOL, ID__BOOL);
  lex_keyword_alias(t, ID_STATIC_ASSERT, ID__STATIC_ASSERT);
  lex_keyword_alias(t, ID_THREAD_LOCAL, ID__THREAD_LOCAL);
  lex_keyword_alias(t, ID___ASM, ID_ASM);
  lex_keyword_alias(t, ID___ASM__, ID_ASM);
  lex_keyword_alias(t, ID___ATTRIBUTE, ID___ATTRIBUTE__);
  lex_keyword_alias(t, ID___ALIGNOF, ID___ALIGNOF__);
  lex_keyword_alias(t, ID___CONST, ID_CONST);
  lex_keyword_alias(t, ID___CONST__, ID_CONST);
  lex_keyword_alias(t, ID___INLINE, ID_INLINE);
  lex_keyword_alias(t, ID___INLINE__, ID_INLINE);
  lex_keyword_alias(t, ID___RESTRICT, ID_RESTRICT);
  lex_keyword_alias(t, ID___RESTRICT__, ID_RESTRICT);
  lex_keyword_alias(t, ID___SIGNED, ID_SIGNED);
  lex_keyword_alias(t, ID___SIGNED__, ID_SIGNED);
  lex_keyword_alias(t, ID___TYPEOF, ID_TYPEOF);
  lex_keyword_alias(t, ID___TYPEOF__, ID_TYPEOF);
  lex_keyword_alias(t, ID___VOLATILE, ID_VOLATILE);
  lex_keyword_alias(t, ID___VOLATILE__, ID_VOLATILE);
  lex_keyword_alias(t, ID___TYPEOF_UNQUAL, ID_TYPEOF_UNQUAL);
  lex_keyword_alias(t, ID___TYPEOF_UNQUAL__, ID_TYPEOF_UNQUAL);
  lex_keyword_alias(t, ID___COMPLEX, ID__COMPLEX);
  lex_keyword_alias(t, ID___COMPLEX__, ID__COMPLEX);
  lex_keyword_alias(t, ID___REAL, ID___REAL__);
  lex_keyword_alias(t, ID___IMAG, ID___IMAG__);
}

// Identifier table
//
// One table serves every thread for as long as the server lives, so an
// identifier gets one id however many files, requests and threads see it.
// It is insert-only, with capacity fixed at IDENT_MAX ids, which makes
// lock-free insertion simple. It is a hash trie: a root of IDENT_ROOT
// entries, picked by the top bits of a 64-bit hash, each the first node of a
// 4-way trie that takes the next 2 bits at each level. Memory grows with the
// identifiers held, not with the capacity: a flat array sized for 16 million
// would put each new identifier on a page of its own.
//
// Nodes live in names, next to their spellings, and refer to each other by
// offset in names, 0 meaning none:
//   u32 child[4], u32 id, u32 length, the bytes, 8 zero bytes
// The length and bytes make the internal string that entries[id] points to;
// the zero bytes let 8-byte compares read past its end. Each thread claims
// IDENT_CHUNK bytes of names at a time and fills them alone.
//
// To add a spelling, a thread takes the next id, writes the node, and links
// it with one compare-and-swap of the empty child it found. If another
// thread linked a node there first, the search goes on from that node; if
// that node has the same spelling, the thread's node and id stay unused.
// Races happen only among threads adding the same new spelling at once, so
// few ids are lost.
//
// Ids depend on the order in which threads ran, so no id reaches the output.
//
// Every thread looks spellings up in its own IdentCache first: a small table
// from spelling to id, private and growable, which holds the identifiers that
// thread has seen. The lexer's hot path stays in it, and only its misses go
// to the shared trie.

#define IDENT_MAX ((u32)1 << 24) // VISION.md's limit: 16 million per server
#define IDENT_ROOT_BITS 16
#define IDENT_NAME_RESERVE ((u64)1 << 32) // offsets are u32
#define IDENT_CHUNK ((u64)1 << 16)
#define IDENT_CACHE_FIRST 4096
#define IDENT_FRONT 4096 // entries of the front table, 64 KiB
#define IDENT_CACHE_RESERVE ((u64)1 << 31)

#define IDENT_LEN_SHIFT 24
#define IDENT_LEN_MAX 255 // longer names keep 255 in their slot

typedef struct {
  u32 child[4];
  u32 id;
  u32 len; // the spelling's bytes follow
} IdentNode;

typedef struct {
  u32 *root;    // offset in names of each root's first node, or 0
  u32 *entries; // offset in names of each id's spelling
  u8 *names;
  u64 names_used; // bytes claimed by threads, atomically
  u32 count;      // ids taken, atomically
} IdentTable;

typedef struct {
  u64 prefix; // the first 8 bytes, zero past the end of a shorter name
  u32 hash;
  u32 len_id; // length << 24 | (id + 1), or 0 when empty
} IdentSlot;

typedef struct {
  IdentTable *table;
  Arena *slot_arena;
  // A direct-mapped copy of recently used slots, small enough to stay in the
  // CPU's cache. The slots grow with every name the thread has seen, past
  // what the cache holds, while most lookups are for a few hot names.
  IdentSlot *front;
  IdentSlot *slots;
  u64 slot_cap;
  u32 count;
  u8 *chunk; // the unused part of this thread's claimed names
  u8 *chunk_end;
} IdentCache;

// The first 8 bytes of a name, zero past its end. Reads 8 bytes, which
// callers keep readable.
static inline u64 ident_prefix(const u8 *s, u32 len) {
  u64 w = load_u64_le(s);
  return len >= 8 ? w : w & ((1ull << (len * 8)) - 1);
}

// Hashes len bytes at s, reading up to 7 bytes past them, which callers keep
// readable: the window's padding or a padded copy
static inline u32 ident_hash(const u8 *s, u32 len) {
  u64 h = 0x9E3779B97F4A7C15ull ^ len;
  while (len >= 8) {
    h = (h ^ load_u64_le(s)) * 0xBF58476D1CE4E5B9ull;
    h ^= h >> 29;
    s += 8;
    len -= 8;
  }
  if (len > 0) {
    u64 w = load_u64_le(s) & ((1ull << (len * 8)) - 1);
    h = (h ^ w) * 0xBF58476D1CE4E5B9ull;
    h ^= h >> 29;
  }
  h *= 0x94D049BB133111EBull;
  return (u32)(h ^ (h >> 32));
}

// Compares len bytes 8 at a time. Both sides keep 7 readable bytes past their
// end: the source in its padding, a name in the 8 zero bytes after it.
static inline bool ident_equal(const u8 *a, const u8 *b, u32 len) {
  while (len >= 8) {
    if (load_u64_le(a) != load_u64_le(b)) {
      return false;
    }
    a += 8;
    b += 8;
    len -= 8;
  }
  if (len == 0) {
    return true;
  }
  u64 mask = (1ull << (len * 8)) - 1;
  return ((load_u64_le(a) ^ load_u64_le(b)) & mask) == 0;
}

// The spelling of id, as an internal string. id must have come from this
// table, through a slot or a token.
static inline const u8 *ident_name(const IdentTable *t, u32 id) {
  return t->names + t->entries[id];
}

// Ids taken so far, a few of them unused
static u32 ident_count(const IdentTable *t) {
  u32 n = ATOMIC_LOAD_RELAXED(&t->count);
  return n < IDENT_MAX ? n : IDENT_MAX;
}

// Claims n bytes of names for the calling thread, committed
static u8 *ident_claim(IdentTable *t, u64 n) {
  u64 at = ATOMIC_FETCH_ADD(&t->names_used, n);
  if (at + n > IDENT_NAME_RESERVE || !platform_commit(t->names + at, n)) {
    // TODO: restart the server with empty caches, as VISION.md requires
    exit(2);
  }
  return t->names + at;
}

// Takes an id and writes a node for s[0..len) in the cache's chunk. Returns
// the node's offset in names.
static u32 ident_node_new(IdentCache *c, const u8 *s, u32 len) {
  IdentTable *t = c->table;
  u64 need = (sizeof(IdentNode) + (u64)len + 8 + 3) & ~(u64)3;
  u8 *dst;
  if (need > IDENT_CHUNK / 4) {
    // A long name gets space of its own; the chunk stays for later names
    dst = ident_claim(t, (need + IDENT_CHUNK - 1) & ~(IDENT_CHUNK - 1));
  } else {
    if ((u64)(c->chunk_end - c->chunk) < need) {
      c->chunk = ident_claim(t, IDENT_CHUNK);
      c->chunk_end = c->chunk + IDENT_CHUNK;
    }
    dst = c->chunk;
    c->chunk += need;
  }
  u32 id = ATOMIC_FETCH_ADD(&t->count, 1);
  if (id >= IDENT_MAX) {
    // TODO: restart the server with empty caches, as VISION.md requires
    exit(2);
  }
  // The children and the bytes past the name are still zero, as committed
  IdentNode *n = (IdentNode *)(void *)dst;
  n->id = id;
  n->len = len;
  memcpy(dst + sizeof(IdentNode), s, len);
  u32 offset = (u32)(dst - t->names);
  t->entries[id] = offset + (u32)offsetof(IdentNode, len) + 4;
  return offset;
}

// A 64-bit hash for the trie, which takes up to 64 bits: ident_hash's 32
// would run out a few levels down in a full table. Reads up to 7 bytes past
// s[len), as ident_hash does.
static inline u64 ident_hash64(const u8 *s, u32 len) {
  u64 h = 0x243F6A8885A308D3ull ^ len;
  while (len >= 8) {
    h = (h ^ load_u64_le(s)) * 0xD6E8FEB86659FD93ull;
    h ^= h >> 32;
    s += 8;
    len -= 8;
  }
  if (len > 0) {
    u64 w = load_u64_le(s) & ((1ull << (len * 8)) - 1);
    h = (h ^ w) * 0xD6E8FEB86659FD93ull;
    h ^= h >> 32;
  }
  h *= 0x9E3779B97F4A7C15ull;
  return h ^ (h >> 29);
}

// Returns the shared id of s[0..len), adding it if new
static u32 ident_intern_shared(IdentCache *c, const u8 *s, u32 len) {
  IdentTable *t = c->table;
  u64 h = ident_hash64(s, len);
  u32 *link = &t->root[h >> (64 - IDENT_ROOT_BITS)];
  h <<= IDENT_ROOT_BITS;
  u32 mine = 0; // the node this thread wrote, if it wrote one
  for (;;) {
    u32 at = ATOMIC_LOAD_ACQUIRE(link);
    if (at == 0) {
      if (mine == 0) {
        mine = ident_node_new(c, s, len);
      }
      if (ATOMIC_CAS(link, &at, mine)) {
        return ((IdentNode *)(void *)(t->names + mine))->id;
      }
      // Another thread linked a node first; at is that node
    }
    IdentNode *n = (IdentNode *)(void *)(t->names + at);
    if (n->len == len && memcmp(n + 1, s, len) == 0) {
      return n->id;
    }
    // Once the hash's bits run out, the trie goes on through child 0
    link = &n->child[h >> 62];
    h <<= 2;
  }
}

static void ident_cache_grow(IdentCache *c) {
  u64 cap = c->slot_cap * 2;
  IdentSlot *slots = ArenaPush(c->slot_arena, cap * sizeof(IdentSlot), 64);
  memset(slots, 0, cap * sizeof(IdentSlot));
  for (u64 i = 0; i < c->slot_cap; i++) {
    IdentSlot slot = c->slots[i];
    if (slot.len_id != 0) {
      u64 j = slot.hash & (cap - 1);
      while (slots[j].len_id != 0) {
        j = (j + 1) & (cap - 1);
      }
      slots[j] = slot;
    }
  }
  c->slots = slots;
  c->slot_cap = cap;
}

static u32 ident_cache_miss(IdentCache *c, const u8 *s, u32 len, u32 hash,
                            u64 prefix, u64 i);
static u32 ident_intern_slots(IdentCache *c, const u8 *s, u32 len,
                              u32 hash, u64 prefix, u32 slot_len);

// Returns the id of the spelling s[0..len), adding it if new. hash is
// ident_hash(s, len).
static inline u32 ident_intern(IdentCache *c, const u8 *s, u32 len, u32 hash) {
  u64 prefix = ident_prefix(s, len);
  u32 slot_len = (len < IDENT_LEN_MAX ? len : IDENT_LEN_MAX) << IDENT_LEN_SHIFT;
  IdentSlot *front = &c->front[hash & (IDENT_FRONT - 1)];
  if (front->hash == hash && front->prefix == prefix &&
      (front->len_id & ~0u << IDENT_LEN_SHIFT) == slot_len) {
    u32 id = (front->len_id & ((1u << IDENT_LEN_SHIFT) - 1)) - 1;
    if (len <= 8) {
      return id;
    }
    const u8 *name = ident_name(c->table, id);
    if (StrLen(name) == len && ident_equal(name + 8, s + 8, len - 8)) {
      return id;
    }
  }
  u32 id = ident_intern_slots(c, s, len, hash, prefix, slot_len);
  *front = (IdentSlot){.prefix = prefix, .hash = hash, .len_id = slot_len | (id + 1)};
  return id;
}

// ident_intern past the front table
static u32 ident_intern_slots(IdentCache *c, const u8 *s, u32 len,
                              u32 hash, u64 prefix, u32 slot_len) {
  u64 mask = c->slot_cap - 1;
  u64 i = hash & mask;
  for (;;) {
    IdentSlot *slot = &c->slots[i];
    if (slot->len_id == 0) {
      break;
    }
    if (slot->hash == hash && slot->prefix == prefix &&
        (slot->len_id & ~0u << IDENT_LEN_SHIFT) == slot_len) {
      u32 id = (slot->len_id & ((1u << IDENT_LEN_SHIFT) - 1)) - 1;
      if (len <= 8) {
        return id;
      }
      const u8 *name = ident_name(c->table, id);
      if (StrLen(name) == len && ident_equal(name + 8, s + 8, len - 8)) {
        return id;
      }
    }
    i = (i + 1) & mask;
  }
  return ident_cache_miss(c, s, len, hash, prefix, i);
}

// Finds a spelling in the shared table and keeps it at empty slot i
static u32 ident_cache_miss(IdentCache *c, const u8 *s, u32 len, u32 hash,
                            u64 prefix, u64 i) {
  (void)hash;
  u32 id = ident_intern_shared(c, s, len);
  u32 slot_len = (len < IDENT_LEN_MAX ? len : IDENT_LEN_MAX) << IDENT_LEN_SHIFT;
  c->slots[i] = (IdentSlot){
      .prefix = prefix, .hash = hash, .len_id = slot_len | (id + 1)};
  c->count++;
  if ((u64)c->count * 2 > c->slot_cap) {
    ident_cache_grow(c);
  }
  return id;
}

void ident_cache_init(IdentCache *c, IdentTable *t) {
  memset(c, 0, sizeof(*c));
  c->table = t;
  c->slot_arena = ArenaNew(IDENT_CACHE_RESERVE);
  c->front = ArenaPush(c->slot_arena, IDENT_FRONT * sizeof(IdentSlot), 64);
  memset(c->front, 0, IDENT_FRONT * sizeof(IdentSlot));
  c->slot_cap = IDENT_CACHE_FIRST;
  c->slots = ArenaPush(c->slot_arena, c->slot_cap * sizeof(IdentSlot), 64);
  memset(c->slots, 0, c->slot_cap * sizeof(IdentSlot));
}

void ident_cache_release(IdentCache *c) {
  // The chunk's unused bytes stay claimed: the table never gives space back
  ArenaRelease(c->slot_arena);
}

// Makes an empty table holding the predefined identifiers, which take the
// lowest ids in order. Returns false if the address space cannot be reserved.
// Runs before any other thread uses the table.
bool ident_table_init(IdentTable *t) {
  memset(t, 0, sizeof(*t));
  u64 root_bytes = ((u64)1 << IDENT_ROOT_BITS) * sizeof(u32);
  u64 entry_bytes = (u64)IDENT_MAX * sizeof(u32);
  t->root = platform_reserve(root_bytes);
  t->entries = platform_reserve(entry_bytes);
  t->names = platform_reserve(IDENT_NAME_RESERVE);
  // Committed pages take memory only once touched; entries fill in order
  if (t->root == NULL || t->entries == NULL || t->names == NULL ||
      !platform_commit(t->root, root_bytes) ||
      !platform_commit(t->entries, entry_bytes)) {
    return false;
  }
  t->names_used = IDENT_CHUNK; // so that no node is at offset 0
  IdentCache c;
  ident_cache_init(&c, t);
  for (u32 i = 0; i < ID_PREDEFINED_COUNT; i++) {
    u8 padded[64] = {0};
    u32 len = (u32)strlen(IDENT_PREDEFINED_NAMES[i]);
    memcpy(padded, IDENT_PREDEFINED_NAMES[i], len);
    u32 id = ident_intern(&c, padded, len, ident_hash(padded, len));
    if (id != i) {
      return false; // a name listed twice
    }
  }
  ident_cache_release(&c);
  return true;
}

// --------------------------------------
// Diagnostics
//
// What the lexer found wrong, for later steps to report or not: a problem in
// a skipped #if group is no problem, and only the preprocessor knows which
// groups are skipped. Each holds the offset it applies to, which for a
// problem inside a token is the token's offset.

// What each code means:
// - unterminated-comment: a /* with no */ before the end of the file
// - unterminated-char, unterminated-string: a quote with no closing quote on
//   its line, whose token is an other token running to the line end
// - stray-byte: a byte that starts no token, such as @ or a lone backslash
// - null-bytes: zero bytes between tokens, read as whitespace
// - invalid-utf8, ident-char, ident-start: an identifier that is not valid
//   UTF-8, or holds a character the dialect does not allow in identifiers,
//   or starts with one it allows only after the start
// - no-newline: a file whose last line has no line end
#define LEX_DIAGS(X)                                                           \
  X(LEX_DIAG_UNTERMINATED_COMMENT, "unterminated-comment") /* at its start */ \
  X(LEX_DIAG_UNTERMINATED_CHAR, "unterminated-char")                           \
  X(LEX_DIAG_UNTERMINATED_STRING, "unterminated-string")                       \
  X(LEX_DIAG_STRAY, "stray-byte")                    /* arg: the byte */       \
  X(LEX_DIAG_NULL, "null-bytes")                     /* arg: how many */       \
  X(LEX_DIAG_INVALID_UTF8, "invalid-utf8")           /* arg: the bad byte */   \
  X(LEX_DIAG_IDENT_CHAR, "ident-char")               /* arg: the code point */ \
  X(LEX_DIAG_IDENT_START, "ident-start")             /* arg: the code point */ \
  X(LEX_DIAG_NO_NEWLINE, "no-newline")               /* at the file's end */

typedef enum { LEX_DIAGS(LEX_ENUM) LEX_DIAG_COUNT } LexDiagCode;

#define LEX_NONE UINT32_MAX

static const char *const LEX_DIAG_NAMES[] = {LEX_DIAGS(LEX_SPELLING)};

typedef struct {
  u32 offset;
  u32 code;
  u32 arg;
} LexDiag;

// An identifier's spelling as written, where it differs from its name
typedef struct {
  u32 token;
  u32 literal; // offset of the spelling in the literal bytes
} LexSpelled;

// --------------------------------------
// Lexer state
//
// A Lexer belongs to one worker. Its buffers hold the file being lexed and are
// reset for each file; lex_file copies the finished arrays out, at their
// exact sizes, into the arena whose lifetime suits the caller.

#define LEX_TOKEN_RESERVE ((u64)1 << 32) // per array; bounds tokens per file
#define LEX_BYTES_RESERVE ((u64)1 << 32)

// The main loop's first look at a byte
enum {
  LEX_CLASS_PUNCT, // a punctuator, quote or other byte: lex_token
  LEX_CLASS_IDENT, // starts an identifier
  LEX_CLASS_DIGIT, // starts a number
  LEX_CLASS_SPACE, // horizontal whitespace
  LEX_CLASS_LF,    // a line feed
  LEX_CLASS_SKIP,  // may start a comment, splice or trigraph, or is \r or 0
};

// Block classes, as bits of the block table (see scan_classify64)
enum {
  LEX_BLOCK_IDENT = 1 << 0, // identifier and pp-number bytes
  LEX_BLOCK_SPACE = 1 << 1, // whitespace, line feeds included
  LEX_BLOCK_LF = 1 << 2,    // line feeds
  LEX_BLOCK_HARD = 1 << 3,  // bytes only the byte-wise path handles
};

// The classes of block comment bytes, for lex_block_comment's block path:
// a \r is both a line feed and hard, which tells it from either
enum {
  LEX_COMMENT_STAR = 1 << 0,
  LEX_COMMENT_SLASH = 1 << 1,
  LEX_COMMENT_LF = 1 << 2,
  LEX_COMMENT_HARD = 1 << 3, // NUL, \, and with trigraphs ?: go byte-wise
  LEX_COMMENT_CR = LEX_COMMENT_LF | LEX_COMMENT_HARD,
};

typedef struct {
  u32 features;
  IdentCache *idents; // the calling thread's, over the shared table
  u8 class_of[256];
  u8 single[256]; // the kind of a punctuator no longer one starts, else 0
  ScanTable block;
  ScanTable comment[2]; // [qq]: block comment bytes, see LEX_COMMENT_STAR

  ScanClass hspace;          // horizontal whitespace
  ScanClass block_comment;   // * and line ends
  ScanClass header;          // > and line ends
  ScanClass qmark;           // ?
  ScanClass line_comment[2]; // [qq]: line ends and \, plus ? with qq
  ScanClass quoted[2][2];    // [char][qq]: the quote, \ and line ends

  Buf kinds;
  Buf offsets;
  Buf payloads;
  u32 tok_count;
  u32 tok_cap;
  Buf lits;    // spellings: a u32 length, then the bytes
  Buf lines;   // u32 offset of each line's first byte
  Buf diags;   // LexDiag
  Buf spelled; // LexSpelled, in token order
  u32 uses;
  u32 tok_offset; // offset of the token being lexed, for its diagnostics
  u32 pending_spelling; // an identifier's spelling as written, or LEX_NONE

  // Slow path scratch
  Buf clean;     // a logical line after phases 1 and 2
  Buf clean_map; // u32 window offset of each clean byte, and of its end
  Buf splices;   // u32 window offset just past each splice in the line
  Buf ucn;       // an identifier with universal character names as UTF-8
  Buf text;      // text lexed from memory, copied with padding
} Lexer;

// Where the lexer reads from: the file's window, or a cleaned copy of a line
typedef struct {
  const u8 *data;
  const u8 *end; // a zero byte sits here
  u64 base;      // file offset of data[0]
  bool more;     // the file has bytes past end
  bool raw;      // file bytes, which may hold splices and trigraphs
  bool qq;       // "??" occurs in the data, so trigraphs may too
} LexSrc;

typedef enum {
  LEX_DONE,
  LEX_MORE, // the window must be refilled first
  LEX_SLOW, // the token holds a splice or trigraph
} LexStatus;

typedef struct {
  u8 kind;
  u32 payload;
  const u8 *end;
} LexTok;

typedef struct {
  u32 token_count;
  u8 *kinds;
  u32 *offsets;
  u32 *payloads;
  u8 *literals;
  u64 literal_bytes;
  u32 line_count;
  u32 *line_starts;
  u64 size;
  u32 uses;
  u32 diag_count;
  LexDiag *diags;
  u32 spelled_count;
  LexSpelled *spelled;
} LexedFile;

typedef enum {
  LEX_FILE_OK,
  LEX_FILE_READ_ERROR,
  LEX_FILE_TOO_LARGE, // over 4 GiB, past what a 32-bit offset can hold
} LexFileResult;

static void lex_class(ScanClass *c, const char *bytes, u32 count) {
  bool ok = scan_class_init(c, (const u8 *)bytes, count);
  (void)ok;
}

void lex_init(Lexer *lx, IdentCache *idents) {
  memset(lx, 0, sizeof(*lx));
  lx->idents = idents;
  for (u32 c = 0; c < 256; c++) {
    u8 k = LEX_CLASS_PUNCT;
    if (c >= '0' && c <= '9') {
      k = LEX_CLASS_DIGIT;
    } else if (scan_is_ident((u8)c)) {
      k = LEX_CLASS_IDENT;
    } else if (c == ' ' || c == '\t' || c == '\f' || c == '\v') {
      k = LEX_CLASS_SPACE;
    } else if (c == '\n') {
      k = LEX_CLASS_LF;
    } else if (c == '/' || c == '\\' || c == '?' || c == '\r' || c == 0) {
      k = LEX_CLASS_SKIP;
    }
    lx->class_of[c] = k;
  }
  memset(lx->single, 0, sizeof(lx->single));
  lx->single['['] = TOK_LBRACKET;
  lx->single[']'] = TOK_RBRACKET;
  lx->single['('] = TOK_LPAREN;
  lx->single[')'] = TOK_RPAREN;
  lx->single['{'] = TOK_LBRACE;
  lx->single['}'] = TOK_RBRACE;
  lx->single[';'] = TOK_SEMI;
  lx->single[','] = TOK_COMMA;
  lx->single['~'] = TOK_TILDE;
  memset(&lx->block, 0, sizeof(lx->block));
  // Bytes past ASCII are identifier bytes, but an identifier holding one is
  // checked against the dialect's characters, on the byte-wise path
  lx->block.high = LEX_BLOCK_IDENT | LEX_BLOCK_HARD;
  for (u32 c = 0; c < 128; c++) {
    u8 k = 0;
    if (scan_is_ident((u8)c)) {
      k = LEX_BLOCK_IDENT;
    } else if (c == ' ' || c == '\t' || c == '\f' || c == '\v') {
      k = LEX_BLOCK_SPACE;
    } else if (c == '\n') {
      k = LEX_BLOCK_SPACE | LEX_BLOCK_LF;
    } else if (c == '"' || c == '\'' || c == '/' || c == '\\' || c == '?' ||
               c == '\r' || c == 0) {
      k = LEX_BLOCK_HARD;
    }
    lx->block.ascii[c] = k;
  }
  for (u32 qq = 0; qq < 2; qq++) {
    ScanTable *t = &lx->comment[qq];
    memset(t, 0, sizeof(*t));
    t->ascii['*'] = LEX_COMMENT_STAR;
    t->ascii['/'] = LEX_COMMENT_SLASH;
    t->ascii['\n'] = LEX_COMMENT_LF;
    t->ascii['\r'] = LEX_COMMENT_CR;
    t->ascii[0] = LEX_COMMENT_HARD;
    t->ascii['\\'] = LEX_COMMENT_HARD;
    if (qq) {
      t->ascii['?'] = LEX_COMMENT_HARD; // ??/ is a backslash
    }
  }
  lex_class(&lx->hspace, " \t\f\v", 4);
  lex_class(&lx->block_comment, "*\n\r\0", 4);
  lex_class(&lx->header, ">\n\r\0", 4);
  lex_class(&lx->qmark, "?\0", 2);
  lex_class(&lx->line_comment[0], "\n\r\\\0", 4);
  lex_class(&lx->line_comment[1], "\n\r\\\0?", 5);
  lex_class(&lx->quoted[0][0], "\"\\\n\r\0", 5);
  lex_class(&lx->quoted[0][1], "\"\\\n\r\0?", 6);
  lex_class(&lx->quoted[1][0], "'\\\n\r\0", 5);
  lex_class(&lx->quoted[1][1], "'\\\n\r\0?", 6);
  BufInit(&lx->kinds, LEX_TOKEN_RESERVE / 4);
  BufInit(&lx->offsets, LEX_TOKEN_RESERVE);
  BufInit(&lx->payloads, LEX_TOKEN_RESERVE);
  BufInit(&lx->lits, LEX_BYTES_RESERVE);
  BufInit(&lx->lines, LEX_BYTES_RESERVE);
  BufInit(&lx->clean, LEX_BYTES_RESERVE / 4);
  BufInit(&lx->clean_map, LEX_BYTES_RESERVE);
  BufInit(&lx->splices, LEX_BYTES_RESERVE / 16);
  BufInit(&lx->ucn, LEX_BYTES_RESERVE / 16);
  BufInit(&lx->text, LEX_BYTES_RESERVE);
  BufInit(&lx->diags, LEX_BYTES_RESERVE);
  BufInit(&lx->spelled, LEX_BYTES_RESERVE / 16);
}

void lex_set_features(Lexer *lx, u32 features) { lx->features = features; }

void lex_release(Lexer *lx) {
  BufRelease(&lx->kinds);
  BufRelease(&lx->offsets);
  BufRelease(&lx->payloads);
  BufRelease(&lx->lits);
  BufRelease(&lx->lines);
  BufRelease(&lx->clean);
  BufRelease(&lx->clean_map);
  BufRelease(&lx->splices);
  BufRelease(&lx->ucn);
  BufRelease(&lx->text);
  BufRelease(&lx->diags);
  BufRelease(&lx->spelled);
}

COLD static void lex_grow_tokens(Lexer *lx) {
  u64 add = lx->tok_cap > 0 ? lx->tok_cap : 16384;
  lx->kinds.len = lx->tok_cap;
  lx->offsets.len = (u64)lx->tok_cap * 4;
  lx->payloads.len = (u64)lx->tok_cap * 4;
  BufGrow(&lx->kinds, add);
  BufGrow(&lx->offsets, add * 4);
  BufGrow(&lx->payloads, add * 4);
  u64 cap = lx->kinds.cap;
  if (lx->offsets.cap / 4 < cap) {
    cap = lx->offsets.cap / 4;
  }
  if (lx->payloads.cap / 4 < cap) {
    cap = lx->payloads.cap / 4;
  }
  lx->tok_cap = (u32)cap;
}

static FORCE_INLINE void lex_emit(Lexer *lx, u8 kind, u32 offset, u32 payload) {
  if (lx->tok_count == lx->tok_cap) {
    lex_grow_tokens(lx);
  }
  u32 n = lx->tok_count++;
  lx->kinds.data[n] = kind;
  ((u32 *)(void *)lx->offsets.data)[n] = offset;
  ((u32 *)(void *)lx->payloads.data)[n] = payload;
}

// Stores a spelling and returns its offset in the literal bytes
static u32 lex_literal(Lexer *lx, const u8 *s, u64 len) {
  u8 *dst = BufExtend(&lx->lits, 4 + len);
  u32 n = (u32)len;
  memcpy(dst, &n, 4);
  memcpy(dst + 4, s, len);
  return (u32)(dst + 4 - lx->lits.data);
}

static void lex_diag(Lexer *lx, u32 code, u32 offset, u32 arg) {
  LexDiag d = {.offset = offset, .code = code, .arg = arg};
  BufAppend(&lx->diags, &d, sizeof(d));
}

// Records that a line starts at p
static inline void lex_newline(Lexer *lx, const LexSrc *src, const u8 *p) {
  u32 offset = (u32)(src->base + (u64)(p - src->data));
  BufAppend(&lx->lines, &offset, 4);
}

// --------------------------------------
// Phases 1 and 2: trigraphs and line splices

static u8 lex_trigraph(u8 c) {
  switch (c) {
  case '=':
    return '#';
  case '(':
    return '[';
  case '/':
    return '\\';
  case ')':
    return ']';
  case '\'':
    return '^';
  case '<':
    return '{';
  case '!':
    return '|';
  case '>':
    return '}';
  case '-':
    return '~';
  default:
    return 0;
  }
}

#define LEX_SPLICE_MORE UINT32_MAX

// Length of the line splice at p: a backslash, or ??/ where trigraphs are on,
// then optional horizontal whitespace, as GCC and Clang allow, then a line
// end. Returns 0 if there is none, or LEX_SPLICE_MORE if the window ends
// before that is known.
static u32 lex_splice_len(const Lexer *lx, const LexSrc *src, const u8 *p) {
  const u8 *q;
  if (p[0] == '\\') {
    q = p + 1;
  } else if (p[0] == '?' && p[1] == '?' && p[2] == '/' &&
             (lx->features & LEX_TRIGRAPHS)) {
    q = p + 3;
  } else {
    return 0;
  }
  while (*q == ' ' || *q == '\t' || *q == '\f' || *q == '\v') {
    q++;
  }
  if (*q == '\n') {
    return (u32)(q + 1 - p);
  }
  if (*q == '\r') {
    if (q[1] == '\n') {
      return (u32)(q + 2 - p);
    }
    if (q[1] == 0 && q + 1 == src->end && src->more) {
      return LEX_SPLICE_MORE;
    }
    return (u32)(q + 1 - p);
  }
  if (*q == 0 && q == src->end && src->more) {
    return LEX_SPLICE_MORE;
  }
  return 0;
}

// --------------------------------------
// Whitespace and comments

// Scans a // comment from its body at p to the line end, which it leaves for
// the caller. Returns NULL if the window ends first.
static const u8 *lex_line_comment(Lexer *lx, const LexSrc *src, const u8 *p) {
  const ScanClass *cls = &lx->line_comment[src->qq];
  for (;;) {
    p = scan_skip_to(p, cls);
    u8 c = *p;
    if (c == '\n' || c == '\r') {
      return p;
    }
    if (c == '\\' || c == '?') {
      // A splice continues the comment onto the next line
      u32 k = lex_splice_len(lx, src, p);
      if (k == LEX_SPLICE_MORE) {
        return NULL;
      }
      if (k > 0) {
        p += k;
        lex_newline(lx, src, p);
        continue;
      }
      if (c == '?' && p[1] == '?' && p[2] == '/') {
        lx->uses |= LEX_TRIGRAPHS;
      }
      p++;
      continue;
    }
    if (p < src->end) {
      p++; // a zero byte inside the comment
      continue;
    }
    return src->more ? NULL : p;
  }
}

// Scans a /* comment from its body at p past its closing */. Returns NULL if
// the window ends first. An unclosed comment runs to the end of the file and
// sets *open.
static const u8 *lex_block_comment(Lexer *lx, const LexSrc *src, const u8 *p,
                                   bool *open) {
  // The block path: 64 bytes at a time while 65 are readable, the end found
  // as a * whose next byte is /, and the line ends before it from the line
  // feed mask. A comment line that starts with ** costs nothing extra, as it
  // does on the byte-wise path below, which stops at every *. A block with a
  // lone \r, a NUL or a possible splice before the end goes byte-wise up to
  // that byte.
  const ScanTable *tab = &lx->comment[src->qq];
  const u8 *slow_until = p;
  for (;;) {
    if (p >= slow_until && src->end - p >= 65) {
      ScanMasks m;
      scan_classify64(p, tab, &m);
      u64 star = m.bits[0], slash = m.bits[1];
      u64 lf = m.bits[2] & ~m.bits[3], cr = m.bits[2] & m.bits[3];
      u64 next_lf = (lf >> 1) | ((u64)(p[64] == '\n') << 63);
      u64 next_slash = (slash >> 1) | ((u64)(p[64] == '/') << 63);
      // A \r before a \n is the \n's line end; another one is hard
      u64 hard = (m.bits[3] & ~m.bits[2]) | (cr & ~next_lf);
      u64 close = star & next_slash;
      u64 before = close != 0 ? (close & (0 - close)) - 1 : ~(u64)0;
      u64 stop = hard & before;
      if (stop == 0) {
        for (u64 l = lf & before; l != 0; l &= l - 1) {
          lex_newline(lx, src, p + bits_ctz64(l) + 1);
        }
        if (close != 0) {
          return p + bits_ctz64(close) + 2;
        }
        p += 64;
        continue;
      }
      slow_until = p + bits_ctz64(stop) + 1;
    }
    p = scan_skip_to(p, &lx->block_comment);
    u8 c = *p;
    if (c == '*') {
      // Splices may stand between * and /
      const u8 *q = p + 1;
      if (src->raw) {
        for (;;) {
          u32 k = lex_splice_len(lx, src, q);
          if (k == LEX_SPLICE_MORE) {
            return NULL;
          }
          if (k == 0) {
            break;
          }
          q += k;
        }
      }
      if (*q == '/') {
        for (const u8 *r = p + 1; r < q;) {
          r += lex_splice_len(lx, src, r);
          lex_newline(lx, src, r);
        }
        return q + 1;
      }
      if (*q == 0 && q == src->end && src->more) {
        return NULL;
      }
      p++;
      continue;
    }
    if (c == '\n') {
      p++;
      lex_newline(lx, src, p);
      continue;
    }
    if (c == '\r') {
      p++;
      if (*p == '\n') {
        p++;
      } else if (*p == 0 && p == src->end && src->more) {
        return NULL;
      }
      lex_newline(lx, src, p);
      continue;
    }
    if (p < src->end) {
      p++;
      continue;
    }
    if (src->more) {
      return NULL;
    }
    *open = true;
    return p;
  }
}

// Skips whitespace, comments and splices from p, and returns where the next
// token starts, or the end of the file. Sets *bol at each line end and *space
// at each blank. Returns NULL when the window must be refilled first: the
// caller refills keeping *keep and calls again from there.
static const u8 *lex_skip(Lexer *lx, const LexSrc *src, const u8 *p, bool *bol,
                          bool *space, const u8 **keep) {
  for (;;) {
    if (src->more && src->end - p < 16) {
      *keep = p;
      return NULL;
    }
    u8 c = *p;
    switch (c) {
    case ' ':
    case '\t':
    case '\f':
    case '\v':
      *space = true;
      p++;
      p = scan_skip_over(p, &lx->hspace);
      continue;
    case '\n':
      p++;
      lex_newline(lx, src, p);
      *bol = true;
      *space = false;
      continue;
    case '\r':
      p++;
      if (*p == '\n') {
        p++;
      }
      lex_newline(lx, src, p);
      *bol = true;
      *space = false;
      continue;
    case '/': {
      // The opener's two characters may have splices between them
      u32 mark = (u32)lx->lines.len;
      const u8 *r = p + 1;
      if (src->raw && (*r == '\\' || *r == '?')) {
        for (;;) {
          u32 k = lex_splice_len(lx, src, r);
          if (k == LEX_SPLICE_MORE) {
            *keep = p;
            return NULL;
          }
          if (k == 0) {
            break;
          }
          r += k;
          lex_newline(lx, src, r);
        }
      }
      const u8 *end = NULL;
      if (*r == '/') {
        lx->uses |= LEX_LINE_COMMENTS;
        if ((lx->features & LEX_LINE_COMMENTS) == 0) {
          lx->lines.len = mark;
          return p;
        }
        end = lex_line_comment(lx, src, r + 1);
      } else if (*r == '*') {
        bool open = false;
        end = lex_block_comment(lx, src, r + 1, &open);
        if (open && src->raw) {
          lex_diag(lx, LEX_DIAG_UNTERMINATED_COMMENT,
                   (u32)(src->base + (u64)(p - src->data)), 0);
        }
      } else {
        lx->lines.len = mark;
        return p;
      }
      if (end == NULL) {
        lx->lines.len = mark;
        *keep = p;
        return NULL;
      }
      p = end;
      *space = true;
      continue;
    }
    case '\\':
    case '?':
      if (c == '?' && p[1] == '?' && lex_trigraph(p[2])) {
        lx->uses |= LEX_TRIGRAPHS;
      }
      if (src->raw) {
        u32 k = lex_splice_len(lx, src, p);
        if (k > 0) {
          p += k;
          lex_newline(lx, src, p);
          continue;
        }
      }
      return p;
    case 0:
      if (p < src->end) {
        // A zero byte in the file counts as whitespace. A run of them is
        // one diagnostic.
        u32 at = (u32)(src->base + (u64)(p - src->data));
        LexDiag *last = (LexDiag *)(void *)(lx->diags.data + lx->diags.len) - 1;
        if (lx->diags.len == 0 || last->code != LEX_DIAG_NULL ||
            last->offset + last->arg != at) {
          lex_diag(lx, LEX_DIAG_NULL, at, 1);
        } else {
          last->arg++; // arg counts the run's bytes
        }
        p++;
        *space = true;
        continue;
      }
      return p;
    default:
      return p;
    }
  }
}

// --------------------------------------
// Tokens

static LexStatus lex_token(Lexer *lx, const LexSrc *src, const u8 *p,
                           bool header_ok, LexTok *t);

static u32 lex_hex_digit(u8 c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  c |= 0x20;
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  return 16;
}

// Reads the universal character name at p, \uXXXX or \UXXXXXXXX. Returns its
// length, or 0 if it is not one that may appear in an identifier.
static u32 lex_ucn(const u8 *p, u32 *code) {
  if (p[0] != '\\' || (p[1] != 'u' && p[1] != 'U')) {
    return 0;
  }
  u32 digits = p[1] == 'u' ? 4 : 8;
  u32 cp = 0;
  for (u32 i = 0; i < digits; i++) {
    u32 v = lex_hex_digit(p[2 + i]);
    if (v > 15) {
      return 0;
    }
    cp = cp * 16 + v;
  }
  if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF) ||
      (cp < 0xA0 && cp != '$' && cp != '@' && cp != '`')) {
    return 0;
  }
  *code = cp;
  return 2 + digits;
}

// --------------------------------------
// Identifier characters
//
// Which characters past ASCII an identifier may hold, and start with: C11's
// Annex D lists, or in C23 Unicode's XID_Start and XID_Continue, whose tables
// tools/unicode.c generates into unicode.c. Identifiers past ASCII are rare,
// so the checks run off the hot paths, only for an identifier with a byte past
// ASCII or a universal character name in it.

// C11's Annex D.1: the code points an identifier may hold
static const u32 LEX_C11_ALLOWED[][2] = {
    {0x00A8, 0x00A8},   {0x00AA, 0x00AA},   {0x00AD, 0x00AD},
    {0x00AF, 0x00AF},   {0x00B2, 0x00B5},   {0x00B7, 0x00BA},
    {0x00BC, 0x00BE},   {0x00C0, 0x00D6},   {0x00D8, 0x00F6},
    {0x00F8, 0x00FF},   {0x0100, 0x167F},   {0x1681, 0x180D},
    {0x180F, 0x1FFF},   {0x200B, 0x200D},   {0x202A, 0x202E},
    {0x203F, 0x2040},   {0x2054, 0x2054},   {0x2060, 0x206F},
    {0x2070, 0x218F},   {0x2460, 0x24FF},   {0x2776, 0x2793},
    {0x2C00, 0x2DFF},   {0x2E80, 0x2FFF},   {0x3004, 0x3007},
    {0x3021, 0x302F},   {0x3031, 0x303F},   {0x3040, 0xD7FF},
    {0xF900, 0xFD3D},   {0xFD40, 0xFDCF},   {0xFDF0, 0xFE44},
    {0xFE47, 0xFFFD},   {0x10000, 0x1FFFD}, {0x20000, 0x2FFFD},
    {0x30000, 0x3FFFD}, {0x40000, 0x4FFFD}, {0x50000, 0x5FFFD},
    {0x60000, 0x6FFFD}, {0x70000, 0x7FFFD}, {0x80000, 0x8FFFD},
    {0x90000, 0x9FFFD}, {0xA0000, 0xAFFFD}, {0xB0000, 0xBFFFD},
    {0xC0000, 0xCFFFD}, {0xD0000, 0xDFFFD}, {0xE0000, 0xEFFFD},
};

// C11's Annex D.2: of those, the ones an identifier may not start with
static const u32 LEX_C11_NOT_FIRST[][2] = {
    {0x0300, 0x036F}, {0x1DC0, 0x1DFF}, {0x20D0, 0x20FF}, {0xFE20, 0xFE2F}};

#define LEX_COUNT(a) ((u32)(sizeof(a) / sizeof((a)[0])))

static bool lex_in_ranges(const u32 (*r)[2], u32 n, u32 cp) {
  u32 lo = 0, hi = n;
  while (lo < hi) {
    u32 mid = (lo + hi) / 2;
    if (cp < r[mid][0]) {
      hi = mid;
    } else if (cp > r[mid][1]) {
      lo = mid + 1;
    } else {
      return true;
    }
  }
  return false;
}

// Whether an identifier may hold cp, a code point past ASCII, at its start
// if first, or after it
static bool lex_ident_char(u32 features, u32 cp, bool first) {
  if (features & LEX_XID) {
    return first ? lex_in_ranges(UNICODE_XID_START,
                                 LEX_COUNT(UNICODE_XID_START), cp)
                 : lex_in_ranges(UNICODE_XID_CONTINUE,
                                 LEX_COUNT(UNICODE_XID_CONTINUE), cp);
  }
  if (!lex_in_ranges(LEX_C11_ALLOWED, LEX_COUNT(LEX_C11_ALLOWED), cp)) {
    return false;
  }
  return !first ||
         !lex_in_ranges(LEX_C11_NOT_FIRST, LEX_COUNT(LEX_C11_NOT_FIRST), cp);
}

// Decodes the UTF-8 character at s, of at most n bytes. Returns its length,
// or 0 if the bytes are not valid UTF-8: a bad lead or continuation byte, a
// sequence cut short, an overlong form, a surrogate or past U+10FFFF.
static u32 lex_utf8_decode(const u8 *s, u64 n, u32 *cp) {
  u8 c = s[0];
  u32 len, v, min;
  if (c < 0x80) {
    *cp = c;
    return 1;
  }
  if (c >= 0xC2 && c <= 0xDF) {
    len = 2, v = c & 0x1F, min = 0x80;
  } else if (c >= 0xE0 && c <= 0xEF) {
    len = 3, v = c & 0x0F, min = 0x800;
  } else if (c >= 0xF0 && c <= 0xF4) {
    len = 4, v = c & 0x07, min = 0x10000;
  } else {
    return 0;
  }
  if (n < len) {
    return 0;
  }
  for (u32 i = 1; i < len; i++) {
    if ((s[i] & 0xC0) != 0x80) {
      return 0;
    }
    v = v << 6 | (s[i] & 0x3F);
  }
  if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
    return 0;
  }
  *cp = v;
  return len;
}

// Writes cp, at most U+10FFFF, as UTF-8 to out and returns its length
static u32 lex_utf8_encode(u32 cp, u8 *out) {
  if (cp < 0x80) {
    out[0] = (u8)cp;
    return 1;
  }
  if (cp < 0x800) {
    out[0] = (u8)(0xC0 | (cp >> 6));
    out[1] = (u8)(0x80 | (cp & 0x3F));
    return 2;
  }
  if (cp < 0x10000) {
    out[0] = (u8)(0xE0 | (cp >> 12));
    out[1] = (u8)(0x80 | ((cp >> 6) & 0x3F));
    out[2] = (u8)(0x80 | (cp & 0x3F));
    return 3;
  }
  out[0] = (u8)(0xF0 | (cp >> 18));
  out[1] = (u8)(0x80 | ((cp >> 12) & 0x3F));
  out[2] = (u8)(0x80 | ((cp >> 6) & 0x3F));
  out[3] = (u8)(0x80 | (cp & 0x3F));
  return 4;
}

// Whether any of len bytes at s is past ASCII. Reads up to 7 bytes past them,
// which callers keep readable.
static inline bool lex_has_high(const u8 *s, u32 len) {
  u64 acc = 0;
  u32 i = 0;
  for (; i + 8 <= len; i += 8) {
    acc |= load_u64_le(s + i);
  }
  if (i < len) {
    acc |= load_u64_le(s + i) & ((1ull << ((len - i) * 8)) - 1);
  }
  return (acc & 0x8080808080808080ull) != 0;
}

// Checks an identifier's name, as UTF-8, against the dialect's identifier
// characters, and records what is wrong at the current token
COLD static void lex_check_ident(Lexer *lx, const u8 *s, u32 len) {
  for (u32 i = 0; i < len;) {
    u8 c = s[i];
    if (c < 0x80) {
      if (!scan_is_ident(c)) {
        // Only a universal character name can put @ or ` in a name
        lex_diag(lx, LEX_DIAG_IDENT_CHAR, lx->tok_offset, c);
      }
      i++;
      continue;
    }
    lx->uses |= LEX_XID;
    u32 cp;
    u32 k = lex_utf8_decode(s + i, len - i, &cp);
    if (k == 0) {
      lex_diag(lx, LEX_DIAG_INVALID_UTF8, lx->tok_offset, c);
      return;
    }
    if (!lex_ident_char(lx->features, cp, false)) {
      lex_diag(lx, LEX_DIAG_IDENT_CHAR, lx->tok_offset, cp);
    } else if (i == 0 && !lex_ident_char(lx->features, cp, true)) {
      lex_diag(lx, LEX_DIAG_IDENT_START, lx->tok_offset, cp);
    }
    i += k;
  }
}

// Lexes an identifier that holds universal character names, from clean text,
// converting each to UTF-8 so that \u00e9 and é name one identifier, and
// keeps its spelling as written for lex_spelling. Returns the end, which is p
// if no identifier starts there.
static const u8 *lex_ucn_ident(Lexer *lx, const u8 *p, u32 *id) {
  Buf *b = &lx->ucn;
  BufReset(b);
  const u8 *q = p;
  bool any = false;
  for (;;) {
    if (scan_is_ident(*q) && !(q == p && *q >= '0' && *q <= '9')) {
      BufAppend(b, q, 1);
      q++;
      continue;
    }
    u32 cp;
    u32 n = lex_ucn(q, &cp);
    if (n == 0) {
      break;
    }
    lx->uses |= LEX_UCNS;
    any = true;
    u8 utf8[4];
    BufAppend(b, utf8, lex_utf8_encode(cp, utf8));
    q += n;
  }
  if (q == p) {
    return p;
  }
  u32 len = (u32)b->len;
  lex_check_ident(lx, b->data, len);
  memset(BufExtend(b, 8), 0, 8); // padding for ident_hash
  *id = ident_intern(lx->idents, b->data, len, ident_hash(b->data, len));
  if (any) {
    lx->pending_spelling = lex_literal(lx, p, (u64)(q - p));
  }
  return q;
}

// Lexes a string literal or character constant whose opening quote is at
// open; start is where its encoding prefix begins, or open. With no closing
// quote on the line, the token is an other token running to the line end, as
// in GCC and Clang.
static LexStatus lex_quoted(Lexer *lx, const LexSrc *src, const u8 *start,
                            const u8 *open, u8 quote, LexTok *t) {
  const ScanClass *cls = &lx->quoted[quote == '\''][src->qq];
  const u8 *q = open + 1;
  for (;;) {
    q = scan_skip_to(q, cls);
    u8 c = *q;
    if (c == quote) {
      q++;
      t->kind = quote == '"' ? TOK_STRING : TOK_CHAR;
      t->payload = lex_literal(lx, start, (u64)(q - start));
      t->end = q;
      return LEX_DONE;
    }
    if (c == '\\') {
      if (src->raw) {
        u32 k = lex_splice_len(lx, src, q);
        if (k == LEX_SPLICE_MORE) {
          return LEX_MORE;
        }
        if (k > 0) {
          return LEX_SLOW;
        }
      }
      if (q + 1 == src->end) {
        if (src->more) {
          return LEX_MORE;
        }
        q++;
        break;
      }
      if (q[1] == '\n' || q[1] == '\r') {
        break;
      }
      if (q[1] == '?' && src->qq) {
        q++; // the ? may start a trigraph, which the next round checks
        continue;
      }
      q += 2; // an escape: the next byte cannot end the literal
      continue;
    }
    if (c == '?') {
      if (q[1] == '?' && lex_trigraph(q[2])) {
        lx->uses |= LEX_TRIGRAPHS;
        if ((lx->features & LEX_TRIGRAPHS) && src->raw) {
          return LEX_SLOW;
        }
      }
      q++;
      continue;
    }
    if (c == 0 && q < src->end) {
      q++;
      continue;
    }
    if (c == 0 && src->more) {
      return LEX_MORE;
    }
    break; // a line end or the end of the file
  }

  t->kind = TOK_OTHER;
  t->payload = lex_literal(lx, start, (u64)(q - start));
  t->end = q;
  return LEX_DONE;
}

static LexStatus lex_ident(Lexer *lx, const LexSrc *src, const u8 *p,
                           LexTok *t) {
  const u8 *q = scan_skip_ident(p + 1);
  u8 e = *q;
  if (e == '\\') {
    if (src->raw) {
      return LEX_SLOW;
    }
    if (q[1] == 'u' || q[1] == 'U') {
      lx->uses |= LEX_UCNS;
      if (lx->features & LEX_UCNS) {
        u32 id;
        t->end = lex_ucn_ident(lx, p, &id);
        t->kind = TOK_IDENT;
        t->payload = id;
        return LEX_DONE;
      }
    }
  } else if (e == '?' && src->qq && q[1] == '?' && q[2] == '/' &&
             (lx->features & LEX_TRIGRAPHS)) {
    return LEX_SLOW;
  } else if (e == 0 && q == src->end && src->more) {
    return LEX_MORE;
  }

  u32 len = (u32)(q - p);

  // Encoding prefixes: L, and u, U and u8 where the dialect has them
  if ((e == '"' || e == '\'') && len <= 2) {
    bool prefix = false;
    u32 need = 0;
    if (len == 1 && p[0] == 'L') {
      prefix = true;
    } else if (len == 1 && (p[0] == 'u' || p[0] == 'U')) {
      prefix = true;
      need = LEX_UTF_PREFIXES;
    } else if (len == 2 && p[0] == 'u' && p[1] == '8') {
      prefix = true;
      need = e == '"' ? LEX_UTF_PREFIXES : LEX_U8_CHARS;
    }
    if (need != 0) {
      lx->uses |= need;
      prefix = (lx->features & need) != 0;
    }
    if (prefix) {
      return lex_quoted(lx, src, p, q, e, t);
    }
  }

  if (lex_has_high(p, len)) {
    lex_check_ident(lx, p, len);
  }
  t->kind = TOK_IDENT;
  t->payload = ident_intern(lx->idents, p, len, ident_hash(p, len));
  t->end = q;
  return LEX_DONE;
}

// A pp-number: a digit, or a dot and a digit, then identifier bytes, dots,
// e+ e- p+ p- and, in C23, digit separators
static LexStatus lex_number(Lexer *lx, const LexSrc *src, const u8 *p,
                            LexTok *t) {
  const u8 *q = p + 1;
  for (;;) {
    q = scan_skip_ident(q);
    u8 c = *q;
    if (c == '.') {
      q++;
      continue;
    }
    if (c == '+' || c == '-') {
      u8 e = q[-1] | 0x20;
      if (e == 'e') {
        q++;
        continue;
      }
      if (e == 'p') {
        // Before C99 only a number that starts with 0x takes the sign, as
        // in Clang
        if (p[0] == '0' && (p[1] | 0x20) == 'x') {
          q++;
          continue;
        }
        lx->uses |= LEX_HEX_FLOAT_SIGNS;
        if (lx->features & LEX_HEX_FLOAT_SIGNS) {
          q++;
          continue;
        }
      }
      break;
    }
    if (c == '\'') {
      if (q[1] == 0 && q + 1 == src->end && src->more) {
        return LEX_MORE;
      }
      if (scan_is_ident(q[1])) {
        lx->uses |= LEX_DIGIT_SEPARATORS;
        if (lx->features & LEX_DIGIT_SEPARATORS) {
          q += 2;
          continue;
        }
      }
      break;
    }
    if (c == '\\') {
      if (src->raw) {
        return LEX_SLOW;
      }
      u32 cp;
      u32 k = lex_ucn(q, &cp);
      if (k > 0 && (lx->features & LEX_UCNS)) {
        lx->uses |= LEX_UCNS;
        q += k;
        continue;
      }
      break;
    }
    if (c == '?' && src->qq && q[1] == '?' && q[2] == '/' &&
        (lx->features & LEX_TRIGRAPHS)) {
      return LEX_SLOW;
    }
    if (c == 0 && q == src->end && src->more) {
      return LEX_MORE;
    }
    break;
  }
  t->kind = TOK_NUMBER;
  t->payload = lex_literal(lx, p, (u64)(q - p));
  t->end = q;
  return LEX_DONE;
}

// Lexes one token at p, which is not whitespace. In the window, returns
// LEX_MORE if the token may run past the window's end, and LEX_SLOW if it
// holds a splice or trigraph; in clean text, it always finishes.
static LexStatus lex_token(Lexer *lx, const LexSrc *src, const u8 *p,
                           bool header_ok, LexTok *t) {
  if (src->more && src->end - p < 16) {
    return LEX_MORE;
  }
  u32 features = lx->features;
  u8 c = *p;
  if (c >= '0' && c <= '9') {
    return lex_number(lx, src, p, t);
  }
  if (scan_is_ident(c)) {
    return lex_ident(lx, src, p, t);
  }

  u8 kind;
  u32 len = 1;
  u32 payload = 0;
  bool extends = false; // a longer punctuator starts with this one

#define LEX_DIGRAPH(k, n)                                                      \
  do {                                                                         \
    lx->uses |= LEX_DIGRAPHS;                                                  \
    if (features & LEX_DIGRAPHS) {                                             \
      kind = (k);                                                              \
      len = (n);                                                               \
      payload = 1;                                                             \
    }                                                                          \
  } while (0)

  switch (c) {
  case '"':
  case '\'':
    return lex_quoted(lx, src, p, p, c, t);
  case '.':
    if (p[1] >= '0' && p[1] <= '9') {
      return lex_number(lx, src, p, t);
    }
    if (p[1] == '.' && p[2] == '.') {
      kind = TOK_ELLIPSIS;
      len = 3;
    } else {
      kind = TOK_DOT;
      extends = true;
    }
    break;
  case '[':
    kind = TOK_LBRACKET;
    break;
  case ']':
    kind = TOK_RBRACKET;
    break;
  case '(':
    kind = TOK_LPAREN;
    break;
  case ')':
    kind = TOK_RPAREN;
    break;
  case '{':
    kind = TOK_LBRACE;
    break;
  case '}':
    kind = TOK_RBRACE;
    break;
  case ';':
    kind = TOK_SEMI;
    break;
  case ',':
    kind = TOK_COMMA;
    break;
  case '~':
    kind = TOK_TILDE;
    break;
  case '?':
    if (p[1] == '?' && lex_trigraph(p[2])) {
      lx->uses |= LEX_TRIGRAPHS;
      if ((features & LEX_TRIGRAPHS) && src->raw) {
        return LEX_SLOW;
      }
    }
    kind = TOK_QUESTION;
    break;
  case '-':
    if (p[1] == '>') {
      kind = TOK_ARROW;
      len = 2;
    } else if (p[1] == '-') {
      kind = TOK_DEC;
      len = 2;
    } else if (p[1] == '=') {
      kind = TOK_SUB_ASSIGN;
      len = 2;
    } else {
      kind = TOK_MINUS;
      extends = true;
    }
    break;
  case '+':
    if (p[1] == '+') {
      kind = TOK_INC;
      len = 2;
    } else if (p[1] == '=') {
      kind = TOK_ADD_ASSIGN;
      len = 2;
    } else {
      kind = TOK_PLUS;
      extends = true;
    }
    break;
  case '&':
    if (p[1] == '&') {
      kind = TOK_ANDAND;
      len = 2;
    } else if (p[1] == '=') {
      kind = TOK_AND_ASSIGN;
      len = 2;
    } else {
      kind = TOK_AMP;
      extends = true;
    }
    break;
  case '*':
    if (p[1] == '=') {
      kind = TOK_MUL_ASSIGN;
      len = 2;
    } else {
      kind = TOK_STAR;
      extends = true;
    }
    break;
  case '/':
    if (p[1] == '=') {
      kind = TOK_DIV_ASSIGN;
      len = 2;
    } else {
      kind = TOK_SLASH;
      extends = true;
    }
    break;
  case '%':
    kind = TOK_PERCENT;
    extends = true;
    if (p[1] == '=') {
      kind = TOK_MOD_ASSIGN;
      len = 2;
      extends = false;
    } else if (p[1] == '>') {
      LEX_DIGRAPH(TOK_RBRACE, 2);
    } else if (p[1] == ':') {
      if (p[2] == '%' && p[3] == ':') {
        LEX_DIGRAPH(TOK_HASHHASH, 4);
      } else {
        LEX_DIGRAPH(TOK_HASH, 2);
      }
    }
    if (len > 1 && kind != TOK_HASH) {
      extends = false;
    }
    break;
  case '<':
    if (header_ok) {
      const u8 *q = p + 1;
      for (;;) {
        q = scan_skip_to(q, &lx->header);
        if (*q == '>') {
          t->kind = TOK_HEADER_NAME;
          t->payload = lex_literal(lx, p, (u64)(q + 1 - p));
          t->end = q + 1;
          return LEX_DONE;
        }
        if (*q == 0 && q < src->end) {
          q++;
          continue;
        }
        if (*q == 0 && src->more) {
          return LEX_MORE;
        }
        break; // no > on the line: an ordinary <
      }
    }
    kind = TOK_LT;
    extends = true;
    if (p[1] == '<') {
      if (p[2] == '=') {
        kind = TOK_SHL_ASSIGN;
        len = 3;
        extends = false;
      } else {
        kind = TOK_SHL;
        len = 2;
      }
    } else if (p[1] == '=') {
      kind = TOK_LE;
      len = 2;
      extends = false;
    } else if (p[1] == ':') {
      LEX_DIGRAPH(TOK_LBRACKET, 2);
      extends = kind == TOK_LT;
    } else if (p[1] == '%') {
      LEX_DIGRAPH(TOK_LBRACE, 2);
      extends = kind == TOK_LT;
    }
    break;
  case '>':
    kind = TOK_GT;
    extends = true;
    if (p[1] == '>') {
      if (p[2] == '=') {
        kind = TOK_SHR_ASSIGN;
        len = 3;
        extends = false;
      } else {
        kind = TOK_SHR;
        len = 2;
      }
    } else if (p[1] == '=') {
      kind = TOK_GE;
      len = 2;
      extends = false;
    }
    break;
  case '=':
    if (p[1] == '=') {
      kind = TOK_EQ;
      len = 2;
    } else {
      kind = TOK_ASSIGN;
      extends = true;
    }
    break;
  case '!':
    if (p[1] == '=') {
      kind = TOK_NE;
      len = 2;
    } else {
      kind = TOK_BANG;
      extends = true;
    }
    break;
  case '^':
    if (p[1] == '=') {
      kind = TOK_XOR_ASSIGN;
      len = 2;
    } else {
      kind = TOK_CARET;
      extends = true;
    }
    break;
  case '|':
    if (p[1] == '|') {
      kind = TOK_OROR;
      len = 2;
    } else if (p[1] == '=') {
      kind = TOK_OR_ASSIGN;
      len = 2;
    } else {
      kind = TOK_PIPE;
      extends = true;
    }
    break;
  case ':':
    kind = TOK_COLON;
    extends = true;
    if (p[1] == ':') {
      lx->uses |= LEX_SCOPE;
      if (features & LEX_SCOPE) {
        kind = TOK_SCOPE;
        len = 2;
        extends = false;
      }
    } else if (p[1] == '>') {
      LEX_DIGRAPH(TOK_RBRACKET, 2);
      extends = kind == TOK_COLON;
    }
    break;
  case '#':
    if (p[1] == '#') {
      kind = TOK_HASHHASH;
      len = 2;
    } else {
      kind = TOK_HASH;
      extends = true;
    }
    break;
  case '\\':
    if (p[1] == 'u' || p[1] == 'U') {
      lx->uses |= LEX_UCNS;
      if (features & LEX_UCNS) {
        if (src->raw) {
          return LEX_SLOW;
        }
        u32 id;
        const u8 *end = lex_ucn_ident(lx, p, &id);
        if (end != p) {
          t->kind = TOK_IDENT;
          t->payload = id;
          t->end = end;
          return LEX_DONE;
        }
      }
    }
    kind = TOK_OTHER;
    break;
  default:
    kind = TOK_OTHER;
    break;
  }
#undef LEX_DIGRAPH

  const u8 *q = p + len;
  if (kind == TOK_OTHER) {
    payload = lex_literal(lx, p, 1);
  } else if (extends && src->raw && (*q == '\\' || (src->qq && *q == '?'))) {
    return LEX_SLOW;
  }
  t->kind = kind;
  t->payload = payload;
  t->end = q;
  return LEX_DONE;
}

static inline void lex_clean_push(Lexer *lx, u8 c, u32 at) {
  BufAppend(&lx->clean, &c, 1);
  BufAppend(&lx->clean_map, &at, 4);
}

// The slow path: copies the rest of the logical line from p with trigraphs
// replaced and splices removed, lexes one token from the copy, and maps its
// end back to the window
static LexStatus lex_slow(Lexer *lx, const LexSrc *src, const u8 *p,
                          bool header_ok, LexTok *t) {
  BufReset(&lx->clean);
  BufReset(&lx->clean_map);
  BufReset(&lx->splices);
  bool trigraphs = (lx->features & LEX_TRIGRAPHS) != 0 && src->qq;
  const u8 *r = p;
  for (;;) {
    u8 c = *r;
    if (c == '\\' || (c == '?' && trigraphs)) {
      u32 k = lex_splice_len(lx, src, r);
      if (k == LEX_SPLICE_MORE) {
        return LEX_MORE;
      }
      if (k > 0) {
        r += k;
        u32 at = (u32)(r - src->data);
        BufAppend(&lx->splices, &at, 4);
        continue;
      }
      if (c == '?' && r[1] == '?' && lex_trigraph(r[2])) {
        lx->uses |= LEX_TRIGRAPHS;
        lex_clean_push(lx, lex_trigraph(r[2]), (u32)(r - src->data));
        r += 3;
        continue;
      }
    }
    if (c == '\n' || c == '\r') {
      break;
    }
    if (c == 0 && r == src->end) {
      if (src->more) {
        return LEX_MORE;
      }
      break;
    }
    lex_clean_push(lx, c, (u32)(r - src->data));
    r++;
  }
  u64 n = lx->clean.len;
  u32 at = (u32)(r - src->data);
  BufAppend(&lx->clean_map, &at, 4);
  memset(BufExtend(&lx->clean, FILE_STREAM_PAD), 0, FILE_STREAM_PAD);
  lx->clean.len = n;

  LexSrc clean = {.data = lx->clean.data,
                  .end = lx->clean.data + n,
                  .base = 0,
                  .more = false,
                  .raw = false,
                  .qq = false};
  lex_token(lx, &clean, clean.data, header_ok, t);
  u64 used = (u64)(t->end - clean.data);
  u32 raw_end = ((const u32 *)(const void *)lx->clean_map.data)[used];

  // Lines start after the splices the token took in; later ones are found
  // again when lexing continues past the token
  const u32 *splices = (const u32 *)(const void *)lx->splices.data;
  for (u64 i = 0; i < lx->splices.len / 4 && splices[i] <= raw_end; i++) {
    lex_newline(lx, src, src->data + splices[i]);
  }
  t->end = src->data + raw_end;
  return LEX_DONE;
}

// --------------------------------------
// Files

// Whether "??" occurs in data[0..end), which a zero byte follows
static bool lex_has_qq(const Lexer *lx, const u8 *data, const u8 *end) {
  for (const u8 *p = data; p < end;) {
    p = scan_skip_to(p, &lx->qmark);
    if (p < end && p[1] == '?') {
      return true;
    }
    p++;
  }
  return false;
}

// Points src at the stream's window. Returns false if the file has grown past
// what 32-bit offsets hold.
static bool lex_window(Lexer *lx, const FileStream *s, LexSrc *src) {
  src->data = s->data;
  src->end = s->data + s->len;
  src->base = s->base;
  src->more = !s->eof;
  src->raw = true;
  src->qq = lex_has_qq(lx, src->data, src->end);
  return s->base + s->len <= UINT32_MAX;
}

static bool lex_refill(Lexer *lx, FileStream *s, LexSrc *src, const u8 *keep) {
  FileStreamRefill(s, (u8 *)keep);
  return lex_window(lx, s, src);
}

_Static_assert(ID_INCLUDE_NEXT == ID_INCLUDE + 1 &&
                   ID_IMPORT == ID_INCLUDE + 2 && ID_EMBED == ID_INCLUDE + 3,
               "directives that take a header name are contiguous");
_Static_assert(ID___HAS_INCLUDE_NEXT == ID___HAS_INCLUDE + 1 &&
                   ID___HAS_EMBED == ID___HAS_INCLUDE + 2,
               "operators that take a header name are contiguous");

static inline bool lex_opens_header(u32 id) { return id - ID_INCLUDE < 4; }

static inline bool lex_has_header(u32 id) { return id - ID___HAS_INCLUDE < 3; }

static void lex_begin(Lexer *lx) {
  lx->tok_count = 0;
  BufReset(&lx->lits);
  BufReset(&lx->lines);
  BufReset(&lx->diags);
  BufReset(&lx->spelled);
  lx->uses = 0;
  lx->pending_spelling = LEX_NONE;
  u32 zero = 0;
  BufAppend(&lx->lines, &zero, 4);
}

COLD static void lex_other_diag(Lexer *lx, u32 offset, u32 literal) {
  const u8 *s = lx->lits.data + literal;
  u32 len = StrLen(s);
  // An unterminated literal starts with its quote or an encoding prefix; a
  // stray byte is alone, and never a letter
  for (u32 i = 0; i < len && i < 3; i++) {
    if (s[i] == '"' || s[i] == '\'') {
      lex_diag(lx, s[i] == '"' ? LEX_DIAG_UNTERMINATED_STRING
                               : LEX_DIAG_UNTERMINATED_CHAR,
               offset, 0);
      return;
    }
  }
  lex_diag(lx, LEX_DIAG_STRAY, offset, s[0]);
}

// Lexes from src to the end of the text: the stream's whole file when s is
// given, which refills src, else the text in src alone. Skips a UTF-8 byte
// order mark at the start of a file.
static LexFileResult lex_run(Lexer *lx, FileStream *s, LexSrc src,
                             bool file) {
  if (file) {
    while (src.more && src.end - src.data < 3) {
      if (!lex_refill(lx, s, &src, src.data)) {
        return LEX_FILE_TOO_LARGE;
      }
    }
  }
  const u8 *p = src.data;
  if (file && src.end - p >= 3 && p[0] == 0xEF && p[1] == 0xBB &&
      p[2] == 0xBF) {
    p += 3;
  }
  bool bol = true;
  bool space = false;
  bool header_next = false;
  bool after_hash = false; // the last token was # at a line start
  bool after_has = false;  // the last token was __has_include or alike

  // The block holding p, classified: see the block path below
  const u8 *blk = NULL;
  ScanMasks m = {{0}};
  IdentCache *idents = lx->idents;

  for (;;) {
    // The block path: whitespace and plain identifiers straight from the
    // block's masks. It stays clear of the window's end, where a token may
    // continue into bytes not yet read, and hands everything else to the
    // byte-wise path below.
    if (!src.more || src.end - p >= 192) {
      if (blk == NULL || p < blk || p >= blk + 64) {
        blk = p;
        scan_classify64(blk, &lx->block, &m);
      }
      u32 off = (u32)(p - blk);
      u64 ws = m.bits[1] >> off;
      if (ws & 1) {
        u64 run = ~ws;
        u32 skip = run != 0 ? bits_ctz64(run) : 64 - off;
        u64 range = (skip == 64 ? ~0ull : ((1ull << skip) - 1)) << off;
        u64 lf = m.bits[2] & range;
        if (lf != 0) {
          u32 last = bits_msb64(lf);
          // Spaces after the last line feed mark the token as spaced
          u64 after = last == 63 ? 0 : range & ~((2ull << last) - 1);
          space = after != 0;
          bol = true;
          while (lf != 0) {
            lex_newline(lx, &src, blk + bits_ctz64(lf) + 1);
            lf &= lf - 1;
          }
        } else {
          space = true;
        }
        p += skip;
        continue;
      }
      u8 single = lx->single[*p];
      if (single != 0) {
        u8 flags = (bol ? TOK_BOL : 0) | (space ? TOK_SPACE : 0);
        lex_emit(lx, single | flags, (u32)(src.base + (u64)(p - src.data)), 0);
        header_next = after_has && single == TOK_LPAREN;
        after_has = false;
        after_hash = false;
        bol = false;
        space = false;
        p++;
        continue;
      }
      u64 id = m.bits[0] >> off;
      if ((id & 1) && lx->class_of[*p] == LEX_CLASS_IDENT) {
        u64 run = ~id;
        if (run != 0) {
          u32 len = bits_ctz64(run);
          // Stop for bytes past ASCII inside, which need checking, and for
          // what follows that the block path does not handle: a quote (an
          // encoding prefix), \, ? or the end
          u64 hard = (m.bits[3] >> off) & ((2ull << len) - 1);
          if (off + len < 64 && hard == 0) {
            u32 ident = ident_intern(idents, p, len, ident_hash(p, len));
            u8 flags = (bol ? TOK_BOL : 0) | (space ? TOK_SPACE : 0);
            lex_emit(lx, TOK_IDENT | flags,
                     (u32)(src.base + (u64)(p - src.data)), ident);
            header_next = after_hash && lex_opens_header(ident);
            after_has = lex_has_header(ident);
            after_hash = false;
            bol = false;
            space = false;
            p += len;
            continue;
          }
        }
      }
    }

    u8 c = *p;
    u8 k = lx->class_of[c];

    // Whitespace that needs no lookahead, on the fast path. The zero padding
    // stops the scan at the window's end.
    if (k == LEX_CLASS_SPACE) {
      space = true;
      p++;
      if (lx->class_of[*p] == LEX_CLASS_SPACE) {
        p = scan_skip_over(p, &lx->hspace);
      }
      continue;
    }
    if (k == LEX_CLASS_LF) {
      p++;
      lex_newline(lx, &src, p);
      bol = true;
      space = false;
      continue;
    }
    if (k == LEX_CLASS_SKIP) {
      const u8 *keep = NULL;
      const u8 *q = lex_skip(lx, &src, p, &bol, &space, &keep);
      if (q == NULL) {
        if (!lex_refill(lx, s, &src, keep)) {
          return LEX_FILE_TOO_LARGE;
        }
        p = src.data;
        blk = NULL; // the refill moved the bytes under the block's masks
        continue;
      }
      p = q;
      if (*p == 0 && p == src.end) {
        break;
      }
    }

    LexTok t;
    LexStatus status;
    lx->tok_offset = (u32)(src.base + (u64)(p - src.data));
    if (src.more && src.end - p < 16) {
      status = LEX_MORE;
    } else if (k == LEX_CLASS_IDENT) {
      status = lex_ident(lx, &src, p, &t);
    } else {
      status = lex_token(lx, &src, p, header_next, &t);
    }
    if (status == LEX_SLOW) {
      status = lex_slow(lx, &src, p, header_next, &t);
    }
    if (status == LEX_MORE) {
      if (!lex_refill(lx, s, &src, p)) {
        return LEX_FILE_TOO_LARGE;
      }
      p = src.data;
      blk = NULL; // the refill moved the bytes under the block's masks
      continue;
    }

    u8 flags = (bol ? TOK_BOL : 0) | (space ? TOK_SPACE : 0);
    lex_emit(lx, t.kind | flags, lx->tok_offset, t.payload);
    if (t.kind == TOK_OTHER) {
      lex_other_diag(lx, lx->tok_offset, t.payload);
    } else if (lx->pending_spelling != LEX_NONE) {
      LexSpelled sp = {.token = lx->tok_count - 1,
                       .literal = lx->pending_spelling};
      BufAppend(&lx->spelled, &sp, sizeof(sp));
      lx->pending_spelling = LEX_NONE;
    }

    // Header names follow #include and its kin, and __has_include(
    if (t.kind == TOK_IDENT) {
      header_next = after_hash && lex_opens_header(t.payload);
      after_has = lex_has_header(t.payload);
      after_hash = false;
    } else {
      header_next = after_has && t.kind == TOK_LPAREN;
      after_has = false;
      after_hash = bol && t.kind == TOK_HASH;
    }

    bol = false;
    space = false;
    p = t.end;
  }
  return LEX_FILE_OK;
}

// Copies the lexed text's arrays out, at their exact sizes
static void lex_finish(Lexer *lx, u64 size, bool file, Arena *out,
                       LexedFile *f) {
  // A file's last line start is its size if it ends with a line end
  u32 last_line = ((const u32 *)(const void *)lx->lines.data)[lx->lines.len / 4 - 1];
  if (file && size > 0 && last_line != size) {
    lex_diag(lx, LEX_DIAG_NO_NEWLINE, (u32)size, 0);
  }
  u32 n = lx->tok_count;
  f->token_count = n;
  f->kinds = ArenaPush(out, n, 1);
  memcpy(f->kinds, lx->kinds.data, n);
  f->offsets = ArenaPush(out, (u64)n * 4, 4);
  memcpy(f->offsets, lx->offsets.data, (u64)n * 4);
  f->payloads = ArenaPush(out, (u64)n * 4, 4);
  memcpy(f->payloads, lx->payloads.data, (u64)n * 4);
  f->literal_bytes = lx->lits.len;
  f->literals = ArenaPush(out, lx->lits.len, 4);
  memcpy(f->literals, lx->lits.data, lx->lits.len);
  f->line_count = (u32)(lx->lines.len / 4);
  f->line_starts = ArenaPush(out, lx->lines.len, 4);
  memcpy(f->line_starts, lx->lines.data, lx->lines.len);
  f->size = size;
  f->uses = lx->uses;
  f->diag_count = (u32)(lx->diags.len / sizeof(LexDiag));
  f->diags = ArenaPush(out, lx->diags.len, 4);
  memcpy(f->diags, lx->diags.data, lx->diags.len);
  f->spelled_count = (u32)(lx->spelled.len / sizeof(LexSpelled));
  f->spelled = ArenaPush(out, lx->spelled.len, 4);
  memcpy(f->spelled, lx->spelled.data, lx->spelled.len);
}

// The bytes lex_copy needs for f, with each array 8-byte aligned
static u64 lex_copy_bytes(const LexedFile *f) {
  u64 n = f->token_count;
  return ((n + 7) & ~(u64)7) + ((n * 4 + 7) & ~(u64)7) * 2 +
         ((f->literal_bytes + 7) & ~(u64)7) +
         (((u64)f->line_count * 4 + 7) & ~(u64)7) +
         (((u64)f->diag_count * sizeof(LexDiag) + 7) & ~(u64)7) +
         (((u64)f->spelled_count * sizeof(LexSpelled) + 7) & ~(u64)7);
}

static u8 *lex_copy_array(u8 **dst, const void *src, u64 len) {
  u8 *at = *dst;
  memcpy(at, src, len);
  *dst += (len + 7) & ~(u64)7;
  return at;
}

// Copies f's arrays into the lex_copy_bytes(f) bytes at dst, 8-byte aligned,
// and describes the copy in out
static void lex_copy(const LexedFile *f, u8 *dst, LexedFile *out) {
  u64 n = f->token_count;
  *out = *f;
  out->kinds = lex_copy_array(&dst, f->kinds, n);
  out->offsets = (u32 *)(void *)lex_copy_array(&dst, f->offsets, n * 4);
  out->payloads = (u32 *)(void *)lex_copy_array(&dst, f->payloads, n * 4);
  out->literals = lex_copy_array(&dst, f->literals, f->literal_bytes);
  out->line_starts = (u32 *)(void *)lex_copy_array(
      &dst, f->line_starts, (u64)f->line_count * 4);
  out->diags = (LexDiag *)(void *)lex_copy_array(
      &dst, f->diags, (u64)f->diag_count * sizeof(LexDiag));
  out->spelled = (LexSpelled *)(void *)lex_copy_array(
      &dst, f->spelled, (u64)f->spelled_count * sizeof(LexSpelled));
}

// Lexes the whole stream and copies the result into out
LexFileResult lex_file(Lexer *lx, FileStream *s, Arena *out, LexedFile *f) {
  lex_begin(lx);
  LexSrc src;
  if (!lex_window(lx, s, &src)) {
    return LEX_FILE_TOO_LARGE;
  }
  LexFileResult r = lex_run(lx, s, src, true);
  if (r != LEX_FILE_OK) {
    return r;
  }
  if (s->error) {
    return LEX_FILE_READ_ERROR;
  }
  lex_finish(lx, s->base + s->len, true, out, f);
  return LEX_FILE_OK;
}

// Lexes len bytes of text from memory and copies the result into out, as
// lex_file does for a file. The preprocessor lexes the text it makes this way:
// the spellings ## joins, which must give one token, and the string of a
// _Pragma. With file, the text is a whole file read into memory, which gets a
// file's treatment: a byte order mark is skipped, and a missing line end at
// the end is recorded. Returns false if the text is over 4 GiB.
bool lex_text(Lexer *lx, const u8 *data, u64 len, bool file, Arena *out,
              LexedFile *f) {
  if (len > UINT32_MAX) {
    return false;
  }
  lex_begin(lx);
  // The scans need zero padding after the text
  BufReset(&lx->text);
  BufAppend(&lx->text, data, len);
  memset(BufExtend(&lx->text, FILE_STREAM_PAD), 0, FILE_STREAM_PAD);
  LexSrc src = {.data = lx->text.data,
                .end = lx->text.data + len,
                .base = 0,
                .more = false,
                .raw = true,
                .qq = false};
  src.qq = lex_has_qq(lx, src.data, src.end);
  lex_run(lx, NULL, src, file);
  lex_finish(lx, len, file, out, f);
  return true;
}

// --------------------------------------
// Literals: phases 5 to 7
//
// The lexer keeps a literal as its spelling. These functions give its value,
// for the step after preprocessing: a pp-number's integer or floating value
// and suffix, a character constant's value, and the code units of adjacent
// string literals joined into one. Each reports the first error it finds, at
// its byte offset in the spelling, its warnings as bits, and in uses the
// constructs it relies on that C89 lacks, which the caller checks against the
// dialect, to accept, warn or reject: 0b101 is C23's, and a GNU extension
// before it.
//
// Source text is taken as UTF-8, and so is the execution character set: a
// plain or u8 literal keeps its bytes as written.

typedef struct {
  bool c23;         // C23's rules: any universal character name in literals
  bool char_signed; // plain char is signed
  u8 wchar_bytes;   // wchar_t's size: 4, or 2 on Windows
  bool wchar_signed;
} LitConfig;

// The host's types, which are the target's while fastcc targets only its host
LitConfig lit_config(Dialect d) {
  return (LitConfig){.c23 = d.version >= STD_C23,
                     .char_signed = (char)-1 < 0,
                     .wchar_bytes = (u8)sizeof(wchar_t),
                     .wchar_signed = (wchar_t)-1 < 0};
}

#define LIT_ERRORS(X)                                                          \
  X(LIT_OK, "ok")                                                              \
  X(LIT_ERR_NUMBER, "bad-number")       /* not a number: 1.2.3, 0x */          \
  X(LIT_ERR_DIGIT, "bad-digit")         /* past the base: 09, 0b2 */           \
  X(LIT_ERR_SUFFIX, "bad-suffix")       /* unknown or repeated */              \
  X(LIT_ERR_EXPONENT, "bad-exponent")   /* 1e, or a hex float with no p */     \
  X(LIT_ERR_SEPARATOR, "bad-separator") /* a ' not between two digits */       \
  X(LIT_ERR_EMPTY_CHAR, "empty-char")   /* '' */                               \
  X(LIT_ERR_CHAR_TOO_LONG, "char-too-long") /* two units in u8, u, U, L */    \
  X(LIT_ERR_CHAR_RANGE, "char-range")   /* one unit cannot hold it: u8'é' */   \
  X(LIT_ERR_ESCAPE_RANGE, "escape-range") /* \x or octal past the unit */     \
  X(LIT_ERR_NO_HEX_DIGITS, "no-hex-digits") /* \x alone */                    \
  X(LIT_ERR_UCN, "bad-ucn")             /* malformed, or a forbidden value */  \
  X(LIT_ERR_UTF8, "invalid-utf8")       /* in a u, U or L literal */           \
  X(LIT_ERR_CONCAT, "mixed-prefixes")   /* u"a" U"b" */

typedef enum { LIT_ERRORS(LEX_ENUM) LIT_ERROR_COUNT } LitError;

static const char *const LIT_ERROR_NAMES[] = {LIT_ERRORS(LEX_SPELLING)};

// Warnings, as bits
enum {
  LIT_WARN_OVERFLOW = 1 << 0,       // an integer past 64 bits: it wraps
  LIT_WARN_MULTICHAR = 1 << 1,      // 'ab'
  LIT_WARN_CHAR_TOO_LONG = 1 << 2,  // 'abcde': the last 4 bytes count
  LIT_WARN_UNKNOWN_ESCAPE = 1 << 3, // \q: the character itself
  LIT_WARN_FLOAT_RANGE = 1 << 4,    // too large, or too small and not 0
};

static const char *const LIT_WARN_NAMES[] = {
    "overflow", "multichar", "char-too-long", "unknown-escape", "float-range"};

// Constructs past C89, as bits
enum {
  LIT_USES_BINARY = 1 << 0,        // 0b101: C23, a GNU extension before
  LIT_USES_SEPARATORS = 1 << 1,    // 1'000: C23
  LIT_USES_HEX_FLOAT = 1 << 2,     // 0x1p3: C99
  LIT_USES_LONG_LONG = 1 << 3,     // ll: C99
  LIT_USES_BITINT = 1 << 4,        // wb: C23
  LIT_USES_IMAGINARY = 1 << 5,     // i or j: GNU
  LIT_USES_DECIMAL_FLOAT = 1 << 6, // df dd dl: C23
  LIT_USES_FLOATN = 1 << 7,        // f16 f32 f64 f128 f32x f64x: C23 Annex H
  LIT_USES_ESCAPE_E = 1 << 8,      // \e: GNU
};

static const char *const LIT_USES_NAMES[] = {
    "binary",    "separators", "hex-float",     "long-long", "bitint",
    "imaginary", "decimal-float", "floatn",     "escape-e"};

typedef struct {
  u32 error;    // LIT_OK, or the first error
  u32 error_at; // its byte offset in the spelling
  u32 warnings;
  u32 uses;
} LitStatus;

static void lit_error(LitStatus *st, u32 code, u32 at) {
  if (st->error == LIT_OK) {
    st->error = code;
    st->error_at = at;
  }
}

// The value of a digit in bases up to 16, else 16
static u32 lit_digit(u8 c) { return lex_hex_digit(c); }

// Suffixes, as bits. An integer's are U, one of L, LL or WB, and IMAG; a
// floating constant's are at most one type suffix, and IMAG.
enum {
  LIT_SUFFIX_U = 1 << 0,
  LIT_SUFFIX_L = 1 << 1, // long, or long double
  LIT_SUFFIX_LL = 1 << 2,
  LIT_SUFFIX_WB = 1 << 3, // _BitInt
  LIT_SUFFIX_F = 1 << 4,
  LIT_SUFFIX_D32 = 1 << 5, // df: _Decimal32
  LIT_SUFFIX_D64 = 1 << 6,
  LIT_SUFFIX_D128 = 1 << 7,
  LIT_SUFFIX_F16 = 1 << 8, // f16: _Float16
  LIT_SUFFIX_F32 = 1 << 9,
  LIT_SUFFIX_F64 = 1 << 10,
  LIT_SUFFIX_F128 = 1 << 11,
  LIT_SUFFIX_F32X = 1 << 12,
  LIT_SUFFIX_F64X = 1 << 13,
  LIT_SUFFIX_IMAG = 1 << 14, // i or j: _Complex
};

static const char *const LIT_SUFFIX_NAMES[] = {
    "u",   "l",   "ll",  "wb",   "f",    "df",   "dd", "dl",
    "f16", "f32", "f64", "f128", "f32x", "f64x", "i"};

typedef enum { LIT_INT, LIT_FLOAT } LitNumberKind;

typedef struct {
  u8 kind;
  u8 base; // 2, 8, 10 or 16
  u16 suffix;
  u64 value;     // an integer's, modulo 2^64 if it overflows
  double fvalue; // a floating constant's, rounded to its type: float or double
  LitStatus status;
} LitNumber;

static bool lit_is_imag(u8 c) {
  return c == 'i' || c == 'I' || c == 'j' || c == 'J';
}

static void lit_int_suffix(const u8 *s, u32 i, u32 len, LitNumber *out) {
  LitStatus *st = &out->status;
  u32 sfx = 0;
  u32 size = LIT_SUFFIX_L | LIT_SUFFIX_LL | LIT_SUFFIX_WB;
  while (i < len) {
    u8 c = s[i];
    u8 next = i + 1 < len ? s[i + 1] : 0;
    if ((c == 'u' || c == 'U') && !(sfx & LIT_SUFFIX_U)) {
      sfx |= LIT_SUFFIX_U;
      i++;
    } else if ((c == 'l' || c == 'L') && !(sfx & size)) {
      if (next == c) { // ll or LL, never lL
        sfx |= LIT_SUFFIX_LL;
        st->uses |= LIT_USES_LONG_LONG;
        i += 2;
      } else {
        sfx |= LIT_SUFFIX_L;
        i++;
      }
    } else if (((c == 'w' && next == 'b') || (c == 'W' && next == 'B')) &&
               !(sfx & size)) {
      sfx |= LIT_SUFFIX_WB;
      st->uses |= LIT_USES_BITINT;
      i += 2;
    } else if (lit_is_imag(c) && !(sfx & LIT_SUFFIX_IMAG)) {
      sfx |= LIT_SUFFIX_IMAG;
      st->uses |= LIT_USES_IMAGINARY;
      i++;
    } else {
      lit_error(st, LIT_ERR_SUFFIX, i);
      return;
    }
  }
  out->suffix = (u16)sfx;
}

static void lit_float_suffix(const u8 *s, u32 i, u32 len, LitNumber *out) {
  static const struct {
    const char *text;
    u16 suffix;
    u16 uses;
  } types[] = {
      {"f", LIT_SUFFIX_F, 0},
      {"F", LIT_SUFFIX_F, 0},
      {"l", LIT_SUFFIX_L, 0},
      {"L", LIT_SUFFIX_L, 0},
      {"df", LIT_SUFFIX_D32, LIT_USES_DECIMAL_FLOAT},
      {"DF", LIT_SUFFIX_D32, LIT_USES_DECIMAL_FLOAT},
      {"dd", LIT_SUFFIX_D64, LIT_USES_DECIMAL_FLOAT},
      {"DD", LIT_SUFFIX_D64, LIT_USES_DECIMAL_FLOAT},
      {"dl", LIT_SUFFIX_D128, LIT_USES_DECIMAL_FLOAT},
      {"DL", LIT_SUFFIX_D128, LIT_USES_DECIMAL_FLOAT},
      {"f16", LIT_SUFFIX_F16, LIT_USES_FLOATN},
      {"F16", LIT_SUFFIX_F16, LIT_USES_FLOATN},
      {"f32", LIT_SUFFIX_F32, LIT_USES_FLOATN},
      {"F32", LIT_SUFFIX_F32, LIT_USES_FLOATN},
      {"f64", LIT_SUFFIX_F64, LIT_USES_FLOATN},
      {"F64", LIT_SUFFIX_F64, LIT_USES_FLOATN},
      {"f128", LIT_SUFFIX_F128, LIT_USES_FLOATN},
      {"F128", LIT_SUFFIX_F128, LIT_USES_FLOATN},
      {"f32x", LIT_SUFFIX_F32X, LIT_USES_FLOATN},
      {"F32x", LIT_SUFFIX_F32X, LIT_USES_FLOATN},
      {"f64x", LIT_SUFFIX_F64X, LIT_USES_FLOATN},
      {"F64x", LIT_SUFFIX_F64X, LIT_USES_FLOATN},
  };
  LitStatus *st = &out->status;
  u32 sfx = 0;
  // GCC takes the imaginary i or j before the type suffix or after it
  if (i < len && lit_is_imag(s[i])) {
    sfx |= LIT_SUFFIX_IMAG;
    i++;
  }
  u32 best = 0, best_len = 0;
  for (u32 k = 0; k < sizeof(types) / sizeof(types[0]); k++) {
    u32 n = (u32)strlen(types[k].text);
    if (n > best_len && n <= len - i && memcmp(s + i, types[k].text, n) == 0) {
      best = k;
      best_len = n;
    }
  }
  if (best_len > 0) {
    sfx |= types[best].suffix;
    st->uses |= types[best].uses;
    i += best_len;
  }
  if (i < len && lit_is_imag(s[i]) && !(sfx & LIT_SUFFIX_IMAG)) {
    sfx |= LIT_SUFFIX_IMAG;
    i++;
  }
  if (sfx & LIT_SUFFIX_IMAG) {
    st->uses |= LIT_USES_IMAGINARY;
  }
  if (i != len) {
    lit_error(st, LIT_ERR_SUFFIX, i);
    return;
  }
  out->suffix = (u16)sfx;
}

// Floating values, correctly rounded
//
// A floating constant's value is N × 2^p2 × 10^p10 for integers N, p2 and
// p10, rounded once to the nearest value of its type, ties to even. N and the
// power of ten are big integers, exact, and the division is long division,
// one bit at a time, for only the bits the type keeps plus a guard bit: what
// remains says whether anything was dropped. Constants are few, so this
// favours being simple and exact over being fast.

#define LIT_BIG_LIMBS 1024     // 32768 bits: past 10^5800
#define LIT_DECIMAL_DIGITS 800 // more than double needs to round right
#define LIT_HEX_DIGITS 256
#define LIT_EXPONENT_MAX 100000
#define LIT_MAGNITUDE_MAX 5000 // decimal: |digits + p10| past this is out

typedef struct {
  u32 *limb; // least significant first
  u32 n;
} LitBig;

static void lit_big_mul_add(LitBig *b, u32 m, u32 a) {
  u64 carry = a;
  for (u32 k = 0; k < b->n; k++) {
    u64 v = (u64)b->limb[k] * m + carry;
    b->limb[k] = (u32)v;
    carry = v >> 32;
  }
  if (carry != 0) {
    b->limb[b->n++] = (u32)carry;
  }
}

static u32 lit_big_bits(const LitBig *b) {
  return b->n == 0 ? 0 : (b->n - 1) * 32 + bits_msb64(b->limb[b->n - 1]) + 1;
}

static void lit_big_shl(LitBig *b, u32 bits) {
  u32 words = bits / 32, shift = bits % 32;
  if (b->n == 0) {
    return;
  }
  b->limb[b->n] = 0;
  for (u32 k = b->n + 1; k-- > 0;) {
    u32 hi = b->limb[k] << shift;
    u32 lo = (shift != 0 && k > 0) ? b->limb[k - 1] >> (32 - shift) : 0;
    b->limb[k + words] = hi | lo;
  }
  for (u32 k = 0; k < words; k++) {
    b->limb[k] = 0;
  }
  b->n += words + 1;
  while (b->n > 0 && b->limb[b->n - 1] == 0) {
    b->n--;
  }
}

static int lit_big_cmp(const LitBig *a, const LitBig *b) {
  if (a->n != b->n) {
    return a->n < b->n ? -1 : 1;
  }
  for (u32 k = a->n; k-- > 0;) {
    if (a->limb[k] != b->limb[k]) {
      return a->limb[k] < b->limb[k] ? -1 : 1;
    }
  }
  return 0;
}

// a -= b, where a >= b
static void lit_big_sub(LitBig *a, const LitBig *b) {
  i64 borrow = 0;
  for (u32 k = 0; k < a->n; k++) {
    i64 v = (i64)a->limb[k] - (k < b->n ? b->limb[k] : 0) - borrow;
    borrow = v < 0;
    a->limb[k] = (u32)v;
  }
  while (a->n > 0 && a->limb[a->n - 1] == 0) {
    a->n--;
  }
}

// One quotient bit of n / den, where n < 2 den: subtracts if it can, then
// doubles what remains
static u32 lit_big_step(LitBig *n, const LitBig *den) {
  u32 bit = 0;
  if (lit_big_cmp(n, den) >= 0) {
    lit_big_sub(n, den);
    bit = 1;
  }
  lit_big_shl(n, 1);
  return bit;
}

// A binary format: p significant bits, the leading one included, and normal
// exponents emin to emax, the bias being emax
typedef struct {
  u32 p;
  i32 emin, emax;
} LitFormat;

static const LitFormat LIT_FLOAT32 = {24, -126, 127};
static const LitFormat LIT_FLOAT64 = {53, -1022, 1023};

// Rounds n / den × 2^p2, n not zero, to the format and returns its bits.
// Sets *range if the value overflowed to infinity or underflowed to zero.
static u64 lit_round(LitBig *n, LitBig *den, i32 p2, LitFormat f,
                     bool *range) {
  // Line the two up so that den <= n < 2 den: n / den × 2^e is the value,
  // and its quotient bits are the significand's
  i32 e = p2;
  u32 kn = lit_big_bits(n), kd = lit_big_bits(den);
  if (kn > kd) {
    lit_big_shl(den, kn - kd);
    e += (i32)(kn - kd);
  } else if (kd > kn) {
    lit_big_shl(n, kd - kn);
    e -= (i32)(kd - kn);
  }
  if (lit_big_cmp(n, den) < 0) {
    lit_big_shl(n, 1);
    e--;
  }
  u64 inf = (u64)(2 * f.emax + 1) << (f.p - 1);
  if (e > f.emax) {
    *range = true;
    return inf;
  }
  // A subnormal keeps fewer bits: those above 2^(emin - p + 1)
  i32 keep = e >= f.emin ? (i32)f.p : (i32)f.p - (f.emin - e);
  u64 q = 0;
  u32 guard;
  bool sticky;
  if (keep >= 0) {
    for (i32 k = 0; k < keep; k++) {
      q = q << 1 | lit_big_step(n, den);
    }
    guard = lit_big_step(n, den);
    sticky = n->n != 0;
  } else {
    guard = 0; // below half the smallest subnormal
    sticky = true;
  }
  if (guard && (sticky || (q & 1))) {
    q++;
  }
  if (e < f.emin) {
    // Rounding up may carry into the smallest normal exponent, which these
    // bits then encode
    if (q == 0) {
      *range = true;
    }
    return q;
  }
  if (q == 1ull << f.p) {
    q >>= 1;
    if (++e > f.emax) {
      *range = true;
      return inf;
    }
  }
  return (u64)(e + f.emax) << (f.p - 1) | (q & ((1ull << (f.p - 1)) - 1));
}

// The value of a floating constant's digits, s[0..end), with no suffix, in
// format f, returned as a double, which holds a float exactly. scratch holds
// the big integers.
static double lit_float_value(const u8 *s, u32 end, u32 base, LitFormat f,
                              Buf *scratch, bool *range) {
  BufReset(scratch);
  u32 *limbs = BufExtend(scratch, (u64)LIT_BIG_LIMBS * 2 * 4);
  LitBig n = {.limb = limbs, .n = 0};
  LitBig den = {.limb = limbs + LIT_BIG_LIMBS, .n = 1};
  den.limb[0] = 1;

  // The significand's digits into n, each dropped past the cap counted, and
  // the exponent's place
  u32 i = base == 16 ? 2 : 0;
  u32 cap = base == 16 ? LIT_HEX_DIGITS : LIT_DECIMAL_DIGITS;
  u32 kept = 0, dropped = 0, frac = 0;
  bool dot = false, tail = false;
  for (; i < end; i++) {
    u8 c = s[i];
    if (c == '\'') {
      continue;
    }
    if (c == '.') {
      dot = true;
      continue;
    }
    u32 d = lit_digit(c);
    if (d >= base) {
      break; // the exponent
    }
    frac += dot;
    if (kept == 0 && d == 0) {
      continue; // leading zeros
    }
    if (kept < cap) {
      lit_big_mul_add(&n, base, d);
      kept++;
    } else {
      dropped++;
      tail |= d != 0;
    }
  }
  i64 exp = 0;
  if (i < end) {
    i++; // e or p
    bool neg = s[i] == '-';
    if (s[i] == '+' || s[i] == '-') {
      i++;
    }
    for (; i < end; i++) {
      if (s[i] != '\'' && exp < LIT_EXPONENT_MAX) {
        exp = exp * 10 + (s[i] - '0');
      }
    }
    exp = neg ? -exp : exp;
  }
  if (n.n == 0) {
    return 0.0;
  }
  // A digit past the cap that was not zero becomes a final 1: the value
  // then rounds as the full one would, since the cap keeps more digits than
  // can tell two neighbouring values apart
  if (tail) {
    lit_big_mul_add(&n, base, 1);
    dropped--;
  }

  i64 p2 = 0, p10 = 0;
  if (base == 16) {
    p2 = exp + 4 * ((i64)dropped - frac);
  } else {
    p10 = exp + (i64)dropped - frac;
  }
  i64 magnitude = base == 16 ? (i64)lit_big_bits(&n) + p2
                             : (i64)kept + tail + p10;
  i64 limit = base == 16 ? 4 * LIT_MAGNITUDE_MAX : LIT_MAGNITUDE_MAX;
  u64 bits;
  if (magnitude > limit || magnitude < -limit) {
    *range = true;
    bits = magnitude > 0 ? (u64)(2 * f.emax + 1) << (f.p - 1) : 0;
  } else {
    for (; p10 > 0; p10--) {
      lit_big_mul_add(&n, 10, 0);
    }
    for (; p10 < 0; p10++) {
      lit_big_mul_add(&den, 10, 0);
    }
    bits = lit_round(&n, &den, (i32)p2, f, range);
  }
  if (f.p == LIT_FLOAT32.p) {
    u32 b32 = (u32)bits;
    float v;
    memcpy(&v, &b32, 4);
    return v;
  }
  double v;
  memcpy(&v, &bits, 8);
  return v;
}

// The value of the pp-number s[0..len). scratch holds the floating
// conversion's big integers.
void lit_number(const u8 *s, u32 len, Buf *scratch, LitNumber *out) {
  memset(out, 0, sizeof(*out));
  LitStatus *st = &out->status;
  u32 i = 0;
  u32 base = 10;
  if (len >= 2 && s[0] == '0' && (s[1] | 0x20) == 'x') {
    base = 16;
    i = 2;
  } else if (len >= 2 && s[0] == '0' && (s[1] | 0x20) == 'b') {
    base = 2;
    i = 2;
    st->uses |= LIT_USES_BINARY;
  }

  // The digits before the exponent: hex digits after 0x, else decimal ones,
  // whatever the base, so that 09 reads as one bad octal digit and 09.5 as a
  // good floating constant
  u32 scan = base == 16 ? 16 : 10;
  u32 start = i, digits = 0;
  bool dot = false;
  while (i < len) {
    u8 c = s[i];
    if (lit_digit(c) < scan) {
      digits++;
      i++;
    } else if (c == '\'') {
      st->uses |= LIT_USES_SEPARATORS;
      if (i == start || lit_digit(s[i - 1]) >= scan || i + 1 >= len ||
          lit_digit(s[i + 1]) >= scan) {
        lit_error(st, LIT_ERR_SEPARATOR, i);
        return;
      }
      i++;
    } else if (c == '.' && !dot && base != 2) {
      dot = true;
      i++;
    } else {
      break;
    }
  }
  if (digits == 0) {
    lit_error(st, LIT_ERR_NUMBER, 0); // 0x, 0b, 0x.
    return;
  }
  u32 mantissa_end = i;

  bool is_float = dot;
  u8 e = i < len ? (s[i] | 0x20) : 0;
  if ((base == 16 && e == 'p') || (base == 10 && e == 'e')) {
    u32 at = i;
    is_float = true;
    i++;
    if (i < len && (s[i] == '+' || s[i] == '-')) {
      i++;
    }
    u32 exp_digits = 0;
    while (i < len) {
      if (s[i] >= '0' && s[i] <= '9') {
        exp_digits++;
        i++;
      } else if (s[i] == '\'' && exp_digits > 0 && i + 1 < len &&
                 s[i + 1] >= '0' && s[i + 1] <= '9') {
        st->uses |= LIT_USES_SEPARATORS;
        i++;
      } else {
        break;
      }
    }
    if (exp_digits == 0) {
      lit_error(st, LIT_ERR_EXPONENT, at);
      return;
    }
  } else if (base == 16 && dot) {
    lit_error(st, LIT_ERR_EXPONENT, i); // a hex float needs its p
    return;
  }
  u32 number_end = i;

  if (is_float) {
    out->kind = LIT_FLOAT;
    out->base = (u8)base;
    if (base == 16) {
      st->uses |= LIT_USES_HEX_FLOAT;
    }
    lit_float_suffix(s, number_end, len, out);
    if (st->error != LIT_OK) {
      return;
    }
    // Rounded once, from the exact value, to the constant's type: a float
    // constant rounded to double first could round differently
    // TODO: long double, _Float16 and _Float128 get their own formats
    LitFormat fmt = (out->suffix & (LIT_SUFFIX_F | LIT_SUFFIX_F32))
                        ? LIT_FLOAT32
                        : LIT_FLOAT64;
    bool range = false;
    double v = lit_float_value(s, number_end, base, fmt, scratch, &range);
    if (range) {
      st->warnings |= LIT_WARN_FLOAT_RANGE;
    }
    out->fvalue = v;
    return;
  }

  out->kind = LIT_INT;
  if (base == 10 && s[0] == '0') {
    base = 8;
  }
  out->base = (u8)base;
  u64 value = 0;
  for (u32 k = start; k < mantissa_end; k++) {
    if (s[k] == '\'') {
      continue;
    }
    u32 d = lit_digit(s[k]);
    if (d >= base) {
      lit_error(st, LIT_ERR_DIGIT, k);
      return;
    }
    if (value > (UINT64_MAX - d) / base) {
      st->warnings |= LIT_WARN_OVERFLOW;
    }
    value = value * base + d;
  }
  out->value = value;
  lit_int_suffix(s, mantissa_end, len, out);
}

// Encodings of character constants and string literals, by prefix
typedef enum {
  LIT_ENC_PLAIN, // none
  LIT_ENC_UTF8,  // u8
  LIT_ENC_UTF16, // u
  LIT_ENC_UTF32, // U
  LIT_ENC_WIDE,  // L: UTF-32, or UTF-16 where wchar_t has 2 bytes
} LitEncoding;

static const char *const LIT_ENC_NAMES[] = {"plain", "u8", "u", "U", "L"};

// Reads a literal's encoding prefix and returns its length
static u32 lit_prefix(const u8 *s, u32 len, LitEncoding *enc) {
  if (s[0] == 'L') {
    *enc = LIT_ENC_WIDE;
    return 1;
  }
  if (s[0] == 'U') {
    *enc = LIT_ENC_UTF32;
    return 1;
  }
  if (s[0] == 'u') {
    if (len > 1 && s[1] == '8') {
      *enc = LIT_ENC_UTF8;
      return 2;
    }
    *enc = LIT_ENC_UTF16;
    return 1;
  }
  *enc = LIT_ENC_PLAIN;
  return 0;
}

// Bytes in one code unit of an encoding
static u32 lit_width(LitEncoding enc, const LitConfig *c) {
  switch (enc) {
  case LIT_ENC_UTF16:
    return 2;
  case LIT_ENC_UTF32:
    return 4;
  case LIT_ENC_WIDE:
    return c->wchar_bytes;
  default:
    return 1;
  }
}

// Appends one code unit of width bytes, in the machine's byte order
static void lit_put(Buf *out, u32 width, u32 unit) {
  if (width == 1) {
    u8 v = (u8)unit;
    BufAppend(out, &v, 1);
  } else if (width == 2) {
    u16 v = (u16)unit;
    BufAppend(out, &v, 2);
  } else {
    BufAppend(out, &unit, 4);
  }
}

// Appends a code point in the units of width bytes: as UTF-8, UTF-16 or
// itself
static void lit_put_code_point(Buf *out, u32 width, u32 cp) {
  if (width == 1) {
    u8 utf8[4];
    BufAppend(out, utf8, lex_utf8_encode(cp, utf8));
  } else if (width == 2 && cp > 0xFFFF) {
    cp -= 0x10000;
    lit_put(out, 2, 0xD800 | (cp >> 10));
    lit_put(out, 2, 0xDC00 | (cp & 0x3FF));
  } else {
    lit_put(out, width, cp);
  }
}

// Whether a character constant's one code unit cannot hold cp
static bool lit_char_range(LitEncoding enc, u32 width, u32 cp) {
  return (enc == LIT_ENC_UTF8 && cp >= 0x80) || (width == 2 && cp > 0xFFFF);
}

// Decodes a literal's body, the len bytes at s between its quotes, at offset
// at in its spelling, and appends its code units. In a character constant
// (is_char) each character must fit one unit, except in a plain one, where a
// character of several bytes makes it a multicharacter constant, as in GCC.
static void lit_decode(const u8 *s, u32 len, u32 at, LitEncoding enc,
                       u32 width, bool is_char, const LitConfig *c, Buf *out,
                       LitStatus *st) {
  u64 max = width == 4 ? 0xFFFFFFFFull : (1ull << (width * 8)) - 1;
  u32 i = 0;
  while (i < len) {
    u8 ch = s[i];
    if (ch != '\\') {
      if (width == 1) {
        if (is_char && enc == LIT_ENC_UTF8 && ch >= 0x80) {
          lit_error(st, LIT_ERR_CHAR_RANGE, at + i);
          return;
        }
        lit_put(out, 1, ch);
        i++;
        continue;
      }
      u32 cp;
      u32 k = lex_utf8_decode(s + i, len - i, &cp);
      if (k == 0) {
        lit_error(st, LIT_ERR_UTF8, at + i);
        return;
      }
      if (is_char && lit_char_range(enc, width, cp)) {
        lit_error(st, LIT_ERR_CHAR_RANGE, at + i);
        return;
      }
      lit_put_code_point(out, width, cp);
      i += k;
      continue;
    }

    u32 esc = at + i;
    u8 e = i + 1 < len ? s[i + 1] : 0; // a closed literal ends in no lone backslash
    i += 2;
    u64 v;
    switch (e) {
    case '\'':
    case '"':
    case '?':
    case '\\':
      v = e;
      break;
    case 'a':
      v = 7;
      break;
    case 'b':
      v = 8;
      break;
    case 'f':
      v = 12;
      break;
    case 'n':
      v = 10;
      break;
    case 'r':
      v = 13;
      break;
    case 't':
      v = 9;
      break;
    case 'v':
      v = 11;
      break;
    case 'e':
    case 'E':
      v = 27;
      st->uses |= LIT_USES_ESCAPE_E;
      break;
    case 'x': {
      u32 digits = 0;
      v = 0;
      bool over = false;
      while (i < len && lit_digit(s[i]) < 16) {
        v = v * 16 + lit_digit(s[i]);
        over |= v > max;
        digits++;
        i++;
      }
      if (digits == 0) {
        lit_error(st, LIT_ERR_NO_HEX_DIGITS, esc);
        return;
      }
      if (over) {
        lit_error(st, LIT_ERR_ESCAPE_RANGE, esc);
        return;
      }
      break;
    }
    case 'u':
    case 'U': {
      u32 n = e == 'u' ? 4 : 8;
      u32 cp = 0;
      for (u32 k = 0; k < n; k++) {
        u32 d = i < len ? lit_digit(s[i]) : 16;
        if (d > 15) {
          lit_error(st, LIT_ERR_UCN, esc);
          return;
        }
        cp = cp * 16 + d;
        i++;
      }
      // C23 allows any code point; C11 none below U+00A0 but $ @ and `
      if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF) ||
          (!c->c23 && cp < 0xA0 && cp != '$' && cp != '@' && cp != '`')) {
        lit_error(st, LIT_ERR_UCN, esc);
        return;
      }
      if (is_char && lit_char_range(enc, width, cp)) {
        lit_error(st, LIT_ERR_CHAR_RANGE, esc);
        return;
      }
      lit_put_code_point(out, width, cp);
      continue;
    }
    default:
      if (e >= '0' && e <= '7') {
        v = e - '0';
        for (u32 k = 0; k < 2 && i < len && s[i] >= '0' && s[i] <= '7'; k++) {
          v = v * 8 + (s[i] - '0');
          i++;
        }
        if (v > max) {
          lit_error(st, LIT_ERR_ESCAPE_RANGE, esc);
          return;
        }
      } else {
        st->warnings |= LIT_WARN_UNKNOWN_ESCAPE;
        v = e;
      }
      break;
    }
    lit_put(out, width, (u32)v);
  }
}

// Reads unit k of width bytes from data
static u32 lit_unit(const u8 *data, u32 width, u32 k) {
  if (width == 1) {
    return data[k];
  }
  if (width == 2) {
    u16 v;
    memcpy(&v, data + (u64)k * 2, 2);
    return v;
  }
  u32 v;
  memcpy(&v, data + (u64)k * 4, 4);
  return v;
}

typedef struct {
  u8 encoding; // LitEncoding
  i64 value;   // in the constant's type: int for a plain one
  LitStatus status;
} LitChar;

// The value of the character constant s[0..len). scratch holds its units.
void lit_char(const u8 *s, u32 len, const LitConfig *c, Buf *scratch,
              LitChar *out) {
  memset(out, 0, sizeof(*out));
  LitStatus *st = &out->status;
  LitEncoding enc;
  u32 pre = lit_prefix(s, len, &enc);
  u32 width = lit_width(enc, c);
  out->encoding = (u8)enc;
  BufReset(scratch);
  lit_decode(s + pre + 1, len - pre - 2, pre + 1, enc, width, true, c, scratch,
             st);
  if (st->error != LIT_OK) {
    return;
  }
  u32 n = (u32)(scratch->len / width);
  if (n == 0) {
    lit_error(st, LIT_ERR_EMPTY_CHAR, pre);
    return;
  }
  if (enc == LIT_ENC_PLAIN) {
    if (n == 1) {
      u8 b = scratch->data[0];
      out->value = c->char_signed ? (i64)(i8)b : (i64)b;
      return;
    }
    // GCC's and Clang's value: the bytes as a big-endian int, of which the
    // last 4 bytes remain
    st->warnings |= LIT_WARN_MULTICHAR;
    if (n > 4) {
      st->warnings |= LIT_WARN_CHAR_TOO_LONG;
    }
    u32 v = 0;
    for (u32 k = 0; k < n; k++) {
      v = v << 8 | scratch->data[k];
    }
    out->value = (i32)v;
    return;
  }
  if (n > 1) {
    lit_error(st, LIT_ERR_CHAR_TOO_LONG, pre);
    return;
  }
  u32 u = lit_unit(scratch->data, width, 0);
  if (enc == LIT_ENC_WIDE && c->wchar_signed) {
    out->value = width == 4 ? (i64)(i32)u : (i64)(i16)u;
  } else {
    out->value = u;
  }
}

typedef struct {
  u8 encoding;    // LitEncoding
  u8 width;       // bytes in one code unit
  u32 units;      // code units, the terminating zero included
  u32 error_part; // which spelling holds the error
  LitStatus status;
} LitString;

// Joins adjacent string literals, phase 6, and converts them, phase 5:
// appends the code units of parts[0..count), spellings as internal strings,
// to out, then a zero unit. A part without a prefix takes the others'; parts
// with different prefixes are an error, as in GCC and Clang.
void lit_string(const u8 *const *parts, u32 count, const LitConfig *c,
                Buf *out, LitString *v) {
  memset(v, 0, sizeof(*v));
  LitStatus *st = &v->status;
  LitEncoding enc = LIT_ENC_PLAIN;
  for (u32 k = 0; k < count; k++) {
    LitEncoding e;
    lit_prefix(parts[k], StrLen(parts[k]), &e);
    if (e == LIT_ENC_PLAIN) {
      continue;
    }
    if (enc == LIT_ENC_PLAIN) {
      enc = e;
    } else if (e != enc) {
      lit_error(st, LIT_ERR_CONCAT, 0);
      v->error_part = k;
      return;
    }
  }
  u32 width = lit_width(enc, c);
  u64 start = out->len;
  for (u32 k = 0; k < count; k++) {
    u32 len = StrLen(parts[k]);
    LitEncoding e;
    u32 pre = lit_prefix(parts[k], len, &e);
    lit_decode(parts[k] + pre + 1, len - pre - 2, pre + 1, enc, width, false,
               c, out, st);
    if (st->error != LIT_OK) {
      v->error_part = k;
      return;
    }
  }
  lit_put(out, width, 0);
  v->encoding = (u8)enc;
  v->width = (u8)width;
  v->units = (u32)((out->len - start) / width);
}

// --------------------------------------
// Spellings and positions

// The spelling of token i, as phases 1 and 2 leave it, which # stringizes:
// the bytes at the result, *len of them. Identifiers written with universal
// character names keep them as written.
const u8 *lex_spelling(const LexedFile *f, const IdentTable *idents, u32 i,
                       u32 *len) {
  u8 kind = f->kinds[i] & TOK_KIND_MASK;
  u32 payload = f->payloads[i];
  if (kind == TOK_IDENT) {
    // Few files have any, so the search is usually over nothing
    u32 lo = 0, hi = f->spelled_count;
    while (lo < hi) {
      u32 mid = (lo + hi) / 2;
      if (f->spelled[mid].token < i) {
        lo = mid + 1;
      } else if (f->spelled[mid].token > i) {
        hi = mid;
      } else {
        const u8 *sp = f->literals + f->spelled[mid].literal;
        *len = StrLen(sp);
        return sp;
      }
    }
    const u8 *name = ident_name(idents, payload);
    *len = StrLen(name);
    return name;
  }
  if (kind >= TOK_LBRACKET) {
    const char *sp =
        payload == 1 ? lex_digraph_spelling(kind) : TOK_SPELLINGS[kind];
    *len = (u32)strlen(sp);
    return (const u8 *)sp;
  }
  const u8 *sp = f->literals + payload;
  *len = StrLen(sp);
  return sp;
}

// The 1-based line and column of a file offset
static void lex_line_col(const LexedFile *f, u32 offset, u32 *line, u32 *col) {
  u32 lo = 0, hi = f->line_count;
  while (hi - lo > 1) {
    u32 mid = (lo + hi) / 2;
    if (f->line_starts[mid] <= offset) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  *line = lo + 1;
  *col = offset - f->line_starts[lo] + 1;
}

// --------------------------------------
// Dumping
//
// One line per token: line:column, kind, flags (B for the first token of a
// line, S for one after whitespace, - for neither) and spelling. Control bytes
// in a spelling are written as \xNN, so each token stays on one line. The
// file's diagnostics follow, one per line.

static void lex_dump_spelling(Buf *out, const u8 *s, u32 len) {
  for (u32 i = 0; i < len; i++) {
    u8 c = s[i];
    if (c < 0x20 || c == 0x7F) {
      char esc[5];
      snprintf(esc, sizeof(esc), "\\x%02x", c);
      BufAppend(out, esc, 4);
    } else {
      BufAppend(out, &c, 1);
    }
  }
}

static void lex_dump_head(Buf *out, const LexedFile *f, u32 i,
                          const char *kind) {
  u32 line, col;
  lex_line_col(f, f->offsets[i], &line, &col);
  u8 flags = f->kinds[i];
  char head[96];
  int n = snprintf(head, sizeof(head), "%u:%u %s %s%s ", line, col, kind,
                   (flags & TOK_BOL) ? "B" : "",
                   (flags & TOK_SPACE) ? "S" : ((flags & TOK_BOL) ? "" : "-"));
  BufAppend(out, head, (u64)n);
}

static void lex_dump_diags(const LexedFile *f, Buf *out) {
  for (u32 i = 0; i < f->diag_count; i++) {
    const LexDiag *d = &f->diags[i];
    u32 line, col;
    lex_line_col(f, d->offset, &line, &col);
    char text[128];
    int n;
    switch (d->code) {
    case LEX_DIAG_STRAY:
    case LEX_DIAG_INVALID_UTF8:
      n = snprintf(text, sizeof(text), "%u:%u diag %s 0x%02x\n", line, col,
                   LEX_DIAG_NAMES[d->code], d->arg);
      break;
    case LEX_DIAG_IDENT_CHAR:
    case LEX_DIAG_IDENT_START:
      n = snprintf(text, sizeof(text), "%u:%u diag %s U+%04X\n", line, col,
                   LEX_DIAG_NAMES[d->code], d->arg);
      break;
    case LEX_DIAG_NULL:
      n = snprintf(text, sizeof(text), "%u:%u diag %s %u\n", line, col,
                   LEX_DIAG_NAMES[d->code], d->arg);
      break;
    default:
      n = snprintf(text, sizeof(text), "%u:%u diag %s\n", line, col,
                   LEX_DIAG_NAMES[d->code]);
      break;
    }
    BufAppend(out, text, (u64)n);
  }
}

void lex_dump(const LexedFile *f, const IdentTable *idents, Buf *out) {
  for (u32 i = 0; i < f->token_count; i++) {
    lex_dump_head(out, f, i, lex_kind_name(f->kinds[i] & TOK_KIND_MASK));
    u32 len;
    const u8 *sp = lex_spelling(f, idents, i, &len);
    lex_dump_spelling(out, sp, len);
    BufAppend(out, "\n", 1);
  }
  lex_dump_diags(f, out);
}

// Appends " name=a,b" for the bits of mask, if any are set
static void lex_dump_bits(Buf *out, const char *name, u32 mask,
                          const char *const *names, u32 count) {
  if (mask == 0) {
    return;
  }
  BufAppend(out, " ", 1);
  BufAppend(out, name, strlen(name));
  BufAppend(out, "=", 1);
  bool first = true;
  for (u32 b = 0; b < count; b++) {
    if (mask & (1u << b)) {
      if (!first) {
        BufAppend(out, ",", 1);
      }
      BufAppend(out, names[b], strlen(names[b]));
      first = false;
    }
  }
}

static void lex_dump_status(Buf *out, const LitStatus *st, i64 part) {
  if (st->error != LIT_OK) {
    char text[96];
    int n = part >= 0 ? snprintf(text, sizeof(text), " error=%s@%lld:%u",
                                 LIT_ERROR_NAMES[st->error], (long long)part,
                                 st->error_at)
                      : snprintf(text, sizeof(text), " error=%s@%u",
                                 LIT_ERROR_NAMES[st->error], st->error_at);
    BufAppend(out, text, (u64)n);
  }
  lex_dump_bits(out, "warn", st->warnings, LIT_WARN_NAMES,
                LEX_COUNT(LIT_WARN_NAMES));
  lex_dump_bits(out, "uses", st->uses, LIT_USES_NAMES,
                LEX_COUNT(LIT_USES_NAMES));
}

// Dumps the tokens as the parser will get them, phases 5 to 7 done: keywords
// told from identifiers, the values of numbers and character constants, and
// adjacent string literals joined, with what each found wrong. The lines are
// -dump-raw-tokens' lines, then " | " and the value. Until there is a
// preprocessor, phase 4 is skipped: directives and macros stay as tokens.
void lex_dump_tokens(const LexedFile *f, const IdentTable *idents,
                     const KeywordTable *kw, const LitConfig *lc,
                     Buf *scratch, Buf *out) {
  char text[128];
  int n;
  for (u32 i = 0; i < f->token_count; i++) {
    u8 kind = f->kinds[i] & TOK_KIND_MASK;
    u32 payload = f->payloads[i];
    u32 len;
    const u8 *sp = lex_spelling(f, idents, i, &len);

    if (kind == TOK_IDENT && payload < ID_KEYWORD_END &&
        kw->of[payload] != KW_NONE) {
      lex_dump_head(out, f, i, "keyword");
      lex_dump_spelling(out, sp, len);
      if (kw->of[payload] != payload) {
        BufAppend(out, " | ", 3);
        const char *canonical = IDENT_PREDEFINED_NAMES[kw->of[payload]];
        BufAppend(out, canonical, strlen(canonical));
      }
    } else if (kind == TOK_NUMBER) {
      lex_dump_head(out, f, i, "number");
      lex_dump_spelling(out, sp, len);
      LitNumber num;
      lit_number(sp, len, scratch, &num);
      if (num.status.error != LIT_OK) {
        BufAppend(out, " |", 2);
      } else if (num.kind == LIT_INT) {
        n = snprintf(text, sizeof(text), " | int base=%u value=%llu",
                     num.base, (unsigned long long)num.value);
        BufAppend(out, text, (u64)n);
      } else {
        n = snprintf(text, sizeof(text), " | float base=%u value=%.17g",
                     num.base, num.fvalue);
        BufAppend(out, text, (u64)n);
      }
      lex_dump_bits(out, "suffix", num.suffix, LIT_SUFFIX_NAMES,
                    LEX_COUNT(LIT_SUFFIX_NAMES));
      lex_dump_status(out, &num.status, -1);
    } else if (kind == TOK_CHAR) {
      lex_dump_head(out, f, i, "char");
      lex_dump_spelling(out, sp, len);
      LitChar ch;
      lit_char(sp, len, lc, scratch, &ch);
      if (ch.status.error != LIT_OK) {
        BufAppend(out, " |", 2);
      } else {
        n = snprintf(text, sizeof(text), " | %s value=%lld",
                     LIT_ENC_NAMES[ch.encoding], (long long)ch.value);
        BufAppend(out, text, (u64)n);
      }
      lex_dump_status(out, &ch.status, -1);
    } else if (kind == TOK_STRING) {
      // The run of adjacent strings, joined
      u32 end = i;
      while (end < f->token_count &&
             (f->kinds[end] & TOK_KIND_MASK) == TOK_STRING) {
        end++;
      }
      u32 count = end - i;
      lex_dump_head(out, f, i, "string");
      BufReset(scratch);
      const u8 **parts =
          (const u8 **)BufExtend(scratch, (u64)count * sizeof(u8 *));
      for (u32 k = 0; k < count; k++) {
        parts[k] = f->literals + f->payloads[i + k];
        if (k > 0) {
          BufAppend(out, " ", 1);
        }
        lex_dump_spelling(out, parts[k], StrLen(parts[k]));
      }
      // The units go after the part pointers, which stay put: a Buf never
      // moves
      u64 units_at = scratch->len;
      LitString str;
      lit_string(parts, count, lc, scratch, &str);
      if (str.status.error != LIT_OK) {
        BufAppend(out, " |", 2);
      } else {
        n = snprintf(text, sizeof(text), " | %s units=%u data=",
                     LIT_ENC_NAMES[str.encoding], str.units);
        BufAppend(out, text, (u64)n);
        for (u32 k = 0; k < str.units; k++) {
          u32 u = lit_unit(scratch->data + units_at, str.width, k);
          n = snprintf(text, sizeof(text), "%s%0*x", k > 0 ? " " : "",
                       (int)str.width * 2, u);
          BufAppend(out, text, (u64)n);
        }
      }
      lex_dump_status(out, &str.status, str.error_part);
      i = end - 1;
    } else {
      lex_dump_head(out, f, i, lex_kind_name(kind));
      lex_dump_spelling(out, sp, len);
    }
    BufAppend(out, "\n", 1);
  }
  lex_dump_diags(f, out);
}
