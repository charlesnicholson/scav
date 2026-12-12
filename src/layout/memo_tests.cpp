// The memo table on its own.

#include "layout/memo.h"

#include "doctest.h"
#include "scav_pod_vector.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

using namespace scav;

// One hash for every key, each with its own fingerprint.
MemoDigest one_hash(PodVector<uint32_t> const &key) {
  return { .hash = 7, .fingerprint = memo_digest(key).fingerprint };
}

MemoDigest colliding(PodVector<uint32_t> const & /*key*/) {
  return { .hash = 7, .fingerprint = 7 };
}

uint64_t fingerprint_of(PodVector<uint32_t> const &key) {
  return memo_digest(key).fingerprint;
}

// Aborts the test binary on a memo collision outside `RecordCollisions`.
void abort_on_collision(char const *name) {
  (void)std::fprintf(stderr,
                     "scav: memo \"%s\": two keys share a hash and fingerprint\n",
                     name);
  std::abort();
}

bool const ABORT_ON_COLLISION{ [] {
  memo_test_on_collision(abort_on_collision);
  return true;
}() };

uint32_t collisions{ 0 };
char const *collided{ nullptr };  // the name of the memo that last reported

void record_collision(char const *name) {
  ++collisions;
  collided = name;
}

// Counts reported collisions for its lifetime instead of aborting.
struct RecordCollisions {
  RecordCollisions() : before{ memo_test_on_collision(record_collision) } {
    collisions = 0;
    collided = nullptr;
  }
  ~RecordCollisions() { memo_test_on_collision(before); }
  RecordCollisions(RecordCollisions const &) = delete;
  RecordCollisions &operator=(RecordCollisions const &) = delete;
  MemoCollision before;
};

// `find`, with the value copied out.
bool lookup(Memo &m, PodVector<uint32_t> const &key, PodVector<int32_t> &value) {
  int32_t const *at{ nullptr };
  uint32_t len{ 0 };
  if (!m.find(key, at, len)) { return false; }
  value.assign(at, at + len);
  return true;
}

PodVector<int32_t> value_for(uint32_t i) {
  return { static_cast<int32_t>(i),
           -static_cast<int32_t>(i),
           static_cast<int32_t>(i * 3U) };
}

}  // namespace

TEST_CASE("memo: a key never stored is not found") {
  Memo m{ "test", 1024 };
  PodVector<int32_t> got;
  CHECK_FALSE(lookup(m, { 1, 2, 3 }, got));
  m.insert({ 1, 2, 3 }, { 9 });
  CHECK_FALSE(lookup(m, { 3, 2, 1 }, got));
}

TEST_CASE("memo: a value comes back exactly as it was stored") {
  Memo m{ "test", 1024 };
  m.insert({ 1, 2, 3 }, { -5, 0, 7, 1 << 30 });
  m.insert({ 4 }, { 11 });
  PodVector<int32_t> got;
  REQUIRE(lookup(m, { 1, 2, 3 }, got));
  CHECK(got == PodVector<int32_t>{ -5, 0, 7, 1 << 30 });
  REQUIRE(lookup(m, { 4 }, got));
  CHECK(got == PodVector<int32_t>{ 11 });
}

TEST_CASE("memo: keys differing in one word or in length are different keys") {
  Memo m{ "test", 1024 };
  m.insert({ 1, 2, 3 }, { 1 });
  PodVector<int32_t> got;
  CHECK_FALSE(lookup(m, { 1, 2, 4 }, got));
  CHECK_FALSE(lookup(m, { 1, 2 }, got));
  CHECK_FALSE(lookup(m, { 1, 2, 3, 0 }, got));
  CHECK_FALSE(lookup(m, { 0, 1, 2, 3 }, got));
  REQUIRE(lookup(m, { 1, 2, 3 }, got));
  CHECK(got == PodVector<int32_t>{ 1 });
}

TEST_CASE("memo: every key sharing one hash, each is found by its fingerprint") {
  // One hash for every key: each lookup walks one probe run, through several doublings.
  RecordCollisions const record;
  Memo m{ "test", size_t{ 1 } << 20, one_hash };
  constexpr uint32_t N{ 3000 };
  for (uint32_t i = 0; i < N; ++i) { m.insert({ i, i ^ 0x5555U }, value_for(i)); }
  bool all{ true };
  PodVector<int32_t> got;
  for (uint32_t i = 0; i < N; ++i) {
    all = all && lookup(m, { i, i ^ 0x5555U }, got) && (got == value_for(i));
  }
  CHECK(all);
  CHECK_FALSE(lookup(m, { N, N ^ 0x5555U }, got));
  CHECK(collisions == 0);
}

TEST_CASE("memo: two keys sharing a hash and fingerprint fail the key check, by name") {
  RecordCollisions const record;
  Memo m{ "forced", 1024, colliding };
  m.insert({ 1, 2 }, { 10 });
  PodVector<int32_t> got;
  CHECK_FALSE(lookup(m, { 3, 4 }, got));
  CHECK(collisions == 1);
  REQUIRE(collided != nullptr);
  REQUIRE(collided != nullptr);
  CHECK(std::strcmp(collided, "forced") == 0);
  // Past the check the probe goes on, so each key still finds its own value.
  m.insert({ 3, 4 }, { 20 });
  REQUIRE(lookup(m, { 1, 2 }, got));
  CHECK(got == PodVector<int32_t>{ 10 });
  REQUIRE(lookup(m, { 3, 4 }, got));
  CHECK(got == PodVector<int32_t>{ 20 });
  CHECK(collisions == 3);
}

TEST_CASE(
    "memo: two keys colliding in memo_hash differ in fingerprint and are both kept") {
  // Lane 0 reads words 0-1 of each eight-word block; key b's block 2 cancels its block 1.
  auto const step = [](uint64_t h, uint64_t w) {
    h = (h ^ w) * UINT64_C(0x9E37'79B9'7F4A'7C15);
    return h ^ (h >> 29U);
  };
  uint64_t const d{ step(1, 0) ^ step(1, 1) };
  PodVector<uint32_t> const a(16, 0U);
  PodVector<uint32_t> b(16, 0U);
  b[1] = 1;
  b[8] = static_cast<uint32_t>(d >> 32U);
  b[9] = static_cast<uint32_t>(d);
  REQUIRE(memo_hash(a) == memo_hash(b));
  CHECK(memo_digest(a).hash == memo_hash(a));
  CHECK(memo_digest(b).hash == memo_hash(b));
  CHECK(memo_digest(a).fingerprint != memo_digest(b).fingerprint);
  RecordCollisions const record;
  Memo m{ "test", 1024 };
  m.insert(a, { 1 });
  PodVector<int32_t> got;
  CHECK_FALSE(lookup(m, b, got));
  m.insert(b, { 2 });
  REQUIRE(lookup(m, a, got));
  CHECK(got == PodVector<int32_t>{ 1 });
  REQUIRE(lookup(m, b, got));
  CHECK(got == PodVector<int32_t>{ 2 });
  CHECK(collisions == 0);
}

TEST_CASE("memo: growing the table keeps every entry it had") {
  Memo m{ "test", size_t{ 1 } << 20 };
  constexpr uint32_t N{ 20000 };
  for (uint32_t i = 0; i < N; ++i) { m.insert({ i }, value_for(i)); }
  bool all{ true };
  PodVector<int32_t> got;
  for (uint32_t i = 0; i < N; ++i) {
    all = all && lookup(m, { i }, got) && (got == value_for(i));
  }
  CHECK(all);
}

TEST_CASE("memo: past its budget it empties and starts again") {
  // Each entry holds two slots, one key word and three value words; the budget holds ten,
  // and the eleventh empties the table first.
  Memo m{ "test", 10 * ((2 * Memo::SLOT_WORDS) + 1 + 3) };
  for (uint32_t i = 0; i < 10; ++i) { m.insert({ i + 1 }, value_for(i)); }
  PodVector<int32_t> got;
  REQUIRE(lookup(m, { 1 }, got));
  m.insert({ 100 }, value_for(100));
  CHECK_FALSE(lookup(m, { 1 }, got));
  CHECK_FALSE(lookup(m, { 10 }, got));
  REQUIRE(lookup(m, { 100 }, got));
  CHECK(got == value_for(100));
  for (uint32_t i = 200; i < 205; ++i) { m.insert({ i }, value_for(i)); }
  bool all{ true };
  for (uint32_t i = 200; i < 205; ++i) {
    all = all && lookup(m, { i }, got) && (got == value_for(i));
  }
  CHECK(all);
}

TEST_CASE("memo: an empty key is never stored, and an empty value is") {
  Memo m{ "test", 1024 };
  m.insert({}, { 1 });
  PodVector<int32_t> got;
  CHECK_FALSE(lookup(m, {}, got));
  m.insert({ 5 }, {});
  got = { 99 };
  REQUIRE(lookup(m, { 5 }, got));
  CHECK(got.empty());
}

namespace {

// True when flipping any one word of a key, or appending one, changes `f` at every
// length up to 40.
bool reads_every_word(uint64_t (*f)(PodVector<uint32_t> const &)) {
  uint64_t s{ 99 };
  auto const next = [&s]() {
    s = (s * 6364136223846793005ULL) + 1442695040888963407ULL;
    return static_cast<uint32_t>(s >> 32U);
  };
  bool all{ true };
  for (uint32_t len = 1; len <= 40; ++len) {
    PodVector<uint32_t> key(len);
    for (uint32_t &w : key) { w = next(); }
    uint64_t const h{ f(key) };
    for (uint32_t k = 0; k < len; ++k) {
      PodVector<uint32_t> other{ key };
      other[k] ^= 1U;
      all = all && (f(other) != h);
    }
    PodVector<uint32_t> longer{ key };
    longer.push_back(0);
    all = all && (f(longer) != h);
  }
  return all;
}

}  // namespace

TEST_CASE("memo: the hash and the fingerprint read every word of a key") {
  CHECK(reads_every_word(memo_hash));
  CHECK(reads_every_word(fingerprint_of));
}

TEST_CASE("memo: every memo gives back its storage when the last layout ends") {
  Memo m{ "test", size_t{ 1 } << 16 };
  for (uint32_t i = 0; i < 100; ++i) { m.insert({ i + 1 }, value_for(i)); }
  PodVector<int32_t> got;
  {
    MemoRun const outer;
    { MemoRun const inner; }
    // One layout still open: nothing is released under it.
    REQUIRE(lookup(m, { 1 }, got));
    CHECK(m.held() > 0);
  }
  CHECK_FALSE(lookup(m, { 1 }, got));
  CHECK(m.held() == 0);
  // Released, it fills again like a new one.
  m.insert({ 7 }, value_for(7));
  REQUIRE(lookup(m, { 7 }, got));
  CHECK(got == value_for(7));
}

TEST_CASE("memo: a serial is never repeated and an interned profile is one word for it") {
  uint32_t const a{ memo_serial() };
  uint32_t const b{ memo_serial() };
  CHECK(a != 0);
  CHECK(b != 0);
  CHECK(a != b);

  scav_profile p{};
  scav_profile q{};
  q.sweep_count = 7;
  uint32_t const pw{ memo_profile(p) };
  CHECK(pw != 0);
  CHECK(memo_profile(p) == pw);
  CHECK(memo_profile(q) != pw);
  CHECK(memo_profile(p) == pw);
  // Pushed out by eight others, `p` draws a fresh word, never one another profile holds.
  PodVector<uint32_t> words;
  for (int32_t k = 0; k < 8; ++k) {
    scav_profile r{};
    r.node_sep = k + 1;
    words.push_back(memo_profile(r));
  }
  uint32_t const again{ memo_profile(p) };
  CHECK(again != pw);
  for (uint32_t const w : words) { CHECK(again != w); }
}

namespace {

uint32_t find_in(KeyIndex const &k, PodVector<uint32_t> const &key) {
  return k.find(key.data(), static_cast<uint32_t>(key.size()), memo_hash(key));
}

uint32_t put_in(KeyIndex &k, PodVector<uint32_t> const &key) {
  return k.insert(key.data(), static_cast<uint32_t>(key.size()), memo_hash(key));
}

}  // namespace

TEST_CASE("key index: keys are numbered in insertion order and found by their whole key") {
  KeyIndex k;
  CHECK(find_in(k, { 1, 2, 3 }) == INVALID);
  CHECK(put_in(k, { 1, 2, 3 }) == 0);
  CHECK(put_in(k, { 4 }) == 1);
  CHECK(put_in(k, {}) == 2);
  CHECK(k.size() == 3);
  CHECK(find_in(k, { 1, 2, 3 }) == 0);
  CHECK(find_in(k, { 4 }) == 1);
  CHECK(find_in(k, {}) == 2);
  CHECK(find_in(k, { 1, 2, 4 }) == INVALID);
  CHECK(find_in(k, { 1, 2 }) == INVALID);
  CHECK(find_in(k, { 1, 2, 3, 0 }) == INVALID);
  CHECK(find_in(k, { 0, 1, 2, 3 }) == INVALID);
}

TEST_CASE(
    "key index: keys sharing one hash, through several doublings, keep their numbers") {
  KeyIndex k;
  constexpr uint32_t N{ 3000 };
  bool all{ true };
  for (uint32_t i = 0; i < N; ++i) {
    PodVector<uint32_t> const key{ i, i ^ 0x5555U };
    all = all && (k.insert(key.data(), 2, 7) == i);
  }
  for (uint32_t i = 0; i < N; ++i) {
    PodVector<uint32_t> const key{ i, i ^ 0x5555U };
    all = all && (k.find(key.data(), 2, 7) == i);
  }
  CHECK(all);
  PodVector<uint32_t> const absent{ N, N ^ 0x5555U };
  CHECK(k.find(absent.data(), 2, 7) == INVALID);
  CHECK(k.bytes() > 0);
}

TEST_CASE("key index: growing keeps every key it had") {
  KeyIndex k;
  constexpr uint32_t N{ 20000 };
  for (uint32_t i = 0; i < N; ++i) { REQUIRE(put_in(k, { i, i * 3U }) == i); }
  bool all{ true };
  for (uint32_t i = 0; i < N; ++i) { all = all && (find_in(k, { i, i * 3U }) == i); }
  CHECK(all);
}
