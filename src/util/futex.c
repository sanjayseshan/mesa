/*
 * Copyright © 2015 Intel
 * Copyright © 2022 Yonggang Luo
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include "util/futex.h"

#if UTIL_FUTEX_SUPPORTED

#if defined(HAVE_LINUX_FUTEX_H)

#include <limits.h>
#include <stdint.h>
#include <unistd.h>
#include <linux/futex.h>
#include <sys/syscall.h>

#ifndef SYS_futex
#define SYS_futex SYS_futex_time64
#endif

static inline long sys_futex(void *addr1, int op, int val1, const struct timespec *timeout, void *addr2, int val3)
{
   return syscall(SYS_futex, addr1, op, val1, timeout, addr2, val3);
}

int futex_wake(uint32_t *addr, int32_t count)
{
   return sys_futex(addr, FUTEX_WAKE, count, NULL, NULL, 0);
}

int futex_wait(uint32_t *addr, int32_t value, const struct timespec *timeout)
{
   /* FUTEX_WAIT_BITSET with FUTEX_BITSET_MATCH_ANY is equivalent to
    * FUTEX_WAIT, except that it treats the timeout as absolute. */
   return sys_futex(addr, FUTEX_WAIT_BITSET, value, timeout, NULL,
                    FUTEX_BITSET_MATCH_ANY);
}

#elif defined(__FreeBSD__)

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/umtx.h>

int futex_wake(uint32_t *addr, int32_t count)
{
   assert(count >= 0);
   return _umtx_op(addr, UMTX_OP_WAKE, (uint32_t)count, NULL, NULL) == -1 ? errno : 0;
}

int futex_wait(uint32_t *addr, int32_t value, const struct timespec *timeout)
{
   void *uaddr = NULL, *uaddr2 = NULL;
   struct _umtx_time tmo = {
      ._flags = UMTX_ABSTIME,
      ._clockid = CLOCK_MONOTONIC
   };

   assert(value == (int)(uint32_t)value); /* Check that bits weren't discarded */

   if (timeout != NULL) {
      tmo._timeout = *timeout;
      uaddr = (void *)(uintptr_t)sizeof(tmo);
      uaddr2 = (void *)&tmo;
   }

   return _umtx_op(addr, UMTX_OP_WAIT_UINT, (uint32_t)value, uaddr, uaddr2) == -1 ? errno : 0;
}

#elif defined(__OpenBSD__)

#include <sys/futex.h>
#include <sys/time.h>

int futex_wake(uint32_t *addr, int32_t count)
{
   return futex(addr, FUTEX_WAKE, count, NULL, NULL);
}

int futex_wait(uint32_t *addr, int32_t value, const struct timespec *timeout)
{
   struct timespec tsnow, tsrel;

   if (timeout == NULL)
      return futex(addr, FUTEX_WAIT, value, NULL, NULL);

   clock_gettime(CLOCK_MONOTONIC, &tsnow);
   if (timespeccmp(&tsnow, timeout, <))
      timespecsub(timeout, &tsnow, &tsrel);
   else
      timespecclear(&tsrel);
   return futex(addr, FUTEX_WAIT, value, &tsrel, NULL);
}

#elif defined(_WIN32) && defined(NVX_XP_FUTEX)

#include <windows.h>
#include <stdint.h>
#include <limits.h>
#include <assert.h>
#include <errno.h>

/* XP-compatible address wait queues. Waiters remain on their bucket list
 * until either a wake removes them or a timeout removes them under the same
 * lock, so a signal cannot target a dead stack waiter. */
#define NVX_XP_FUTEX_BUCKETS 64
struct nvx_xp_futex_waiter {
   uint32_t *addr;
   HANDLE event;
   BOOL signaled;
   struct nvx_xp_futex_waiter *next;
};
struct nvx_xp_futex_bucket {
   CRITICAL_SECTION lock;
   struct nvx_xp_futex_waiter *waiters;
};
static struct nvx_xp_futex_bucket nvx_xp_futex_buckets[NVX_XP_FUTEX_BUCKETS];
static volatile LONG nvx_xp_futex_init_state;

static void nvx_xp_futex_init(void)
{
   LONG state = InterlockedCompareExchange(&nvx_xp_futex_init_state, 1, 0);
   if (state == 0) {
      unsigned i;
      for (i = 0; i < NVX_XP_FUTEX_BUCKETS; i++)
         InitializeCriticalSection(&nvx_xp_futex_buckets[i].lock);
      InterlockedExchange(&nvx_xp_futex_init_state, 2);
   } else {
      while (InterlockedCompareExchange(&nvx_xp_futex_init_state, 0, 0) != 2)
         Sleep(0);
   }
}

static struct nvx_xp_futex_bucket *nvx_xp_futex_bucket_for(uint32_t *addr)
{
   uintptr_t key = (uintptr_t)addr;
   return &nvx_xp_futex_buckets[(key >> 2) % NVX_XP_FUTEX_BUCKETS];
}

static DWORD nvx_xp_futex_timeout(const struct timespec *deadline)
{
   struct timespec now;
   int64_t ms;
   if (!deadline) return INFINITE;
   timespec_get(&now, TIME_MONOTONIC);
   ms = ((int64_t)deadline->tv_sec - (int64_t)now.tv_sec) * 1000 +
        ((int64_t)deadline->tv_nsec - (int64_t)now.tv_nsec) / 1000000;
   if (ms <= 0) return 0;
   if (ms >= (int64_t)INFINITE) return INFINITE - 1;
   return (DWORD)ms;
}

int futex_wake(uint32_t *addr, int32_t count)
{
   struct nvx_xp_futex_bucket *bucket;
   struct nvx_xp_futex_waiter **link;
   int woken = 0;
   assert(count >= 0);
   nvx_xp_futex_init();
   bucket = nvx_xp_futex_bucket_for(addr);
   EnterCriticalSection(&bucket->lock);
   link = &bucket->waiters;
   while (*link && woken < count) {
      struct nvx_xp_futex_waiter *waiter = *link;
      if (waiter->addr == addr) {
         *link = waiter->next;
         waiter->signaled = TRUE;
         SetEvent(waiter->event);
         woken++;
      } else {
         link = &waiter->next;
      }
   }
   LeaveCriticalSection(&bucket->lock);
   return woken;
}

int futex_wait(uint32_t *addr, int32_t value, const struct timespec *timeout)
{
   struct nvx_xp_futex_bucket *bucket;
   struct nvx_xp_futex_waiter waiter;
   struct nvx_xp_futex_waiter **link;
   DWORD result;
   int was_signaled;
   if (InterlockedCompareExchange((volatile LONG *)addr, 0, 0) != value)
      return EAGAIN;
   waiter.event = CreateEvent(NULL, TRUE, FALSE, NULL);
   if (!waiter.event) return -1;
   waiter.addr = addr;
   waiter.signaled = FALSE;
   nvx_xp_futex_init();
   bucket = nvx_xp_futex_bucket_for(addr);
   EnterCriticalSection(&bucket->lock);
   if (InterlockedCompareExchange((volatile LONG *)addr, 0, 0) != value) {
      LeaveCriticalSection(&bucket->lock);
      CloseHandle(waiter.event);
      return EAGAIN;
   }
   waiter.next = bucket->waiters;
   bucket->waiters = &waiter;
   LeaveCriticalSection(&bucket->lock);

   /* A futex may wake spuriously, so wait in slices: callers re-check the
    * value, and a lost wake costs one slice instead of hanging. */
   const DWORD full = nvx_xp_futex_timeout(timeout);
   const DWORD slice = full > 100 ? 100 : full;
   result = WaitForSingleObject(waiter.event, slice);
   EnterCriticalSection(&bucket->lock);
   link = &bucket->waiters;
   while (*link && *link != &waiter) link = &(*link)->next;
   if (*link == &waiter) *link = waiter.next;
   was_signaled = waiter.signaled;
   LeaveCriticalSection(&bucket->lock);
   CloseHandle(waiter.event);
   if (result == WAIT_OBJECT_0 || was_signaled) return 0;
   if (result == WAIT_TIMEOUT && slice < full) {
      static volatile LONG slices;
      if (InterlockedCompareExchange((volatile LONG *)addr, 0, 0) != value)
         OutputDebugStringA("NVXFUTEX lost wake: value changed, no signal\n");
      else if (InterlockedIncrement((LONG *)&slices) % 100 == 0)
         OutputDebugStringA("NVXFUTEX still waiting (100 slices)\n");
      return 0;
   }
   if (result == WAIT_TIMEOUT) return ETIMEDOUT;
   return -1;
}

#elif defined(_WIN32) && !defined(WINDOWS_NO_FUTEX)

#include <windows.h>
#include <stdint.h>
#include <limits.h>
#include <assert.h>
#include <errno.h>

int futex_wake(uint32_t *addr, int32_t count)
{
   /* All current callers fall into one of these buckets, and we'll get the semantics
    * wrong if someone tries to be more clever.
    */
   assert(count == 1 || count == INT32_MAX);
   if (count == 1)
      WakeByAddressSingle(addr);
   else
      WakeByAddressAll(addr);
   return count;
}

int futex_wait(uint32_t *addr, int32_t value, const struct timespec *timeout)
{
   DWORD timeout_ms = INFINITE;
   if (timeout != NULL) {
      struct timespec tsnow;
      timespec_get(&tsnow, TIME_MONOTONIC);

      timeout_ms = (timeout->tv_sec - tsnow.tv_sec) * 1000 +
                   (timeout->tv_nsec - tsnow.tv_nsec) / 1000000;
   }

   if (WaitOnAddress(addr, &value, sizeof(value), timeout_ms))
      return 0;
   return GetLastError() == ERROR_TIMEOUT ? ETIMEDOUT : -1;
}

#else
#error UTIL_FUTEX_SUPPORTED is not implemented but the header told it is supported on this platform
#endif

#endif /* UTIL_FUTEX_SUPPORTED */
