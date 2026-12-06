#pragma once

// Pure C++17 tracker of ZPL label boundaries in the byte stream sent to the
// printer. Must not include Arduino headers.

#include <cstddef>
#include <cstdint>

namespace zpl {

class Tracker {
 public:
  // Feeds bytes in stream order; tokens may be split across calls.
  // Returns the number of times a ^XA started while a label was already open
  // (a new label on top of an unfinished one).
  std::size_t feed(const std::uint8_t* data, std::size_t length);
  // True between a ^XA and the following ^XZ.
  bool labelOpen() const { return open_; }

 private:
  bool open_ = false;
  std::uint8_t prev1_ = 0;  // last byte seen
  std::uint8_t prev2_ = 0;  // byte before that
};

inline std::size_t Tracker::feed(const std::uint8_t* data, std::size_t length) {
  std::size_t stacked = 0;
  for (std::size_t i = 0; i < length; ++i) {
    std::uint8_t b = data[i];
    if (b >= 'a' && b <= 'z') {
      b = static_cast<std::uint8_t>(b - ('a' - 'A'));
    }
    if (prev2_ == '^' && prev1_ == 'X') {
      if (b == 'A') {
        if (open_) {
          ++stacked;
        }
        open_ = true;
      } else if (b == 'Z') {
        open_ = false;
      }
    }
    prev2_ = prev1_;
    prev1_ = b;
  }
  return stacked;
}

}  // namespace zpl
