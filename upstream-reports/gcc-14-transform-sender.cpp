// upstream-reports/gcc-14-transform-sender.cpp                      -*-C++-*-
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Including the header is enough to crash gcc 14. See the report beside
// this file.
#include <beman/execution/execution.hpp>
int main() {}
