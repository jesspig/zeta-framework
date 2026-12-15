#pragma once
// Minimal non-throwing test harness: standard library only.
#include <iostream>
#include <string>

namespace zftest {
inline int& checks() { static int n = 0; return n; }
inline int& failures() { static int n = 0; return n; }
inline int finish() {
  std::cout << "checks=" << checks() << " failures=" << failures() << "\n";
  return failures() == 0 ? 0 : 1;
}
}  // namespace zftest

#define CHECK(cond)                                                            \
  do {                                                                         \
    ++zftest::checks();                                                        \
    if (!(cond)) {                                                             \
      ++zftest::failures();                                                    \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << " CHECK("         \
                << #cond << ")\n";                                             \
    }                                                                          \
  } while (0)

#define CHECK_EQ(a, b)                                                         \
  do {                                                                         \
    ++zftest::checks();                                                        \
    if (!((a) == (b))) {                                                       \
      ++zftest::failures();                                                    \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << " CHECK_EQ("      \
                << #a << ", " << #b << ")\n";                                  \
    }                                                                          \
  } while (0)

#define CHECK_MSG(cond, msg)                                                   \
  do {                                                                         \
    ++zftest::checks();                                                        \
    if (!(cond)) {                                                           \
      ++zftest::failures();                                                    \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << " " << msg        \
                << " (" #cond ")\n";                                           \
    }                                                                          \
  } while (0)
