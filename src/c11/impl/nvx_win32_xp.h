/* XP compatibility shim for Mesa's Win32 condition-variable users. */
#ifndef NVX_WIN32_XP_H
#define NVX_WIN32_XP_H

#include <windows.h>
#include <limits.h>
#include <stdlib.h>

typedef struct nvx_xp_condition_state {
   CRITICAL_SECTION guard;
   HANDLE semaphore;
   LONG waiters;
   LONG wakeups;
} nvx_xp_condition_state;

static inline nvx_xp_condition_state *
nvx_xp_condition_get(PCONDITION_VARIABLE cond)
{
   return (nvx_xp_condition_state *)cond->Ptr;
}

static inline BOOL
nvx_xp_condition_init(PCONDITION_VARIABLE cond)
{
   nvx_xp_condition_state *state =
      (nvx_xp_condition_state *)calloc(1, sizeof(*state));
   if (!state)
      return FALSE;
   /* The semaphore exists only while somebody waits. Native condition
    * variables hold no handle, so callers may never destroy them; a handle
    * per object leaked until Win98's handle table overflowed. */
   InitializeCriticalSection(&state->guard);
   cond->Ptr = state;
   return TRUE;
}

static inline void
nvx_xp_condition_destroy(PCONDITION_VARIABLE cond)
{
   nvx_xp_condition_state *state = nvx_xp_condition_get(cond);
   if (!state)
      return;
   if (state->semaphore)
      CloseHandle(state->semaphore);
   DeleteCriticalSection(&state->guard);
   free(state);
   cond->Ptr = NULL;
}

static inline void
nvx_xp_condition_wake(PCONDITION_VARIABLE cond, BOOL broadcast)
{
   nvx_xp_condition_state *state = nvx_xp_condition_get(cond);
   LONG release_count = 0;
   if (!state)
      return;
   EnterCriticalSection(&state->guard);
   if (broadcast)
      release_count = state->waiters - state->wakeups;
   else if (state->waiters > state->wakeups)
      release_count = 1;
   if (release_count > 0 &&
       ReleaseSemaphore(state->semaphore, release_count, NULL))
      state->wakeups += release_count;
   LeaveCriticalSection(&state->guard);
}

static inline BOOL
nvx_xp_condition_wait(PCONDITION_VARIABLE cond, PCRITICAL_SECTION mutex,
                      DWORD timeout)
{
   nvx_xp_condition_state *state = nvx_xp_condition_get(cond);
   DWORD result;
   if (!state)
      return FALSE;
   EnterCriticalSection(&state->guard);
   if (!state->semaphore)
      state->semaphore = CreateSemaphore(NULL, 0, LONG_MAX, NULL);
   if (!state->semaphore) {
      LeaveCriticalSection(&state->guard);
      return FALSE;
   }
   state->waiters++;
   LeaveCriticalSection(mutex);
   LeaveCriticalSection(&state->guard);

   /* Condition variables may wake spuriously: bound an infinite wait so a
    * lost signal cannot leave a queued job with every worker asleep. */
   const BOOL sliced = timeout == INFINITE;
   result = WaitForSingleObject(state->semaphore, sliced ? 200 : timeout);
   EnterCriticalSection(&state->guard);
   if (result == WAIT_OBJECT_0) {
      if (state->wakeups > 0)
         state->wakeups--;
      state->waiters--;
   } else {
      state->waiters--;
      if (state->wakeups > 0 &&
          WaitForSingleObject(state->semaphore, 0) == WAIT_OBJECT_0) {
         if (state->waiters > 0)
            ReleaseSemaphore(state->semaphore, 1, NULL);
         else
            state->wakeups--;
      }
   }
   if (state->waiters == 0) {
      CloseHandle(state->semaphore);
      state->semaphore = NULL;
      state->wakeups = 0;
   }
   LeaveCriticalSection(&state->guard);
   EnterCriticalSection(mutex);
   return result == WAIT_OBJECT_0 || (sliced && result == WAIT_TIMEOUT);
}

typedef struct nvx_xp_rwlock_state {
   CRITICAL_SECTION guard;
   HANDLE readers_done;
   HANDLE writers_done;
   LONG active_readers;
   LONG waiting_readers;
   LONG waiting_writers;
   BOOL writer_active;
} nvx_xp_rwlock_state;

static inline nvx_xp_rwlock_state *
nvx_xp_rwlock_get(void **slot)
{
   return (nvx_xp_rwlock_state *)*slot;
}

static inline void
nvx_xp_rwlock_rdlock(void **slot)
{
   nvx_xp_rwlock_state *state = nvx_xp_rwlock_get(slot);
   EnterCriticalSection(&state->guard);
   while (state->writer_active || state->waiting_writers > 0) {
      if (!state->readers_done)
         state->readers_done = CreateSemaphore(NULL, 0, LONG_MAX, NULL);
      state->waiting_readers++;
      LeaveCriticalSection(&state->guard);
      if (state->readers_done)
         WaitForSingleObject(state->readers_done, INFINITE);
      else
         Sleep(1);
      EnterCriticalSection(&state->guard);
      if (--state->waiting_readers == 0 && state->readers_done) {
         CloseHandle(state->readers_done);
         state->readers_done = NULL;
      }
   }
   state->active_readers++;
   LeaveCriticalSection(&state->guard);
}

static inline void
nvx_xp_rwlock_rdunlock(void **slot)
{
   nvx_xp_rwlock_state *state = nvx_xp_rwlock_get(slot);
   EnterCriticalSection(&state->guard);
   if (--state->active_readers == 0 && state->waiting_writers > 0)
      ReleaseSemaphore(state->writers_done, 1, NULL);
   LeaveCriticalSection(&state->guard);
}

static inline void
nvx_xp_rwlock_wrlock(void **slot)
{
   nvx_xp_rwlock_state *state = nvx_xp_rwlock_get(slot);
   EnterCriticalSection(&state->guard);
   state->waiting_writers++;
   while (state->writer_active || state->active_readers > 0) {
      if (!state->writers_done)
         state->writers_done = CreateSemaphore(NULL, 0, LONG_MAX, NULL);
      LeaveCriticalSection(&state->guard);
      if (state->writers_done)
         WaitForSingleObject(state->writers_done, INFINITE);
      else
         Sleep(1);
      EnterCriticalSection(&state->guard);
   }
   if (--state->waiting_writers == 0 && state->writers_done) {
      CloseHandle(state->writers_done);
      state->writers_done = NULL;
   }
   state->writer_active = TRUE;
   LeaveCriticalSection(&state->guard);
}

static inline void
nvx_xp_rwlock_wrunlock(void **slot)
{
   nvx_xp_rwlock_state *state = nvx_xp_rwlock_get(slot);
   EnterCriticalSection(&state->guard);
   state->writer_active = FALSE;
   if (state->waiting_writers > 0)
      ReleaseSemaphore(state->writers_done, 1, NULL);
   else if (state->waiting_readers > 0)
      ReleaseSemaphore(state->readers_done, state->waiting_readers, NULL);
   LeaveCriticalSection(&state->guard);
}

#endif
