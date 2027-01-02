/*
 * This file contains the basic types, memory-related functions and OS-agnostic
 * platform layer
 */

// glibc hides MAP_ANONYMOUS, sockets and struct ucred under strict -std=c11
// unless this is set
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__) || defined(__linux__)
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

// --------------------------------------
// Basic types

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

typedef int8_t i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;

// 128-bit integers, which the compiler needs to fold __int128 constants
__extension__ typedef unsigned __int128 u128;
__extension__ typedef __int128 i128;

typedef float f32;
typedef double f64;

typedef size_t usize;
typedef ptrdiff_t isize;

_Static_assert(sizeof(f32) == 4, "f32 must be 4 bytes");
_Static_assert(sizeof(f64) == 8, "f64 must be 8 bytes");
_Static_assert(sizeof(void *) == 8, "the compiler runs on 64-bit hosts only");

// --------------------------------------
// Bits

// Index of the lowest set bit. x must not be 0.
static inline u32 bits_ctz64(u64 x) {
#if defined(__GNUC__) || defined(__clang__)
  return (u32)__builtin_ctzll(x);
#else
  u32 n = 0;
  while ((x & 1) == 0) {
    x >>= 1;
    n++;
  }
  return n;
#endif
}

// Index of the highest set bit. x must not be 0.
static inline u32 bits_msb64(u64 x) {
#if defined(__GNUC__) || defined(__clang__)
  return 63 - (u32)__builtin_clzll(x);
#else
  u32 n = 0;
  while (x >>= 1) {
    n++;
  }
  return n;
#endif
}

// Hints for hot paths: FORCE_INLINE puts a function into every caller, COLD
// keeps a rarely run one out of line, so its callers stay small
#if defined(__GNUC__) || defined(__clang__)
#define FORCE_INLINE __attribute__((always_inline)) inline
#define COLD __attribute__((noinline, cold))
#else
#define FORCE_INLINE inline
#define COLD
#endif

// --------------------------------------
// Atomics
//
// Memory shared between threads without a lock is read and written only
// through these. A release store publishes everything its thread wrote
// before it; an acquire load that sees the stored value sees all of that too.

#if defined(__GNUC__) || defined(__clang__)
#define ATOMIC_LOAD_ACQUIRE(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define ATOMIC_LOAD_RELAXED(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#define ATOMIC_STORE_RELEASE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define ATOMIC_FETCH_ADD(p, v) __atomic_fetch_add((p), (v), __ATOMIC_ACQ_REL)
// Stores desired at p if p holds *expected, and returns true; otherwise loads
// p into *expected and returns false
#define ATOMIC_CAS(p, expected, desired)                                       \
  __atomic_compare_exchange_n((p), (expected), (desired), false,              \
                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
#else
#error "atomics need GCC's or Clang's builtins"
#endif

// Loads 8 bytes as a little-endian integer, whatever the host's byte order
static inline u64 load_u64_le(const void *p) {
  u64 v;
  memcpy(&v, p, 8);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  v = __builtin_bswap64(v);
#endif
  return v;
}

// --------------------------------------
// CPU: byte scanning
//
// The lexer's hot loops look for the first byte of a 16-byte block that is,
// or is not, in some set. These functions do it with vector instructions where
// the CPU has them (NEON on arm64, SSE2 on x86-64) and a table loop elsewhere,
// behind one interface, as the OS functions are. Scans read 16 bytes at a
// time, so callers keep 16 readable bytes past their data, and a byte that
// stops the scan: the file stream's zero padding provides both, so scanning
// needs no bounds checks.
//
// A ScanClass describes a byte set as two 16-entry tables indexed by a byte's
// low and high nibble; a byte is in the set when its two entries share a bit.
// This is the vectorised classification of simdjson, after Hyperscan: on NEON
// it costs two table lookups (TBL) and one test per 16 bytes, however many
// bytes the set holds. NEON has no movemask, so the 16 results are narrowed
// to a 64-bit mask of 4 bits per byte with one SHRN, and a count of trailing
// zeros finds the first. SSE2 has no byte shuffle, so there each byte of the
// set is compared in turn.

typedef struct {
  u8 lo[16];
  u8 hi[16];
  u8 bytes[16];
  u32 count;
} ScanClass;

// Builds exact tables for a set of up to 16 bytes with at most 8 distinct high
// nibbles, giving each high nibble its own bit. Returns false otherwise.
bool scan_class_init(ScanClass *c, const u8 *bytes, u32 count) {
  memset(c, 0, sizeof(*c));
  if (count > 16) {
    return false;
  }
  u8 bit_of[16] = {0};
  u32 bits = 0;
  for (u32 i = 0; i < count; i++) {
    u8 h = bytes[i] >> 4;
    u8 l = bytes[i] & 15;
    if (bit_of[h] == 0) {
      if (bits == 8) {
        return false;
      }
      bit_of[h] = (u8)(1u << bits++);
    }
    c->hi[h] = bit_of[h];
    c->lo[l] |= bit_of[h];
    c->bytes[i] = bytes[i];
  }
  c->count = count;
  return true;
}

// Identifier bytes: A-Z a-z 0-9 _ $ and every byte from 0x80, which UTF-8
// identifiers use. The set has 14 high nibbles, so its tables share bits by
// hand: bit 0 is $, bit 1 digits, bit 2 A-O and a-o, bit 3 P-Z and _, bit 4
// p-z, bit 5 bytes from 0x80.
static const u8 SCAN_IDENT_LO[16] = {0x3A, 0x3E, 0x3E, 0x3E, 0x3F, 0x3E,
                                     0x3E, 0x3E, 0x3E, 0x3E, 0x3C, 0x24,
                                     0x24, 0x24, 0x24, 0x2C};
static const u8 SCAN_IDENT_HI[16] = {0x00, 0x00, 0x01, 0x02, 0x04, 0x08,
                                     0x04, 0x10, 0x20, 0x20, 0x20, 0x20,
                                     0x20, 0x20, 0x20, 0x20};

static inline bool scan_is_ident(u8 c) {
  return (SCAN_IDENT_LO[c & 15] & SCAN_IDENT_HI[c >> 4]) != 0;
}


// x86-64: SSE2

#if defined(__x86_64__) || defined(_M_X64)

static inline u32 scan_sse2_first(u32 mask) {
  return mask != 0 ? bits_ctz64(mask) : 16;
}

static inline u32 scan_sse2_in_mask(const u8 *p, const ScanClass *c) {
  __m128i v = _mm_loadu_si128((const __m128i *)(const void *)p);
  __m128i hits = _mm_setzero_si128();
  for (u32 i = 0; i < c->count; i++) {
    hits = _mm_or_si128(hits, _mm_cmpeq_epi8(v, _mm_set1_epi8((char)c->bytes[i])));
  }
  return (u32)_mm_movemask_epi8(hits);
}

// Signed compares test unsigned ranges after a shift by 128: c - lo + 128 <
// -128 + width holds exactly when lo <= c < lo + width
static inline u32 scan_sse2_first_not_ident(const u8 *p) {
  __m128i v = _mm_loadu_si128((const __m128i *)(const void *)p);
  __m128i high = _mm_cmplt_epi8(v, _mm_setzero_si128());
  __m128i lower = _mm_or_si128(v, _mm_set1_epi8(0x20));
  __m128i alpha = _mm_cmplt_epi8(_mm_add_epi8(lower, _mm_set1_epi8((char)(128 - 'a'))),
                                 _mm_set1_epi8((char)(-128 + 26)));
  __m128i digit = _mm_cmplt_epi8(_mm_add_epi8(v, _mm_set1_epi8((char)(128 - '0'))),
                                 _mm_set1_epi8((char)(-128 + 10)));
  __m128i under = _mm_cmpeq_epi8(v, _mm_set1_epi8('_'));
  __m128i dollar = _mm_cmpeq_epi8(v, _mm_set1_epi8('$'));
  __m128i in = _mm_or_si128(_mm_or_si128(high, alpha),
                            _mm_or_si128(digit, _mm_or_si128(under, dollar)));
  return scan_sse2_first(~(u32)_mm_movemask_epi8(in) & 0xFFFF);
}

#endif

// CPU-agnostic
//
// Each function returns a pointer to the first byte found. The loop advances
// by a constant 16 while a block holds nothing, so the next load never waits
// on this block's result and blocks overlap in the pipeline; only the last
// block computes an index.

// The first byte at or after p that is in c. c must hold the zero byte, or
// some byte the caller knows comes, so the scan stops.
static inline const u8 *scan_skip_to(const u8 *p, const ScanClass *c) {
#if defined(__aarch64__) || defined(_M_ARM64)
  uint8x16_t lo = vld1q_u8(c->lo);
  uint8x16_t hi = vld1q_u8(c->hi);
  uint8x16_t nib = vdupq_n_u8(0x0F);
  for (;;) {
    uint8x16_t v = vld1q_u8(p);
    uint8x16_t hits = vtstq_u8(vqtbl1q_u8(lo, vandq_u8(v, nib)),
                               vqtbl1q_u8(hi, vshrq_n_u8(v, 4)));
    u64 bits = vget_lane_u64(
        vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hits), 4)), 0);
    if (bits != 0) {
      return p + (bits_ctz64(bits) >> 2);
    }
    p += 16;
  }
#elif defined(__x86_64__) || defined(_M_X64)
  for (;;) {
    u32 mask = scan_sse2_in_mask(p, c);
    if (mask != 0) {
      return p + bits_ctz64(mask);
    }
    p += 16;
  }
#else
  for (;; p++) {
    if (c->lo[*p & 15] & c->hi[*p >> 4]) {
      return p;
    }
  }
#endif
}

// The first byte at or after p that is not in c. c must not hold the zero
// byte, so the scan stops at the padding.
static inline const u8 *scan_skip_over(const u8 *p, const ScanClass *c) {
#if defined(__aarch64__) || defined(_M_ARM64)
  uint8x16_t lo = vld1q_u8(c->lo);
  uint8x16_t hi = vld1q_u8(c->hi);
  uint8x16_t nib = vdupq_n_u8(0x0F);
  for (;;) {
    uint8x16_t v = vld1q_u8(p);
    uint8x16_t miss = vceqzq_u8(vandq_u8(vqtbl1q_u8(lo, vandq_u8(v, nib)),
                                         vqtbl1q_u8(hi, vshrq_n_u8(v, 4))));
    u64 bits = vget_lane_u64(
        vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(miss), 4)), 0);
    if (bits != 0) {
      return p + (bits_ctz64(bits) >> 2);
    }
    p += 16;
  }
#elif defined(__x86_64__) || defined(_M_X64)
  for (;;) {
    u32 mask = ~scan_sse2_in_mask(p, c) & 0xFFFF;
    if (mask != 0) {
      return p + bits_ctz64(mask);
    }
    p += 16;
  }
#else
  for (;; p++) {
    if ((c->lo[*p & 15] & c->hi[*p >> 4]) == 0) {
      return p;
    }
  }
#endif
}

// The first byte at or after p that cannot be in an identifier
static inline const u8 *scan_skip_ident(const u8 *p) {
#if defined(__aarch64__) || defined(_M_ARM64)
  uint8x16_t lo = vld1q_u8(SCAN_IDENT_LO);
  uint8x16_t hi = vld1q_u8(SCAN_IDENT_HI);
  uint8x16_t nib = vdupq_n_u8(0x0F);
  for (;;) {
    uint8x16_t v = vld1q_u8(p);
    uint8x16_t miss = vceqzq_u8(vandq_u8(vqtbl1q_u8(lo, vandq_u8(v, nib)),
                                         vqtbl1q_u8(hi, vshrq_n_u8(v, 4))));
    u64 bits = vget_lane_u64(
        vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(miss), 4)), 0);
    if (bits != 0) {
      return p + (bits_ctz64(bits) >> 2);
    }
    p += 16;
  }
#elif defined(__x86_64__) || defined(_M_X64)
  for (;;) {
    u32 n = scan_sse2_first_not_ident(p);
    if (n < 16) {
      return p + n;
    }
    p += 16;
  }
#else
  while (scan_is_ident(*p)) {
    p++;
  }
  return p;
#endif
}

// --------------------------------------
// CPU: block classification
//
// The other way to scan, after simdjson's first stage: classify 64 bytes at
// once into bitmasks, one bit per byte, and let the caller walk the masks
// with counts of trailing zeros instead of testing bytes one by one. A
// ScanTable maps each byte to up to four class bits: ASCII bytes through the
// table, all bytes from 0x80 to one value. Mask k gets the bytes whose value
// has bit k. Reads exactly the 64 bytes at p.
//
// NEON looks the table up with two four-register TBLs, then packs each mask
// with bit weights and three rounds of pairwise adds, the usual stand-in for
// x86's movemask. Elsewhere, x86-64 included for now, a table loop does it.
// TODO: an SSE2 or AVX2 version for x86-64, from range compares.

typedef struct {
  u8 ascii[128];
  u8 high; // the value of every byte from 0x80
} ScanTable;

typedef struct {
  u64 bits[4];
} ScanMasks;

#if defined(__aarch64__) || defined(_M_ARM64)

static inline u64 scan_neon_pack64(uint8x16_t m0, uint8x16_t m1,
                                   uint8x16_t m2, uint8x16_t m3) {
  static const u8 weights[16] = {1, 2, 4, 8, 16, 32, 64, 128,
                                 1, 2, 4, 8, 16, 32, 64, 128};
  uint8x16_t w = vld1q_u8(weights);
  uint8x16_t s0 = vpaddq_u8(vandq_u8(m0, w), vandq_u8(m1, w));
  uint8x16_t s1 = vpaddq_u8(vandq_u8(m2, w), vandq_u8(m3, w));
  s0 = vpaddq_u8(s0, s1);
  s0 = vpaddq_u8(s0, s0);
  return vgetq_lane_u64(vreinterpretq_u64_u8(s0), 0);
}

static inline void scan_neon_classify64(const u8 *p, const ScanTable *t,
                                        ScanMasks *out) {
  uint8x16x4_t lo = vld1q_u8_x4(t->ascii);
  uint8x16x4_t hi = vld1q_u8_x4(t->ascii + 64);
  uint8x16_t high = vdupq_n_u8(t->high);
  uint8x16_t flip = vdupq_n_u8(0x40);
  uint8x16_t c[4];
  for (u32 i = 0; i < 4; i++) {
    uint8x16_t v = vld1q_u8(p + 16 * i);
    uint8x16_t a = vqtbl4q_u8(lo, v);              // bytes 0x00-0x3F
    uint8x16_t b = vqtbl4q_u8(hi, veorq_u8(v, flip)); // bytes 0x40-0x7F
    uint8x16_t h = vandq_u8(vcltzq_s8(vreinterpretq_s8_u8(v)), high);
    c[i] = vorrq_u8(vorrq_u8(a, b), h);
  }
  for (u32 k = 0; k < 4; k++) {
    uint8x16_t bit = vdupq_n_u8((u8)(1u << k));
    out->bits[k] = scan_neon_pack64(vtstq_u8(c[0], bit), vtstq_u8(c[1], bit),
                                    vtstq_u8(c[2], bit), vtstq_u8(c[3], bit));
  }
}

#endif


static inline void scan_table_classify64(const u8 *p, const ScanTable *t,
                                         ScanMasks *out) {
  memset(out, 0, sizeof(*out));
  for (u32 i = 0; i < 64; i++) {
    u8 v = p[i] < 128 ? t->ascii[p[i]] : t->high;
    for (u32 k = 0; k < 4; k++) {
      out->bits[k] |= (u64)((v >> k) & 1) << i;
    }
  }
}

static inline void scan_classify64(const u8 *p, const ScanTable *t,
                                   ScanMasks *out) {
#if defined(__aarch64__) || defined(_M_ARM64)
  scan_neon_classify64(p, t, out);
#else
  scan_table_classify64(p, t, out);
#endif
}

// --------------------------------------
// OS: virtual memory
//
// Reserve claims address space only: no physical memory and, on Windows, no
// commit charge. Commit makes a reserved range readable and writable; pages
// still get physical memory only when first touched, and arrive zeroed.
// Decommit returns a committed range to the reserved-only state, dropping its
// contents. Release gives back the whole reservation.
//
// Addresses and sizes passed to commit and decommit must be multiples of
// platform_page_size(). Release takes the base and size returned by and
// passed to platform_reserve.

// POSIX (Linux, macOS)

#if defined(__APPLE__) || defined(__linux__)

static u64 platform_posix_page_size(void) { return (u64)sysconf(_SC_PAGESIZE); }

static void *platform_posix_reserve(u64 size) {
  void *p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? NULL : p;
}

static bool platform_posix_commit(void *p, u64 size) {
  return mprotect(p, size, PROT_READ | PROT_WRITE) == 0;
}

// Mapping fresh PROT_NONE pages over the range drops the old pages at once on
// both Linux and macOS. madvise is not used: MADV_FREE on macOS frees lazily,
// and MADV_DONTNEED alone would leave the range writable.
static void platform_posix_decommit(void *p, u64 size) {
  mmap(p, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
}

static void platform_posix_release(void *p, u64 size) { munmap(p, size); }

#endif

// Windows

#if defined(_WIN32)

static u64 platform_win32_page_size(void) {
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  return (u64)info.dwPageSize;
}

static void *platform_win32_reserve(u64 size) {
  return VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE, PAGE_NOACCESS);
}

static bool platform_win32_commit(void *p, u64 size) {
  return VirtualAlloc(p, (SIZE_T)size, MEM_COMMIT, PAGE_READWRITE) != NULL;
}

static void platform_win32_decommit(void *p, u64 size) {
  VirtualFree(p, (SIZE_T)size, MEM_DECOMMIT);
}

// MEM_RELEASE requires size 0 and the exact base returned by VirtualAlloc
static void platform_win32_release(void *p, u64 size) {
  (void)size;
  VirtualFree(p, 0, MEM_RELEASE);
}

#endif

// OS-agnostic

u64 platform_page_size(void) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_page_size();
#elif defined(_WIN32)
  return platform_win32_page_size();
#else
#error "unsupported OS"
#endif
}

// Returns NULL if the address space cannot be reserved
void *platform_reserve(u64 size) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_reserve(size);
#elif defined(_WIN32)
  return platform_win32_reserve(size);
#else
#error "unsupported OS"
#endif
}

// Returns false if the range cannot be committed (on Windows, when the commit
// limit is reached)
bool platform_commit(void *p, u64 size) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_commit(p, size);
#elif defined(_WIN32)
  return platform_win32_commit(p, size);
#else
#error "unsupported OS"
#endif
}

void platform_decommit(void *p, u64 size) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_decommit(p, size);
#elif defined(_WIN32)
  platform_win32_decommit(p, size);
#else
#error "unsupported OS"
#endif
}

void platform_release(void *p, u64 size) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_release(p, size);
#elif defined(_WIN32)
  platform_win32_release(p, size);
#else
#error "unsupported OS"
#endif
}

// --------------------------------------
// OS: files
//
// Paths are boundary strings, so they are null-terminated. Files are read
// front to back and their size is never asked for, so pipes work like files.

typedef struct {
  u64 handle; // a file descriptor on POSIX, a HANDLE on Windows
} PlatformFile;

typedef struct {
  u64 device;
  u64 inode;
  u64 size;
  i64 modified_ns; // since 1970, UTC
  i64 changed_ns;  // the last change to contents or metadata
} PlatformFileInfo;

typedef enum {
  PLATFORM_STDIN = 0,
  PLATFORM_STDOUT = 1,
  PLATFORM_STDERR = 2,
} PlatformStdFile;

typedef struct {
  u64 handle;
} PlatformDir;

// Threads get the main thread's usual stack, not the 512 KiB macOS gives
// others: a thread waiting on another job runs queued jobs meanwhile, each a
// whole translation unit's recursion on top of the one it waits in
#define PLATFORM_THREAD_STACK ((u64)16 << 20)

// A directory the system keeps headers in, relative to the sysroot
typedef struct {
  const char *path;
  bool framework; // holds Name.framework/Headers directories
} PlatformIncludeDir;

typedef struct {
  const char *name; // valid until the next call on the same directory
  bool is_dir;
  bool is_file; // a regular file; links and devices are neither
} PlatformDirEntry;

// Reads and writes above 1 GiB are split: macOS rejects transfers over INT_MAX
// bytes and ReadFile and WriteFile take a 32-bit count
#define PLATFORM_READ_MAX ((u64)1 << 30)

// POSIX (Linux, macOS)

#if defined(__APPLE__) || defined(__linux__)

static bool platform_posix_file_open(const char *path, PlatformFile *out) {
  int fd;
  do {
    fd = open(path, O_RDONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return false;
  }
  out->handle = (u64)fd;
  return true;
}

static bool platform_posix_file_create(const char *path, u32 umask_bits,
                                       PlatformFile *out) {
  int fd;
  do {
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
              0666 & ~(mode_t)umask_bits);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return false;
  }
  out->handle = (u64)fd;
  return true;
}

static i64 platform_posix_file_read(PlatformFile file, void *dst, u64 cap) {
  if (cap > PLATFORM_READ_MAX) {
    cap = PLATFORM_READ_MAX;
  }
  for (;;) {
    ssize_t n = read((int)file.handle, dst, (size_t)cap);
    if (n >= 0) {
      return (i64)n;
    }
    if (errno != EINTR) {
      return -1;
    }
  }
}

static bool platform_posix_file_write(PlatformFile file, const void *src,
                                      u64 len) {
  const u8 *p = src;
  while (len > 0) {
    u64 chunk = len > PLATFORM_READ_MAX ? PLATFORM_READ_MAX : len;
    ssize_t n = write((int)file.handle, p, (size_t)chunk);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    p += n;
    len -= (u64)n;
  }
  return true;
}

static void platform_posix_file_close(PlatformFile file) {
  close((int)file.handle);
}

static bool platform_posix_file_size(PlatformFile file, u64 *size) {
  struct stat st;
  if (fstat((int)file.handle, &st) != 0 || !S_ISREG(st.st_mode)) {
    return false;
  }
  *size = (u64)st.st_size;
  return true;
}

static void platform_posix_info_from_stat(const struct stat *st,
                                          PlatformFileInfo *out) {
#if defined(__APPLE__)
  struct timespec m = st->st_mtimespec, c = st->st_ctimespec;
#else
  struct timespec m = st->st_mtim, c = st->st_ctim;
#endif
  out->device = (u64)st->st_dev;
  out->inode = (u64)st->st_ino;
  out->size = (u64)st->st_size;
  out->modified_ns = (i64)m.tv_sec * 1000000000 + m.tv_nsec;
  out->changed_ns = (i64)c.tv_sec * 1000000000 + c.tv_nsec;
}

static bool platform_posix_file_info(PlatformFile file, PlatformFileInfo *out) {
  struct stat st;
  if (fstat((int)file.handle, &st) != 0 || !S_ISREG(st.st_mode)) {
    return false;
  }
  platform_posix_info_from_stat(&st, out);
  return true;
}

static bool platform_posix_dir_info(const char *path, PlatformFileInfo *out) {
  struct stat st;
  if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
    return false;
  }
  platform_posix_info_from_stat(&st, out);
  return true;
}
static bool platform_posix_path_info(const char *path, PlatformFileInfo *out) {
  struct stat st;
  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
    return false;
  }
  platform_posix_info_from_stat(&st, out);
  return true;
}

static PlatformFile platform_posix_std_file(PlatformStdFile which) {
  return (PlatformFile){.handle = (u64)which};
}

static bool platform_posix_file_remove(const char *path) {
  return unlink(path) == 0;
}

static bool platform_posix_path_exists(const char *path) {
  return access(path, F_OK) == 0;
}

static bool platform_posix_dir_create(const char *path) {
  return mkdir(path, 0777) == 0 || errno == EEXIST;
}

static bool platform_posix_path_is_absolute(const char *path) {
  return path[0] == '/';
}
static u64 platform_posix_path_dir_len(const char *path) {
  u64 dir = 0;
  for (u64 i = 0; path[i] != 0; i++) {
    if (path[i] == '/') {
      dir = i == 0 ? 1 : i; // the root keeps its slash
    }
  }
  return dir;
}
// Copies, not snprintf, which takes the locale's lock on macOS and so
// serializes the preprocessor's threads on every header lookup
static bool platform_posix_path_resolve(char *dst, u64 cap, const char *dir,
                                        const char *path) {
  u64 dl = path[0] == '/' ? 0 : strlen(dir);
  u64 pl = strlen(path);
  u64 n = dl + (dl > 0) + pl;
  if (n == 0 || n >= cap) {
    return false;
  }
  memcpy(dst, dir, dl);
  if (dl > 0) {
    dst[dl] = '/';
  }
  memcpy(dst + dl + (dl > 0), path, pl + 1);
  return true;
}

static bool platform_posix_dir_open(const char *path, PlatformDir *out) {
  DIR *d = opendir(path);
  if (d == NULL) {
    return false;
  }
  out->handle = (u64)(uintptr_t)d;
  return true;
}

static bool platform_posix_dir_next(PlatformDir dir, PlatformDirEntry *out) {
  DIR *d = (DIR *)(uintptr_t)dir.handle;
  for (;;) {
    struct dirent *e = readdir(d);
    if (e == NULL) {
      return false;
    }
    const char *name = e->d_name;
    if (name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0))) {
      continue;
    }
    out->name = name;
    out->is_dir = e->d_type == DT_DIR;
    out->is_file = e->d_type == DT_REG;
    if (e->d_type == DT_UNKNOWN) {
      struct stat st;
      if (fstatat(dirfd(d), name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        out->is_dir = S_ISDIR(st.st_mode);
        out->is_file = S_ISREG(st.st_mode);
      }
    }
    return true;
  }
}

static void platform_posix_dir_close(PlatformDir dir) {
  closedir((DIR *)(uintptr_t)dir.handle);
}

#endif

// Windows

#if defined(_WIN32)

static bool platform_win32_file_open(const char *path, PlatformFile *out) {
  HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                         OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  out->handle = (u64)(uintptr_t)h;
  return true;
}

static bool platform_win32_file_create(const char *path, u32 umask_bits,
                                       PlatformFile *out) {
  (void)umask_bits; // Windows has no permission bits to mask
  HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  out->handle = (u64)(uintptr_t)h;
  return true;
}

// A closed pipe reports ERROR_BROKEN_PIPE, which is the end of its data
static i64 platform_win32_file_read(PlatformFile file, void *dst, u64 cap) {
  if (cap > PLATFORM_READ_MAX) {
    cap = PLATFORM_READ_MAX;
  }
  DWORD n;
  if (!ReadFile((HANDLE)(uintptr_t)file.handle, dst, (DWORD)cap, &n, NULL)) {
    return GetLastError() == ERROR_BROKEN_PIPE ? 0 : -1;
  }
  return (i64)n;
}

static bool platform_win32_file_write(PlatformFile file, const void *src,
                                      u64 len) {
  const u8 *p = src;
  while (len > 0) {
    u64 chunk = len > PLATFORM_READ_MAX ? PLATFORM_READ_MAX : len;
    DWORD n;
    if (!WriteFile((HANDLE)(uintptr_t)file.handle, p, (DWORD)chunk, &n,
                   NULL)) {
      return false;
    }
    p += n;
    len -= n;
  }
  return true;
}

static void platform_win32_file_close(PlatformFile file) {
  CloseHandle((HANDLE)(uintptr_t)file.handle);
}

static bool platform_win32_file_size(PlatformFile file, u64 *size) {
  LARGE_INTEGER n;
  HANDLE h = (HANDLE)(uintptr_t)file.handle;
  if (GetFileType(h) != FILE_TYPE_DISK || !GetFileSizeEx(h, &n)) {
    return false;
  }
  *size = (u64)n.QuadPart;
  return true;
}

// Windows times count 100 ns steps from 1601
static i64 platform_win32_unix_ns(LARGE_INTEGER t) {
  return (t.QuadPart - 116444736000000000LL) * 100;
}

static bool platform_win32_file_info(PlatformFile file, PlatformFileInfo *out) {
  HANDLE h = (HANDLE)(uintptr_t)file.handle;
  BY_HANDLE_FILE_INFORMATION info;
  FILE_BASIC_INFO basic;
  if (GetFileType(h) != FILE_TYPE_DISK ||
      !GetFileInformationByHandle(h, &info) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
      !GetFileInformationByHandleEx(h, FileBasicInfo, &basic,
                                    sizeof(basic))) {
    return false;
  }
  out->device = info.dwVolumeSerialNumber;
  out->inode = (u64)info.nFileIndexHigh << 32 | info.nFileIndexLow;
  out->size = (u64)info.nFileSizeHigh << 32 | info.nFileSizeLow;
  out->modified_ns = platform_win32_unix_ns(basic.LastWriteTime);
  out->changed_ns = platform_win32_unix_ns(basic.ChangeTime);
  return true;
}

static bool platform_win32_dir_info(const char *path, PlatformFileInfo *out) {
  HANDLE h = CreateFileA(path, FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  BY_HANDLE_FILE_INFORMATION info;
  FILE_BASIC_INFO basic;
  bool ok = GetFileInformationByHandle(h, &info) &&
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
            GetFileInformationByHandleEx(h, FileBasicInfo, &basic,
                                         sizeof(basic));
  CloseHandle(h);
  if (ok) {
    out->device = info.dwVolumeSerialNumber;
    out->inode = (u64)info.nFileIndexHigh << 32 | info.nFileIndexLow;
    out->size = 0;
    out->modified_ns = platform_win32_unix_ns(basic.LastWriteTime);
    out->changed_ns = platform_win32_unix_ns(basic.ChangeTime);
  }
  return ok;
}
static bool platform_win32_path_info(const char *path, PlatformFileInfo *out) {
  HANDLE h = CreateFileA(path, FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  bool ok = platform_win32_file_info((PlatformFile){.handle = (u64)(uintptr_t)h},
                                     out);
  CloseHandle(h);
  return ok;
}

static PlatformFile platform_win32_std_file(PlatformStdFile which) {
  DWORD id = which == PLATFORM_STDIN    ? STD_INPUT_HANDLE
             : which == PLATFORM_STDOUT ? STD_OUTPUT_HANDLE
                                        : STD_ERROR_HANDLE;
  return (PlatformFile){.handle = (u64)(uintptr_t)GetStdHandle(id)};
}

static bool platform_win32_file_remove(const char *path) {
  return DeleteFileA(path) != 0;
}

static bool platform_win32_path_exists(const char *path) {
  return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

static bool platform_win32_dir_create(const char *path) {
  return CreateDirectoryA(path, NULL) != 0 ||
         GetLastError() == ERROR_ALREADY_EXISTS;
}

// Absolute: a drive letter with a separator, or a leading separator
static bool platform_win32_path_is_absolute(const char *path) {
  return path[0] == '\\' || path[0] == '/' ||
         (path[0] != 0 && path[1] == ':' && (path[2] == '\\' || path[2] == '/'));
}
static u64 platform_win32_path_dir_len(const char *path) {
  u64 dir = 0;
  for (u64 i = 0; path[i] != 0; i++) {
    if (path[i] == '/' || path[i] == '\\') {
      dir = i == 0 || (i == 2 && path[1] == ':') ? i + 1 : i;
    }
  }
  return dir;
}
static bool platform_win32_path_resolve(char *dst, u64 cap, const char *dir,
                                        const char *path) {
  bool absolute = path[0] == '\\' || path[0] == '/' ||
                  (path[0] != 0 && path[1] == ':' &&
                   (path[2] == '\\' || path[2] == '/'));
  int n = absolute ? snprintf(dst, (size_t)cap, "%s", path)
                   : snprintf(dst, (size_t)cap, "%s\\%s", dir, path);
  return n > 0 && (u64)n < cap;
}

// Directory listing is not supported on Windows yet
static bool platform_win32_dir_open(const char *path, PlatformDir *out) {
  (void)path;
  (void)out;
  return false;
}

static bool platform_win32_dir_next(PlatformDir dir, PlatformDirEntry *out) {
  (void)dir;
  (void)out;
  return false;
}

static void platform_win32_dir_close(PlatformDir dir) { (void)dir; }

#endif

// OS-agnostic

// Returns false if the file cannot be opened for reading
bool platform_file_open(const char *path, PlatformFile *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_file_open(path, out);
#elif defined(_WIN32)
  return platform_win32_file_open(path, out);
#else
#error "unsupported OS"
#endif
}

// Reads up to cap bytes. Returns the number read, 0 at the end of the file,
// or -1 on error. Fewer than cap bytes does not mean the end of the file.
i64 platform_file_read(PlatformFile file, void *dst, u64 cap) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_file_read(file, dst, cap);
#elif defined(_WIN32)
  return platform_win32_file_read(file, dst, cap);
#else
#error "unsupported OS"
#endif
}

// Writes all len bytes. Returns false on error.
bool platform_file_write(PlatformFile file, const void *src, u64 len) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_file_write(file, src, len);
#elif defined(_WIN32)
  return platform_win32_file_write(file, src, len);
#else
#error "unsupported OS"
#endif
}

void platform_file_close(PlatformFile file) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_file_close(file);
#elif defined(_WIN32)
  platform_win32_file_close(file);
#else
#error "unsupported OS"
#endif
}

// The size of a regular file. Returns false for pipes, devices and errors.
bool platform_file_size(PlatformFile file, u64 *size) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_file_size(file, size);
#elif defined(_WIN32)
  return platform_win32_file_size(file, size);
#else
#error "unsupported OS"
#endif
}

// What identifies a regular file's contents without reading them: where it
// is, its size and its times. Two equal fingerprints mean unchanged contents,
// unless both writes fell within one timestamp step; the change time cannot
// be set by programs, unlike the modification time.
//
// Returns false for anything but a regular file, and on errors.
bool platform_file_info(PlatformFile file, PlatformFileInfo *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_file_info(file, out);
#elif defined(_WIN32)
  return platform_win32_file_info(file, out);
#else
#error "unsupported OS"
#endif
}

// platform_file_info for a path, following links, without opening the file
// Like platform_path_info, for a directory: its times change when entries
// are added, removed or renamed
bool platform_dir_info(const char *path, PlatformFileInfo *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_dir_info(path, out);
#elif defined(_WIN32)
  return platform_win32_dir_info(path, out);
#else
#error "unsupported OS"
#endif
}

bool platform_path_info(const char *path, PlatformFileInfo *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_path_info(path, out);
#elif defined(_WIN32)
  return platform_win32_path_info(path, out);
#else
#error "unsupported OS"
#endif
}

static inline bool platform_file_info_equal(const PlatformFileInfo *a,
                                            const PlatformFileInfo *b) {
  return a->device == b->device && a->inode == b->inode &&
         a->size == b->size && a->modified_ns == b->modified_ns &&
         a->changed_ns == b->changed_ns;
}

// The process's own standard input, output or error. Closing it is allowed.
PlatformFile platform_std_file(PlatformStdFile which) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_std_file(which);
#elif defined(_WIN32)
  return platform_win32_std_file(which);
#else
#error "unsupported OS"
#endif
}

// Returns false if the file cannot be removed
bool platform_file_remove(const char *path) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_file_remove(path);
#elif defined(_WIN32)
  return platform_win32_file_remove(path);
#else
#error "unsupported OS"
#endif
}

bool platform_path_exists(const char *path) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_path_exists(path);
#elif defined(_WIN32)
  return platform_win32_path_exists(path);
#else
#error "unsupported OS"
#endif
}

// Creates one directory. Returns true if it exists afterwards.
bool platform_dir_create(const char *path) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_dir_create(path);
#elif defined(_WIN32)
  return platform_win32_dir_create(path);
#else
#error "unsupported OS"
#endif
}

// Whether path is absolute, not relative to some directory
bool platform_path_is_absolute(const char *path) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_path_is_absolute(path);
#elif defined(_WIN32)
  return platform_win32_path_is_absolute(path);
#else
#error "unsupported OS"
#endif
}

// The length of path's directory part: the bytes before its last separator,
// or the separator itself for a file in the root. 0 if it has none.
u64 platform_path_dir_len(const char *path) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_path_dir_len(path);
#elif defined(_WIN32)
  return platform_win32_path_dir_len(path);
#else
#error "unsupported OS"
#endif
}

// Creates path for writing, or empties it if it exists. New files get the
// usual permissions less umask_bits.
bool platform_file_create(const char *path, u32 umask_bits,
                          PlatformFile *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_file_create(path, umask_bits, out);
#elif defined(_WIN32)
  return platform_win32_file_create(path, umask_bits, out);
#else
#error "unsupported OS"
#endif
}

// Writes path to dst as seen from directory dir: path itself if it is
// absolute, otherwise the two joined. Returns false if it does not fit in cap
// bytes, terminator included.
bool platform_path_resolve(char *dst, u64 cap, const char *dir,
                           const char *path) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_path_resolve(dst, cap, dir, path);
#elif defined(_WIN32)
  return platform_win32_path_resolve(dst, cap, dir, path);
#else
#error "unsupported OS"
#endif
}

// Returns false if the directory cannot be opened
bool platform_dir_open(const char *path, PlatformDir *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_dir_open(path, out);
#elif defined(_WIN32)
  return platform_win32_dir_open(path, out);
#else
#error "unsupported OS"
#endif
}

// Reads the next entry, skipping . and .. Returns false after the last one.
bool platform_dir_next(PlatformDir dir, PlatformDirEntry *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_dir_next(dir, out);
#elif defined(_WIN32)
  return platform_win32_dir_next(dir, out);
#else
#error "unsupported OS"
#endif
}

void platform_dir_close(PlatformDir dir) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_dir_close(dir);
#elif defined(_WIN32)
  platform_win32_dir_close(dir);
#else
#error "unsupported OS"
#endif
}

// --------------------------------------
// OS: processes, time and environment
//
// The environment, working directory and umask belong to the process, so they
// are read only where one process serves one request: the client, or a compile
// that runs in-process. The server takes them from each request instead.

typedef enum {
  PLATFORM_DETACH_FAILED,
  PLATFORM_DETACH_PARENT,
  PLATFORM_DETACH_CHILD,
} PlatformDetach;

// POSIX (Linux, macOS)

#if defined(__APPLE__) || defined(__linux__)

extern char **environ;

static u32 platform_posix_cpu_count(void) {
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  return n > 0 ? (u32)n : 1;
}

static u64 platform_posix_time_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (u64)ts.tv_sec * 1000000000u + (u64)ts.tv_nsec;
}

static i64 platform_posix_wall_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (i64)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static i64 platform_posix_utc_offset_s(i64 t) {
  time_t tt = (time_t)t;
  struct tm tm;
  if (localtime_r(&tt, &tm) == NULL) {
    return 0;
  }
  return (i64)tm.tm_gmtoff;
}

#if defined(__APPLE__)
// The SDK xcrun would pick: the selected developer directory's, which
// DEVELOPER_DIR overrides, or the Command Line Tools' if that has none
static bool platform_posix_default_sysroot(const char *developer_dir,
                                           char *dst, u64 cap) {
  char dev[4096];
  if (developer_dir != NULL && developer_dir[0] != 0) {
    snprintf(dev, sizeof(dev), "%s", developer_dir);
  } else {
    ssize_t n = readlink("/var/db/xcode_select_link", dev, sizeof(dev) - 1);
    if (n <= 0) {
      snprintf(dev, sizeof(dev), "/Library/Developer/CommandLineTools");
    } else {
      dev[n] = 0;
    }
  }
  const char *const tails[] = {
      "/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk",
      "/SDKs/MacOSX.sdk"};
  for (u32 i = 0; i < 2; i++) {
    struct stat st;
    int n = snprintf(dst, (size_t)cap, "%s%s", dev, tails[i]);
    if (n > 0 && (u64)n < cap && stat(dst, &st) == 0 && S_ISDIR(st.st_mode)) {
      return true;
    }
  }
  int n = snprintf(dst, (size_t)cap,
                   "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk");
  return n > 0 && (u64)n < cap;
}

static const PlatformIncludeDir PLATFORM_INCLUDE_DIRS[] = {
    {"usr/include", false},
    {"System/Library/Frameworks", true},
    {"System/Library/SubFrameworks", true},
};
#else
static bool platform_posix_default_sysroot(const char *developer_dir,
                                           char *dst, u64 cap) {
  (void)developer_dir;
  return snprintf(dst, (size_t)cap, "/") == 1;
}

static const PlatformIncludeDir PLATFORM_INCLUDE_DIRS[] = {
    {"usr/local/include", false},
#if defined(__aarch64__)
    {"usr/include/aarch64-linux-gnu", false},
#elif defined(__x86_64__)
    {"usr/include/x86_64-linux-gnu", false},
#endif
    {"usr/include", false},
};
#endif

static void platform_posix_sleep_ns(u64 ns) {
  struct timespec ts = {.tv_sec = (time_t)(ns / 1000000000u),
                        .tv_nsec = (long)(ns % 1000000000u)};
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
  }
}

static u64 platform_posix_process_id(void) { return (u64)getpid(); }

static u32 platform_posix_user_id(void) { return (u32)getuid(); }

static char **platform_posix_environment(void) { return environ; }

static const char *platform_posix_env_get(const char *name) {
  return getenv(name);
}

static bool platform_posix_working_dir(char *dst, u64 cap) {
  return getcwd(dst, (size_t)cap) != NULL;
}

// umask can only be read by setting it, so this is not safe once threads run
static u32 platform_posix_umask(void) {
  mode_t mask = umask(0);
  umask(mask);
  return (u32)mask;
}

static void platform_posix_process_exit(i32 status) { _exit(status); }

static bool platform_posix_process_run(char *const *argv, u8 *out, u64 out_cap,
                                       u64 *out_len, i32 *status) {
  int pipefd[2] = {-1, -1};
  if (out != NULL && pipe(pipefd) != 0) {
    return false;
  }
  pid_t pid = fork();
  if (pid < 0) {
    if (out != NULL) {
      close(pipefd[0]);
      close(pipefd[1]);
    }
    return false;
  }
  if (pid == 0) {
    if (out != NULL) {
      dup2(pipefd[1], 1);
      close(pipefd[0]);
      close(pipefd[1]);
    }
    execvp(argv[0], argv);
    _exit(127);
  }

  // Output past out_cap is read and dropped, so the child never blocks
  u64 len = 0;
  if (out != NULL) {
    close(pipefd[1]);
    u8 spill[4096];
    for (;;) {
      u8 *dst = len < out_cap ? out + len : spill;
      u64 room = len < out_cap ? out_cap - len : sizeof(spill);
      ssize_t n = read(pipefd[0], dst, (size_t)room);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        break;
      }
      if (len < out_cap) {
        len += (u64)n;
      }
    }
    close(pipefd[0]);
    *out_len = len;
  }

  int st;
  while (waitpid(pid, &st, 0) < 0) {
    if (errno != EINTR) {
      return false;
    }
  }
  *status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
  return true;
}

static bool platform_posix_spawn(char *const *argv, const char *cwd, char **envp,
                                 PlatformFile out, PlatformFile err, i32 *status) {
  pid_t pid = fork();
  if (pid < 0) {
    return false;
  }
  if (pid == 0) {
    if (cwd != NULL && chdir(cwd) != 0) {
      _exit(127);
    }
    dup2((int)out.handle, 1);
    dup2((int)err.handle, 2);
    if (envp != NULL) {
      environ = envp;
    }
    execvp(argv[0], argv);
    _exit(127);
  }
  int st;
  while (waitpid(pid, &st, 0) < 0) {
    if (errno != EINTR) {
      return false;
    }
  }
  *status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
  return true;
}

// A path for a temporary file named name, in the directory the environment
// envp names for them
static bool platform_posix_temp_path(char *out, u64 cap, char *const *envp, const char *name) {
  const char *dir = NULL;
  for (u32 i = 0; envp != NULL && envp[i] != NULL; i++) {
    if (memcmp(envp[i], "TMPDIR=", 7) == 0 && envp[i][7] != 0) {
      dir = envp[i] + 7;
    }
  }
  if (dir == NULL) {
    dir = "/tmp";
  }
  u64 dl = strlen(dir);
  bool slash = dl > 0 && dir[dl - 1] == '/';
  int n = snprintf(out, cap, "%s%s%s", dir, slash ? "" : "/", name);
  return n > 0 && (u64)n < cap;
}

static bool platform_posix_is_kept(long fd, const u64 *keep, u32 keep_count) {
  for (u32 i = 0; i < keep_count; i++) {
    if (keep[i] == (u64)fd) {
      return true;
    }
  }
  return false;
}

// Closes every open descriptor from 3 up except those in keep, finding them
// in /dev/fd, which lists only open descriptors (on Linux it links to
// /proc/self/fd). Trying every number up to the descriptor limit instead
// costs about 3 microseconds a number on macOS, and shells often allow
// millions. Closing while reading the listing would change it, so each pass
// collects a batch, closes it, and reads the listing again until a pass
// reaches its end. Returns false if /dev/fd cannot be read.
static bool platform_posix_close_listed(const u64 *keep, u32 keep_count) {
  enum { BATCH = 256 };
  for (;;) {
    DIR *dir = opendir("/dev/fd");
    if (dir == NULL) {
      return false;
    }
    int listing = dirfd(dir);
    int found[BATCH];
    u32 count = 0;
    struct dirent *entry;
    while (count < BATCH && (entry = readdir(dir)) != NULL) {
      if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
        continue;
      }
      long fd = strtol(entry->d_name, NULL, 10);
      if (fd < 3 || fd == listing || platform_posix_is_kept(fd, keep, keep_count)) {
        continue;
      }
      found[count++] = (int)fd;
    }
    closedir(dir);
    for (u32 i = 0; i < count; i++) {
      close(found[i]);
    }
    if (count < BATCH) {
      return true;
    }
  }
}

static PlatformDetach platform_posix_detach(u64 *keep, u32 keep_count) {
  pid_t pid = fork();
  if (pid < 0) {
    return PLATFORM_DETACH_FAILED;
  }
  if (pid > 0) {
    return PLATFORM_DETACH_PARENT;
  }

  // A new session has no controlling terminal, so the terminal's signals
  // never reach the child. Writing to a client whose reader has gone must
  // fail with an error, not kill the child.
  setsid();
  signal(SIGPIPE, SIG_IGN);
  signal(SIGHUP, SIG_IGN);

  // Kept handles in 0, 1 or 2 move up, so the null device can take those
  for (u32 i = 0; i < keep_count; i++) {
    if (keep[i] < 3) {
      int moved = fcntl((int)keep[i], F_DUPFD_CLOEXEC, 3);
      if (moved >= 0) {
        keep[i] = (u64)moved;
      }
    }
  }
  int null = open("/dev/null", O_RDWR | O_CLOEXEC);
  if (null >= 0) {
    dup2(null, 0);
    dup2(null, 1);
    dup2(null, 2);
    if (null > 2) {
      close(null);
    }
  }

  // Everything else inherited goes, such as a build system's output pipes
  // and jobserver descriptors, which it waits on until every holder closes.
  // Without /dev/fd, as in a container with no /proc, every number up to the
  // limit is tried.
  if (platform_posix_close_listed(keep, keep_count)) {
    return PLATFORM_DETACH_CHILD;
  }
  long max = 1024;
  struct rlimit limit;
  if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY) {
    max = (long)limit.rlim_cur;
  }
  if (max > 65536) {
    max = 65536;
  }
  for (long fd = 3; fd < max; fd++) {
    if (!platform_posix_is_kept(fd, keep, keep_count)) {
      close((int)fd);
    }
  }
  return PLATFORM_DETACH_CHILD;
}

#endif

// Windows

#if defined(_WIN32)

static u32 platform_win32_cpu_count(void) {
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  return info.dwNumberOfProcessors > 0 ? (u32)info.dwNumberOfProcessors : 1;
}

static u64 platform_win32_time_ns(void) {
  LARGE_INTEGER freq, count;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&count);
  u64 f = (u64)freq.QuadPart, c = (u64)count.QuadPart;
  return c / f * 1000000000u + c % f * 1000000000u / f;
}

static i64 platform_win32_utc_offset_s(i64 t) {
  (void)t;
  TIME_ZONE_INFORMATION tz;
  DWORD r = GetTimeZoneInformation(&tz);
  LONG bias = tz.Bias + (r == TIME_ZONE_ID_DAYLIGHT ? tz.DaylightBias : 0);
  return -(i64)bias * 60;
}

// Windows has no system headers of its own: they come with -I or INCLUDE
static bool platform_win32_default_sysroot(const char *developer_dir,
                                           char *dst, u64 cap) {
  (void)developer_dir;
  if (cap == 0) {
    return false;
  }
  dst[0] = 0;
  return true;
}

static const PlatformIncludeDir PLATFORM_INCLUDE_DIRS[] = {{"", false}};

static i64 platform_win32_wall_ns(void) {
  FILETIME ft;
  GetSystemTimePreciseAsFileTime(&ft);
  LARGE_INTEGER t;
  t.LowPart = ft.dwLowDateTime;
  t.HighPart = (LONG)ft.dwHighDateTime;
  return platform_win32_unix_ns(t);
}

static void platform_win32_sleep_ns(u64 ns) { Sleep((DWORD)(ns / 1000000u)); }

static u64 platform_win32_process_id(void) {
  return (u64)GetCurrentProcessId();
}

static u32 platform_win32_user_id(void) { return 0; }

static char **platform_win32_environment(void) { return _environ; }

static const char *platform_win32_env_get(const char *name) {
  return getenv(name);
}

static bool platform_win32_working_dir(char *dst, u64 cap) {
  DWORD n = GetCurrentDirectoryA((DWORD)cap, dst);
  return n > 0 && n < cap;
}

static u32 platform_win32_umask(void) { return 0; }

static void platform_win32_process_exit(i32 status) {
  ExitProcess((UINT)status);
}

// Running child processes is not supported on Windows yet
static bool platform_win32_spawn(char *const *argv, const char *cwd, char **envp,
                                 PlatformFile out, PlatformFile err, i32 *status) {
  (void)argv;
  (void)cwd;
  (void)envp;
  (void)out;
  (void)err;
  (void)status;
  return false;
}

static bool platform_win32_temp_path(char *out, u64 cap, char *const *envp, const char *name) {
  (void)out;
  (void)cap;
  (void)envp;
  (void)name;
  return false;
}

static bool platform_win32_process_run(char *const *argv, u8 *out, u64 out_cap,
                                       u64 *out_len, i32 *status) {
  (void)argv;
  (void)out;
  (void)out_cap;
  (void)out_len;
  (void)status;
  return false;
}

// The compile server needs fork and descriptor passing, which Windows lacks,
// so the compiler always runs in-process there
static PlatformDetach platform_win32_detach(u64 *keep, u32 keep_count) {
  (void)keep;
  (void)keep_count;
  return PLATFORM_DETACH_FAILED;
}

#endif

// OS-agnostic

u32 platform_cpu_count(void) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_cpu_count();
#elif defined(_WIN32)
  return platform_win32_cpu_count();
#else
#error "unsupported OS"
#endif
}

// Calendar time in nanoseconds since 1970, UTC, to compare with file times.
// It can jump, so intervals use platform_time_ns.
i64 platform_wall_ns(void) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_wall_ns();
#elif defined(_WIN32)
  return platform_win32_wall_ns();
#else
#error "unsupported OS"
#endif
}

// Seconds local time is ahead of UTC at time t, in seconds since 1970
i64 platform_utc_offset_s(i64 t) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_utc_offset_s(t);
#elif defined(_WIN32)
  return platform_win32_utc_offset_s(t);
#else
#error "unsupported OS"
#endif
}

// The root the system's headers are under when no --sysroot, -isysroot or
// SDKROOT names one. developer_dir is DEVELOPER_DIR, or NULL.
bool platform_default_sysroot(const char *developer_dir, char *dst, u64 cap) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_default_sysroot(developer_dir, dst, cap);
#elif defined(_WIN32)
  return platform_win32_default_sysroot(developer_dir, dst, cap);
#else
#error "unsupported OS"
#endif
}

// The system's header directories, relative to the sysroot, in search order
u32 platform_include_dirs(const PlatformIncludeDir **out) {
  *out = PLATFORM_INCLUDE_DIRS;
  return (u32)(sizeof(PLATFORM_INCLUDE_DIRS) / sizeof(PLATFORM_INCLUDE_DIRS[0]));
}

// Monotonic time in nanoseconds, for intervals only
u64 platform_time_ns(void) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_time_ns();
#elif defined(_WIN32)
  return platform_win32_time_ns();
#else
#error "unsupported OS"
#endif
}

void platform_sleep_ns(u64 ns) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_sleep_ns(ns);
#elif defined(_WIN32)
  platform_win32_sleep_ns(ns);
#else
#error "unsupported OS"
#endif
}

u64 platform_process_id(void) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_process_id();
#elif defined(_WIN32)
  return platform_win32_process_id();
#else
#error "unsupported OS"
#endif
}

u32 platform_user_id(void) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_user_id();
#elif defined(_WIN32)
  return platform_win32_user_id();
#else
#error "unsupported OS"
#endif
}

// The process's environment as NAME=value strings, ending with NULL
char **platform_environment(void) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_environment();
#elif defined(_WIN32)
  return platform_win32_environment();
#else
#error "unsupported OS"
#endif
}

// Returns NULL if the variable is unset
const char *platform_env_get(const char *name) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_env_get(name);
#elif defined(_WIN32)
  return platform_win32_env_get(name);
#else
#error "unsupported OS"
#endif
}

// Writes the absolute working directory to dst. Returns false if it does not
// fit in cap bytes, terminator included, or cannot be read.
bool platform_working_dir(char *dst, u64 cap) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_working_dir(dst, cap);
#elif defined(_WIN32)
  return platform_win32_working_dir(dst, cap);
#else
#error "unsupported OS"
#endif
}

// The permission bits new files must not get. Call only while one thread runs.
u32 platform_umask(void) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_umask();
#elif defined(_WIN32)
  return platform_win32_umask();
#else
#error "unsupported OS"
#endif
}

// Ends the process at once, without running exit handlers
_Noreturn void platform_process_exit(i32 status) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_process_exit(status);
#elif defined(_WIN32)
  platform_win32_process_exit(status);
#else
#error "unsupported OS"
#endif
  for (;;) {
  }
}

// Runs a program, found through the search path, and waits for it. When out
// is not NULL, its standard output is captured into out, up to out_cap bytes,
// with the length in out_len. status gets its exit status, or 128 plus the
// signal that ended it. Returns false if it cannot be started.
bool platform_process_run(char *const *argv, u8 *out, u64 out_cap,
                          u64 *out_len, i32 *status) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_process_run(argv, out, out_cap, out_len, status);
#elif defined(_WIN32)
  return platform_win32_process_run(argv, out, out_cap, out_len, status);
#else
#error "unsupported OS"
#endif
}

// Runs a program, found through the search path, in the directory cwd with
// the environment envp, its standard output and error going to out and err,
// and waits for it. status gets its exit status. Returns false if it cannot
// be started.
bool platform_spawn(char *const *argv, const char *cwd, char **envp, PlatformFile out,
                    PlatformFile err, i32 *status) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_spawn(argv, cwd, envp, out, err, status);
#elif defined(_WIN32)
  return platform_win32_spawn(argv, cwd, envp, out, err, status);
#else
#error "unsupported OS"
#endif
}

// The program that links objects into programs: the C compiler driver the
// system provides
const char *platform_link_driver(void) {
#if defined(__APPLE__) || defined(__linux__)
  return "cc";
#elif defined(_WIN32)
  return "link";
#else
#error "unsupported OS"
#endif
}

// Writes into out the path of a temporary file named name, in the directory
// the environment envp gives for temporary files
bool platform_temp_path(char *out, u64 cap, char *const *envp, const char *name) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_temp_path(out, cap, envp, name);
#elif defined(_WIN32)
  return platform_win32_temp_path(out, cap, envp, name);
#else
#error "unsupported OS"
#endif
}

// Forks a child that runs detached: in its own session, with standard input,
// output and error on the null device, and with every inherited handle closed
// except those in keep. Handles in keep may get new values in the child, which
// are written back to keep. Call only while one thread runs.
PlatformDetach platform_detach(u64 *keep, u32 keep_count) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_detach(keep, keep_count);
#elif defined(_WIN32)
  return platform_win32_detach(keep, keep_count);
#else
#error "unsupported OS"
#endif
}

// --------------------------------------
// OS: threads
//
// A thread runs fn(arg) and is never joined. The PlatformThread must outlive
// the thread. Mutex and condition storage is sized for the largest platform
// type and used only through these functions.

typedef struct {
  void (*fn)(void *arg);
  void *arg;
} PlatformThread;

typedef struct {
  _Alignas(16) u8 storage[64];
} PlatformMutex;

typedef struct {
  _Alignas(16) u8 storage[64];
} PlatformCond;

// POSIX (Linux, macOS)

#if defined(__APPLE__) || defined(__linux__)

_Static_assert(sizeof(pthread_mutex_t) <= sizeof(PlatformMutex),
               "PlatformMutex is too small");
_Static_assert(sizeof(pthread_cond_t) <= sizeof(PlatformCond),
               "PlatformCond is too small");

static void *platform_posix_thread_entry(void *p) {
  PlatformThread *t = p;
  t->fn(t->arg);
  return NULL;
}

static bool platform_posix_thread_start(PlatformThread *t) {
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, PLATFORM_THREAD_STACK);
  pthread_t id;
  int r = pthread_create(&id, &attr, platform_posix_thread_entry, t);
  pthread_attr_destroy(&attr);
  if (r != 0) {
    return false;
  }
  pthread_detach(id);
  return true;
}

#define PLATFORM_POSIX_MUTEX(m) ((pthread_mutex_t *)(void *)(m)->storage)
#define PLATFORM_POSIX_COND(c) ((pthread_cond_t *)(void *)(c)->storage)

static void platform_posix_mutex_init(PlatformMutex *m) {
  pthread_mutex_init(PLATFORM_POSIX_MUTEX(m), NULL);
}
static void platform_posix_mutex_lock(PlatformMutex *m) {
  pthread_mutex_lock(PLATFORM_POSIX_MUTEX(m));
}
static void platform_posix_mutex_unlock(PlatformMutex *m) {
  pthread_mutex_unlock(PLATFORM_POSIX_MUTEX(m));
}
static void platform_posix_cond_init(PlatformCond *c) {
  pthread_cond_init(PLATFORM_POSIX_COND(c), NULL);
}
static void platform_posix_cond_wait(PlatformCond *c, PlatformMutex *m) {
  pthread_cond_wait(PLATFORM_POSIX_COND(c), PLATFORM_POSIX_MUTEX(m));
}
static void platform_posix_cond_signal(PlatformCond *c) {
  pthread_cond_signal(PLATFORM_POSIX_COND(c));
}

static void platform_posix_cond_broadcast(PlatformCond *c) {
  pthread_cond_broadcast(PLATFORM_POSIX_COND(c));
}

#endif

// Windows

#if defined(_WIN32)

static DWORD WINAPI platform_win32_thread_entry(LPVOID p) {
  PlatformThread *t = p;
  t->fn(t->arg);
  return 0;
}

static bool platform_win32_thread_start(PlatformThread *t) {
  HANDLE h = CreateThread(NULL, (SIZE_T)PLATFORM_THREAD_STACK,
                          platform_win32_thread_entry, t,
                          STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
  if (h == NULL) {
    return false;
  }
  CloseHandle(h);
  return true;
}

#define PLATFORM_WIN32_LOCK(m) ((SRWLOCK *)(void *)(m)->storage)
#define PLATFORM_WIN32_COND(c) ((CONDITION_VARIABLE *)(void *)(c)->storage)

static void platform_win32_mutex_init(PlatformMutex *m) {
  InitializeSRWLock(PLATFORM_WIN32_LOCK(m));
}
static void platform_win32_mutex_lock(PlatformMutex *m) {
  AcquireSRWLockExclusive(PLATFORM_WIN32_LOCK(m));
}
static void platform_win32_mutex_unlock(PlatformMutex *m) {
  ReleaseSRWLockExclusive(PLATFORM_WIN32_LOCK(m));
}
static void platform_win32_cond_init(PlatformCond *c) {
  InitializeConditionVariable(PLATFORM_WIN32_COND(c));
}
static void platform_win32_cond_wait(PlatformCond *c, PlatformMutex *m) {
  SleepConditionVariableSRW(PLATFORM_WIN32_COND(c), PLATFORM_WIN32_LOCK(m),
                            INFINITE, 0);
}
static void platform_win32_cond_signal(PlatformCond *c) {
  WakeConditionVariable(PLATFORM_WIN32_COND(c));
}

static void platform_win32_cond_broadcast(PlatformCond *c) {
  WakeAllConditionVariable(PLATFORM_WIN32_COND(c));
}

#endif

// OS-agnostic

// Returns false if the thread cannot be started
bool platform_thread_start(PlatformThread *t, void (*fn)(void *), void *arg) {
  t->fn = fn;
  t->arg = arg;
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_thread_start(t);
#elif defined(_WIN32)
  return platform_win32_thread_start(t);
#else
#error "unsupported OS"
#endif
}

void platform_mutex_init(PlatformMutex *m) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_mutex_init(m);
#elif defined(_WIN32)
  platform_win32_mutex_init(m);
#else
#error "unsupported OS"
#endif
}

void platform_mutex_lock(PlatformMutex *m) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_mutex_lock(m);
#elif defined(_WIN32)
  platform_win32_mutex_lock(m);
#else
#error "unsupported OS"
#endif
}

void platform_mutex_unlock(PlatformMutex *m) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_mutex_unlock(m);
#elif defined(_WIN32)
  platform_win32_mutex_unlock(m);
#else
#error "unsupported OS"
#endif
}

void platform_cond_init(PlatformCond *c) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_cond_init(c);
#elif defined(_WIN32)
  platform_win32_cond_init(c);
#else
#error "unsupported OS"
#endif
}

// Releases m, waits for a signal and takes m again. It can also wake with no
// signal, so callers wait in a loop that checks their condition.
void platform_cond_wait(PlatformCond *c, PlatformMutex *m) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_cond_wait(c, m);
#elif defined(_WIN32)
  platform_win32_cond_wait(c, m);
#else
#error "unsupported OS"
#endif
}

void platform_cond_signal(PlatformCond *c) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_cond_signal(c);
#elif defined(_WIN32)
  platform_win32_cond_signal(c);
#else
#error "unsupported OS"
#endif
}

// Wakes every thread waiting on c
void platform_cond_broadcast(PlatformCond *c) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_cond_broadcast(c);
#elif defined(_WIN32)
  platform_win32_cond_broadcast(c);
#else
#error "unsupported OS"
#endif
}

// --------------------------------------
// OS: local sockets and locks
//
// Local sockets connect the compiler's client and server on one machine. A
// socket path is a boundary string of at most PLATFORM_IPC_PATH_MAX bytes,
// terminator included, the smallest limit among supported OSes. A message can
// carry up to PLATFORM_IPC_FILES_MAX open files, which arrive as new handles
// owned by the receiver.
//
// Writing to a socket whose peer has gone fails with an error and never
// raises a signal.

#define PLATFORM_IPC_PATH_MAX 104
#define PLATFORM_IPC_FILES_MAX 8

typedef struct {
  u64 handle;
} PlatformSocket;

// POSIX (Linux, macOS)

#if defined(__APPLE__) || defined(__linux__)

#if defined(MSG_NOSIGNAL)
#define PLATFORM_POSIX_SEND_FLAGS MSG_NOSIGNAL
#else
#define PLATFORM_POSIX_SEND_FLAGS 0
#endif

#if defined(MSG_CMSG_CLOEXEC)
#define PLATFORM_POSIX_RECV_FLAGS MSG_CMSG_CLOEXEC
#else
#define PLATFORM_POSIX_RECV_FLAGS 0
#endif

static bool platform_posix_ipc_address(const char *path,
                                       struct sockaddr_un *addr) {
  u64 len = strlen(path);
  if (len >= PLATFORM_IPC_PATH_MAX || len >= sizeof(addr->sun_path)) {
    return false;
  }
  memset(addr, 0, sizeof(*addr));
  addr->sun_family = AF_UNIX;
  memcpy(addr->sun_path, path, len);
  return true;
}

// macOS has no MSG_NOSIGNAL for every call, so each socket opts out instead
static void platform_posix_ipc_prepare(int fd) {
  fcntl(fd, F_SETFD, FD_CLOEXEC);
#if defined(SO_NOSIGPIPE)
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

static int platform_posix_ipc_socket(void) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd >= 0) {
    platform_posix_ipc_prepare(fd);
  }
  return fd;
}

static bool platform_posix_ipc_connect(const char *path, PlatformSocket *out) {
  struct sockaddr_un addr;
  if (!platform_posix_ipc_address(path, &addr)) {
    return false;
  }
  int fd = platform_posix_ipc_socket();
  if (fd < 0) {
    return false;
  }
  int r;
  do {
    r = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
  } while (r != 0 && errno == EINTR);
  if (r != 0) {
    close(fd);
    return false;
  }
  out->handle = (u64)fd;
  return true;
}

// Replaces any file at path, so call it only while holding the lock that
// guards the path. The socket file is created readable and writable by its
// owner only.
static bool platform_posix_ipc_listen(const char *path, PlatformSocket *out) {
  struct sockaddr_un addr;
  if (!platform_posix_ipc_address(path, &addr)) {
    return false;
  }
  int fd = platform_posix_ipc_socket();
  if (fd < 0) {
    return false;
  }
  unlink(path);
  mode_t mask = umask(077);
  int r = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
  umask(mask);
  if (r != 0 || listen(fd, SOMAXCONN) != 0) {
    close(fd);
    return false;
  }
  out->handle = (u64)fd;
  return true;
}

static bool platform_posix_ipc_accept(PlatformSocket listener,
                                      PlatformSocket *out) {
  int fd;
  do {
    fd = accept((int)listener.handle, NULL, NULL);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return false;
  }
  platform_posix_ipc_prepare(fd);
  out->handle = (u64)fd;
  return true;
}

static bool platform_posix_ipc_peer_is_same_user(PlatformSocket s) {
#if defined(__APPLE__)
  uid_t uid;
  gid_t gid;
  if (getpeereid((int)s.handle, &uid, &gid) != 0) {
    return false;
  }
  return uid == getuid();
#else
  struct ucred cred;
  socklen_t len = sizeof(cred);
  if (getsockopt((int)s.handle, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
    return false;
  }
  return cred.uid == getuid();
#endif
}

static bool platform_posix_ipc_send(PlatformSocket s, const void *src, u64 len,
                                    const PlatformFile *files,
                                    u32 file_count) {
  int fd = (int)s.handle;
  const u8 *p = src;

  // The files ride on the first chunk; the rest is plain data
  union {
    struct cmsghdr align;
    char buf[CMSG_SPACE(sizeof(int) * PLATFORM_IPC_FILES_MAX)];
  } control;
  struct iovec iov = {.iov_base = (void *)p, .iov_len = (size_t)len};
  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  if (file_count > 0) {
    if (file_count > PLATFORM_IPC_FILES_MAX) {
      return false;
    }
    memset(&control, 0, sizeof(control));
    msg.msg_control = control.buf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * file_count);
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int) * file_count);
    for (u32 i = 0; i < file_count; i++) {
      int f = (int)files[i].handle;
      memcpy((u8 *)CMSG_DATA(c) + i * sizeof(int), &f, sizeof(int));
    }
  }

  ssize_t n;
  do {
    n = sendmsg(fd, &msg, PLATFORM_POSIX_SEND_FLAGS);
  } while (n < 0 && errno == EINTR);
  if (n <= 0) {
    return false;
  }
  p += n;
  len -= (u64)n;

  while (len > 0) {
    n = send(fd, p, (size_t)len, PLATFORM_POSIX_SEND_FLAGS);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return false;
    }
    p += n;
    len -= (u64)n;
  }
  return true;
}

static bool platform_posix_ipc_recv(PlatformSocket s, void *dst, u64 len,
                                    PlatformFile *files, u32 file_cap,
                                    u32 *file_count) {
  int fd = (int)s.handle;
  u8 *p = dst;
  u32 got = 0;

  union {
    struct cmsghdr align;
    char buf[CMSG_SPACE(sizeof(int) * PLATFORM_IPC_FILES_MAX)];
  } control;
  struct iovec iov = {.iov_base = p, .iov_len = (size_t)len};
  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control.buf;
  msg.msg_controllen = sizeof(control.buf);

  ssize_t n;
  do {
    n = recvmsg(fd, &msg, PLATFORM_POSIX_RECV_FLAGS);
  } while (n < 0 && errno == EINTR);

  // Every received descriptor is taken before anything else is checked, so
  // none leaks: those past file_cap are closed at once
  if (n >= 0) {
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != NULL;
         c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
        continue;
      }
      u64 count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      for (u64 i = 0; i < count; i++) {
        int f;
        memcpy(&f, (u8 *)CMSG_DATA(c) + i * sizeof(int), sizeof(int));
        if (got < file_cap) {
          files[got++] = (PlatformFile){.handle = (u64)f};
        } else {
          close(f);
        }
      }
    }
  }

  bool ok = n > 0;
  if (ok) {
    p += n;
    len -= (u64)n;
  }
  while (ok && len > 0) {
    n = recv(fd, p, (size_t)len, 0);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    ok = n > 0;
    if (ok) {
      p += n;
      len -= (u64)n;
    }
  }

  if (!ok) {
    for (u32 i = 0; i < got; i++) {
      close((int)files[i].handle);
    }
    got = 0;
  }
  if (file_count != NULL) {
    *file_count = got;
  }
  return ok;
}

static void platform_posix_ipc_close(PlatformSocket s) {
  close((int)s.handle);
}

// The per-user temporary directory, then /tmp when TMPDIR is unset or the
// path would not fit in a socket address
static bool platform_posix_ipc_path(char *dst, const char *name) {
  const char *dir = getenv("TMPDIR");
  u64 len = dir != NULL ? strlen(dir) : 0;
  while (len > 1 && dir[len - 1] == '/') {
    len--;
  }
  if (len > 0) {
    int n = snprintf(dst, PLATFORM_IPC_PATH_MAX, "%.*s/%s", (int)len, dir, name);
    if (n > 0 && n < PLATFORM_IPC_PATH_MAX) {
      return true;
    }
  }
  int n = snprintf(dst, PLATFORM_IPC_PATH_MAX, "/tmp/%s", name);
  return n > 0 && n < PLATFORM_IPC_PATH_MAX;
}

static bool platform_posix_lock_try(const char *path, PlatformFile *out) {
  int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) {
    return false;
  }
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    close(fd);
    return false;
  }
  out->handle = (u64)fd;
  return true;
}

#endif

// Windows
//
// The compile server is not supported on Windows yet: every operation fails, so
// the compiler runs in-process.

#if defined(_WIN32)

static bool platform_win32_ipc_connect(const char *path, PlatformSocket *out) {
  (void)path;
  (void)out;
  return false;
}

static bool platform_win32_ipc_listen(const char *path, PlatformSocket *out) {
  (void)path;
  (void)out;
  return false;
}

static bool platform_win32_ipc_accept(PlatformSocket listener,
                                      PlatformSocket *out) {
  (void)listener;
  (void)out;
  return false;
}

static bool platform_win32_ipc_peer_is_same_user(PlatformSocket s) {
  (void)s;
  return false;
}

static bool platform_win32_ipc_send(PlatformSocket s, const void *src, u64 len,
                                    const PlatformFile *files,
                                    u32 file_count) {
  (void)s;
  (void)src;
  (void)len;
  (void)files;
  (void)file_count;
  return false;
}

static bool platform_win32_ipc_recv(PlatformSocket s, void *dst, u64 len,
                                    PlatformFile *files, u32 file_cap,
                                    u32 *file_count) {
  (void)s;
  (void)dst;
  (void)len;
  (void)files;
  (void)file_cap;
  if (file_count != NULL) {
    *file_count = 0;
  }
  return false;
}

static void platform_win32_ipc_close(PlatformSocket s) { (void)s; }

static bool platform_win32_ipc_path(char *dst, const char *name) {
  char dir[MAX_PATH + 1];
  DWORD len = GetTempPathA(sizeof(dir), dir);
  if (len == 0 || len > MAX_PATH) {
    return false;
  }
  int n = snprintf(dst, PLATFORM_IPC_PATH_MAX, "%s%s", dir, name);
  return n > 0 && n < PLATFORM_IPC_PATH_MAX;
}

static bool platform_win32_lock_try(const char *path, PlatformFile *out) {
  (void)path;
  (void)out;
  return false;
}

#endif

// OS-agnostic

// Returns false if nothing is listening at path
bool platform_ipc_connect(const char *path, PlatformSocket *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_ipc_connect(path, out);
#elif defined(_WIN32)
  return platform_win32_ipc_connect(path, out);
#else
#error "unsupported OS"
#endif
}

// Listens at path, replacing any file there. Call it only while holding the
// lock that guards path. Only the owner can connect.
bool platform_ipc_listen(const char *path, PlatformSocket *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_ipc_listen(path, out);
#elif defined(_WIN32)
  return platform_win32_ipc_listen(path, out);
#else
#error "unsupported OS"
#endif
}

// Waits for the next connection. Returns false on error.
bool platform_ipc_accept(PlatformSocket listener, PlatformSocket *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_ipc_accept(listener, out);
#elif defined(_WIN32)
  return platform_win32_ipc_accept(listener, out);
#else
#error "unsupported OS"
#endif
}

// Whether the process at the other end runs as the same user as this one
bool platform_ipc_peer_is_same_user(PlatformSocket s) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_ipc_peer_is_same_user(s);
#elif defined(_WIN32)
  return platform_win32_ipc_peer_is_same_user(s);
#else
#error "unsupported OS"
#endif
}

// Sends len bytes, with file_count open files attached to the first byte. The
// sender keeps its own handles. Returns false on error.
bool platform_ipc_send(PlatformSocket s, const void *src, u64 len,
                       const PlatformFile *files, u32 file_count) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_ipc_send(s, src, len, files, file_count);
#elif defined(_WIN32)
  return platform_win32_ipc_send(s, src, len, files, file_count);
#else
#error "unsupported OS"
#endif
}

// Receives exactly len bytes. Files attached to the first byte are stored in
// files, up to file_cap of them, and counted in file_count, which may be NULL
// when file_cap is 0; files past file_cap are closed. Returns false if the
// peer closes first or on error, and then keeps no files.
bool platform_ipc_recv(PlatformSocket s, void *dst, u64 len,
                       PlatformFile *files, u32 file_cap, u32 *file_count) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_ipc_recv(s, dst, len, files, file_cap, file_count);
#elif defined(_WIN32)
  return platform_win32_ipc_recv(s, dst, len, files, file_cap, file_count);
#else
#error "unsupported OS"
#endif
}

void platform_ipc_close(PlatformSocket s) {
#if defined(__APPLE__) || defined(__linux__)
  platform_posix_ipc_close(s);
#elif defined(_WIN32)
  platform_win32_ipc_close(s);
#else
#error "unsupported OS"
#endif
}

// Writes to dst, PLATFORM_IPC_PATH_MAX bytes, the path of a file named name in
// the directory this OS uses for a user's temporary files, choosing one short
// enough for a socket address. Returns false if no such path fits.
bool platform_ipc_path(char *dst, const char *name) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_ipc_path(dst, name);
#elif defined(_WIN32)
  return platform_win32_ipc_path(dst, name);
#else
#error "unsupported OS"
#endif
}

// Takes an exclusive lock on the file at path, creating it if needed, without
// waiting. Returns false if another process holds it. The lock lasts until
// every handle to the open file is closed, including copies in forked
// children, or the holders exit.
bool platform_lock_try(const char *path, PlatformFile *out) {
#if defined(__APPLE__) || defined(__linux__)
  return platform_posix_lock_try(path, out);
#elif defined(_WIN32)
  return platform_win32_lock_try(path, out);
#else
#error "unsupported OS"
#endif
}

// --------------------------------------
// Strings
// TODO: add strings, they're going to be arena-backed but *I think* they can be
// agnostic to that fact

// Strings are immutable
typedef struct {
  u64 len;
  const u8 *str;
} String;

// Creates a new string starting at buffer[0]
String StringNew(usize len, u8 *str, u8 *buffer) {
  memcpy(buffer, str, len);
  return (String){.len = len, .str = buffer};
}

// An internal string is a pointer to its first byte with its length, a u32,
// in the four bytes before it
static inline u32 StrLen(const u8 *s) {
  u32 n;
  memcpy(&n, s - 4, 4);
  return n;
}

// --------------------------------------
// Arenas

typedef struct Arena {
  u64 reserved;
  u64 committed;
  u64 offset;
  struct Arena *next;
} Arena;

static inline u64 align_up_pow2(u64 x) {
  if (x <= 1)
    return 1;
  // Subtract 1 to keep exact powers of two from doubling
  x -= 1;
  x |= x >> 1;
  x |= x >> 2;
  x |= x >> 4;
  x |= x >> 8;
  x |= x >> 16;
  x |= x >> 32;
  return x + 1;
}

#define ALIGN_UP(x) align_up_pow2((u64)(x))

static Arena SENTINEL = {0};

Arena *ArenaNew(u64 size) {
  u64 page_size = platform_page_size();
  if (size < page_size) {
    size = page_size;
  }
  size = ALIGN_UP(size);

  void *arena = platform_reserve(size);
  if (arena == NULL) {
    exit(2);
  }
  if (!platform_commit(arena, page_size)) {
    exit(2);
  }

  u64 header_size = ALIGN_UP(sizeof(Arena));

  Arena header = {.reserved = size,
                  .committed = page_size,
                  .offset = header_size,
                  .next = (&SENTINEL)};

  memcpy(arena, &header, sizeof(header));
  return arena;
}

void *ArenaPush(Arena *arena, u64 size, u64 align) {
  // Round offset up to a multiple of align
  u64 start = (arena->offset + align - 1) & ~(align - 1);

  // start < offset means the rounding wrapped around.
  if (start < arena->offset || start > arena->reserved ||
      size > arena->reserved - start) {
    exit(2);
  }
  u64 end = start + size;

  if (end > arena->committed) {
    // Round end up to a multiple of step, without going past the reservation
    u64 step = platform_page_size();
    u64 new_committed = (end + step - 1) & ~(step - 1);
    if (new_committed > arena->reserved) {
      new_committed = arena->reserved;
    }
    if (!platform_commit((u8 *)arena + arena->committed,
                         new_committed - arena->committed)) {
      exit(2);
    }
    arena->committed = new_committed;
  }

  arena->offset = end;
  return (u8 *)arena + start;
}

// Rolls the arena back to an earlier offset.
void ArenaPopTo(Arena *arena, u64 offset) {
  u64 header_size = ALIGN_UP(sizeof(Arena));
  if (offset < header_size) {
    offset = header_size;
  }
  if (offset < arena->offset) {
    arena->offset = offset;
  }
}

// Frees the last size bytes pushed. Popping more than was pushed empties the
// arena.
void ArenaPop(Arena *arena, u64 size) {
  u64 offset = size < arena->offset ? arena->offset - size : 0;
  ArenaPopTo(arena, offset);
}

// Gives the whole reservation back to the OS. The arena must not be used after.
void ArenaRelease(Arena *arena) { platform_release(arena, arena->reserved); }

// --------------------------------------
// Temporary arena scopes
//
// A scope saves the arena's offset and restores it at the end, freeing
// everything pushed in between. Scopes nest like stack frames: end them in the
// reverse order they began.

typedef struct {
  Arena *arena;
  u64 offset;
} ArenaTemp;

ArenaTemp ArenaTempBegin(Arena *arena) {
  return (ArenaTemp){.arena = arena, .offset = arena->offset};
}

void ArenaTempEnd(ArenaTemp temp) { ArenaPopTo(temp.arena, temp.offset); }

// --------------------------------------
// Growing buffers
//
// A Buf is a byte array that grows in place, in an arena that holds nothing
// else, so each growth extends the same block and data never moves. Resetting
// keeps the committed pages for the next use. Arrays that grow while being
// built, such as a file's tokens, each get one.

typedef struct {
  Arena *arena;
  u8 *data;
  u64 len;
  u64 cap;
} Buf;

void BufInit(Buf *b, u64 reserve) {
  b->arena = ArenaNew(reserve);
  b->data = ArenaPush(b->arena, 0, 64);
  b->len = 0;
  b->cap = 0;
}

// Makes room for at least n more bytes past len
void BufGrow(Buf *b, u64 n) {
  u64 add = b->cap > 0 ? b->cap : 4096;
  while (b->cap + add < b->len + n) {
    add *= 2;
  }
  ArenaPush(b->arena, add, 1);
  b->cap += add;
}

// Appends n bytes and returns where they go
static inline void *BufExtend(Buf *b, u64 n) {
  if (b->len + n > b->cap) {
    BufGrow(b, n);
  }
  void *p = b->data + b->len;
  b->len += n;
  return p;
}

static inline void BufAppend(Buf *b, const void *src, u64 n) {
  memcpy(BufExtend(b, n), src, n);
}

void BufReset(Buf *b) { b->len = 0; }

void BufRelease(Buf *b) {
  ArenaRelease(b->arena);
  memset(b, 0, sizeof(*b));
}

// --------------------------------------
// Hashing
//
// A 128-bit hash of a byte stream, fed in pieces of any size, which names
// file contents in caches: two files with the same hash are taken to be the
// same. It is not meant to resist inputs made to collide. Four 64-bit lanes
// take 32 bytes at a time, as xxHash64 does, and two different mixes of the
// lanes, the tail and the length give the two halves. It runs at several GB/s,
// well past the lexer.

#define HASH_P1 0x9E3779B185EBCA87ull
#define HASH_P2 0xC2B2AE3D27D4EB4Full
#define HASH_P3 0x165667B19E3779F9ull
#define HASH_P4 0x85EBCA77C2B2AE63ull
#define HASH_P5 0x27D4EB2F165667C5ull

typedef struct {
  u64 lo, hi;
} Hash128;

typedef struct {
  u64 lane[4];
  u64 total;   // bytes fed
  u8 tail[32]; // bytes not yet in a full stripe
  u32 tail_len;
} HashState;

static inline u64 hash_rotl(u64 x, u32 r) { return x << r | x >> (64 - r); }

static inline u64 hash_round(u64 acc, u64 input) {
  acc += input * HASH_P2;
  return hash_rotl(acc, 31) * HASH_P1;
}

static inline u64 hash_avalanche(u64 h) {
  h ^= h >> 33;
  h *= HASH_P2;
  h ^= h >> 29;
  h *= HASH_P3;
  return h ^ h >> 32;
}

static inline bool hash_equal(Hash128 a, Hash128 b) {
  return a.lo == b.lo && a.hi == b.hi;
}

void hash_init(HashState *h) {
  memset(h, 0, sizeof(*h));
  h->lane[0] = HASH_P1 + HASH_P2;
  h->lane[1] = HASH_P2;
  h->lane[2] = 0;
  h->lane[3] = (u64)0 - HASH_P1;
}

static inline void hash_stripe(HashState *h, const u8 *p) {
  h->lane[0] = hash_round(h->lane[0], load_u64_le(p));
  h->lane[1] = hash_round(h->lane[1], load_u64_le(p + 8));
  h->lane[2] = hash_round(h->lane[2], load_u64_le(p + 16));
  h->lane[3] = hash_round(h->lane[3], load_u64_le(p + 24));
}

void hash_update(HashState *h, const void *data, u64 len) {
  const u8 *p = data;
  h->total += len;
  if (h->tail_len > 0) {
    u64 take = 32 - h->tail_len < len ? 32 - h->tail_len : len;
    memcpy(h->tail + h->tail_len, p, take);
    h->tail_len += (u32)take;
    p += take;
    len -= take;
    if (h->tail_len < 32) {
      return;
    }
    hash_stripe(h, h->tail);
    h->tail_len = 0;
  }
  while (len >= 32) {
    hash_stripe(h, p);
    p += 32;
    len -= 32;
  }
  memcpy(h->tail, p, len);
  h->tail_len = (u32)len;
}

// One half of the result, from the lanes taken in the order given
static u64 hash_half(const HashState *h, u32 a, u32 b, u32 c, u32 d, u64 seed) {
  u64 x = hash_rotl(h->lane[a], 1) + hash_rotl(h->lane[b], 7) +
          hash_rotl(h->lane[c], 12) + hash_rotl(h->lane[d], 18);
  for (u32 i = 0; i < 4; i++) {
    x = (x ^ hash_round(0, h->lane[(a + i) & 3])) * HASH_P1 + HASH_P4;
  }
  x += h->total ^ seed;
  u32 i = 0;
  for (; i + 8 <= h->tail_len; i += 8) {
    x ^= hash_round(0, load_u64_le(h->tail + i));
    x = hash_rotl(x, 27) * HASH_P1 + HASH_P4;
  }
  for (; i < h->tail_len; i++) {
    x ^= h->tail[i] * HASH_P5;
    x = hash_rotl(x, 11) * HASH_P1;
  }
  return hash_avalanche(x);
}

Hash128 hash_final(const HashState *h) {
  return (Hash128){.lo = hash_half(h, 0, 1, 2, 3, 0),
                   .hi = hash_half(h, 2, 3, 0, 1, HASH_P5)};
}

Hash128 hash_bytes(const void *data, u64 len) {
  HashState h;
  hash_init(&h);
  hash_update(&h, data, len);
  return hash_final(&h);
}

// --------------------------------------
// File streams
//
// A file stream reads a file through a window that refills as the reader
// advances, so a file of any size needs only window-sized memory.
//
// The window's valid bytes are followed by FILE_STREAM_PAD zero bytes, so a
// scanner can stop on a zero byte instead of checking bounds. On a zero byte it
// compares its position with data + len to tell the end of the window from a
// zero byte inside the file.
//
// The stream hashes every byte it reads, so whoever reads a file to its end
// also has the hash of its contents, from FileStreamHash.
//
// A refill keeps the bytes from a position the caller gives, such as the start
// of the token being scanned, and moves them to the front of the window. The
// window doubles in place only when the kept bytes fill it, which takes a
// single token longer than the window.

#define FILE_STREAM_PAD 64
#define FILE_STREAM_WINDOW ((u64)1 << 20)

// Address space to reserve for a window arena, which bounds the longest
// token. Only the pages the window touches are committed.
#define FILE_STREAM_RESERVE ((u64)1 << 32)

typedef struct {
  PlatformFile file;
  bool owns_file;
  bool sized; // size holds the file's size when it was opened
  u64 size;
  Arena *arena; // holds only the window, from arena_start, so it grows in place
  u64 arena_start;
  u8 *data;     // data[len .. len + FILE_STREAM_PAD) are zero
  u64 len;      // valid bytes in the window
  u64 cap;      // window capacity, padding excluded
  u64 base;     // file offset of data[0]
  bool eof;     // the file has no bytes past the window
  bool error;   // a read failed; eof is set too
  HashState hash; // of every byte read so far
} FileStream;

// Keeps the bytes from keep to the end of the valid data, moves them to the
// front of the window and reads after them until the window is full or the
// file ends. keep must point into data[0 .. len]. Afterwards the kept bytes
// start at data, so a position p at or after keep becomes data + (p - keep).
// Returns false if no new bytes arrived, which means the file has ended.
bool FileStreamRefill(FileStream *s, u8 *keep) {
  u64 dropped = (u64)(keep - s->data);
  u64 kept = s->len - dropped;
  if (dropped > 0) {
    memmove(s->data, keep, kept);
  }
  s->base += dropped;
  s->len = kept;

  if (s->len == s->cap && !s->eof) {
    // The window is the arena's last allocation, so this extends it in place
    ArenaPush(s->arena, s->cap, 1);
    s->cap *= 2;
  }

  while (!s->eof && s->len < s->cap) {
    // A regular file read to the size it had when opened is done: this
    // saves the read that would return 0. Bytes appended since are not seen.
    if (s->sized && s->base + s->len >= s->size) {
      s->eof = true;
      break;
    }
    i64 n = platform_file_read(s->file, s->data + s->len, s->cap - s->len);
    if (n <= 0) {
      s->eof = true;
      s->error = n < 0;
      break;
    }
    hash_update(&s->hash, s->data + s->len, (u64)n);
    s->len += (u64)n;
  }

  memset(s->data + s->len, 0, FILE_STREAM_PAD);
  return s->len > kept;
}

// Reads an open file through a window in window_arena, which must hold
// nothing allocated after the window while the stream is open, and fills the
// first window. The stream does not close file. window is the initial
// capacity in bytes; pass FILE_STREAM_WINDOW unless testing.
void FileStreamOpenFile(FileStream *s, PlatformFile file, Arena *window_arena,
                        u64 window) {
  memset(s, 0, sizeof(*s));
  s->file = file;
  s->arena = window_arena;
  s->arena_start = window_arena->offset;
  s->sized = platform_file_size(file, &s->size);
  hash_init(&s->hash);
  s->cap = window;
  s->data = ArenaPush(s->arena, window + FILE_STREAM_PAD, FILE_STREAM_PAD);
  FileStreamRefill(s, s->data);
}

// Opens a file by path as FileStreamOpenFile does, and closes it with the
// stream. Returns false if the file cannot be opened.
bool FileStreamOpen(FileStream *s, const char *path, Arena *window_arena,
                    u64 window) {
  PlatformFile file;
  if (!platform_file_open(path, &file)) {
    return false;
  }
  FileStreamOpenFile(s, file, window_arena, window);
  s->owns_file = true;
  return true;
}

// The hash of the whole file, once the stream has reached its end
Hash128 FileStreamHash(const FileStream *s) { return hash_final(&s->hash); }

// Frees the window, so the arena's next stream reuses its pages
void FileStreamClose(FileStream *s) {
  if (s->owns_file) {
    platform_file_close(s->file);
  }
  ArenaPopTo(s->arena, s->arena_start);
  memset(s, 0, sizeof(*s));
}

// --------------------------------------
// Work pool
//
// A fixed set of worker threads runs work items from queues: the server's
// requests, the jobs a request splits into, and anything else the compiler
// runs in parallel. An item is a function and its argument. It may belong to
// a group, which counts the group's unfinished items, so that whoever
// submitted them can wait for them all.
//
// Items have two priorities. Jobs run before requests, so the requests
// already running finish before new ones start. A thread that waits for a
// group runs queued jobs while it waits: no thread idles while there is work,
// and a job that waits for jobs of its own cannot deadlock the pool, however
// deep the waits nest. A waiting thread never takes a request, which could
// hold it far longer than the group it waits for.
//
// Every thread that runs items has a WorkCtx:
// - arena: scratch for the item being run. An item frees what it pushes
//   before it returns, with an ArenaTemp; a thread may run a job in the
//   middle of its own item while it waits, on top of that item's data.
// - local_arena and local: state that lasts as long as the thread, such as
//   a lexer and its buffers, made on first use and reused by every item.
//   local holds one slot per part of the compiler that keeps such state.
//
// The thread that starts the pool, its owner, gets a WorkCtx too, so it can
// submit items and wait for them, running jobs as the workers do.

#define WORK_QUEUE_CAP ((u32)1 << 16) // items per priority
#define WORK_THREADS_MAX 256
#define WORK_ARENA ((u64)1 << 32)
#define WORK_LOCALS 8

typedef enum {
  WORK_JOB,     // part of something running, which may wait for it
  WORK_REQUEST, // a whole request; nothing waits for it
  WORK_PRIORITIES,
} WorkPriority;

typedef struct WorkPool WorkPool;

typedef struct {
  WorkPool *pool;
  u32 index; // 0 to the pool's worker count; the owner's is the last
  Arena *arena;
  Arena *local_arena;
  void *local[WORK_LOCALS];
} WorkCtx;

typedef void WorkFn(WorkCtx *ctx, void *arg);

// Unfinished items of a group. Zero it before its first item; it is done
// when the count is back at zero. The pool's mutex guards the count.
typedef struct {
  u32 pending;
} WorkGroup;

typedef struct {
  WorkFn *fn;
  void *arg;
  WorkGroup *group;
} WorkItem;

typedef struct {
  WorkItem *items; // a ring of WORK_QUEUE_CAP
  u32 head;
  u32 count;
} WorkQueue;

struct WorkPool {
  PlatformMutex mutex;
  PlatformCond cond; // work was queued, a group finished, or a queue has room
  WorkQueue queues[WORK_PRIORITIES];
  u32 workers;
  WorkCtx ctx[WORK_THREADS_MAX + 1]; // the workers', then the owner's
  PlatformThread threads[WORK_THREADS_MAX];
};

// Takes the first item of priority p or higher. Returns false if there is
// none. Called with the mutex held.
static bool work_take(WorkPool *pool, WorkPriority p, WorkItem *out) {
  for (u32 q = 0; q <= (u32)p; q++) {
    WorkQueue *queue = &pool->queues[q];
    if (queue->count == 0) {
      continue;
    }
    *out = queue->items[queue->head];
    queue->head = (queue->head + 1) & (WORK_QUEUE_CAP - 1);
    if (queue->count-- == WORK_QUEUE_CAP) {
      platform_cond_broadcast(&pool->cond); // a submitter may wait for room
    }
    return true;
  }
  return false;
}

// Runs an item, with the mutex released, and counts it done
static void work_run(WorkCtx *ctx, WorkItem item) {
  WorkPool *pool = ctx->pool;
  platform_mutex_unlock(&pool->mutex);
  item.fn(ctx, item.arg);
  platform_mutex_lock(&pool->mutex);
  if (item.group != NULL && --item.group->pending == 0) {
    platform_cond_broadcast(&pool->cond);
  }
}

static void work_loop(void *arg) {
  WorkCtx *ctx = arg;
  WorkPool *pool = ctx->pool;
  platform_mutex_lock(&pool->mutex);
  for (;;) {
    WorkItem item;
    if (work_take(pool, WORK_REQUEST, &item)) {
      work_run(ctx, item);
    } else {
      platform_cond_wait(&pool->cond, &pool->mutex);
    }
  }
}

// Queues fn(ctx, arg) to run on some thread of the pool, as part of group if
// it is not NULL. self is the calling thread's context, or NULL for a thread
// outside the pool. When the queue is full, a thread of the pool runs the
// item itself, and any other thread waits for room.
void work_submit(WorkPool *pool, WorkCtx *self, WorkGroup *group,
                 WorkPriority priority, WorkFn *fn, void *arg) {
  WorkItem item = {.fn = fn, .arg = arg, .group = group};
  WorkQueue *queue = &pool->queues[priority];
  platform_mutex_lock(&pool->mutex);
  if (group != NULL) {
    group->pending++;
  }
  while (queue->count == WORK_QUEUE_CAP) {
    if (self != NULL) {
      work_run(self, item);
      platform_mutex_unlock(&pool->mutex);
      return;
    }
    platform_cond_wait(&pool->cond, &pool->mutex);
  }
  queue->items[(queue->head + queue->count) & (WORK_QUEUE_CAP - 1)] = item;
  queue->count++;
  // Any thread can run a job, waiting ones included, so one wakes. Only a
  // worker that waits for no group runs a request, so all wake for one.
  if (priority == WORK_JOB) {
    platform_cond_signal(&pool->cond);
  } else {
    platform_cond_broadcast(&pool->cond);
  }
  platform_mutex_unlock(&pool->mutex);
}

// Counts n more unfinished pieces of work in group that are not work items:
// work a thread does itself while others may wait for it, such as building a
// cache entry. Each piece ends with work_group_done.
void work_group_add(WorkPool *pool, WorkGroup *group, u32 n) {
  platform_mutex_lock(&pool->mutex);
  group->pending += n;
  platform_mutex_unlock(&pool->mutex);
}

void work_group_done(WorkPool *pool, WorkGroup *group) {
  platform_mutex_lock(&pool->mutex);
  if (--group->pending == 0) {
    platform_cond_broadcast(&pool->cond);
  }
  platform_mutex_unlock(&pool->mutex);
}

// Waits until every item of group has finished, running queued jobs
// meanwhile. self is the calling thread's context.
void work_wait(WorkCtx *self, WorkGroup *group) {
  WorkPool *pool = self->pool;
  platform_mutex_lock(&pool->mutex);
  while (group->pending > 0) {
    WorkItem item;
    if (work_take(pool, WORK_JOB, &item)) {
      work_run(self, item);
    } else {
      platform_cond_wait(&pool->cond, &pool->mutex);
    }
  }
  platform_mutex_unlock(&pool->mutex);
}

// Starts a pool of workers threads, at most WORK_THREADS_MAX, in pool, which
// must outlive them. arena holds the queues, for as long as the pool lives.
// Returns false if a thread cannot be started.
bool work_pool_start(WorkPool *pool, u32 workers, Arena *arena) {
  memset(pool, 0, sizeof(*pool));
  if (workers > WORK_THREADS_MAX) {
    workers = WORK_THREADS_MAX;
  }
  pool->workers = workers;
  platform_mutex_init(&pool->mutex);
  platform_cond_init(&pool->cond);
  for (u32 q = 0; q < WORK_PRIORITIES; q++) {
    pool->queues[q].items =
        ArenaPush(arena, (u64)WORK_QUEUE_CAP * sizeof(WorkItem), 64);
  }
  for (u32 i = 0; i <= workers; i++) {
    WorkCtx *ctx = &pool->ctx[i];
    ctx->pool = pool;
    ctx->index = i;
    ctx->arena = ArenaNew(WORK_ARENA);
    ctx->local_arena = ArenaNew(WORK_ARENA);
  }
  for (u32 i = 0; i < workers; i++) {
    if (!platform_thread_start(&pool->threads[i], work_loop, &pool->ctx[i])) {
      return false;
    }
  }
  return true;
}

// The context of the thread that started the pool
WorkCtx *work_pool_owner(WorkPool *pool) { return &pool->ctx[pool->workers]; }
