/*
 * server.c runs compile requests. A request is one invocation of the compiler:
 * its arguments, environment, working directory and standard files. It reaches
 * driver_run in one of two ways, with the same result:
 * 1. From a client, over the compile server's socket. The server is one
 * long-lived process, so everything it caches is plain memory shared by its
 * workers, and nothing large crosses the socket.
 * 2. From this process's own command line, when no server can be used.
 *
 * Protocol
 *
 * The client sends one message: a RequestHeader, then a body of
 * null-terminated strings, the working directory first, then each argument,
 * then each environment entry as NAME=value. The client's standard input,
 * output and error ride on the message's first byte as open files, so the
 * server reads and writes them directly and nothing is relayed. The server
 * answers with one Response holding the exit status.
 *
 * Both ends are the same compiler build, since the socket path carries the
 * build id, so fields are in the machine's own byte order.
 */

#ifndef FASTCC_BUILD_ID
#define FASTCC_BUILD_ID "dev"
#endif

// --------------------------------------
// Requests

#define REQUEST_MAGIC 0x31434346u // "FCC1" in little-endian byte order
#define REQUEST_BODY_MAX ((u64)16 << 20)
#define REQUEST_FILES 3 // standard input, output and error, in that order

typedef struct {
  u32 magic;
  u32 body_len; // bytes of strings after the header
  u32 argc;
  u32 envc;
  u32 umask; // permission bits the client's new files must not get
  u32 reserved;
} RequestHeader;

_Static_assert(sizeof(RequestHeader) == 24, "RequestHeader has no padding");

typedef struct {
  u32 magic;
  i32 status;
} Response;

// A request with its strings at the boundary: null-terminated, as main
// receives them
typedef struct {
  const char *cwd;
  u32 argc;
  char **argv; // argv[argc] is NULL
  u32 envc;
  char **envp; // envp[envc] is NULL
  u32 umask;
  PlatformFile in;
  PlatformFile out;
  PlatformFile err;
  bool served; // run by the compile server, not in-process
} Request;

// --------------------------------------
// Driver
//
// The driver runs one request:
// 1. Parse the arguments
// 2. Reserve memory for the jobs
// 3. Drive the pipelines
// 4. Report the result
//
// It uses nothing from the process it runs in: paths are resolved against
// req->cwd, variables come from req->envp, and output goes to req->out and
// req->err. That keeps a served request and an in-process one identical.

static void driver_print(PlatformFile f, const char *s) {
  platform_file_write(f, s, strlen(s));
}

#define DRIVER_PATH_MAX 4096
#define DRIVER_OUT_FLUSH ((u64)1 << 20)
#define DRIVER_OUT_RESERVE ((u64)1 << 32)

typedef enum {
  DRIVER_LEX,         // lex and drop the result, until later phases exist
  DRIVER_DUMP,        // -dump-raw-tokens
  DRIVER_DUMP_TOKENS, // -dump-tokens
  DRIVER_BENCH,       // --fastcc-lex-bench
  DRIVER_PREPROCESS,  // -E
  DRIVER_SYNTAX,      // -fsyntax-only
  DRIVER_COMPILE,     // -c: an object file per input
  DRIVER_LINK,        // objects linked into a program, the default
} DriverAction;

typedef struct {
  DriverAction action;
  Dialect dialect;
  u64 window;  // the file stream's first window
  bool memory; // read each file whole and lex it from memory
  u32 jobs;    // files in flight at once, or 0 for 8 per thread
  bool no_cache; // lex every file, neither using nor filling the cache
  PPOptions pp;
  bool dump_macros; // -dM: the macros defined at the end, not the tokens
  bool markers;     // line markers in -E output; -P turns them off
  bool time;        // --fastcc-time: report where the request's time went
  u64 start_ns;     // when the request began, for --fastcc-time
  bool print_ir;    // --fastcc-ir: the IR as text instead of objects
  const char **objects; // for each input, the object file it compiles to
} DriverOptions;

static void driver_flush(PlatformFile f, Buf *out) {
  platform_file_write(f, out->data, out->len);
  BufReset(out);
}

static void driver_error(Request *req, const char *what, const char *arg) {
  char line[DRIVER_PATH_MAX + 128];
  snprintf(line, sizeof(line), "fastcc: error: %s '%s'\n", what, arg);
  driver_print(req->err, line);
}

// Lexing runs as one job per file on the work pool. The request's thread
// keeps a window of jobs in flight, DRIVER_WINDOW_PER_THREAD per thread of
// the pool or --fastcc-jobs=N, and takes their results in input order, so the
// output stays in order however the jobs finish, and holds only the window's
// results at once. While it waits for the next file, it runs jobs itself.
// The window is wide because results leave it in order: while one large file
// is lexed, the files after it finish and wait, and only a wide window keeps
// every thread busy meanwhile.
//
// Memory, by lifetime:
// - the request's thread's arena holds the options and the window
// - each window slot's buffer holds a file's dump until it is written out
// - a job's thread's arena holds the file's lexed result, freed when the
//   job ends
// - each thread's driver state holds a lexer, its identifier cache, a file
//   stream window and scratch for the literal functions, reused by every job
//   the thread runs, for as long as the thread lives
// - the identifier table lives as long as the process: the server's, or the
//   compiler's when it runs without one

#define DRIVER_LOCAL 0 // the driver's slot in WorkCtx.local
#define DRIVER_WINDOW_PER_THREAD 8

static IdentTable driver_idents;
static FileCache driver_cache;

// Sets up what every request shares. Runs once, before any request.
bool driver_init(void) {
  if (!ident_table_init(&driver_idents)) {
    return false;
  }
  cache_init(&driver_cache);
  pp_global_init();
  ps_global_init();
  return true;
}

typedef struct {
  IdentCache idents;
  Lexer lx;
  Arena *window_arena;
  Buf scratch; // the literal functions' working space
} DriverLocal;

static DriverLocal *driver_local(WorkCtx *ctx) {
  DriverLocal *d = ctx->local[DRIVER_LOCAL];
  if (d == NULL) {
    d = ArenaPush(ctx->local_arena, sizeof(DriverLocal), 64);
    ident_cache_init(&d->idents, &driver_idents);
    lex_init(&d->lx, &d->idents);
    d->window_arena = ArenaNew(FILE_STREAM_RESERVE);
    BufInit(&d->scratch, DRIVER_OUT_RESERVE);
    ctx->local[DRIVER_LOCAL] = d;
  }
  return d;
}

// What a request's lexing jobs share
typedef struct {
  Request *req;
  const DriverOptions *opt;
  const char **inputs;
  u32 count;
  u32 features;
  KeywordTable keywords;
  LitConfig lits;
  CacheSession session; // what this request has checked in the file cache
  PPDirSession dirs;    // the directories this request has checked
  PlatformFile out;     // where the output goes: req->out, or -o's file
  u64 write_ns;         // spent writing the output, for --fastcc-time
} DriverLex;

// Writes out the request's buffered output
static void driver_write(DriverLex *dl, Buf *out) {
  u64 t0 = platform_time_ns();
  driver_flush(dl->out, out);
  dl->write_ns += platform_time_ns() - t0;
}

// A window slot: one file's job and its result
typedef struct {
  DriverLex *dl;
  u32 input;
  WorkGroup group;
  Buf out;           // the dump, for the dump actions, or the -E output
  Buf err;           // diagnostics, written in input order
  const char *error; // what went wrong, or NULL
  bool hit; // came from the file cache
  u32 cached, read; // files the job took from the cache, and read and lexed
  u64 bytes, tokens, lines;
  // Time this job spent, by stage: opening, reading, hashing and looking up
  // files; lexing; preprocessing, without the loads it caused; and printing
  u64 io_ns, lex_ns, pp_ns, print_ns, parse_ns;
} DriverFile;

#define DRIVER_READ_TRIES 3 // reads of a file that keeps changing meanwhile

// Reads and lexes path into out, fingerprinting the open file before and
// after, and reading again if it changed meanwhile. Fills *info, *read_at and
// *hash for the cache. Returns NULL on success, or what went wrong.
static const char *driver_read_lex(DriverLocal *d, const DriverOptions *opt,
                                   const char *path,
                                   Arena *out, LexedFile *lexed,
                                   PlatformFileInfo *info, i64 *read_at,
                                   Hash128 *hash, DriverFile *f) {
  u64 mark = out->offset;
  for (u32 attempt = 0; attempt < DRIVER_READ_TRIES; attempt++) {
    ArenaPopTo(out, mark);
    u64 t0 = platform_time_ns();
    *read_at = platform_wall_ns();
    PlatformFile file;
    if (!platform_file_open(path, &file)) {
      return "cannot open";
    }
    if (!platform_file_info(file, info)) {
      platform_file_close(file);
      return "not a regular file";
    }
    FileStream s;
    FileStreamOpenFile(&s, file, d->window_arena, opt->window);
    s.owns_file = true;
    u64 t1 = platform_time_ns();
    LexFileResult r;
    if (opt->memory) {
      // The whole file in the window, for lex_text: tests compare it with
      // lex_file
      while (!s.eof) {
        FileStreamRefill(&s, s.data);
      }
      r = s.error ? LEX_FILE_READ_ERROR
          : lex_text(&d->lx, s.data, s.len, true, out, lexed)
              ? LEX_FILE_OK
              : LEX_FILE_TOO_LARGE;
    } else {
      r = lex_file(&d->lx, &s, out, lexed);
    }
    u64 t2 = platform_time_ns();
    PlatformFileInfo after;
    bool same = platform_file_info(file, &after) &&
                platform_file_info_equal(info, &after);
    *hash = FileStreamHash(&s);
    FileStreamClose(&s);
    u64 t3 = platform_time_ns();
    f->io_ns += (t1 - t0) + (t3 - t2);
    f->lex_ns += t2 - t1;
    if (r != LEX_FILE_OK) {
      return r == LEX_FILE_TOO_LARGE ? "file over 4 GiB" : "cannot read";
    }
    if (same) {
      return NULL;
    }
  }
  return "file kept changing while read";
}

// Records a lexed file's counts and dumps it for the dump actions
static void driver_lex_use(DriverFile *f, const LexedFile *use,
                           DriverLocal *d) {
  DriverLex *dl = f->dl;
  const DriverOptions *opt = dl->opt;
  f->bytes = use->size;
  f->tokens = use->token_count;
  f->lines = use->line_count;
  if (opt->action == DRIVER_DUMP || opt->action == DRIVER_DUMP_TOKENS) {
    if (dl->count > 1) {
      const char *input = dl->inputs[f->input];
      BufAppend(&f->out, "# ", 2);
      BufAppend(&f->out, input, strlen(input));
      BufAppend(&f->out, "\n", 1);
    }
    if (opt->action == DRIVER_DUMP) {
      lex_dump(use, &driver_idents, &f->out);
    } else {
      lex_dump_tokens(use, &driver_idents, &dl->keywords, &dl->lits,
                      &d->scratch, &f->out);
    }
  }
}

// What the preprocessor's loader needs: the job and its thread
typedef struct {
  WorkCtx *ctx;
  DriverFile *f;
  DriverLocal *d;
} DriverLoad;

// Loads a file for the preprocessor, from the file cache if it is there,
// else read and lexed into arena and put in the cache
static const char *driver_load(void *arg, const char *abs, Arena *arena,
                               PPLoaded *out) {
  DriverLoad *l = arg;
  DriverLex *dl = l->f->dl;
  const DriverOptions *opt = dl->opt;
  CachePath *claim = NULL;
  out->pin = NULL;
  if (!opt->no_cache) {
    const LexedFile *use = NULL;
    u64 t0 = platform_time_ns();
    CacheResult r =
        cache_lookup(&driver_cache, &dl->session, l->ctx, abs, dl->features,
                     &use, &out->pin, &claim, &out->info);
    l->f->io_ns += platform_time_ns() - t0;
    if (r == CACHE_NO_FILE) {
      return "cannot open";
    }
    if (use != NULL) {
      out->lexed = use;
      l->f->cached++;
      return NULL;
    }
  }
  l->f->read++;
  u64 mark = arena->offset;
  LexedFile lexed;
  i64 read_at;
  Hash128 hash;
  const char *error = driver_read_lex(l->d, opt, abs, arena, &lexed,
                                      &out->info, &read_at, &hash, l->f);
  if (error != NULL) {
    if (claim != NULL) {
      cache_abandon(&driver_cache, l->ctx, claim);
    }
    return error;
  }
  if (claim != NULL) {
    out->lexed = cache_store(&driver_cache, &dl->session, l->ctx, claim,
                             &out->info, read_at, hash, dl->features, &lexed,
                             &out->pin);
    ArenaPopTo(arena, mark); // the cache holds its own copy
    return NULL;
  }
  LexedFile *keep = ArenaPush(arena, sizeof(LexedFile), 8);
  *keep = lexed;
  out->lexed = keep;
  return NULL;
}

// Tokens pulled from the preprocessor before they are printed. Printing in
// batches lets --fastcc-time tell preprocessing from printing with two clock
// reads a batch, not two a token.
#define DRIVER_PP_BATCH 256

// Preprocesses one input, for -E and -dM
static void driver_pp_file(WorkCtx *ctx, DriverFile *f) {
  DriverLex *dl = f->dl;
  const DriverOptions *opt = dl->opt;
  DriverLocal *d = driver_local(ctx);
  lex_set_features(&d->lx, dl->features);
  DriverLoad load = {.ctx = ctx, .f = f, .d = d};
  PP *pp = pp_acquire();
  pp->load = driver_load;
  pp->load_ctx = &load;
  pp->lx = &d->lx;
  pp->idents = &driver_idents;
  pp->dirs = &dl->dirs;
  // Loads during preprocessing add to io_ns and lex_ns; what is left of the
  // preprocessing time is the preprocessor's own
  u64 loads = f->io_ns + f->lex_ns;
  u64 pp_ns = 0;
  u64 t0 = platform_time_ns();
  bool begun = pp_begin(pp, &opt->pp, dl->inputs[f->input], dl->req->cwd);
  u64 t1 = platform_time_ns();
  pp_ns += t1 - t0;
  if (begun && opt->dump_macros) {
    PPToken t;
    do {
      pp_next(pp, &t);
    } while (t.kind != PP_TOK_EOF);
    u64 t2 = platform_time_ns();
    pp_print_macros(pp, &f->out);
    pp_ns += t2 - t1;
    f->print_ns += platform_time_ns() - t2;
  } else if (begun) {
    PPPrinter p = {.pp = pp,
                   .out = &f->out,
                   .markers = opt->markers,
                   .inst = UINT32_MAX,
                   .line_start = true};
    PPToken batch[DRIVER_PP_BATCH];
    bool eof = false;
    while (!eof) {
      u64 ta = platform_time_ns();
      u32 n = 0;
      while (n < DRIVER_PP_BATCH) {
        pp_next(pp, &batch[n]);
        if (batch[n].kind == PP_TOK_EOF) {
          eof = true;
          break;
        }
        n++;
      }
      u64 tb = platform_time_ns();
      for (u32 i = 0; i < n; i++) {
        pp_print(&p, &batch[i]);
      }
      pp_ns += tb - ta;
      f->print_ns += platform_time_ns() - tb;
    }
    if (!p.line_start) {
      BufAppend(&f->out, "\n", 1);
    }
  }
  u64 loaded = f->io_ns + f->lex_ns - loads;
  f->pp_ns += pp_ns > loaded ? pp_ns - loaded : 0;
  BufAppend(&f->err, pp->diag.data, pp->diag.len);
  if (pp->errors > 0 || pp->fatal) {
    f->error = ""; // reported in its diagnostics
  }
  pp_end(pp);
  pp_release(pp);
}

// Parses and checks one input, for -fsyntax-only
static void driver_syntax_file(WorkCtx *ctx, DriverFile *f) {
  DriverLex *dl = f->dl;
  const DriverOptions *opt = dl->opt;
  DriverLocal *d = driver_local(ctx);
  lex_set_features(&d->lx, dl->features);
  DriverLoad load = {.ctx = ctx, .f = f, .d = d};
  PP *pp = pp_acquire();
  pp->load = driver_load;
  pp->load_ctx = &load;
  pp->lx = &d->lx;
  pp->idents = &driver_idents;
  pp->dirs = &dl->dirs;
  Parser *ps = ps_acquire();
  u64 loads = f->io_ns + f->lex_ns;
  u64 t0 = platform_time_ns();
  bool begun = pp_begin(pp, &opt->pp, dl->inputs[f->input], dl->req->cwd);
  u64 t1 = platform_time_ns();
  if (begun && ps != NULL) {
    ps->obj = NULL;
    ps->print_ir = NULL;
    ps_unit(ps, pp, opt->time);
  }
  u64 t2 = platform_time_ns();
  u64 loaded = f->io_ns + f->lex_ns - loads;
  // Untimed, the preprocessor's time is counted as the parser's
  u64 pp_ns = (t1 - t0) + (ps != NULL ? ps->pp_ns : 0);
  u64 total = t2 - t0;
  pp_ns = pp_ns > loaded ? pp_ns - loaded : 0;
  f->pp_ns += pp_ns;
  f->parse_ns += total > pp_ns + loaded ? total - pp_ns - loaded : 0;
  BufAppend(&f->err, pp->diag.data, pp->diag.len);
  if (pp->errors > 0 || pp->fatal || ps == NULL) {
    f->error = ps == NULL ? "out of memory" : "";
  }
  if (ps != NULL) {
    ps_release(ps);
  }
  pp_end(pp);
  pp_release(pp);
}

// Compiles one input into an object file's bytes, in f->out
static void driver_compile_file(WorkCtx *ctx, DriverFile *f) {
  DriverLex *dl = f->dl;
  const DriverOptions *opt = dl->opt;
  DriverLocal *d = driver_local(ctx);
  lex_set_features(&d->lx, dl->features);
  DriverLoad load = {.ctx = ctx, .f = f, .d = d};
  PP *pp = pp_acquire();
  pp->load = driver_load;
  pp->load_ctx = &load;
  pp->lx = &d->lx;
  pp->idents = &driver_idents;
  pp->dirs = &dl->dirs;
  Parser *ps = ps_acquire();
  u64 t0 = platform_time_ns();
  bool begun = pp_begin(pp, &opt->pp, dl->inputs[f->input], dl->req->cwd);
  if (begun && ps != NULL) {
    ps->obj = &ps->own_obj;
    ps->print_ir = opt->print_ir ? &f->out : NULL;
    ps_unit(ps, pp, opt->time);
  }
  f->parse_ns += platform_time_ns() - t0;
  BufAppend(&f->err, pp->diag.data, pp->diag.len);
  if (!begun || pp->errors > 0 || pp->fatal || ps == NULL) {
    f->error = ps == NULL ? "out of memory" : "";
  } else if (!opt->print_ir) {
    macho_write(ps->obj, &f->out);
  }
  if (ps != NULL) {
    ps->obj = NULL;
    ps->print_ir = NULL;
    ps_release(ps);
  }
  pp_end(pp);
  pp_release(pp);
}

static void driver_lex_file(WorkCtx *ctx, void *arg) {
  DriverFile *f = arg;
  DriverLex *dl = f->dl;
  const DriverOptions *opt = dl->opt;
  const char *input = dl->inputs[f->input];
  if (opt->action == DRIVER_PREPROCESS) {
    driver_pp_file(ctx, f);
    return;
  }
  if (opt->action == DRIVER_SYNTAX) {
    driver_syntax_file(ctx, f);
    return;
  }
  if (opt->action == DRIVER_COMPILE || opt->action == DRIVER_LINK) {
    driver_compile_file(ctx, f);
    return;
  }
  DriverLocal *d = driver_local(ctx);
  lex_set_features(&d->lx, dl->features);

  char path[DRIVER_PATH_MAX];
  if (!platform_path_resolve(path, sizeof(path), dl->req->cwd, input)) {
    f->error = "path too long";
    return;
  }

  const LexedFile *use = NULL;
  CacheGen *pin = NULL;
  CachePath *claim = NULL;
  if (!opt->no_cache) {
    u64 t0 = platform_time_ns();
    PlatformFileInfo checked;
    CacheResult r = cache_lookup(&driver_cache, &dl->session, ctx, path,
                                 dl->features, &use, &pin, &claim, &checked);
    f->io_ns += platform_time_ns() - t0;
    if (r == CACHE_NO_FILE) {
      f->error = "cannot open";
      return;
    }
    f->hit = r == CACHE_HIT;
    f->cached += f->hit;
  }

  // A file lexed here is in the job's arena; the cache keeps a copy of it
  ArenaTemp temp = ArenaTempBegin(ctx->arena);
  LexedFile lexed;
  if (use == NULL) {
    PlatformFileInfo info;
    i64 read_at;
    Hash128 hash;
    const char *error = driver_read_lex(d, opt, path, ctx->arena, &lexed,
                                        &info, &read_at, &hash, f);
    if (error != NULL) {
      if (claim != NULL) {
        cache_abandon(&driver_cache, ctx, claim);
      }
      ArenaTempEnd(temp);
      f->error = error;
      return;
    }
    use = &lexed;
    f->read++;
    if (claim != NULL) {
      use = cache_store(&driver_cache, &dl->session, ctx, claim, &info,
                        read_at, hash, dl->features, &lexed, &pin);
    }
  }
  driver_lex_use(f, use, d);
  cache_unpin(pin);
  ArenaTempEnd(temp);
}

// Where a request's time went, for --fastcc-time
typedef struct {
  u64 io, lex, pp, print, parse; // summed over the jobs
  u64 setup, write, request;   // on the request's thread
  u32 files, threads;
  u64 cached, read; // files taken from the cache, and read and lexed
} DriverTimes;

static void driver_time_line(Buf *b, const char *name, u64 ns, u64 total,
                             const char *note) {
  char line[160];
  int n;
  if (total != 0) {
    n = snprintf(line, sizeof(line), "  %-11s %9.2f ms %5.1f%%  %s\n", name,
                 (double)ns / 1e6, 100.0 * (double)ns / (double)total, note);
  } else {
    n = snprintf(line, sizeof(line), "  %-11s %9.2f ms         %s\n", name,
                 (double)ns / 1e6, note);
  }
  BufAppend(b, line, (u64)n);
}

// The report goes to stderr. The jobs' stages add up across threads, so
// with more than one thread they can exceed the request's wall time.
static void driver_time_report(PlatformFile err, const DriverTimes *t) {
  Buf b;
  BufInit(&b, DRIVER_OUT_RESERVE); // a reservation; it commits what it uses
  char head[200];
  int n = snprintf(head, sizeof(head),
                   "fastcc: time: %u input%s, %u thread%s; files: %llu from "
                   "the cache, %llu read\n",
                   t->files, t->files == 1 ? "" : "s", t->threads,
                   t->threads == 1 ? "" : "s", (unsigned long long)t->cached,
                   (unsigned long long)t->read);
  BufAppend(&b, head, (u64)n);
  u64 jobs = t->io + t->lex + t->pp + t->print + t->parse;
  driver_time_line(&b, "files", t->io, jobs,
                   "open, stat, read, hash, cache lookups");
  driver_time_line(&b, "lex", t->lex, jobs, "");
  if (t->pp != 0 || t->print != 0) {
    driver_time_line(&b, "preprocess", t->pp, jobs, "without the loads above");
    driver_time_line(&b, "print", t->print, jobs, "-E text or -dM");
  }
  if (t->parse != 0) {
    driver_time_line(&b, "parse", t->parse, jobs, "parse and check");
  }
  driver_time_line(&b, "jobs", jobs, 0, "the above, summed over threads");
  driver_time_line(&b, "setup", t->setup, 0, "options, before the first job");
  driver_time_line(&b, "write", t->write, 0, "output, on the request thread");
  driver_time_line(&b, "request", t->request, 0, "wall");
  platform_file_write(err, b.data, b.len);
  BufRelease(&b);
}

static void driver_lex_start(WorkCtx *ctx, DriverFile *f, u32 input) {
  f->input = input;
  f->error = NULL;
  f->hit = false;
  f->bytes = f->tokens = f->lines = 0;
  f->cached = f->read = 0;
  f->io_ns = f->lex_ns = f->pp_ns = f->print_ns = f->parse_ns = 0;
  BufReset(&f->out);
  BufReset(&f->err);
  work_submit(ctx->pool, ctx, &f->group, WORK_JOB, driver_lex_file, f);
}

// Writes an object file's bytes to path
static bool driver_write_object(Request *req, const char *path, const Buf *bytes) {
  char abs[DRIVER_PATH_MAX];
  PlatformFile file;
  if (!platform_path_resolve(abs, sizeof(abs), req->cwd, path) ||
      !platform_file_create(abs, req->umask, &file)) {
    return false;
  }
  bool ok = platform_file_write(file, bytes->data, bytes->len);
  platform_file_close(file);
  return ok;
}

static i32 driver_lex(Request *req, WorkCtx *ctx, const char **inputs,
                      u32 count, const DriverOptions *opt, PlatformFile out_file) {
  DriverLex *dl = ArenaPush(ctx->arena, sizeof(DriverLex), 64);
  *dl = (DriverLex){.req = req,
                    .opt = opt,
                    .inputs = inputs,
                    .count = count,
                    .out = out_file,
                    .features = lex_features(opt->dialect),
                    .lits = lit_config(opt->dialect)};
  lex_keywords(opt->dialect, &dl->keywords);
  cache_session_begin(&dl->session);
  pp_dir_session_begin(&dl->dirs);
  bool compile = opt->action == DRIVER_COMPILE || opt->action == DRIVER_LINK;
  bool dump = opt->action == DRIVER_DUMP || opt->action == DRIVER_DUMP_TOKENS ||
              opt->action == DRIVER_PREPROCESS || compile;

  u32 threads = ctx->pool->workers + (ctx == work_pool_owner(ctx->pool));
  u32 window = opt->jobs != 0 ? opt->jobs : DRIVER_WINDOW_PER_THREAD * threads;
  if (window > count) {
    window = count;
  }
  DriverFile *files = ArenaPush(ctx->arena, sizeof(DriverFile) * window, 64);
  memset(files, 0, sizeof(DriverFile) * window);
  for (u32 k = 0; k < window; k++) {
    files[k].dl = dl;
    if (dump) {
      BufInit(&files[k].out, DRIVER_OUT_RESERVE);
    }
    BufInit(&files[k].err, DRIVER_OUT_RESERVE);
  }
  Buf out;
  BufInit(&out, DRIVER_OUT_RESERVE);

  i32 status = 0;
  u64 bytes = 0, tokens = 0, lines = 0, files_ok = 0, hits = 0;
  u64 lex_ns = 0, io_ns = 0, pp_ns = 0, print_ns = 0, parse_ns = 0; // summed over the jobs
  u64 cached = 0, read = 0;
  u64 t0 = platform_time_ns();
  u32 next = 0;
  for (; next < window; next++) {
    driver_lex_start(ctx, &files[next], next);
  }
  for (u32 i = 0; i < count; i++) {
    DriverFile *f = &files[i % window];
    work_wait(ctx, &f->group);
    if (f->err.len > 0) {
      driver_write(dl, &out); // keep the output before its diagnostics
      platform_file_write(req->err, f->err.data, f->err.len);
    }
    if (f->error != NULL) {
      if (f->error[0] != 0) {
        driver_error(req, f->error, inputs[i]);
      }
      status = 1;
    }
    if (compile && !opt->print_ir) {
      if (f->error == NULL && !driver_write_object(req, opt->objects[i], &f->out)) {
        driver_error(req, "cannot write", opt->objects[i]);
        status = 1;
      }
      BufReset(&f->out);
    }
    if (f->error == NULL || opt->action == DRIVER_PREPROCESS ||
        opt->action == DRIVER_SYNTAX) {
      files_ok++;
      hits += f->hit;
      bytes += f->bytes;
      tokens += f->tokens;
      lines += f->lines;
      if (f->out.len > 0) {
        BufAppend(&out, f->out.data, f->out.len);
        if (out.len >= DRIVER_OUT_FLUSH) {
          driver_write(dl, &out);
        }
      }
    }
    lex_ns += f->lex_ns;
    io_ns += f->io_ns;
    pp_ns += f->pp_ns;
    print_ns += f->print_ns;
    parse_ns += f->parse_ns;
    cached += f->cached;
    read += f->read;
    if (next < count) {
      driver_lex_start(ctx, f, next++);
    }
  }
  u64 wall_ns = platform_time_ns() - t0;

  if (opt->action == DRIVER_BENCH) {
    char line[400];
    int n = snprintf(line, sizeof(line),
                     "files %llu bytes %llu tokens %llu lines %llu "
                     "identifiers %u lex_ns %llu io_ns %llu wall_ns %llu "
                     "threads %u hits %llu stats %llu cached_bytes %llu\n",
                     (unsigned long long)files_ok, (unsigned long long)bytes,
                     (unsigned long long)tokens, (unsigned long long)lines,
                     ident_count(&driver_idents),
                     (unsigned long long)lex_ns, (unsigned long long)io_ns,
                     (unsigned long long)wall_ns, threads,
                     (unsigned long long)hits,
                     (unsigned long long)dl->session.stats,
                     (unsigned long long)cache_bytes(&driver_cache));
    BufAppend(&out, line, (u64)n);
  }
  driver_write(dl, &out);
  BufRelease(&out);
  if (opt->time) {
    DriverTimes times = {.io = io_ns,
                         .lex = lex_ns,
                         .pp = pp_ns,
                         .print = print_ns,
                         .parse = parse_ns,
                         .setup = t0 - opt->start_ns,
                         .write = dl->write_ns,
                         .request = platform_time_ns() - opt->start_ns,
                         .files = count,
                         .threads = threads,
                         .cached = cached,
                         .read = read};
    driver_time_report(req->err, &times);
  }
  pp_dir_session_end(&dl->dirs);
  cache_session_end(&dl->session);
  for (u32 k = 0; k < window; k++) {
    if (dump) {
      BufRelease(&files[k].out);
    }
    BufRelease(&files[k].err);
  }
  return status;
}

// The request's value of an environment variable, or NULL
static const char *driver_env(const Request *req, const char *name) {
  u64 len = strlen(name);
  for (u32 i = 0; i < req->envc; i++) {
    if (strncmp(req->envp[i], name, len) == 0 && req->envp[i][len] == '=') {
      return req->envp[i] + len + 1;
    }
  }
  return NULL;
}

// The preprocessor's options from the command line, gathered while the
// arguments are parsed and turned into PPOptions after
typedef struct {
  Buf dirs;   // PPDir, one list per group below, joined in search order
  Buf quote;  // PPDir: -iquote
  Buf angled; // PPDir: -I and -F
  Buf system; // PPDir: -isystem
  Buf after;  // PPDir: -idirafter
  Buf predefines; // text of #define, #undef and #include lines
  Buf includes;   // text of the #include lines for -include, after the rest
  const char *sysroot;
  bool no_std;     // -nostdinc
  bool no_builtin; // -nobuiltininc
  bool no_system;  // -nostdlibinc
} DriverPP;

static void driver_pp_dir(Arena *arena, Buf *list, const char *path, u8 kind,
                          bool system, bool framework) {
  PPDir *d = BufExtend(list, sizeof(PPDir));
  d->path = path;
  d->kind = kind;
  d->system = system;
  d->framework = framework;
  (void)arena;
}

// -DNAME, -DNAME=VALUE, or -UNAME as a line of the predefines
static void driver_pp_define(DriverPP *p, const char *arg, bool undef) {
  if (undef) {
    BufAppend(&p->predefines, "#undef ", 7);
    BufAppend(&p->predefines, arg, strlen(arg));
  } else {
    BufAppend(&p->predefines, "#define ", 8);
    const char *eq = strchr(arg, '=');
    if (eq == NULL) {
      BufAppend(&p->predefines, arg, strlen(arg));
      BufAppend(&p->predefines, " 1", 2);
    } else {
      BufAppend(&p->predefines, arg, (u64)(eq - arg));
      BufAppend(&p->predefines, " ", 1);
      BufAppend(&p->predefines, eq + 1, strlen(eq + 1));
    }
  }
  BufAppend(&p->predefines, "\n", 1);
}

// Joins the search lists in Clang's order: -iquote, -I and -F, -isystem,
// the compiler's own headers, the system's, then -idirafter
static void driver_pp_finish(Arena *arena, const Request *req, DriverPP *p,
                             PPOptions *o) {
  Buf *dirs = &p->dirs;
  BufAppend(dirs, p->quote.data, p->quote.len);
  BufAppend(dirs, p->angled.data, p->angled.len);
  BufAppend(dirs, p->system.data, p->system.len);
  if (!p->no_std && !p->no_builtin) {
    driver_pp_dir(arena, dirs, PP_BUILTIN_DIR, PP_DIR_BUILTIN, true, false);
  }
  if (!p->no_std && !p->no_system) {
    const char *root = p->sysroot;
    if (root == NULL) {
      root = driver_env(req, "SDKROOT");
    }
    char found[DRIVER_PATH_MAX];
    if (root == NULL || root[0] == 0) {
      if (platform_default_sysroot(driver_env(req, "DEVELOPER_DIR"), found,
                                   sizeof(found))) {
        root = found;
      } else {
        root = "";
      }
    }
    const PlatformIncludeDir *sys;
    u32 n = platform_include_dirs(&sys);
    for (u32 i = 0; i < n; i++) {
      u64 rl = strlen(root), pl = strlen(sys[i].path);
      char *path = ArenaPush(arena, rl + pl + 2, 1);
      memcpy(path, root, rl);
      u64 at = rl;
      if (rl > 0 && root[rl - 1] != '/' && pl > 0) {
        path[at++] = '/';
      }
      memcpy(path + at, sys[i].path, pl + 1);
      driver_pp_dir(arena, dirs, path, PP_DIR_ANGLED, true, sys[i].framework);
    }
  }
  BufAppend(dirs, p->after.data, p->after.len);
  o->dirs = (const PPDir *)(void *)dirs->data;
  o->dir_count = (u32)(dirs->len / sizeof(PPDir));
  BufAppend(&p->predefines, p->includes.data, p->includes.len);
  BufAppend(&p->predefines, "", 1);
  o->predefines = (const char *)p->predefines.data;

  const char *epoch = driver_env(req, "SOURCE_DATE_EPOCH");
  char *end = NULL;
  long long v = epoch != NULL ? strtoll(epoch, &end, 10) : 0;
  if (epoch != NULL && epoch[0] != 0 && *end == 0 && v >= 0) {
    o->date = (i64)v;
    o->date_fixed = true;
  } else {
    i64 now = platform_wall_ns() / 1000000000;
    o->date = now + platform_utc_offset_s(now);
  }
}

static void driver_pp_release(DriverPP *p) {
  Buf *bufs[] = {&p->dirs,   &p->quote,      &p->angled,  &p->system,
                 &p->after,  &p->predefines, &p->includes};
  for (u32 i = 0; i < LEX_COUNT(bufs); i++) {
    BufRelease(bufs[i]);
  }
}

// One argument for the linker: arg itself, or the object of C input input
typedef struct {
  const char *arg;
  i32 input; // or -1
} DriverLinkItem;

static bool driver_ends_with(const char *s, const char *suffix) {
  u64 n = strlen(s), m = strlen(suffix);
  return n >= m && memcmp(s + n - m, suffix, m) == 0;
}

static bool driver_is_c(const char *path) {
  return driver_ends_with(path, ".c") || driver_ends_with(path, ".i") ||
         strcmp(path, "-") == 0;
}

// Linker options that take the next argument as their value
static bool driver_link_valued(const char *arg) {
  static const char *const names[] = {"-framework",     "-undefined",      "-install_name",
                                      "-current_version", "-compatibility_version",
                                      "-weak_framework", "-exported_symbols_list",
                                      "-bundle_loader"};
  for (u32 k = 0; k < LEX_COUNT(names); k++) {
    if (strcmp(arg, names[k]) == 0) {
      return true;
    }
  }
  return false;
}

// The object file each input compiles to: output, for one input; with -c,
// the input's name with .o, in the working directory; for a link, a file
// of the temporary directory
static const char **driver_object_paths(Request *req, Arena *arena, const char **inputs,
                                        u32 count, const char *output, bool temp) {
  const char **paths = ArenaPush(arena, sizeof(char *) * (count ? count : 1), 8);
  for (u32 k = 0; k < count; k++) {
    if (temp) {
      char name[96], path[DRIVER_PATH_MAX];
      snprintf(name, sizeof(name), "fastcc-%llu-%llu-%u.o",
               (unsigned long long)platform_process_id(),
               (unsigned long long)platform_time_ns(), k);
      if (!platform_temp_path(path, sizeof(path), req->envp, name)) {
        return NULL;
      }
      u64 n = strlen(path);
      char *copy = ArenaPush(arena, n + 1, 1);
      memcpy(copy, path, n + 1);
      paths[k] = copy;
      continue;
    }
    if (output != NULL) {
      paths[k] = output;
      continue;
    }
    const char *in = inputs[k];
    const char *base = in + platform_path_dir_len(in);
    while (*base == '/') {
      base++;
    }
    u64 n = strlen(base);
    if (n >= 2 && base[n - 2] == '.') {
      n -= 2;
    }
    char *path = ArenaPush(arena, n + 3, 1);
    memcpy(path, base, n);
    memcpy(path + n, ".o", 3);
    paths[k] = path;
  }
  return paths;
}

// Links the objects and the linker's arguments into output, or a.out
static i32 driver_link(Request *req, Arena *arena, const DriverLinkItem *items, u32 n,
                       const char **objects, const char *output) {
  char **argv = ArenaPush(arena, sizeof(char *) * (n + 8), 8);
  u32 k = 0;
  argv[k++] = (char *)platform_link_driver();
  argv[k++] = "-o";
  argv[k++] = (char *)(output != NULL ? output : "a.out");
  for (u32 i = 0; i < n; i++) {
    argv[k++] = (char *)(items[i].input >= 0 ? objects[items[i].input] : items[i].arg);
  }
  argv[k] = NULL;
  i32 status;
  if (!platform_spawn(argv, req->cwd, req->envp, req->out, req->err, &status)) {
    driver_error(req, "cannot run the linker", argv[0]);
    return 1;
  }
  return status == 0 ? 0 : 1;
}

// Runs a request on a thread of the work pool, ctx being its context
i32 driver_run(Request *req, WorkCtx *ctx) {
  u64 start_ns = platform_time_ns();
  Arena *arena = ctx->arena;
  // TODO: not use strcmp
  if (req->argc < 2) {
    driver_print(req->err, "fastcc: error: no input files\n");
    return 1;
  }
  const char **inputs = ArenaPush(arena, sizeof(char *) * req->argc, 8);
  u32 count = 0;
  // What the linker gets, in order: its own arguments, and inputs that are
  // not C, as themselves; C inputs as the index of their object
  DriverLinkItem *items = ArenaPush(arena, sizeof(DriverLinkItem) * req->argc, 8);
  u32 item_count = 0;
  DriverOptions opt = {.action = DRIVER_LINK,
                       .dialect = {.version = STD_C17, .gnu = true},
                       .window = FILE_STREAM_WINDOW,
                       .memory = false,
                       .jobs = 0,
                       .no_cache = false,
                       .markers = true,
                       .start_ns = start_ns};
  DriverPP pp = {0};
  Buf *pp_bufs[] = {&pp.dirs,   &pp.quote,      &pp.angled,  &pp.system,
                    &pp.after,  &pp.predefines, &pp.includes};
  for (u32 k = 0; k < LEX_COUNT(pp_bufs); k++) {
    BufInit(pp_bufs[k], (u64)1 << 30);
  }
  const char *output = NULL;
  i32 status = 1;
  for (u32 i = 1; i < req->argc; i++) {
    const char *arg = req->argv[i];
    // Options with a value, joined (-Idir) or as the next argument (-I dir)
    static const char *const valued[] = {
        "-D",        "-U",          "-I",       "-F",       "-o",
        "-isystem",  "-iquote",     "-idirafter", "-include", "-isysroot",
        "--sysroot", "-iframework"};
    const char *name = NULL, *value = NULL;
    for (u32 k = 0; k < LEX_COUNT(valued); k++) {
      u64 len = strlen(valued[k]);
      if (strncmp(arg, valued[k], len) != 0) {
        continue;
      }
      bool short_opt = len == 2;
      if (arg[len] == 0) {
        if (i + 1 >= req->argc) {
          driver_error(req, "argument to option missing", arg);
          goto done;
        }
        name = valued[k];
        value = req->argv[++i];
      } else if (short_opt || (strcmp(valued[k], "--sysroot") == 0 &&
                               arg[len] == '=')) {
        name = valued[k];
        value = arg + len + (arg[len] == '=' && !short_opt);
      } else if (strcmp(valued[k], "-isysroot") == 0 ||
                 strcmp(valued[k], "-iframework") == 0 ||
                 strcmp(valued[k], "-include") == 0 ||
                 strcmp(valued[k], "-isystem") == 0 ||
                 strcmp(valued[k], "-iquote") == 0 ||
                 strcmp(valued[k], "-idirafter") == 0) {
        name = valued[k];
        value = arg + len; // Clang takes these joined too
      } else {
        continue;
      }
      break;
    }
    if (name != NULL) {
      if (strcmp(name, "-D") == 0 || strcmp(name, "-U") == 0) {
        driver_pp_define(&pp, value, name[1] == 'U');
      } else if (strcmp(name, "-I") == 0) {
        driver_pp_dir(ctx->arena, &pp.angled, value, PP_DIR_ANGLED, false,
                      false);
      } else if (strcmp(name, "-F") == 0) {
        driver_pp_dir(ctx->arena, &pp.angled, value, PP_DIR_ANGLED, false,
                      true);
      } else if (strcmp(name, "-isystem") == 0) {
        driver_pp_dir(ctx->arena, &pp.system, value, PP_DIR_ANGLED, true,
                      false);
      } else if (strcmp(name, "-iframework") == 0) {
        driver_pp_dir(ctx->arena, &pp.system, value, PP_DIR_ANGLED, true,
                      true);
      } else if (strcmp(name, "-iquote") == 0) {
        driver_pp_dir(ctx->arena, &pp.quote, value, PP_DIR_QUOTE, false,
                      false);
      } else if (strcmp(name, "-idirafter") == 0) {
        driver_pp_dir(ctx->arena, &pp.after, value, PP_DIR_ANGLED, true,
                      false);
      } else if (strcmp(name, "-include") == 0) {
        // The preprocessor looks for it in the working directory first
        BufAppend(&pp.includes, "#include \"", 10);
        BufAppend(&pp.includes, value, strlen(value));
        BufAppend(&pp.includes, "\"\n", 2);
      } else if (strcmp(name, "-o") == 0) {
        output = value;
      } else {
        pp.sysroot = value;
      }
      continue;
    }
    if (strcmp(arg, "--version") == 0) {
      driver_print(req->out, "fastcc " FASTCC_BUILD_ID "\n");
      return 0;
    }
    // Shows which process ran the request, for tests of the server
    if (strcmp(arg, "--fastcc-server-info") == 0) {
      char line[64];
      snprintf(line, sizeof(line), "%s %llu\n",
               req->served ? "server" : "in-process",
               (unsigned long long)platform_process_id());
      driver_print(req->out, line);
      return 0;
    }
    if (strncmp(arg, "-std=", 5) == 0) {
      if (!lex_parse_std(arg + 5, &opt.dialect)) {
        driver_error(req, "unknown C standard", arg + 5);
        goto done;
      }
    } else if (strcmp(arg, "-E") == 0) {
      opt.action = DRIVER_PREPROCESS;
    } else if (strcmp(arg, "-fsyntax-only") == 0) {
      opt.action = DRIVER_SYNTAX;
    } else if (strcmp(arg, "-dM") == 0) {
      opt.dump_macros = true;
    } else if (strcmp(arg, "-P") == 0) {
      opt.markers = false;
    } else if (strcmp(arg, "-nostdinc") == 0) {
      pp.no_std = true;
    } else if (strcmp(arg, "-nobuiltininc") == 0) {
      pp.no_builtin = true;
    } else if (strcmp(arg, "-nostdlibinc") == 0) {
      pp.no_system = true;
    } else if (strncmp(arg, "-O", 2) == 0) {
      opt.pp.optimize = strcmp(arg, "-O0") == 0                          ? 0
                        : strcmp(arg, "-Os") == 0 || strcmp(arg, "-Oz") == 0 ? 2
                                                                         : 1;
    } else if (strcmp(arg, "-dump-raw-tokens") == 0) {
      opt.action = DRIVER_DUMP;
    } else if (strcmp(arg, "-dump-tokens") == 0) {
      opt.action = DRIVER_DUMP_TOKENS;
    } else if (strcmp(arg, "--fastcc-lex-bench") == 0) {
      opt.action = DRIVER_BENCH;
    } else if (strcmp(arg, "--fastcc-lex-memory") == 0) {
      opt.memory = true; // tests lex_text, the preprocessor's entry point
    } else if (strncmp(arg, "--fastcc-lex-window=", 20) == 0) {
      // A small window makes tests cross many refills
      char *end;
      unsigned long long n = strtoull(arg + 20, &end, 10);
      if (*end != 0 || n < 1 || n > ((u64)1 << 30)) {
        driver_error(req, "bad window size", arg + 20);
        goto done;
      }
      opt.window = n;
    } else if (strcmp(arg, "--fastcc-time") == 0) {
      opt.time = true;
    } else if (strcmp(arg, "--fastcc-no-cache") == 0) {
      opt.no_cache = true; // measures the lexer, not the cache
    } else if (strncmp(arg, "--fastcc-jobs=", 14) == 0) {
      // Fewer jobs in flight measure how lexing scales with threads
      char *end;
      unsigned long long n = strtoull(arg + 14, &end, 10);
      if (*end != 0 || n < 1 || n > 1u << 20) {
        driver_error(req, "bad job count", arg + 14);
        goto done;
      }
      opt.jobs = (u32)n;
    } else if (strcmp(arg, "-c") == 0) {
      opt.action = DRIVER_COMPILE;
    } else if (strcmp(arg, "--fastcc-lex") == 0) {
      opt.action = DRIVER_LEX;
    } else if (strcmp(arg, "--fastcc-ir") == 0) {
      opt.print_ir = true;
    } else if (strncmp(arg, "-Wl,", 4) == 0 || strncmp(arg, "-l", 2) == 0 ||
               strncmp(arg, "-L", 2) == 0 || strcmp(arg, "-shared") == 0 ||
               strcmp(arg, "-dynamiclib") == 0 || strcmp(arg, "-bundle") == 0 ||
               strcmp(arg, "-rdynamic") == 0 || strcmp(arg, "-static") == 0) {
      items[item_count++] = (DriverLinkItem){.arg = arg, .input = -1};
      if (strcmp(arg, "-L") == 0 && i + 1 < req->argc) {
        items[item_count++] = (DriverLinkItem){.arg = req->argv[++i], .input = -1};
      }
    } else if (driver_link_valued(arg)) {
      // A linker option with a value, such as -framework Name
      if (i + 1 >= req->argc) {
        driver_error(req, "argument to option missing", arg);
        goto done;
      }
      items[item_count++] = (DriverLinkItem){.arg = arg, .input = -1};
      items[item_count++] = (DriverLinkItem){.arg = req->argv[++i], .input = -1};
    } else if (strcmp(arg, "-MF") == 0 || strcmp(arg, "-MT") == 0 ||
               strcmp(arg, "-MQ") == 0 || strcmp(arg, "-arch") == 0 ||
               strcmp(arg, "-target") == 0) {
      // Dependency files are not written yet; one target only
      if (i + 1 >= req->argc) {
        driver_error(req, "argument to option missing", arg);
        goto done;
      }
      i++;
    } else if (strncmp(arg, "-W", 2) == 0 || strncmp(arg, "-g", 2) == 0 ||
               strncmp(arg, "-f", 2) == 0 || strncmp(arg, "-m", 2) == 0 ||
               strcmp(arg, "-pthread") == 0 || strcmp(arg, "-pipe") == 0 ||
               strcmp(arg, "-w") == 0 || strncmp(arg, "-pedantic", 9) == 0 ||
               strcmp(arg, "-MD") == 0 || strcmp(arg, "-MMD") == 0 ||
               strcmp(arg, "-MP") == 0 || strncmp(arg, "--target=", 9) == 0) {
      // Warnings come with the later phases; the rest changes nothing here
    } else if (arg[0] == '-' && arg[1] != 0) {
      driver_error(req, "unknown argument", arg);
      goto done;
    } else if (driver_is_c(arg) || opt.action != DRIVER_LINK) {
      items[item_count++] = (DriverLinkItem){.arg = arg, .input = (i32)count};
      inputs[count++] = arg;
    } else {
      items[item_count++] = (DriverLinkItem){.arg = arg, .input = -1};
    }
  }
  if (opt.action == DRIVER_LINK && count == 0 && item_count > 0 && !opt.print_ir) {
    // Objects only: nothing to compile
    status = driver_link(req, arena, items, item_count, NULL, output);
    goto done;
  }
  if (count == 0) {
    driver_print(req->err, "fastcc: error: no input files\n");
    goto done;
  }
  if (opt.dump_macros && opt.action != DRIVER_PREPROCESS) {
    driver_print(req->err, "fastcc: error: -dM goes with -E\n");
    goto done;
  }
  opt.pp.dialect = opt.dialect;
  opt.pp.features = lex_features(opt.dialect);
  opt.pp.events = opt.markers && opt.action == DRIVER_PREPROCESS;
  driver_pp_finish(ctx->arena, req, &pp, &opt.pp);
  bool compile = opt.action == DRIVER_COMPILE || opt.action == DRIVER_LINK;
  if (opt.print_ir && opt.action == DRIVER_LINK) {
    opt.action = DRIVER_COMPILE;
  }
  if (compile && !opt.print_ir) {
    if (opt.action == DRIVER_COMPILE && output != NULL && count > 1) {
      driver_print(req->err,
                   "fastcc: error: cannot specify -o when generating multiple output files\n");
      goto done;
    }
    opt.objects = driver_object_paths(req, arena, inputs, count,
                                      opt.action == DRIVER_LINK ? NULL : output,
                                      opt.action == DRIVER_LINK);
    if (opt.objects == NULL) {
      driver_print(req->err, "fastcc: error: cannot name the object files\n");
      goto done;
    }
  }
  PlatformFile out = req->out;
  if (output != NULL && strcmp(output, "-") != 0 && (!compile || opt.print_ir)) {
    char abs[DRIVER_PATH_MAX];
    if (!platform_path_resolve(abs, sizeof(abs), req->cwd, output) ||
        !platform_file_create(abs, req->umask, &out)) {
      driver_error(req, "cannot write", output);
      goto done;
    }
  }
  status = driver_lex(req, ctx, inputs, count, &opt, out);
  if (out.handle != req->out.handle) {
    platform_file_close(out);
  }
  if (opt.action == DRIVER_LINK && !opt.print_ir) {
    if (status == 0) {
      status = driver_link(req, arena, items, item_count, opt.objects, output);
    }
    for (u32 k = 0; k < count; k++) {
      char abs[DRIVER_PATH_MAX];
      if (platform_path_resolve(abs, sizeof(abs), req->cwd, opt.objects[k])) {
        platform_file_remove(abs);
      }
    }
  }
done:
  driver_pp_release(&pp);
  return status;
}

// --------------------------------------
// Server
//
// One thread accepts connections as soon as they arrive and submits each as a
// request to the work pool, whose workers run it along with the jobs it
// splits into. Accepting at once keeps the kernel's backlog short, which
// macOS caps at 128 connections, so a build running far more jobs than there
// are cores never has a connection refused.
//
// The server exits after SERVER_IDLE_NS with no request queued or running.
// FASTCC_SERVER_IDLE, in seconds, overrides it.

#define SERVER_IDLE_NS ((u64)15 * 60 * 1000000000u)
#define SERVER_ARENA ((u64)1 << 32)

static struct {
  PlatformSocket listener;
  char socket_path[PLATFORM_IPC_PATH_MAX];
  u64 idle_ns;

  PlatformMutex mutex;
  u32 active;  // requests queued or running
  u64 last_at; // when the last request finished

  PlatformThread acceptor;
  WorkPool pool;
} server;

// Reads one request into arena. On success the request owns the three
// received files. Returns false if the message is malformed or the client
// hung up, and then holds no files.
static bool server_read_request(PlatformSocket conn, Arena *arena,
                                Request *req) {
  RequestHeader h;
  PlatformFile files[REQUEST_FILES];
  u32 file_count = 0;
  if (!platform_ipc_recv(conn, &h, sizeof(h), files, REQUEST_FILES,
                         &file_count)) {
    return false;
  }

  bool ok = file_count == REQUEST_FILES && h.magic == REQUEST_MAGIC &&
            h.body_len > 0 && h.body_len <= REQUEST_BODY_MAX && h.argc > 0 &&
            h.argc < h.body_len && h.envc < h.body_len;

  char *body = NULL;
  if (ok) {
    body = ArenaPush(arena, h.body_len, 1);
    ok = platform_ipc_recv(conn, body, h.body_len, NULL, 0, NULL);
  }

  // The body must hold exactly 1 + argc + envc strings
  char **argv = NULL;
  char **envp = NULL;
  if (ok) {
    argv = ArenaPush(arena, ((u64)h.argc + 1) * sizeof(char *), 8);
    envp = ArenaPush(arena, ((u64)h.envc + 1) * sizeof(char *), 8);
    char *p = body;
    char *end = body + h.body_len;
    u64 total = 1 + (u64)h.argc + h.envc;
    for (u64 i = 0; ok && i < total; i++) {
      char *z = p < end ? memchr(p, 0, (size_t)(end - p)) : NULL;
      if (z == NULL) {
        ok = false;
        break;
      }
      if (i == 0) {
        req->cwd = p;
      } else if (i <= h.argc) {
        argv[i - 1] = p;
      } else {
        envp[i - 1 - h.argc] = p;
      }
      p = z + 1;
    }
    ok = ok && p == end;
  }

  if (!ok) {
    for (u32 i = 0; i < file_count; i++) {
      platform_file_close(files[i]);
    }
    return false;
  }

  argv[h.argc] = NULL;
  envp[h.envc] = NULL;
  req->argc = h.argc;
  req->argv = argv;
  req->envc = h.envc;
  req->envp = envp;
  req->umask = h.umask;
  req->in = files[0];
  req->out = files[1];
  req->err = files[2];
  req->served = true;
  return true;
}

static void server_serve(PlatformSocket conn, WorkCtx *ctx) {
  ArenaTemp temp = ArenaTempBegin(ctx->arena);
  Request req;
  if (server_read_request(conn, ctx->arena, &req)) {
    Response r = {.magic = REQUEST_MAGIC, .status = driver_run(&req, ctx)};
    // The client's files close before it hears back: Ninja reads a job's
    // output until every copy of the pipe is closed, so a copy kept here
    // would hold up the build after the client exits
    platform_file_close(req.in);
    platform_file_close(req.out);
    platform_file_close(req.err);
    platform_ipc_send(conn, &r, sizeof(r), NULL, 0);
  }
  ArenaTempEnd(temp);
}

// A request, as a work item: arg is the connection's handle
static void server_request(WorkCtx *ctx, void *arg) {
  PlatformSocket conn = {.handle = (u64)(uintptr_t)arg};
  server_serve(conn, ctx);
  platform_ipc_close(conn);
  platform_mutex_lock(&server.mutex);
  server.active--;
  server.last_at = platform_time_ns();
  platform_mutex_unlock(&server.mutex);
}

static void server_accept_loop(void *arg) {
  (void)arg;
  for (;;) {
    PlatformSocket conn;
    if (!platform_ipc_accept(server.listener, &conn)) {
      // Out of descriptors, most likely: wait for requests to finish
      platform_sleep_ns(1000000);
      continue;
    }
    if (!platform_ipc_peer_is_same_user(conn)) {
      platform_ipc_close(conn);
      continue;
    }
    platform_mutex_lock(&server.mutex);
    server.active++;
    platform_mutex_unlock(&server.mutex);
    work_submit(&server.pool, NULL, NULL, WORK_REQUEST, server_request,
                (void *)(uintptr_t)conn.handle);
  }
}

// Runs the compile server on a listening socket until it has been idle long
// enough. The caller holds the lock that guards socket_path, and keeps it for
// as long as this process lives.
_Noreturn void server_main(PlatformSocket listener, const char *socket_path) {
  server.listener = listener;
  snprintf(server.socket_path, sizeof(server.socket_path), "%s", socket_path);
  server.idle_ns = SERVER_IDLE_NS;
  const char *idle = platform_env_get("FASTCC_SERVER_IDLE");
  if (idle != NULL && idle[0] != 0) {
    server.idle_ns = (u64)strtoull(idle, NULL, 10) * 1000000000u;
  }

  platform_mutex_init(&server.mutex);
  server.last_at = platform_time_ns();

  // One worker per core: this thread only watches for idleness. The pool
  // starts before accepting, since the acceptor submits to it; clients queue
  // in the backlog meanwhile.
  Arena *arena = ArenaNew(SERVER_ARENA);
  if (!driver_init() || !work_pool_start(&server.pool, platform_cpu_count(), arena) ||
      !platform_thread_start(&server.acceptor, server_accept_loop, NULL)) {
    platform_process_exit(2);
  }

  // Removing the socket file under the mutex means no new client can find
  // this server once it decides to exit. A client that connected just before
  // gets no answer and compiles in-process.
  for (;;) {
    platform_sleep_ns(1000000000u);
    platform_mutex_lock(&server.mutex);
    bool idle_now = server.active == 0 &&
                    platform_time_ns() - server.last_at >= server.idle_ns;
    if (idle_now) {
      platform_file_remove(server.socket_path);
      platform_process_exit(0);
    }
    platform_mutex_unlock(&server.mutex);
  }
}
