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
} DriverAction;

typedef struct {
  DriverAction action;
  Dialect dialect;
  u64 window;  // the file stream's first window
  bool memory; // read each file whole and lex it from memory
  u32 jobs;    // files in flight at once, or 0 for 8 per thread
  bool no_cache; // lex every file, neither using nor filling the cache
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
} DriverLex;

// A window slot: one file's job and its result
typedef struct {
  DriverLex *dl;
  u32 input;
  WorkGroup group;
  Buf out;           // the dump, for the dump actions
  const char *error; // what went wrong, or NULL
  bool hit; // came from the file cache
  u64 bytes, tokens, lines, lex_ns, io_ns;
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

static void driver_lex_file(WorkCtx *ctx, void *arg) {
  DriverFile *f = arg;
  DriverLex *dl = f->dl;
  const DriverOptions *opt = dl->opt;
  const char *input = dl->inputs[f->input];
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
    CacheResult r = cache_lookup(&driver_cache, &dl->session, ctx, path,
                                 dl->features, &use, &pin, &claim);
    f->io_ns += platform_time_ns() - t0;
    if (r == CACHE_NO_FILE) {
      f->error = "cannot open";
      return;
    }
    f->hit = r == CACHE_HIT;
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
    if (claim != NULL) {
      use = cache_store(&driver_cache, &dl->session, ctx, claim, &info,
                        read_at, hash, dl->features, &lexed, &pin);
    }
  }
  driver_lex_use(f, use, d);
  cache_unpin(pin);
  ArenaTempEnd(temp);
}

static void driver_lex_start(WorkCtx *ctx, DriverFile *f, u32 input) {
  f->input = input;
  f->error = NULL;
  f->hit = false;
  f->bytes = f->tokens = f->lines = f->lex_ns = f->io_ns = 0;
  BufReset(&f->out);
  work_submit(ctx->pool, ctx, &f->group, WORK_JOB, driver_lex_file, f);
}

static i32 driver_lex(Request *req, WorkCtx *ctx, const char **inputs,
                      u32 count, const DriverOptions *opt) {
  DriverLex *dl = ArenaPush(ctx->arena, sizeof(DriverLex), 64);
  *dl = (DriverLex){.req = req,
                    .opt = opt,
                    .inputs = inputs,
                    .count = count,
                    .features = lex_features(opt->dialect),
                    .lits = lit_config(opt->dialect)};
  lex_keywords(opt->dialect, &dl->keywords);
  cache_session_begin(&dl->session);
  bool dump = opt->action == DRIVER_DUMP || opt->action == DRIVER_DUMP_TOKENS;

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
  }
  Buf out;
  BufInit(&out, DRIVER_OUT_RESERVE);

  i32 status = 0;
  u64 bytes = 0, tokens = 0, lines = 0, files_ok = 0, hits = 0;
  u64 lex_ns = 0, io_ns = 0; // summed over the jobs
  u64 t0 = platform_time_ns();
  u32 next = 0;
  for (; next < window; next++) {
    driver_lex_start(ctx, &files[next], next);
  }
  for (u32 i = 0; i < count; i++) {
    DriverFile *f = &files[i % window];
    work_wait(ctx, &f->group);
    if (f->error != NULL) {
      driver_error(req, f->error, inputs[i]);
      status = 1;
    } else {
      files_ok++;
      hits += f->hit;
      bytes += f->bytes;
      tokens += f->tokens;
      lines += f->lines;
      if (f->out.len > 0) {
        BufAppend(&out, f->out.data, f->out.len);
        if (out.len >= DRIVER_OUT_FLUSH) {
          driver_flush(req->out, &out);
        }
      }
    }
    lex_ns += f->lex_ns;
    io_ns += f->io_ns;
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
  driver_flush(req->out, &out);
  BufRelease(&out);
  cache_session_end(&dl->session);
  if (dump) {
    for (u32 k = 0; k < window; k++) {
      BufRelease(&files[k].out);
    }
  }
  return status;
}

// Runs a request on a thread of the work pool, ctx being its context
i32 driver_run(Request *req, WorkCtx *ctx) {
  Arena *arena = ctx->arena;
  // TODO: not use strcmp
  if (req->argc < 2) {
    driver_print(req->err, "fastcc: error: no input files\n");
    return 1;
  }
  const char **inputs = ArenaPush(arena, sizeof(char *) * req->argc, 8);
  u32 count = 0;
  DriverOptions opt = {.action = DRIVER_LEX,
                       .dialect = {.version = STD_C17, .gnu = true},
                       .window = FILE_STREAM_WINDOW,
                       .memory = false,
                       .jobs = 0,
                       .no_cache = false};
  for (u32 i = 1; i < req->argc; i++) {
    const char *arg = req->argv[i];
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
        return 1;
      }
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
        return 1;
      }
      opt.window = n;
    } else if (strcmp(arg, "--fastcc-no-cache") == 0) {
      opt.no_cache = true; // measures the lexer, not the cache
    } else if (strncmp(arg, "--fastcc-jobs=", 14) == 0) {
      // Fewer jobs in flight measure how lexing scales with threads
      char *end;
      unsigned long long n = strtoull(arg + 14, &end, 10);
      if (*end != 0 || n < 1 || n > 1u << 20) {
        driver_error(req, "bad job count", arg + 14);
        return 1;
      }
      opt.jobs = (u32)n;
    } else if (strncmp(arg, "-W", 2) == 0) {
      // Warnings come with the later phases
    } else if (arg[0] == '-' && arg[1] != 0) {
      driver_error(req, "unknown argument", arg);
      return 1;
    } else {
      inputs[count++] = arg;
    }
  }
  if (count == 0) {
    driver_print(req->err, "fastcc: error: no input files\n");
    return 1;
  }
  return driver_lex(req, ctx, inputs, count, &opt);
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
