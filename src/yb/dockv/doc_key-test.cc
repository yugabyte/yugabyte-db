// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.
//

#include <memory>

#include "yb/common/schema.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/doc_kv_util.h"
#include "yb/dockv/dockv_test_util.h"
#include "yb/dockv/intent.h"
#include "yb/dockv/value_type.h"

#include "yb/rocksdb/table.h"

#include "yb/util/bytes_formatter.h"
#include "yb/util/decimal.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"
#include "yb/util/random_util.h"
#include "yb/util/status_log.h"
#include "yb/util/string_trim.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"
#include "yb/util/tostring.h"
#include "yb/util/tsan_util.h"

using std::vector;
using std::string;
using yb::util::ApplyEagerLineContinuation;

using namespace std::placeholders;

static constexpr int kNumDocOrSubDocKeysPerBatch = 1000;
static constexpr int kNumTestDocOrSubDocKeyComparisons = 10000;

static_assert(kNumDocOrSubDocKeysPerBatch < kNumTestDocOrSubDocKeyComparisons,
              "Number of document/subdocument key pairs to compare must be greater than the "
              "number of random document/subdocument keys to choose from.");
static_assert(kNumTestDocOrSubDocKeyComparisons <
                  kNumDocOrSubDocKeysPerBatch * kNumDocOrSubDocKeysPerBatch, // NOLINT
              "Number of document/subdocument key pairs to compare must be less than the maximum "
              "theoretical number of such pairs given how many keys we generate to choose from.");

namespace yb::dockv {

// Note on the exact hash value we're using here: 0x4868 should show up as "Hh" in ASCII.
const DocKeyHash kAsciiFriendlyHash = 0x4868;

class DocKeyTest : public YBTest {
 protected:
  vector<SubDocKey> GetVariedSubDocKeys() {
    const int kMaxNumHashKeys = 3;
    const int kMaxNumRangeKeys = 3;
    const int kMaxNumSubKeys = 3;
    vector<SubDocKey> sub_doc_keys;
    auto cotable_id = CHECK_RESULT(Uuid::FromHexString("0123456789abcdef0123456789abcdef"));

    std::vector<std::pair<Uuid, ColocationId>> id_pairs;
    id_pairs.emplace_back(cotable_id, 0);
    id_pairs.emplace_back(Uuid::Nil(), 9911);
    id_pairs.emplace_back(Uuid::Nil(), 0);

    for (const auto& id_pair : id_pairs) {
      for (int num_hash_keys = 0; num_hash_keys <= kMaxNumHashKeys; ++num_hash_keys) {
        for (int num_range_keys = 0; num_range_keys <= kMaxNumRangeKeys; ++num_range_keys) {
          for (int num_sub_keys = 0; num_sub_keys <= kMaxNumSubKeys; ++num_sub_keys) {
            for (bool has_hybrid_time : {false, true}) {
              SubDocKey sub_doc_key;

              bool has_id = false;
              if (!id_pair.first.IsNil()) {
                sub_doc_key.doc_key().set_cotable_id(id_pair.first);
                has_id = true;
              } else if (id_pair.second != kColocationIdNotSet) {
                sub_doc_key.doc_key().set_colocation_id(id_pair.second);
                has_id = true;
              }
              if (has_id && num_hash_keys == 0 && num_range_keys == 0 &&
                  (num_sub_keys > 0 || !has_hybrid_time)) {
                // This key format currently cannot ever appear because table tombstones should both
                // have no subkeys and have a hybrid time, so skip it.
                continue;
              }

              if (num_hash_keys > 0) {
                sub_doc_key.doc_key().set_hash(kAsciiFriendlyHash);
              }
              for (int hIndex = 0; hIndex < num_hash_keys; ++hIndex) {
                sub_doc_key.doc_key().hashed_group().push_back(
                    KeyEntryValue(Format("h$0_$1", hIndex, std::string(hIndex + 1, 'h'))));
              }
              for (int rIndex = 0; rIndex < num_range_keys; ++rIndex) {
                sub_doc_key.doc_key().range_group().push_back(
                    KeyEntryValue(Format("r$0_$1", rIndex, std::string(rIndex + 1, 'r'))));
              }
              for (int skIndex = 0; skIndex < num_sub_keys; ++skIndex) {
                sub_doc_key.subkeys().push_back(
                    KeyEntryValue(Format("sk$0_$1", skIndex, std::string(skIndex + 1, 's'))));
              }
              if (has_hybrid_time) {
                sub_doc_key.set_hybrid_time(DocHybridTime(HybridTime::FromMicros(123456), 1));
              }
              sub_doc_keys.push_back(sub_doc_key);
            }
          }
        }
      }
    }
    return sub_doc_keys;
  }
};

namespace {
string GetTestDescriptionForSubDocKey(const SubDocKey& sub_doc_key) {
  auto encoded_key = sub_doc_key.Encode();
  const char* kFormatStr =
      "Encoded SubDocKey: $0\n"
      "Encoded input binary data (partially human-readable): $1\n"
      "Encoded input binary data (hex): $2\n"
      "Encoded input binary data size: $3\n";
  return yb::Format(
      kFormatStr,
      sub_doc_key,
      FormatSliceAsStr(encoded_key.AsSlice()),
      encoded_key.AsSlice().ToDebugHexString(),
      encoded_key.size()
  );
}

int Sign(int x) {
  if (x < 0) return -1;
  if (x > 0) return 1;
  return 0;
}

template<typename T>
std::vector<T> GenRandomDocOrSubDocKeys(RandomNumberGenerator* rng,
                                        UseHash use_hash,
                                        int num_keys);

template<>
std::vector<DocKey> GenRandomDocOrSubDocKeys<DocKey>(RandomNumberGenerator* rng,
                                                     UseHash use_hash,
                                                     int num_keys) {
  return GenRandomDocKeys(rng, use_hash, num_keys);
}

template<>
std::vector<SubDocKey> GenRandomDocOrSubDocKeys<SubDocKey>(RandomNumberGenerator* rng,
                                                           UseHash use_hash,
                                                           int num_keys) {
  return GenRandomSubDocKeys(rng, use_hash, num_keys);
}

template <typename DocOrSubDocKey>
void TestRoundTripDocOrSubDocKeyEncodingDecoding(const DocOrSubDocKey& doc_or_subdoc_key) {
  KeyBytes encoded_key = doc_or_subdoc_key.Encode();
  DocOrSubDocKey decoded_key;
  ASSERT_OK(decoded_key.FullyDecodeFrom(encoded_key.AsSlice()));
  ASSERT_EQ(doc_or_subdoc_key, decoded_key);
  KeyBytes reencoded_doc_key = decoded_key.Encode();
  ASSERT_EQ(encoded_key.ToString(), reencoded_doc_key.ToString());
}

template <typename DocOrSubDocKey>
void TestRoundTripDocOrSubDocKeyEncodingDecoding() {
  RandomNumberGenerator rng;  // Use the default seed to keep it deterministic.
  for (auto use_hash : UseHash::kValues) {
    auto doc_or_subdoc_keys = GenRandomDocOrSubDocKeys<DocOrSubDocKey>(
        &rng, use_hash, kNumDocOrSubDocKeysPerBatch);
    for (const auto& doc_or_subdoc_key : doc_or_subdoc_keys) {
      TestRoundTripDocOrSubDocKeyEncodingDecoding(doc_or_subdoc_key);
    }
  }
}

template <typename DocOrSubDocKey>
void TestDocOrSubDocKeyComparison() {
  RandomNumberGenerator rng;  // Use the default seed to keep it deterministic.
  for (auto use_hash : UseHash::kValues) {
    auto keys = GenRandomDocOrSubDocKeys<DocOrSubDocKey>(
        &rng, use_hash, kNumDocOrSubDocKeysPerBatch);
    for (int k = 0; k < kNumTestDocOrSubDocKeyComparisons; ++k) {
      const auto& a = keys[rng() % keys.size()];
      const auto& b = keys[rng() % keys.size()];
      ASSERT_EQ(a == b, !(a != b));
      ASSERT_EQ(a == b, a.ToString() == b.ToString());

      const int object_comparison = a.CompareTo(b);
      const int reverse_object_comparison = b.CompareTo(a);

      const KeyBytes a_encoded = a.Encode();
      const KeyBytes b_encoded = b.Encode();
      const int encoded_comparison = a_encoded.CompareTo(b_encoded);
      const int reverse_encoded_comparison = b_encoded.CompareTo(a_encoded);

      ASSERT_EQ(Sign(object_comparison), Sign(encoded_comparison))
          << "Object comparison inconsistent with encoded byte sequence comparison:\n"
          << "a: " << a.ToString() << "\n"
          << "b: " << b.ToString() << "\n"
          << "a.Encode(): " << a.Encode().ToString() << "\n"
          << "b.Encode(): " << b.Encode().ToString() << "\n"
          << "a.CompareTo(b): " << object_comparison << "\n"
          << "a.Encode().CompareTo(b.Encode()): " << encoded_comparison;
      ASSERT_EQ(0, object_comparison + reverse_object_comparison);
      ASSERT_EQ(0, encoded_comparison + reverse_encoded_comparison);
    }
  }
}

}  // unnamed namespace

// The result of HashedOrFirstRangeComponentsExistAndEqual is used to decide whether a scan bounded
// by [lhs, rhs] is a fixed point get, i.e. whether data sources may be filtered out based on lhs's
// bloom filter key - so a false positive here leads to silently skipping data the scan should
// have returned (see BloomFilterOptions::Make).
TEST_F(DocKeyTest, HashedOrFirstRangeComponentsExistAndEqual) {
  // The encoded empty DocKey - the lower bound of an unbounded scan that has to include static
  // columns.
  const auto kEncodedEmptyDocKey = DocKey().Encode();
  // The empty slice - the upper bound of an unbounded YCQL scan.
  const auto kEmpty = Slice();

  // A key with no hash code and no range components carries no components a bloom filter key
  // could be built from, so it never compares equal to anything, including itself.
  ASSERT_FALSE(ASSERT_RESULT(
      HashedOrFirstRangeComponentsExistAndEqual(kEncodedEmptyDocKey, kEmpty)));
  ASSERT_FALSE(ASSERT_RESULT(
      HashedOrFirstRangeComponentsExistAndEqual(kEmpty, kEncodedEmptyDocKey)));
  ASSERT_FALSE(ASSERT_RESULT(
      HashedOrFirstRangeComponentsExistAndEqual(kEncodedEmptyDocKey, kEncodedEmptyDocKey)));
  ASSERT_FALSE(ASSERT_RESULT(HashedOrFirstRangeComponentsExistAndEqual(kEmpty, kEmpty)));

  // Hash-partitioned point get: lower = key, upper = key + kHighest appended before group end.
  const DocKey hashed_key(0x1234, MakeKeyEntryValues("hashed_key", 123), MakeKeyEntryValues(10));
  auto lower = hashed_key.Encode();
  auto upper = lower;
  upper.AppendKeyEntryTypeBeforeGroupEnd(KeyEntryType::kHighest);
  ASSERT_TRUE(ASSERT_RESULT(HashedOrFirstRangeComponentsExistAndEqual(lower, upper)));

  // Different hash codes / hashed components do not compare equal.
  const DocKey other_hashed_key(
      0x4321, MakeKeyEntryValues("other_hashed_key", 321), MakeKeyEntryValues(10));
  ASSERT_FALSE(ASSERT_RESULT(
      HashedOrFirstRangeComponentsExistAndEqual(hashed_key.Encode(), other_hashed_key.Encode())));

  // Range-partitioned point get: equal first range components.
  const auto range_key = MakeDocKey("range_key", 1000);
  lower = range_key.Encode();
  upper = lower;
  upper.AppendKeyEntryTypeBeforeGroupEnd(KeyEntryType::kHighest);
  ASSERT_TRUE(ASSERT_RESULT(HashedOrFirstRangeComponentsExistAndEqual(lower, upper)));

  // Same first range component, different rest - still the same bloom filter key.
  ASSERT_TRUE(ASSERT_RESULT(HashedOrFirstRangeComponentsExistAndEqual(
      MakeDocKey("range_key", 1000).Encode(), MakeDocKey("range_key", 2000).Encode())));

  // Different first range components do not compare equal.
  ASSERT_FALSE(ASSERT_RESULT(HashedOrFirstRangeComponentsExistAndEqual(
      MakeDocKey("range_key", 1000).Encode(), MakeDocKey("other_range_key", 1000).Encode())));

  // The empty DocKey does not compare equal to a key that has components either.
  ASSERT_FALSE(ASSERT_RESULT(
      HashedOrFirstRangeComponentsExistAndEqual(kEncodedEmptyDocKey, range_key.Encode())));
}

TEST_F(DocKeyTest, TestDocKeyToString) {
  ASSERT_EQ(
      "DocKey([], [10, \"foo\", 20, \"bar\"])",
      MakeDocKey(10, "foo", 20, "bar").ToString());
  ASSERT_EQ(
      "DocKey(0x1234, "
      "[\"hashed_key1\", 123, \"hashed_key2\", 234], [10, \"foo\", 20, \"bar\"])",
      DocKey(0x1234,
             MakeKeyEntryValues("hashed_key1", 123, "hashed_key2", 234),
             MakeKeyEntryValues(10, "foo", 20, "bar")).ToString());
}

TEST_F(DocKeyTest, TestSubDocKeyToString) {
  ASSERT_EQ(
      "SubDocKey(DocKey([], [\"range_key1\", 1000, \"range_key_3\"]), [HT{ physical: 12345 }])",
      SubDocKey(MakeDocKey("range_key1", 1000, "range_key_3"),
                HybridTime::FromMicros(12345L)).ToString());
  ASSERT_EQ(
      "SubDocKey(DocKey([], [\"range_key1\", 1000, \"range_key_3\"]), "
      "[\"subkey1\"; HT{ physical: 20000 }])",
      SubDocKey(
          MakeDocKey("range_key1", 1000, "range_key_3"),
          KeyEntryValue("subkey1"), HybridTime::FromMicros(20000L)
      ).ToString());

}

TEST_F(DocKeyTest, TryGetEncodedSize) {
  const auto encoded = DocKey(0x1234, MakeKeyEntryValues("h"), MakeKeyEntryValues(10)).Encode();
  const auto size = ASSERT_RESULT(DocKey::EncodedSize(encoded.AsSlice(), DocKeyPart::kWholeDocKey));
  ASSERT_EQ(size, encoded.size());
  const auto probed_size = DocKey::TryGetEncodedSize(encoded.AsSlice(), DocKeyPart::kWholeDocKey);
  ASSERT_TRUE(probed_size.has_value());
  ASSERT_EQ(*probed_size, size);

  const auto size_and_hash = ASSERT_RESULT(
      DocKey::EncodedSizeAndHashPresent(encoded.AsSlice(), DocKeyPart::kUpToHash));
  const auto probed_size_and_hash =
      DocKey::TryGetEncodedSizeAndHashPresent(encoded.AsSlice(), DocKeyPart::kUpToHash);
  ASSERT_TRUE(probed_size_and_hash.has_value());
  ASSERT_EQ(*probed_size_and_hash, size_and_hash);

  // Shaped like an intents DB reverse index key: kTransactionId, transaction id, then bytes that
  // are not a key entry.
  std::string non_doc_key(1, KeyEntryTypeAsChar::kTransactionId);
  non_doc_key.append(16, 'a');
  non_doc_key.append("\x01\x02\x03", 3);
  const auto described = DocKey::EncodedSize(Slice(non_doc_key), DocKeyPart::kWholeDocKey);
  ASSERT_NOK(described);
  ASSERT_STR_CONTAINS(described.status().ToString(), "while consuming primitive values from");
  ASSERT_FALSE(DocKey::TryGetEncodedSize(Slice(non_doc_key), DocKeyPart::kWholeDocKey));

  // Hash code followed by bytes that are not a key entry.
  std::string bad_hashed_key(1, KeyEntryTypeAsChar::kUInt16Hash);
  bad_hashed_key.append("\x12\x34\x01", 3);
  ASSERT_NOK(DocKey::EncodedSizeAndHashPresent(Slice(bad_hashed_key), DocKeyPart::kUpToHash));
  ASSERT_FALSE(
      DocKey::TryGetEncodedSizeAndHashPresent(Slice(bad_hashed_key), DocKeyPart::kUpToHash));
}

// Measures the cost of probing keys for a DocKey prefix, which the bloom filter key transformer
// does for every key during SST file build, with and without error description. Non-DocKey keys
// are shaped like intents DB reverse index entries, the case where the description dominated the
// flush CPU time before the intents DB bloom filter was turned off.
// Disabled by default, run on a release build with --gtest_also_run_disabled_tests.
TEST_F(DocKeyTest, YB_DISABLE_TEST(TryGetEncodedSizePerf)) {
  constexpr size_t kNumKeys = 100000;
  constexpr size_t kNumIterations = RegularBuildVsDebugVsSanitizers(20, 2, 1);
  constexpr auto kPart = DocKeyPart::kUpToHashOrFirstRange;

  std::mt19937_64 rng(/* seed */ 20260921);
  std::vector<std::string> reverse_index_keys;
  std::vector<std::string> doc_keys;
  reverse_index_keys.reserve(kNumKeys);
  doc_keys.reserve(kNumKeys);
  for (size_t i = 0; i != kNumKeys; ++i) {
    // kTransactionId, transaction id, inverted doc hybrid time with value type.
    std::string key(1, KeyEntryTypeAsChar::kTransactionId);
    key += RandomString(kUuidSize, &rng);
    std::string encoded_doc_ht(1, KeyEntryTypeAsChar::kHybridTime);
    encoded_doc_ht += DocHybridTime(HybridTime::FromMicros(1000000 + i), 0).EncodedInDocDbFormat();
    DocHybridTimeWordBuffer inverted_buffer;
    key += InvertEncodedDocHT(encoded_doc_ht, &inverted_buffer).ToBuffer();
    reverse_index_keys.push_back(std::move(key));

    doc_keys.push_back(
        DocKey(static_cast<DocKeyHash>(i), MakeKeyEntryValues(RandomString(8, &rng)),
               MakeKeyEntryValues(static_cast<int64_t>(i))).Encode().ToStringBuffer());
  }

  // Returns the number of successful probes.
  const auto measure = [&](
      const char* name, const std::vector<std::string>& keys, const auto& probe) {
    size_t num_successes = 0;
    const auto start = MonoTime::Now();
    for (size_t i = 0; i != kNumIterations; ++i) {
      for (const auto& key : keys) {
        num_successes += probe(Slice(key));
      }
    }
    const auto elapsed = MonoTime::Now() - start;
    const auto num_probes = kNumIterations * keys.size();
    LOG(INFO) << name << ": " << elapsed.ToString() << ", "
              << elapsed.ToNanoseconds() / num_probes << " ns per key, "
              << num_successes << " of " << num_probes << " probes succeeded";
    return num_successes;
  };

  const auto encoded_size = [](Slice key) {
    return DocKey::EncodedSize(key, kPart).ok();
  };
  const auto try_get_encoded_size = [](Slice key) {
    return DocKey::TryGetEncodedSize(key, kPart).has_value();
  };

  // A few reverse index keys decode as a single kTransactionId range component, when the random
  // bytes happen to contain the zero-encoded string terminator, so only require the two variants
  // to agree.
  ASSERT_EQ(
      measure("EncodedSize, reverse index keys", reverse_index_keys, encoded_size),
      measure("TryGetEncodedSize, reverse index keys", reverse_index_keys, try_get_encoded_size));
  const auto num_doc_key_probes = kNumIterations * doc_keys.size();
  ASSERT_EQ(measure("EncodedSize, doc keys", doc_keys, encoded_size), num_doc_key_probes);
  ASSERT_EQ(
      measure("TryGetEncodedSize, doc keys", doc_keys, try_get_encoded_size), num_doc_key_probes);
}

TEST_F(DocKeyTest, EncodedHashGroupAndRangeComponentsSize) {
  const auto tenant = KeyEntryValue::Create("tenant");
  auto components_size = [](const KeyBytes& key, size_t num_components) {
    return CHECK_RESULT(DocKey::EncodedHashGroupAndRangeComponentsSize(
        key.AsSlice(), num_components));
  };
  // Drops the group end that closes the range group, as pggate does for a ybctid prefix.
  auto query_prefix = [](const DocKey& doc_key) {
    auto result = doc_key.Encode();
    result.RemoveLastByte();
    return result;
  };

  // PRIMARY KEY ((tenant) HASH, r1, r2).
  auto ybctid = DocKey(0x1234, {tenant}, {KeyEntryValue::Int32(1), KeyEntryValue::Int32(2)})
      .Encode();
  auto hash_part_size = ASSERT_RESULT(
      DocKey::EncodedSize(ybctid.AsSlice(), DocKeyPart::kUpToHash));
  auto r1_end = query_prefix(DocKey(0x1234, {tenant}, {KeyEntryValue::Int32(1)})).size();
  ASSERT_EQ(components_size(ybctid, 0), 0U);
  ASSERT_EQ(components_size(ybctid, 1), hash_part_size);
  ASSERT_EQ(components_size(ybctid, 2), r1_end);
  // The closing range group end is not covered.
  ASSERT_EQ(components_size(ybctid, 3), ybctid.size() - 1);
  ASSERT_EQ(components_size(ybctid, 4), std::nullopt);
  ASSERT_EQ(
      ASSERT_RESULT(DocKey::EncodedHashGroupAndRangeComponentsSizeStrict(ybctid.AsSlice(), 2)),
      r1_end);
  auto strict_size = DocKey::EncodedHashGroupAndRangeComponentsSizeStrict(ybctid.AsSlice(), 4);
  ASSERT_NOK(strict_size);
  ASSERT_TRUE(strict_size.status().IsCorruption()) << strict_size.status();

  // A query prefix with the hash group gives the tenant of its rows.
  auto prefix = query_prefix(DocKey(0x1234, {tenant}, {}));
  ASSERT_EQ(prefix.AsSlice(), ybctid.AsSlice().Prefix(hash_part_size));
  ASSERT_EQ(components_size(prefix, 1), hash_part_size);
  ASSERT_EQ(components_size(prefix, 2), std::nullopt);
  prefix = query_prefix(DocKey(0x1234, {tenant}, {KeyEntryValue::Int32(1)}));
  ASSERT_EQ(components_size(prefix, 1), hash_part_size);
  ASSERT_EQ(components_size(prefix, 2), r1_end);

  // PRIMARY KEY ((tenant) HASH): the tenant is the whole key without the range group end.
  auto hash_ybctid = DocKey(0x1234, {tenant}, {}).Encode();
  ASSERT_EQ(components_size(hash_ybctid, 1), hash_part_size);

  // PRIMARY KEY (r1 ASC, r2 ASC).
  auto range_ybctid = DocKey({KeyEntryValue::Int32(7), KeyEntryValue::Int32(8)}).Encode();
  auto range_prefix = query_prefix(DocKey({KeyEntryValue::Int32(7)}));
  ASSERT_EQ(components_size(range_ybctid, 1), range_prefix.size());
  ASSERT_EQ(components_size(range_prefix, 1), range_prefix.size());
  ASSERT_EQ(components_size(range_prefix, 2), std::nullopt);

  // The colocation id of a range key is not a hash group.
  constexpr ColocationId kColocationId = 0x4000;
  DocKey colocated_key({KeyEntryValue::Int32(7), KeyEntryValue::Int32(8)});
  colocated_key.set_colocation_id(kColocationId);
  DocKey colocated_prefix({KeyEntryValue::Int32(7)});
  colocated_prefix.set_colocation_id(kColocationId);
  ASSERT_EQ(components_size(colocated_key.Encode(), 1), query_prefix(colocated_prefix).size());
}

TEST_F(DocKeyTest, IsDecodable) {
  const auto encoded = DocKey(0x1234, MakeKeyEntryValues("h"), MakeKeyEntryValues(10)).Encode();
  ASSERT_TRUE(DocKey::IsDecodable(encoded.AsSlice()));

  // Shaped like an intents DB reverse index key: kTransactionId, transaction id, then bytes that
  // are not a key entry.
  std::string non_doc_key(1, KeyEntryTypeAsChar::kTransactionId);
  non_doc_key.append(16, 'a');
  non_doc_key.append("\x01\x02\x03", 3);
  ASSERT_FALSE(DocKey::IsDecodable(Slice(non_doc_key)));

  // A uuid component whose zero-encoded string is well formed but 5 bytes long instead of 16.
  // Only a decode that builds the value checks the length, so here IsDecodable agrees with
  // DecodeFrom and is stricter than TryGetEncodedSize.
  std::string short_uuid_key(1, KeyEntryTypeAsChar::kUuid);
  short_uuid_key += "abcde";
  short_uuid_key.append("\0\0", 2);
  short_uuid_key += KeyEntryTypeAsChar::kGroupEnd;
  const auto size = DocKey::TryGetEncodedSize(Slice(short_uuid_key), DocKeyPart::kWholeDocKey);
  ASSERT_TRUE(size.has_value());
  ASSERT_EQ(*size, short_uuid_key.size());
  ASSERT_NOK(DocKey().DecodeFrom(Slice(short_uuid_key)));
  ASSERT_FALSE(DocKey::IsDecodable(Slice(short_uuid_key)));
}

TEST_F(DocKeyTest, TestDocKeyEncoding) {
  constexpr int64_t kIntKey1 = 1000;
  constexpr int64_t kIntKey2 = 2000;
  // A few points to make it easier to understand the expected binary representations here:
  // - Initial bytes such as 'S', 'I' correspond the ValueType enum.
  // - Strings are terminated with \x00\x00.
  // - Groups of key components in the document key ("hashed" and "range" components) are separated
  //   with '!'.
  // - 64-bit signed integers are encoded using big-endian format with sign bit inverted.
  ASSERT_STR_EQ_VERBOSE_TRIMMED(
      ApplyEagerLineContinuation(
          R"#(
              "Sval1\x00\x00\
               I\x80\x00\x00\x00\x00\x00\x03\xe8\
               Sval2\x00\x00\
               I\x80\x00\x00\x00\x00\x00\x07\xd0\
               !"
          )#"),
      FormatSliceAsStr(
          MakeDocKey("val1", kIntKey1, "val2", kIntKey2).Encode().AsSlice()));

  InetAddress addr(ASSERT_RESULT(ParseIpAddress("1.2.3.4")));

  // To get a descending sorting, we store the negative of a decimal type. 100.2 gets converted to
  // -100.2 which in the encoded form is equal to \x1c\xea\xfe\xd7.
  ASSERT_STR_EQ_VERBOSE_TRIMMED(
      ApplyEagerLineContinuation(
          R"#(
            "a\x89\x9e\x93\xce\xff\xff\
             I\x80\x00\x00\x00\x00\x00\x03\xe8\
             b\x7f\xff\xff\xff\xff\xff\xfc\x17\
             a\x89\x9e\x93\xce\xff\xfe\xff\xff\
             .\xfe\xfd\xfc\xfb\xff\xff\
             c\x7f\xff\xff\xff\xff\xff\xfc\x17\
             d\x1c\xea\xfe\xd7\
             E\xdd\x14\
             !"
          )#"),
      FormatSliceAsStr(DocKey({
          KeyEntryValue("val1", SortOrder::kDescending),
          KeyEntryValue::Int64(1000),
          KeyEntryValue::Int64(1000, SortOrder::kDescending),
          KeyEntryValue(BINARY_STRING("val1""\x00"), SortOrder::kDescending),
          KeyEntryValue::MakeInetAddress(addr, SortOrder::kDescending),
          KeyEntryValue::MakeTimestamp(Timestamp(1000), SortOrder::kDescending),
          KeyEntryValue::Decimal(util::Decimal("100.02").EncodeToComparable(),
                                 SortOrder::kDescending),
          KeyEntryValue::Decimal(util::Decimal("0.001").EncodeToComparable(),
                                 SortOrder::kAscending),
                              }).Encode().AsSlice()));

  ASSERT_STR_EQ_VERBOSE_TRIMMED(
      ApplyEagerLineContinuation(
          R"#("G\
               \xca\xfe\
               Shashed1\x00\x00\
               Shashed2\x00\x00\
               !\
               Srange1\x00\x00\
               I\x80\x00\x00\x00\x00\x00\x03\xe8\
               Srange2\x00\x00\
               I\x80\x00\x00\x00\x00\x00\x07\xd0\
               !")#"),
      FormatSliceAsStr(DocKey(
          0xcafe,
          MakeKeyEntryValues("hashed1", "hashed2"),
          MakeKeyEntryValues("range1", kIntKey1, "range2", kIntKey2)).Encode().AsSlice()));
}

TEST_F(DocKeyTest, TestBasicSubDocKeyEncodingDecoding) {
  const SubDocKey subdoc_key(DocKey({KeyEntryValue("some_doc_key")}),
                             KeyEntryValue("sk1"),
                             KeyEntryValue("sk2"),
                             KeyEntryValue(BINARY_STRING("sk3""\x00"), SortOrder::kDescending),
                             HybridTime::FromMicros(1000));
  const KeyBytes encoded_subdoc_key(subdoc_key.Encode());
  ASSERT_STR_EQ_VERBOSE_TRIMMED(
      ApplyEagerLineContinuation(
          R"#("Ssome_doc_key\x00\x00\
               !\
               Ssk1\x00\x00\
               Ssk2\x00\x00\
               a\x8c\x94\xcc\xff\xfe\xff\xff\
               #\x80\xff\x05T=\xf7)\xbc\x18\x80K"
          )#"
      ),
      encoded_subdoc_key.ToString()
  );
  SubDocKey decoded_subdoc_key;
  ASSERT_OK(decoded_subdoc_key.FullyDecodeFrom(encoded_subdoc_key.AsSlice()));
  ASSERT_EQ(subdoc_key, decoded_subdoc_key);
  Slice source = encoded_subdoc_key.AsSlice();
  boost::container::small_vector<Slice, 20> slices;
  ASSERT_OK(SubDocKey::PartiallyDecode(&source, &slices));
  const DocKey& dockey = subdoc_key.doc_key();
  const auto& range_group = dockey.range_group();
  size_t size = slices.size();
  ASSERT_EQ(range_group.size() + 1, size);
  --size; // the last one is time
  for (size_t i = 0; i != size; ++i) {
    KeyEntryValue value;
    Slice temp = slices[i];
    ASSERT_OK(value.DecodeFromKey(&temp));
    ASSERT_TRUE(temp.empty());
    ASSERT_EQ(range_group[i], value);
  }
  Slice temp = slices[size];
  DocHybridTime time = ASSERT_RESULT(DocHybridTime::DecodeFrom(&temp));
  ASSERT_TRUE(temp.empty());
  ASSERT_EQ(subdoc_key.doc_hybrid_time(), time);
}

TEST_F(DocKeyTest, TestRandomizedDocKeyRoundTripEncodingDecoding) {
  TestRoundTripDocOrSubDocKeyEncodingDecoding<DocKey>();
}

TEST_F(DocKeyTest, TestRandomizedSubDocKeyRoundTripEncodingDecoding) {
  TestRoundTripDocOrSubDocKeyEncodingDecoding<SubDocKey>();
}

TEST_F(DocKeyTest, TestDocKeyComparison) {
  TestDocOrSubDocKeyComparison<DocKey>();
}

TEST_F(DocKeyTest, TestSubDocKeyComparison) {
  TestDocOrSubDocKeyComparison<SubDocKey>();
}

TEST_F(DocKeyTest, TestSubDocKeyStartsWith) {
  RandomNumberGenerator rng;  // Use the default seed to keep it deterministic.
  auto subdoc_keys = GenRandomSubDocKeys(&rng, UseHash::kFalse, 1000);
  for (const auto& subdoc_key : subdoc_keys) {
    if (subdoc_key.num_subkeys() > 0) {
      const SubDocKey doc_key_only = SubDocKey(subdoc_key.doc_key());
      const SubDocKey doc_key_only_with_ht =
          SubDocKey(subdoc_key.doc_key(), subdoc_key.hybrid_time());
      ASSERT_TRUE(subdoc_key.StartsWith(doc_key_only));
      ASSERT_FALSE(doc_key_only.StartsWith(subdoc_key));
      SubDocKey with_another_doc_gen_ht(subdoc_key);
      with_another_doc_gen_ht.set_hybrid_time(
          DocHybridTime(subdoc_key.hybrid_time().ToUint64() + 1, 0, kMinWriteId));
      ASSERT_FALSE(with_another_doc_gen_ht.StartsWith(doc_key_only_with_ht));
      ASSERT_FALSE(with_another_doc_gen_ht.StartsWith(subdoc_key));
      ASSERT_FALSE(subdoc_key.StartsWith(with_another_doc_gen_ht));
    }
  }
}

TEST_F(DocKeyTest, TestWriteId) {
  SubDocKey subdoc_key(DocKey({KeyEntryValue("a"), KeyEntryValue::Int32(135)}),
                       DocHybridTime(1000000, 4091, 135));
  TestRoundTripDocOrSubDocKeyEncodingDecoding(subdoc_key);
}

struct CollectedIntent {
  AncestorDocKey ancestor_doc_key;
  FullDocKey full_doc_key;
  KeyBytes intent_key;
  Slice value;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(ancestor_doc_key, full_doc_key, intent_key, value);
  }
};

class IntentCollector {
 public:
  explicit IntentCollector(std::vector<CollectedIntent>* out) : out_(out) {}

  Status operator()(AncestorDocKey ancestor_doc_key,
                    FullDocKey full_doc_key,
                    Slice value,
                    KeyBytes* key,
                    LastKey,
                    IsRowLock,
                    IsTopLevelKey,
                    boost::tribool) {
    out_->push_back(CollectedIntent{
      .ancestor_doc_key = ancestor_doc_key,
      .full_doc_key = full_doc_key,
      .intent_key = *key,
      .value = value
    });
    return Status::OK();
  }

 private:
  std::vector<CollectedIntent>* out_;
};

TEST_F(DocKeyTest, TestDecodePrefixLengths) {
  for (const auto& sub_doc_key : GetVariedSubDocKeys()) {
    LOG(INFO) << "sub_doc_key=" << sub_doc_key.ToString();
    const auto encoded_input = sub_doc_key.Encode();
    const DocKey& doc_key = sub_doc_key.doc_key();
    const Slice subdockey_slice = encoded_input.AsSlice();

    const string test_description = GetTestDescriptionForSubDocKey(sub_doc_key);
    SCOPED_TRACE(test_description);

    SubDocKey cur_key;
    boost::container::small_vector<size_t, 8> prefix_lengths;
    std::vector<size_t> expected_prefix_lengths;
    if (doc_key.has_hash() || doc_key.has_cotable_id() || doc_key.has_colocation_id()) {
      if (doc_key.has_hash()) {
        cur_key.doc_key() = DocKey(doc_key.hash(), doc_key.hashed_group());
      }
      if (doc_key.has_cotable_id()) {
        cur_key.doc_key().set_cotable_id(doc_key.cotable_id());
      } else if (doc_key.has_colocation_id()) {
        cur_key.doc_key().set_colocation_id(doc_key.colocation_id());
      }

      // Subtract one to avoid counting the final kGroupEnd, unless this is the entire key.
      if (doc_key.range_group().empty()) {
        expected_prefix_lengths.push_back(cur_key.Encode().size());
      } else {
        expected_prefix_lengths.push_back(cur_key.Encode().size() - 1);
      }
    }
    const auto exp_hash_prefix(cur_key);
    const auto exp_enc_hash_prefix = exp_hash_prefix.Encode();
    SCOPED_TRACE(
        Format(
            "Key used to determine expected hash prefix length: $0\n"
                "encoded (partially human readable): $1\n"
                "encoded size: $2\n",
            exp_hash_prefix,
            FormatSliceAsStr(exp_enc_hash_prefix.AsSlice()),
            exp_enc_hash_prefix.size()));

    const size_t num_range_keys = doc_key.range_group().size();
    for (size_t i = 0; i < num_range_keys; ++i) {
      cur_key.doc_key().range_group().push_back(doc_key.range_group()[i]);
      if (i < num_range_keys - 1) {
        expected_prefix_lengths.push_back(cur_key.Encode().size() - 1);
      } else {
        // Only cound the final kGroupEnd for the last range key.
        expected_prefix_lengths.push_back(cur_key.Encode().size());
      }
    }

    for (const auto& subkey : sub_doc_key.subkeys()) {
      cur_key.subkeys().push_back(subkey);
      expected_prefix_lengths.push_back(cur_key.Encode().size());
    }

    ASSERT_OK(SubDocKey::DecodePrefixLengths(subdockey_slice, &prefix_lengths));
    ASSERT_EQ(yb::ToString(expected_prefix_lengths), yb::ToString(prefix_lengths));

    boost::container::small_vector<size_t, 8> prefix_lengths_skip_prefix;
    ASSERT_OK(SubDocKey::DecodePrefixLengthsWithSkipPrefix(
        subdockey_slice, &prefix_lengths_skip_prefix));

    // If the sub doc key contains range or sub keys, remove intermediate prefix including hash and
    // all ranges except the last one.
    if (num_range_keys > 0 || sub_doc_key.subkeys().size() > 0) {
      bool has_id = doc_key.has_cotable_id() || doc_key.has_colocation_id();
      auto take_last_n = sub_doc_key.subkeys().size() +
        (num_range_keys > 0 || (doc_key.hashed_group().size() > 0 && !has_id) ? 1 : 0);
      LOG(INFO) << "take_last_n=" << take_last_n << " prefix_lengths size="
                << prefix_lengths.size();
      std::rotate(prefix_lengths.begin() + (has_id ? 1 : 0),
                  prefix_lengths.end() - take_last_n, prefix_lengths.end());
      prefix_lengths.resize(take_last_n + (has_id ? 1 : 0));
    }
    ASSERT_EQ(prefix_lengths, prefix_lengths_skip_prefix);
  }
}

TEST_F(DocKeyTest, DecodeDocKeyAndSubKeyEnds) {
  for (const SubDocKey& sub_doc_key : GetVariedSubDocKeys()) {
    const DocKey& doc_key = sub_doc_key.doc_key();
    const string test_description = GetTestDescriptionForSubDocKey(sub_doc_key);
    boost::container::small_vector<size_t, 8> actual_ends;
    boost::container::small_vector<size_t, 8> input_ends;
    std::vector<size_t> expected_ends;
    SubDocKey cur_key;

    SCOPED_TRACE(test_description);

    // Find ID end.
    if (doc_key.has_cotable_id() || doc_key.has_colocation_id()) {
      if (doc_key.has_cotable_id()) {
        cur_key.doc_key().set_cotable_id(doc_key.cotable_id());
      } else if (doc_key.has_colocation_id()) {
        cur_key.doc_key().set_colocation_id(doc_key.colocation_id());
      }
      // Subtract one because kGroupEnd doesn't count.
      expected_ends.push_back(cur_key.Encode().size() - 1);
    } else {
      expected_ends.push_back(0);
    }

    // Find whole DocKey end.
    if (doc_key.has_hash()) {
      cur_key.doc_key().set_hash(doc_key.hash());
      for (const auto& hashed_group_elem : doc_key.hashed_group()) {
        cur_key.doc_key().hashed_group().push_back(hashed_group_elem);
      }
    }
    for (const auto& range_group_elem : doc_key.range_group()) {
      cur_key.doc_key().range_group().push_back(range_group_elem);
    }
    if ((doc_key.has_colocation_id() || doc_key.has_cotable_id()) &&
        doc_key.hashed_group().empty() &&
        doc_key.range_group().empty()) {
      // ...but an empty key doesn't count (for table tombstones).
    } else {
      expected_ends.push_back(cur_key.Encode().size());
    }

    // Find subkey ends.
    for (const auto& subkey : sub_doc_key.subkeys()) {
      cur_key.subkeys().push_back(subkey);
      expected_ends.push_back(cur_key.Encode().size());
    }

    // Verify DecodeDocKeyAndSubKeyEnds, supplying all possible valid arguments for its out
    // parameter.
    // Verify with empty out.
    ASSERT_OK(SubDocKey::DecodeDocKeyAndSubKeyEnds(sub_doc_key.Encode().AsSlice(), &actual_ends));
    ASSERT_EQ(yb::ToString(expected_ends), yb::ToString(actual_ends));
    for (const size_t input_end : expected_ends) {
      input_ends.push_back(input_end);
      actual_ends = input_ends;
      // Verify with partially filled out.
      ASSERT_OK(SubDocKey::DecodeDocKeyAndSubKeyEnds(sub_doc_key.Encode().AsSlice(), &actual_ends));
      ASSERT_EQ(yb::ToString(expected_ends), yb::ToString(actual_ends));
    }
  }
}

void TestEnumerateIntents(const SubDocKey& sub_doc_key,
                          PartialRangeKeyIntents partial_range_key_intents,
                          dockv::SkipPrefix skip_prefix_locks) {
  const auto encoded_input = sub_doc_key.Encode();
  const string test_description = Format(
      "$0. Partial range key intents: $1, skip prefix locks: $2",
      GetTestDescriptionForSubDocKey(sub_doc_key),
      partial_range_key_intents ? "yes" : "no", skip_prefix_locks ? "yes" : "no");
  SCOPED_TRACE(test_description);
  const Slice subdockey_slice = encoded_input.AsSlice();

  vector<CollectedIntent> collected_intents;
  vector<CollectedIntent> collected_intents_old;
  KeyBytes encoded_key_buffer;

  VLOG(1) << "EnumerateIntents for: " << test_description;
  ASSERT_OK(EnumerateIntents(
      subdockey_slice,
      /* value */ Slice("some_value"),
      IntentCollector(&collected_intents),
      &encoded_key_buffer,
      partial_range_key_intents,
      LastKey::kFalse,
      skip_prefix_locks));

  if (VLOG_IS_ON(1)) {
    for (const auto& intent : collected_intents) {
      auto intent_slice = intent.intent_key.AsSlice();

      VLOG(1) << "Found intent: " << SubDocKey::DebugSliceToString(intent_slice)
              << ", raw bytes: " << FormatSliceAsStr(intent_slice)
              << ", ancestor_doc_key: " << intent.ancestor_doc_key;
    }
  }

  std::vector<SubDocKey> expected_intents;
  SubDocKey current_expected_intent;

  if (sub_doc_key.doc_key().has_cotable_id() || sub_doc_key.doc_key().has_colocation_id()) {
    DocKey table_id_only_doc_key;
    if (sub_doc_key.doc_key().has_cotable_id()) {
      table_id_only_doc_key.set_cotable_id(sub_doc_key.doc_key().cotable_id());
    } else {
      table_id_only_doc_key.set_colocation_id(sub_doc_key.doc_key().colocation_id());
    }
    current_expected_intent = SubDocKey(table_id_only_doc_key);
    expected_intents.push_back(current_expected_intent);
  } else {
    expected_intents.push_back(SubDocKey());
  }

  if (!sub_doc_key.doc_key().hashed_group().empty()) {
    if (sub_doc_key.doc_key().has_cotable_id()) {
      current_expected_intent = SubDocKey(DocKey(
          sub_doc_key.doc_key().cotable_id(),
          sub_doc_key.doc_key().hash(),
          sub_doc_key.doc_key().hashed_group()));
    } else {
      current_expected_intent = SubDocKey(DocKey(
          sub_doc_key.doc_key().colocation_id(),
          sub_doc_key.doc_key().hash(),
          sub_doc_key.doc_key().hashed_group()));
    }
    expected_intents.push_back(current_expected_intent);
  }

  const auto& range_group = sub_doc_key.doc_key().range_group();
  for (size_t range_idx = 0; range_idx < range_group.size(); ++range_idx) {
    current_expected_intent.doc_key().range_group().push_back(range_group[range_idx]);
    if (partial_range_key_intents || range_idx == range_group.size() - 1) {
      expected_intents.push_back(current_expected_intent);
    }
  }

  if (skip_prefix_locks && expected_intents.size() > 1) {
    expected_intents[1] = expected_intents.back();
    expected_intents.resize(2);
  }

  if (!sub_doc_key.doc_key().empty()) {
    for (const auto& subkey : sub_doc_key.subkeys()) {
      current_expected_intent.AppendSubKey(subkey);
      expected_intents.push_back(current_expected_intent);
    }
  }

  {
    std::set<SubDocKey> expected_intents_set(expected_intents.begin(), expected_intents.end());
    SCOPED_TRACE(Format("Expected intents: $0", yb::ToString(expected_intents_set)));

    // There should be no duplicate intents in our set of expected intents.
    ASSERT_EQ(expected_intents_set.size(), expected_intents.size());

    const SubDocKey doc_key_only(sub_doc_key.doc_key());
    ASSERT_TRUE(expected_intents_set.count(doc_key_only))
        << "doc_key_only: " << doc_key_only;

    SubDocKey hash_part_only(sub_doc_key);
    hash_part_only.subkeys().clear();
    hash_part_only.doc_key().range_group().clear();
    hash_part_only.remove_hybrid_time();
    if (!skip_prefix_locks || range_group.empty()) {
      ASSERT_TRUE(expected_intents_set.count(hash_part_only))
          << "hash_part_only: " << hash_part_only;
    }
  }

  const size_t num_intents = std::min(expected_intents.size(), collected_intents.size());
  for (size_t i = 0; i < num_intents; ++i) {
    SubDocKey decoded_intent_key;
    const auto& intent = collected_intents[i];
    SCOPED_TRACE(Format("i=$0: generated intent bytes, partially human-readable: $1",
                        i, FormatSliceAsStr(intent.intent_key.AsSlice())));
    Slice intent_key_slice = intent.intent_key.AsSlice();
    ASSERT_OK(decoded_intent_key.DecodeFrom(&intent_key_slice, HybridTimeRequired::kFalse));
    ASSERT_EQ(0, intent_key_slice.size());
    ASSERT_FALSE(decoded_intent_key.has_hybrid_time());
    ASSERT_EQ(expected_intents[i].ToString(), decoded_intent_key.ToString());

    SubDocKey a = expected_intents[i];
    SubDocKey b = decoded_intent_key;
    VLOG(1) << "Doc key matches: " << (a.doc_key() == b.doc_key());
    VLOG(1) << "has_hybrid_time matches: " << (a.has_hybrid_time() == b.has_hybrid_time());
    if (a.has_hybrid_time() && b.has_hybrid_time()) {
      VLOG(1) << "HT matches: " << (a.hybrid_time() == b.hybrid_time());
    }
    VLOG(1) << "Subkeys match: " << (a.subkeys() == b.subkeys());

    ASSERT_EQ(intent.full_doc_key, a.doc_key() == sub_doc_key.doc_key());
    ASSERT_EQ(expected_intents[i], decoded_intent_key);
    if (i < num_intents - 1) {
      ASSERT_EQ(AncestorDocKey::kTrue, intent.ancestor_doc_key);
      ASSERT_EQ(0, intent.value.size());
    } else {
      ASSERT_EQ(AncestorDocKey::kFalse, intent.ancestor_doc_key);
      ASSERT_GT(intent.value.size(), 0);
    }
  }

  ASSERT_EQ(expected_intents.size(), collected_intents.size())
      << "Expected: " << yb::ToString(expected_intents) << "\n"
      << "Collected: " << yb::ToString(collected_intents);
}

TEST_F(DocKeyTest, TestEnumerateIntents) {
  for (const auto& sub_doc_key : GetVariedSubDocKeys()) {
    for (auto partial_range_key_intents : PartialRangeKeyIntents::kValues) {
      TestEnumerateIntents(sub_doc_key, partial_range_key_intents,
                           dockv::SkipPrefix::kFalse);
      TestEnumerateIntents(sub_doc_key, partial_range_key_intents,
                           dockv::SkipPrefix::kTrue);
    }
  }
}

// The hash code is a separate DocKey component.
TEST_F(DocKeyTest, KeyColumnsToDocKeyComponents) {
  // Range-sharded: no hash code.
  ASSERT_EQ(KeyColumnsToDocKeyComponents(1, 0), 1);
  ASSERT_EQ(KeyColumnsToDocKeyComponents(3, 0), 3);
  for (size_t num_hash : {1, 2, 3}) {
    // The hash code is a component before the hash columns.
    ASSERT_EQ(KeyColumnsToDocKeyComponents(num_hash, num_hash), num_hash + 1) << num_hash;
    ASSERT_EQ(KeyColumnsToDocKeyComponents(num_hash + 2, num_hash), num_hash + 3) << num_hash;
  }
}

TEST_F(DocKeyTest, TryGetEncodedPrefixSize) {
  const auto size = [](const DocKey& key, size_t num_key_columns) {
    return DocKey::TryGetEncodedPrefixSize(key.Encode().AsSlice(), num_key_columns);
  };
  // The encoding without the range group's end marker.
  const auto open_size = [](const DocKey& key) {
    return std::optional<size_t>(key.Encode().size() - 1);
  };

  const DocKey range(MakeKeyEntryValues("r1", "r2", "r3"));
  ASSERT_EQ(size(range, 1), open_size(DocKey(MakeKeyEntryValues("r1"))));
  ASSERT_EQ(size(range, 2), open_size(DocKey(MakeKeyEntryValues("r1", "r2"))));
  ASSERT_EQ(size(range, 3), open_size(range));
  ASSERT_EQ(size(range, 4), std::nullopt);

  const DocKey hashed(0x1234, MakeKeyEntryValues("h1", "h2"), MakeKeyEntryValues("r1", "r2"));
  // Only a part of the hash columns.
  ASSERT_EQ(size(hashed, 1), std::nullopt);
  // Includes the hash group's end marker.
  ASSERT_EQ(size(hashed, 2), open_size(DocKey(0x1234, MakeKeyEntryValues("h1", "h2"), {})));
  ASSERT_EQ(size(hashed, 3),
            open_size(DocKey(0x1234, MakeKeyEntryValues("h1", "h2"), MakeKeyEntryValues("r1"))));
  ASSERT_EQ(size(hashed, 4), open_size(hashed));
  ASSERT_EQ(size(hashed, 5), std::nullopt);

  // The prefix includes the colocation id.
  DocKey colocated(MakeKeyEntryValues("r1", "r2"));
  colocated.set_colocation_id(16385);
  DocKey colocated_first(MakeKeyEntryValues("r1"));
  colocated_first.set_colocation_id(16385);
  ASSERT_EQ(size(colocated, 1), open_size(colocated_first));

  // A special value isn't a column value, but NULL is.
  const KeyEntryValue first("r1");
  const DocKey special(KeyEntryValues{first, KeyEntryValue(KeyEntryType::kHighest)});
  ASSERT_EQ(size(special, 1), open_size(DocKey(KeyEntryValues{first})));
  ASSERT_EQ(size(special, 2), std::nullopt);
  const DocKey with_null(KeyEntryValues{first, KeyEntryValue(KeyEntryType::kNullLow)});
  ASSERT_EQ(size(with_null, 2), open_size(with_null));

  // Inside the hash group we don't know the number of hash columns.
  const auto hash_encoded = hashed.Encode();
  const auto hash_part_size = *size(hashed, 2);
  ASSERT_EQ(DocKey::TryGetEncodedPrefixSize(
                hash_encoded.AsSlice().Prefix(hash_part_size), 2), hash_part_size);
  ASSERT_EQ(DocKey::TryGetEncodedPrefixSize(
                hash_encoded.AsSlice().Prefix(hash_part_size - 1), 2), std::nullopt);
}

TEST_F(DocKeyTest, NumSharedLeadingKeyColumns) {
  auto range = [](std::initializer_list<KeyEntryValue> values) {
    return DocKey(KeyEntryValues(values)).Encode();
  };
  auto i32 = [](int32_t v) { return KeyEntryValue::Int32(v); };
  const auto highest = KeyEntryValue(KeyEntryType::kHighest);
  const auto lowest = KeyEntryValue(KeyEntryType::kLowest);

  auto shared = [](const KeyBytes& lower, const KeyBytes& upper) {
    return CHECK_RESULT(DocKey::NumSharedLeadingKeyColumns(lower.AsSlice(), upper.AsSlice()));
  };
  ASSERT_EQ(shared(range({i32(1), i32(2), i32(3)}), range({i32(1), i32(2), i32(3)})), 3);
  ASSERT_EQ(shared(range({i32(1), i32(2), i32(3)}), range({i32(1), i32(2), i32(4)})), 2);
  ASSERT_EQ(shared(range({i32(1), i32(2), lowest}), range({i32(1), i32(2), highest})), 2);
  ASSERT_EQ(shared(range({i32(1), lowest}), range({i32(1), i32(5), highest})), 1);
  ASSERT_EQ(shared(range({i32(1)}), range({i32(2)})), 0);
  ASSERT_EQ(shared(range({lowest}), range({highest})), 0);

  auto hashed = [](uint16_t hash, std::initializer_list<KeyEntryValue> h,
                   std::initializer_list<KeyEntryValue> r) {
    return DocKey(hash, KeyEntryValues(h), KeyEntryValues(r)).Encode();
  };
  ASSERT_EQ(shared(hashed(7, {i32(1), i32(2)}, {i32(3), lowest}),
                   hashed(7, {i32(1), i32(2)}, {i32(3), highest})), 3);
  ASSERT_EQ(shared(hashed(7, {i32(1), i32(2)}, {lowest}),
                   hashed(7, {i32(1), i32(2)}, {highest})), 2);
  ASSERT_EQ(shared(hashed(7, {i32(1), i32(2)}, {i32(3)}),
                   hashed(8, {i32(1), i32(2)}, {i32(3)})), 0);

  ASSERT_EQ(shared(hashed(7, {i32(1)}, {i32(3), lowest}), hashed(7, {i32(1)}, {i32(3), highest})),
            2);
  ASSERT_EQ(shared(hashed(7, {i32(1)}, {lowest}), hashed(7, {i32(1)}, {highest})), 1);
  ASSERT_EQ(shared(hashed(7, {i32(1), i32(2), i32(3)}, {i32(4), lowest}),
                   hashed(7, {i32(1), i32(2), i32(3)}, {i32(4), highest})), 4);
  ASSERT_EQ(shared(hashed(7, {i32(1), i32(2), i32(3)}, {lowest}),
                   hashed(7, {i32(1), i32(2), i32(3)}, {highest})), 3);

  // A colocation or cotable id in front of the key is not a key column.
  for (const bool cotable : {false, true}) {
    auto with_id = [cotable, &i32](const KeyEntryValue& last) {
      DocKey key(KeyEntryValues({i32(1), i32(2), last}));
      if (cotable) {
        key.set_cotable_id(CHECK_RESULT(Uuid::FromHexString("0123456789abcdef0123456789abcdef")));
      } else {
        key.set_colocation_id(12345);
      }
      return key.Encode();
    };
    ASSERT_EQ(shared(with_id(i32(3)), with_id(i32(3))), 3) << "cotable: " << cotable;
    ASSERT_EQ(shared(with_id(lowest), with_id(highest)), 2) << "cotable: " << cotable;
  }

  // The same hash code, but only the first hash column is the same. That is fewer columns than
  // DocKeyV3Filter covers.
  ASSERT_EQ(shared(hashed(7, {i32(1), i32(2)}, {i32(3)}),
                   hashed(7, {i32(1), i32(5)}, {i32(3)})), 1);

  // A scan without a bound shares nothing.
  const auto range_key = DocKey(MakeKeyEntryValues("r1", "r2")).Encode();
  const auto hash_key =
      DocKey(0x1234, MakeKeyEntryValues("h1"), MakeKeyEntryValues("r1")).Encode();
  for (const auto& key : {Slice(), range_key.AsSlice(), hash_key.AsSlice()}) {
    ASSERT_EQ(ASSERT_RESULT(DocKey::NumSharedLeadingKeyColumns(Slice(), key)), 0)
        << key.ToDebugHexString();
    ASSERT_EQ(ASSERT_RESULT(DocKey::NumSharedLeadingKeyColumns(key, Slice())), 0)
        << key.ToDebugHexString();
  }
}

}  // namespace yb::dockv
