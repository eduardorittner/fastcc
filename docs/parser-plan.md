# Parser plan: syntax-only parity

This plan covers the first half of the frontend in VISION.md: parsing, name resolution and type checking, with no IR yet. It builds on VISION.md's "Frontend: parsing straight to IR" and "Types and target description" sections and fills in what they leave open.

## Goal and exit test

`fastcc -fsyntax-only` agrees with `clang -fsyntax-only` over the reference corpus, run with the same flags as the `-E` sweep:

- the same exit status;
- errors at the same locations, with the same severity;
- every type's size, alignment and field offsets equal to Clang's.

Diagnostic text is our own. Matching Clang's wording costs a lot and buys little; locations and severities are what tools and people act on.

Speed: Clang takes 133 ms for `-E` on `sqlite3.c` and 313 ms for `-fsyntax-only`, so its parsing and checking take about 180 ms. The exit test requires `fastcc -fsyntax-only` to be faster than Clang's; the aim is under 60 ms with a warm server.

Syntax-only parity comes before VISION.md's first milestone, a thin slice from source to a signed executable, because even hello world needs all of `<stdio.h>` to parse: declarations, attributes, records, enums, and the bodies of `static inline` functions with their statements and expressions. IR and the debug backend follow this plan.

## Status

The exit test is met.

- **Corpus.** 3786 of the 3789 files agree with Clang on exit status and on every error's location and severity. In the other three, Clang's errors come from its own x86 headers (`intrin.h`, `nmmintrin.h`, `immintrin.h`) at paths inside Clang's installation, which fastcc cannot report.
- **Layout.** Clang and fastcc agree on 6533 sizes, alignments and field offsets: every complete record and typedef in 46 SDK headers, `<arm_neon.h>` included. The exception is the FP8 types (`mfloat8*`, `fpm_t`), which fastcc does not have yet.
- **Speed.** `sqlite3.c` takes 41.5 ms with a warm server and 76 ms with no cache, against Clang's 311 ms.
- **Tests.** `tests/parse/` holds the hand-written error tests. `tests/parse.sh FASTCC --clang` checks them against Clang.

Clang's typo correction is matched: what it looks for depends on where the name is, at most 50 corrections per file. `<arm_neon.h>` and `<arm_acle.h>` are built in. `tools/neon.c` generates them, as prototypes, from Clang's own headers.

## Data structures

### Token feed

The parser pulls preprocessed tokens from `pp_next` into a token window in the declaration arena.

- Identifiers below `ID_KEYWORD_END` are mapped through the dialect's `KeywordTable` as they arrive, one load each, and become keyword tokens carrying the canonical keyword id.
- The parser rewinds only to a mark it has set. The window keeps tokens back to the oldest live mark, so a large static table is parsed in constant memory.
- C needs one token of lookahead, and two for `name :` labels. The window gives both.

### Name bindings

- Each namespace is a flat `u32` array indexed by identifier id: one for ordinary identifiers, one for tags. Each is reserved for the whole identifier space and committed as it is touched. Identifier ids cluster low, since headers are seen first.
- An entry is the index of a 16-byte declaration record: kind, type id, storage and linkage, the scope it belongs to, and the binding it shadows.
- A scope is a range of an undo log of (identifier, previous binding) pairs. Leaving a scope restores them. The file scope's range is walked at the end of the translation unit, which clears the table without a memset.
- Labels have one table per function, cleared when the function ends.
- Struct and union members are found in the record's field range: linearly when there are few, through a small hash when there are many.

### Types

As VISION.md specifies: 32-bit ids with the qualifiers in their low bits, 16-byte type records and 16-byte field records.

- Pointer, array and function types are interned in one hash keyed by (kind, base, extra).
- Records and enums are nominal. A forward declaration creates the id, and the definition completes it in place.
- A function type's parameters are a range in a flat `u32` array, with prototyped and variadic flags.
- The basic types have fixed ids, so `int` needs no lookup.
- Compatibility, composite types, the integer promotions and the usual arithmetic conversions are functions over type ids.

### Target data model

A `Target` struct holds the arm64 macOS data model: sizes and alignments, signed `char`, `long double` as the 8-byte double, the `wchar_t` and `size_t` types, and the bit-field layout rules (AAPCS64, with `packed`, `aligned` and `#pragma pack`). A record's layout is computed when it is completed and stored in its fields.

### Declarators

- Declaration specifiers are collected into a `DeclSpec`: base type, storage class, function specifiers, alignment and attributes.
- A declarator is parsed into a small stack of derivations (a pointer with its qualifiers, an array with its size, a function with its parameter range), which is then applied in reverse to the base type. This handles inside-out declarators without a tree.
- Abstract declarators, for casts, `sizeof` and parameters, use the same code with the name optional.

### Attributes

One `AttrSet` per declaration or type: a bitmask for the attributes that are flags, and slots for those with values (`aligned`, `visibility`, `section`, the `__asm__` label, `cleanup`, the `constructor` priority). It is filled the same way wherever attributes can appear. Availability and nullability annotations are parsed and dropped. Unknown attributes get Clang's warning.

### Expression operands

VISION.md's 16-byte operand: a type id (4 bytes), a kind (1), flags (1), bit-field width and offset (2), and a 64-bit payload.

- Kinds: runtime value, lvalue, integer constant, arithmetic constant, address constant (a symbol plus an offset), function designator, bit-field.
- The payload is a constant's value, an address constant's symbol and offset, or later an IR value.
- Under this plan, runtime operands carry only their type. In the IR milestone the same functions emit instructions for runtime operands, so nothing is rewritten.

### Literals

- Integers: the value and suffix, given a type by C's rules.
- Floating constants: the compiler's own correctly rounded decimal and hexadecimal conversion, as VISION.md's host-independence rule requires.
- Character constants and strings: every encoding prefix, concatenation of adjacent literals, and conversion to UTF-16 and UTF-32.

## Work items

Before the parser:

- **0a.** Pass `#pragma pack` and the other pragmas the parser acts on through to it as tokens. Layout parity needs `pack`.
- **0b.** Read input from stdin and from `/dev/null`.

The parser:

1. **Token feed and literals.** The window and its marks, keyword mapping, literal decoding.
2. **Types and target.** The type table and interning, records and their layout, enums, function types, compatibility and composite types, conversions.
3. **Declarations.** Specifiers, declarators and type names, attributes and `__asm__` labels, K&R definitions, `_Static_assert`; scopes, bindings and typedef names; tags (forward declarations, redefinitions, scope); redeclaration merging, storage classes and linkage, tentative definitions; initializers checked with designators, brace elision and array sizes taken from the initializer.
4. **Expressions.** Precedence climbing, operands, lvalue rules and implicit conversions with their diagnostics; constant folding of integer, arithmetic and address constants; `sizeof`, `_Alignof`, `typeof`, `__auto_type`, `_Generic`, compound literals, statement expressions, the conditional operator's type rules.
5. **Builtins.** A signature table for the `__builtin_*` functions the SDK and the corpus use, measured first, and parsing of the special ones: `__builtin_offsetof`, `__builtin_types_compatible_p`, `__builtin_choose_expr`, `__builtin_constant_p`, `__builtin_va_arg`, checked arithmetic.
6. **Statements.** Every statement form; labels and `goto`, with forward gotos resolved at the end of the function; computed goto; `switch` checks (duplicate cases, case ranges); `break` and `continue` context; `return` type checks. Inline assembly is parsed, and rejected only when code generation reaches it.
7. **Diagnostics and recovery.** Clang's `file:line:col: error:` format, with the include stack and "expanded from macro" notes; recovery by skipping to `;` or the matching `}`, with an error limit; `-W` flags mapped to the warnings emitted, starting with those Clang gives by default on valid code.
8. **Driver.** A `-fsyntax-only` job, in-process and through the server, and a parse stage in `--fastcc-time`.
9. **Parity harness.**
   - A corpus sweep comparing exit status and error locations and severities with Clang.
   - Generated layout tests: for every record and typedef reachable from the SDK headers, `_Static_assert`s of their size, alignment and field offsets with Clang's values. Both compilers must accept the file, so the test checks itself.
   - Generated constant-folding tests in the same style.
   - Hand-written error tests in `tests/parse/`, like the preprocessor's.
10. **Robustness.** Mutation fuzzing of corpus inputs under ASan and UBSan; any crash is a bug.

Items 1 and 2 are tested through the generated layout tests as soon as declarations parse. Items 3 to 6 grow together, in the order the SDK headers need them.

The parser goes in two new files of the unity build: `src/types.c` for types and the target, `src/parse.c` for the rest.
