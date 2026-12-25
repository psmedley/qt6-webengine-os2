// Copyright (c) 2020 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef BASE_ALLOCATOR_PARTITION_ALLOCATOR_SRC_PARTITION_ALLOC_PAGE_ALLOCATOR_INTERNALS_OS2_H_
#define BASE_ALLOCATOR_PARTITION_ALLOCATOR_SRC_PARTITION_ALLOC_PAGE_ALLOCATOR_INTERNALS_OS2_H_

#include <atomic>
#include <cstdint>

#include "partition_alloc/oom.h"
#include "partition_alloc/page_allocator.h"
#include "partition_alloc/page_allocator_internal.h"
#include "partition_alloc/partition_alloc_check.h"
#include "partition_alloc/partition_alloc_base/notreached.h"

namespace partition_alloc::internal {

namespace {

// Emulates semantics of Windows |VirtualAlloc|/|VirtualFree| that allow to
// commit and decommit already committed or decommitted pages.
APIRET MyDosSetMem(PVOID base, ULONG length, ULONG flags) {
  if (!(flags & (PAG_COMMIT | PAG_DECOMMIT)))
    return DosSetMem(base, length, flags);

  // Query the current state of each range to avoid committing/decommitting
  // already commited/decommitted pages.
  PVOID addr = base;
  APIRET arc = NO_ERROR;
  while (length) {
    ULONG act_len = length, act_flags, new_flags = flags;
    arc = DosQueryMem(addr, &act_len, &act_flags);
    if (arc != NO_ERROR)
      break;
    if ((new_flags & PAG_COMMIT) && (act_flags & PAG_COMMIT))
      new_flags &= ~PAG_COMMIT;
    if ((new_flags & PAG_DECOMMIT) && !(act_flags & (PAG_COMMIT | PAG_FREE)))
      new_flags &= ~PAG_DECOMMIT;
    // Only change permissions if some were requested: a pure PAG_DECOMMIT
    // request on already-decommitted pages leaves new_flags == 0, and
    // DosSetMem(..., 0) fails with ERROR_INVALID_PARAMETER.
    const bool perm_change = (new_flags & fPERM) &&
                             (new_flags & fPERM) != (act_flags & fPERM);
    if ((new_flags & (PAG_COMMIT | PAG_DECOMMIT)) || perm_change) {
      arc = DosSetMem(addr, act_len, new_flags);
      if (arc != NO_ERROR)
        break;
    }
    addr = static_cast<PVOID>(static_cast<char *>(addr) + act_len);
    length -= act_len;
  }

  return arc;
}

// kInaccessibleWillJitLater has no special meaning on OS/2 (there is no
// MAP_JIT equivalent), so it is treated like kInaccessible.
bool IsInaccessible(PageAccessibilityConfiguration accessibility) {
  return accessibility.permissions ==
             PageAccessibilityConfiguration::kInaccessible ||
         accessibility.permissions ==
             PageAccessibilityConfiguration::kInaccessibleWillJitLater;
}

void NotePageOp(int op, uintptr_t address, size_t length) {
  if (auto* hook = g_os2_page_op_hook) {
    hook(op, address, length);
  }
}

} // namespace

// Hints are ignored on OS/2 (see SystemAllocPagesInternal()), so the system
// picks the address and a hinted allocation can only fail for lack of memory.
constexpr bool kHintIsAdvisory = true;
std::atomic<int32_t> s_allocPageErrorCode{NO_ERROR};

int GetAccessFlags(PageAccessibilityConfiguration accessibility) {
  switch (accessibility.permissions) {
    case PageAccessibilityConfiguration::kRead:
      return PAG_READ;
    case PageAccessibilityConfiguration::kReadWrite:
    case PageAccessibilityConfiguration::kReadWriteTagged:
      return PAG_READ | PAG_WRITE;
    case PageAccessibilityConfiguration::kReadExecute:
    case PageAccessibilityConfiguration::kReadExecuteProtected:
      return PAG_READ | PAG_EXECUTE;
    case PageAccessibilityConfiguration::kReadWriteExecute:
      return PAG_READ | PAG_WRITE | PAG_EXECUTE;
    case PageAccessibilityConfiguration::kInaccessible:
    case PageAccessibilityConfiguration::kInaccessibleWillJitLater:
      return 0;
  }
  PA_NOTREACHED();
}

uintptr_t SystemAllocPagesInternal(
    uintptr_t hint,
    size_t length,
    PageAccessibilityConfiguration accessibility,
    PageTag page_tag,
    [[maybe_unused]] int file_descriptor_for_shared_alloc) {
  ULONG flags = GetAccessFlags(accessibility);
  if (flags == 0)
    flags = PAG_READ; // OS/2 requires at least one permission bit.
  if (!IsInaccessible(accessibility))
    flags |= PAG_COMMIT;
  // |hint| is ignored. OS/2 cannot allocate at a given address; kLIBC's
  // DosAllocMemEx(OBJ_LOCATION) emulates it by reserving 1 MB blocks one
  // after another until it reaches the address (up to 3000 DosAllocMem
  // calls, each slower the more fragmented the arena is), which made every
  // PartitionAlloc super page reservation take seconds and kept renderer
  // threads busy for minutes. Aligned allocations go through
  // AllocAlignedPagesInternal() instead.
  flags |= OBJ_ANY; // Request high memory.

  void *base = nullptr;
  APIRET arc = DosAllocMemEx(&base, length, flags);
  if (arc != NO_ERROR && (flags & OBJ_ANY)) {
    // Try low memory.
    flags &= ~OBJ_ANY;
    arc = DosAllocMemEx(&base, length, flags);
  }
  if (arc != NO_ERROR) {
    s_allocPageErrorCode = arc;
    // On failure |base| may still hold |hint|; callers (e.g.
    // AllocPagesWithAlignOffset(), which tries random hinted addresses
    // first) treat any non-zero return as success, so return 0 like
    // VirtualAlloc() does on Windows.
    return 0;
  }
  NotePageOp(0, reinterpret_cast<uintptr_t>(base), length);
  return reinterpret_cast<uintptr_t>(base);
}

// Allocates |length| bytes at an address that is |align_offset| modulo
// |align| without asking for a particular address: if a plain allocation is
// not suitably aligned, reserves |length| + |align| - 4 KB (uncommitted)
// and uses the aligned part. The slack around it stays reserved until the
// block is freed. When the aligned part does not start at the reservation's
// base, the page just below it holds a header with the base address (made
// read-only), so FreePagesInternal() can free the whole reservation.
void FreePagesInternal(uintptr_t address, size_t length);

struct AlignedBlockHeader {
  uint32_t magic;
  uintptr_t base;
};
constexpr uint32_t kAlignedBlockMagic = 0x41325341;  // "AS2A"
constexpr size_t kHeaderPageSize = 4096;

uintptr_t AllocAlignedPagesInternal(
    size_t length,
    size_t align,
    size_t align_offset,
    PageAccessibilityConfiguration accessibility) {
  const uintptr_t align_mask = align - 1;
  uintptr_t ret = SystemAllocPagesInternal(0, length, accessibility,
                                           PageTag::kChromium, -1);
  if (!ret || (ret & align_mask) == align_offset) {
    return ret;
  }
  FreePagesInternal(ret, length);

  const size_t padded = length + align - kHeaderPageSize;
  ULONG access = GetAccessFlags(accessibility);
  if (access == 0)
    access = PAG_READ;
  void* base = nullptr;
  APIRET arc = DosAllocMemEx(&base, padded, access | OBJ_ANY);
  if (arc != NO_ERROR) {
    arc = DosAllocMemEx(&base, padded, access);  // Low memory.
  }
  if (arc != NO_ERROR) {
    s_allocPageErrorCode = arc;
    return 0;
  }
  const uintptr_t base_address = reinterpret_cast<uintptr_t>(base);
  uintptr_t user = (base_address & ~align_mask) + align_offset;
  if (user < base_address)
    user += align;
  PA_CHECK(user + length <= base_address + padded);

  if (user != base_address) {
    // DosAllocMem() returns 64 KB aligned addresses, so there is at least
    // one page of slack below |user|.
    PA_CHECK(user - base_address >= kHeaderPageSize);
    void* header_page = reinterpret_cast<void*>(user - kHeaderPageSize);
    PA_CHECK(DosSetMem(header_page, kHeaderPageSize,
                       PAG_COMMIT | PAG_READ | PAG_WRITE) == NO_ERROR);
    auto* header = static_cast<AlignedBlockHeader*>(header_page);
    header->magic = kAlignedBlockMagic;
    header->base = base_address;
    DosSetMem(header_page, kHeaderPageSize, PAG_READ);
  }
  if (!IsInaccessible(accessibility)) {
    arc = MyDosSetMem(reinterpret_cast<void*>(user), length,
                      PAG_COMMIT | GetAccessFlags(accessibility));
    if (arc != NO_ERROR) {
      DosFreeMemEx(base);
      s_allocPageErrorCode = arc;
      return 0;
    }
  }
  NotePageOp(0, user, length);
  return user;
}

uintptr_t TrimMappingInternal(uintptr_t base_address,
                              size_t base_length,
                              size_t trim_length,
                              PageAccessibilityConfiguration accessibility,
                              size_t pre_slack,
                              size_t post_slack) {
  uintptr_t ret = base_address;
  if (pre_slack || post_slack) {
    // We cannot resize the allocation run. Free it and retry at the aligned
    // address within the freed range.
    ret = base_address + pre_slack;
    FreePages(base_address, base_length);
    ret = SystemAllocPages(ret, trim_length, accessibility, PageTag::kChromium);
  }
  return ret;
}

bool TrySetSystemPagesAccessInternal(
    uintptr_t address,
    size_t length,
    PageAccessibilityConfiguration accessibility) {
  void* ptr = reinterpret_cast<void*>(address);
  const bool decommit = IsInaccessible(accessibility);
  const bool ok =
      (decommit ? MyDosSetMem(ptr, length, PAG_DECOMMIT)
                : MyDosSetMem(ptr, length,
                              PAG_COMMIT | GetAccessFlags(accessibility))) ==
      NO_ERROR;
  if (ok)
    NotePageOp(decommit ? 2 : 3, address, length);
  return ok;
}

void SetSystemPagesAccessInternal(
    uintptr_t address,
    size_t length,
    PageAccessibilityConfiguration accessibility) {
  void* ptr = reinterpret_cast<void*>(address);
  if (IsInaccessible(accessibility)) {
    APIRET arc = MyDosSetMem(ptr, length, PAG_DECOMMIT);
    if (arc != NO_ERROR) {
      // We check `arc` for `NO_ERROR` here so that in a crash
      // report we get the error number.
      PA_CHECK(static_cast<ULONG>(NO_ERROR) == arc);
    }
    NotePageOp(2, address, length);
  } else {
    APIRET arc = MyDosSetMem(ptr, length, PAG_COMMIT |
                             GetAccessFlags(accessibility));
    if (arc != NO_ERROR) {
      if (arc == ERROR_NOT_ENOUGH_MEMORY)
        OOM_CRASH(length);
      // We check `arc` for `NO_ERROR` here so that in a crash
      // report we get the arc number.
      PA_CHECK(static_cast<ULONG>(NO_ERROR) == arc);
    }
    NotePageOp(3, address, length);
  }
}

void FreePagesInternal(uintptr_t address, size_t length) {
  NotePageOp(1, address, length);
  void* to_free = reinterpret_cast<void*>(address);
  ULONG size = kHeaderPageSize;
  ULONG flags = 0;
  if (DosQueryMem(to_free, &size, &flags) == NO_ERROR && !(flags & PAG_BASE)) {
    // An aligned block from AllocAlignedPagesInternal(): the header below
    // it has the reservation's base.
    void* header_page = reinterpret_cast<void*>(address - kHeaderPageSize);
    size = kHeaderPageSize;
    PA_CHECK(DosQueryMem(header_page, &size, &flags) == NO_ERROR &&
             (flags & PAG_COMMIT));
    const auto* header = static_cast<const AlignedBlockHeader*>(header_page);
    PA_CHECK(header->magic == kAlignedBlockMagic && header->base < address);
    to_free = reinterpret_cast<void*>(header->base);
  }
  APIRET arc = DosFreeMemEx(to_free);
  // As in the 6.2.6 port: freeing must succeed. ERROR_INVALID_ADDRESS used
  // to be ignored here, which hid callers freeing never-allocated hint
  // addresses returned by a failed SystemAllocPagesInternal().
  PA_CHECK(static_cast<ULONG>(NO_ERROR) == arc);
}

void DecommitSystemPagesInternal(
    uintptr_t address,
    size_t length,
    PageAccessibilityDisposition accessibility_disposition) {
  // Ignore accessibility_disposition, because decommitting is equivalent to
  // making pages inaccessible.
  SetSystemPagesAccess(address, length,
                       PageAccessibilityConfiguration(
                           PageAccessibilityConfiguration::kInaccessible));
}

bool DecommitAndZeroSystemPagesInternal(uintptr_t address,
                                        size_t length,
                                        PageTag page_tag) {
  // Like VirtualFree(MEM_DECOMMIT) on Windows: decommitted pages are zero
  // when committed again.
  PA_CHECK(static_cast<ULONG>(NO_ERROR) ==
           MyDosSetMem(reinterpret_cast<void*>(address), length,
                       PAG_DECOMMIT));
  NotePageOp(2, address, length);
  return true;
}

void RecommitSystemPagesInternal(
    uintptr_t address,
    size_t length,
    PageAccessibilityConfiguration accessibility,
    PageAccessibilityDisposition accessibility_disposition) {
  // Ignore accessibility_disposition, because decommitting is equivalent to
  // making pages inaccessible.
  SetSystemPagesAccess(address, length, accessibility);
}

bool TryRecommitSystemPagesInternal(
    uintptr_t address,
    size_t length,
    PageAccessibilityConfiguration accessibility,
    PageAccessibilityDisposition accessibility_disposition) {
  // Ignore accessibility_disposition, because decommitting is equivalent to
  // making pages inaccessible.
  return TrySetSystemPagesAccess(address, length, accessibility);
}

void DiscardSystemPagesInternal(uintptr_t address, size_t length) {
  // TODO: OS/2 doen't seem to have madvise(MADV_DONTNEED)/MEM_RESET semantics.
}

bool SealSystemPagesInternal(uintptr_t address, size_t length) {
  // OS/2 has no equivalent of mseal().
  return false;
}

}  // namespace namespace partition_alloc::internal

#endif  // BASE_ALLOCATOR_PARTITION_ALLOCATOR_SRC_PARTITION_ALLOC_PAGE_ALLOCATOR_INTERNALS_OS2_H_
