#include <unity.h>

#include <cstddef>
#include <cstdint>

#include "zpl_tracker.h"

namespace {

void test_complete_label_leaves_closed() {
  zpl::Tracker tracker;
  const std::uint8_t input[] = "^XA^FDhi^FS^XZ";
  TEST_ASSERT_EQUAL_UINT32(
      0, static_cast<unsigned>(tracker.feed(input, sizeof(input) - 1)));
  TEST_ASSERT_FALSE(tracker.labelOpen());
}

void test_unterminated_label_stays_open() {
  zpl::Tracker tracker;
  const std::uint8_t input[] = "^XA^FDhi";
  tracker.feed(input, sizeof(input) - 1);
  TEST_ASSERT_TRUE(tracker.labelOpen());
}

void test_token_split_across_calls() {
  zpl::Tracker tracker;
  const std::uint8_t first[] = "^X";
  const std::uint8_t second[] = "A^FD";
  tracker.feed(first, sizeof(first) - 1);
  TEST_ASSERT_FALSE(tracker.labelOpen());
  tracker.feed(second, sizeof(second) - 1);
  TEST_ASSERT_TRUE(tracker.labelOpen());

  const std::uint8_t third[] = "^";
  const std::uint8_t fourth[] = "XZ";
  tracker.feed(third, sizeof(third) - 1);
  TEST_ASSERT_TRUE(tracker.labelOpen());
  tracker.feed(fourth, sizeof(fourth) - 1);
  TEST_ASSERT_FALSE(tracker.labelOpen());
}

void test_lowercase_tokens_recognised() {
  zpl::Tracker tracker;
  const std::uint8_t open[] = "^xa";
  const std::uint8_t close[] = "^xz";
  tracker.feed(open, sizeof(open) - 1);
  TEST_ASSERT_TRUE(tracker.labelOpen());
  tracker.feed(close, sizeof(close) - 1);
  TEST_ASSERT_FALSE(tracker.labelOpen());
}

void test_stacked_label_counted() {
  zpl::Tracker tracker;
  const std::uint8_t first[] = "^XA^FDa";
  const std::uint8_t second[] = "^XA^FDb^FS^XZ";
  TEST_ASSERT_EQUAL_UINT32(
      0, static_cast<unsigned>(tracker.feed(first, sizeof(first) - 1)));
  TEST_ASSERT_TRUE(tracker.labelOpen());
  TEST_ASSERT_EQUAL_UINT32(
      1, static_cast<unsigned>(tracker.feed(second, sizeof(second) - 1)));
  TEST_ASSERT_FALSE(tracker.labelOpen());
}

void test_tilde_prefix_ignored() {
  zpl::Tracker tracker;
  const std::uint8_t input[] = "~XA";
  tracker.feed(input, sizeof(input) - 1);
  TEST_ASSERT_FALSE(tracker.labelOpen());
}

}  // namespace

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_complete_label_leaves_closed);
  RUN_TEST(test_unterminated_label_stays_open);
  RUN_TEST(test_token_split_across_calls);
  RUN_TEST(test_lowercase_tokens_recognised);
  RUN_TEST(test_stacked_label_counted);
  RUN_TEST(test_tilde_prefix_ignored);
  return UNITY_END();
}
