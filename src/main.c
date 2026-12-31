/*
 * main.c is the compiler's entrypoint. It turns the command line into a
 * request and decides which role this process plays:
 * 1. A client, when a compile server is running: the server runs the request.
 * 2. The starter, when no server is running: it wins the server lock, forks
 *    the server, then carries on as a client.
 * 3. An in-process compile, when FASTCC_NO_SERVER is set or no server can be
 *    reached. This is the same driver with one request and empty caches, so
 *    a build always works without the server.
 *
 * The compiler is a unity build: this file includes every other source file,
 * and is the only file passed to the C compiler.
 */

#include "base.c"
#include "unicode.c"
#include "lex.c"
#include "cache.c"
#include "neon.c"
#include "pp.c"
#include "types.c"
#include "ir.c"
#include "arm64.c"
#include "macho.c"
#include "parse.c"
#include "server.c"
#include "client.c"

#define MAIN_ARENA ((u64)1 << 32)

// How long a client keeps trying to reach a server that another process is
// starting, before it compiles in-process
#define MAIN_CONNECT_DEADLINE_NS ((u64)500 * 1000000u)

// Waits between connection attempts. A refused connection usually means the
// server's backlog is full, which macOS caps at 128, and the server drains it
// within a millisecond, so retries start short and stay short.
#define MAIN_RETRY_FIRST_NS ((u64)20 * 1000u)
#define MAIN_RETRY_MAX_NS ((u64)1000 * 1000u)

// Builds the request from this process. Returns false if the working
// directory cannot be read, which rules out the server, since it has no
// working directory of its own.
static bool main_request(Request *req, int argc, char **argv, Arena *arena) {
  char **envp = platform_environment();
  u32 envc = 0;
  while (envp != NULL && envp[envc] != NULL) {
    envc++;
  }
  *req = (Request){.cwd = ".",
                   .argc = (u32)argc,
                   .argv = argv,
                   .envc = envc,
                   .envp = envp,
                   .umask = platform_umask(),
                   .in = platform_std_file(PLATFORM_STDIN),
                   .out = platform_std_file(PLATFORM_STDOUT),
                   .err = platform_std_file(PLATFORM_STDERR)};

  for (u64 cap = 4096; cap <= ((u64)1 << 20); cap *= 2) {
    ArenaTemp temp = ArenaTempBegin(arena);
    char *cwd = ArenaPush(arena, cap, 1);
    if (platform_working_dir(cwd, cap)) {
      req->cwd = cwd;
      return true;
    }
    ArenaTempEnd(temp);
  }
  return false;
}

// Connects to the compile server, starting one if none is running. The lock
// decides which process starts it: the lock is held for exactly as long as a
// server lives, so a free lock means any socket file left behind is stale.
// Returns false if no server can be reached before the deadline.
static bool main_connect(PlatformSocket *out) {
  char socket_path[PLATFORM_IPC_PATH_MAX];
  char lock_path[PLATFORM_IPC_PATH_MAX];
  if (!client_paths(socket_path, lock_path)) {
    return false;
  }

  u64 deadline = platform_time_ns() + MAIN_CONNECT_DEADLINE_NS;
  u64 backoff = MAIN_RETRY_FIRST_NS;
  for (;;) {
    if (platform_ipc_connect(socket_path, out)) {
      return true;
    }

    PlatformFile lock;
    if (platform_lock_try(lock_path, &lock)) {
      // The socket listens before the fork, so clients queue in its backlog
      // while the server starts its threads
      PlatformSocket listener;
      if (!platform_ipc_listen(socket_path, &listener)) {
        platform_file_close(lock);
        return false;
      }
      u64 keep[2] = {listener.handle, lock.handle};
      PlatformDetach role = platform_detach(keep, 2);
      if (role == PLATFORM_DETACH_CHILD) {
        server_main((PlatformSocket){.handle = keep[0]}, socket_path);
      }
      // The child's copy of the lock keeps it held
      platform_ipc_close(listener);
      platform_file_close(lock);
      if (role == PLATFORM_DETACH_FAILED) {
        return false;
      }
      continue;
    }

    // Another process is starting a server, the server's backlog is full,
    // or a server is shutting down
    if (platform_time_ns() >= deadline) {
      return false;
    }
    platform_sleep_ns(backoff);
    if (backoff < MAIN_RETRY_MAX_NS) {
      backoff *= 2;
    }
  }
}

static int main_run(int argc, char **argv);

// --fastcc-time adds the whole process's time to the request's report: its
// startup, and in a client, connecting and waiting on the server
int main(int argc, char **argv) {
  u64 start = platform_time_ns();
  int status = main_run(argc, argv);
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--fastcc-time") == 0) {
      char line[96];
      int n = snprintf(line, sizeof(line), "  %-11s %9.2f ms         %s\n",
                       "process", (double)(platform_time_ns() - start) / 1e6,
                       "wall, from main to exit");
      platform_file_write(platform_std_file(PLATFORM_STDERR), line, (u64)n);
      break;
    }
  }
  return status;
}

static int main_run(int argc, char **argv) {
  Arena *arena = ArenaNew(MAIN_ARENA);
  Request req;
  bool have_cwd = main_request(&req, argc, argv, arena);

  const char *no_server = platform_env_get("FASTCC_NO_SERVER");
  bool use_server = have_cwd && (no_server == NULL || no_server[0] == 0);

  PlatformSocket conn;
  if (use_server && main_connect(&conn)) {
    i32 status;
    bool served = client_run(conn, &req, arena, &status);
    platform_ipc_close(conn);
    if (served) {
      return status;
    }
    // The server dropped the request. Anything it already printed may print
    // again below.
  }
  // In-process, this thread runs the request, and a worker per other core
  // runs its jobs alongside it
  WorkPool *pool = ArenaPush(arena, sizeof(WorkPool), 64);
  u32 cores = platform_cpu_count();
  u32 workers = cores > 1 ? cores - 1 : 0;
  if (!driver_init() || !work_pool_start(pool, workers, arena)) {
    return 2;
  }
  return driver_run(&req, work_pool_owner(pool));
}
