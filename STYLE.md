# C style guide

These rules apply to all C code in the compiler. The architecture design doc covers what the compiler does; this file covers how its code is written.

## Strings

Strings are null-terminated only at the boundaries. Internally they carry their length, stored in the bytes just before the pointer, as in Redis strings.

- **Boundaries** are where text enters or leaves the compiler: command-line arguments, file paths, environment variables, OS and libc calls, and diagnostic output. Strings there are plain null-terminated `char *`.
- **Internal strings** are a `char *` to the first byte, with the length stored directly in front of it. The length is read through a helper, never by scanning for a terminator.
- Internal code never relies on a terminator. Strings can hold any bytes, including `\0`, and a substring needs no copy to end it.
- Strings are converted when they cross a boundary: an incoming C string is copied into an internal string, and an outgoing string is given a terminator.
- Internal strings are allocated in arenas like everything else. No string is freed on its own.
- **No libc string functions except `memcpy`, `memmove`, `memset`, `memcmp` and `memchr`.** These take an explicit length. Every other `<string.h>` function relies on a terminator: `strlen`, `strcmp`, `strncmp`, `strcpy`, `strncpy`, `strcat`, `strchr`, `strstr`, `strdup`, `strtok` and the rest. Use the internal string helpers instead.
- The one exception is the boundary helper that turns an incoming C string into an internal string. It calls `strlen` once, and nothing else does.
- Numbers are parsed with the compiler's own parsers, never with `strtol`, `strtoull`, `strtod`, `atoi` or the rest of that family. Those scan for a terminator too, and `strtod` depends on the locale, which would break deterministic output.

## Base layer and OS support

A base layer gives the rest of the compiler one interface for every operating system. Code outside the base layer never includes OS headers and never uses `#ifdef` for an OS.

- Each base-layer operation is one general function with one signature on every OS, for example reserving memory, mapping a file or starting a thread.
- The `#ifdef`s live inside those general functions. Each branch calls an OS-specific function that holds that platform's code.
- Adding an OS means adding its branches and its OS-specific functions in the base layer. Nothing outside the base layer changes.

```c
void *os_reserve(u64 size) {
#if defined(__APPLE__) || defined(__linux__)
    return os_posix_reserve(size);
#elif defined(_WIN32)
    return os_win32_reserve(size);
#else
#error "unsupported OS"
#endif
}
```

## Files and build

The code is a few large files, so the Make-based build stays simple.

- A file covers a whole part of the compiler, such as the base layer or a pipeline stage. A new file is added only for a part with a clear boundary of its own, not to keep files short.
- The Makefile lists the source files by name. It needs no generated dependency files, recursive Make or configure step.

## Tests

All tests are black box. Each test runs the full compiler binary with command-line arguments and checks what comes out: its output, its diagnostics, its exit status, and the behaviour of any executable it builds.

- No test links against or calls the compiler's internal functions.
- When an internal stage needs testing on its own, the compiler exposes it through a command-line flag, such as `-E` for preprocessed output, and the test uses that flag.
