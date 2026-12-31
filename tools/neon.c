/*
 * neon writes src/neon.c, the text of fastcc's own <arm_neon.h> and
 * <arm_acle.h>: the types of the ones Clang ships, as they are, and each of
 * their intrinsics as a prototype. Clang defines the intrinsics as inline
 * functions and macros over its own builtins; a prototype is all a syntax
 * check needs.
 *
 *   neon DIR > src/neon.c
 *
 * DIR holds `clang -E -P` and `clang -E -dM` of files that include each
 * header, and of one that includes only <stdint.h>, which both include:
 * neon.pre, neon.dm, acle.pre, acle.dm, stdint.pre, stdint.dm. `make neon`
 * makes them and runs this. The declarations come from LLVM's headers:
 * <arm_neon.h> carries an MIT-style notice, LICENSES/arm_neon-MIT.txt, and
 * <arm_acle.h> is under the Apache License v2.0 with LLVM Exceptions,
 * LICENSES/Apache-2.0-WITH-LLVM-exception.txt. The output says so.
 *
 * <arm_acle.h>'s macros are copied as they are, since they name builtins
 * that fastcc takes as they come.
 *
 * A function's prototype is its header, without attributes or parameter
 * names. A macro's is read from its body: the type of __ret is the result,
 * and `T __sN = __pK;` gives parameter K's type. A parameter with no such
 * line is a lane or an immediate, an int, or the pointer of a load or store.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  char *name;
  char *text;
} Proto;

static Proto *protos;
static size_t proto_count, proto_cap;
static int keep_helpers; // <arm_acle.h>'s intrinsics are named __x

// A copy of s[0..n), for strndup, which C11 does not have
static char *copy(const char *s, size_t n) {
  char *c = malloc(n + 1);
  if (c == NULL) {
    fprintf(stderr, "neon: out of memory\n");
    exit(1);
  }
  memcpy(c, s, n);
  c[n] = 0;
  return c;
}

static char *read_all(const char *path) {
  FILE *f = fopen(path, "rb");
  if (f == NULL) {
    fprintf(stderr, "neon: cannot open %s\n", path);
    exit(1);
  }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  char *s = malloc((size_t)n + 1);
  if (fread(s, 1, (size_t)n, f) != (size_t)n) {
    fprintf(stderr, "neon: cannot read %s\n", path);
    exit(1);
  }
  s[n] = 0;
  fclose(f);
  return s;
}

// Declarations that use types fastcc does not have: the FP8 extension's
static int is_unsupported(const char *s, size_t n) {
  static const char *bad[] = {"__mfp8", "mfloat8", "fpm_t", "__ARM_FPM"};
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    size_t m = strlen(bad[i]);
    for (size_t j = 0; j + m <= n; j++) {
      if (memcmp(s + j, bad[i], m) == 0) {
        return 1;
      }
    }
  }
  return 0;
}

static int is_ident(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static void add_proto(const char *name, size_t name_len, const char *text) {
  for (size_t i = 0; i < proto_count; i++) {
    if (strlen(protos[i].name) == name_len && memcmp(protos[i].name, name, name_len) == 0) {
      free(protos[i].text);
      protos[i].text = copy(text, strlen(text));
      return;
    }
  }
  if (proto_count == proto_cap) {
    proto_cap = proto_cap ? proto_cap * 2 : 1024;
    protos = realloc(protos, proto_cap * sizeof(Proto));
  }
  protos[proto_count].name = copy(name, name_len);
  protos[proto_count].text = copy(text, strlen(text));
  proto_count++;
}

// Copies s to out without __attribute__((...)), `static` and `__inline__`,
// with runs of spaces made one
static void strip_head(const char *s, char *out) {
  size_t o = 0;
  while (*s) {
    if (strncmp(s, "__attribute__", 13) == 0) {
      s += 13;
      while (*s == ' ') {
        s++;
      }
      int depth = 0;
      do {
        if (*s == '(') {
          depth++;
        } else if (*s == ')') {
          depth--;
        }
        s++;
      } while (*s && depth > 0);
      continue;
    }
    if (strncmp(s, "static ", 7) == 0 && (o == 0 || out[o - 1] == ' ')) {
      s += 7;
      continue;
    }
    if (strncmp(s, "__inline__ ", 11) == 0 && (o == 0 || out[o - 1] == ' ')) {
      s += 11;
      continue;
    }
    if (*s == ' ' && (o == 0 || out[o - 1] == ' ')) {
      s++;
      continue;
    }
    out[o++] = *s++;
  }
  while (o > 0 && out[o - 1] == ' ') {
    o--;
  }
  out[o] = 0;
}

// A function header, "T name(params)", to its prototype
static void function_proto(char *head) {
  static char clean[8192], out[8192];
  strip_head(head, clean);
  char *lp = strchr(clean, '(');
  if (lp == NULL) {
    fprintf(stderr, "neon: skipped %s\n", head);
    return;
  }
  char *ne = lp;
  while (ne > clean && ne[-1] == ' ') {
    ne--;
  }
  char *nb = ne;
  while (nb > clean && is_ident(nb[-1])) {
    nb--;
  }
  if (!keep_helpers && ne - nb >= 2 && nb[0] == '_' && nb[1] == '_') {
    return; // a helper, not an intrinsic
  }
  // The parameters, without their names __p0, __p1, ...
  size_t o = 0;
  memcpy(out, clean, (size_t)(lp - clean) + 1);
  o = (size_t)(lp - clean) + 1;
  for (char *s = lp + 1; *s;) {
    if (s[0] == '_' && s[1] == '_' && s[2] == 'p' && s[3] >= '0' && s[3] <= '9' &&
        !is_ident(s[-1])) {
      while (o > 0 && out[o - 1] == ' ') {
        o--;
      }
      s += 3;
      while (is_ident(*s)) {
        s++;
      }
      continue;
    }
    out[o++] = *s++;
  }
  out[o++] = ';';
  out[o] = 0;
  add_proto(nb, (size_t)(ne - nb), out);
}

// "#define name(__p0,__p1) __extension__ ({ body })" to a prototype
static void macro_proto(char *line) {
  char *name = line + 8;
  char *lp = strchr(name, '(');
  char *rp = lp ? strchr(lp, ')') : NULL;
  const char *marker = " __extension__ ({ ";
  if (rp == NULL || strncmp(rp + 1, marker, strlen(marker)) != 0) {
    return;
  }
  char *body = rp + 1 + strlen(marker);
  size_t name_len = (size_t)(lp - name);
  if (is_unsupported(body, strlen(body))) {
    return;
  }
  static char out[8192];
  // The result: "T __ret; " first, or void
  char ret[256] = "void";
  char *r = strstr(body, " __ret; ");
  if (r != NULL && strstr(body, "__ret") == r + 1) {
    size_t n = (size_t)(r - body);
    memcpy(ret, body, n);
    ret[n] = 0;
  }
  size_t o = (size_t)snprintf(out, sizeof(out), "%s %.*s(", ret, (int)name_len, name);
  int k = 0;
  for (char *p = lp + 1; p < rp; k++) {
    char *pe = p;
    while (pe < rp && *pe != ',') {
      pe++;
    }
    // "T __sN = __pK;" gives its type
    char want[32];
    snprintf(want, sizeof(want), " = %.*s;", (int)(pe - p), p);
    char *hit = strstr(body, want);
    char type[256];
    if (hit != NULL) {
      char *ve = hit; // the start of the __sN before it
      while (ve > body && is_ident(ve[-1])) {
        ve--;
      }
      char *te = ve;
      while (te > body && te[-1] == ' ') {
        te--;
      }
      char *tb = te;
      // Back to the start of the statement: after "; " or the body's start
      while (tb > body && !(tb[-1] == ' ' && tb - 2 >= body && tb[-2] == ';')) {
        tb--;
      }
      snprintf(type, sizeof(type), "%.*s", (int)(te - tb), tb);
    } else if (k == 0 && strncmp(name, "vld", 3) == 0) {
      snprintf(type, sizeof(type), "const void *");
    } else if (k == 0 && strncmp(name, "vst", 3) == 0) {
      snprintf(type, sizeof(type), "void *");
    } else {
      snprintf(type, sizeof(type), "const int");
    }
    o += (size_t)snprintf(out + o, sizeof(out) - o, "%s%s", k ? ", " : "", type);
    p = pe < rp ? pe + 1 : pe;
  }
  snprintf(out + o, sizeof(out) - o, ");");
  add_proto(name, name_len, out);
}

static int proto_cmp(const void *a, const void *b) {
  return strcmp(((const Proto *)a)->name, ((const Proto *)b)->name);
}

// The text is written as string literals of under 4000 bytes, which C99
// compilers must take; pp.c joins them
static size_t chunk;

static void emit_line(const char *s, size_t n) {
  if (chunk + n + 1 > 3900) {
    printf(",\n");
    chunk = 0;
  }
  printf("    \"");
  for (size_t i = 0; i < n; i++) {
    if (s[i] == '"' || s[i] == '\\') {
      putchar('\\');
    }
    putchar(s[i]);
  }
  printf("\\n\"\n");
  chunk += n + 1;
}

static void emit_str(const char *s) { emit_line(s, strlen(s)); }

static char *read_in(const char *dir, const char *name) {
  char path[4096];
  snprintf(path, sizeof(path), "%s/%s", dir, name);
  return read_all(path);
}

// Whether the line s[0..n) is one of text's lines
static int has_line(const char *text, const char *s, size_t n) {
  for (const char *t = text; *t;) {
    const char *e = strchr(t, '\n');
    size_t m = e ? (size_t)(e - t) : strlen(t);
    if (m == n && memcmp(t, s, n) == 0) {
      return 1;
    }
    t = e ? e + 1 : t + m;
  }
  return 0;
}

// Writes one header as the array name: the preprocessed lines from start on
// that base does not have, with functions made prototypes; then the
// prototypes of the macros in mac that start with macro_prefix, or, with
// copy_macros, mac's definitions that base_mac does not have
static void emit_header(const char *name, const char *guard, const char *start,
                        const char *base, char *mac, const char *base_mac,
                        const char *macro_prefix, int copy_macros) {
  printf("\nstatic const char *const %s[] = {\n", name);
  chunk = 0;
  char line[256];
  snprintf(line, sizeof(line), "#ifndef %s", guard);
  emit_str(line);
  snprintf(line, sizeof(line), "#define %s", guard);
  emit_str(line);
  emit_str("#include <stdint.h>");
  proto_count = 0;

  static char head[16384];
  for (const char *s = start; *s;) {
    const char *e = strchr(s, '\n');
    if (e == NULL) {
      e = s + strlen(s);
    }
    size_t n = (size_t)(e - s);
    if (strncmp(s, "static __inline__", 17) == 0) {
      // The header runs to the '{', the body to a '}' in column 0
      size_t h = 0;
      const char *t = s;
      for (;;) {
        const char *te = strchr(t, '\n');
        size_t tn = te ? (size_t)(te - t) : strlen(t);
        const char *brace = memchr(t, '{', tn);
        size_t take = brace ? (size_t)(brace - t) : tn;
        if (h + take + 1 >= sizeof(head)) {
          fprintf(stderr, "neon: header too long\n");
          exit(1);
        }
        memcpy(head + h, t, take);
        h += take;
        head[h++] = ' ';
        t = te ? te + 1 : t + tn;
        if (brace) {
          break;
        }
      }
      head[h] = 0;
      while (*t && *t != '}') {
        const char *te = strchr(t, '\n');
        t = te ? te + 1 : t + strlen(t);
      }
      const char *te = strchr(t, '\n');
      s = te ? te + 1 : t + strlen(t);
      if (!is_unsupported(head, h)) {
        function_proto(head);
      }
      continue;
    }
    if (n > 0 && !is_unsupported(s, n) && (base == NULL || !has_line(base, s, n))) {
      emit_line(s, n);
    }
    s = *e ? e + 1 : e;
  }

  size_t prefix = macro_prefix ? strlen(macro_prefix) : 0;
  for (char *s = mac; *s;) {
    char *e = strchr(s, '\n');
    size_t n = e ? (size_t)(e - s) : strlen(s);
    if (copy_macros) {
      if (strncmp(s, "#define ", 8) == 0 && !has_line(base_mac, s, n) &&
          strncmp(s + 8, guard, strlen(guard)) != 0) {
        emit_line(s, n);
      }
    } else if (prefix && strncmp(s, macro_prefix, prefix) == 0) {
      if (e != NULL) {
        *e = 0;
      }
      macro_proto(s);
      if (e != NULL) {
        *e = '\n';
      }
    }
    s = e ? e + 1 : s + n;
  }

  qsort(protos, proto_count, sizeof(Proto), proto_cmp);
  for (size_t i = 0; i < proto_count; i++) {
    emit_str(protos[i].text);
  }
  emit_str("#endif");
  printf("};\n");
  fprintf(stderr, "neon: %s: %zu intrinsics\n", name, proto_count);
}

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: neon DIR > src/neon.c\n");
    return 1;
  }
  char *neon_pre = read_in(argv[1], "neon.pre");
  char *neon_dm = read_in(argv[1], "neon.dm");
  char *acle_pre = read_in(argv[1], "acle.pre");
  char *acle_dm = read_in(argv[1], "acle.dm");
  char *stdint_pre = read_in(argv[1], "stdint.pre");
  char *stdint_dm = read_in(argv[1], "stdint.dm");

  // arm_neon.h's types start at arm_bf16.h's or arm_vector_types.h's first
  // typedef
  char *a = strstr(neon_pre, "typedef __bf16 bfloat16_t;");
  char *b = strstr(neon_pre, "typedef float float32_t;");
  char *start = a && (!b || a < b) ? a : b;
  if (start == NULL) {
    fprintf(stderr, "neon: no arm_neon.h types\n");
    return 1;
  }

  printf("// Generated by tools/neon.c from Clang's <arm_neon.h> and <arm_acle.h>, part\n"
         "// of the LLVM Project; `make neon` remakes it. Changed from the originals:\n"
         "// each function and macro is reduced to a prototype, and what fastcc does\n"
         "// not support is left out.\n"
         "//\n"
         "// PP_NEON comes from <arm_neon.h>, under the MIT-style notice in\n"
         "// LICENSES/arm_neon-MIT.txt.\n"
         "//\n"
         "// PP_ACLE comes from <arm_acle.h>, under the Apache License v2.0 with LLVM\n"
         "// Exceptions in LICENSES/Apache-2.0-WITH-LLVM-exception.txt; see\n"
         "// https://llvm.org/LICENSE.txt.\n"
         "//\n"
         "// SPDX-License-Identifier: MIT AND Apache-2.0 WITH LLVM-exception\n");
  emit_header("PP_NEON", "__ARM_NEON_H", start, NULL, neon_dm, NULL, "#define v", 0);
  keep_helpers = 1;
  emit_header("PP_ACLE", "__ARM_ACLE_H", acle_pre, stdint_pre, acle_dm, stdint_dm,
              NULL, 1);
  return 0;
}
