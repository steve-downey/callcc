# etc/gcc-16-contracts-toolchain.cmake                              -*-cmake-*-
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

# gcc 16 in C++26 mode with contracts enabled, so that
# SMD_CALLCC_HARDENED_PRECONDITION is a contract_assert and not its
# std::terminate fallback. Use it with `make TOOLCHAIN=gcc-16-contracts`.

include_guard(GLOBAL)

include("${CMAKE_CURRENT_LIST_DIR}/gcc-16-toolchain.cmake")

set(CMAKE_CXX_STANDARD 26)

set(CMAKE_CXX_FLAGS
    "-Wall -Wextra -std=gnu++26 -fcontracts"
    CACHE STRING
    "CXX_FLAGS"
    FORCE
)
