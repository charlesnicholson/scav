#include "layout/memo.h"

#include "scav_cold.h"
#include "scav_int.h"
#include "scav_pod_vector.h"
#include "scav_thread.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>

namespace scav {

namespace {

uint64_t hash_step(uint64_t h, uint64_t w) {
  h = (h ^ w) * UINT64_C(0x9E37'79B9'7F4A'7C15);
  return h ^ (h >> 29U);
}

uint64_t fingerprint_step(uint64_t h, uint64_t w) {
  h = (h ^ w) * UINT64_C(0xC2B2'AE3D'27D4'EB4F);
  return h ^ (h >> 32U);
}

// Mixes eight-word blocks into four lanes, two words per lane, then folds the lanes and
// the tail into the hash; FINGERPRINT adds four lanes by `fingerprint_step`.
template <bool FINGERPRINT>
MemoDigest lane_digest(uint32_t const *key, size_t len) {
  std::array<uint64_t, 4> lane{ 1, 2, 3, 4 };
  std::array<uint64_t, 4> fingerprint_lane{ 5, 6, 7, 8 };
  size_t const n{ len };
  size_t i{ 0 };
  for (; (i + 8) <= n; i += 8) {
    for (size_t l = 0; l < lane.size(); ++l) {
      uint64_t const w{ (uint64_t{ key[i + (2 * l)] } << 32U) | key[i + (2 * l) + 1] };
      lane[l] = hash_step(lane[l], w);
      if constexpr (FINGERPRINT) {
        fingerprint_lane[l] = fingerprint_step(fingerprint_lane[l], w);
      }
    }
  }
  MemoDigest d{ .hash = n, .fingerprint = n };
  for (size_t l = 0; l < lane.size(); ++l) {
    d.hash = hash_step(d.hash, lane[l]);
    if constexpr (FINGERPRINT) {
      d.fingerprint = fingerprint_step(d.fingerprint, fingerprint_lane[l]);
    }
  }
  for (; i < n; ++i) {
    d.hash = hash_step(d.hash, key[i]);
    if constexpr (FINGERPRINT) { d.fingerprint = fingerprint_step(d.fingerprint, key[i]); }
  }
  return d;
}

}  // namespace

uint64_t memo_hash(PodVector<uint32_t> const &key) {
  return memo_hash(key.data(), key.size());
}

uint64_t memo_hash(uint32_t const *key, size_t len) {
  return lane_digest<false>(key, len).hash;
}

MemoDigest memo_digest(PodVector<uint32_t> const &key) {
  return lane_digest<true>(key.data(), key.size());
}

namespace {

struct Registry {
  Mutex lock;
  PodVector<Memo *> memos;
  uint32_t open{ 0 };  // live `MemoRun`s
  uint32_t serial{ 0 };
};

// Never destroyed; memos on pool threads deregister after static destruction.
SCAV_COLD Registry &registry() {
  static Registry *const INSTANCE{ new Registry };
  return *INSTANCE;
}

}  // namespace

#ifdef SCAV_TESTING
namespace {

void collision_abort(char const *name) {
  (void)std::fprintf(stderr,
                     "scav: memo \"%s\": two keys share a hash and fingerprint\n",
                     name);
  std::abort();
}

std::atomic<MemoCollision> on_collision{ collision_abort };

}  // namespace

void memo_test_on_collision(MemoCollision f) {
  on_collision = (f != nullptr) ? f : collision_abort;
}
#endif

Memo::Memo([[maybe_unused]] char const *name, size_t words, MemoDigestFn digest)
    : budget(words),
      digest_of(digest)
#ifdef SCAV_TESTING
      ,
      memo_name(name)
#endif
{
  Registry &r{ registry() };
  ScopedLock const held{ r.lock };
  r.memos.push_back(this);
}

Memo::~Memo() {
  Registry &r{ registry() };
  ScopedLock const held{ r.lock };
  for (size_t k = 0; k < r.memos.size(); ++k) {
    if (r.memos[k] == this) {
      r.memos[k] = r.memos.back();
      r.memos.pop_back();
      break;
    }
  }
}

void Memo::release() {
  PodVector<int32_t>{}.swap(values);
  PodVector<Slot>{}.swap(slots);
#ifdef SCAV_TESTING
  PodVector<uint32_t>{}.swap(keys);
#endif
  used = 0;
}

size_t Memo::held() const {
  size_t words{ values.capacity() + (slots.capacity() * SLOT_WORDS) };
#ifdef SCAV_TESTING
  words += keys.capacity();
#endif
  return words;
}

SCAV_COLD uint32_t memo_serial() {
  Registry &r{ registry() };
  ScopedLock const held{ r.lock };
  if (++r.serial == 0) { ++r.serial; }
  return r.serial;
}

uint32_t memo_profile(scav_profile const &p) {
  struct Entry {
    scav_profile p;
    uint32_t word;
  };
  thread_local std::array<Entry, 8> seen{};
  thread_local uint32_t next{ 0 };
  for (Entry const &e : seen) {
    if ((e.word != 0) && (std::memcmp(&e.p, &p, sizeof(scav_profile)) == 0)) {
      return e.word;
    }
  }
  Entry &e{ seen[next] };
  next = (next + 1) % seen.size();
  e = { .p = p, .word = memo_serial() };
  return e.word;
}

MemoRun::MemoRun() {
  Registry &r{ registry() };
  ScopedLock const held{ r.lock };
  ++r.open;
}

MemoRun::~MemoRun() {
  Registry &r{ registry() };
  ScopedLock const held{ r.lock };
  if (--r.open != 0) { return; }
  for (Memo *const m : r.memos) { m->release(); }
}

// The slot holding the key with `hash` and `fingerprint`, or the empty slot it goes in;
// the table is at most half full. Test builds report a match whose stored key differs.
Memo::Slot &Memo::slot_of(uint64_t hash,
                          uint64_t fingerprint,
                          [[maybe_unused]] PodVector<uint32_t> const &key) {
  size_t const mask{ slots.size() - 1 };
  for (size_t at = static_cast<size_t>(hash) & mask;; at = (at + 1) & mask) {
    Slot &slot{ slots[at] };
    if (slot.fingerprint == 0) { return slot; }
    if ((slot.hash != hash) || (slot.fingerprint != fingerprint)) { continue; }
#ifdef SCAV_TESTING
    if ((slot.key_len != key.size()) ||
        (std::memcmp(keys.data() + slot.key_off,
                     key.data(),
                     key.size() * sizeof(uint32_t)) != 0)) {
      on_collision.load()(memo_name);
      continue;
    }
#endif
    return slot;
  }
}

// Doubles the slots (at least 1024) and reinserts every entry by its stored hash.
void Memo::grow() {
  PodVector<Slot> old;
  old.swap(slots);
  slots.assign(imax(old.size() * 2, size_t{ 1024 }), Slot{});
  size_t const mask{ slots.size() - 1 };
  for (Slot const &slot : old) {
    if (slot.fingerprint == 0) { continue; }
    size_t at{ static_cast<size_t>(slot.hash) & mask };
    while (slots[at].fingerprint != 0) { at = (at + 1) & mask; }
    slots[at] = slot;
  }
}

bool Memo::find(PodVector<uint32_t> const &key, int32_t const *&at, uint32_t &len) {
  if (slots.empty() || key.empty()) { return false; }
  MemoDigest const d{ digest_of(key) };
  Slot const &slot{ slot_of(d.hash, d.fingerprint | 1U, key) };
  if (slot.fingerprint == 0) { return false; }
  at = values.data() + slot.value_off;
  len = slot.value_len;
  return true;
}

KeyIndex::KeyIndex(KeyIndex &&) noexcept = default;
KeyIndex &KeyIndex::operator=(KeyIndex &&) noexcept = default;
KeyIndex::~KeyIndex() = default;
static_assert(std::is_nothrow_move_constructible_v<KeyIndex> &&
              std::is_nothrow_move_assignable_v<KeyIndex>);

size_t KeyIndex::slot_of(uint32_t const *key, uint32_t len, uint64_t hash) const {
  size_t const mask{ slots.size() - 1 };
  uint32_t const check{ static_cast<uint32_t>(hash >> 32U) };
  for (size_t at = check & mask;; at = (at + 1) & mask) {
    Slot const &slot{ slots[at] };
    if (slot.entry == 0) { return at; }
    if (slot.check != check) { continue; }
    Entry const &e{ entries[slot.entry - 1] };
    if ((e.len == len) &&
        ((len == 0) ||
         (std::memcmp(keys.data() + e.off, key, size_t{ len } * sizeof(uint32_t)) == 0))) {
      return at;
    }
  }
}

uint32_t KeyIndex::find(uint32_t const *key, uint32_t len, uint64_t hash) const {
  if (slots.empty()) { return INVALID; }
  uint32_t const entry{ slots[slot_of(key, len, hash)].entry };
  return (entry == 0) ? INVALID : (entry - 1);
}

// Doubles the slots (at least 64) and reinserts every slot at its check word.
void KeyIndex::grow() {
  PodVector<Slot> old;
  old.swap(slots);
  slots.assign(imax(old.size() * 2, size_t{ 64 }), Slot{});
  size_t const mask{ slots.size() - 1 };
  for (Slot const &slot : old) {
    if (slot.entry == 0) { continue; }
    size_t at{ slot.check & mask };
    while (slots[at].entry != 0) { at = (at + 1) & mask; }
    slots[at] = slot;
  }
}

uint32_t KeyIndex::insert(uint32_t const *key, uint32_t len, uint64_t hash) {
  constexpr size_t LIMIT{ size_t{ UINT32_MAX } - 1 };
  if (((keys.size() + len) > LIMIT) || (entries.size() >= LIMIT)) { return INVALID; }
  if (((entries.size() + 1) * 2) > slots.size()) { grow(); }
  uint32_t const n{ static_cast<uint32_t>(entries.size()) };
  slots[slot_of(key, len, hash)] = { .check = static_cast<uint32_t>(hash >> 32U),
                                     .entry = n + 1 };
  entries.push_back({ .off = static_cast<uint32_t>(keys.size()), .len = len });
  keys.insert(keys.end(), key, key + len);
  return n;
}

void Memo::insert(PodVector<uint32_t> const &key, PodVector<int32_t> const &value) {
  if (key.empty()) { return; }
  size_t held{ values.size() + value.size() + ((size_t{ used } + 1) * 2 * SLOT_WORDS) };
#ifdef SCAV_TESTING
  held += keys.size() + key.size();
#endif
  if (held > budget) {
    values.clear();
    slots.assign(slots.size(), Slot{});
#ifdef SCAV_TESTING
    keys.clear();
#endif
    used = 0;
  }
  if (((size_t{ used } + 1) * 2) > slots.size()) { grow(); }
  MemoDigest const d{ digest_of(key) };
  uint64_t const hash{ d.hash };
  uint64_t const fingerprint{ d.fingerprint | 1U };
  slot_of(hash, fingerprint, key) = {
    .hash = hash,
    .fingerprint = fingerprint,
    .value_off = static_cast<uint32_t>(values.size()),
    .value_len = static_cast<uint32_t>(value.size()),
#ifdef SCAV_TESTING
    .key_off = static_cast<uint32_t>(keys.size()),
    .key_len = static_cast<uint32_t>(key.size()),
#endif
  };
  values.insert(values.end(), value.begin(), value.end());
#ifdef SCAV_TESTING
  keys.insert(keys.end(), key.begin(), key.end());
#endif
  ++used;
}

}  // namespace scav
