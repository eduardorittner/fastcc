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
// - A request stats each path it uses and compares fingerprints. Any
//   difference reads the file again.
// - A fingerprint cannot tell two writes within one timestamp step apart. An
//   entry whose file changed within CACHE_RACY_NS of being read is racy: its
//   next use reads the file again whatever the fingerprint says, and that
//   read clears the mark once the times are safely past.
// - The reader fingerprints the open file before and after reading it, and
//   reads again if they differ, so a file written meanwhile is not cached
//   half old, half new.
//
// Each request has a session, which records the paths the request has
// checked and the contents it used for each. Later uses of a path in the
// request trust that check, so a request stats a file once however often it
// uses it, and sees one version of it. Threads that want a path the request
// is checking wait for that check.
//
// A path being read is busy; other threads that want it wait for the reader,
// running queued jobs meanwhile, instead of reading it again.
//
// Memory
//
// Lexed files, each with its variant record, are copied into generations:
// up to CACHE_GENS arenas, each holding about its share of the byte budget.
// New entries go into the newest generation. When it is full a new one
// starts, and once there are more than CACHE_GENS the oldest is dropped
// whole: the entries in it that were used since the next generation started
// are copied into the newest first, and the rest are unlinked. A file larger
// than a generation's share is not kept: it is lexed on each use.
//
// A job that uses a cached file pins its generation, and a dropped
// generation's memory is released only once no job pins it, so dropping
// never waits for jobs, and jobs never see memory go away under them. A
// generation counts one reference for being live, which dropping ends, and
// one per pin; whoever ends the last one releases it. A pin is only taken on
// a variant still linked, so before the live reference ends, and the count
// never comes back from zero.
//
// Paths and contents entries are small and are kept in the shards' arenas
// for the life of the process; only lexed files are evicted.
//
// Locks are taken in one order: the generation list's, a path shard's, a
// session's, a contents shard's, then a generation's. A thread may skip any
// of them.

#define CACHE_SHARDS 64
#define CACHE_SLOTS_FIRST 64
#define CACHE_SHARD_ARENA ((u64)1 << 32)
#define CACHE_META_ARENA ((u64)1 << 30)
#define CACHE_SESSION_ARENA ((u64)1 << 30)
#define CACHE_SESSION_SHARDS 16
#define CACHE_GENS 4
#define CACHE_BUDGET ((u64)4 << 30) // FASTCC_CACHE_BUDGET, in bytes, overrides
#define CACHE_RACY_NS ((i64)2 * 1000000000) // FAT's step; HFS+ is 1 s

typedef struct CacheGen CacheGen;
typedef struct CacheContents CacheContents;

typedef struct CacheVariant {
  struct CacheVariant *next;     // in its contents entry's list
  struct CacheVariant *gen_next; // in its generation's list
  CacheContents *contents;
  CacheGen *gen;
  u64 last_used; // the newest generation's number when last used
  u32 features;  // the dialect features it was lexed under
  LexedFile lexed;
} CacheVariant;

struct CacheContents {
  Hash128 hash;
  CacheVariant *variants; // newest first
};

struct CacheGen {
  u64 number;
  Arena *arena; // its variants and their lexed files
  u64 bytes;    // guarded by the generation list's mutex
  u32 refs;     // atomic: 1 while live, plus one per pin
  PlatformMutex mutex; // guards the fields below
  CacheVariant *variants;
  bool dropping; // no more variants join it
};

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
  Arena *arena; // NULL until the shard's first entry
  CacheMap map;
} CacheShard;

typedef struct {
  CacheShard paths[CACHE_SHARDS];    // of CachePath, by path
  CacheShard contents[CACHE_SHARDS]; // of CacheContents, by content hash
  u64 budget;
  u64 share; // a generation's part of the budget

  PlatformMutex gen_mutex;        // guards the fields below
  Arena *meta;                    // generation records
  CacheGen *gens[CACHE_GENS + 1]; // oldest first
  u32 gen_count;
  u64 newest; // the newest generation's number, also read atomically
} FileCache;

// One request's check of one path
typedef struct {
  CachePath *path;
  // While a thread stats the file. The first thread that waits for it adds
  // one to done, which the stat'ing thread then ends, so a check that no one
  // waits for never touches the pool. Both guarded by the shard's mutex.
  bool pending;
  bool waited;
  // Set before pending is cleared
  bool exists; // it is a regular file that can be read
  PlatformFileInfo info;
  // The contents the request has used for the path, or NULL before its first
  // use. Guarded by the path's shard mutex.
  CacheContents *contents;
  WorkGroup done;
} CacheCheck;

typedef struct {
  PlatformMutex mutex; // guards the fields below
  Arena *arena;
  CacheCheck **set; // open addressing, NULL when empty
  u64 cap;
  u64 count;
} CacheSessionShard;

// What one request has checked: its checks, by path entry, in shards by the
// path's hash, so the request's threads seldom wait for each other
typedef struct {
  CacheSessionShard shards[CACHE_SESSION_SHARDS];
  u64 stats; // atomic: paths the request stat'ed
} CacheSession;

typedef enum {
  CACHE_HIT,     // the file is cached and unchanged
  CACHE_MISS,    // the caller has claimed the file and must read it
  CACHE_NO_FILE, // the path is not a regular file that can be read
} CacheResult;

// --------------------------------------
// Maps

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
    cache_map_init(&sh->map, sh->arena);
  }
}

// Finds path's entry, or puts the empty slot for it in *slot. Called with
// the shard's mutex held, after cache_shard_ready.
static CachePath *cache_path_find(CacheShard *sh, const char *path, u32 len,
                                  u64 hash, u64 *slot) {
  CacheMap *m = &sh->map;
  u64 i = hash & (m->cap - 1);
  for (; m->slots[i].entry != NULL; i = (i + 1) & (m->cap - 1)) {
    CachePath *e = m->slots[i].entry;
    if (m->slots[i].hash == hash && StrLen(e->path) == len &&
        memcmp(e->path, path, len) == 0) {
      return e;
    }
  }
  *slot = i;
  return NULL;
}

// The entry for path, added if new. Called with the shard's mutex held.
static CachePath *cache_path_entry(CacheShard *sh, const char *path, u32 len,
                                   u64 hash) {
  cache_shard_ready(sh);
  u64 i;
  CachePath *e = cache_path_find(sh, path, len, hash, &i);
  if (e != NULL) {
    return e;
  }
  e = ArenaPush(sh->arena, sizeof(CachePath), 8);
  memset(e, 0, sizeof(*e));
  u8 *name = ArenaPush(sh->arena, 4 + (u64)len, 4);
  memcpy(name, &len, 4);
  memcpy(name + 4, path, len);
  e->path = name + 4;
  e->path_hash = hash;
  cache_map_add(&sh->map, sh->arena, i, hash, e);
  return e;
}

// The contents entry for hash, added if new. Called with the shard's mutex
// held.
static CacheContents *cache_contents_entry(CacheShard *sh, Hash128 hash) {
  cache_shard_ready(sh);
  CacheMap *m = &sh->map;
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

static CacheShard *cache_contents_shard(FileCache *c, const CacheContents *e) {
  return &c->contents[e->hash.lo % CACHE_SHARDS];
}

// --------------------------------------
// Generations

static void cache_pin(CacheGen *g) { ATOMIC_FETCH_ADD(&g->refs, 1); }

// Ends a pin from cache_lookup or cache_store, or a generation's live
// reference. NULL is no pin.
void cache_unpin(CacheGen *g) {
  if (g != NULL && ATOMIC_FETCH_ADD(&g->refs, (u32)-1) == 1) {
    ArenaRelease(g->arena);
  }
}

// The first variant in a list that serves features, or NULL
static CacheVariant *cache_serving(CacheVariant *v, u32 features) {
  while (v != NULL && ((v->features ^ features) & v->lexed.uses) != 0) {
    v = v->next;
  }
  return v;
}

// A variant of contents that serves features, pinned and marked used, or
// NULL
static CacheVariant *cache_variant(FileCache *c, CacheContents *contents,
                                   u32 features) {
  CacheShard *sh = cache_contents_shard(c, contents);
  platform_mutex_lock(&sh->mutex);
  CacheVariant *v = cache_serving(contents->variants, features);
  if (v != NULL) {
    // A linked variant's generation is not dropped yet
    cache_pin(v->gen);
    v->last_used = ATOMIC_LOAD_RELAXED(&c->newest);
  }
  platform_mutex_unlock(&sh->mutex);
  return v;
}

// Copies a lexed file into generation g and returns the copy, linked
// nowhere yet. Called with the generation list's mutex held.
static CacheVariant *cache_copy_variant(CacheGen *g, const LexedFile *lexed,
                                        CacheContents *contents,
                                        u32 features, u64 last_used) {
  u64 size = sizeof(CacheVariant) + lex_copy_bytes(lexed);
  CacheVariant *v = ArenaPush(g->arena, size, 64);
  g->bytes += size;
  memset(v, 0, sizeof(*v));
  v->contents = contents;
  v->gen = g;
  v->features = features;
  v->last_used = last_used;
  lex_copy(lexed, (u8 *)(v + 1), &v->lexed);
  return v;
}

// Replaces old with new in old's contents list, or unlinks old if new is
// NULL, and adds new to its generation's list
static void cache_relink(FileCache *c, CacheVariant *old, CacheVariant *new) {
  CacheShard *sh = cache_contents_shard(c, old->contents);
  platform_mutex_lock(&sh->mutex);
  CacheVariant **at = &old->contents->variants;
  while (*at != NULL && *at != old) {
    at = &(*at)->next;
  }
  if (*at == old) {
    if (new != NULL) {
      new->next = old->next;
      *at = new;
      platform_mutex_lock(&new->gen->mutex);
      new->gen_next = new->gen->variants;
      new->gen->variants = new;
      platform_mutex_unlock(&new->gen->mutex);
    } else {
      *at = old->next;
    }
  }
  platform_mutex_unlock(&sh->mutex);
}

// Drops the oldest generation, first copying the entries used since the
// next one started into into, the newest. Called with the generation list's
// mutex held.
static void cache_drop_oldest(FileCache *c, CacheGen *into) {
  CacheGen *g = c->gens[0];
  c->gen_count--;
  memmove(c->gens, c->gens + 1, c->gen_count * sizeof(CacheGen *));
  platform_mutex_lock(&g->mutex);
  g->dropping = true; // stores still copying into g will not link
  CacheVariant *list = g->variants;
  platform_mutex_unlock(&g->mutex);
  for (CacheVariant *v = list; v != NULL; v = v->gen_next) {
    CacheShard *sh = cache_contents_shard(c, v->contents);
    platform_mutex_lock(&sh->mutex);
    u64 last_used = v->last_used;
    platform_mutex_unlock(&sh->mutex);
    CacheVariant *copy = NULL;
    if (last_used > g->number) {
      // g's memory stays at least until it is released below
      copy = cache_copy_variant(into, &v->lexed, v->contents, v->features,
                                last_used);
    }
    cache_relink(c, v, copy);
  }
  cache_unpin(g); // its live reference
}

// Starts a new newest generation, dropping the oldest past CACHE_GENS.
// Called with the generation list's mutex held.
static CacheGen *cache_gen_new(FileCache *c) {
  CacheGen *g = ArenaPush(c->meta, sizeof(CacheGen), 64);
  memset(g, 0, sizeof(*g));
  g->refs = 1;
  platform_mutex_init(&g->mutex);
  // Entries copied forward can take a generation past its share, up to the
  // whole budget
  g->arena = ArenaNew(c->budget + c->share + ((u64)64 << 20));
  g->number = ATOMIC_LOAD_RELAXED(&c->newest) + 1;
  ATOMIC_STORE_RELEASE(&c->newest, g->number);
  c->gens[c->gen_count++] = g;
  if (c->gen_count > CACHE_GENS) {
    cache_drop_oldest(c, g);
  }
  return g;
}

// Bytes of lexed files held in generations not yet dropped
u64 cache_bytes(FileCache *c) {
  platform_mutex_lock(&c->gen_mutex);
  u64 n = 0;
  for (u32 i = 0; i < c->gen_count; i++) {
    n += c->gens[i]->bytes;
  }
  platform_mutex_unlock(&c->gen_mutex);
  return n;
}

// --------------------------------------
// Sessions

void cache_session_begin(CacheSession *s) {
  memset(s, 0, sizeof(*s));
  for (u32 i = 0; i < CACHE_SESSION_SHARDS; i++) {
    platform_mutex_init(&s->shards[i].mutex);
  }
}

void cache_session_end(CacheSession *s) {
  for (u32 i = 0; i < CACHE_SESSION_SHARDS; i++) {
    if (s->shards[i].arena != NULL) {
      ArenaRelease(s->shards[i].arena);
    }
  }
}

static CacheSessionShard *cache_session_shard(CacheSession *s,
                                              const CachePath *e) {
  return &s->shards[(e->path_hash >> 32) % CACHE_SESSION_SHARDS];
}

// The slot that holds e's check, or the empty one where it would go. Called
// with the shard's mutex held, after its set is made.
static u64 cache_session_slot(const CacheSessionShard *sh,
                              const CachePath *e) {
  for (u64 i = e->path_hash;; i++) {
    CacheCheck *k = sh->set[i & (sh->cap - 1)];
    if (k == NULL || k->path == e) {
      return i & (sh->cap - 1);
    }
  }
}

// The request's check of e, made if it is the first. The thread that makes
// it stats the file; the others wait for that.
static CacheCheck *cache_check(CacheSession *s, WorkCtx *ctx, CachePath *e,
                               const char *path) {
  CacheSessionShard *sh = cache_session_shard(s, e);
  platform_mutex_lock(&sh->mutex);
  if (sh->arena == NULL) {
    sh->arena = ArenaNew(CACHE_SESSION_ARENA);
    sh->cap = 16;
    sh->set = ArenaPush(sh->arena, sh->cap * sizeof(CacheCheck *), 8);
    memset(sh->set, 0, sh->cap * sizeof(CacheCheck *));
  }
  u64 i = cache_session_slot(sh, e);
  CacheCheck *k = sh->set[i];
  if (k != NULL) {
    bool wait = k->pending;
    if (wait && !k->waited) {
      k->waited = true;
      work_group_add(ctx->pool, &k->done, 1);
    }
    platform_mutex_unlock(&sh->mutex);
    if (wait) {
      work_wait(ctx, &k->done);
    }
    return k;
  }
  k = ArenaPush(sh->arena, sizeof(CacheCheck), 8);
  memset(k, 0, sizeof(*k));
  k->path = e;
  k->pending = true;
  sh->set[i] = k;
  if (++sh->count * 2 > sh->cap) {
    CacheCheck **old = sh->set;
    u64 old_cap = sh->cap;
    sh->cap *= 2;
    sh->set = ArenaPush(sh->arena, sh->cap * sizeof(CacheCheck *), 8);
    memset(sh->set, 0, sh->cap * sizeof(CacheCheck *));
    for (u64 j = 0; j < old_cap; j++) {
      if (old[j] != NULL) {
        sh->set[cache_session_slot(sh, old[j]->path)] = old[j];
      }
    }
  }
  platform_mutex_unlock(&sh->mutex);
  ATOMIC_FETCH_ADD(&s->stats, 1);

  k->exists = platform_path_info(path, &k->info);
  platform_mutex_lock(&sh->mutex);
  k->pending = false;
  bool waited = k->waited;
  platform_mutex_unlock(&sh->mutex);
  if (waited) {
    work_group_done(ctx->pool, &k->done);
  }
  return k;
}

// --------------------------------------
// Lookups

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
  memset(c, 0, sizeof(*c));
  for (u32 i = 0; i < CACHE_SHARDS; i++) {
    platform_mutex_init(&c->paths[i].mutex);
    platform_mutex_init(&c->contents[i].mutex);
  }
  c->budget = cache_env_u64("FASTCC_CACHE_BUDGET", CACHE_BUDGET);
  c->share = c->budget / CACHE_GENS;
  platform_mutex_init(&c->gen_mutex);
  c->meta = ArenaNew(CACHE_META_ARENA);
}

// Looks up the absolute path for a dialect with features, for the request
// whose session is s. On a hit, *out is the lexed file and *pin keeps it
// valid until cache_unpin(*pin). On a miss, the caller owns *claim: it reads
// and lexes the file, then gives the result to cache_store, or calls
// cache_abandon if it cannot. Unless the path is not a file, *info is its
// fingerprint, as the request's check of it found.
//
// The request stats the path once. Its later uses get the contents its first
// use got, though another request has read a newer version since, unless
// that variant was evicted meanwhile.
CacheResult cache_lookup(FileCache *c, CacheSession *s, WorkCtx *ctx,
                         const char *path, u32 features, const LexedFile **out,
                         CacheGen **pin, CachePath **claim,
                         PlatformFileInfo *info) {
  u32 len = (u32)strlen(path); // the path is a boundary string
  u64 hash = hash_bytes(path, len).lo;
  CacheShard *sh = &c->paths[hash % CACHE_SHARDS];
  platform_mutex_lock(&sh->mutex);
  CachePath *e = cache_path_entry(sh, path, len, hash);
  platform_mutex_unlock(&sh->mutex);

  CacheCheck *k = cache_check(s, ctx, e, path);
  if (!k->exists) {
    return CACHE_NO_FILE;
  }
  *info = k->info;

  platform_mutex_lock(&sh->mutex);
  while (e->busy) {
    platform_mutex_unlock(&sh->mutex);
    work_wait(ctx, &e->done);
    platform_mutex_lock(&sh->mutex);
  }
  CacheContents *contents = k->contents;
  if (contents == NULL && e->contents != NULL && !e->racy &&
      platform_file_info_equal(&e->info, &k->info)) {
    contents = e->contents;
  }
  if (contents != NULL) {
    CacheVariant *v = cache_variant(c, contents, features);
    if (v != NULL) {
      k->contents = contents;
      platform_mutex_unlock(&sh->mutex);
      *out = &v->lexed;
      *pin = v->gen;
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
  CacheShard *sh = &c->paths[e->path_hash % CACHE_SHARDS];
  platform_mutex_lock(&sh->mutex);
  e->busy = false;
  platform_mutex_unlock(&sh->mutex);
  work_group_done(ctx->pool, &e->done);
}

// Gives up a claim without recording anything
void cache_abandon(FileCache *c, WorkCtx *ctx, CachePath *e) {
  cache_release(c, ctx, e);
}

// Copies lexed into the newest generation and links it into contents,
// unless another thread linked a variant that serves features meanwhile.
// Returns the variant to use, pinned.
static CacheVariant *cache_keep(FileCache *c, CacheContents *contents,
                                u32 features, const LexedFile *lexed,
                                u64 size) {
  platform_mutex_lock(&c->gen_mutex);
  CacheGen *g = c->gen_count > 0 ? c->gens[c->gen_count - 1] : NULL;
  if (g == NULL || (g->bytes > 0 && g->bytes + size > c->share)) {
    g = cache_gen_new(c);
  }
  CacheVariant *copy =
      cache_copy_variant(g, lexed, contents, features, g->number);
  cache_pin(g);
  platform_mutex_unlock(&c->gen_mutex);

  CacheShard *sh = cache_contents_shard(c, contents);
  platform_mutex_lock(&sh->mutex);
  CacheVariant *v = cache_serving(contents->variants, features);
  if (v != NULL) {
    cache_pin(v->gen);
  } else {
    // A generation being dropped takes no new variants; the copy is still
    // pinned for this caller
    platform_mutex_lock(&g->mutex);
    if (!g->dropping) {
      copy->next = contents->variants;
      contents->variants = copy;
      copy->gen_next = g->variants;
      g->variants = copy;
    }
    platform_mutex_unlock(&g->mutex);
  }
  platform_mutex_unlock(&sh->mutex);
  if (v != NULL) {
    cache_unpin(g);
    return v;
  }
  return copy;
}

// Records what the claimant read: the file's fingerprint when it was opened,
// the wall time it started reading, the hash of its bytes, and the file as
// lexed under features. Returns the lexed file to use: a cached copy, kept
// valid until cache_unpin(*pin), or lexed itself, with *pin NULL, when the
// file is too large to keep.
const LexedFile *cache_store(FileCache *c, CacheSession *s, WorkCtx *ctx,
                             CachePath *e, const PlatformFileInfo *info,
                             i64 read_at, Hash128 hash, u32 features,
                             const LexedFile *lexed, CacheGen **pin) {
  CacheShard *csh = &c->contents[hash.lo % CACHE_SHARDS];
  platform_mutex_lock(&csh->mutex);
  CacheContents *contents = cache_contents_entry(csh, hash);
  platform_mutex_unlock(&csh->mutex);

  // The same bytes may be cached already, under another path or from
  // before a change of times only
  CacheVariant *v = cache_variant(c, contents, features);
  u64 size = sizeof(CacheVariant) + lex_copy_bytes(lexed);
  if (v == NULL && size <= c->share) {
    v = cache_keep(c, contents, features, lexed, size);
  }

  CacheShard *psh = &c->paths[e->path_hash % CACHE_SHARDS];
  platform_mutex_lock(&psh->mutex);
  e->info = *info;
  e->contents = contents;
  i64 latest = info->modified_ns > info->changed_ns ? info->modified_ns
                                                    : info->changed_ns;
  e->racy = latest > read_at - CACHE_RACY_NS;
  CacheSessionShard *ssh = cache_session_shard(s, e);
  platform_mutex_lock(&ssh->mutex);
  CacheCheck *k = ssh->set[cache_session_slot(ssh, e)];
  platform_mutex_unlock(&ssh->mutex);
  k->contents = contents; // cache_lookup made it
  platform_mutex_unlock(&psh->mutex);
  cache_release(c, ctx, e);
  if (v == NULL) {
    *pin = NULL;
    return lexed;
  }
  *pin = v->gen;
  return &v->lexed;
}
