#include "scav_thread.h"

#ifdef SCAV_TESTING
#  include "scav_rnd.h"
#endif

#include <pthread.h>
#include <unistd.h>
#ifdef SCAV_TESTING
#  include <sched.h>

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
// Test hooks, set by tests and read by parked workers. Relaxed: none orders
// other memory.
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
  for (uint64_t i{ 0 }; i < yields; ++i) { sched_yield(); }
  uint64_t const spins{ rnd(seed, 1, shard, 0) % 4096U };
  uint32_t volatile sink{ 0 };
  for (uint64_t i{ 0 }; i < spins; ++i) { sink = sink + 1U; }
}
#endif

// One call's shards, on the stack of the thread that called: it returns only
// once `done` reaches `shards`, so no thread holds a job past its lifetime.
struct Job {
  ShardFn fn;
  void *ctx;
  uint32_t shards;
  uint32_t depth;      // one past the depth of the shard that pushed it
  uint32_t next{ 0 };  // the lowest shard nobody has claimed; under `mu`
  uint32_t done{ 0 };  // under `mu`
};

// One pool per process, created by the first call with work for it. Every
// thread, worker or caller, takes the next unclaimed shard of an open job.
struct Pool {
  pthread_mutex_t mu;
  pthread_cond_t cv;        // a job was pushed, or a job's last shard finished
  std::vector<Job *> open;  // jobs with a shard still unclaimed, oldest first
  uint32_t cores{ 1 };      // thread_concurrency() when the pool was created
  uint32_t workers{ 0 };    // started; under `mu`
  uint32_t active{ 0 };     // seats below this claim shards; under `mu`
};

Pool *g_pool{ nullptr };
pthread_once_t g_once = PTHREAD_ONCE_INIT;

// The depth of the job whose shard this thread is running, 0 outside one.
thread_local uint32_t t_depth{ 0 };

// The deepest open job at depth >= `floor`, oldest among equals; null when none.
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
  pthread_mutex_unlock(&p.mu);
  uint32_t const was{ t_depth };
  t_depth = j.depth;
#ifdef SCAV_TESTING
  count_participant();
  delay(shard);
#endif
  j.fn(j.ctx, shard);
  t_depth = was;
  pthread_mutex_lock(&p.mu);
  if (++j.done == j.shards) { pthread_cond_broadcast(&p.cv); }
}

struct Seat {
  Pool *pool;
  uint32_t index;
};

void *worker_main(void *arg) {
  Seat const seat{ *static_cast<Seat *>(arg) };
  delete static_cast<Seat *>(arg);
  Pool &p{ *seat.pool };
  pthread_mutex_lock(&p.mu);
  for (;;) {
    Job *const j{ pick(p, 0) };
    bool benched{ seat.index >= p.active };
#ifdef SCAV_TESTING
    uint32_t const limit{ test_spawn_limit.load(std::memory_order_relaxed) };
    benched = benched || ((limit != 0) && (seat.index >= limit));
#endif
    if ((j == nullptr) || benched) {
      pthread_cond_wait(&p.cv, &p.mu);
      continue;
    }
    run_next(p, *j);
  }
}

// Creates the pool with no workers; it is never destroyed.
void start_pool() {
  Pool *const p{ new Pool };
  pthread_mutex_init(&p->mu, nullptr);
  pthread_cond_init(&p->cv, nullptr);
  p->cores = thread_concurrency();
  g_pool = p;
}

// Starts detached workers until `p` has `want` or one fails to start, then lets the
// first `want` claim shards. Holds `p.mu`.
void set_active(Pool &p, uint32_t want) {
  while (p.workers < want) {
    auto *const seat{ new Seat{ .pool = &p, .index = p.workers } };
    pthread_t handle{};
    if (pthread_create(&handle, nullptr, worker_main, seat) != 0) {
      delete seat;
      break;
    }
    pthread_detach(handle);
    ++p.workers;
  }
  p.active = (want < p.workers) ? want : p.workers;
}

}  // namespace

Mutex::Mutex() : impl(new pthread_mutex_t) {
  pthread_mutex_init(static_cast<pthread_mutex_t *>(impl), nullptr);
}
Mutex::~Mutex() {
  pthread_mutex_destroy(static_cast<pthread_mutex_t *>(impl));
  delete static_cast<pthread_mutex_t *>(impl);
}
void Mutex::lock() { pthread_mutex_lock(static_cast<pthread_mutex_t *>(impl)); }
void Mutex::unlock() { pthread_mutex_unlock(static_cast<pthread_mutex_t *>(impl)); }

ConditionVariable::ConditionVariable() : impl(new pthread_cond_t) {
  pthread_cond_init(static_cast<pthread_cond_t *>(impl), nullptr);
}
ConditionVariable::~ConditionVariable() {
  pthread_cond_destroy(static_cast<pthread_cond_t *>(impl));
  delete static_cast<pthread_cond_t *>(impl);
}
void ConditionVariable::wait(Mutex &held) {
  pthread_cond_wait(static_cast<pthread_cond_t *>(impl),
                    static_cast<pthread_mutex_t *>(held.impl));
}
void ConditionVariable::notify_all() {
  pthread_cond_broadcast(static_cast<pthread_cond_t *>(impl));
}

namespace {

struct Started {
  pthread_t handle;
  void (*fn)(void *);
  void *ctx;
};

void *thread_main(void *arg) {
  Started const &s{ *static_cast<Started *>(arg) };
  s.fn(s.ctx);
  return nullptr;
}

}  // namespace

Thread::~Thread() { join(); }

bool Thread::start(void (*fn)(void *), void *ctx) {
  if (impl != nullptr) { return false; }
  auto *const s{ new Started{ .handle = {}, .fn = fn, .ctx = ctx } };
  if (pthread_create(&s->handle, nullptr, thread_main, s) != 0) {
    delete s;
    return false;
  }
  impl = s;
  return true;
}

void Thread::join() {
  if (impl == nullptr) { return; }
  auto *const s{ static_cast<Started *>(impl) };
  pthread_join(s->handle, nullptr);
  delete s;
  impl = nullptr;
}

uint32_t thread_concurrency() {
  int64_t const online{ sysconf(_SC_NPROCESSORS_ONLN) };
  return (online > 1) ? static_cast<uint32_t>(online) : 1U;
}

void parallel_for(uint32_t shards, uint32_t threads, ShardFn fn, void *ctx) {
  if ((shards <= 1U) || (threads == 1U)) {
    run_stripe(shards, 1U, 0U, fn, ctx);
    return;
  }
  pthread_once(&g_once, start_pool);
  Pool &p{ *g_pool };
  pthread_mutex_lock(&p.mu);
  if (t_depth == 0U) {
    uint32_t const most{ ((threads == 0U) || (threads > p.cores)) ? p.cores : threads };
    set_active(p, most - 1U);
  }
  if (p.active == 0U) {
    pthread_mutex_unlock(&p.mu);
    run_stripe(shards, 1U, 0U, fn, ctx);
    return;
  }

  // The caller runs its own job's shards first, then shards of open jobs at least
  // as deep as its own.
  Job j{ .fn = fn, .ctx = ctx, .shards = shards, .depth = t_depth + 1U };
  p.open.push_back(&j);
  pthread_cond_broadcast(&p.cv);
  while (j.done != j.shards) {
    Job *const k{ (j.next < j.shards) ? &j : pick(p, j.depth) };
    if (k == nullptr) {
      pthread_cond_wait(&p.cv, &p.mu);
      continue;
    }
    run_next(p, *k);
  }
  pthread_mutex_unlock(&p.mu);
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
