/*
 * refs fetches a fixed set of real C projects and runs fastcc over every .c
 * and .h file in them, then prints a table of sizes and timings. Today fastcc
 * stops after lexing, so the table measures the lexer; as later phases land,
 * the same runner measures them.
 *
 *   refs [--fastcc PATH] [--runs N] [--fetch-only] [project...]
 *
 * Projects are fetched once into build/refs, pinned to a release, with git or,
 * for SQLite's amalgamation, curl and unzip. Files go to fastcc in batches on
 * the command line, as a build would pass them, and each batch reports its own
 * counts, the time spent lexing and the time spent opening, reading and
 * closing files (--fastcc-lex-bench). Each time column keeps its best of N
 * runs. Wall time is that of the batches as seen from here, so it also counts
 * starting processes and reaching the compile server.
 *
 * Memory: one arena for the run, which holds the file lists and command lines;
 * one temporary scope per batch for its output.
 */

#include "../src/base.c"

#define REFS_DIR "build/refs"
#define REFS_RUN_ARENA ((u64)1 << 32)
#define REFS_BATCH 1000
#define REFS_PATH_MAX 4096
#define REFS_OUT_CAP 4096

typedef struct {
  const char *name;
  const char *kind; // "git" or "zip"
  const char *url;
  const char *tag;  // a git tag, or NULL for the default branch
  const char *std;  // the -std= the project builds with
} Project;

static const Project PROJECTS[] = {
    {"lua", "git", "https://github.com/lua/lua.git", "v5.4.7", "gnu99"},
    {"sqlite", "zip",
     "https://www.sqlite.org/2024/sqlite-amalgamation-3470200.zip", NULL,
     "gnu99"},
    {"stb", "git", "https://github.com/nothings/stb.git", NULL, "gnu99"},
    {"libuv", "git", "https://github.com/libuv/libuv.git", "v1.49.2",
     "gnu11"},
    {"curl", "git", "https://github.com/curl/curl.git", "curl-8_11_1",
     "gnu99"},
    {"postgres", "git", "https://github.com/postgres/postgres.git",
     "REL_17_2", "gnu99"},
};
#define PROJECT_COUNT (sizeof(PROJECTS) / sizeof(PROJECTS[0]))

typedef struct {
  u64 files, bytes, tokens, lines;
  u64 lex_ns;  // summed over files, as fastcc measured it on each thread
  u64 io_ns;   // opening, reading and closing files, summed the same way
  u64 run_ns;  // summed over batches, from fastcc's first job to its last
  u64 wall_ns; // summed over batches, as seen from here
  u64 threads;
  u64 hits; // files that came from the server's cache
} Stats;

static void refs_print(const char *s) {
  platform_file_write(platform_std_file(PLATFORM_STDOUT), s, strlen(s));
}

static void refs_fail(const char *what, const char *arg) {
  char line[REFS_PATH_MAX + 128];
  snprintf(line, sizeof(line), "refs: %s %s\n", what, arg);
  platform_file_write(platform_std_file(PLATFORM_STDERR), line, strlen(line));
}

static bool refs_run(char *const *argv) {
  i32 status;
  if (!platform_process_run(argv, NULL, 0, NULL, &status) || status != 0) {
    refs_fail("command failed:", argv[0]);
    return false;
  }
  return true;
}

// Fetches a project into dir unless it is there already
static bool refs_fetch(const Project *p, const char *dir) {
  if (platform_path_exists(dir)) {
    return true;
  }
  char line[256];
  snprintf(line, sizeof(line), "fetching %s\n", p->name);
  refs_print(line);
  if (strcmp(p->kind, "git") == 0) {
    char *argv[16];
    u32 n = 0;
    argv[n++] = "git";
    argv[n++] = "clone";
    argv[n++] = "--quiet";
    argv[n++] = "--depth";
    argv[n++] = "1";
    argv[n++] = "-c";
    argv[n++] = "advice.detachedHead=false";
    if (p->tag != NULL) {
      argv[n++] = "--branch";
      argv[n++] = (char *)p->tag;
    }
    argv[n++] = (char *)p->url;
    argv[n++] = (char *)dir;
    argv[n] = NULL;
    return refs_run(argv);
  }
  char zip[REFS_PATH_MAX + 8]; // dir and ".zip"
  snprintf(zip, sizeof(zip), "%s.zip", dir);
  char *curl[] = {"curl", "-fsSL", "-o", zip, (char *)p->url, NULL};
  char *unzip[] = {"unzip", "-q", "-j", "-o", zip, "-d", (char *)dir, NULL};
  bool ok = refs_run(curl) && refs_run(unzip);
  platform_file_remove(zip);
  return ok;
}

static bool refs_is_source(const char *name) {
  usize n = strlen(name);
  return n > 2 && name[n - 2] == '.' && (name[n - 1] == 'c' || name[n - 1] == 'h');
}

// Appends the path of every .c and .h file under dir to files, skipping
// version control directories
static void refs_collect(Arena *arena, Buf *files, const char *dir) {
  PlatformDir d;
  if (!platform_dir_open(dir, &d)) {
    return;
  }
  PlatformDirEntry e;
  while (platform_dir_next(d, &e)) {
    if (e.name[0] == '.' && (strcmp(e.name, ".git") == 0)) {
      continue;
    }
    if (!e.is_dir && !(e.is_file && refs_is_source(e.name))) {
      continue;
    }
    usize len = strlen(dir) + 1 + strlen(e.name) + 1;
    char *path = ArenaPush(arena, len, 1);
    snprintf(path, len, "%s/%s", dir, e.name);
    if (e.is_dir) {
      refs_collect(arena, files, path);
    } else {
      BufAppend(files, &path, sizeof(path));
    }
  }
  platform_dir_close(d);
}

static int refs_compare(const void *a, const void *b) {
  return strcmp(*(char *const *)a, *(char *const *)b);
}

static u64 refs_field(const char *out, const char *name) {
  const char *at = strstr(out, name);
  return at != NULL ? strtoull(at + strlen(name), NULL, 10) : 0;
}

// Runs fastcc over all files once, in batches. Returns false if any batch
// fails.
static bool refs_measure(Arena *arena, const char *fastcc, const char *std,
                         bool no_cache, char **files, u64 count, Stats *st) {
  memset(st, 0, sizeof(*st));
  char std_arg[32];
  snprintf(std_arg, sizeof(std_arg), "-std=%s", std);
  for (u64 at = 0; at < count; at += REFS_BATCH) {
    u64 n = count - at < REFS_BATCH ? count - at : REFS_BATCH;
    ArenaTemp temp = ArenaTempBegin(arena);
    char **argv = ArenaPush(arena, sizeof(char *) * (n + 5), 8);
    u32 k = 0;
    argv[k++] = (char *)fastcc;
    argv[k++] = "--fastcc-lex-bench";
    argv[k++] = std_arg;
    if (no_cache) {
      argv[k++] = "--fastcc-no-cache";
    }
    memcpy(argv + k, files + at, sizeof(char *) * n);
    argv[n + k] = NULL;
    u8 *out = ArenaPush(arena, REFS_OUT_CAP + 1, 1);
    u64 out_len = 0;
    i32 status;
    u64 t0 = platform_time_ns();
    bool ran = platform_process_run(argv, out, REFS_OUT_CAP, &out_len, &status);
    st->wall_ns += platform_time_ns() - t0;
    out[out_len] = 0;
    if (!ran || status != 0) {
      ArenaTempEnd(temp);
      refs_fail("fastcc failed on a batch starting at", files[at]);
      return false;
    }
    const char *text = (const char *)out;
    st->files += refs_field(text, "files ");
    st->bytes += refs_field(text, "bytes ");
    st->tokens += refs_field(text, "tokens ");
    st->lines += refs_field(text, "lines ");
    st->lex_ns += refs_field(text, "lex_ns ");
    st->io_ns += refs_field(text, "io_ns ");
    st->run_ns += refs_field(text, "wall_ns ");
    st->threads = refs_field(text, "threads ");
    st->hits += refs_field(text, "hits ");
    ArenaTempEnd(temp);
  }
  return true;
}

// "hits" counts files that came from the server's cache, in the run with the
// best "run ms". "lex ms" and "io ms" add up every thread's time, and "MiB/s"
// and "Mtok/s" are one thread's lexing speed, shown when no file was a hit. "run ms" is the time fastcc took with all its threads, and "run
// MiB/s" the speed over it. "wall ms" adds starting the process and talking
// to the server.
static void refs_row(const char *name, const Stats *st) {
  double mib = (double)st->bytes / (1024.0 * 1024.0);
  double lex_s = (double)st->lex_ns / 1e9;
  double run_s = (double)st->run_ns / 1e9;
  // With hits, the time covers only some of the files, so no speed is shown
  char speed[32] = "     -      -";
  if (st->lex_ns > 0 && st->hits == 0) {
    snprintf(speed, sizeof(speed), "%6.0f %6.1f", mib / lex_s,
             (double)st->tokens / lex_s / 1e6);
  }
  char line[256];
  snprintf(line, sizeof(line),
           "%-9s %6llu %6llu %7.2f %10llu %8.2f %8.2f %s %7.2f %9.0f %8.2f\n",
           name, (unsigned long long)st->files, (unsigned long long)st->hits,
           mib, (unsigned long long)st->tokens, lex_s * 1e3,
           (double)st->io_ns / 1e6, speed, run_s * 1e3, mib / run_s,
           (double)st->wall_ns / 1e6);
  refs_print(line);
}

int main(int argc, char **argv) {
  Arena *arena = ArenaNew(REFS_RUN_ARENA);
  const char *fastcc = "build/release/fastcc";
  u32 runs = 5;
  bool fetch_only = false;
  bool no_cache = false; // lex every file, ignoring the server's cache
  bool wanted[PROJECT_COUNT];
  bool any_named = false;
  memset(wanted, 0, sizeof(wanted));
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--fastcc") == 0 && i + 1 < argc) {
      fastcc = argv[++i];
    } else if (strcmp(argv[i], "--runs") == 0 && i + 1 < argc) {
      runs = (u32)strtoul(argv[++i], NULL, 10);
      if (runs == 0) {
        runs = 1;
      }
    } else if (strcmp(argv[i], "--no-cache") == 0) {
      no_cache = true;
    } else if (strcmp(argv[i], "--fetch-only") == 0) {
      fetch_only = true;
    } else {
      bool found = false;
      for (u32 p = 0; p < PROJECT_COUNT; p++) {
        if (strcmp(argv[i], PROJECTS[p].name) == 0) {
          wanted[p] = true;
          found = true;
        }
      }
      if (!found) {
        refs_fail("unknown project or argument:", argv[i]);
        return 2;
      }
      any_named = true;
    }
  }

  if (!platform_dir_create("build") || !platform_dir_create(REFS_DIR)) {
    refs_fail("cannot create", REFS_DIR);
    return 1;
  }
  int status = 0;
  Stats total = {0};
  char line[512];
  if (!fetch_only) {
    snprintf(line, sizeof(line),
             "%-9s %6s %6s %7s %10s %8s %8s %6s %6s %7s %9s %8s\n",
             "project", "files", "hits", "MiB", "tokens", "lex ms", "io ms",
             "MiB/s", "Mtok/s", "run ms", "run MiB/s", "wall ms");
    refs_print(line);
  }
  for (u32 p = 0; p < PROJECT_COUNT; p++) {
    if (any_named && !wanted[p]) {
      continue;
    }
    char dir[REFS_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/%s", REFS_DIR, PROJECTS[p].name);
    if (!refs_fetch(&PROJECTS[p], dir)) {
      status = 1;
      continue;
    }
    if (fetch_only) {
      continue;
    }

    ArenaTemp temp = ArenaTempBegin(arena);
    Buf list;
    BufInit(&list, (u64)1 << 30);
    refs_collect(arena, &list, dir);
    char **files = (char **)(void *)list.data;
    u64 count = list.len / sizeof(char *);
    qsort(files, count, sizeof(char *), refs_compare);

    Stats best = {0};
    bool ok = true;
    for (u32 r = 0; r < runs && ok; r++) {
      Stats st;
      ok = refs_measure(arena, fastcc, PROJECTS[p].std, no_cache, files, count,
                        &st);
      // Each time column keeps its own best run
      if (ok && r == 0) {
        best = st;
      } else if (ok) {
        best.lex_ns = st.lex_ns < best.lex_ns ? st.lex_ns : best.lex_ns;
        best.io_ns = st.io_ns < best.io_ns ? st.io_ns : best.io_ns;
        if (st.run_ns < best.run_ns) {
          best.run_ns = st.run_ns;
          best.hits = st.hits;
        }
        best.wall_ns = st.wall_ns < best.wall_ns ? st.wall_ns : best.wall_ns;
      }
    }
    BufRelease(&list);
    ArenaTempEnd(temp);
    if (!ok) {
      status = 1;
      continue;
    }

    refs_row(PROJECTS[p].name, &best);
    total.files += best.files;
    total.bytes += best.bytes;
    total.lines += best.lines;
    total.tokens += best.tokens;
    total.lex_ns += best.lex_ns;
    total.io_ns += best.io_ns;
    total.run_ns += best.run_ns;
    total.threads = best.threads;
    total.hits += best.hits;
    total.wall_ns += best.wall_ns;
  }
  if (!fetch_only && total.files > 0) {
    refs_row("total", &total);
    snprintf(line, sizeof(line), "threads %llu\n",
             (unsigned long long)total.threads);
    refs_print(line);
  }
  ArenaRelease(arena);
  return status;
}
