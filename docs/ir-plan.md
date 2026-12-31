# IR plan: from the parser to running programs

This plan covers the next part of VISION.md: the frontend IR, the debug backend and object files, far enough that real projects build with fastcc as their C compiler and pass their own tests. The release pipeline, our own linker and debug info come later.

## Goal and exit test

Every reference project builds through its own build system with `CC=fastcc`, and its tests give the same results as a build with Clang:

| Project | Build | Tests |
| --- | --- | --- |
| Lua 5.4.7 | its Makefile | the `testes` suite, `all.lua` |
| SQLite 3.47.2 | `shell.c` and `sqlite3.c` | a SQL script run by both shells, outputs compared |
| stb | its `tests` programs | their output compared with Clang's build |
| libuv 1.49.2 | CMake | `uv_run_tests_a` |
| curl 8.11.1 | CMake | `curl --version`, transfers over `file://`, and the test suite where it runs without network |
| PostgreSQL 17.2 | configure and make | `make check` |

Code quality does not count: the debug backend keeps every local in memory and makes no attempt to be fast. Compile speed still matters, and the compile step must stay faster than Clang's `-O0`.

Linking goes through the system linker for now: `fastcc` writes Mach-O object files and, to link, runs `cc` on them. Our own linker comes later and removes that dependency, as VISION.md's milestone 1 needs it for building on Linux.

## Pipeline

```
per top-level declaration:
  function → parser emits frontend IR (per-worker IrFunc, reset per function)
           → debug backend → code chunk: bytes, relocations, unwind entry
  global   → data chunk directly: bytes and relocations, no IR

end of job:   the job's chunks and symbol table
  -c        → Mach-O object writer → .o
  otherwise → objects in a temporary directory, then cc links them
```

## Data structures

### Frontend IR

```c
typedef struct {
  u8 op, ty, flags, uses;
  u32 a, b;
} IrInst;              // 12 bytes, no padding

typedef struct {
  Buf insts;   // IrInst
  Buf locs;    // u32 per instruction: read only for diagnostics and, later, line tables
  Buf extra;   // u32: call arguments, switch tables, wide constants
  Buf blocks;  // u32: block id → first instruction
  Buf slots;   // stack slots: size, align
} IrFunc;
```

- A value is the index of the instruction that makes it. A block id can be made before its block is placed, so forward jumps name it; a `BLOCK` instruction places it.
- Types: `I8 I16 I32 I64 I128 F32 F64 PTR`. Signedness is in the operations: `sdiv` and `udiv`, `sext` and `zext`, sign-extending loads.
- The record is packed because its reader, the debug backend, reads the opcode, type and operands of every instruction together. Locations are kept apart because they are rarely read.
- Every worker has one `IrFunc`, set up once with its parser and reset at the start of each function, so its pages stay committed.
- The IR has a text form, printed by `--fastcc-ir`, for tests and debugging.

### Calls

The frontend lowers calls for the ABI. A call's extra words list, for each argument, a value and where it goes: an integer register, a floating-point register, or a stack offset. Small structs go as integer or floating-point pieces; large ones are copied to a temporary and passed by address; Apple's variadic arguments all go on the stack. Results come back the same way, with `x8` holding the address of a large struct result. Backends see only scalars and locations.

### Symbols and chunks

Each job has a symbol table: name, defined or not, linkage, section. Declarations map to symbol ids; the IR and relocations refer to symbols by id.

A chunk is the output of one function or one global: its section, alignment, bytes, relocations and symbol. The object writer lays chunks out in their sections, writes the symbol table and the relocations, and adds a compact unwind entry for each function.

## Parser integration

- An operand gains an IR value. A runtime rvalue holds the value. A runtime lvalue holds an address value and a constant offset, so `s.a.b[3]` costs one addition. `OK_CONST` and `OK_ADDR` stay as they are until used.
- `ps_rvalue` emits loads, `ps_convert` emits conversions, and the operators emit their instructions as the parser checks them.
- `sizeof`, `typeof`, `_Generic`'s unselected arms and `__builtin_choose_expr`'s unselected arm turn emission off instead of truncating the IR. The parser already checks types without IR, and this keeps the builder free of undo logic. Variable-length arrays keep emission on.
- `&&`, `||` and the conditional operator become blocks. The conditional operator's result goes through a stack slot. The first arm ends with a few reserved instructions, patched once the second arm gives the result type into its conversion and the store. The `for` increment goes in its own block. `switch` jumps to a dispatch block emitted after the body.
- Static initializers are written straight into a data chunk. Local initializers zero-fill when they are partial, then store.

## Debug backend

One forward pass over a function's IR, straight to arm64 machine code.

- Every local lives in its stack slot. Every IR value also gets a frame slot: an instruction loads its operands into scratch registers, computes, and stores its result. This is the simplest correct scheme; keeping values in registers within a block comes after the projects pass.
- `x29` is always the frame pointer. The frame is the slots, the values, and the outgoing argument area.
- Branches to blocks not yet placed are patched at the end of the function. References to symbols become relocations: `BRANCH26` for calls, `PAGE21` and `PAGEOFF12` for addresses, `GOT_LOAD_PAGE21` and `GOT_LOAD_PAGEOFF12` for symbols defined elsewhere.

## Driver

- `-c` writes one object per input, named from `-o` or the input. Without `-c`, `fastcc` compiles each C input to a temporary object and runs `cc` with the objects, the other inputs and the link flags.
- The flags build systems pass: `-g` and `-f…` code generation flags, accepted and mostly ignored; `-MD`, `-MMD`, `-MF`, `-MT` and `-MQ` dependency files; `-shared`, `-dynamiclib`, `-bundle`, `-l`, `-L`, `-Wl,` and `-framework`, passed to the linker.
- Assembly sources and inputs fastcc cannot compile go to `cc` as they are.

## Work items

1. **IR builder and text form.** The builder, the printer and `--fastcc-ir`.
2. **Expressions and statements to IR.** Integers, pointers, locals, control flow and calls first; then structs, floats, bit-fields, varargs, `switch`, `goto` and computed goto, VLAs, atomics, the builtins.
3. **Static data.** Initializers into data chunks with relocations; string literals; tentative definitions and common symbols.
4. **arm64 encoder and debug backend.**
5. **Mach-O objects.** Sections, symbols, relocations, compact unwind.
6. **Driver.** `-c`, linking through `cc`, dependency files, the flags above.
7. **Projects.** Lua, then SQLite, stb, libuv, curl and PostgreSQL, fixing what each finds.
8. **Tests.** `tests/run/`: small programs compiled by fastcc and run, their output compared with expected files, on macOS. IR text tests run on every host.
