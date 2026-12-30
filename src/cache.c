// File cache
//
// Keeps each file's lexed tokens for as long as the process lives, so a file
// that several jobs or requests use is read and lexed once. With the compile
// server that spans every request of a build; without it, one invocation.
//
// Two tables, each split into CACHE_SHARDS shards with a mutex apiece:
// - paths: an absolute path to what the file held when last read: its
//   fingerprint (device, inode, size, modification and change times) and its
//   contents entry.
// - contents: a 128-bit hash of a file's bytes to its lexed variants. Files
//   with equal bytes share them, whatever their paths, and so does a file
//   whose fingerprint changed while its bytes did not.
//
// A variant is the file lexed under some dialect's features. It serves every
// dialect whose features agree with those on each bit of the file's uses
// mask, the constructs whose lexing the dialect decides (see lex.c), so most
// files have one variant for all dialects.
//
// Entries are correct or absent, never stale:
// - Every lookup stats the path and compares fingerprints. Any difference
//   reads the file again.
// - A fingerprint cannot tell two writes within one timestamp step apart. An
//   entry whose file changed within CACHE_RACY_NS of being read is racy: its
//   next use reads the file again whatever the fingerprint says, and that
//   read clears the mark once the times are safely past.
// - The reader fingerprints the open file before and after reading it, and
//   reads again if they differ, so a file written meanwhile is not cached
//   half old, half new.
//
// A path being read is busy; other threads that want it wait for the reader,
// running queued jobs meanwhile, instead of reading it again.
//
// Lexed files live in arenas the cache gives each thread, and the cache's
// own entries in its shards' arenas. Nothing is freed. Lexed files stop being
// kept once they hold the byte budget; past it, a file is lexed on each use.
// TODO: evict old entries by generation, as VISION.md describes, instead of
// stopping at the budget.

#define CACHE_SHARDS 64
#define CACHE_SLOTS_FIRST 64
#define CACHE_SHARD_ARENA ((u64)1 << 32)
#define CACHE_THREAD_ARENA ((u64)1 << 38)
#define CACHE_BUDGET ((u64)4 << 30) // FASTCC_CACHE_BUDGET, in MiB, overrides
#define CACHE_RACY_NS ((i64)2 * 1000000000) // FAT's step; HFS+ is 1 s
#define CACHE_LOCAL 1 // the cache's slot in WorkCtx.local

typedef struct CacheVariant {
  struct CacheVariant *next; // set before the variant is published
  u32 features;              // the dialect features it was lexed under
  LexedFile lexed;
} CacheVariant;

typedef struct {
  Hash128 hash;
  CacheVariant *variants; // newest first, read without the lock
} CacheContents;

typedef struct {
  const u8 *path; // internal string
  u64 path_hash;
  PlatformFileInfo info;   // when the contents were last read
  CacheContents *contents; // NULL until the file has been read once
  bool racy;
  bool busy;      // a thread is reading the file
  WorkGroup done; // what waiters wait on while busy
} CachePath;

typedef struct {
  u64 hash;
  void *entry; // NULL when empty
} CacheSlot;

typedef struct {
  CacheSlot *slots;
  u64 cap;
  u64 count;
} CacheMap;

typedef struct {
  PlatformMutex mutex;
  Arena *arena;      // NULL until the shard's first entry
  CacheMap paths;    // of CachePath, by path
  CacheMap contents; // of CacheContents, by content hash
} CacheShard;

typedef struct {
  CacheShard shards[CACHE_SHARDS];
  u64 budget;
  u64 used; // bytes of kept lexed files, atomically
} FileCache;

typedef enum {
  CACHE_HIT,     // the file is cached and unchanged
  CACHE_MISS,    // the caller has claimed the file and must read it
  CACHE_NO_FILE, // the path is not a regular file that can be read
} CacheResult;

static void cache_map_init(CacheMap *m, Arena *arena) {
  m->cap = CACHE_SLOTS_FIRST;
  m->count = 0;
  m->slots = ArenaPush(arena, m->cap * sizeof(CacheSlot), 64);
  memset(m->slots, 0, m->cap * sizeof(CacheSlot));
}

// Adds entry at empty slot i, growing the map past half full
static void cache_map_add(CacheMap *m, Arena *arena, u64 i, u64 hash,
                          void *entry) {
  m->slots[i] = (CacheSlot){.hash = hash, .entry = entry};
  if (++m->count * 2 <= m->cap) {
    return;
  }
  u64 cap = m->cap * 2;
  CacheSlot *slots = ArenaPush(arena, cap * sizeof(CacheSlot), 64);
  memset(slots, 0, cap * sizeof(CacheSlot));
  for (u64 j = 0; j < m->cap; j++) {
    if (m->slots[j].entry != NULL) {
      u64 k = m->slots[j].hash & (cap - 1);
      while (slots[k].entry != NULL) {
        k = (k + 1) & (cap - 1);
      }
      slots[k] = m->slots[j];
    }
  }
  m->slots = slots;
  m->cap = cap;
}

// Sets a shard up on first use, so a short run pays only for the shards it
// touches. Called with the shard's mutex held.
static void cache_shard_ready(CacheShard *sh) {
  if (sh->arena == NULL) {
    sh->arena = ArenaNew(CACHE_SHARD_ARENA);
    cache_map_init(&sh->paths, sh->arena);
    cache_map_init(&sh->contents, sh->arena);
  }
}

// The entry for path, added if new. Called with the shard's mutex held.
static CachePath *cache_path_entry(CacheShard *sh, const char *path, u32 len,
                                   u64 hash) {
  cache_shard_ready(sh);
  CacheMap *m = &sh->paths;
  u64 i = hash & (m->cap - 1);
  for (; m->slots[i].entry != NULL; i = (i + 1) & (m->cap - 1)) {
    CachePath *e = m->slots[i].entry;
    if (m->slots[i].hash == hash && StrLen(e->path) == len &&
        memcmp(e->path, path, len) == 0) {
      return e;
    }
  }
  CachePath *e = ArenaPush(sh->arena, sizeof(CachePath), 8);
  memset(e, 0, sizeof(*e));
  u8 *name = ArenaPush(sh->arena, 4 + (u64)len, 4);
  memcpy(name, &len, 4);
  memcpy(name + 4, path, len);
  e->path = name + 4;
  e->path_hash = hash;
  cache_map_add(m, sh->arena, i, hash, e);
  return e;
}

// The contents entry for hash, added if new. Called with the shard's mutex
// held.
static CacheContents *cache_contents_entry(CacheShard *sh, Hash128 hash) {
  cache_shard_ready(sh);
  CacheMap *m = &sh->contents;
  u64 i = hash.hi & (m->cap - 1);
  for (; m->slots[i].entry != NULL; i = (i + 1) & (m->cap - 1)) {
    CacheContents *c = m->slots[i].entry;
    if (hash_equal(c->hash, hash)) {
      return c;
    }
  }
  CacheContents *c = ArenaPush(sh->arena, sizeof(CacheContents), 8);
  memset(c, 0, sizeof(*c));
  c->hash = hash;
  cache_map_add(m, sh->arena, i, hash.hi, c);
  return c;
}

// A variant that serves a dialect with features, or NULL. Safe without the
// lock: variants are published whole and never change.
static CacheVariant *cache_variant(const CacheContents *c, u32 features) {
  for (CacheVariant *v = ATOMIC_LOAD_ACQUIRE(&c->variants); v != NULL;
       v = v->next) {
    if (((v->features ^ features) & v->lexed.uses) == 0) {
      return v;
    }
  }
  return NULL;
}

// Parses a decimal environment value, or returns fallback
static u64 cache_env_u64(const char *name, u64 fallback) {
  const char *s = platform_env_get(name);
  if (s == NULL || *s == 0) {
    return fallback;
  }
  u64 n = 0;
  for (; *s >= '0' && *s <= '9'; s++) {
    n = n * 10 + (u64)(*s - '0');
  }
  return *s == 0 ? n : fallback;
}

void cache_init(FileCache *c) {
  for (u32 i = 0; i < CACHE_SHARDS; i++) {
    CacheShard *sh = &c->shards[i];
    platform_mutex_init(&sh->mutex);
    sh->arena = NULL;
  }
  c->budget = cache_env_u64("FASTCC_CACHE_BUDGET", CACHE_BUDGET >> 20) << 20;
  c->used = 0;
}

// The calling thread's arena for lexed files the cache may keep. Whatever
// the cache does not keep, the caller pops.
Arena *cache_arena(WorkCtx *ctx) {
  Arena *a = ctx->local[CACHE_LOCAL];
  if (a == NULL) {
    a = ArenaNew(CACHE_THREAD_ARENA);
    ctx->local[CACHE_LOCAL] = a;
  }
  return a;
}

// Whether a lexed file of bytes would still be kept. UINT64_MAX never is.
static bool cache_has_room(FileCache *c, u64 bytes) {
  u64 used = ATOMIC_LOAD_RELAXED(&c->used);
  return used <= c->budget && bytes <= c->budget - used;
}

// Looks up the absolute path for a dialect with features. On a hit, *out is
// the lexed file, valid for as long as the cache. On a miss, the caller owns
// *claim: it reads and lexes the file, then gives the result to cache_store,
// or calls cache_abandon if it cannot.
CacheResult cache_lookup(FileCache *c, WorkCtx *ctx, const char *path,
                         u32 features, const LexedFile **out,
                         CachePath **claim) {
  PlatformFileInfo now;
  if (!platform_path_info(path, &now)) {
    return CACHE_NO_FILE;
  }
  u32 len = (u32)strlen(path); // the path is a boundary string
  u64 hash = hash_bytes(path, len).lo;
  CacheShard *sh = &c->shards[hash % CACHE_SHARDS];
  platform_mutex_lock(&sh->mutex);
  CachePath *e = cache_path_entry(sh, path, len, hash);
  while (e->busy) {
    platform_mutex_unlock(&sh->mutex);
    work_wait(ctx, &e->done);
    platform_mutex_lock(&sh->mutex);
  }
  if (e->contents != NULL && !e->racy &&
      platform_file_info_equal(&e->info, &now)) {
    CacheVariant *v = cache_variant(e->contents, features);
    if (v != NULL) {
      platform_mutex_unlock(&sh->mutex);
      *out = &v->lexed;
      return CACHE_HIT;
    }
  }
  e->busy = true;
  work_group_add(ctx->pool, &e->done, 1);
  platform_mutex_unlock(&sh->mutex);
  *claim = e;
  return CACHE_MISS;
}

// Ends a claim, waking the threads that wait for it
static void cache_release(FileCache *c, WorkCtx *ctx, CachePath *e) {
  CacheShard *sh = &c->shards[e->path_hash % CACHE_SHARDS];
  platform_mutex_lock(&sh->mutex);
  e->busy = false;
  platform_mutex_unlock(&sh->mutex);
  work_group_done(ctx->pool, &e->done);
}

// Gives up a claim without recording anything
void cache_abandon(FileCache *c, WorkCtx *ctx, CachePath *e) {
  cache_release(c, ctx, e);
}

// Records what the claimant read: the file's fingerprint when it was opened,
// the wall time it started reading, the hash of its bytes, and the file lexed
// under features, which took bytes of the thread's cache arena, or
// UINT64_MAX if it is elsewhere and must not be kept. Returns the
// lexed file to use: one already cached that serves features, or lexed.
// *kept says whether the cache keeps lexed; if not, the caller pops it from
// the cache arena once done with it.
const LexedFile *cache_store(FileCache *c, WorkCtx *ctx, CachePath *e,
                             const PlatformFileInfo *info, i64 read_at,
                             Hash128 hash, u32 features,
                             const LexedFile *lexed, u64 bytes, bool *kept) {
  CacheShard *csh = &c->shards[hash.lo % CACHE_SHARDS];
  platform_mutex_lock(&csh->mutex);
  CacheContents *contents = cache_contents_entry(csh, hash);
  CacheVariant *v = cache_variant(contents, features);
  const LexedFile *use = lexed;
  *kept = false;
  if (v != NULL) {
    use = &v->lexed;
  } else if (cache_has_room(c, bytes)) {
    v = ArenaPush(csh->arena, sizeof(CacheVariant), 8);
    v->next = contents->variants;
    v->features = features;
    v->lexed = *lexed;
    ATOMIC_STORE_RELEASE(&contents->variants, v);
    ATOMIC_FETCH_ADD(&c->used, bytes);
    use = &v->lexed;
    *kept = true;
  }
  platform_mutex_unlock(&csh->mutex);

  CacheShard *psh = &c->shards[e->path_hash % CACHE_SHARDS];
  platform_mutex_lock(&psh->mutex);
  e->info = *info;
  e->contents = contents;
  i64 latest = info->modified_ns > info->changed_ns ? info->modified_ns
                                                    : info->changed_ns;
  e->racy = latest > read_at - CACHE_RACY_NS;
  platform_mutex_unlock(&psh->mutex);
  cache_release(c, ctx, e);
  return use;
}
