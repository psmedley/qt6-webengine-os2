// Copyright (c) 2020 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef BASE_OS2_SCOPED_SHMEM_HANDLE_H_
#define BASE_OS2_SCOPED_SHMEM_HANDLE_H_

#include <libcx/shmem.h>

#include "base/logging.h"
#include "base/scoped_generic.h"

namespace base {
namespace os2 {

struct BASE_EXPORT ScopedShmemHandleCloseTraits {
  static int InvalidValue() {
    return SHMEM_INVALID;
  }
  static void Free(SHMEM h) {
    // A failed close leaks the handle (and keeps the memory object alive),
    // but crashing the browser over it is worse: it happens when a handle
    // received from another process turns out to be unusable, e.g. after
    // shmem_map() failed on it in DataPipeConsumerDispatcher::Deserialize().
    int ret = shmem_close(h);
    PLOG_IF(ERROR, ret != 0) << "shmem_close(" << h << ") failed";
  }
};

typedef ScopedGeneric<SHMEM, ScopedShmemHandleCloseTraits> ScopedShmemHandle;

}  // namespace os2
}  // namespace base

#endif  // BASE_OS2_SCOPED_SHMEM_HANDLE_H_
