/*
 * macho.c writes the output object as a Mach-O relocatable file for arm64.
 *
 * The file is a header, one unnamed segment holding every section that is
 * not empty, a build version, the symbol table and its dynamic part, then
 * the section contents, their relocations, the symbols and their names.
 * Sections are laid out one after another in the segment's address space
 * from 0, so a symbol's value is its section's address plus its offset.
 *
 * Symbols go in the order the dynamic symbol table needs: local ones, then
 * the defined external ones, then the undefined ones that are used.
 *
 * Each function also gets a compact unwind entry saying it keeps a frame
 * record at x29, so unwinders can step through it.
 */

#define MH_MAGIC_64 0xFEEDFACFu

enum {
  CPU_TYPE_ARM64 = 0x0100000Cu,
  MH_OBJECT = 1,
  MH_SUBSECTIONS_VIA_SYMBOLS = 0x2000, // each symbol starts its own piece
  LC_SEGMENT_64 = 0x19,
  LC_SYMTAB = 0x2,
  LC_DYSYMTAB = 0xB,
  LC_BUILD_VERSION = 0x32,
  N_EXT = 0x01,
  N_SECT = 0x0E,
  N_PEXT = 0x10,
  N_WEAK_REF = 0x40,
  N_WEAK_DEF = 0x80,
  S_ZEROFILL = 0x1,
  S_THREAD_LOCAL_REGULAR = 0x11,
  S_THREAD_LOCAL_ZEROFILL = 0x12,
  S_THREAD_LOCAL_VARIABLES = 0x13,
  S_ATTR_PURE_INSTRUCTIONS = (int)0x80000000u,
  S_ATTR_SOME_INSTRUCTIONS = 0x400,
  S_ATTR_DEBUG = 0x02000000,
  R_UNSIGNED = 0,
  R_BRANCH26 = 2,
  R_PAGE21 = 3,
  R_PAGEOFF12 = 4,
  R_GOT_PAGE21 = 5,
  R_GOT_PAGEOFF12 = 6,
  R_TLVP_PAGE21 = 8,
  R_TLVP_PAGEOFF12 = 9,
  R_ADDEND = 10,
};

typedef struct {
  const char *sect, *seg;
  u32 flags;
} MachoSectInfo;

static const MachoSectInfo MACHO_SECTS[SEC_COUNT] = {
    [SEC_TEXT] = {"__text", "__TEXT", (u32)S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS},
    [SEC_CONST] = {"__const", "__TEXT", 0},
    [SEC_CSTRING] = {"__cstring", "__TEXT", 0x2},
    [SEC_DATA] = {"__data", "__DATA", 0},
    [SEC_DCONST] = {"__const", "__DATA", 0},
    [SEC_TVARS] = {"__thread_vars", "__DATA", S_THREAD_LOCAL_VARIABLES},
    [SEC_TDATA] = {"__thread_data", "__DATA", S_THREAD_LOCAL_REGULAR},
    [SEC_BSS] = {"__bss", "__DATA", S_ZEROFILL},
    [SEC_TBSS] = {"__thread_bss", "__DATA", S_THREAD_LOCAL_ZEROFILL},
};

static void macho_u32(Buf *b, u32 v) {
  BufAppend(b, &v, 4);
}

static void macho_u64(Buf *b, u64 v) {
  BufAppend(b, &v, 8);
}

static void macho_name16(Buf *b, const char *s) {
  char n[16] = {0};
  for (u32 i = 0; i < 16 && s[i]; i++) {
    n[i] = s[i];
  }
  BufAppend(b, n, 16);
}

static u32 macho_log2(u32 v) {
  u32 l = 0;
  while ((1u << l) < v) {
    l++;
  }
  return l;
}

static void macho_reloc(Buf *b, i32 addr, u32 sym, bool pcrel, u32 len, bool ext, u32 type) {
  macho_u32(b, (u32)addr);
  macho_u32(b, (sym & 0xFFFFFF) | ((u32)pcrel << 24) | (len << 25) | ((u32)ext << 27) | (type << 28));
}

// Writes o as a Mach-O object into out
static void macho_write(Obj *o, Buf *out) {
  enum { UNWIND = SEC_COUNT }; // the compact unwind section's index
  u32 nunwind = (u32)(o->unwind.len / sizeof(ObjUnwind));
  // Which sections go in the file, and their ordinals from 1
  u32 ord[SEC_COUNT + 1] = {0};
  u32 order[SEC_COUNT + 1];
  u32 nsect = 0;
  for (u32 s = 0; s < SEC_COUNT; s++) {
    u64 size = obj_size(o, s);
    if (size > 0) {
      order[nsect++] = s;
      ord[s] = nsect;
    }
  }
  if (nunwind > 0) {
    order[nsect++] = UNWIND;
    ord[UNWIND] = nsect;
  }
  // Addresses
  u64 addr[SEC_COUNT + 1] = {0};
  u64 size[SEC_COUNT + 1] = {0};
  u32 align[SEC_COUNT + 1] = {0};
  u64 at = 0;
  for (u32 k = 0; k < nsect; k++) {
    u32 s = order[k];
    align[s] = s == UNWIND ? 8 : o->align[s];
    size[s] = s == UNWIND ? (u64)nunwind * 32 : obj_size(o, s);
    at = (at + align[s] - 1) & ~(u64)(align[s] - 1);
    addr[s] = at;
    at += size[s];
  }
  u64 vmsize = at;

  // Symbols: locals, defined externals, used undefined ones
  u32 nsyms_all = obj_sym_count(o);
  Buf tmp;
  BufInit(&tmp, (u64)1 << 34);
  u32 *index = (u32 *)BufExtend(&tmp, (u64)(nsyms_all + 1) * 4); // symbol → file symbol + 1
  memset(index, 0, (u64)(nsyms_all + 1) * 4);
  u32 *list = (u32 *)BufExtend(&tmp, (u64)(nsyms_all + 1) * 4);
  u32 nlocal = 0, nextdef = 0, nundef = 0, n = 0;
  for (u32 pass = 0; pass < 3; pass++) {
    for (u32 s = 1; s < nsyms_all; s++) {
      const ObjSym *x = obj_sym(o, s);
      bool def = (x->flags & SYM_DEFINED) != 0;
      bool ext = (x->flags & SYM_EXTERN) != 0;
      u32 kind = def ? (ext ? 1 : 0) : 2;
      if (kind != pass) {
        continue;
      }
      if (!def && !(x->flags & SYM_USED)) {
        continue;
      }
      if (!def && !ext) {
        continue; // a static that was never defined: an error caught earlier
      }
      if (def && !ext && !(x->flags & SYM_USED) && !(x->flags & SYM_FUNC)) {
        // unused local data still gets a symbol, for debugging
      }
      index[s] = ++n;
      list[n - 1] = s;
      if (pass == 0) {
        nlocal++;
      } else if (pass == 1) {
        nextdef++;
      } else {
        nundef++;
      }
    }
  }

  // Relocation counts
  u32 nreloc[SEC_COUNT + 1] = {0};
  for (u32 s = 0; s < SEC_COUNT; s++) {
    const ObjReloc *r = (const ObjReloc *)(void *)o->relocs[s].data;
    u32 cnt = (u32)(o->relocs[s].len / sizeof(ObjReloc));
    for (u32 k = 0; k < cnt; k++) {
      bool addend = r[k].addend != 0 && r[k].kind != RL_ABS64;
      nreloc[s] += 1 + addend;
    }
  }
  nreloc[UNWIND] = nunwind;

  // Header and load commands
  u32 seg_size = 72 + 80 * nsect;
  u32 cmds_size = seg_size + 24 + 24 + 80;
  u32 data_start = 32 + cmds_size;
  u64 off = data_start;
  u64 file_off[SEC_COUNT + 1] = {0};
  for (u32 k = 0; k < nsect; k++) {
    u32 s = order[k];
    if (s != UNWIND && obj_zerofill(s)) {
      continue;
    }
    off = (off + align[s] - 1) & ~(u64)(align[s] - 1);
    file_off[s] = off;
    off += size[s];
  }
  u64 seg_file_end = off;
  off = (off + 7) & ~(u64)7;
  u64 reloc_off[SEC_COUNT + 1] = {0};
  for (u32 k = 0; k < nsect; k++) {
    u32 s = order[k];
    reloc_off[s] = off;
    off += (u64)nreloc[s] * 8;
  }
  u64 sym_off = off;
  off += (u64)n * 16;
  u64 str_off = off;

  // String table
  Buf strs;
  BufInit(&strs, (u64)1 << 32);
  BufAppend(&strs, " ", 1);
  BufAppend(&strs, "", 1);
  u32 *strx = (u32 *)BufExtend(&tmp, (u64)(n + 1) * 4);
  for (u32 i = 0; i < n; i++) {
    strx[i] = (u32)strs.len;
    BufAppend(&strs, obj_sym_name(o, list[i]), obj_sym_name_len(o, list[i]) + 1);
  }
  while (strs.len & 7) {
    BufAppend(&strs, "", 1);
  }

  macho_u32(out, MH_MAGIC_64);
  macho_u32(out, CPU_TYPE_ARM64);
  macho_u32(out, 0);
  macho_u32(out, MH_OBJECT);
  macho_u32(out, 4);
  macho_u32(out, cmds_size);
  macho_u32(out, MH_SUBSECTIONS_VIA_SYMBOLS);
  macho_u32(out, 0);

  macho_u32(out, LC_SEGMENT_64);
  macho_u32(out, seg_size);
  macho_name16(out, "");
  macho_u64(out, 0);
  macho_u64(out, vmsize);
  macho_u64(out, data_start);
  macho_u64(out, seg_file_end - data_start);
  macho_u32(out, 7);
  macho_u32(out, 7);
  macho_u32(out, nsect);
  macho_u32(out, 0);
  for (u32 k = 0; k < nsect; k++) {
    u32 s = order[k];
    if (s == UNWIND) {
      macho_name16(out, "__compact_unwind");
      macho_name16(out, "__LD");
    } else {
      macho_name16(out, MACHO_SECTS[s].sect);
      macho_name16(out, MACHO_SECTS[s].seg);
    }
    macho_u64(out, addr[s]);
    macho_u64(out, size[s]);
    macho_u32(out, (u32)file_off[s]);
    macho_u32(out, macho_log2(align[s]));
    macho_u32(out, nreloc[s] ? (u32)reloc_off[s] : 0);
    macho_u32(out, nreloc[s]);
    macho_u32(out, s == UNWIND ? (u32)S_ATTR_DEBUG : MACHO_SECTS[s].flags);
    macho_u32(out, 0);
    macho_u32(out, 0);
    macho_u32(out, 0);
  }

  macho_u32(out, LC_BUILD_VERSION);
  macho_u32(out, 24);
  macho_u32(out, 1);          // macOS
  macho_u32(out, 0x000B0000); // 11.0
  macho_u32(out, 0);
  macho_u32(out, 0);

  macho_u32(out, LC_SYMTAB);
  macho_u32(out, 24);
  macho_u32(out, (u32)sym_off);
  macho_u32(out, n);
  macho_u32(out, (u32)str_off);
  macho_u32(out, (u32)strs.len);

  macho_u32(out, LC_DYSYMTAB);
  macho_u32(out, 80);
  macho_u32(out, 0);
  macho_u32(out, nlocal);
  macho_u32(out, nlocal);
  macho_u32(out, nextdef);
  macho_u32(out, nlocal + nextdef);
  macho_u32(out, nundef);
  for (u32 k = 0; k < 12; k++) {
    macho_u32(out, 0);
  }

  // Section contents
  for (u32 k = 0; k < nsect; k++) {
    u32 s = order[k];
    if (s != UNWIND && obj_zerofill(s)) {
      continue;
    }
    while (out->len < file_off[s]) {
      BufAppend(out, "", 1);
    }
    if (s == UNWIND) {
      const ObjUnwind *u = (const ObjUnwind *)(void *)o->unwind.data;
      for (u32 i = 0; i < nunwind; i++) {
        macho_u64(out, addr[SEC_TEXT] + u[i].start);
        macho_u32(out, u[i].len);
        macho_u32(out, 0x04000000u); // frame mode
        macho_u64(out, 0);
        macho_u64(out, 0);
      }
      continue;
    }
    u64 base = out->len;
    BufAppend(out, o->bytes[s].data, o->bytes[s].len);
    // An absolute relocation's addend lives in the bytes it patches
    const ObjReloc *r = (const ObjReloc *)(void *)o->relocs[s].data;
    u32 cnt = (u32)(o->relocs[s].len / sizeof(ObjReloc));
    for (u32 i = 0; i < cnt; i++) {
      if (r[i].kind == RL_ABS64) {
        i64 v = r[i].addend;
        const ObjSym *x = obj_sym(o, r[i].sym);
        if (index[r[i].sym] == 0 && (x->flags & SYM_DEFINED)) {
          v += (i64)(addr[x->sec - 1] + x->value);
        }
        memcpy(out->data + base + r[i].offset, &v, 8);
      }
    }
  }
  while (nsect > 0 && out->len < reloc_off[order[0]]) {
    BufAppend(out, "", 1);
  }
  while (out->len & 7) {
    BufAppend(out, "", 1);
  }

  // Relocations
  for (u32 k = 0; k < nsect; k++) {
    u32 s = order[k];
    if (s == UNWIND) {
      for (u32 i = 0; i < nunwind; i++) {
        macho_reloc(out, (i32)(i * 32), ord[SEC_TEXT], false, 3, false, R_UNSIGNED);
      }
      continue;
    }
    const ObjReloc *r = (const ObjReloc *)(void *)o->relocs[s].data;
    u32 cnt = (u32)(o->relocs[s].len / sizeof(ObjReloc));
    for (u32 i = 0; i < cnt; i++) {
      u32 sym = index[r[i].sym] - 1;
      static const u8 types[] = {[RL_BRANCH26] = R_BRANCH26, [RL_PAGE21] = R_PAGE21,
                                 [RL_PAGEOFF12] = R_PAGEOFF12, [RL_GOT_PAGE21] = R_GOT_PAGE21,
                                 [RL_GOT_PAGEOFF12] = R_GOT_PAGEOFF12, [RL_ABS64] = R_UNSIGNED,
                                 [RL_TLV_PAGE21] = R_TLVP_PAGE21,
                                 [RL_TLV_PAGEOFF12] = R_TLVP_PAGEOFF12};
      u8 kind = r[i].kind;
      bool pcrel = kind == RL_BRANCH26 || kind == RL_PAGE21 || kind == RL_GOT_PAGE21 ||
                   kind == RL_TLV_PAGE21;
      if (r[i].addend != 0 && kind != RL_ABS64) {
        macho_reloc(out, (i32)r[i].offset, (u32)r[i].addend & 0xFFFFFF, false, 2, false, R_ADDEND);
      }
      macho_reloc(out, (i32)r[i].offset, sym, pcrel, kind == RL_ABS64 ? 3 : 2, true, types[kind]);
    }
  }

  // Symbols
  for (u32 i = 0; i < n; i++) {
    const ObjSym *x = obj_sym(o, list[i]);
    macho_u32(out, strx[i]);
    u8 type = 0;
    u8 sect = 0;
    u16 desc = 0;
    u64 value = 0;
    if (x->flags & SYM_DEFINED) {
      type = N_SECT;
      sect = (u8)ord[x->sec - 1];
      value = addr[x->sec - 1] + x->value;
      if (x->flags & SYM_WEAK) {
        desc |= N_WEAK_DEF;
      }
    } else if (x->flags & SYM_WEAK) {
      desc |= N_WEAK_REF;
    }
    if (x->flags & SYM_EXTERN) {
      type |= N_EXT;
      if (x->flags & SYM_HIDDEN) {
        type |= N_PEXT;
      }
    }
    BufAppend(out, &type, 1);
    BufAppend(out, &sect, 1);
    BufAppend(out, &desc, 2);
    macho_u64(out, value);
  }
  BufAppend(out, strs.data, strs.len);
  BufRelease(&strs);
  BufRelease(&tmp);
}
