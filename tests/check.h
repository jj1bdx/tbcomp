// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// Prints the result of each check and counts the failures. Used by all tests.
#pragma once

#include <cmath>
#include <cstdio>
#include <string>

inline int failures = 0;

inline void check(const std::string &what, bool ok) {
  std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) {
    ++failures;
  }
}

inline void near(const std::string &what, double got, double want, double tol) {
  const bool ok = std::fabs(got - want) <= tol;
  std::printf("%s: %s (got %.4f, want %.4f)\n", ok ? "ok  " : "FAIL",
              what.c_str(), got, want);
  if (!ok) {
    ++failures;
  }
}

// Returns the exit code of the test.
inline int report() {
  std::printf("\n%d failed\n", failures);
  return failures ? 1 : 0;
}
