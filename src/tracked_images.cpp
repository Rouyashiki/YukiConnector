// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Rouyashiki <https://rouyashiki.org>

#include <sys/syscall.h>

#include "internal.hpp"

namespace yukiconnector::internal {

int32_t current_tid() noexcept {
#if defined(SYS_gettid)
  return static_cast<int32_t>(syscall(SYS_gettid));
#elif defined(__NR_gettid)
  return static_cast<int32_t>(syscall(__NR_gettid));
#else
  return 0;
#endif
}

bool is_tid_dead(uint32_t pid, int32_t tid) noexcept {
  if (tid <= 0) return false;
#if defined(SYS_tgkill)
  const int saved_errno = errno;
  const bool dead =
      (syscall(SYS_tgkill, static_cast<pid_t>(pid), static_cast<pid_t>(tid), 0) == -1 &&
       errno == ESRCH);
  errno = saved_errno;
  return dead;
#elif defined(__NR_tgkill)
  const int saved_errno = errno;
  const bool dead =
      (syscall(__NR_tgkill, static_cast<pid_t>(pid), static_cast<pid_t>(tid), 0) == -1 &&
       errno == ESRCH);
  errno = saved_errno;
  return dead;
#else
  (void)pid;
  return false;
#endif
}

#if YUKICONNECTOR_HAS_LINKER

namespace {

[[nodiscard]] bool range_in_readable_load(const yukilinker_c_image_record* rec,
                                          const NativePhdr* phdrs, size_t phnum, uintptr_t addr,
                                          size_t len) noexcept {
  if (rec == nullptr || phdrs == nullptr || addr < rec->mapping_start ||
      addr - rec->mapping_start > rec->mapping_size ||
      len > rec->mapping_size - (addr - rec->mapping_start)) {
    return false;
  }
  for (size_t i = 0U; i < phnum; ++i) {
    if (phdrs[i].p_type != static_cast<uint32_t>(PT_LOAD) ||
        (phdrs[i].p_flags & static_cast<uint32_t>(PF_R)) == 0U || phdrs[i].p_filesz == 0U) {
      continue;
    }
    const uintptr_t seg_b = rec->load_bias + static_cast<uintptr_t>(phdrs[i].p_vaddr);
    const size_t filesz = static_cast<size_t>(phdrs[i].p_filesz);
    if (filesz > UINTPTR_MAX - seg_b) continue;
    if (seg_b < rec->mapping_start || seg_b - rec->mapping_start > rec->mapping_size) continue;
    const uintptr_t seg_e = seg_b + filesz;
    if (addr >= seg_b && addr <= seg_e && len <= static_cast<size_t>(seg_e - addr)) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] const char* path_basename(const char* path) noexcept {
  if (path == nullptr) return "";
  const char* slash = std::strrchr(path, '/');
  return slash != nullptr ? slash + 1 : path;
}

template <typename Table, typename Fn>
void for_each_tracked_slot_locked(Table& tbl, Fn&& fn) noexcept {
  for (size_t i = 0U; i < 32U; ++i) {
    if (fn(&tbl.inline_slots[i])) return;
  }
  for (auto* c = tbl.overflow; c != nullptr; c = c->next) {
    for (size_t i = 0U; i < 32U; ++i) {
      if (fn(&c->slots[i])) return;
    }
  }
}

}  // namespace

bool match_library_name(const char* candidate_path, const char* query_name) noexcept {
  if (query_name == nullptr || query_name[0] == '\0') return true;
  if (candidate_path == nullptr || candidate_path[0] == '\0') return false;
  if (std::strcmp(candidate_path, query_name) == 0) return true;
  if (std::strchr(query_name, '/') != nullptr) {
    const size_t cand_len = std::strlen(candidate_path);
    const size_t q_len = std::strlen(query_name);
    return cand_len > q_len && candidate_path[cand_len - q_len - 1U] == '/' &&
           std::strcmp(candidate_path + (cand_len - q_len), query_name) == 0;
  }
  return std::strcmp(path_basename(candidate_path), query_name) == 0;
}

const void* resolve_in_memory_phdrs(const yukilinker_c_image_record* rec, const void* snap_phdrs,
                                    size_t phnum) noexcept {
  if (rec == nullptr || snap_phdrs == nullptr || phnum == 0U ||
      phnum > SIZE_MAX / sizeof(NativePhdr)) {
    return snap_phdrs;
  }
  const auto* phdrs = static_cast<const NativePhdr*>(snap_phdrs);
  const size_t phdr_bytes = phnum * sizeof(NativePhdr);

  for (size_t k = 0U; k < phnum; ++k) {
    if (phdrs[k].p_type != static_cast<uint32_t>(PT_PHDR)) continue;
    const uintptr_t cand = rec->load_bias + static_cast<uintptr_t>(phdrs[k].p_vaddr);
    if (range_in_readable_load(rec, phdrs, phnum, cand, phdr_bytes) &&
        std::memcmp(reinterpret_cast<const void*>(cand), snap_phdrs, phdr_bytes) == 0) {
      return reinterpret_cast<const void*>(cand);
    }
  }

  for (size_t k = 0U; k < phnum; ++k) {
    if (phdrs[k].p_type != static_cast<uint32_t>(PT_LOAD) || phdrs[k].p_offset != 0U ||
        (phdrs[k].p_flags & static_cast<uint32_t>(PF_R)) == 0U ||
        phdrs[k].p_filesz < sizeof(NativeEhdr)) {
      continue;
    }
    const uintptr_t hdr_addr = rec->load_bias + static_cast<uintptr_t>(phdrs[k].p_vaddr);
    if (!range_in_readable_load(rec, phdrs, phnum, hdr_addr, sizeof(NativeEhdr))) continue;
    NativeEhdr ehdr{};
    std::memcpy(&ehdr, reinterpret_cast<const void*>(hdr_addr), sizeof(ehdr));
    if (ehdr.e_ident[0] != ELFMAG0 || ehdr.e_ident[1] != ELFMAG1 || ehdr.e_ident[2] != ELFMAG2 ||
        ehdr.e_ident[3] != ELFMAG3 || ehdr.e_phentsize != sizeof(NativePhdr) ||
        static_cast<size_t>(ehdr.e_phnum) != phnum) {
      continue;
    }
    for (size_t m = 0U; m < phnum; ++m) {
      if (phdrs[m].p_type != static_cast<uint32_t>(PT_LOAD) ||
          (phdrs[m].p_flags & static_cast<uint32_t>(PF_R)) == 0U ||
          phdrs[m].p_filesz < phdr_bytes || ehdr.e_phoff < phdrs[m].p_offset ||
          ehdr.e_phoff - phdrs[m].p_offset > phdrs[m].p_filesz - phdr_bytes) {
        continue;
      }
      const uintptr_t seg_base = rec->load_bias + static_cast<uintptr_t>(phdrs[m].p_vaddr);
      const uintptr_t rel_off = static_cast<uintptr_t>(ehdr.e_phoff - phdrs[m].p_offset);
      if (rel_off > UINTPTR_MAX - seg_base) continue;
      const uintptr_t cand = seg_base + rel_off;
      if (range_in_readable_load(rec, phdrs, phnum, cand, phdr_bytes) &&
          std::memcmp(reinterpret_cast<const void*>(cand), snap_phdrs, phdr_bytes) == 0) {
        return reinterpret_cast<const void*>(cand);
      }
    }
  }
  return snap_phdrs;
}

bool lookup_private_image_symbol(yukilinker_c_runtime* rt, yukilinker_c_image_id id,
                                 const char* sym_name, void** out_addr, size_t* out_size,
                                 bool acquire_lease) noexcept {
  if (out_addr != nullptr) *out_addr = nullptr;
  if (out_size != nullptr) *out_size = 0U;
  if (rt == nullptr || sym_name == nullptr || sym_name[0] == '\0' || out_addr == nullptr ||
      id.generation == 0U) {
    return false;
  }

  struct ScopedExecLease {
    yukilinker_c_runtime* rt = nullptr;
    yukilinker_c_lease lease{};
    ~ScopedExecLease() noexcept {
      if (rt != nullptr && lease.value != 0U) {
        (void)yukilinker_c_image_release(rt, &lease);
      }
    }
  } exec_lease;
  if (acquire_lease) {
    if (yukilinker_c_image_acquire(rt, id, YUKILINKER_C_LEASE_EXECUTION, &exec_lease.lease) !=
            YUKILINKER_C_OK ||
        exec_lease.lease.value == 0U) {
      return false;
    }
    exec_lease.rt = rt;
  }

  yukilinker_c_image_record rec{};
  if (yukilinker_c_image_query(rt, id, &rec) != YUKILINKER_C_OK ||
      !linker_phase_is_mapped(rec.phase) || rec.mapping_size == 0U ||
      rec.program_header_count == 0U || rec.program_header_count > 64U) {
    return false;
  }

  uint64_t phdr_buf[512]{};
  size_t req_bytes = 0U;
  if (yukilinker_c_image_program_headers(rt, id, phdr_buf, sizeof(phdr_buf), &req_bytes) !=
      YUKILINKER_C_OK) {
    return false;
  }
  const auto* phdrs = reinterpret_cast<const NativePhdr*>(phdr_buf);
  const size_t phnum = static_cast<size_t>(rec.program_header_count);

  uintptr_t dyn_addr = 0U;
  size_t dyn_bytes = 0U;
  for (size_t k = 0U; k < phnum; ++k) {
    if (phdrs[k].p_type == static_cast<uint32_t>(PT_DYNAMIC) &&
        phdrs[k].p_filesz >= sizeof(NativeDyn)) {
      dyn_addr = rec.load_bias + static_cast<uintptr_t>(phdrs[k].p_vaddr);
      dyn_bytes = static_cast<size_t>(phdrs[k].p_filesz);
      break;
    }
  }
  if (dyn_addr == 0U || (dyn_addr % alignof(NativeDyn)) != 0U ||
      !range_in_readable_load(&rec, phdrs, phnum, dyn_addr, dyn_bytes)) {
    return false;
  }

  uintptr_t strtab_raw = 0U;
  uintptr_t symtab_raw = 0U;
  uintptr_t gnu_hash_raw = 0U;
  uintptr_t sysv_hash_raw = 0U;
  size_t strsz = 0U;
  size_t syment = sizeof(NativeSym);
  const auto* dyns = reinterpret_cast<const NativeDyn*>(dyn_addr);
  const size_t dyn_count = dyn_bytes / sizeof(NativeDyn);
  for (size_t d = 0U; d < dyn_count; ++d) {
    if (dyns[d].d_tag == DT_NULL) break;
    if (dyns[d].d_tag == DT_STRTAB) strtab_raw = static_cast<uintptr_t>(dyns[d].d_un.d_ptr);
    if (dyns[d].d_tag == DT_STRSZ) strsz = static_cast<size_t>(dyns[d].d_un.d_val);
    if (dyns[d].d_tag == DT_SYMTAB) symtab_raw = static_cast<uintptr_t>(dyns[d].d_un.d_ptr);
    if (dyns[d].d_tag == DT_SYMENT) syment = static_cast<size_t>(dyns[d].d_un.d_val);
    if (dyns[d].d_tag == DT_GNU_HASH) gnu_hash_raw = static_cast<uintptr_t>(dyns[d].d_un.d_ptr);
    if (dyns[d].d_tag == DT_HASH) sysv_hash_raw = static_cast<uintptr_t>(dyns[d].d_un.d_ptr);
  }
  if (strtab_raw == 0U || symtab_raw == 0U || syment != sizeof(NativeSym)) return false;

  auto resolve_dyn_ptr = [&](uintptr_t raw, size_t min_bytes) noexcept -> uintptr_t {
    const uintptr_t biased = rec.load_bias + raw;
    if (range_in_readable_load(&rec, phdrs, phnum, biased, min_bytes)) return biased;
    return range_in_readable_load(&rec, phdrs, phnum, raw, min_bytes) ? raw : 0U;
  };
  const uintptr_t strtab_addr = resolve_dyn_ptr(strtab_raw, 1U);
  const uintptr_t symtab_addr = resolve_dyn_ptr(symtab_raw, sizeof(NativeSym));
  if (strtab_addr == 0U || symtab_addr == 0U || (symtab_addr % alignof(NativeSym)) != 0U) {
    return false;
  }

  const size_t name_len = std::strlen(sym_name);
  auto match_sym_entry = [&](uint32_t sym_idx) noexcept -> bool {
    const uint64_t sym_byte_off =
        static_cast<uint64_t>(sym_idx) * static_cast<uint64_t>(sizeof(NativeSym));
    if (sym_byte_off > static_cast<uint64_t>(SIZE_MAX) ||
        static_cast<uintptr_t>(sym_byte_off) > UINTPTR_MAX - symtab_addr) {
      return false;
    }
    const uintptr_t sym_ptr = symtab_addr + static_cast<uintptr_t>(sym_byte_off);
    if (!range_in_readable_load(&rec, phdrs, phnum, sym_ptr, sizeof(NativeSym))) return false;
    const auto* sym = reinterpret_cast<const NativeSym*>(sym_ptr);
    if (sym->st_shndx == SHN_UNDEF || elf_st_type(sym->st_info) == 10U /* STT_GNU_IFUNC */) {
      return false;
    }
    const size_t st_name = static_cast<size_t>(sym->st_name);
    if ((strsz != 0U && (name_len >= strsz || st_name > strsz - name_len - 1U)) ||
        static_cast<uintptr_t>(st_name) > UINTPTR_MAX - strtab_addr) {
      return false;
    }
    const uintptr_t nm_ptr = strtab_addr + static_cast<uintptr_t>(st_name);
    if (!range_in_readable_load(&rec, phdrs, phnum, nm_ptr, name_len + 1U) ||
        std::memcmp(reinterpret_cast<const void*>(nm_ptr), sym_name, name_len + 1U) != 0) {
      return false;
    }
    const uintptr_t resolved = (sym->st_shndx == SHN_ABS)
                                   ? static_cast<uintptr_t>(sym->st_value)
                                   : (rec.load_bias + static_cast<uintptr_t>(sym->st_value));
    *out_addr = reinterpret_cast<void*>(resolved);
    if (out_size != nullptr) *out_size = static_cast<size_t>(sym->st_size);
    return true;
  };

  if (gnu_hash_raw != 0U) {
    const uintptr_t gh_addr = resolve_dyn_ptr(gnu_hash_raw, 16U);
    if (gh_addr != 0U && (gh_addr % alignof(uint32_t)) == 0U) {
      const auto* gh = reinterpret_cast<const uint32_t*>(gh_addr);
      const uint32_t nbuckets = gh[0];
      const uint32_t symoffset = gh[1];
      const uint32_t bloom_size = gh[2];
      if (nbuckets > 0U && bloom_size > 0U && nbuckets <= (0x1000000U / sizeof(uint32_t)) &&
          bloom_size <= (0x1000000U / sizeof(uintptr_t))) {
        const uint64_t buckets_off64 =
            16ULL + (static_cast<uint64_t>(bloom_size) * static_cast<uint64_t>(sizeof(uintptr_t)));
        const uint64_t buckets_end64 = buckets_off64 + (static_cast<uint64_t>(nbuckets) *
                                                        static_cast<uint64_t>(sizeof(uint32_t)));
        if (buckets_end64 <= static_cast<uint64_t>(SIZE_MAX) &&
            static_cast<uintptr_t>(buckets_end64) <= UINTPTR_MAX - gh_addr &&
            range_in_readable_load(&rec, phdrs, phnum, gh_addr,
                                   static_cast<size_t>(buckets_end64))) {
          uint32_t h = 5381U;
          for (size_t c = 0U; c < name_len; ++c) {
            h = (h << 5U) + h + static_cast<uint32_t>(static_cast<unsigned char>(sym_name[c]));
          }
          const auto* buckets =
              reinterpret_cast<const uint32_t*>(gh_addr + static_cast<uintptr_t>(buckets_off64));
          const uintptr_t chains_base = gh_addr + static_cast<uintptr_t>(buckets_end64);
          uint32_t idx = buckets[h % nbuckets];
          if (idx >= symoffset) {
            for (uint32_t step = 0U; step < 65536U; ++step) {
              const uint64_t chain_off64 =
                  static_cast<uint64_t>(idx - symoffset) * static_cast<uint64_t>(sizeof(uint32_t));
              const uint64_t sym_off64 =
                  static_cast<uint64_t>(idx) * static_cast<uint64_t>(sizeof(NativeSym));
              if (chain_off64 > static_cast<uint64_t>(SIZE_MAX) ||
                  static_cast<uintptr_t>(chain_off64) > UINTPTR_MAX - chains_base ||
                  sym_off64 > static_cast<uint64_t>(SIZE_MAX) ||
                  static_cast<uintptr_t>(sym_off64) > UINTPTR_MAX - symtab_addr) {
                break;
              }
              const uintptr_t chain_ptr = chains_base + static_cast<uintptr_t>(chain_off64);
              const uintptr_t sym_ptr = symtab_addr + static_cast<uintptr_t>(sym_off64);
              if (!range_in_readable_load(&rec, phdrs, phnum, chain_ptr, sizeof(uint32_t)) ||
                  !range_in_readable_load(&rec, phdrs, phnum, sym_ptr, sizeof(NativeSym))) {
                break;
              }
              const uint32_t ch = *reinterpret_cast<const uint32_t*>(chain_ptr);
              if (((ch ^ h) >> 1U) == 0U && match_sym_entry(idx)) return true;
              if ((ch & 1U) != 0U || idx == UINT32_MAX) break;
              ++idx;
            }
          }
        }
      }
    }
  }

  if (sysv_hash_raw != 0U) {
    const uintptr_t sh_addr = resolve_dyn_ptr(sysv_hash_raw, 8U);
    if (sh_addr != 0U && (sh_addr % alignof(uint32_t)) == 0U) {
      const auto* sh = reinterpret_cast<const uint32_t*>(sh_addr);
      const uint32_t nbucket = sh[0];
      const uint32_t nchain = sh[1];
      if (nbucket > 0U && nchain > 0U && nbucket <= 0x100000U && nchain <= 0x100000U) {
        const uint64_t total_hash_bytes64 =
            8ULL + ((static_cast<uint64_t>(nbucket) + static_cast<uint64_t>(nchain)) *
                    static_cast<uint64_t>(sizeof(uint32_t)));
        if (total_hash_bytes64 <= static_cast<uint64_t>(SIZE_MAX) &&
            static_cast<uintptr_t>(total_hash_bytes64) <= UINTPTR_MAX - sh_addr &&
            range_in_readable_load(&rec, phdrs, phnum, sh_addr,
                                   static_cast<size_t>(total_hash_bytes64))) {
          uint32_t h = 0U;
          for (size_t c = 0U; c < name_len; ++c) {
            h = (h << 4U) + static_cast<uint32_t>(static_cast<unsigned char>(sym_name[c]));
            const uint32_t g = h & 0xf0000000U;
            if (g != 0U) h ^= g >> 24U;
            h &= ~g;
          }
          const uint32_t* buckets = sh + 2U;
          const uint32_t* chains = buckets + nbucket;
          uint32_t idx = buckets[h % nbucket];
          for (uint32_t step = 0U; idx != 0U && idx < nchain && step < nchain; ++step) {
            const uint64_t sym_off64 =
                static_cast<uint64_t>(idx) * static_cast<uint64_t>(sizeof(NativeSym));
            if (sym_off64 > static_cast<uint64_t>(SIZE_MAX) ||
                static_cast<uintptr_t>(sym_off64) > UINTPTR_MAX - symtab_addr ||
                !range_in_readable_load(&rec, phdrs, phnum,
                                        symtab_addr + static_cast<uintptr_t>(sym_off64),
                                        sizeof(NativeSym))) {
              break;
            }
            if (match_sym_entry(idx)) return true;
            idx = chains[idx];
          }
        }
      }
    }
  }
  return false;
}

void TrackedImageTable::upsert(yukilinker_c_image_id id, uintptr_t load_bias,
                               uintptr_t mapping_start, size_t mapping_size, const void* phdrs,
                               size_t phnum, uint32_t mapping_flags) noexcept {
  if (id.generation == 0U) return;
  auto assign_entry = [&](TrackedImageEntry* dst) noexcept {
    dst->program_headers = phdrs;
    dst->load_bias = load_bias;
    dst->mapping_start = mapping_start;
    dst->mapping_size = mapping_size;
    dst->program_header_count = phnum;
    dst->mapping_flags = mapping_flags;
    dst->reserved = 0U;
    dst->id = id;
  };

  TrackedImageChunk* fresh_chunk = nullptr;
  for (;;) {
    lock.lock();
    TrackedImageEntry* free_slot = nullptr;
    bool updated = false;
    for_each_tracked_slot_locked(*this, [&](TrackedImageEntry* s) noexcept -> bool {
      if (s->id.generation == id.generation && s->id.namespace_id == id.namespace_id) {
        if (phdrs != nullptr || s->program_headers == nullptr) {
          s->program_headers = phdrs;
          s->program_header_count = phnum;
        }
        if (load_bias != 0U || s->load_bias == 0U) s->load_bias = load_bias;
        if (mapping_size != 0U) {
          s->mapping_start = mapping_start;
          s->mapping_size = mapping_size;
        }
        s->mapping_flags = mapping_flags;
        updated = true;
        return true;
      }
      if (free_slot == nullptr && s->id.generation == 0U) free_slot = s;
      return false;
    });
    if (updated || free_slot != nullptr) {
      if (!updated) assign_entry(free_slot);
      lock.unlock();
      std::free(fresh_chunk);
      return;
    }
    if (fresh_chunk != nullptr) {
      assign_entry(&fresh_chunk->slots[0]);
      fresh_chunk->next = overflow;
      overflow = fresh_chunk;
      lock.unlock();
      return;
    }
    lock.unlock();
    fresh_chunk = static_cast<TrackedImageChunk*>(std::calloc(1U, sizeof(TrackedImageChunk)));
    if (fresh_chunk == nullptr) return;
  }
}

void TrackedImageTable::remove(yukilinker_c_image_id id) noexcept {
  if (id.generation == 0U) return;
  ScopedSpinLock guard(lock);
  for_each_tracked_slot_locked(*this, [&](TrackedImageEntry* s) noexcept -> bool {
    if (s->id.generation == id.generation && s->id.namespace_id == id.namespace_id) {
      std::memset(s, 0, sizeof(*s));
      return true;
    }
    return false;
  });
}

bool TrackedImageTable::lookup(yukilinker_c_image_id id, TrackedImageEntry* out) noexcept {
  if (out == nullptr || id.generation == 0U) return false;
  ScopedSpinLock guard(lock);
  bool found = false;
  for_each_tracked_slot_locked(*this, [&](const TrackedImageEntry* s) noexcept -> bool {
    if (s->id.generation == id.generation && s->id.namespace_id == id.namespace_id) {
      *out = *s;
      found = true;
      return true;
    }
    return false;
  });
  return found;
}

size_t TrackedImageTable::snapshot(TrackedImageEntry* inline_buf, size_t inline_cap,
                                   TrackedImageEntry** heap_out) noexcept {
  *heap_out = nullptr;
  for (;;) {
    lock.lock();
    size_t total = 0U;
    for_each_tracked_slot_locked(*this, [&](const TrackedImageEntry* s) noexcept -> bool {
      if (s->id.generation != 0U) ++total;
      return false;
    });
    if (total <= inline_cap) {
      TrackedImageEntry* dst = *heap_out != nullptr ? *heap_out : inline_buf;
      size_t written = 0U;
      for_each_tracked_slot_locked(*this, [&](const TrackedImageEntry* s) noexcept -> bool {
        if (s->id.generation != 0U && written < inline_cap) dst[written++] = *s;
        return written >= inline_cap;
      });
      lock.unlock();
      return written;
    }
    lock.unlock();
    std::free(*heap_out);
    *heap_out = nullptr;
    if (total > (SIZE_MAX / sizeof(TrackedImageEntry)) - 16U) return 0U;
    const size_t alloc_cap = total + 16U;
    auto* buf = static_cast<TrackedImageEntry*>(std::calloc(alloc_cap, sizeof(TrackedImageEntry)));
    if (buf == nullptr) return 0U;
    *heap_out = buf;
    inline_cap = alloc_cap;
  }
}

void TrackedImageTable::clear() noexcept {
  TrackedImageChunk* chunk_head = nullptr;
  ThreadViewScratch* scr_head = nullptr;
  {
    ScopedSpinLock guard(lock);
    std::memset(inline_slots, 0, sizeof(inline_slots));
    observer_calls = nullptr;
    chunk_head = overflow;
    overflow = nullptr;
    scr_head = scratch_head;
    scratch_head = nullptr;
  }
  while (chunk_head != nullptr) {
    TrackedImageChunk* next = chunk_head->next;
    std::free(chunk_head);
    chunk_head = next;
  }
  while (scr_head != nullptr) {
    ThreadViewScratch* next = scr_head->next;
    std::free(scr_head);
    scr_head = next;
  }
}

void TrackedImageTable::reset_after_fork_child() noexcept {
  lock.reset_after_fork_child();
  const uint32_t pid = current_pid();
  const pthread_t self = pthread_self();
  ObserverCallFrame** link = &observer_calls;
  while (*link != nullptr) {
    if ((*link)->pid != pid || !pthread_equal((*link)->thread, self)) {
      *link = (*link)->next;
    } else {
      link = &(*link)->next;
    }
  }
}

void TrackedImageTable::enter_observer(ObserverCallFrame* frame) noexcept {
  if (frame == nullptr) return;
  const uint32_t pid = current_pid();
  std::memset(frame, 0, sizeof(*frame));
  frame->thread = pthread_self();
  frame->pid = pid;
  ScopedSpinLock guard(lock);
  ObserverCallFrame** link = &observer_calls;
  while (*link != nullptr) {
    if ((*link)->pid != pid) {
      *link = (*link)->next;
    } else {
      link = &(*link)->next;
    }
  }
  frame->next = observer_calls;
  observer_calls = frame;
}

void TrackedImageTable::leave_observer(ObserverCallFrame* frame) noexcept {
  if (frame == nullptr) return;
  const uint32_t pid = current_pid();
  ScopedSpinLock guard(lock);
  ObserverCallFrame** link = &observer_calls;
  while (*link != nullptr) {
    if (*link == frame || (*link)->pid != pid) {
      *link = (*link)->next;
    } else {
      link = &(*link)->next;
    }
  }
}

bool TrackedImageTable::in_observer_on_current_thread() noexcept {
  const uint32_t pid = current_pid();
  const pthread_t self = pthread_self();
  ScopedSpinLock guard(lock);
  for (const ObserverCallFrame* c = observer_calls; c != nullptr; c = c->next) {
    if (c->pid == pid && pthread_equal(c->thread, self)) return true;
  }
  return false;
}

ThreadViewScratch* TrackedImageTable::thread_scratch() noexcept {
  const uint32_t pid = current_pid();
  const int32_t tid = current_tid();
  const pthread_t self = pthread_self();
  ThreadViewScratch* fresh = nullptr;
  for (;;) {
    lock.lock();
    ThreadViewScratch* found = nullptr;
    ThreadViewScratch* stale = nullptr;
    ThreadViewScratch* dead_list = nullptr;
    ThreadViewScratch** link = &scratch_head;
    while (*link != nullptr) {
      ThreadViewScratch* s = *link;
      bool is_dead = false;
      if (s->pid != pid) {
        is_dead = true;
      } else if (pthread_equal(s->thread, self)) {
        s->tid = tid;
        found = s;
        link = &s->next;
        continue;
      } else if (s->tid > 0 && s->tid != tid && is_tid_dead(pid, s->tid)) {
        is_dead = true;
      }
      if (is_dead) {
        if (found == nullptr && stale == nullptr) {
          stale = s;
          link = &s->next;
        } else {
          *link = s->next;
          s->next = dead_list;
          dead_list = s;
        }
      } else {
        link = &s->next;
      }
    }

    auto free_dead = [](ThreadViewScratch* head) noexcept {
      while (head != nullptr) {
        ThreadViewScratch* next = head->next;
        std::free(head);
        head = next;
      }
    };

    if (found != nullptr) {
      lock.unlock();
      std::free(fresh);
      free_dead(dead_list);
      return found;
    }
    if (stale != nullptr) {
      stale->pid = pid;
      stale->tid = tid;
      stale->thread = self;
      stale->has_dlerror = 0U;
      stale->name[0] = '\0';
      stale->dlerror_buf[0] = '\0';
      lock.unlock();
      std::free(fresh);
      free_dead(dead_list);
      return stale;
    }
    if (fresh != nullptr) {
      fresh->pid = pid;
      fresh->tid = tid;
      fresh->thread = self;
      fresh->next = scratch_head;
      scratch_head = fresh;
      lock.unlock();
      free_dead(dead_list);
      return fresh;
    }
    lock.unlock();
    free_dead(dead_list);
    fresh = static_cast<ThreadViewScratch*>(std::calloc(1U, sizeof(ThreadViewScratch)));
    if (fresh == nullptr) return nullptr;
  }
}

void TrackedImageTable::seed_from_runtime(yukilinker_c_runtime* rt) noexcept {
  if (rt == nullptr || in_observer_on_current_thread()) return;
  yukilinker_c_snapshot snap{};
  size_t count = 0U;
  if (yukilinker_c_snapshot_acquire(rt, nullptr, nullptr, &snap, &count) != YUKILINKER_C_OK) {
    return;
  }
  uint64_t phdr_buf[512]{};
  for (size_t i = 0U; i != count; ++i) {
    yukilinker_c_image_record rec{};
    if (yukilinker_c_snapshot_image(rt, snap, i, &rec) != YUKILINKER_C_OK) continue;
    if (!linker_phase_is_mapped(rec.phase) || rec.mapping_size == 0U) continue;
    yukilinker_c_mapping_record map_rec{};
    const bool have_map = yukilinker_c_snapshot_mapping(rt, snap, i, &map_rec) == YUKILINKER_C_OK;
    size_t req_bytes = 0U;
    const bool have_snap_phdr =
        (rec.program_header_count > 0U && rec.program_header_count <= 64U &&
         yukilinker_c_snapshot_program_headers(rt, snap, i, phdr_buf, sizeof(phdr_buf),
                                               &req_bytes) == YUKILINKER_C_OK);
    const void* resolved =
        have_snap_phdr
            ? resolve_in_memory_phdrs(&rec, phdr_buf, static_cast<size_t>(rec.program_header_count))
            : nullptr;
    const void* in_mem_phdrs =
        (resolved != nullptr && resolved != static_cast<const void*>(phdr_buf)) ? resolved
                                                                                : nullptr;
    const size_t phdr_count =
        in_mem_phdrs != nullptr ? static_cast<size_t>(rec.program_header_count) : 0U;
    upsert(rec.id, rec.load_bias, rec.mapping_start, rec.mapping_size, in_mem_phdrs, phdr_count,
           have_map ? map_rec.flags : 0U);
  }
  (void)yukilinker_c_snapshot_release(rt, &snap);
}

#endif  // YUKICONNECTOR_HAS_LINKER

}  // namespace yukiconnector::internal
