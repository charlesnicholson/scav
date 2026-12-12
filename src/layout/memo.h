#ifndef SCAV_LAYOUT_MEMO_H_INCLUDED
#define SCAV_LAYOUT_MEMO_H_INCLUDED

// A hash table from word keys to word values, the values in one arena. A slot holds its
// key's hash and fingerprint; test builds also keep the key and check each match.

#include "scav/scav_layout.h"
#include "scav_pod_vector.h"

#include <cstdint>

namespace scav {

// A process-unique word, never 0.
uint32_t memo_serial();

// Key word for `p`: a `memo_serial` cached per thread for its last 8 distinct profiles.
// A word names one profile.
uint32_t memo_profile(scav_profile const &p);

uint64_t memo_hash(PodVector<uint32_t> const &key);
uint64_t memo_hash(uint32_t const *key, size_t len);  // the same over `key[0..len)`

// A key's probe hash, and a fingerprint independent of it.
struct MemoDigest {
  uint64_t hash;
  uint64_t fingerprint;
};

// Any probe hash is correct, a constant one included; a memo takes two keys with equal
// hash and fingerprint as one key.
using MemoDigestFn = MemoDigest (*)(PodVector<uint32_t> const &key);
MemoDigest memo_digest(PodVector<uint32_t> const &key);  // `memo_hash` and a fingerprint

#ifdef SCAV_TESTING
// Called with a memo's name when two of its keys share a hash and fingerprint; returns the
// handler it replaces. Null reports nothing.
using MemoCollision = void (*)(char const *name);
MemoCollision memo_test_on_collision(MemoCollision f);
#endif

// An open-addressed index numbering word-string keys 0, 1, 2, ... in insertion order; keys
// sit back to back in one arena, slots at their hash's high word, and a hit compares all.
class KeyIndex {
 public:
  KeyIndex() = default;
  KeyIndex(KeyIndex const &) = default;
  KeyIndex &operator=(KeyIndex const &) = default;
  KeyIndex(KeyIndex &&) noexcept;  // moves and the destructor are out of line
  KeyIndex &operator=(KeyIndex &&) noexcept;
  ~KeyIndex();

  // The number of `key[0..len)`, or INVALID; `hash` is the hash it was stored under.
  [[nodiscard]] uint32_t find(uint32_t const *key, uint32_t len, uint64_t hash) const;

  // Numbers the absent `key[0..len)`; INVALID when the arena cannot hold it.
  uint32_t insert(uint32_t const *key, uint32_t len, uint64_t hash);

  [[nodiscard]] uint32_t size() const { return static_cast<uint32_t>(entries.size()); }

  // Bytes the arena, entries and slots hold.
  [[nodiscard]] size_t bytes() const {
    return (keys.capacity() * sizeof(uint32_t)) + (entries.capacity() * sizeof(Entry)) +
           (slots.capacity() * sizeof(Slot));
  }

 private:
  struct Slot {
    uint32_t check;  // the hash's high word
    uint32_t entry;  // 0 for an empty slot, else the key's number plus 1
  };
  struct Entry {
    uint32_t off, len;  // -> keys
  };
  static_assert(sizeof(Slot) == 8);
  static_assert(sizeof(Entry) == 8);

  // The slot holding the key, or the empty slot it goes in.
  [[nodiscard]] size_t slot_of(uint32_t const *key, uint32_t len, uint64_t hash) const;
  void grow();

  PodVector<uint32_t> keys;
  PodVector<Entry> entries;
  PodVector<Slot> slots;  // a power of two, at most half full
};

class Memo {
  struct Slot {
    uint64_t hash;
    uint64_t fingerprint;           // odd in a full slot, 0 in an empty one
    uint32_t value_off, value_len;  // -> values
#ifdef SCAV_TESTING
    uint32_t key_off, key_len;  // -> keys
#endif
  };
#ifdef SCAV_TESTING
  static_assert(sizeof(Slot) == 32);
#else
  static_assert(sizeof(Slot) == 24);
#endif

 public:
  // Words in a slot. An entry holds two slots, the table being at most half full, its
  // value and, in test builds, its key.
  static constexpr size_t SLOT_WORDS{ sizeof(Slot) / sizeof(uint32_t) };

  // `words` caps the words its entries hold; an insert past the cap empties the table
  // first.
  Memo(char const *name, size_t words, MemoDigestFn digest = memo_digest);
  ~Memo();
  Memo(Memo const &) = delete;
  Memo &operator=(Memo const &) = delete;

  // True when `key` is stored; `at` and `len` then give its value (`len` may be 0),
  // valid until the next `insert`.
  [[nodiscard]] bool find(PodVector<uint32_t> const &key,
                          int32_t const *&at,
                          uint32_t &len);

  // Stores `value` under `key`, which must not be present.
  void insert(PodVector<uint32_t> const &key, PodVector<int32_t> const &value);

  // Drops every entry and frees the arenas and slots.
  void release();

  // Capacity of the arenas and slots, in words.
  [[nodiscard]] size_t held() const;

 private:
  Slot &slot_of(uint64_t hash, uint64_t fingerprint, PodVector<uint32_t> const &key);
  void grow();

  size_t budget;
  MemoDigestFn digest_of;
  PodVector<int32_t> values;
  PodVector<Slot> slots;
  uint32_t used{ 0 };
#ifdef SCAV_TESTING
  char const *memo_name;
  PodVector<uint32_t> keys;
#endif
};

// Held for the length of a layout. When the last open run ends, every memo in the
// process releases its storage, under the lock `MemoRun()` takes.
class MemoRun {
 public:
  MemoRun();
  ~MemoRun();
  MemoRun(MemoRun const &) = delete;
  MemoRun &operator=(MemoRun const &) = delete;
};

}  // namespace scav

#endif  // SCAV_LAYOUT_MEMO_H_INCLUDED
