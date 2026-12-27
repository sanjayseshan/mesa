/*
 * Copyright 2020 Lag Free Games, LLC
 * Copyright 2022 Yonggang Luo
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include "rwlock.h"
#if defined(NVX_XP_WIN32_SHIMS)
#include "../c11/impl/nvx_win32_xp.h"
#endif

#if defined(_WIN32) && !defined(HAVE_PTHREAD)
#include <windows.h>
#if !defined(NVX_XP_WIN32_SHIMS)
static_assert(sizeof(struct u_rwlock) == sizeof(SRWLOCK),
   "struct u_rwlock should have equal size with SRWLOCK");
#endif
#endif

int u_rwlock_init(struct u_rwlock *rwlock)
{
#if defined(_WIN32) && !defined(HAVE_PTHREAD)
#if defined(NVX_XP_WIN32_SHIMS)
   nvx_xp_rwlock_state *state = (nvx_xp_rwlock_state *)calloc(1, sizeof(*state));
   if (!state)
      return -1;
   InitializeCriticalSection(&state->guard);
   /* Semaphores are created only while a thread waits: most locks are never
    * contended, and native SRW locks hold no handle. */
   rwlock->rwlock.Ptr = state;
#else
   InitializeSRWLock((PSRWLOCK)(&rwlock->rwlock));
#endif
   return 0;
#else
   return pthread_rwlock_init(&rwlock->rwlock, NULL);
#endif
}

int u_rwlock_destroy(struct u_rwlock *rwlock)
{
#if defined(_WIN32) && !defined(HAVE_PTHREAD)
#if defined(NVX_XP_WIN32_SHIMS)
   nvx_xp_rwlock_state *state = (nvx_xp_rwlock_state *)rwlock->rwlock.Ptr;
   if (state) {
      /* Win9x can treat handle value 0 as a real handle: never close an
       * empty slot. */
      if (state->readers_done)
         CloseHandle(state->readers_done);
      if (state->writers_done)
         CloseHandle(state->writers_done);
      DeleteCriticalSection(&state->guard);
      free(state);
      rwlock->rwlock.Ptr = NULL;
   }
#endif
   return 0;
#else
   return pthread_rwlock_destroy(&rwlock->rwlock);
#endif
}

int u_rwlock_rdlock(struct u_rwlock *rwlock)
{
#if defined(_WIN32) && !defined(HAVE_PTHREAD)
#if defined(NVX_XP_WIN32_SHIMS)
   nvx_xp_rwlock_rdlock(&rwlock->rwlock.Ptr);
#else
   AcquireSRWLockShared((PSRWLOCK)&rwlock->rwlock);
#endif
   return 0;
#else
   return pthread_rwlock_rdlock(&rwlock->rwlock);
#endif
}

int u_rwlock_rdunlock(struct u_rwlock *rwlock)
{
#if defined(_WIN32) && !defined(HAVE_PTHREAD)
#if defined(NVX_XP_WIN32_SHIMS)
   nvx_xp_rwlock_rdunlock(&rwlock->rwlock.Ptr);
#else
   ReleaseSRWLockShared((PSRWLOCK)&rwlock->rwlock);
#endif
   return 0;
#else
   return pthread_rwlock_unlock(&rwlock->rwlock);
#endif
}

int u_rwlock_wrlock(struct u_rwlock *rwlock)
{
#if defined(_WIN32) && !defined(HAVE_PTHREAD)
#if defined(NVX_XP_WIN32_SHIMS)
   nvx_xp_rwlock_wrlock(&rwlock->rwlock.Ptr);
#else
   AcquireSRWLockExclusive((PSRWLOCK)&rwlock->rwlock);
#endif
   return 0;
#else
   return pthread_rwlock_wrlock(&rwlock->rwlock);
#endif
}

int u_rwlock_wrunlock(struct u_rwlock *rwlock)
{
#if defined(_WIN32) && !defined(HAVE_PTHREAD)
#if defined(NVX_XP_WIN32_SHIMS)
   nvx_xp_rwlock_wrunlock(&rwlock->rwlock.Ptr);
#else
   ReleaseSRWLockExclusive((PSRWLOCK)&rwlock->rwlock);
#endif
   return 0;
#else
   return pthread_rwlock_unlock(&rwlock->rwlock);
#endif
}
