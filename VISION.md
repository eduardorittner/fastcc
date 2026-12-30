# Fast C compiler: architecture design

Dec 28, 2026 · Eduardo Rittner Coelho

## Summary

The compiler takes C sources and writes Mach-O object files or a signed arm64 Mach-O executable, acting as build driver, compiler and linker. Every invocation hands its work to a shared compile server, so a header is processed once per build however many invocations include it. It is written in C. Correctness comes first, compile speed second, and generated-code quality third.

| Area | Decision |
| --- | --- |
| First target | arm64 macOS, Mach-O executables |
| Driver | Clang and GCC command lines; `cc -c` per file, as build systems call it, is the main path; compiling and linking in one invocation needs no object files; no external tools |
| Compile server | Every invocation is a client of an auto-started server that shares token buffers and header state across invocations; without it, the invocation compiles in-process |
| Language | C89 through C23, strict and GNU modes, plus the Clang and GNU extensions that Apple SDK headers and real projects use |
| Frontend | Integrated preprocessor; the parser type-checks and emits IR directly, with no AST |
| IR | One flat, memory-form IR per function for the frontend and debug backend; the release pipeline translates it into an SSA optimiser IR, then into machine IR |
| Memory | Reserved virtual arenas, 32-bit indices instead of pointers, fixed limits that fail with a diagnostic |
| Streaming | The unit of work is one top-level declaration; its tokens and IR are freed once its code is emitted |
| Release code | Reasonable and slower than Clang at first; the optimiser grows after the rest is complete |
| Endgame | A second target and the Linux kernel, which add inline assembly, ELF and software floating point |

## Goals and non-goals

Goals, in priority order:

1. **Correctness.** Any program Clang and GCC both accept compiles and behaves the same. Undefined behaviour is not exploited: signed overflow wraps and type-based aliasing is not assumed.
2. **Compile speed.** Debug builds are the fast path. Most of the gain comes from doing work once per build instead of once per file: the compile server shares header work across every invocation a build system makes. Cold work stays fast too, because every cache miss and every build without the server runs it.
3. **Cross-compilation.** Any host builds for any supported target. No behaviour depends on the host.
4. **Several configurations in one run.** Debug and release, or several C dialects, share as much work as their inputs allow.
5. **Reasonable release code.** A compact optimiser now, with room to grow. The target is code that runs less than 10 times slower than Clang’s optimised output.

Not goals for the first target:

- Matching Clang `-O2` code quality.
- Inline assembly and the Linux kernel. Both are designed for and built later.
- Objective-C, C++, and Clang blocks.
- Parity with Clang and GCC warnings. Errors must be accurate; most warning flags are accepted and ignored.
- Features only one of the two compilers accepts, such as GCC nested functions.

## Design principles

These are guiding ideas, not hard rules. Where one conflicts with compiling real code, real code wins.

- **No allocator on hot paths.** All memory comes from arenas reserved at startup. Freeing is moving a cursor back.
- **Indices, not pointers.** Every structure is a flat array addressed by 32-bit index. Data is half the size, has no pointer chasing, and can be copied or hashed as bytes.
- Records fit cache lines. A record stored in an array is 8 or 16 bytes, so none straddles a 64-byte line. Data that does not fit those sizes is stored as parallel arrays instead.
- **Fixed limits, generous and explicit.** Every limit lives in one table. Exceeding one produces a diagnostic that names it, never a crash.
- **Streaming.** The compiler holds one top-level declaration at a time in full detail. What persists is small: declarations, types, and finished machine code.
- **Do work once per build.** Files are read and lexed once and shared across invocations, translation units, configurations and threads.
- **Caches are correct or miss.** Every product that can be cached is a pure function of inputs that are recorded and hashed. An entry is valid or absent, never stale.
- **Deterministic output.** The output is byte-identical for any thread count, any order of requests to the server, with or without the server, and on any host.
- **Targets are data.** Sizes, layout rules and calling conventions come from a target description, never from the host compiler.

## Pipeline overview

Source flows through the frontend one top-level declaration at a time, and only finished output chunks survive until link.

```
Shared by the compile server across invocations: per-file token buffers,
the identifier table and prefix snapshots, built once and read by every job
        │ tokens
        ▼
┌ One job per source file and configuration, on a worker thread ────────┐
│                                                                       │
│  Preprocessor            expands macros and includes into a token     │
│        │                 window                                       │
│        ▼                                                              │
│  Parser and type checker checks each declaration and emits IR, with   │
│        │                 no syntax tree                               │
│        ▼                                                              │
│  Function IR             flat arrays, locals in memory, freed after   │
│        │                 code is emitted                              │
│        ├──────────────────────────────┐                               │
│        ▼                              ▼                               │
│  Debug backend                  Release pipeline                      │
│  one pass, straight to arm64;   optimiser IR (SSA), machine IR,       │
│  locals stay in stack slots     register allocation                   │
│        └──────────────┬───────────────┘                               │
│                       ▼                                               │
│  Output chunks        machine code, data, relocations, symbols and    │
│                       debug records, kept until link                  │
└───────────────────────┼───────────────────────────────────────────────┘
                        │ chunks from every job
                        ▼
┌ Once per configuration, after all jobs finish ────────────────────────┐
│  Linker            resolves symbols, lays out sections, patches code  │
│        ▼                                                              │
│  Mach-O writer     segments, fixups, unwind info, ad-hoc signature    │
│        ▼                                                              │
│  Signed executable, plus a .dSYM bundle when debug info is requested  │
└───────────────────────────────────────────────────────────────────────┘
```

The two backends are alternatives or run together, depending on the configurations requested. Everything inside the job box is released when the job ends, except its output chunks.

## Driver, jobs and configurations

The driver turns a command line into jobs and hands them to the compile server, which runs them on a fixed pool of worker threads.

- A **configuration** is a tuple: target, C dialect, macro definitions, optimisation level.
- A **job** is one source file under one configuration. Each job runs start to finish on one worker, which owns its arenas.
- A job produces output chunks: machine code, data, relocations, symbol definitions and debug records.

Build systems call a C compiler once per source file with `-c`, many invocations in parallel, then once more to link. That is the main path. An invocation is one of two kinds:

- **Compile only**, `cc -c a.c -o a.o`: each source file is a job, and its chunks are written as a Mach-O object file.
- **Compile and link**, `cc a.c b.o -o app`: source files become jobs, object files are read back into chunks, and the linker runs once per configuration. With only source files, no object file touches the disk.

Output chunks and a Mach-O object file hold the same data. Writing an object file saves the chunks and reading one rebuilds them, so the linker does not know which way its input arrived.

An invocation has four phases:

1. Read the command line or compilation database, locate headers and library stubs, and create the job list.
2. Run jobs in parallel.
3. With compile only, write one object file per job. Otherwise link each configuration: resolve symbols, lay out the image, patch relocations.
4. Write the executable and its code signature.

The compiler also reads a compilation database, `compile_commands.json`. This is the standard JSON file that CMake, Meson and Ninja emit, listing every source file with its compiler flags. It holds no link step, so what to link comes from the command line. There is no custom manifest format.

The command line follows Clang and GCC syntax. Unknown warning flags are accepted and ignored. Unknown flags that change code generation are errors, so a build never silently differs from what was asked. Many projects pass some of these flags on every build, so flags whose meaning the compiler already provides are accepted: `-fwrapv`, `-fno-strict-aliasing`, `-fno-omit-frame-pointer`, `-fPIC` and `-ffunction-sections`, among others. They live in one table beside the limits, each with the reason it already holds.

Jobs within one invocation are numbered in command-line order, and every ordering decision inside the invocation uses that number. Separate invocations reach the server in no fixed order, so nothing in the output depends on which one arrived first.

## Compile server

Every invocation is a client of one compile server. The server runs each request as a job and keeps what it learned about files and headers for later requests, so a header is processed once per build instead of once per translation unit. The cache is always on and belongs to the compiler; it does not depend on what the build system does.

### Starting and connecting

- Each invocation tries to bind a Unix socket in `$TMPDIR`, one per user and per compiler binary hash. Binding is atomic, so when a build system starts many invocations at once, exactly one wins. It forks the server and then connects like the rest.
- The server detaches fully: a new session, and every inherited file descriptor closed. Make and Ninja never wait on it.
- A request carries the arguments, the working directory and the environment variables that affect output, such as `SDKROOT`, `MACOSX_DEPLOYMENT_TARGET` and `SOURCE_DATE_EPOCH`. The server uses no working directory or environment of its own.
- The server writes the outputs, streams diagnostics to the client's standard error and returns the exit status. Requests beyond the worker count wait in a queue.
- The server exits after an idle timeout.
- When the socket cannot be bound or reached, for example inside a build sandbox, the invocation compiles in-process. That is the same code with one client and empty caches, so a build always works without the server.

### What is shared

A header can mean different things in different translation units. Its tokens never change, but what it expands to depends on the macros defined before it, the include paths, and the declarations already made. Sharing is split by what each product depends on:

| Product | Depends on | Shared as |
| --- | --- | --- |
| File contents and raw tokens | File contents, dialect class | Per-file token buffers, keyed by content hash and dialect class |
| Macro, type and declaration state of a translation unit | The exact top-level tokens so far, the configuration, the directory of the main file | Prefix snapshots |

**Prefix snapshots.** The state of a translation unit after a sequence of top-level directives depends only on that sequence, the configuration and the main file's directory, which decides where quoted includes resolve. The server keeps a trie of snapshots taken after each top-level `#include`, keyed by those inputs. A new job starts from a copy of the deepest matching snapshot and skips every header before it. Large C projects make this common by requiring one umbrella header first: `git-compat-util.h`, `postgres.h`, `sqliteInt.h`, `Python.h`.

- A snapshot is a copy of the used part of the translation-unit arena's ranges, plus the per-worker identifier slots the job touched, which every job already records. Indices instead of pointers make the copy a byte copy.
- A snapshot also stores what processing its headers produced besides state: diagnostics, which are replayed to the client, and the header list for `-MD` dependency files.
- The prefix stops at anything that depends on more than its own tokens: `__FILE__` or `#line` in the main file, `__BASE_FILE__`, `__TIMESTAMP__`, and `__DATE__` or `__TIME__` unless `SOURCE_DATE_EPOCH` is set. `__COUNTER__` is safe, since the snapshot copies its value.
- When a job needs a token buffer or snapshot that another job is still building, it waits for it instead of building it again.

Replaying a header's macro expansion in each new context is not used. It would be valid only if every macro lookup the header made, including the lookups that found no macro, gave the same answer, and it saves preprocessing but not parsing.

A later addition caches machine code by function IR hash, which the position-independent IR allows.

### Invalidation

The server cannot see where one build ends and the next begins, so every entry is checked when it is used.

- **Every file is checked on every request.** When a request starts, the server `stat`s each file it will use from the cache and compares a fingerprint of device, inode, size, modification time and change time with the one recorded when the file was read. A file whose fingerprint differs is read and hashed again. The change time is in the fingerprint because programs can set a modification time but not a change time.
- **Checks are cheap.** A warm `stat` costs about 2 µs on macOS. A C translation unit uses 90 to 300 headers, and up to about 800 with a large framework such as Carbon, so checking costs 0.2 to 2 ms per request. The bundled headers are embedded in the compiler binary and are never checked.
- **Recently changed files are rechecked by content.** Filesystem timestamps are coarse: whole seconds on HFS+, a clock tick on Linux. Two writes within one tick can leave the same fingerprint. If a file's modification or change time is within one timestamp step of the moment the server read it, the entry is marked racy, and its next use hashes the contents instead of trusting the fingerprint. Once the timestamps are safely in the past, one last hash clears the mark. Git handles its index the same way.
- **A file that changes during a read is read again.** The server compares the fingerprint before and after reading and retries if they differ.
- **Include directories are checked the same way.** Adding or removing a file changes a directory's modification time, so each cached directory listing carries its directory's fingerprint. A header created earlier on the search path changes where an existing `#include` resolves, and the directory check catches it.
- **Remote filesystems are hashed on every use.** NFS, SMB and FUSE can report stale metadata, so for files on them, detected through `statfs`, the server hashes contents on every use instead of trusting the fingerprint.
- **No watchers.** FSEvents delivers events late and can drop them, and inotify can overflow. A request that arrives before the event about an edit would be served stale data, so watchers decide nothing.
- Keys use content hashes, so a file that changes and changes back hits again.

Because an entry is valid or absent, the server gives the same output as a cold build whether or not the build system does its own incremental work.

**A later improvement hides the checks**, if profiles show they matter. A request starts compiling at once from cached data while a validator `stat`s its dependencies in parallel. The header list stored with each prefix snapshot gives most of them up front, and headers found later are checked when they are looked up. The request commits only after every file it used passed a check that started after the request arrived. It writes its object file to a temporary name, renames it into place, and only then sends its buffered diagnostics and exit status. A check that started after arrival can be shared by every request waiting on that file. If a file turns out to be stale, the result is discarded, the entry evicted, and the request run again. The commit rule keeps this exactly as correct as checking first: checks cost CPU time instead of latency, and builds never see stale output. A background scanner without that rule would have the same race as watchers.

### Determinism

Requests arrive in an arbitrary order, so identifier ids and the order in which caches fill differ between builds. No id and no cache order reaches the output: symbols and everything else written out are ordered by name or by job number within the invocation. A build with the server and a build without it produce byte-identical output, and so do builds with requests in any order.

## Memory model and fixed limits

Memory is four kinds of arena, distinguished by lifetime. Each is a large virtual range reserved at startup and committed by the operating system on first touch.

| Arena | Lifetime | Holds |
| --- | --- | --- |
| Server | Server lifetime, with eviction | Per-file token buffers, the identifier table, prefix snapshots |
| Output | One configuration of one invocation, until link or until object files are written | Code and data chunks, relocations, debug records, the global symbol table |
| Translation unit | One job | Macros, types, declarations, scopes, static data under construction |
| Declaration | One top-level declaration | Preprocessed token window, function IR, backend scratch space |

Arenas never move, so indices stay valid and nothing is reallocated. Resetting an arena moves its cursor to the start.

An arena is a group of ranges that share a lifetime. Each array that grows, such as one IR array or the type table, gets its own reserved virtual range, so several arrays grow at once without colliding. Resetting the arena resets every range in it.

Nothing is freed from the middle of an arena. Each allocation goes into the arena whose lifetime matches it, and those lifetimes nest, so freeing is always a reset. Within a declaration, the remaining frees are last in, first out: truncation, scope exit and pass scratch space rewind to a saved cursor.

| Made while compiling a function | Arena |
| --- | --- |
| Machine code, relocations, debug records | Output |
| String literals, static locals’ initial data | Output |
| Struct types defined in the body, the function’s declaration | Translation unit |
| Token window, all three IR forms, register allocator state | Declaration |

When a lifetime is decided only after the data is built, the data is copied out to the longer-lived arena at that point. A small function’s optimised IR is copied into the bounded inline arena this way, and is not kept when that arena is full.

Pages stay committed after a reset, so the next declaration reuses them. After an unusually large function, the pages past a high-water mark are returned with madvise(MADV\_FREE).

The server arena is the one lifetime that does not end at a reset, so it is split into generations. New cache entries go into the newest generation. Under memory pressure the oldest generation is dropped whole, after the entries used since it was created are copied forward. Indices instead of pointers make that copy a byte copy, and nothing is ever freed from the middle.

Peak memory is the server and output arenas, plus one translation-unit arena and one declaration arena per worker. It does not grow with the size of the largest source file, only with the largest single function body, counting only the tokens a rewind can still reach.

### Limits

| Limit | Value | Reason |
| --- | --- | --- |
| Include depth | 200 | Same as GCC and Clang |
| Nesting depth of parentheses, blocks and declarators | 256, configurable | Same default as Clang’s bracket depth |
| Source bytes per translation unit, headers included | 4 GiB | 32-bit source locations |
| Tokens or IR instructions per function | 2^32 | 32-bit indices |
| Distinct identifiers per server | 16 million | Fixed-capacity identifier table; when it fills, the server restarts with empty caches |
| Code size per image | 128 MiB | Range of an arm64 direct call, until the linker inserts range-extension thunks |
| Worker threads | Fixed at startup | Arenas are reserved per worker |

Constructs that are long but not deep, such as a 100,000-term sum or a 10,000-arm `else if` chain, are parsed iteratively and do not count against the nesting limit.

## Source files, lexer and preprocessor

Each file is read and lexed once while the server runs, and the preprocessor streams tokens to the parser with no intermediate text.

### Files and tokens

- A file is read once, keyed by its content hash and checked as described under Compile server, through a 1 MiB window that refills as the lexer advances, so reading a file of any size takes window-sized memory. Zero bytes after the window’s data let the lexer skip bounds checks. A refill keeps the token being scanned, and the window grows only for a token longer than itself.
- The lexer writes a token buffer per file as parallel arrays: kind (1 byte, with the flag bits folded in), source offset (4 bytes) and payload (4 bytes, an identifier id or a literal index). Each array is naturally aligned. The scanner that skips inactive #if blocks reads only the kind array, 64 tokens per cache line.
- Token buffers are shared read-only by every job. They are a cache with a byte budget. A file over budget gets no buffer: it is lexed straight into the preprocessor through its window on each use, so its memory stays window-sized.
- The lexer copies literal text out of the window as it lexes, since a refill moves the window's bytes. Tokens hold offsets and payload indices, never pointers into the window.
- The lexer records the offset of each line start, 4 bytes per line, in the file's record. Line and column come from a binary search in that table.
- Preprocessed tokens in the parser’s token window are 16-byte records: location in the translation unit (4 bytes), payload (4), macro expansion id (4), kind (1), flags (1) and 2 spare bytes. The window holds at most one top-level declaration, so the larger record costs little memory.
- Whitespace, comments and identifiers have vectorised fast paths. Trigraphs and backslash-newline inside a token take a slow path.
- Dialects change tokenisation in a few places: `//` comments, `u""` prefixes, digit separators, hex floats, trigraphs. The lexer flags files that contain any of these. Only flagged files need one buffer per dialect class.

### Identifiers

- One identifier table serves every job the server runs. It is insert-only with fixed capacity, which makes lock-free insertion simple.
- Ids depend on the order in which jobs ran, so no id reaches the output.
- Keywords take the lowest ids, so a keyword test is one comparison.
- State that differs per job, such as an identifier’s macro definition or current declaration, lives in per-worker arrays indexed by identifier id. Each job records what it touched and undoes it at the end.

### Preprocessor

- Macro bodies are compiled at `#define` time: parameter positions and `#` and `##` operands are marked, so expansion is mostly a copy.
- Recursion is prevented with a being-expanded flag per macro and a no-expand bit per token, which gives the standard behaviour without hide sets.
- Include guards and `#pragma once` are detected, so a repeated include does not reopen the file. Include path lookups are cached.
- Inactive `#if` blocks are skipped through a directive index rather than a scanner over raw text. The lexer already marks each `#` that starts a line, so the first time a translation unit skips in a file, the preprocessor lists that file's conditional directives with each one's matching `#elif`, `#else` and `#endif`. Skipping a block is then one jump, and comments and literals are never looked at again. The index depends only on the file's tokens, so it can later be kept with them in the server's cache.
- Literal spellings go into one spelling buffer per translation unit: those of the files' literals, copied as their tokens are read, and those the preprocessor makes, such as stringified arguments, pasted tokens and the values of `__FILE__` and `__LINE__`. A preprocessed token's payload is an offset in that buffer, so tokens stay 16 bytes, mean the same wherever they came from, and never point into a window or an arena that may move.
- Supported beyond the standard: `#include_next`, `__has_include`, `__has_attribute`, `__has_feature`, `__has_builtin`, `__VA_OPT__`, GNU named variadic parameters, `, ## __VA_ARGS__`, `#pragma push_macro`, `__COUNTER__`, `#embed`.
- Pragmas that affect parsing, such as `#pragma pack`, are passed to the parser as tokens.

### Source locations

A location is 32 bits. Each include instance gets a base in the translation unit’s location space, and a token’s location is that base plus its file offset. Line and column are computed only when a diagnostic or line table needs them, from the file's line-start table. A diagnostic that shows the source line re-reads it from the file, since the window may have moved past it. Standard input and pipes cannot be re-read, so for them the lexer keeps the current line's bytes. Tokens from a macro expansion carry the invocation’s location and the macro’s id.

### Predefined macros

On Darwin the compiler presents itself as Clang, because the Apple SDK is only tested with Clang. It defines `__clang__`, `__GNUC__` as 4.2.1, `__APPLE__`, `__arm64__` and `__LP64__`. It leaves `__BLOCKS__` undefined, which removes block declarations from the headers.

## Frontend: parsing straight to IR

The parser resolves names, checks types and emits IR in one pass, with no syntax tree. C allows this because every name is declared before use, so an expression’s type is known as it is parsed.

### Mechanics

- The parser is recursive descent, with precedence climbing for binary operators. Long chains are loops, not recursion.
- Parsing an expression returns a small operand descriptor: a value or an address, its type, and bit-field details. A load is emitted only when the value is needed, so `a[i]` can become a load, a store or an address. The descriptor is at most 16 bytes, so arm64 returns it in two registers.
- The IR builder folds constants as it emits. Array sizes, case labels and enum values come out as constants with no separate evaluator.
- Scopes are a stack of bindings. Entering a scope records the previous binding of each name it declares; leaving restores them.
- Preprocessed tokens for the current top-level declaration stay in a token window. The parser can rewind within it, which replaces most uses of a tree.
- Every rewind starts from a mark the parser sets, and the window drops tokens older than the oldest live mark. A static initialiser sets no marks, so `static const unsigned char blob[] = { ... }` over 50 MB, the most common very large source file, is parsed in constant memory, with its bytes going straight into the output data chunk. `#embed` takes the same path. In a long function, the tokens of finished statements are dropped the same way.

### Constructs that appear to need a tree

| Construct | Mechanism |
| --- | --- |
| `sizeof expr`, `typeof`, unselected `_Generic` arms, `__builtin_choose_expr` | Emit IR, read the type, truncate the IR back to the saved cursor. Variable-length array types are the exception and stay evaluated. |
| Conditional operator, where the first arm may need a conversion found only after the second | Reserve a patchable slot at the end of each arm |
| `for` increment, parsed before the body and run after it | Emit it into its own block; block order in the IR is free |
| `switch`, whose cases are found while parsing the body | Jump to a dispatch block emitted after the body |
| Initialisers with designators, overrides and sizes known only at the end | Static data: a byte buffer plus relocations. Locals: zero-fill, then stores. |
| Locals whose address may be taken later in the function | Every local is a stack slot; the release pipeline promotes them |
| K&R definitions and inside-out declarators | Handled in the declarator parser; parameter types are complete before the body starts |

### Language coverage

The first tier is what Apple SDK headers and common projects need:

- Attributes are always parsed. Those that change code are honoured: `packed`, `aligned`, `noreturn`, `weak`, `visibility`, `section`, `used`, `constructor`, `destructor`, `cleanup`, `always_inline`. Availability and nullability annotations are parsed and ignored.
- `__asm__("name")` symbol renames, `typeof`, `__auto_type`, statement expressions, case ranges, computed goto, zero-length and flexible arrays, `__int128`, `_Complex`, `_Atomic`, thread-local storage.
- The core builtins: variadic arguments, `__builtin_expect`, `__builtin_constant_p`, `__builtin_offsetof`, `__builtin_types_compatible_p`, bit counting and byte swapping, checked arithmetic, memory and string functions, `__atomic_*` and `__sync_*`.

The second tier comes later: inline assembly, vector extensions and `arm_neon.h`, and `_BitInt`.

### Deferred optimisation

Bodies of unused `static inline` functions could be skipped and parsed on first use. Name lookup would then have to ignore declarations made after the function’s position. The saving is small with macOS headers and large with Linux headers, so this waits for the second target.

## Types and target description

Types are 32-bit ids into a flat table, and everything target-specific is read from a target description.

### Types

- A type id carries `const`, `volatile` and `restrict` in its low bits, so qualifying a type allocates nothing.
- Derived types (pointer, array, function) are interned, so structurally equal types share an id.
- Struct and union members live in one flat field array; a record holds a range into it.
- A type record is 16 bytes: kind (1), flags (1), log2 of alignment (1), padding (1), size (4), base type id (4) and an extra word (4) that holds an array length, a field range start or a parameter range.
- A field record is 16 bytes: name id (4), type id (4), byte offset (4), bit offset (1), bit width (1) and flags (2).
- Sizes and offsets of 4 GiB or more are stored out of band, in a side table the record’s field points to.
- Compatibility is a separate check from id equality. C treats incomplete arrays, unprototyped functions and enums as compatible with types that have different ids.
- The type table belongs to the translation unit and is discarded with it.

### Target description

A target is four parts:

| Part | Contents |
| --- | --- |
| Data model | Sizes and alignments, `char` signedness, `wchar_t`, `long double` format, bit-field layout rule, enum representation, predefined macros |
| ABI module | Classifies each argument and return value: which registers, which stack offsets, or indirect |
| Encoder | Instruction encoding and the relocation kinds it produces |
| Image format | Sections, symbol naming, dynamic linking, unwind and debug formats |

### Host independence

- Integer and float literals are parsed by the compiler’s own routines, with correct rounding, not the host C library.
- Float constants are folded in IEEE double arithmetic. This is exact for arm64 macOS, where `long double` is a 64-bit double.
- Targets with 80-bit or 128-bit `long double` need a software floating-point library. That is required before x86-64 or arm64 Linux.

## IR

There are three IR forms, all built per function, stored as parallel arrays with 32-bit indices, and discarded when the function’s code has been emitted. The parser builds the frontend IR, which the debug backend reads directly. The release pipeline translates it into an SSA optimiser IR, then into machine IR.

### Frontend IR layout

| Array | Element | Purpose |
| --- | --- | --- |
| Opcode | 1 byte | Operation |
| Type | 1 byte | Machine-level result type |
| Operands | Two 32-bit fields | Value references, or an immediate, or an index into the extra array |
| Extra | 32-bit words | Variable-length operands: call arguments, switch tables |
| Location | 32 bits | Source location, for line tables and diagnostics |
| Use count and flags | 1 byte each | Maintained by the builder; read by the debug backend |

A value is the index of the instruction that produces it. A basic block is a contiguous range of instructions, in creation order.

### Frontend IR properties

- **Machine-level types only.** Integers of 8 to 128 bits, 32-bit and 64-bit floats, and pointers. Structs and arrays exist only as memory with a size and alignment, moved by copy and fill instructions.
- **Memory form.** Every local is a stack slot accessed by load and store. The frontend never builds SSA, so it needs no knowledge of which locals have their address taken.
- **Append-only.** Instructions are only added at the end. Discarding unevaluated code is truncation. The only in-place edits are the reserved patch slots.
- **Calls are lowered for the ABI.** The frontend asks the target’s ABI module where each argument goes, and the call instruction records it. Backends know nothing about C types.
- **Position-independent.** References are function-relative indices or symbol names. Two functions with the same IR have the same bytes, so IR can be hashed, compared and copied directly.

Global variables are not IR. A static initialiser is evaluated into a data chunk of bytes and relocations.

The IR has a text form with a parser and printer. Backends and optimisation passes are tested from text, independent of the frontend.

### Optimiser IR

The optimiser IR is SSA form for machine-independent optimisation and inlining. It keeps the frontend IR’s data arrays but stores an instruction’s position separately from its data, so passes insert, delete and move instructions in constant time.

- Values have stable ids. Opcode, type and operand arrays are indexed by value id; next, previous and block arrays hold the order. Deleted instructions become tombstones and are compacted between passes.
- Block parameters replace phi instructions. A branch passes arguments to its target block, and the arguments sit in the extra array.
- Def-use information is built on demand, as a compact array of users per value, before the passes that need it. It is not maintained on every edit.
- Dominators are computed with the Cooper–Harvey–Kennedy algorithm over a reverse-postorder array. Loops are found from back edges.

Translation from the frontend IR is one pass using the SSA construction of Braun et al. (2013), which needs no dominance frontiers. A pre-scan marks promotable slots: scalars whose address is used only as the address of a load or store. Small struct slots accessed only at constant field offsets are first split into one slot per field.

### Machine IR

Instruction selection turns the optimiser IR into arm64 instructions on virtual registers, in linear order. Register allocation, peephole rewrites, block ordering and branch fixups run on it before the encoder writes code.

### Why three forms

The frontend IR is built for fast construction: it is append-only and a value is its instruction index. Optimisation needs insertion, join values and def-use walks; adding them to the frontend IR would slow every debug build. A sea-of-nodes IR is not used, because it needs a scheduling pass to produce code and is hard to debug.

## Backends

Two backends read the same function IR. Neither modifies it, so both can run on it at once.

### Debug backend

The debug backend makes one forward pass over the IR and writes arm64 machine code directly into a code chunk.

- Every local stays in its stack slot, which is also what a debugger wants.
- Temporaries live in registers within a basic block. The builder’s use counts tell the backend when a register is free, so no liveness analysis runs.
- A value used outside its defining block is flagged by the builder and given a frame slot.
- Branch targets are patched at the end of the function. References to symbols become relocations.
- There is no assembly text and no separate assembler.

### Release pipeline

The release pipeline reads the function’s frontend IR and runs a fixed sequence of passes:

1. Translate to optimiser IR, splitting small struct slots and promoting scalar stack slots to SSA values in the same pass.
2. Propagate and fold constants; remove dead code; simplify the control-flow graph.
3. Eliminate common subexpressions.
4. Inline small callees.
5. Select instructions into machine IR, combining addressing modes and compare-and-branch patterns.
6. Allocate registers by linear scan on SSA form, rematerialising constants instead of spilling them.
7. Order blocks and emit code.

Inlining keeps the pipeline streaming. Only callees already seen in the translation unit are inlined, and C code normally defines callees first. Small functions keep a copy of their optimised IR in a bounded per-job arena for this purpose, so an inlined body arrives already simplified.

This pipeline is the part expected to grow. Loop optimisations, better register allocation and cross-file inlining are additions to it, not changes to the architecture.

Two goals cap optimisation by design. Signed arithmetic wraps, so an int induction variable cannot be widened to 64 bits outside its loop. Without type-based aliasing, memory disambiguation relies on escape analysis of locals, base-plus-offset reasoning and restrict.

### Shared pieces

Both backends use one arm64 encoder, one relocation format and one frame layout module. A disassembling printer exists for tests and for a `-S` style listing.

## arm64 macOS ABI

Apple’s arm64 ABI differs from the standard Arm procedure call standard in several places, and each must match exactly to call into system libraries.

| Topic | Rule on arm64 macOS |
| --- | --- |
| Data model | 64-bit `long` and pointers; `char` is signed; `long double` is a 64-bit double; `wchar_t` is a signed 32-bit integer |
| Register arguments | Integers and pointers in x0 to x7; floats in v0 to v7 |
| Small aggregates | Up to 16 bytes in one or two integer registers; up to four identical float members in float registers |
| Large aggregates | Passed as a pointer to a copy made by the caller; returned through a buffer whose address is in x8 |
| Variadic arguments | Always on the stack in 8-byte slots, never in registers; `va_list` is a plain pointer |
| Stack arguments | Packed at each argument’s natural alignment, not padded to 8 bytes |
| Narrow arguments | The caller sign- or zero-extends values smaller than 32 bits |
| Reserved registers | x18 is never used; x29 always holds a valid frame record; x16 and x17 are scratch for stubs |
| Stack | 16-byte aligned at all times |
| Symbols | C names get a leading underscore |
| Thread-local variables | Reached through a descriptor and an indirect call |
| Images | Position-independent, 16 KiB pages |

The ABI module is tested by generating functions with random signatures, compiling caller and callee with different compilers, and checking the values received.

## Linker and Mach-O output

The linker is a phase of the compiler. It works on the output chunks in memory and writes the final image directly.

### Inputs

- Code and data chunks, symbol definitions and relocations from every job of the invocation, and from the compiler's own object files read back into chunks.
- Exported symbols of system libraries, read from Apple’s `.tbd` text stubs. `libSystem` is linked by default.
- Mach-O object files from other compilers, which the ABI tests need.
- Later: static archives and dynamic libraries.

### Steps

1. **Resolve.** Definitions go into one global symbol table under C rules for strong, weak and tentative definitions. A name defined nowhere is looked up in the library exports. A name found nowhere is an error that cites a source location using it.
2. **Strip.** Chunks unreachable from `main`, constructors and `used` symbols are dropped. Reachability follows relocations.
3. **Lay out.** Chunks are ordered by job number, then declaration order, and assigned addresses.
4. **Patch.** Relocations are applied. Chunks are independent, so this runs in parallel.
5. **Write.** Segments, load commands and link-edit data are written, then the code signature.

### Design points

- **No size changes after code generation.** Taking a symbol’s address is always a two-instruction sequence, whether the symbol is local or reached through the global offset table. Layout therefore never iterates.
- **Calls to library functions** go through a stub that loads the target from the global offset table.
- Relocation records are 16 bytes: chunk offset (4), symbol id (4), signed addend (4), kind (1) and 3 bytes of padding. Symbol records are 16 bytes: name id, chunk, offset and flags, 4 bytes each.
- **Dynamic linking data** uses chained fixups and an exports trie, the format current Apple linkers produce.
- **Unwind information** is written directly as compact unwind. Every function has a standard frame record, so one encoding covers nearly all of them.
- **Code signature.** arm64 macOS refuses to run unsigned code. The linker writes an ad-hoc signature, which is a SHA-256 hash of each page.
- **No runtime library to ship.** `libSystem` already provides the helper routines the compiler calls, such as 128-bit division.

### Headers the compiler provides

Some standard headers belong to the compiler, not the SDK: `stddef.h`, `stdarg.h`, `stdbool.h`, `float.h`, `limits.h`, `stdalign.h`, `stdatomic.h`, `stdnoreturn.h`, `tgmath.h`, `iso646.h`. They are embedded in the compiler binary.

### Cold path for system headers

Every build without the server, and every cache miss, processes system headers cold, so that path is kept short:

- The bundled headers and the compiler's own headers are lexed when the compiler itself is built. Their token buffers, one per dialect class, are embedded in the binary, so a system header costs no file open and no lexing at run time.
- Each include directory is listed once, and later lookups check a hash set of its names. A header found in the fourth directory on the path costs one lookup, not three failed `stat` calls first.

### System headers and library stubs

The compiler bundles the macOS C library headers and a `libSystem` stub file, the approach Zig takes. A program that uses only the C library cross-compiles from any host with no SDK installed.

Programs that use Apple frameworks need a real SDK. It is found automatically on macOS and passed with `--sysroot` on other hosts.

## Debug info

Debug info is DWARF. Where it goes depends on the kind of invocation.

- **Compile only:** each object file carries its debug chunks in DWARF sections, as Clang's do. The linker writes a debug map into the executable that points at the object files, which is the layout the debugger reads when no `.dSYM` exists.
- **Compile and link:** the compiler has every debug chunk and the final addresses, so it writes a finished `.dSYM` bundle beside the executable. The debugger matches it to the executable by a shared UUID.

- Debug builds describe lines, types, functions and variables. Every variable has a fixed frame offset, so its location is one constant.
- Debug records are produced per function into debug chunks and streamed like code.
- Release builds carry line tables only at first. Tracking variables through optimisation is deferred.
- Without `-g`, no debug records are produced and source locations are kept only for diagnostics.

## Several configurations in one run

Configurations share work down to the point where their inputs differ. A single-configuration build pays nothing for this ability.

| What differs between configurations | What is shared | Frontend cost |
| --- | --- | --- |
| Optimisation level only | Everything up to and including function IR | One pass |
| Macro definitions | File contents and token buffers | One pass per configuration |
| C dialect | File contents; token buffers for files with no dialect-sensitive tokens | One pass per configuration |
| Target | File contents and most token buffers | One pass per configuration |

### Debug and release together

When two configurations differ only in optimisation level, one frontend pass feeds both backends. Each function’s IR goes to the debug backend and the release pipeline before its arena is reset.

This requires the same macro environment in both. In a paired build, `NDEBUG` and `__OPTIMIZE__` are therefore the same for debug and release unless the user sets them per configuration. Setting them per configuration is allowed and costs a second frontend pass.

A later refinement shares the frontend even when macros differ. The preprocessor watches the macros that differ and forks only a job that actually reads one.

### Several dialects together

A dialect is a set of feature flags read by the lexer and parser. Building under several at once enables two reports:

- **Accepted under one dialect, rejected under another**, with the reason.
- **Same source, different meaning.** Each function’s IR is hashed per dialect. Equal hashes mean equal behaviour. Different hashes are reported at the first differing instruction’s source location.

Known divergence points also get targeted diagnostics that explain the cause, for example an integer literal whose type changed between C90 and C99.

## Testing

The main oracle is Clang on the same machine: same input, compare the observable result.

| Layer | Method |
| --- | --- |
| Preprocessor | Compare token streams with `clang -E` over the SDK headers and real projects |
| Language conformance | c-testsuite, the GCC torture suite’s execution tests, and the test suites of small C compilers |
| Random programs | Csmith and YARPGen programs, compiled by both compilers; outputs must match |
| ABI | Generated cross-compiler calls with random signatures |
| IR and backends | Hand-written IR of each form in text form, run through each pass and backend |
| Debug against release | The two backends must produce programs with identical output |
| Linker | Run the result; verify the signature and load commands with Apple’s own tools |
| Real projects | Lua, zlib, SQLite, curl, CPython, PostgreSQL, Git, each passing its own test suite |
| Robustness | Fuzz the frontend; any crash is a bug, including on invalid input and on exceeded limits |
| Determinism | Output is byte-identical with 1 thread and with many, across hosts, with and without the server, and with requests in shuffled order |
| Compile server | Under `make -j`, a statistics flag counts how often each header is lexed and snapshotted; editing files between builds, including twice within one timestamp tick and immediately before a request, gives the same output as a cold build |

The compiler is written in C, so it also compiles itself. A three-stage bootstrap with identical second and third stages is a strong end-to-end check.

## Milestones

Each milestone ends with a test that passes or fails. No dates are set yet.

| # | Milestone | Scope | Exit test |
| --- | --- | --- | --- |
| 0 | Preprocessor | Arenas, file cache, lexer, identifier table, preprocessor, `-E` output | Token-identical to `clang -E` on the SDK headers, Lua and SQLite |
| 1 | Hello world | A C subset through the frontend, IR, debug backend, linker and signing; `-c` object files written and read back | A signed executable runs on arm64 macOS, built on macOS and on Linux, both in one invocation and with `cc -c` then `cc *.o` |
| 2 | Full C | C89 to C17, first-tier extensions, the complete ABI module; reading Clang's object files | Conformance suites pass; Lua, zlib and SQLite pass their own tests, built through their own Makefiles |
| 3 | Scale | Parallel jobs, deterministic output, debug info in object files and `.dSYM` | curl and CPython build and pass; output identical across thread counts |
| 4 | Compile server | Auto-started server, shared token buffers and prefix snapshots, invalidation, generational eviction | Under `make -j`, SQLite and CPython lex each header once per build; output is byte-identical with and without the server and with requests in any order |
| 5 | Compatibility | Static archives and dynamic libraries | Unmodified Make and CMake projects build with the compiler as `cc` |
| 6 | Release | Optimiser IR, machine IR and the release pipeline; debug and release in one run | Random-program tests agree across both backends; benchmarks run less than 10 times slower than Clang’s optimised builds |
| 7 | Dialects | C23, strict modes, multi-dialect builds, divergence reports | Known divergent snippets are all reported; no reports on dialect-neutral code |
| 8 | Second target | x86-64 Linux: ELF, software floating point, inline assembly | The milestone 2 and 3 projects pass on Linux; then the kernel |

## Decisions and risks

Decided:

| Question | Decision |
| --- | --- |
| Implementation language | C, so the compiler can compile itself |
| SDK when cross-compiling | Bundle the C library headers and a `libSystem` stub, as Zig does; frameworks need a real SDK |
| Dynamic linking format | Chained fixups only; the minimum macOS version is whatever that format requires |
| Build description | Command line and `compile_commands.json`; no custom manifest |
| Build-system integration | `cc -c` per file is the main path; every invocation is a client of an auto-started compile server; an unreachable server means an in-process compile |
| Sharing header work | Per-file token buffers and exact-prefix snapshots; no replay of macro expansion in new contexts |
| Cache validity | Correct or miss: content-hash keys; every file and include directory is checked by `stat` fingerprint on every request, recently changed files by content; no watchers; output identical to a cold build |
| Release performance target | Less than 10 times slower than Clang `-O2` at run time |
| IR for optimisation | A separate SSA optimiser IR with block parameters, then machine IR; the frontend IR stays append-only |
| Record sizes | 8 or 16 bytes, or parallel arrays; per-file tokens are parallel arrays |
| Identifier limit | 16 million per server for now; the server restarts when it fills; revisit if a real project approaches it |

Still open:

- [ ] **Benchmark set.** Which programs measure the release performance target.
- [ ] **Licence terms of the bundled headers.** Apple’s headers carry their own licence; confirm what redistribution requires.
- [ ] **Exact minimum macOS version.** Confirm in milestone 1 which release first loads chained fixups on arm64.
- [ ] **Server idle timeout and memory budget.** How long the server outlives its last request, and how large the server arena grows before a generation is dropped.

Risks:

- **Presenting as Clang.** Defining `__clang__` makes Apple headers use Clang-only features. The full set the SDK needs is not yet measured; milestone 0 measures it.
- **NEON intrinsics.** `arm_neon.h` is thousands of functions built on compiler builtins. Projects with hand-vectorised arm64 code will not build until it exists.
- **Value of sharing.** The macOS C library headers are small: 14 common ones preprocess to 126 KB and 2,500 lines, though Clang opens 213 files to read them. Sharing pays off most with large umbrella headers, frameworks and the Linux kernel. Milestone 0 measures time spent finding files against time spent lexing; milestone 4 measures how often prefixes are shared in Lua, SQLite, git and CPython.
- **Server lifecycle.** A server that keeps a build waiting, outlives an upgrade or serves another user breaks builds. The socket is per user and per compiler binary, the server detaches fully, and any failure to reach it falls back to an in-process compile.
- **Inline assembly arriving early.** Some ordinary projects contain small arm64 assembly blocks. If they block milestone 3 projects, a minimal version moves forward.
- **Optimiser scope.** A from-scratch optimiser can absorb unlimited effort. The fixed pass list in the release pipeline is the scope until every earlier milestone is done.
