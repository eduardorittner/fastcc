/*
 * client.c sends a request to the compile server and waits for its exit status.
 * The request carries the client's standard input, output and error as open
 * files, so the server writes diagnostics and output straight to them and the
 * client relays nothing.
 */

// --------------------------------------
// Paths
//
// The socket and the lock that guards it are named per user and compiler
// build, so a client only ever reaches a server built from the same sources
// with the same flags. The base layer picks the directory.
//
// FASTCC_SERVER_NAME, of letters, digits, '-' and '_', is added to the name,
// so a client can reach a server of its own, started with its own
// environment: tests use it to run one with a small cache budget.

// Writes the socket and lock paths, each PLATFORM_IPC_PATH_MAX bytes
bool client_paths(char *socket_path, char *lock_path) {
  const char *own = platform_env_get("FASTCC_SERVER_NAME");
  if (own == NULL) {
    own = "";
  }
  for (const char *c = own; *c != 0; c++) {
    bool ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
              (*c >= '0' && *c <= '9') || *c == '-' || *c == '_';
    if (!ok) {
      return false;
    }
  }
  char name[PLATFORM_IPC_PATH_MAX];
  int n = snprintf(name, sizeof(name), "fastcc-%u-%s%s%s.sock",
                   platform_user_id(), FASTCC_BUILD_ID, *own ? "-" : "", own);
  if (n <= 0 || n >= (int)sizeof(name) ||
      !platform_ipc_path(socket_path, name)) {
    return false;
  }
  memcpy(name + n - 4, "lock", 4);
  return platform_ipc_path(lock_path, name);
}

// --------------------------------------
// Requests

// Sends req over conn and waits for the exit status. Returns false if the
// request cannot be sent or the server closes the connection without
// answering; the caller then compiles in-process.
bool client_run(PlatformSocket conn, Request *req, Arena *arena, i32 *status) {
  ArenaTemp temp = ArenaTempBegin(arena);

  u64 body_len = strlen(req->cwd) + 1;
  for (u32 i = 0; i < req->argc; i++) {
    body_len += strlen(req->argv[i]) + 1;
  }
  for (u32 i = 0; i < req->envc; i++) {
    body_len += strlen(req->envp[i]) + 1;
  }

  bool ok = body_len <= REQUEST_BODY_MAX;
  if (ok) {
    // Header and body go out as one message, so the request costs one send
    u64 len = sizeof(RequestHeader) + body_len;
    u8 *msg = ArenaPush(arena, len, 8);
    RequestHeader h = {.magic = REQUEST_MAGIC,
                       .body_len = (u32)body_len,
                       .argc = req->argc,
                       .envc = req->envc,
                       .umask = req->umask};
    memcpy(msg, &h, sizeof(h));
    u8 *p = msg + sizeof(h);
    u64 n = strlen(req->cwd) + 1;
    memcpy(p, req->cwd, n);
    p += n;
    for (u32 i = 0; i < req->argc; i++) {
      n = strlen(req->argv[i]) + 1;
      memcpy(p, req->argv[i], n);
      p += n;
    }
    for (u32 i = 0; i < req->envc; i++) {
      n = strlen(req->envp[i]) + 1;
      memcpy(p, req->envp[i], n);
      p += n;
    }
    PlatformFile files[REQUEST_FILES] = {req->in, req->out, req->err};
    ok = platform_ipc_send(conn, msg, len, files, REQUEST_FILES);
  }

  Response r;
  if (ok) {
    ok = platform_ipc_recv(conn, &r, sizeof(r), NULL, 0, NULL) &&
         r.magic == REQUEST_MAGIC;
  }
  if (ok) {
    *status = r.status;
  }

  ArenaTempEnd(temp);
  return ok;
}
