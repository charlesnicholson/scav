#include "scav_thread.h"

#ifdef SCAV_TESTING
#  include "scav_rnd.h"
#endif

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#ifdef SCAV_TESTING
#  include <atomic>
#endif

#include <cstdint>
#include <vector>

namespace scav {

#ifdef SCAV_TESTING
void thread_test_spawn_limit(uint32_t limit);
void thread_test_delay_seed(uint64_t seed);
uint32_t thread_test_participants();
#endif

namespace {

#ifdef SCAV_TESTING
// Relaxed: a parked worker reads them as a test sets them; none orders other memory.
std::atomic<uint32_t> test_spawn_limit{ 0 };
std::atomic<uint64_t> test_delay_seed{ 0 };
std::atomic<uint32_t> test_epoch{ 1 };
std::atomic<uint32_t> test_participants{ 0 };
thread_local uint32_t t_epoch{ 0 };  // the epoch this thread last counted itself in

void count_participant() {
  uint32_t const epoch{ test_epoch.load(std::memory_order_relaxed) };
  if (t_epoch == epoch) { return; }
  t_epoch = epoch;
  test_participants.fetch_add(1U, std::memory_order_relaxed);
}

// Both counts come from `rnd` at the shard's position, so one shard waits the
// same amount every run and only the interleaving of the workers moves.
void delay(uint32_t shard) {
  uint64_t const seed{ test_delay_seed.load(std::memory_order_relaxed) };
  if (seed == 0) { return; }
  uint64_t const yields{ rnd(seed, 0, shard, 0) % 64U };
  for (uint64_t i{ 0 }; i < yields; ++i) { SwitchToThread(); }
  uint64_t const spins{ rnd(seed, 1, shard, 0) % 4096U };
  uint32_t volatile sink{ 0 };
  for (uint64_t i{ 0 }; i < spins; ++i) { sink = sink + 1U; }
}
#endif

// One call's shards, on the caller's stack. The caller returns only once `done`
// reaches `shards`, so no thread holds a job past its lifetime.
struct Job {
  ShardFn fn;
  void *ctx;
  uint32_t shards;
  uint32_t depth;      // one past the depth of the shard that pushed it
  uint32_t next{ 0 };  // the lowest shard nobody has claimed; under `mu`
  uint32_t done{ 0 };  // under `mu`
};

// One pool for the process, created by the first call with work for it. Every
// thread, worker or caller, takes the next unclaimed shard of an open job.
struct Pool {
  SRWLOCK mu;
  CONDITION_VARIABLE cv;    // a job was pushed, or a job's last shard finished
  std::vector<Job *> open;  // jobs with a shard still unclaimed, oldest first
  uint32_t cores{ 1 };      // thread_concurrency() when the pool was created
  uint32_t workers{ 0 };    // started; under `mu`
  uint32_t active{ 0 };     // seats below this claim shards; under `mu`
};

Pool *g_pool{ nullptr };
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

// The depth of the job whose shard this thread is running, 0 outside one.
thread_local uint32_t t_depth{ 0 };

// The deepest open job at `floor` or deeper, the oldest of equals.
Job *pick(Pool &p, uint32_t floor) {
  Job *best{ nullptr };
  for (Job *const j : p.open) {
    if ((j->depth >= floor) && ((best == nullptr) || (j->depth > best->depth))) {
      best = j;
    }
  }
  return best;
}

// Claims `j`'s next shard and runs it with the lock released. The lock is
// held on entry and on return.
void run_next(Pool &p, Job &j) {
  uint32_t const shard{ j.next++ };
  if (j.next == j.shards) {
    for (uint32_t k = 0; k < p.open.size(); ++k) {
      if (p.open[k] == &j) {
        p.open.erase(p.open.begin() + k);
        break;
      }
    }
  }
  ReleaseSRWLockExclusive(&p.mu);
  uint32_t const was{ t_depth };
  t_depth = j.depth;
#ifdef SCAV_TESTING
  count_participant();
  delay(shard);
#endif
  j.fn(j.ctx, shard);
  t_depth = was;
  AcquireSRWLockExclusive(&p.mu);
  if (++j.done == j.shards) { WakeAllConditionVariable(&p.cv); }
}

struct Seat {
  Pool *pool;
  uint32_t index;
};

DWORD WINAPI worker_main(LPVOID arg) {
  Seat const seat{ *static_cast<Seat *>(arg) };
  delete static_cast<Seat *>(arg);
  Pool &p{ *seat.pool };
  AcquireSRWLockExclusive(&p.mu);
  for (;;) {
    Job *const j{ pick(p, 0) };
    bool benched{ seat.index >= p.active };
#ifdef SCAV_TESTING
    uint32_t const limit{ test_spawn_limit.load(std::memory_order_relaxed) };
    benched = benched || ((limit != 0) && (seat.index >= limit));
#endif
    if ((j == nullptr) || benched) {
      SleepConditionVariableSRW(&p.cv, &p.mu, INFINITE, 0);
      continue;
    }
    run_next(p, *j);
  }
}

// Creates the pool with no workers; it is never destroyed.
BOOL CALLBACK start_pool(PINIT_ONCE /*once*/, PVOID /*param*/, PVOID * /*context*/) {
  Pool *const p{ new Pool };
  InitializeSRWLock(&p->mu);
  InitializeConditionVariable(&p->cv);
  p->cores = thread_concurrency();
  g_pool = p;
  return TRUE;
}

// Starts workers until `p` has `want` or one fails to start, then lets the first
// `want` claim shards. Holds `p.mu`.
void set_active(Pool &p, uint32_t want) {
  while (p.workers < want) {
    auto *const seat{ new Seat{ .pool = &p, .index = p.workers } };
    HANDLE const handle{ CreateThread(nullptr, 0, worker_main, seat, 0, nullptr) };
    if (handle == nullptr) {
      delete seat;
      break;
    }
    CloseHandle(handle);
    ++p.workers;
  }
  p.active = (want < p.workers) ? want : p.workers;
}

}  // namespace

Mutex::Mutex() : impl(new SRWLOCK) { InitializeSRWLock(static_cast<SRWLOCK *>(impl)); }
Mutex::~Mutex() { delete static_cast<SRWLOCK *>(impl); }
void Mutex::lock() { AcquireSRWLockExclusive(static_cast<SRWLOCK *>(impl)); }
void Mutex::unlock() { ReleaseSRWLockExclusive(static_cast<SRWLOCK *>(impl)); }

ConditionVariable::ConditionVariable() : impl(new CONDITION_VARIABLE) {
  InitializeConditionVariable(static_cast<CONDITION_VARIABLE *>(impl));
}
ConditionVariable::~ConditionVariable() { delete static_cast<CONDITION_VARIABLE *>(impl); }
void ConditionVariable::wait(Mutex &held) {
  SleepConditionVariableSRW(static_cast<CONDITION_VARIABLE *>(impl),
                            static_cast<SRWLOCK *>(held.impl),
                            INFINITE,
                            0);
}
void ConditionVariable::notify_all() {
  WakeAllConditionVariable(static_cast<CONDITION_VARIABLE *>(impl));
}

namespace {

struct Started {
  HANDLE handle;
  void (*fn)(void *);
  void *ctx;
};

DWORD WINAPI thread_main(LPVOID arg) {
  Started const &s{ *static_cast<Started *>(arg) };
  s.fn(s.ctx);
  return 0;
}

}  // namespace

Thread::~Thread() { join(); }

bool Thread::start(void (*fn)(void *), void *ctx) {
  if (impl != nullptr) { return false; }
  auto *const s{ new Started{ .handle = nullptr, .fn = fn, .ctx = ctx } };
  s->handle = CreateThread(nullptr, 0, thread_main, s, 0, nullptr);
  if (s->handle == nullptr) {
    delete s;
    return false;
  }
  impl = s;
  return true;
}

void Thread::join() {
  if (impl == nullptr) { return; }
  auto *const s{ static_cast<Started *>(impl) };
  WaitForSingleObject(s->handle, INFINITE);
  CloseHandle(s->handle);
  delete s;
  impl = nullptr;
}

uint32_t thread_concurrency() {
  DWORD const active{ GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) };
  return (active > 1) ? static_cast<uint32_t>(active) : 1U;
}

void parallel_for(uint32_t shards, uint32_t threads, ShardFn fn, void *ctx) {
  if ((shards <= 1U) || (threads == 1U)) {
    run_stripe(shards, 1U, 0U, fn, ctx);
    return;
  }
  InitOnceExecuteOnce(&g_once, start_pool, nullptr, nullptr);
  Pool &p{ *g_pool };
  AcquireSRWLockExclusive(&p.mu);
  if (t_depth == 0U) {
    uint32_t const most{ ((threads == 0U) || (threads > p.cores)) ? p.cores : threads };
    set_active(p, most - 1U);
  }
  if (p.active == 0U) {
    ReleaseSRWLockExclusive(&p.mu);
    run_stripe(shards, 1U, 0U, fn, ctx);
    return;
  }

  // The caller runs its own job's shards first, then any job at least as deep as
  // its own, never a shallower one.
  Job j{ .fn = fn, .ctx = ctx, .shards = shards, .depth = t_depth + 1U };
  p.open.push_back(&j);
  WakeAllConditionVariable(&p.cv);
  while (j.done != j.shards) {
    Job *const k{ (j.next < j.shards) ? &j : pick(p, j.depth) };
    if (k == nullptr) {
      SleepConditionVariableSRW(&p.cv, &p.mu, INFINITE, 0);
      continue;
    }
    run_next(p, *k);
  }
  ReleaseSRWLockExclusive(&p.mu);
}

#ifdef SCAV_TESTING
void thread_test_spawn_limit(uint32_t limit) {
  test_spawn_limit.store(limit, std::memory_order_relaxed);
}
void thread_test_delay_seed(uint64_t seed) {
  test_delay_seed.store(seed, std::memory_order_relaxed);
}
uint32_t thread_test_participants() {
  test_epoch.fetch_add(1U, std::memory_order_relaxed);
  return test_participants.exchange(0U, std::memory_order_relaxed);
}
#endif

}  // namespace scav
